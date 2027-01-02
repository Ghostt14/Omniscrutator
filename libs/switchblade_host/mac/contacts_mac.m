// Native macOS Contacts (CNContactStore) fetch & TCC permission helpers
// (libs/switchblade_host/mac/contacts_mac.m).
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#import <Contacts/Contacts.h>
#include <stdatomic.h>
#include <stdio.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

// -----------------------------------------------------------------------------
// Async Native macOS Contacts Fetch
// -----------------------------------------------------------------------------

// Filtered in-memory feed (C/E/P/A escaped TSV rows); never persisted to disk.
static char g_contacts_buf[1048576];
static G2TsvSlot g_contacts_slot = G2_TSV_SLOT_INIT(g_contacts_buf, true);
// True while macOS shows the Contacts TCC dialog, so blur never hides the panel under it.
static _Atomic bool g_contacts_perm_prompt_active = false;
// Set if that dialog closed, so the next contacts result can hand key focus back to the panel.
static _Atomic bool g_contacts_perm_refocus = false;

bool gui2_contacts_perm_prompt_active(void) {
    return atomic_load(&g_contacts_perm_prompt_active);
}

bool gui2_contacts_perm_take_refocus(void) {
    return atomic_exchange(&g_contacts_perm_refocus, false);
}

// Packed starting at bit 6 in permissions_status. Keep the original 0/1/2 values.
typedef enum {
    ContactsAsk, ContactsGranted, ContactsDenied, ContactsRestricted, ContactsLimited, ContactsUnavailable
} ContactsAccess;

static ContactsAccess contacts_access(NSInteger status) {
    switch (status) {
        case CNAuthorizationStatusNotDetermined: return ContactsAsk;
        case CNAuthorizationStatusAuthorized: return ContactsGranted;
        case CNAuthorizationStatusDenied: return ContactsDenied;
        case CNAuthorizationStatusRestricted: return ContactsRestricted;
        // CNAuthorizationStatusLimited is marked unavailable by the macOS SDK.
        case 4: return ContactsLimited;
        default: return ContactsUnavailable;
    }
}

static ContactsAccess contacts_current_access(void) {
    return contacts_access([CNContactStore authorizationStatusForEntityType:CNEntityTypeContacts]);
}

uint64_t gui2_contacts_perm_bits(void) {
    return contacts_current_access();
}

static bool contacts_readable(ContactsAccess access) {
    return access == ContactsGranted || access == ContactsLimited;
}

// Never turn a failed enumeration or an incomplete prompt into a TCC denial.
static NSString *contacts_failure_status(ContactsAccess access) {
    switch (access) {
        case ContactsAsk: return @"STATUS\tprompt\n";
        case ContactsDenied: return @"STATUS\tdenied\n";
        case ContactsRestricted: return @"STATUS\trestricted\n";
        default: return @"STATUS\terror\n";
    }
}

// A token names a photo in one exact enumeration. Only the host knows the
// identifier behind it. The same lock as the TSV slot fences late workers.
static NSArray<NSString *> *g_photo_ids;
static _Atomic ContactsAccess g_photo_access;
static _Atomic uint64_t g_photo_generation;
static id g_contacts_observer;

uint64_t switchblade_contacts_generation(void) {
    return atomic_load(&g_photo_generation);
}

static uint64_t contacts_begin_snapshot(void) {
    pthread_mutex_lock(&g_contacts_slot.mu);
    uint64_t seq = ++g_contacts_slot.seq;
    g_contacts_slot.len = 0;
    g_photo_ids = nil;
    atomic_store(&g_photo_generation, 0);
    pthread_mutex_unlock(&g_contacts_slot.mu);
    return seq;
}

static void store_contacts_tsv(NSString *tsv, uint64_t mySeq, uint64_t host,
                               NSArray<NSString *> *ids, ContactsAccess access) {
    pthread_mutex_lock(&g_contacts_slot.mu);
    if (mySeq == g_contacts_slot.seq && contacts_readable(access) && ids) {
        g_photo_ids = ids;
        g_photo_access = access;
        atomic_store(&g_photo_generation, mySeq);
    }
    pthread_mutex_unlock(&g_contacts_slot.mu);
    if (g2_tsv_slot_store(&g_contacts_slot, mySeq, tsv)) {
        switchblade_desktop_notify_host(host, SWITCHBLADE_MENU_CONTACTS_READY);
    }
}

static NSString *contact_photo_identifier(uint64_t token, ContactsAccess *access) {
    uint64_t seq = token / CONTACTS_MAX_CARDS;
    NSUInteger index = token % CONTACTS_MAX_CARDS;
    pthread_mutex_lock(&g_contacts_slot.mu);
    NSString *identifier = seq == switchblade_contacts_generation() && index < g_photo_ids.count
        ? g_photo_ids[index] : nil;
    *access = g_photo_access;
    pthread_mutex_unlock(&g_contacts_slot.mu);
    return identifier;
}

// Called only on the serial thumbnail worker, never during layout or paint.
NSData *switchblade_contact_thumbnail(uint64_t token) {
    uint64_t seq = token / CONTACTS_MAX_CARDS;
    ContactsAccess access;
    NSString *identifier = contact_photo_identifier(token, &access);
    if (!identifier || contacts_current_access() != access) return nil;
    CNContactStore *store = [CNContactStore new];
    CNContact *c = [store unifiedContactWithIdentifier:identifier
        keysToFetch:@[CNContactIdentifierKey, CNContactThumbnailImageDataKey] error:nil];
    if (![c.identifier isEqual:identifier] || seq != switchblade_contacts_generation() ||
        contacts_current_access() != access) return nil;
    return c.thumbnailImageData;
}

static NSString *g2_contact_label(NSString *label) {
    if (!label || label.length == 0) return @"";
    NSString *loc = [CNLabeledValue localizedStringForLabel:label];
    return loc ? loc : label;
}

static NSArray<id<CNKeyDescriptor>> *g2_contact_fetch_keys(void) {
    NSMutableArray<id<CNKeyDescriptor>> *keys = [NSMutableArray arrayWithArray:@[
        CNContactIdentifierKey, CNContactTypeKey, CNContactGivenNameKey, CNContactMiddleNameKey,
        CNContactFamilyNameKey, CNContactNicknameKey, CNContactOrganizationNameKey, CNContactDepartmentNameKey,
        CNContactJobTitleKey, CNContactPhoneNumbersKey, CNContactEmailAddressesKey, CNContactPostalAddressesKey,
        CNContactBirthdayKey, CNContactImageDataAvailableKey,
    ]];
    [keys addObject:[CNContactFormatter descriptorForRequiredKeysForStyle:CNContactFormatterStyleFullName]];
    return keys;
}

static NSString *contact_trim(NSString *value) {
    return [value stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet] ?: @"";
}

// Match whole identifiers only. Never infer "machine" from language, name
// length alone, or the domain of an email. Preserve readable plus aliases.
// Require interleaved letters and digits so long readable names with a year or
// date (such as maria-fernanda-lopez-2019 or christopher_robinson1985) stay visible.
static BOOL contact_opaque_token(NSString *value) {
    NSUInteger n = value.length;
    if (n < 24) return NO;
    NSUInteger digits = 0;
    NSUInteger transitions = 0;
    int prev = 0; // 1 = letter, 2 = digit, 0 = separator/start
    for (NSUInteger i = 0; i < n; i++) {
        unichar c = [value characterAtIndex:i];
        int kind = 0;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) kind = 1;
        else if (c >= '0' && c <= '9') { kind = 2; digits++; }
        else if (c != '_' && c != '-') return NO;
        if (kind != 0 && prev != 0 && kind != prev) transitions++;
        prev = kind;
    }
    return digits >= 4 && transitions >= 4;
}

static BOOL contact_generated(NSString *value) {
    static NSRegularExpression *pattern;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        pattern = [NSRegularExpression regularExpressionWithPattern:
            @"^(?:(?:urn:uuid:|contact[-_:]|id[-_:])?\\{?(?:[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}|"
             "[a-f0-9]{16,})\\}?(?::ABPerson)?|[0-9]{18,}|(?:contact|user|id)[-_:][0-9]{8,})$"
            options:NSRegularExpressionCaseInsensitive error:nil];
    });
    if ([pattern firstMatchInString:value options:0 range:NSMakeRange(0, value.length)] != nil) return YES;
    return contact_opaque_token(value);
}

static NSString *contact_name(NSString *raw, NSString *identifier) {
    NSString *s = contact_trim(raw);
    if (!s.length || [s isEqual:identifier] || [s caseInsensitiveCompare:@"Unnamed Contact"] == NSOrderedSame ||
        [s caseInsensitiveCompare:@"(No Name)"] == NSOrderedSame || contact_generated(s)) return @"";
    return s;
}

static BOOL contact_email(NSString *s) {
    NSRange at = [s rangeOfString:@"@"];
    if (at.location == NSNotFound || !at.location || NSMaxRange(at) == s.length ||
        [s rangeOfCharacterFromSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].location != NSNotFound) return NO;
    NSString *local = [s substringToIndex:at.location];
    return ![[s substringFromIndex:NSMaxRange(at)] containsString:@"@"] &&
        !contact_generated([local componentsSeparatedByString:@"+"].firstObject);
}

// Clean before counting cards or bytes. Keep the user's localized name order
// when the formatter is usable; otherwise Blood falls through the clean fields.
static NSString *g2_contact_block(CNContact *c, uint64_t token) {
    NSString *identifier = c.identifier;
    if (!identifier.length) return nil;
    NSString *given = contact_name(c.givenName, identifier);
    NSString *family = contact_name(c.familyName, identifier);
    NSString *middle = contact_name(c.middleName, identifier);
    NSString *nick = contact_name(c.nickname, identifier);
    NSString *org = contact_name(c.organizationName, identifier);
    NSString *full = contact_name([CNContactFormatter stringFromContact:c style:CNContactFormatterStyleFullName], identifier);
    NSMutableString *methods = [NSMutableString string];
    for (CNLabeledValue<CNPhoneNumber *> *pv in c.phoneNumbers) {
        NSString *phone = contact_trim(pv.value.stringValue);
        if ([phone rangeOfCharacterFromSet:NSCharacterSet.decimalDigitCharacterSet].location == NSNotFound ||
            contact_generated(phone)) continue;
        [methods appendFormat:@"P\t%@\t%@\n", g2_tsv_escape(g2_contact_label(pv.label)), g2_tsv_escape(phone)];
    }
    NSMutableSet *seen = [NSMutableSet set];
    for (CNLabeledValue<NSString *> *ev in c.emailAddresses) {
        NSString *email = contact_trim(ev.value);
        if (!contact_email(email) || [seen containsObject:email.lowercaseString]) continue;
        [seen addObject:email.lowercaseString];
        [methods appendFormat:@"E\t%@\t%@\n", g2_tsv_escape(g2_contact_label(ev.label)), g2_tsv_escape(email)];
    }
    // Some importers put the email in the name instead of the email property.
    for (NSString *s in @[given, middle, family, nick, org, full]) {
        if (contact_email(s) && ![seen containsObject:s.lowercaseString]) {
            [seen addObject:s.lowercaseString];
            [methods appendFormat:@"E\t\t%@\n", g2_tsv_escape(s)];
        }
    }
    if ([given containsString:@"@"] && ![given hasPrefix:@"@"]) given = @"";
    if ([family containsString:@"@"] && ![family hasPrefix:@"@"]) family = @"";
    if ([middle containsString:@"@"] && ![middle hasPrefix:@"@"]) middle = @"";
    if ([nick containsString:@"@"] && ![nick hasPrefix:@"@"]) nick = @"";
    if ([org containsString:@"@"] && ![org hasPrefix:@"@"] && ![org containsString:@" "]) org = @"";
    if ([full containsString:@"@"] || (contact_trim(c.givenName).length && !given.length) ||
        (contact_trim(c.familyName).length && !family.length) || (contact_trim(c.middleName).length && !middle.length)) full = @"";
    if (!given.length && !family.length && !middle.length) full = @"";
    if (full.length && [full isEqual:contact_trim(c.organizationName)] && !org.length) full = @"";
    if (!given.length && !family.length && middle.length) given = middle;
    if (!full.length && !given.length && !family.length && !org.length && !nick.length && !methods.length) return nil;
    long long yr = 0, mo = 0, dy = 0;
    if (c.birthday != nil) {
        if (c.birthday.year != NSDateComponentUndefined) yr = (long long)c.birthday.year;
        if (c.birthday.month >= 1 && c.birthday.month <= 12) mo = (long long)c.birthday.month;
        if (c.birthday.day >= 1 && c.birthday.day <= 31) dy = (long long)c.birthday.day;
    }
    NSMutableString *b = [NSMutableString stringWithString:@"C\t"];
    [b appendString:g2_tsv_escape(identifier)];
    [b appendString:@"\t"];
    [b appendString:g2_tsv_escape(full)];
    [b appendString:@"\t"];
    [b appendString:g2_tsv_escape(given)];
    [b appendString:@"\t"];
    [b appendString:g2_tsv_escape(family)];
    [b appendString:@"\t"];
    [b appendString:g2_tsv_escape(nick)];
    [b appendString:@"\t"];
    [b appendString:g2_tsv_escape(org)];
    [b appendString:@"\t"];
    [b appendString:g2_tsv_escape(contact_trim(c.jobTitle))];
    [b appendFormat:@"\t%lld\t%lld\t%lld\t\t%llu\n", yr, mo, dy, c.imageDataAvailable ? token : 0ULL];
    [b appendString:methods];
    for (CNLabeledValue<CNPostalAddress *> *av in c.postalAddresses) {
        NSString *addr = [CNPostalAddressFormatter stringFromPostalAddress:av.value style:CNPostalAddressFormatterStyleMailingAddress];
        [b appendString:@"A\t"];
        [b appendString:g2_tsv_escape(g2_contact_label(av.label))];
        [b appendString:@"\t"];
        [b appendString:g2_tsv_escape(addr ?: @"")];
        [b appendString:@"\n"];
    }
    return b;
}

static NSString *const kContactsTruncRow = @"TRUNCATED\t1\n";
static const NSUInteger kContactsTruncBytes = 12; // strlen("TRUNCATED\t1\n")

// Append one formatted contact block while reserving space for TRUNCATED\t1\n and the NUL byte.
// Returns NO (and sets *truncated) once the card-count or byte cap is reached.
static BOOL contacts_append_block(NSMutableString *out, NSUInteger *bytes, NSUInteger *count,
                                  NSUInteger maxCards, NSUInteger maxBytes, NSString *block,
                                  BOOL *truncated) {
    if (*count >= maxCards) { *truncated = YES; return NO; }
    NSUInteger n = [block lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    if (maxBytes <= kContactsTruncBytes || *bytes >= maxBytes - kContactsTruncBytes ||
        n >= maxBytes - kContactsTruncBytes - *bytes) {
        *truncated = YES;
        return NO;
    }
    [out appendString:block];
    *bytes += n;
    (*count)++;
    return YES;
}

static void contacts_fetch(ContactsAccess access, uint64_t mySeq, uint64_t host) {
    ContactsAccess initial = contacts_current_access();
    if (!contacts_readable(initial) || initial != access) {
        store_contacts_tsv(contacts_failure_status(initial), mySeq, host, nil, initial);
        return;
    }
    CNContactStore *store = [[CNContactStore alloc] init];
    CNContactFetchRequest *req = [[CNContactFetchRequest alloc] initWithKeysToFetch:g2_contact_fetch_keys()];
    req.unifyResults = YES;
    req.sortOrder = CNContactSortOrderUserDefault;
    NSMutableString *out = [NSMutableString stringWithString:access == ContactsLimited ? @"STATUS\tlimited\n" : @"STATUS\tok\n"];
    NSUInteger headerLen = out.length;
    __block NSUInteger count = 0;
    __block NSUInteger bytes = headerLen;
    __block BOOL truncated = NO;
    NSMutableArray<NSString *> *ids = [NSMutableArray array];
    BOOL ok = [store enumerateContactsWithFetchRequest:req error:nil usingBlock:^(CNContact *c, BOOL *stop) {
        @autoreleasepool {
            NSString *block = g2_contact_block(c, mySeq * CONTACTS_MAX_CARDS + ids.count);
            if (!block) return;
            if (!contacts_append_block(out, &bytes, &count, CONTACTS_MAX_CARDS, sizeof(g_contacts_buf), block, &truncated)) {
                *stop = YES;
                return;
            }
            if (c.imageDataAvailable) [ids addObject:c.identifier];
        }
    }];
    if (truncated) [out insertString:kContactsTruncRow atIndex:headerLen];
    ContactsAccess current = contacts_current_access();
    BOOL valid = ok && current == access;
    store_contacts_tsv(valid ? out : contacts_failure_status(current), mySeq, host, valid ? ids : nil, current);
}

typedef enum { ContactsPassive, ContactsAllow, ContactsManage } ContactsIntent;
typedef enum { ContactsRead, ContactsPrompt, ContactsSettings } ContactsAction;

static ContactsAction contacts_action(ContactsAccess access, ContactsIntent intent) {
    if (intent != ContactsPassive && access == ContactsAsk) return ContactsPrompt;
    if (intent == ContactsManage && (access == ContactsDenied || contacts_readable(access))) return ContactsSettings;
    return ContactsRead;
}

// Serialize decisions on the main queue. A focus event or a passive widget refresh must
// never supersede the sequence that owns a pending prompt.
static uint64_t contacts_request(uint64_t host, ContactsIntent intent) {
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h) return 0;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (gui2_contacts_perm_prompt_active() || !switchblade_desktop_live_host(h)) return;
        if (!g_contacts_observer) {
            g_contacts_observer = [NSNotificationCenter.defaultCenter addObserverForName:CNContactStoreDidChangeNotification
                object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
                    (void)note;
                    if (gui2_contacts_perm_prompt_active()) return;
                    uint64_t change = contacts_begin_snapshot();
                    // One edit can produce a burst of notifications. Revoke
                    // immediately, then refresh once the burst has settled.
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
                        pthread_mutex_lock(&g_contacts_slot.mu);
                        bool latest = change == g_contacts_slot.seq;
                        pthread_mutex_unlock(&g_contacts_slot.mu);
                        if (latest) contacts_request(h, ContactsPassive);
                    });
                }];
        }
        ContactsAccess access = contacts_current_access();
        ContactsAction action = contacts_action(access, intent);
        if (action == ContactsSettings) {
            switchblade_mac_open_contacts_settings();
            return;
        }
        uint64_t seq = contacts_begin_snapshot();
        dispatch_queue_t worker = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
        if (action == ContactsPrompt) {
            atomic_store(&g_contacts_perm_prompt_active, true);
            [NSApp activateIgnoringOtherApps:YES];
            CNContactStore *store = [[CNContactStore alloc] init];
            [store requestAccessForEntityType:CNEntityTypeContacts completionHandler:^(BOOL granted, NSError *error) {
                (void)granted;
                (void)error;
                // The Boolean alone cannot distinguish limited, restricted or still undecided.
                atomic_store(&g_contacts_perm_refocus, true);
                atomic_store(&g_contacts_perm_prompt_active, false);
                dispatch_async(worker, ^{
                    @autoreleasepool { contacts_fetch(contacts_current_access(), seq, h); }
                });
            }];
        } else {
            dispatch_async(worker, ^{
                @autoreleasepool { contacts_fetch(access, seq, h); }
            });
        }
    });
    return 1;
}

void switchblade_contacts_on_focus(uint64_t host) {
    // A full grant can become limited or denied while Root is hidden.
    if (switchblade_contacts_generation() && (g_photo_access == ContactsLimited || contacts_current_access() != g_photo_access)) {
        contacts_begin_snapshot();
        contacts_request(host, ContactsPassive);
    }
}

void switchblade_contacts_shutdown(void) {
    if (g_contacts_observer) [NSNotificationCenter.defaultCenter removeObserver:g_contacts_observer];
    g_contacts_observer = nil;
    contacts_begin_snapshot();
}

uint64_t switchblade_mac_contacts_request(uint64_t host, uint64_t ask_perm) {
    return contacts_request(host, ask_perm ? ContactsAllow : ContactsPassive);
}

uint64_t gui2_contacts_manage_access(uint64_t host) {
    return contacts_request(host, ContactsManage);
}

uint64_t switchblade_mac_contacts_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_slot_read(&g_contacts_slot, buf, cap, false);
}

uint64_t switchblade_mac_open_contacts_settings(void) {
    @autoreleasepool {
        return desktop_open_pref_pane(@"x-apple.systempreferences:com.apple.preference.security?Privacy_Contacts");
    }
}
