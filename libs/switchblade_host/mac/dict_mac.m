// macOS Offline Dictionary + Thesaurus + Etymology engine via CoreServices DictionaryServices.
// Queries New Oxford American Dictionary (NOAD) + Oxford American Writer's Thesaurus (OAWT)
// in <1 ms offline, parses minimal v0 XHTML via NSXMLParser with nested-tag-safe capture stack,
// and emits DICT_V1 TSV.
#import <Cocoa/Cocoa.h>
#import <CoreServices/CoreServices.h>
#include <pthread.h>
#include <stdatomic.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

typedef const struct __DCSRecord *DCSRecordRef;
extern CFSetRef    DCSCopyAvailableDictionaries(void);
extern CFStringRef DCSDictionaryGetIdentifier(DCSDictionaryRef dictionary);
extern CFStringRef DCSDictionaryGetName(DCSDictionaryRef dictionary);
extern CFArrayRef  DCSCopyRecordsForSearchString(DCSDictionaryRef dictionary, CFStringRef string, unsigned long searchMethod, long maxRecords);
extern CFStringRef DCSRecordCopyData(DCSRecordRef record, long version);
extern CFStringRef DCSRecordGetHeadword(DCSRecordRef record);
extern CFStringRef DCSRecordGetTitle(DCSRecordRef record);

static pthread_mutex_t g_dict_mu = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool     g_dict_ready = false;
static atomic_bool     g_dict_warming = false;
static DCSDictionaryRef g_noad = NULL;
static DCSDictionaryRef g_oawt = NULL;
static char             g_dict_source[64] = "Oxford American";

static char      g_dict_async_buf[65536];
static G2TsvSlot g_dict_slot = G2_TSV_SLOT_INIT(g_dict_async_buf, true);

#define DICT_CACHE_CAP      64
#define DICT_MISS_CACHE_CAP 64
typedef struct {
    char   key[304];
    char  *tsv;
    size_t len;
} DictCacheSlot;
static DictCacheSlot g_dict_cache[DICT_CACHE_CAP];
static int           g_dict_cache_next = 0;
static DictCacheSlot g_dict_miss_cache[DICT_MISS_CACHE_CAP];
static int           g_dict_miss_next = 0;

static NSString *dict_cache_find_locked(const DictCacheSlot *ring, int cap, const char *kc) {
    if (!kc || !kc[0]) return nil;
    for (int i = 0; i < cap; i++) {
        if (ring[i].tsv && strcmp(ring[i].key, kc) == 0) {
            return [[NSString alloc] initWithBytes:ring[i].tsv length:ring[i].len encoding:NSUTF8StringEncoding] ?: @"";
        }
    }
    return nil;
}

static void dict_cache_put(DictCacheSlot *ring, int cap, int *next_ix, const char *kc, NSString *tsv) {
    if (!kc || !kc[0] || strlen(kc) >= sizeof(ring[0].key) || !tsv) return;
    NSData *utf = [tsv dataUsingEncoding:NSUTF8StringEncoding];
    if (!utf || utf.length == 0 || utf.length >= 64000) return;
    pthread_mutex_lock(&g_dict_mu);
    int idx = -1;
    for (int i = 0; i < cap; i++) {
        if (ring[i].tsv && strcmp(ring[i].key, kc) == 0) { idx = i; break; }
    }
    if (idx < 0) {
        idx = *next_ix;
        *next_ix = (idx + 1) % cap;
    }
    DictCacheSlot *sl = &ring[idx];
    free(sl->tsv);
    sl->tsv = (char *)malloc(utf.length + 1);
    if (sl->tsv) {
        memcpy(sl->tsv, utf.bytes, utf.length);
        sl->tsv[utf.length] = 0;
        sl->len = utf.length;
        snprintf(sl->key, sizeof(sl->key), "%s", kc);
    } else {
        sl->key[0] = 0;
        sl->len = 0;
    }
    pthread_mutex_unlock(&g_dict_mu);
}

static NSString *dict_clean_tsv(NSString *s) {
    if (!s || s.length == 0) return @"";
    NSMutableString *out = [NSMutableString stringWithCapacity:s.length];
    BOOL prevSp = YES;
    NSUInteger n = s.length;
    for (NSUInteger i = 0; i < n; i++) {
        unichar c = [s characterAtIndex:i];
        if (c == '\t' || c == '\r' || c == '\n' || c < 0x20 || c == 0x7F || c == 0x00A0) c = ' ';
        if (c == ' ') {
            if (!prevSp) { [out appendString:@" "]; prevSp = YES; }
        } else {
            [out appendFormat:@"%C", c];
            prevSp = NO;
        }
    }
    while (out.length > 0 && [out characterAtIndex:out.length - 1] == ' ') {
        [out deleteCharactersInRange:NSMakeRange(out.length - 1, 1)];
    }
    return out;
}

static BOOL dict_cls_has(NSString *cls, NSString *tok) {
    if (!cls || cls.length == 0) return NO;
    for (NSString *t in [cls componentsSeparatedByString:@" "]) {
        if ([t isEqualToString:tok]) return YES;
    }
    return NO;
}

static BOOL dict_stack_has(NSArray<NSString *> *stack, NSString *tok) {
    for (NSString *c in stack) {
        if (dict_cls_has(c, tok)) return YES;
    }
    return NO;
}

static bool dict_has_word(DCSDictionaryRef d, CFStringRef word) {
    if (!d) return false;
    CFArrayRef recs = DCSCopyRecordsForSearchString(d, word, 0, 1);
    bool ok = (recs && CFArrayGetCount(recs) > 0);
    if (recs) CFRelease(recs);
    return ok;
}

static void dict_ensure_init(void) {
    if (atomic_load(&g_dict_ready)) return;
    pthread_mutex_lock(&g_dict_mu);
    if (!atomic_load(&g_dict_ready)) {
        @autoreleasepool {
            CFSetRef set = DCSCopyAvailableDictionaries();
            DCSDictionaryRef cand_noad = NULL, cand_ode = NULL;
            DCSDictionaryRef cand_oawt = NULL, cand_ote = NULL;
            if (set) {
                NSArray *arr = [(__bridge NSSet *)set allObjects];
                for (id item in arr) {
                    DCSDictionaryRef dr = (__bridge DCSDictionaryRef)item;
                    NSString *ident = (__bridge NSString *)DCSDictionaryGetIdentifier(dr);
                    if (!ident) continue;
                    if ([ident isEqualToString:@"com.apple.dictionary.NOAD"]) cand_noad = dr;
                    else if ([ident isEqualToString:@"com.apple.dictionary.ODE"]) cand_ode = dr;
                    else if ([ident isEqualToString:@"com.apple.dictionary.OAWT"]) cand_oawt = dr;
                    else if ([ident isEqualToString:@"com.apple.dictionary.OTE"]) cand_ote = dr;
                }
                if (cand_noad && dict_has_word(cand_noad, CFSTR("time"))) {
                    g_noad = (DCSDictionaryRef)CFRetain(cand_noad);
                } else if (cand_ode && dict_has_word(cand_ode, CFSTR("time"))) {
                    g_noad = (DCSDictionaryRef)CFRetain(cand_ode);
                    snprintf(g_dict_source, sizeof(g_dict_source), "Oxford English");
                }
                if (cand_oawt && dict_has_word(cand_oawt, CFSTR("time"))) {
                    g_oawt = (DCSDictionaryRef)CFRetain(cand_oawt);
                } else if (cand_ote && dict_has_word(cand_ote, CFSTR("time"))) {
                    g_oawt = (DCSDictionaryRef)CFRetain(cand_ote);
                }
                CFRelease(set);
            }
            if (g_noad) {
                CFArrayRef mr = DCSCopyRecordsForSearchString(g_noad, CFSTR("zzqxx"), 0, 1);
                if (mr) CFRelease(mr);
            }
        }
        atomic_store(&g_dict_ready, true);
    }
    pthread_mutex_unlock(&g_dict_mu);
}

static void dict_kick_prewarm(void) {
    bool expected = false;
    if (atomic_compare_exchange_strong(&g_dict_warming, &expected, true)) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            dict_ensure_init();
        });
    }
}

static int dict_record_score(NSString *title, NSString *hw, NSString *qlow) {
    if (title.length == 0 && [hw.lowercaseString isEqualToString:qlow]) return 100;
    if ([title.lowercaseString isEqualToString:qlow]) return 95;
    if ([hw.lowercaseString isEqualToString:qlow]) return 70;
    if (title.length == 0) return 50;
    return 0;
}

// Keep every exact-match homograph tied at the top score (e.g. lead 1 and lead 2),
// while returning only the single best record for non-exact/phrase matches.
static NSArray<NSNumber *> *dict_select_record_indices(NSArray<NSString *> *titles,
                                                       NSArray<NSString *> *headwords,
                                                       NSString *query) {
    NSUInteger n = titles.count;
    if (n == 0 || headwords.count != n) return @[];
    NSString *qlow = query.lowercaseString ?: @"";
    int bestScore = -1;
    NSUInteger bestIdx = 0;
    for (NSUInteger i = 0; i < n; i++) {
        int sc = dict_record_score(titles[i], headwords[i], qlow);
        if (sc > bestScore) { bestScore = sc; bestIdx = i; }
    }
    if (bestScore < 95) return @[@(bestIdx)];
    NSMutableArray<NSNumber *> *out = [NSMutableArray arrayWithCapacity:n];
    for (NSUInteger i = 0; i < n; i++) {
        if (dict_record_score(titles[i], headwords[i], qlow) == bestScore) {
            [out addObject:@(i)];
        }
    }
    return out;
}

static NSArray<NSNumber *> *dict_pick_record_indices(CFArrayRef recs, NSString *query) {
    if (!recs) return @[];
    CFIndex n = CFArrayGetCount(recs);
    if (n <= 0) return @[];
    NSMutableArray<NSString *> *titles = [NSMutableArray arrayWithCapacity:(NSUInteger)n];
    NSMutableArray<NSString *> *hws = [NSMutableArray arrayWithCapacity:(NSUInteger)n];
    for (CFIndex i = 0; i < n; i++) {
        DCSRecordRef r = (DCSRecordRef)CFArrayGetValueAtIndex(recs, i);
        [titles addObject:(__bridge NSString *)DCSRecordGetTitle(r) ?: @""];
        [hws addObject:(__bridge NSString *)DCSRecordGetHeadword(r) ?: @""];
    }
    return dict_select_record_indices(titles, hws, query);
}

static DCSRecordRef dict_pick_best_record(CFArrayRef recs, NSString *query) {
    NSArray<NSNumber *> *idxs = dict_pick_record_indices(recs, query);
    if (idxs.count == 0) return NULL;
    return (DCSRecordRef)CFArrayGetValueAtIndex(recs, (CFIndex)idxs[0].unsignedIntegerValue);
}

// ============================================================================
// NOAD v0 XHTML Parser -> DICT_V1 rows (nested-tag-safe parallel capture buffers!)
// ============================================================================
@interface Gui2NoadParser : NSObject <NSXMLParserDelegate>
@property (nonatomic, copy) NSString *queryLower;
@property (nonatomic, copy) NSString *entryTitle;
@property (nonatomic, copy) NSString *headword;
@property (nonatomic, copy) NSString *syllables;
@property (nonatomic, copy) NSString *pronunciation;
@property (nonatomic, strong) NSMutableArray<NSString *> *rows;
@property (nonatomic, strong) NSMutableArray<NSString *> *phraseRows;
@property (nonatomic, strong) NSMutableArray<NSString *> *derivRows;
@property (nonatomic, strong) NSMutableArray<NSString *> *etymRows;
@property (nonatomic, strong) NSMutableArray<NSString *> *rootRows;
@property (nonatomic, copy) NSString *matchedPhraseDef;
@property (nonatomic, copy) NSString *matchedPhraseEx;
@property (nonatomic, strong) NSMutableArray<NSString *> *clsStack;
// Per-element text stack aligned 1:1 with clsStack: every element accumulates ALL descendant text!
@property (nonatomic, strong) NSMutableArray<NSMutableString *> *bufStack;
@property (nonatomic, strong) NSMutableArray<NSNumber *> *defStack;
@property (nonatomic) BOOL inEtym;
@property (nonatomic) BOOL inPhrases;
@property (nonatomic) BOOL inDerivs;
@property (nonatomic) BOOL inSubEntry;
@property (nonatomic) BOOL inMsDict;
@property (nonatomic) BOOL msIsSubsense;
@property (nonatomic, copy) NSString *curPos;
@property (nonatomic, copy) NSString *curInf;
@property (nonatomic) BOOL emittedPos;
@property (nonatomic, copy) NSString *curSn;
@property (nonatomic, copy) NSString *curReg;
@property (nonatomic, copy) NSString *curDf;
@property (nonatomic, strong) NSMutableArray<NSString *> *curExs;
@property (nonatomic, copy) NSString *curSubL;
@property (nonatomic, copy) NSString *curSubPos;
@property (nonatomic, copy) NSString *curSubPh;
@property (nonatomic, copy) NSString *curSubReg;
@property (nonatomic, copy) NSString *curSubDf;
@property (nonatomic, copy) NSString *curSubEx;
@property (nonatomic, copy) NSString *etymDate;
@property (nonatomic, copy) NSString *lastRootLang;
@end

@implementation Gui2NoadParser
- (instancetype)initWithQuery:(NSString *)q {
    if ((self = [super init])) {
        _queryLower = q.lowercaseString ?: @"";
        _rows = [NSMutableArray array];
        _phraseRows = [NSMutableArray array];
        _derivRows = [NSMutableArray array];
        _etymRows = [NSMutableArray array];
        _rootRows = [NSMutableArray array];
        _clsStack = [NSMutableArray array];
        _bufStack = [NSMutableArray array];
        _defStack = [NSMutableArray array];
        _curExs = [NSMutableArray array];
    }
    return self;
}

- (void)flushDef {
    NSString *df = dict_clean_tsv(self.curDf);
    if (df.length > 0) {
        if (!self.emittedPos && self.curPos.length > 0) {
            [self.rows addObject:[NSString stringWithFormat:@"POS\t%@\t%@",
                dict_clean_tsv(self.curPos), dict_clean_tsv(self.curInf ?: @"")]];
            self.emittedPos = YES;
        }
        NSString *ex1 = (self.curExs.count > 0) ? dict_clean_tsv(self.curExs[0]) : @"";
        NSString *ex2 = (self.curExs.count > 1) ? dict_clean_tsv(self.curExs[1]) : @"";
        [self.rows addObject:[NSString stringWithFormat:@"DEF\t%@\t%d\t%@\t%@\t%@\t%@",
            dict_clean_tsv(self.curSn ?: @""), self.msIsSubsense ? 1 : 0,
            dict_clean_tsv(self.curReg ?: @""), df, ex1, ex2]];
    }
    self.curDf = nil;
    self.curReg = nil;
    [self.curExs removeAllObjects];
}

- (void)parser:(NSXMLParser *)parser didStartElement:(NSString *)el namespaceURI:(NSString *)ns qualifiedName:(NSString *)qn attributes:(NSDictionary<NSString *, NSString *> *)attrs {
    (void)parser; (void)ns; (void)qn;
    NSString *cls = attrs[@"class"] ?: @"";
    NSString *ddef = attrs[@"d:def"] ?: @"";
    BOOL isXrgDef = dict_cls_has(cls, @"xrg") && ddef.length > 0 && ![ddef isEqualToString:@"0"];
    [self.clsStack addObject:cls];
    [self.bufStack addObject:[NSMutableString string]];
    [self.defStack addObject:@(dict_cls_has(cls, @"df") || isXrgDef)];

    if ([el isEqualToString:@"d:entry"] || [el isEqualToString:@"entry"]) {
        NSString *t = attrs[@"d:title"] ?: attrs[@"title"];
        if (t.length > 0) self.entryTitle = t;
    }
    if (dict_cls_has(cls, @"se1")) {
        self.curPos = nil; self.curInf = nil; self.emittedPos = NO; self.curSn = nil;
    } else if (dict_cls_has(cls, @"se2")) {
        self.curSn = nil;
    } else if (dict_cls_has(cls, @"msDict")) {
        self.inMsDict = YES;
        self.msIsSubsense = dict_cls_has(cls, @"t_subsense");
        self.curDf = nil; self.curReg = nil; [self.curExs removeAllObjects];
    } else if (dict_cls_has(cls, @"t_phrases") || dict_cls_has(cls, @"t_phrasalVerbs")) {
        self.inPhrases = YES;
    } else if (dict_cls_has(cls, @"t_derivatives")) {
        self.inDerivs = YES;
    } else if (dict_cls_has(cls, @"subEntry")) {
        self.inSubEntry = YES;
        self.curSubL = nil; self.curSubPos = nil; self.curSubPh = nil;
        self.curSubReg = nil; self.curSubDf = nil; self.curSubEx = nil;
    } else if (dict_cls_has(cls, @"etym")) {
        // Capture only the first entry-level ORIGIN block, not inline notes inside senses or phrases.
        if (!self.inPhrases && !self.inDerivs && !self.inSubEntry && !self.inMsDict
            && !dict_stack_has(self.clsStack, @"sg")
            && !dict_stack_has(self.clsStack, @"subEntryBlock")
            && self.etymRows.count == 0) {
            self.inEtym = YES;
            self.etymDate = nil;
            self.lastRootLang = nil;
        }
    }
}

- (void)parser:(NSXMLParser *)parser foundCharacters:(NSString *)str {
    (void)parser;
    if (self.bufStack.count == 0) return;
    // Skip grammatical label/punctuation spans inside etymology label ("ORIGIN ")
    if (dict_stack_has(self.clsStack, @"x_xoLblBlk")) return;
    [self.bufStack.lastObject appendString:str];
}

- (void)parser:(NSXMLParser *)parser didEndElement:(NSString *)el namespaceURI:(NSString *)ns qualifiedName:(NSString *)qn {
    (void)parser; (void)el; (void)ns; (void)qn;
    if (self.clsStack.count == 0 || self.bufStack.count == 0 || self.defStack.count == 0) return;
    NSString *cls = self.clsStack.lastObject;
    NSMutableString *buf = self.bufStack.lastObject;
    BOOL isDef = self.defStack.lastObject.boolValue;
    NSString *txt = dict_clean_tsv(buf);

    // Bubble accumulated text up to parent element (so <span class="df"> gets text across inner spans & <d:def/>!).
    // Drop separator punctuation spans inside pronunciations (e.g. ", "), trailing ":" in xrg defs, and leading ":" in examples.
    [self.clsStack removeLastObject];
    [self.bufStack removeLastObject];
    [self.defStack removeLastObject];
    BOOL skipBubble = (dict_cls_has(cls, @"tg_ph") && !dict_stack_has(self.clsStack, @"infg"))
        || (dict_cls_has(cls, @"tg_xrg") && dict_stack_has(self.clsStack, @"xrg") && [txt isEqualToString:@":"])
        || (dict_cls_has(cls, @"lbl") && dict_stack_has(self.clsStack, @"ex") && [txt isEqualToString:@":"]);
    if (self.bufStack.count > 0 && buf.length > 0 && !skipBubble) {
        [self.bufStack.lastObject appendString:buf];
    }

    if (dict_cls_has(cls, @"syl_txt") && !self.syllables && txt.length > 0) {
        self.syllables = txt;
    } else if (dict_cls_has(cls, @"hw") && !self.headword && txt.length > 0) {
        self.headword = txt;
    } else if (dict_cls_has(cls, @"ph") && txt.length > 0) {
        if (self.inSubEntry) {
            if (!self.curSubPh) self.curSubPh = txt;
        } else if (!self.pronunciation && !self.inPhrases && !self.inDerivs && !self.inEtym
                   && !dict_stack_has(self.clsStack, @"etym")
                   && (dict_stack_has(self.clsStack, @"hg") || dict_stack_has(self.clsStack, @"se1"))
                   && !dict_stack_has(self.clsStack, @"infg")
                   && !dict_stack_has(self.clsStack, @"vg")
                   && !dict_stack_has(self.clsStack, @"note")
                   && !dict_stack_has(self.clsStack, @"df")
                   && !dict_stack_has(self.clsStack, @"eg")) {
            self.pronunciation = txt;
        }
    } else if (dict_cls_has(cls, @"pos") && txt.length > 0) {
        if (self.inSubEntry) self.curSubPos = txt;
        else if (!self.inPhrases && !self.inDerivs) self.curPos = txt;
    } else if (dict_cls_has(cls, @"infg") && !self.inSubEntry && txt.length > 0 && !self.curInf) {
        self.curInf = txt;
    } else if (dict_cls_has(cls, @"sn") && !self.inSubEntry && txt.length > 0) {
        self.curSn = txt;
    } else if (dict_cls_has(cls, @"reg") && txt.length > 0) {
        if (self.inSubEntry) { if (!self.curSubReg) self.curSubReg = txt; }
        else if (self.inMsDict && !self.curReg) { self.curReg = txt; }
    } else if (isDef && txt.length > 0) {
        if (self.inSubEntry) { if (!self.curSubDf) self.curSubDf = txt; }
        else if (self.inMsDict && !self.curDf) { self.curDf = txt; }
    } else if (dict_cls_has(cls, @"ex") && txt.length > 0) {
        if (self.inSubEntry) { if (!self.curSubEx) self.curSubEx = txt; }
        else if (self.inMsDict && self.curExs.count < 2) { [self.curExs addObject:txt]; }
    } else if (dict_cls_has(cls, @"l") && self.inSubEntry && txt.length > 0 && !self.curSubL) {
        self.curSubL = txt;
    } else if (dict_cls_has(cls, @"date") && self.inEtym && txt.length > 0 && !self.etymDate) {
        self.etymDate = txt;
    } else if (dict_cls_has(cls, @"la") && self.inEtym && txt.length > 0) {
        self.lastRootLang = txt;
    } else if (dict_cls_has(cls, @"ff") && self.inEtym && txt.length > 0) {
        [self.rootRows addObject:[NSString stringWithFormat:@"ROOT\t%@\t%@\t",
            dict_clean_tsv(self.lastRootLang ?: @""), txt]];
    } else if (dict_cls_has(cls, @"trans") && self.inEtym && txt.length > 0 && self.rootRows.count > 0) {
        NSUInteger idx = self.rootRows.count - 1;
        NSString *prev = self.rootRows[idx];
        if ([prev hasSuffix:@"\t"]) {
            self.rootRows[idx] = [prev stringByAppendingString:txt];
        }
    }

    if (dict_cls_has(cls, @"msDict")) {
        [self flushDef];
        self.inMsDict = NO;
    } else if (dict_cls_has(cls, @"subEntry")) {
        NSString *lem = dict_clean_tsv(self.curSubL ?: @"");
        if (self.inPhrases && lem.length > 0 && self.curSubDf.length > 0) {
            if ([lem.lowercaseString isEqualToString:self.queryLower] && !self.matchedPhraseDef) {
                self.matchedPhraseDef = dict_clean_tsv(self.curSubDf);
                self.matchedPhraseEx = dict_clean_tsv(self.curSubEx ?: @"");
            }
            if (self.phraseRows.count < 6) {
                [self.phraseRows addObject:[NSString stringWithFormat:@"PHRASE\t%@\t%@\t%@\t%@",
                    lem, dict_clean_tsv(self.curSubReg ?: @""), dict_clean_tsv(self.curSubDf), dict_clean_tsv(self.curSubEx ?: @"")]];
            }
        } else if (self.inDerivs && lem.length > 0 && self.derivRows.count < 8) {
            [self.derivRows addObject:[NSString stringWithFormat:@"DERIV\t%@\t%@\t%@",
                lem, dict_clean_tsv(self.curSubPos ?: @""), dict_clean_tsv(self.curSubPh ?: @"")]];
        }
        self.inSubEntry = NO;
    } else if (dict_cls_has(cls, @"t_phrases") || dict_cls_has(cls, @"t_phrasalVerbs")) {
        self.inPhrases = NO;
    } else if (dict_cls_has(cls, @"t_derivatives")) {
        self.inDerivs = NO;
    } else if (dict_cls_has(cls, @"etym") && self.inEtym) {
        NSString *body = txt;
        if ([body hasPrefix:@"ORIGIN "]) body = [body substringFromIndex:7];
        if (body.length > 0) {
            [self.etymRows addObject:[NSString stringWithFormat:@"ETYM\t%@\t%@",
                dict_clean_tsv(self.etymDate ?: @""), body]];
        }
        self.inEtym = NO;
    }
}
@end

// ============================================================================
// OAWT v0 XHTML Parser -> THES_POS, THES_SENSE, SYN, ANT, NOTE rows (nested-tag-safe!)
// ============================================================================
@interface Gui2OawtParser : NSObject <NSXMLParserDelegate>
@property (nonatomic, strong) NSMutableArray<NSString *> *rows;
@property (nonatomic, strong) NSMutableArray<NSString *> *clsStack;
@property (nonatomic, strong) NSMutableArray<NSMutableString *> *bufStack;
@property (nonatomic, copy) NSString *curPos;
@property (nonatomic) BOOL emittedPos;
@property (nonatomic, copy) NSString *curSn;
@property (nonatomic, copy) NSString *curEx;
@property (nonatomic) BOOL emittedSense;
@property (nonatomic) int clusterIdx;
@property (nonatomic, copy) NSString *curGroupReg;
@property (nonatomic) BOOL synIsCore;
@property (nonatomic) NSUInteger subBlockDepth;
@property (nonatomic) BOOL inRightWord;
@property (nonatomic) BOOL inWordLinks;
@property (nonatomic, copy) NSString *noteHeading;
@end

@implementation Gui2OawtParser
- (instancetype)init {
    if ((self = [super init])) {
        _rows = [NSMutableArray array];
        _clsStack = [NSMutableArray array];
        _bufStack = [NSMutableArray array];
    }
    return self;
}

- (void)ensureSenseEmitted {
    if (!self.emittedPos && self.curPos.length > 0) {
        [self.rows addObject:[NSString stringWithFormat:@"THES_POS\t%@", dict_clean_tsv(self.curPos)]];
        self.emittedPos = YES;
    }
    if (!self.emittedSense) {
        [self.rows addObject:[NSString stringWithFormat:@"THES_SENSE\t%@\t%@",
            dict_clean_tsv(self.curSn ?: @"1"), dict_clean_tsv(self.curEx ?: @"")]];
        self.emittedSense = YES;
    }
}

- (void)parser:(NSXMLParser *)parser didStartElement:(NSString *)el namespaceURI:(NSString *)ns qualifiedName:(NSString *)qn attributes:(NSDictionary<NSString *, NSString *> *)attrs {
    (void)parser; (void)el; (void)ns; (void)qn;
    NSString *cls = attrs[@"class"] ?: @"";
    [self.clsStack addObject:cls];
    [self.bufStack addObject:[NSMutableString string]];
    if (dict_cls_has(cls, @"subEntryBlock") || dict_cls_has(cls, @"t_phrases") || dict_cls_has(cls, @"t_phrasalVerbs")) {
        self.subBlockDepth++;
    } else if (self.subBlockDepth > 0) {
        // Ignore phrase sub-entries so their synonyms are not listed under the headword's last POS.
    } else if (dict_cls_has(cls, @"se1")) {
        self.curPos = nil; self.emittedPos = NO; self.curSn = nil;
    } else if (dict_cls_has(cls, @"se2")) {
        self.curSn = nil;
    } else if (dict_cls_has(cls, @"msThes")) {
        self.curEx = nil; self.emittedSense = NO; self.clusterIdx = 0;
    } else if (dict_cls_has(cls, @"synGroup")) {
        self.curGroupReg = nil;
    } else if (dict_cls_has(cls, @"syn")) {
        self.synIsCore = dict_cls_has(cls, @"t_core");
    } else if (dict_cls_has(cls, @"t_rightWord")) {
        self.inRightWord = YES; self.noteHeading = nil;
    } else if (dict_cls_has(cls, @"t_wordLinks")) {
        self.inWordLinks = YES; self.noteHeading = @"Word Links";
    }
}

- (void)parser:(NSXMLParser *)parser foundCharacters:(NSString *)str {
    (void)parser;
    if (self.bufStack.count == 0) return;
    // Drop separator punctuation spans inside syn/ant (, / ; / .)
    if (dict_stack_has(self.clsStack, @"tg_syn") || dict_stack_has(self.clsStack, @"tg_ant")) return;
    [self.bufStack.lastObject appendString:str];
}

- (void)parser:(NSXMLParser *)parser didEndElement:(NSString *)el namespaceURI:(NSString *)ns qualifiedName:(NSString *)qn {
    (void)parser; (void)el; (void)ns; (void)qn;
    if (self.clsStack.count == 0 || self.bufStack.count == 0) return;
    NSString *cls = self.clsStack.lastObject;
    NSMutableString *buf = self.bufStack.lastObject;
    NSString *txt = dict_clean_tsv(buf);

    [self.clsStack removeLastObject];
    [self.bufStack removeLastObject];
    BOOL skipBubble = dict_cls_has(cls, @"heading")
        || dict_cls_has(cls, @"feature-title")
        || dict_cls_has(cls, @"feature-caption")
        || ((self.inRightWord || self.inWordLinks) && dict_cls_has(cls, @"ty_label"));
    if (self.bufStack.count > 0 && buf.length > 0 && !skipBubble) {
        [self.bufStack.lastObject appendString:buf];
    }

    if (dict_cls_has(cls, @"subEntryBlock") || dict_cls_has(cls, @"t_phrases") || dict_cls_has(cls, @"t_phrasalVerbs")) {
        if (self.subBlockDepth > 0) self.subBlockDepth--;
        return;
    }
    if (self.subBlockDepth > 0) return;

    if ([txt hasSuffix:@","] || [txt hasSuffix:@";"] || [txt hasSuffix:@"."]) {
        txt = dict_clean_tsv([txt substringToIndex:txt.length - 1]);
    }

    if (dict_cls_has(cls, @"pos") && txt.length > 0 && !self.inRightWord && !self.inWordLinks) {
        self.curPos = txt;
    } else if (dict_cls_has(cls, @"sn") && txt.length > 0) {
        self.curSn = txt;
    } else if (dict_cls_has(cls, @"ex") && txt.length > 0 && !self.curEx && !self.inRightWord) {
        self.curEx = txt;
    } else if (dict_cls_has(cls, @"reg") && txt.length > 0) {
        self.curGroupReg = txt;
    } else if (dict_cls_has(cls, @"syn") && txt.length > 0) {
        [self ensureSenseEmitted];
        [self.rows addObject:[NSString stringWithFormat:@"SYN\t%d\t%d\t%@\t%@",
            self.clusterIdx, self.synIsCore ? 1 : 0, dict_clean_tsv(self.curGroupReg ?: @""), txt]];
    } else if (dict_cls_has(cls, @"synGroup")) {
        self.clusterIdx++;
    } else if (dict_cls_has(cls, @"ant") && txt.length > 0) {
        [self ensureSenseEmitted];
        [self.rows addObject:[NSString stringWithFormat:@"ANT\t%@", txt]];
    } else if (dict_cls_has(cls, @"heading") && (self.inRightWord || self.inWordLinks) && txt.length > 0) {
        self.noteHeading = txt;
    } else if (dict_cls_has(cls, @"t_rightWord")) {
        if (txt.length > 0) {
            [self.rows addObject:[NSString stringWithFormat:@"NOTE\tRIGHT_WORD\t%@\t%@",
                dict_clean_tsv(self.noteHeading ?: @"Choose the Right Word"), txt]];
        }
        self.inRightWord = NO;
    } else if (dict_cls_has(cls, @"t_wordLinks")) {
        if (txt.length > 0) {
            [self.rows addObject:[NSString stringWithFormat:@"NOTE\tWORD_LINK\t%@\t%@",
                dict_clean_tsv(self.noteHeading ?: @"Word Links"), txt]];
        }
        self.inWordLinks = NO;
    }
}
@end

static NSString *dict_format_ok_tsv(NSString *q, NSString *key, const char *source,
                                    NSArray<Gui2NoadParser *> *entries,
                                    NSArray<NSString *> *thesRows) {
    Gui2NoadParser *np = entries.firstObject;
    NSString *head = np.entryTitle.length > 0 ? np.entryTitle : (np.headword.length > 0 ? np.headword : q);
    NSString *matchedPhrase = (np.matchedPhraseDef.length > 0 && ![head.lowercaseString isEqualToString:key]) ? q : @"";

    NSMutableString *out = [NSMutableString stringWithCapacity:4096];
    [out appendFormat:@"DICT_V1\tOK\t%s\n", source];
    [out appendFormat:@"HEAD\t%@\t%@\t%@\t%@\n",
        dict_clean_tsv(head),
        dict_clean_tsv(np.syllables ?: @""),
        dict_clean_tsv(np.pronunciation ?: @""),
        dict_clean_tsv(matchedPhrase)];
    if (matchedPhrase.length > 0 && np.matchedPhraseDef.length > 0) {
        [out appendFormat:@"POS\tphrase\tunder %@\n", dict_clean_tsv(head)];
        [out appendFormat:@"DEF\t1\t0\tphrase\t%@\t%@\t\n", np.matchedPhraseDef, np.matchedPhraseEx ?: @""];
    }
    // Emit all homographs' POS/DEF rows before phrases/thesaurus so later entries stay inside the buffer cap.
    for (Gui2NoadParser *ep in entries) {
        for (NSString *r in ep.rows) [out appendFormat:@"%@\n", r];
    }
    for (Gui2NoadParser *ep in entries) {
        for (NSString *r in ep.phraseRows) [out appendFormat:@"%@\n", r];
    }
    for (Gui2NoadParser *ep in entries) {
        for (NSString *r in ep.derivRows) [out appendFormat:@"%@\n", r];
    }
    for (NSString *r in thesRows) [out appendFormat:@"%@\n", r];
    // DICT_V1 renders one origin and one root chain; emit both from the first entry that has one
    // so homographs (e.g. lead verb vs. metal) do not merge unrelated roots.
    for (Gui2NoadParser *ep in entries) {
        if (ep.etymRows.count == 0 && ep.rootRows.count == 0) continue;
        for (NSString *r in ep.etymRows) [out appendFormat:@"%@\n", r];
        for (NSString *r in ep.rootRows) [out appendFormat:@"%@\n", r];
        break;
    }
    return out;
}

static NSString *dict_lookup_sync_ns(NSString *rawQuery) {
    NSString *q = dict_clean_tsv(rawQuery);
    if (q.length == 0 || q.length > 96) return @"DICT_V1\tMISS\tOxford American\n";

    NSString *key = q.lowercaseString;
    const char *kc = key.UTF8String;
    pthread_mutex_lock(&g_dict_mu);
    NSString *cached = dict_cache_find_locked(g_dict_cache, DICT_CACHE_CAP, kc);
    if (!cached) cached = dict_cache_find_locked(g_dict_miss_cache, DICT_MISS_CACHE_CAP, kc);
    pthread_mutex_unlock(&g_dict_mu);
    if (cached) return cached;

    dict_ensure_init();
    DCSDictionaryRef noad = g_noad;
    DCSDictionaryRef oawt = g_oawt;

    CFArrayRef dRecs = noad ? DCSCopyRecordsForSearchString(noad, (__bridge CFStringRef)q, 0, 6) : NULL;
    CFArrayRef tRecs = oawt ? DCSCopyRecordsForSearchString(oawt, (__bridge CFStringRef)q, 0, 4) : NULL;

    NSArray<NSNumber *> *dIdxs = dict_pick_record_indices(dRecs, q);
    DCSRecordRef tBest = dict_pick_best_record(tRecs, q);

    if (dIdxs.count == 0 && !tBest) {
        if (dRecs) CFRelease(dRecs);
        if (tRecs) CFRelease(tRecs);
        NSMutableString *miss = [NSMutableString stringWithFormat:@"DICT_V1\tMISS\t%s\n", g_dict_source];
        CFArrayRef sRecs = noad ? DCSCopyRecordsForSearchString(noad, (__bridge CFStringRef)q, 1, 6) : NULL;
        if (sRecs && CFArrayGetCount(sRecs) > 0) {
            NSMutableArray<NSString *> *sugs = [NSMutableArray array];
            CFIndex sn = CFArrayGetCount(sRecs);
            for (CFIndex i = 0; i < sn && sugs.count < 5; i++) {
                DCSRecordRef r = (DCSRecordRef)CFArrayGetValueAtIndex(sRecs, i);
                NSString *hw = dict_clean_tsv((__bridge NSString *)DCSRecordGetHeadword(r) ?: @"");
                if (hw.length > 0 && ![sugs containsObject:hw]) [sugs addObject:hw];
            }
            if (sugs.count > 0) {
                [miss appendFormat:@"SUGGEST\t%@\n", [sugs componentsJoinedByString:@"\t"]];
            }
        }
        if (sRecs) CFRelease(sRecs);
        dict_cache_put(g_dict_miss_cache, DICT_MISS_CACHE_CAP, &g_dict_miss_next, kc, miss);
        return miss;
    }

    NSMutableArray<Gui2NoadParser *> *entries = [NSMutableArray arrayWithCapacity:dIdxs.count];
    for (NSNumber *idx in dIdxs) {
        DCSRecordRef rec = (DCSRecordRef)CFArrayGetValueAtIndex(dRecs, (CFIndex)idx.unsignedIntegerValue);
        CFStringRef xml = DCSRecordCopyData(rec, 0);
        if (!xml) continue;
        NSData *xd = [(__bridge NSString *)xml dataUsingEncoding:NSUTF8StringEncoding];
        CFRelease(xml);
        if (!xd) continue;
        Gui2NoadParser *ep = [[Gui2NoadParser alloc] initWithQuery:q];
        NSXMLParser *p = [[NSXMLParser alloc] initWithData:xd];
        p.delegate = ep;
        [p parse];
        [entries addObject:ep];
    }

    Gui2OawtParser *tp = [[Gui2OawtParser alloc] init];
    if (tBest) {
        CFStringRef xml = DCSRecordCopyData(tBest, 0);
        if (xml) {
            NSData *xd = [(__bridge NSString *)xml dataUsingEncoding:NSUTF8StringEncoding];
            CFRelease(xml);
            if (xd) {
                NSXMLParser *p = [[NSXMLParser alloc] initWithData:xd];
                p.delegate = tp;
                [p parse];
            }
        }
    }

    if (dRecs) CFRelease(dRecs);
    if (tRecs) CFRelease(tRecs);

    NSString *out = dict_format_ok_tsv(q, key, g_dict_source, entries, tp.rows);

    dict_cache_put(g_dict_cache, DICT_CACHE_CAP, &g_dict_cache_next, kc, out);
    return out;
}

uint64_t switchblade_mac_dict_lookup(const uint8_t *q_b, uint64_t q_len, uint8_t *buf, uint64_t cap) {
    dict_kick_prewarm();
    if (!q_b || q_len == 0 || q_len > 96 || !buf || cap == 0) return 0;
    if (!atomic_load(&g_dict_ready)) return 0;
    @autoreleasepool {
        NSString *q = g2_ns_from_utf8(q_b, q_len);
        return q ? g2_copy_utf8_out(dict_lookup_sync_ns(q), buf, cap, true) : 0;
    }
}

uint64_t switchblade_mac_dict_request(uint64_t host, const uint8_t *q_b, uint64_t q_len) {
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h || !q_b || q_len == 0 || q_len > 96) return 0;
    NSString *q = g2_ns_from_utf8(q_b, q_len);
    if (!q) return 0;
    uint64_t seq = g2_tsv_slot_next_seq(&g_dict_slot);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        bool stored = false;
        @autoreleasepool {
            stored = g2_tsv_slot_store(&g_dict_slot, seq, dict_lookup_sync_ns(q));
        }
        if (stored) switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_DICT_READY);
    });
    return 1;
}

uint64_t switchblade_mac_dict_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_slot_read(&g_dict_slot, buf, cap, true);
}
