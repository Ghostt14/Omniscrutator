// Alternate and localized app name collection for the macOS app catalog scanner.
// Reads Info.plist plus Contents/Resources/InfoPlist.loctable (or <loc>.lproj/InfoPlist.strings)
// for the user's preferred languages without LaunchServices IPC.
#pragma once
#import <Foundation/Foundation.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "switchblade_mac_util.h"

// Resolve Info.plist and the resources directory for a canonical macOS app package
// (Contents/Info.plist, Contents/Resources) or a wrapped iOS/iPadOS app from the App Store
// (WrappedBundle -> Wrapper/<Name>.app). Fails closed to the standard macOS paths on any
// symlink escape, traversal, or non-regular Info.plist.
static inline NSString *sb_app_info_paths(NSString *canon, NSString **out_res_dir) {
    NSString *mac_res = [canon stringByAppendingPathComponent:@"Contents/Resources"];
    NSString *mac_info = [canon stringByAppendingPathComponent:@"Contents/Info.plist"];
    if (out_res_dir) *out_res_dir = mac_res;
    if (!canon.length) return mac_info;

    struct stat st;
    NSString *contents = [canon stringByAppendingPathComponent:@"Contents"];
    if (lstat(contents.fileSystemRepresentation, &st) == 0 || errno != ENOENT) return mac_info;

    NSString *wrapper = [canon stringByAppendingPathComponent:@"Wrapper"];
    if (lstat(wrapper.fileSystemRepresentation, &st) != 0 || !S_ISDIR(st.st_mode)) return mac_info;

    NSString *link = [canon stringByAppendingPathComponent:@"WrappedBundle"];
    if (lstat(link.fileSystemRepresentation, &st) != 0 || !S_ISLNK(st.st_mode)) return mac_info;
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *dest = [fm destinationOfSymbolicLinkAtPath:link error:nil];
    if (!dest.length || [dest hasPrefix:@"/"] || [dest.pathComponents containsObject:@".."]) return mac_info;

    char wrap_real[PATH_MAX];
    char resolved[PATH_MAX];
    if (!realpath(wrapper.fileSystemRepresentation, wrap_real) ||
        !realpath(link.fileSystemRepresentation, resolved)) return mac_info;
    NSString *wrap_dir = [fm stringWithFileSystemRepresentation:wrap_real length:strlen(wrap_real)];
    NSString *target = [fm stringWithFileSystemRepresentation:resolved length:strlen(resolved)];
    NSString *wrap_prefix = [wrap_dir.decomposedStringWithCanonicalMapping stringByAppendingString:@"/"];
    NSString *target_norm = target.decomposedStringWithCanonicalMapping;
    if (!target_norm.length || ![target_norm hasPrefix:wrap_prefix]) return mac_info;
    NSString *rel = [target_norm substringFromIndex:wrap_prefix.length];
    if (!rel.length || [rel hasPrefix:@"."] || [rel containsString:@"/"]) return mac_info;
    if (![target.lowercaseString hasSuffix:@".app"] ||
        lstat(target.fileSystemRepresentation, &st) != 0 || !S_ISDIR(st.st_mode)) return mac_info;

    NSString *info = [target stringByAppendingPathComponent:@"Info.plist"];
    if (lstat(info.fileSystemRepresentation, &st) != 0 || !S_ISREG(st.st_mode)) return mac_info;
    if (out_res_dir) *out_res_dir = target;
    return info;
}

static inline uint64_t sb_app_lang_fingerprint(NSArray<NSString *> *preferred_langs) {
    NSString *joined = [preferred_langs componentsJoinedByString:@","] ?: @"";
    NSData *utf8 = [joined dataUsingEncoding:NSUTF8StringEncoding];
    return g2_fnv1a64_nonzero(utf8.bytes ?: "", (size_t)utf8.length);
}

static inline bool sb_app_valid_loc_token(NSString *tok) {
    if (tok.length == 0 || tok.length > 128) return false;
    if ([tok isEqualToString:@"*"]) return true;
    if ([tok hasPrefix:@"."]) return false;
    for (NSUInteger i = 0; i < tok.length; i++) {
        unichar c = [tok characterAtIndex:i];
        if (c == '/' || c == '|' || c == '\t' || c == '\n' || c == '\r' || c == 0) return false;
    }
    return true;
}

// Hash stat metadata for the localization files consulted during name resolution so warm scans
// catch in-place edits, replacements, and new strings files without re-reading Resources.
// Returns false on a malformed token so callers force a cache miss.
static inline bool sb_app_loc_deps_fingerprint(NSString *res_dir, bool has_res,
                                               NSString *deps, uint64_t *out_fp) {
    if (deps.length == 0) {
        *out_fp = 0u;
        return true;
    }
    NSArray<NSString *> *tokens = [deps componentsSeparatedByString:@"|"];
    if (tokens.count > 64) return false;
    const char *res_fs = (has_res && res_dir.length > 0) ? res_dir.fileSystemRepresentation : NULL;
    uint64_t h = G2_FNV1A64_INIT;
    char path[PATH_MAX];
    for (NSString *tok in tokens) {
        if (!sb_app_valid_loc_token(tok)) return false;
        const char *tok_fs = tok.fileSystemRepresentation;
        if (!tok_fs) return false;
        h = g2_fnv1a64_update(h, tok_fs, strlen(tok_fs) + 1u);
        struct stat st;
        bool present = false;
        if (res_fs) {
            int n = [tok isEqualToString:@"*"]
                ? snprintf(path, sizeof(path), "%s/InfoPlist.loctable", res_fs)
                : snprintf(path, sizeof(path), "%s/%s.lproj/InfoPlist.strings", res_fs, tok_fs);
            if (n > 0 && (size_t)n < sizeof(path) && stat(path, &st) == 0) present = true;
        }
        const uint64_t meta[] = {
            present ? 1u : 0u,
            present ? (uint64_t)st.st_ino : 0u,
            present ? (uint64_t)st.st_size : 0u,
            present ? (uint64_t)st.st_mode : 0u,
            present ? (uint64_t)st.st_mtimespec.tv_sec : 0u,
            present ? (uint64_t)st.st_mtimespec.tv_nsec : 0u,
            present ? (uint64_t)st.st_ctimespec.tv_sec : 0u,
            present ? (uint64_t)st.st_ctimespec.tv_nsec : 0u,
            (present && g2_flags_dataless(st.st_flags)) ? 1u : 0u,
        };
        h = g2_fnv1a64_update(h, meta, sizeof(meta));
    }
    *out_fp = h ? h : 1uLL;
    return true;
}

static inline NSString *sb_app_lang_code(NSString *ident) {
    if (!ident || ident.length == 0) return @"";
    NSString *canon = [NSLocale canonicalLanguageIdentifierFromString:ident] ?: ident;
    NSString *code = [NSLocale componentsFromLocaleIdentifier:canon][NSLocaleLanguageCode];
    return (code.length > 0 ? code : canon).lowercaseString;
}

static inline NSArray<NSString *> *sb_app_pick_localizations(NSArray<NSString *> *avail,
                                                             NSArray<NSString *> *preferred_langs) {
    if (avail.count == 0 || preferred_langs.count == 0) return @[];
    NSMutableSet<NSString *> *wanted = [NSMutableSet setWithCapacity:preferred_langs.count];
    for (NSString *p in preferred_langs) {
        NSString *code = sb_app_lang_code(p);
        if (code.length > 0) [wanted addObject:code];
    }
    // NSBundle returns avail[0] when nothing matches; keep only languages the user asked for.
    NSArray<NSString *> *picked = [NSBundle preferredLocalizationsFromArray:avail
                                                             forPreferences:preferred_langs];
    NSMutableArray<NSString *> *matched = [NSMutableArray arrayWithCapacity:picked.count];
    for (NSString *loc in picked) {
        if ([wanted containsObject:sb_app_lang_code(loc)]) [matched addObject:loc];
    }
    return matched;
}

// Include CFBundleDevelopmentRegion when picking a display-title locale so a secondary preferred
// language does not replace the base-language title when the base locale is omitted from the table.
static inline NSArray<NSString *> *sb_app_title_localizations(NSArray<NSString *> *avail,
                                                              NSArray<NSString *> *preferred_langs,
                                                              NSString *dev_region) {
    if (avail.count == 0 || preferred_langs.count == 0) return @[];
    NSArray<NSString *> *cands = avail;
    if (dev_region.length > 0) {
        NSString *dev_canon = [NSLocale canonicalLanguageIdentifierFromString:dev_region] ?: dev_region;
        bool has_dev = false;
        for (NSString *loc in avail) {
            NSString *lc = [NSLocale canonicalLanguageIdentifierFromString:loc] ?: loc;
            if ([lc caseInsensitiveCompare:dev_canon] == NSOrderedSame) { has_dev = true; break; }
        }
        if (!has_dev) cands = [avail arrayByAddingObject:dev_canon];
    }
    return sb_app_pick_localizations(cands, preferred_langs);
}

static inline NSString *sb_app_clean_name(id raw, size_t max_bytes, bool replace_pipe) {
    if (![raw isKindOfClass:[NSString class]]) return @"";
    // Apple inserts soft hyphens (U+00AD) in long localized names such as Systemeinstellungen.
    NSString *cleaned = [(NSString *)raw stringByReplacingOccurrencesOfString:@"\u00AD" withString:@""];
    if (replace_pipe) cleaned = [cleaned stringByReplacingOccurrencesOfString:@"|" withString:@" "];
    NSString *sv = g2_tsv_field_ns(cleaned, max_bytes);
    return [sv stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
}

static inline bool sb_app_names_equal(NSString *a, NSString *b) {
    if (a.length == 0 || b.length == 0) return false;
    return [a.precomposedStringWithCanonicalMapping
            caseInsensitiveCompare:b.precomposedStringWithCanonicalMapping] == NSOrderedSame;
}

static inline bool sb_app_stem_matches_raw(NSString *stem, NSDictionary *info) {
    if (stem.length == 0 || ![info isKindOfClass:[NSDictionary class]]) return false;
    NSString *raw_disp = sb_app_clean_name(info[@"CFBundleDisplayName"], 120, false);
    NSString *raw_name = sb_app_clean_name(info[@"CFBundleName"], 120, false);
    if (raw_disp.length == 0 && raw_name.length == 0) return false;
    return sb_app_names_equal(stem, raw_disp) || sb_app_names_equal(stem, raw_name);
}

static inline NSString *sb_app_dict_preferred_name(NSDictionary *dict) {
    if (![dict isKindOfClass:[NSDictionary class]]) return @"";
    NSString *disp = sb_app_clean_name(dict[@"CFBundleDisplayName"], 120, false);
    if (disp.length > 0) return disp;
    return sb_app_clean_name(dict[@"CFBundleName"], 120, false);
}

static inline void sb_app_add_alt(NSMutableArray<NSString *> *alts, id raw, NSString *skip_name, bool should_skip) {
    NSString *sv = sb_app_clean_name(raw, 100, true);
    if (sv.length == 0) return;
    if (should_skip && sb_app_names_equal(sv, skip_name)) return;
    if (![alts containsObject:sv]) [alts addObject:sv];
}

static inline void sb_app_add_name_keys(NSMutableArray<NSString *> *alts, NSDictionary *dict, NSString *skip_name) {
    if (![dict isKindOfClass:[NSDictionary class]]) return;
    sb_app_add_alt(alts, dict[@"CFBundleDisplayName"], skip_name, true);
    sb_app_add_alt(alts, dict[@"CFBundleName"], skip_name, true);
}

static inline NSString *sb_app_read_localized(NSString *app_path,
                                              NSArray<NSString *> *preferred_langs,
                                              NSString *dev_region,
                                              bool want_title,
                                              NSMutableArray<NSDictionary *> *out_dicts,
                                              NSMutableArray<NSString *> *out_deps) {
    if (preferred_langs.count == 0) return @"";
    NSString *res = nil;
    (void)sb_app_info_paths(app_path, &res);
    if (!res || g2_path_is_dataless(res.fileSystemRepresentation)) return @"";
    NSString *lt_path = [res stringByAppendingPathComponent:@"InfoPlist.loctable"];
    struct stat lt_st;
    bool has_lt = (lstat(lt_path.fileSystemRepresentation, &lt_st) == 0);
    if (has_lt && out_deps) [out_deps addObject:@"*"];
    if (has_lt && !g2_flags_dataless(lt_st.st_flags) && access(lt_path.fileSystemRepresentation, R_OK) == 0) {
        NSDictionary *lt = [NSDictionary dictionaryWithContentsOfFile:lt_path];
        if ([lt isKindOfClass:[NSDictionary class]]) {
            NSMutableArray<NSString *> *avail = [NSMutableArray arrayWithCapacity:lt.count];
            for (id k in lt) {
                if ([k isKindOfClass:[NSString class]] && [lt[k] isKindOfClass:[NSDictionary class]]) {
                    [avail addObject:(NSString *)k];
                }
            }
            NSArray<NSString *> *picked = sb_app_pick_localizations(avail, preferred_langs);
            if (picked.count > 0) {
                for (NSString *loc in picked) [out_dicts addObject:lt[loc]];
                if (!want_title) return @"";
                for (NSString *loc in sb_app_title_localizations(avail, preferred_langs, dev_region)) {
                    NSDictionary *entry = lt[loc];
                    if (![entry isKindOfClass:[NSDictionary class]]) break;
                    NSString *name = sb_app_dict_preferred_name(entry);
                    if (name.length > 0) return name;
                }
                return @"";
            }
        }
    }

    DIR *d = opendir(res.fileSystemRepresentation);
    if (!d) return @"";
    NSMutableArray<NSString *> *lprojs = [NSMutableArray array];
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        NSString *nm = [NSString stringWithUTF8String:de->d_name];
        if (nm.length > 6 && [nm hasSuffix:@".lproj"]) {
            [lprojs addObject:[nm substringToIndex:nm.length - 6]];
        }
    }
    closedir(d);
    NSMutableDictionary<NSString *, NSDictionary *> *loaded = [NSMutableDictionary dictionary];
    for (NSString *loc in sb_app_pick_localizations(lprojs, preferred_langs)) {
        if (out_deps && ![loc isEqualToString:@"*"] && sb_app_valid_loc_token(loc)) {
            [out_deps addObject:loc];
        }
        NSString *sp = [res stringByAppendingPathComponent:
            [NSString stringWithFormat:@"%@.lproj/InfoPlist.strings", loc]];
        if (g2_path_is_dataless(sp.fileSystemRepresentation) || access(sp.fileSystemRepresentation, R_OK) != 0) continue;
        NSDictionary *sd = [NSDictionary dictionaryWithContentsOfFile:sp];
        if ([sd isKindOfClass:[NSDictionary class]]) {
            loaded[loc] = sd;
            [out_dicts addObject:sd];
        }
    }
    if (!want_title || loaded.count == 0) return @"";
    NSSet<NSString *> *lproj_set = [NSSet setWithArray:lprojs];
    for (NSString *loc in sb_app_title_localizations(lprojs, preferred_langs, dev_region)) {
        if (![lproj_set containsObject:loc]) break;
        NSString *name = sb_app_dict_preferred_name(loaded[loc]);
        if (name.length > 0) return name;
    }
    return @"";
}

// Resolve the displayed title (when out_title is non-NULL) and pipe-joined alternate search keys.
// Keeps the stem as the title when the .app was renamed away from its raw Info.plist names, and
// retains the stem in the alternate keys whenever a localized title replaces it.
static inline NSString *sb_app_resolve_names(NSString *app_path,
                                             NSDictionary *info,
                                             NSString *stem,
                                             NSArray<NSString *> *preferred_langs,
                                             NSString **out_title,
                                             NSString **out_loc_deps) {
    NSString *title = stem ?: @"";
    bool want_title = (out_title != NULL) && sb_app_stem_matches_raw(title, info);
    NSString *dev_region = [info[@"CFBundleDevelopmentRegion"] isKindOfClass:[NSString class]]
        ? (NSString *)info[@"CFBundleDevelopmentRegion"] : nil;
    NSMutableArray<NSDictionary *> *loc_dicts = [NSMutableArray array];
    NSMutableArray<NSString *> *loc_deps = out_loc_deps ? [NSMutableArray array] : nil;
    NSString *loc_title = sb_app_read_localized(app_path, preferred_langs, dev_region, want_title, loc_dicts, loc_deps);
    if (out_loc_deps) *out_loc_deps = [loc_deps componentsJoinedByString:@"|"] ?: @"";
    if (want_title && loc_title.length > 0) title = loc_title;
    if (out_title) *out_title = title;

    NSMutableArray<NSString *> *alts = [NSMutableArray array];
    if (!sb_app_names_equal(title, stem)) sb_app_add_alt(alts, stem, title, true);
    sb_app_add_name_keys(alts, info, title);
    for (NSDictionary *entry in loc_dicts) sb_app_add_name_keys(alts, entry, title);
    id alt_val = info[@"CFBundleAlternateNames"];
    if ([alt_val isKindOfClass:[NSArray class]]) {
        for (id x in (NSArray *)alt_val) sb_app_add_alt(alts, x, title, false);
    } else if ([alt_val isKindOfClass:[NSString class]]) {
        sb_app_add_alt(alts, alt_val, title, false);
    }
    return [[alts componentsJoinedByString:@"|"] stringByReplacingOccurrencesOfString:@"\t" withString:@" "];
}

static inline NSString *sb_app_collect_alts(NSString *app_path,
                                            NSDictionary *info,
                                            NSString *stem,
                                            NSArray<NSString *> *preferred_langs) {
    return sb_app_resolve_names(app_path, info, stem, preferred_langs, NULL, NULL);
}
