static void test_catalog_count_changed(void *ctx, const uint8_t *path, uint32_t len) {
    (void)path;
    (void)len;
    (*(uint32_t *)ctx)++;
}

static NSArray<NSString *> *test_catalog_find_row(NSString *tsv, NSString *app_path) {
    for (NSString *line in [tsv componentsSeparatedByString:@"\n"]) {
        if (line.length == 0) continue;
        NSArray<NSString *> *cols = [line componentsSeparatedByString:@"\t"];
        if (cols.count >= 11 && [cols[0] isEqualToString:app_path]) return cols;
    }
    return nil;
}

// #1798: preferred localized app titles replace an unrenamed stem while keeping the stem searchable,
// preserving path/identifier identity, upgrading v2 cache rows, and refreshing on language change.
static void test_localized_app_titles(NSString *tmp_root) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *root = [tmp_root stringByAppendingPathComponent:@"LocalizedTitles"];
    NSString *emptyCore = [root stringByAppendingPathComponent:@"CoreServices"];
    NSString *apps = [root stringByAppendingPathComponent:@"Applications"];
    NSString *cache = [root stringByAppendingPathComponent:@"catalog.tsv"];
    const char *cacheC = cache.fileSystemRepresentation;
    SEC_CHECK([fm createDirectoryAtPath:emptyCore withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createDirectoryAtPath:apps withIntermediateDirectories:YES attributes:nil error:nil]);

    void (^makeLocApp)(NSString *, NSDictionary *, NSDictionary *) =
        ^(NSString *appPath, NSDictionary *plist, NSDictionary *loctable) {
            NSString *res = [appPath stringByAppendingPathComponent:@"Contents/Resources"];
            SEC_CHECK([fm createDirectoryAtPath:res withIntermediateDirectories:YES attributes:nil error:nil]);
            SEC_CHECK([plist writeToFile:[appPath stringByAppendingPathComponent:@"Contents/Info.plist"] atomically:YES]);
            if (loctable) {
                SEC_CHECK([loctable writeToFile:[res stringByAppendingPathComponent:@"InfoPlist.loctable"] atomically:YES]);
            }
        };

    NSString *findMy = [apps stringByAppendingPathComponent:@"FindMy.app"];
    makeLocApp(findMy, @{
        @"CFBundleIdentifier": @"com.apple.findmy",
        @"CFBundleDisplayName": @"FindMy",
        @"CFBundleName": @"FindMy",
        @"CFBundleDevelopmentRegion": @"en",
    }, @{
        @"LocProvenance": @{@"en": @1},
        @"en": @{@"CFBundleDisplayName": @"Find My", @"CFBundleName": @"Find My"},
        @"de": @{@"CFBundleDisplayName": @"Wo ist?"},
    });

    NSString *renamed = [apps stringByAppendingPathComponent:@"My FindMy.app"];
    makeLocApp(renamed, @{
        @"CFBundleIdentifier": @"com.example.findmy-copy",
        @"CFBundleDisplayName": @"FindMy",
        @"CFBundleName": @"FindMy",
    }, @{
        @"en": @{@"CFBundleDisplayName": @"Find My"},
        @"de": @{@"CFBundleDisplayName": @"Wo ist?"},
    });

    NSString *faceTime = [apps stringByAppendingPathComponent:@"FaceTime.app"];
    makeLocApp(faceTime, @{
        @"CFBundleIdentifier": @"com.apple.FaceTime",
        @"CFBundleDisplayName": @"FaceTime",
    }, @{
        @"en": @{@"CFBundleDisplayName": @"FaceTime", @"CFBundleName": @"FaceTime"},
    });

    NSString *nameOnly = [apps stringByAppendingPathComponent:@"NameOnly.app"];
    makeLocApp(nameOnly, @{
        @"CFBundleIdentifier": @"com.example.nameonly",
        @"CFBundleName": @"NameOnly",
    }, @{
        @"en": @{@"CFBundleName": @"Name Only"},
    });

    NSString *settings = [apps stringByAppendingPathComponent:@"System Settings.app"];
    makeLocApp(settings, @{
        @"CFBundleIdentifier": @"com.example.settings",
        @"CFBundleDisplayName": @"System Settings",
        @"CFBundleName": @"System Settings",
        @"CFBundleDevelopmentRegion": @"en",
        @"CFBundleAlternateNames": @[@"Settings"],
    }, @{
        @"de": @{@"CFBundleDisplayName": @"System\u00ADeinstellungen"},
    });

    NSString *notes = [apps stringByAppendingPathComponent:@"Notes.app"];
    makeLocApp(notes, @{
        @"CFBundleIdentifier": @"com.example.notes",
        @"CFBundleName": @"Notes",
        @"CFBundleDevelopmentRegion": @"en",
    }, nil);
    NSString *notesDe = [notes stringByAppendingPathComponent:@"Contents/Resources/de.lproj"];
    SEC_CHECK([fm createDirectoryAtPath:notesDe withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([@"\"CFBundleDisplayName\" = \"Notizen\";\n"
               writeToFile:[notesDe stringByAppendingPathComponent:@"InfoPlist.strings"]
                atomically:YES encoding:NSUTF8StringEncoding error:nil]);

    char findMyCanon[PATH_MAX];
    SEC_CHECK(realpath(findMy.fileSystemRepresentation, findMyCanon) != NULL);
    NSString *findMyCanonStr = [NSString stringWithUTF8String:findMyCanon];
    NSArray *roots = @[@[apps, @2]];
    NSString *(^runScan)(NSArray<NSString *> *, uint32_t *) = ^(NSArray<NSString *> *langs, uint32_t *changed) {
        uint8_t buf[16384];
        *changed = 0;
        uint64_t n = scan_app_roots_for_langs(emptyCore, roots, nil, NO, langs,
                                              (const uint8_t *)cacheC, strlen(cacheC), 0,
                                              buf, sizeof(buf), test_catalog_count_changed, changed);
        return [[NSString alloc] initWithBytes:buf length:n encoding:NSUTF8StringEncoding];
    };

    // Cold scan (en-US) followed by a warm cache hit.
    for (int pass = 0; pass < 2; pass++) {
        uint32_t changed = 0;
        NSString *tsv = runScan(@[@"en-US"], &changed);
        SEC_CHECK(changed == (pass == 0 ? 6u : 0u));
        NSArray<NSString *> *fmRow = test_catalog_find_row(tsv, findMy);
        SEC_CHECK(fmRow != nil);
        SEC_CHECK([fmRow[1] isEqualToString:findMyCanonStr]);
        SEC_CHECK([fmRow[3] isEqualToString:@"com.apple.findmy"]);
        SEC_CHECK([fmRow[4] isEqualToString:@"Find My"]);
        SEC_CHECK([fmRow[5] isEqualToString:@"FindMy"]);

        NSArray<NSString *> *renRow = test_catalog_find_row(tsv, renamed);
        SEC_CHECK([renRow[4] isEqualToString:@"My FindMy"]);
        SEC_CHECK([renRow[5] isEqualToString:@"FindMy|Find My"]);

        NSArray<NSString *> *ftRow = test_catalog_find_row(tsv, faceTime);
        SEC_CHECK([ftRow[4] isEqualToString:@"FaceTime"]);
        SEC_CHECK([ftRow[5] isEqualToString:@""]);

        NSArray<NSString *> *noRow = test_catalog_find_row(tsv, nameOnly);
        SEC_CHECK([noRow[4] isEqualToString:@"Name Only"]);
        SEC_CHECK([noRow[5] isEqualToString:@"NameOnly"]);

        NSArray<NSString *> *stRow = test_catalog_find_row(tsv, settings);
        SEC_CHECK([stRow[4] isEqualToString:@"System Settings"]);
        SEC_CHECK([stRow[5] isEqualToString:@"Settings"]);

        NSArray<NSString *> *ntRow = test_catalog_find_row(tsv, notes);
        SEC_CHECK([ntRow[4] isEqualToString:@"Notes"]);
        SEC_CHECK([ntRow[5] isEqualToString:@""]);
    }

    // Old v2/v3/v4 catalog rows with the exact same fingerprint upgrade automatically without a reset.
    NSString *v5Cache = [NSString stringWithContentsOfFile:cache encoding:NSUTF8StringEncoding error:nil];
    SEC_CHECK([v5Cache hasPrefix:@"# switchblade-catalog v5\n"]);
    for (NSString *oldHdr in @[@"# switchblade-catalog v2\n", @"# switchblade-catalog v3\n", @"# switchblade-catalog v4\n"]) {
        NSString *stale = [v5Cache stringByReplacingOccurrencesOfString:@"# switchblade-catalog v5\n"
                                                             withString:oldHdr];
        stale = [stale stringByReplacingOccurrencesOfString:@"\tcom.apple.findmy\tFind My\tFindMy\t"
                                                 withString:@"\tcom.apple.findmy\tFindMy\tFind My\t"];
        SEC_CHECK([stale writeToFile:cache atomically:YES encoding:NSUTF8StringEncoding error:nil]);
        uint32_t changed = 0;
        NSString *tsv = runScan(@[@"en-US"], &changed);
        SEC_CHECK(changed == 6u);
        NSArray<NSString *> *fmRow = test_catalog_find_row(tsv, findMy);
        SEC_CHECK([fmRow[4] isEqualToString:@"Find My"]);
        SEC_CHECK([fmRow[5] isEqualToString:@"FindMy"]);
        NSString *upgraded = [NSString stringWithContentsOfFile:cache encoding:NSUTF8StringEncoding error:nil];
        SEC_CHECK([upgraded hasPrefix:@"# switchblade-catalog v5\n"]);
        SEC_CHECK([upgraded containsString:@"\tcom.apple.findmy\tFind My\tFindMy\t"]);
    }

    // Bilingual user preferring English first keeps base-language titles when en is absent from the table.
    {
        uint32_t changed = 0;
        NSString *tsv = runScan(@[@"en-US", @"de-DE"], &changed);
        SEC_CHECK(changed == 6u);
        NSArray<NSString *> *stRow = test_catalog_find_row(tsv, settings);
        SEC_CHECK([stRow[4] isEqualToString:@"System Settings"]);
        SEC_CHECK([stRow[5] isEqualToString:@"Systemeinstellungen|Settings"]);
        NSArray<NSString *> *ntRow = test_catalog_find_row(tsv, notes);
        SEC_CHECK([ntRow[4] isEqualToString:@"Notes"]);
        SEC_CHECK([ntRow[5] isEqualToString:@"Notizen"]);
    }

    // Language change to German updates localized titles (including soft-hyphen stripping and .lproj),
    // then hits the cache on the next scan.
    for (int pass = 0; pass < 2; pass++) {
        uint32_t changed = 0;
        NSString *tsv = runScan(@[@"de-DE", @"en-US"], &changed);
        SEC_CHECK(changed == (pass == 0 ? 6u : 0u));
        NSArray<NSString *> *fmRow = test_catalog_find_row(tsv, findMy);
        SEC_CHECK([fmRow[4] isEqualToString:@"Wo ist?"]);
        SEC_CHECK([fmRow[5] isEqualToString:@"FindMy"]);
        NSArray<NSString *> *renRow = test_catalog_find_row(tsv, renamed);
        SEC_CHECK([renRow[4] isEqualToString:@"My FindMy"]);
        SEC_CHECK([renRow[5] isEqualToString:@"FindMy|Wo ist?"]);
        NSArray<NSString *> *stRow = test_catalog_find_row(tsv, settings);
        SEC_CHECK([stRow[4] isEqualToString:@"Systemeinstellungen"]);
        SEC_CHECK([stRow[5] isEqualToString:@"System Settings|Settings"]);
        NSArray<NSString *> *ntRow = test_catalog_find_row(tsv, notes);
        SEC_CHECK([ntRow[4] isEqualToString:@"Notizen"]);
        SEC_CHECK([ntRow[5] isEqualToString:@"Notes"]);
    }

    // Unmatched language falls back cleanly to the stem without splitting capitals.
    {
        uint32_t changed = 0;
        NSString *tsv = runScan(@[@"ja-JP"], &changed);
        SEC_CHECK(changed == 6u);
        NSArray<NSString *> *fmRow = test_catalog_find_row(tsv, findMy);
        SEC_CHECK([fmRow[4] isEqualToString:@"FindMy"]);
        SEC_CHECK([fmRow[5] isEqualToString:@""]);
        NSArray<NSString *> *ftRow = test_catalog_find_row(tsv, faceTime);
        SEC_CHECK([ftRow[4] isEqualToString:@"FaceTime"]);
        SEC_CHECK([ftRow[5] isEqualToString:@""]);
    }
}

// #2042: cached scans must refresh titles when a symlink is renamed or localization files change
// in place, while keeping unchanged sibling apps as cache hits.
static void test_catalog_title_invalidation(NSString *tmp_root) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *root = [tmp_root stringByAppendingPathComponent:@"TitleInvalidation"];
    NSString *emptyCore = [root stringByAppendingPathComponent:@"CoreServices"];
    NSString *apps = [root stringByAppendingPathComponent:@"Applications"];
    NSString *cache = [root stringByAppendingPathComponent:@"catalog.tsv"];
    const char *cacheC = cache.fileSystemRepresentation;
    SEC_CHECK([fm createDirectoryAtPath:emptyCore withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createDirectoryAtPath:apps withIntermediateDirectories:YES attributes:nil error:nil]);

    // Malformed cached localization dependency tokens must fail closed to a cache miss.
    uint64_t badFp = 0;
    SEC_CHECK(!sb_app_loc_deps_fingerprint(apps, true, @"../escape", &badFp));
    SEC_CHECK(!sb_app_loc_deps_fingerprint(apps, true, @"en/sub", &badFp));
    SEC_CHECK(!sb_app_loc_deps_fingerprint(apps, true, @".hidden", &badFp));
    SEC_CHECK(!sb_app_loc_deps_fingerprint(apps, true, @"en|", &badFp));

    void (^writePlist)(NSString *, NSDictionary *, BOOL) = ^(NSString *appPath, NSDictionary *plist, BOOL atomic) {
        NSString *contents = [appPath stringByAppendingPathComponent:@"Contents"];
        SEC_CHECK([fm createDirectoryAtPath:contents withIntermediateDirectories:YES attributes:nil error:nil]);
        SEC_CHECK([plist writeToFile:[contents stringByAppendingPathComponent:@"Info.plist"] atomically:atomic]);
    };

    // Unchanged sibling verifies warm-scan cache hits when another app is invalidated.
    NSString *steady = [apps stringByAppendingPathComponent:@"Steady.app"];
    writePlist(steady, @{@"CFBundleIdentifier": @"com.example.steady", @"CFBundleName": @"Steady"}, YES);

    // Symlink target sits outside Applications so renaming the link leaves canonical metadata intact.
    NSString *target = [root stringByAppendingPathComponent:@"Target.app"];
    writePlist(target, @{@"CFBundleIdentifier": @"com.example.target", @"CFBundleName": @"Target"}, YES);
    NSString *linkAlpha = [apps stringByAppendingPathComponent:@"Alpha.app"];
    NSString *linkBeta = [apps stringByAppendingPathComponent:@"Beta.app"];
    SEC_CHECK([fm createSymbolicLinkAtPath:linkAlpha withDestinationPath:@"../Target.app" error:nil]);

    // App with an existing en.lproj/InfoPlist.strings file.
    NSString *local = [apps stringByAppendingPathComponent:@"Local.app"];
    writePlist(local, @{@"CFBundleIdentifier": @"com.example.local", @"CFBundleName": @"Local"}, YES);
    NSString *localEn = [local stringByAppendingPathComponent:@"Contents/Resources/en.lproj"];
    SEC_CHECK([fm createDirectoryAtPath:localEn withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *localStrings = [localEn stringByAppendingPathComponent:@"InfoPlist.strings"];
    SEC_CHECK([@"\"CFBundleDisplayName\" = \"Start\";\n"
               writeToFile:localStrings atomically:YES encoding:NSUTF8StringEncoding error:nil]);

    // App with an InfoPlist.loctable file (for in-place edits that keep Resources mtime unchanged).
    NSString *table = [apps stringByAppendingPathComponent:@"Table.app"];
    writePlist(table, @{@"CFBundleIdentifier": @"com.example.table", @"CFBundleName": @"Table"}, YES);
    NSString *tableRes = [table stringByAppendingPathComponent:@"Contents/Resources"];
    SEC_CHECK([fm createDirectoryAtPath:tableRes withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *tableLt = [tableRes stringByAppendingPathComponent:@"InfoPlist.loctable"];
    SEC_CHECK([(@{@"en": @{@"CFBundleDisplayName": @"One"}}) writeToFile:tableLt atomically:YES]);

    // App with an initially empty en.lproj folder whose InfoPlist.strings appears later.
    NSString *late = [apps stringByAppendingPathComponent:@"Late.app"];
    writePlist(late, @{@"CFBundleIdentifier": @"com.example.late", @"CFBundleName": @"Late"}, YES);
    NSString *lateEn = [late stringByAppendingPathComponent:@"Contents/Resources/en.lproj"];
    SEC_CHECK([fm createDirectoryAtPath:lateEn withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *lateStrings = [lateEn stringByAppendingPathComponent:@"InfoPlist.strings"];

    NSArray *roots = @[@[apps, @3]];
    NSString *(^scan)(uint64_t, uint32_t *) = ^(uint64_t ignoreCache, uint32_t *changed) {
        uint8_t buf[16384];
        *changed = 0;
        uint64_t n = scan_app_roots_for_langs(emptyCore, roots, nil, NO, @[@"en"],
                                              (const uint8_t *)cacheC, strlen(cacheC), ignoreCache,
                                              buf, sizeof(buf), test_catalog_count_changed, changed);
        return [[NSString alloc] initWithBytes:buf length:n encoding:NSUTF8StringEncoding];
    };

    // Cold scan populates all 5 rows; immediate rescan hits the cache for every app.
    for (int pass = 0; pass < 2; pass++) {
        uint32_t changed = 0;
        NSString *tsv = scan(0, &changed);
        SEC_CHECK(changed == (pass == 0 ? 5u : 0u));
        SEC_CHECK([test_catalog_find_row(tsv, linkAlpha)[4] isEqualToString:@"Alpha"]);
        SEC_CHECK([test_catalog_find_row(tsv, linkAlpha)[5] isEqualToString:@"Target"]);
        SEC_CHECK([test_catalog_find_row(tsv, local)[4] isEqualToString:@"Start"]);
        SEC_CHECK([test_catalog_find_row(tsv, local)[5] isEqualToString:@"Local"]);
        SEC_CHECK([test_catalog_find_row(tsv, table)[4] isEqualToString:@"One"]);
        SEC_CHECK([test_catalog_find_row(tsv, late)[4] isEqualToString:@"Late"]);
    }

    // 1. Renaming a symlink updates the launch path and title while preserving the identifier.
    SEC_CHECK([fm moveItemAtPath:linkAlpha toPath:linkBeta error:nil]);
    for (int pass = 0; pass < 3; pass++) {
        uint32_t changed = 0;
        NSString *tsv = scan(pass == 1 ? 1u : 0u, &changed);
        SEC_CHECK(changed == (pass == 0 ? 1u : 0u));
        SEC_CHECK(test_catalog_find_row(tsv, linkAlpha) == nil);
        NSArray<NSString *> *row = test_catalog_find_row(tsv, linkBeta);
        SEC_CHECK([row[3] isEqualToString:@"com.example.target"]);
        SEC_CHECK([row[4] isEqualToString:@"Beta"]);
        SEC_CHECK([row[5] isEqualToString:@"Target"]);
    }

    // 2. Same-length in-place overwrite of en.lproj/InfoPlist.strings refreshes only Local.app.
    SEC_CHECK([@"\"CFBundleDisplayName\" = \"After\";\n"
               writeToFile:localStrings atomically:NO encoding:NSUTF8StringEncoding error:nil]);
    for (int pass = 0; pass < 3; pass++) {
        uint32_t changed = 0;
        NSString *tsv = scan(pass == 1 ? 1u : 0u, &changed);
        SEC_CHECK(changed == (pass == 0 ? 1u : 0u));
        NSArray<NSString *> *row = test_catalog_find_row(tsv, local);
        SEC_CHECK([row[3] isEqualToString:@"com.example.local"]);
        SEC_CHECK([row[4] isEqualToString:@"After"]);
        SEC_CHECK([row[5] isEqualToString:@"Local"]);
    }

    // 3. Same-length in-place overwrite of InfoPlist.loctable refreshes only Table.app.
    SEC_CHECK([(@{@"en": @{@"CFBundleDisplayName": @"Two"}}) writeToFile:tableLt atomically:NO]);
    for (int pass = 0; pass < 2; pass++) {
        uint32_t changed = 0;
        NSString *tsv = scan(0, &changed);
        SEC_CHECK(changed == (pass == 0 ? 1u : 0u));
        NSArray<NSString *> *row = test_catalog_find_row(tsv, table);
        SEC_CHECK([row[4] isEqualToString:@"Two"]);
        SEC_CHECK([row[5] isEqualToString:@"Table"]);
    }

    // 4. Adding InfoPlist.strings inside an existing empty en.lproj refreshes only Late.app.
    SEC_CHECK([@"\"CFBundleDisplayName\" = \"Arrived\";\n"
               writeToFile:lateStrings atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    for (int pass = 0; pass < 2; pass++) {
        uint32_t changed = 0;
        NSString *tsv = scan(0, &changed);
        SEC_CHECK(changed == (pass == 0 ? 1u : 0u));
        NSArray<NSString *> *row = test_catalog_find_row(tsv, late);
        SEC_CHECK([row[4] isEqualToString:@"Arrived"]);
        SEC_CHECK([row[5] isEqualToString:@"Late"]);
    }

    // 5. In-place Info.plist edit refreshes only Steady.app.
    writePlist(steady, @{
        @"CFBundleIdentifier": @"com.example.steady",
        @"CFBundleName": @"Steady",
        @"CFBundleDisplayName": @"Steady Pro",
    }, NO);
    for (int pass = 0; pass < 2; pass++) {
        uint32_t changed = 0;
        NSString *tsv = scan(0, &changed);
        SEC_CHECK(changed == (pass == 0 ? 1u : 0u));
        NSArray<NSString *> *row = test_catalog_find_row(tsv, steady);
        SEC_CHECK([row[4] isEqualToString:@"Steady"]);
        SEC_CHECK([row[5] isEqualToString:@"Steady Pro"]);
    }
}

// #2155: cached scans keep renamed app titles longer than 120 UTF-8 bytes and upgrade truncated v4 rows.
static void test_catalog_long_renamed_title(NSString *tmp_root) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *root = [tmp_root stringByAppendingPathComponent:@"LongTitles"];
    NSString *emptyCore = [root stringByAppendingPathComponent:@"CoreServices"];
    NSString *apps = [root stringByAppendingPathComponent:@"Applications"];
    NSString *cache = [root stringByAppendingPathComponent:@"catalog.tsv"];
    const char *cacheC = cache.fileSystemRepresentation;
    SEC_CHECK([fm createDirectoryAtPath:emptyCore withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createDirectoryAtPath:apps withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *stem120 = [[@"" stringByPaddingToLength:38 withString:@"日" startingAtIndex:0] stringByAppendingString:@"Suffix"];
    NSString *stem132 = [[@"" stringByPaddingToLength:42 withString:@"日" startingAtIndex:0] stringByAppendingString:@"Suffix"];
    SEC_CHECK([stem120 lengthOfBytesUsingEncoding:NSUTF8StringEncoding] == 120u &&
              [stem132 lengthOfBytesUsingEncoding:NSUTF8StringEncoding] == 132u);
    NSString *app120 = [apps stringByAppendingPathComponent:[stem120 stringByAppendingString:@".app"]];
    NSString *app132 = [apps stringByAppendingPathComponent:[stem132 stringByAppendingString:@".app"]];
    for (NSArray<NSString *> *spec in @[@[app120, @"com.example.long120"], @[app132, @"com.example.long132"]]) {
        NSString *contents = [spec[0] stringByAppendingPathComponent:@"Contents"];
        SEC_CHECK([fm createDirectoryAtPath:contents withIntermediateDirectories:YES attributes:nil error:nil]);
        NSDictionary *pl = @{@"CFBundleIdentifier": spec[1], @"CFBundleName": @"Helper"};
        SEC_CHECK([pl writeToFile:[contents stringByAppendingPathComponent:@"Info.plist"] atomically:YES]);
    }

    NSString *(^scan)(uint64_t, uint32_t *) = ^(uint64_t force, uint32_t *changed) {
        uint8_t buf[16384];
        *changed = 0;
        uint64_t n = scan_app_roots_for_langs(emptyCore, @[@[apps, @3]], nil, NO, @[@"en"],
                                              (const uint8_t *)cacheC, strlen(cacheC), force,
                                              buf, sizeof(buf), test_catalog_count_changed, changed);
        return [[NSString alloc] initWithBytes:buf length:n encoding:NSUTF8StringEncoding];
    };
    const uint64_t forces[4] = {0, 0, 1, 0};
    for (int pass = 0; pass < 4; pass++) {
        uint32_t changed = 0;
        NSString *tsv = scan(forces[pass], &changed);
        SEC_CHECK(changed == (pass == 0 ? 2u : 0u));
        SEC_CHECK([test_catalog_find_row(tsv, app120)[4] isEqualToString:stem120]);
        SEC_CHECK([test_catalog_find_row(tsv, app132)[4] isEqualToString:stem132]);
    }
    // A stale v4 cache holding a 120-byte truncated title upgrades to v5 and restores the full stem.
    NSString *stale = [[NSString stringWithContentsOfFile:cache encoding:NSUTF8StringEncoding error:nil]
        stringByReplacingOccurrencesOfString:@"# switchblade-catalog v5\n" withString:@"# switchblade-catalog v4\n"];
    stale = [stale stringByReplacingOccurrencesOfString:[NSString stringWithFormat:@"\t%@\t", stem132]
        withString:[NSString stringWithFormat:@"\t%@\t", g2_tsv_field_ns(stem132, 120)]];
    SEC_CHECK([stale writeToFile:cache atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    for (int pass = 0; pass < 2; pass++) {
        uint32_t changed = 0;
        NSString *tsv = scan(0, &changed);
        SEC_CHECK(changed == (pass == 0 ? 2u : 0u));
        SEC_CHECK([test_catalog_find_row(tsv, app132)[4] isEqualToString:stem132]);
    }
}

// Exercise the production scanner without enumerating installed or running applications.
static void test_finder_catalog(NSString *tmp_root) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *core = [tmp_root stringByAppendingPathComponent:@"CoreServices"];
    NSString *apps = [tmp_root stringByAppendingPathComponent:@"Applications"];
    NSString *finder = [core stringByAppendingPathComponent:@"Finder.app"];
    NSString *contents = [finder stringByAppendingPathComponent:@"Contents"];
    NSString *resources = [contents stringByAppendingPathComponent:@"Resources"];
    NSString *cache = [tmp_root stringByAppendingPathComponent:@"catalog.tsv"];
    const char *path = cache.fileSystemRepresentation;
    uint8_t buf[8192];

    SEC_CHECK([fm createDirectoryAtPath:[core stringByAppendingPathComponent:@"Dock.app"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK(scan_app_roots(core, @[], nil, NO, NULL, 0, 0, buf, sizeof(buf), NULL, NULL) == 0);
    SEC_CHECK([fm createDirectoryAtPath:resources withIntermediateDirectories:YES attributes:nil error:nil]);
    NSDictionary *info = @{@"CFBundleIdentifier": @"com.apple.finder", @"CFBundleIconFile": @"Finder.icns"};
    SEC_CHECK([info writeToFile:[contents stringByAppendingPathComponent:@"Info.plist"] atomically:YES]);
    SEC_CHECK([fm createFileAtPath:[resources stringByAppendingPathComponent:@"Finder.icns"] contents:nil attributes:nil]);
    SEC_CHECK([fm createDirectoryAtPath:apps withIntermediateDirectories:YES attributes:nil error:nil]);

    // Cold start with no Applications roots, then a cached refresh and a manual reload with a link.
    char canonical[PATH_MAX];
    SEC_CHECK(realpath(finder.fileSystemRepresentation, canonical) != NULL);
    NSString *prefix = [NSString stringWithFormat:@"%@\t%s\t%@\tcom.apple.finder\tFinder\t\t\t1\t1\t0\t",
                        finder, canonical, core];
    for (int pass = 0; pass < 3; pass++) {
        if (pass == 1) {
            SEC_CHECK([fm fileExistsAtPath:cache]);
            SEC_CHECK([fm createSymbolicLinkAtPath:[apps stringByAppendingPathComponent:@"Alias.app"]
                               withDestinationPath:finder error:nil]);
        }
        NSArray *roots = pass == 0 ? @[] : @[@[apps, @3]];
        uint64_t n = scan_app_roots(core, roots, nil, NO, (const uint8_t *)path, strlen(path), pass == 2,
                                    buf, sizeof(buf), NULL, NULL);
        NSString *rows = [[NSString alloc] initWithBytes:buf length:n encoding:NSUTF8StringEncoding];
        SEC_CHECK([rows hasPrefix:prefix]);
        SEC_CHECK([rows componentsSeparatedByString:@"\n"].count == 2 && [rows hasSuffix:@"\n"]);
    }

    // Running foreground .app outside standard roots is included at priority 0, while
    // non-.app, /System/Library/, and /.Trash/ paths are ignored, and it drops once quit.
    NSString *proj = [tmp_root stringByAppendingPathComponent:@"project"];
    NSString *tool = [proj stringByAppendingPathComponent:@"Demo Tool.app"];
    NSString *toolContents = [tool stringByAppendingPathComponent:@"Contents"];
    SEC_CHECK([fm createDirectoryAtPath:toolContents withIntermediateDirectories:YES attributes:nil error:nil]);
    NSDictionary *toolInfo = @{@"CFBundleIdentifier": @"com.example.demo-tool", @"CFBundleName": @"Demo Tool"};
    SEC_CHECK([toolInfo writeToFile:[toolContents stringByAppendingPathComponent:@"Info.plist"] atomically:YES]);
    char toolCanon[PATH_MAX];
    SEC_CHECK(realpath(tool.fileSystemRepresentation, toolCanon) != NULL);
    NSString *toolCanonStr = [NSString stringWithUTF8String:toolCanon];
    NSSet<NSString *> *extras = [NSSet setWithArray:@[
        toolCanonStr,
        [NSString stringWithUTF8String:canonical],
        @"/System/Library/CoreServices/Dock.app",
        [tmp_root stringByAppendingPathComponent:@".Trash/Gone.app"],
        [proj stringByAppendingPathComponent:@"not-an-app"],
    ]];
    uint64_t en = scan_app_roots(core, @[@[apps, @3]], extras, NO, (const uint8_t *)path, strlen(path), 0,
                                 buf, sizeof(buf), NULL, NULL);
    NSString *erows = [[NSString alloc] initWithBytes:buf length:en encoding:NSUTF8StringEncoding];
    SEC_CHECK([erows componentsSeparatedByString:@"\n"].count == 3 && [erows hasSuffix:@"\n"]);
    SEC_CHECK([erows containsString:@"\tcom.example.demo-tool\tDemo Tool\t\t\t0\t0\t0\t"]);
    // Once it quits (no longer in extras), the next scan omits it.
    uint64_t qn = scan_app_roots(core, @[@[apps, @3]], nil, NO, (const uint8_t *)path, strlen(path), 0,
                                 buf, sizeof(buf), NULL, NULL);
    NSString *qrows = [[NSString alloc] initWithBytes:buf length:qn encoding:NSUTF8StringEncoding];
    SEC_CHECK([qrows componentsSeparatedByString:@"\n"].count == 2);
    SEC_CHECK(![qrows containsString:@"com.example.demo-tool"]);

    // Finder's Go destinations in Finder.app/Contents/Applications are discovered (including
    // against an existing warm cache) without recursing into subdirectories or other apps.
    NSString *finderApps = [contents stringByAppendingPathComponent:@"Applications"];
    NSString *airdrop = [finderApps stringByAppendingPathComponent:@"AirDrop.app"];
    NSString *airdropRes = [airdrop stringByAppendingPathComponent:@"Contents/Resources"];
    SEC_CHECK([fm createDirectoryAtPath:airdropRes withIntermediateDirectories:YES attributes:nil error:nil]);
    NSDictionary *airdropInfo = @{
        @"CFBundleIdentifier": @"com.apple.finder.Open-AirDrop",
        @"CFBundleDisplayName": @"AirDrop",
        @"CFBundleName": @"AirDrop",
        @"CFBundleIconFile": @"OpenAirDropAppIcon",
        @"LSUIElement": @YES,
    };
    SEC_CHECK([airdropInfo writeToFile:[airdrop stringByAppendingPathComponent:@"Contents/Info.plist"] atomically:YES]);
    SEC_CHECK([fm createFileAtPath:[airdropRes stringByAppendingPathComponent:@"OpenAirDropAppIcon.icns"]
                          contents:nil attributes:nil]);

    NSString *icloud = [finderApps stringByAppendingPathComponent:@"iCloud Drive.app"];
    NSString *icloudRes = [icloud stringByAppendingPathComponent:@"Contents/Resources"];
    SEC_CHECK([fm createDirectoryAtPath:icloudRes withIntermediateDirectories:YES attributes:nil error:nil]);
    NSDictionary *icloudInfo = @{
        @"CFBundleIdentifier": @"com.apple.finder.Open-iCloudDrive",
        @"CFBundleDisplayName": @"iCloud Drive",
        @"CFBundleName": @"iCloud Drive",
        @"CFBundleIconName": @"OpenICloudDriveAppIcon",
        @"LSUIElement": @YES,
    };
    SEC_CHECK([icloudInfo writeToFile:[icloud stringByAppendingPathComponent:@"Contents/Info.plist"] atomically:YES]);
    SEC_CHECK([fm createFileAtPath:[icloudRes stringByAppendingPathComponent:@"Assets.car"]
                          contents:nil attributes:nil]);

    // Ignored: dot-hidden entry, nested subdirectory, and another app's Contents/Applications.
    SEC_CHECK([fm createDirectoryAtPath:[finderApps stringByAppendingPathComponent:@".Hidden.app/Contents"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createDirectoryAtPath:[finderApps stringByAppendingPathComponent:@"Sub/Nested.app/Contents"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createDirectoryAtPath:[core stringByAppendingPathComponent:@"Dock.app/Contents/Applications/DockHelper.app/Contents"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *other = [apps stringByAppendingPathComponent:@"Other.app"];
    SEC_CHECK([fm createDirectoryAtPath:[other stringByAppendingPathComponent:@"Contents/Applications/Helper.app/Contents"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    NSDictionary *otherInfo = @{@"CFBundleIdentifier": @"com.example.other", @"CFBundleName": @"Other"};
    SEC_CHECK([otherInfo writeToFile:[other stringByAppendingPathComponent:@"Contents/Info.plist"] atomically:YES]);

    // A symlink in Applications must not displace the canonical Finder destination path.
    SEC_CHECK([fm createSymbolicLinkAtPath:[apps stringByAppendingPathComponent:@"AirDrop Link.app"]
                       withDestinationPath:airdrop error:nil]);

    char airdropCanon[PATH_MAX];
    char icloudCanon[PATH_MAX];
    SEC_CHECK(realpath(airdrop.fileSystemRepresentation, airdropCanon) != NULL);
    SEC_CHECK(realpath(icloud.fileSystemRepresentation, icloudCanon) != NULL);
    NSString *airdropPrefix = [NSString stringWithFormat:@"%@\t%s\t%@\tcom.apple.finder.Open-AirDrop\tAirDrop\t\t\t1\t1\t0\t",
                               airdrop, airdropCanon, finderApps];
    NSString *icloudPrefix = [NSString stringWithFormat:@"%@\t%s\t%@\tcom.apple.finder.Open-iCloudDrive\tiCloud Drive\t\t\t1\t1\t0\t",
                              icloud, icloudCanon, finderApps];

    // Pass 0: warm cache from before Finder destinations existed; pass 1: cached hit; pass 2: forced reload.
    for (int pass = 0; pass < 3; pass++) {
        uint32_t changedCount = 0;
        uint64_t fn = scan_app_roots(core, @[@[apps, @3]], nil, NO, (const uint8_t *)path, strlen(path),
                                     pass == 2, buf, sizeof(buf), test_catalog_count_changed, &changedCount);
        NSString *frows = [[NSString alloc] initWithBytes:buf length:fn encoding:NSUTF8StringEncoding];
        SEC_CHECK([frows componentsSeparatedByString:@"\n"].count == 5 && [frows hasSuffix:@"\n"]);
        SEC_CHECK([frows hasPrefix:prefix]);
        SEC_CHECK([frows containsString:airdropPrefix]);
        SEC_CHECK([frows containsString:icloudPrefix]);
        SEC_CHECK([frows containsString:@"\tcom.example.other\tOther\t\t\t3\t0\t0\t"]);
        SEC_CHECK(![frows containsString:@"AirDrop Link"]);
        SEC_CHECK(![frows containsString:@".Hidden"]);
        SEC_CHECK(![frows containsString:@"Nested"]);
        SEC_CHECK(![frows containsString:@"DockHelper"]);
        SEC_CHECK(![frows containsString:@"Helper"]);
        if (pass == 0) SEC_CHECK(changedCount == 3u);
        else SEC_CHECK(changedCount == 0u);
    }

    // Xcode's direct nested tools in Contents/Applications and Contents/Developer/Applications
    // are discovered (including renamed Xcode-beta.app installs and warm-cache upgrades), while
    // other apps, dot-hidden entries, deeper subdirectories, and nested Xcode copies are ignored.
    void (^makeApp)(NSString *, NSDictionary *) = ^(NSString *appPath, NSDictionary *plist) {
        NSString *c = [appPath stringByAppendingPathComponent:@"Contents"];
        SEC_CHECK([fm createDirectoryAtPath:c withIntermediateDirectories:YES attributes:nil error:nil]);
        SEC_CHECK([plist writeToFile:[c stringByAppendingPathComponent:@"Info.plist"] atomically:YES]);
    };

    NSString *xcode = [apps stringByAppendingPathComponent:@"Xcode.app"];
    makeApp(xcode, @{@"CFBundleIdentifier": @"com.apple.dt.Xcode", @"CFBundleName": @"Xcode"});
    NSString *homeApps = [tmp_root stringByAppendingPathComponent:@"HomeApplications"];
    NSString *xcodeBeta = [homeApps stringByAppendingPathComponent:@"Xcode-beta.app"];
    makeApp(xcodeBeta, @{@"CFBundleIdentifier": @"com.apple.dt.Xcode", @"CFBundleName": @"Xcode"});

    // Seed the cache with Xcode.app and Xcode-beta.app before their nested tools exist.
    uint8_t xbuf[16384];
    NSArray *xroots = @[@[apps, @3], @[homeApps, @1]];
    uint64_t seedN = scan_app_roots(core, xroots, nil, NO, (const uint8_t *)path, strlen(path),
                                    0, xbuf, sizeof(xbuf), NULL, NULL);
    NSString *seedRows = [[NSString alloc] initWithBytes:xbuf length:seedN encoding:NSUTF8StringEncoding];
    SEC_CHECK([seedRows componentsSeparatedByString:@"\n"].count == 7 && [seedRows hasSuffix:@"\n"]);

    NSString *xcodeApps = [xcode stringByAppendingPathComponent:@"Contents/Applications"];
    NSString *xcodeDevApps = [xcode stringByAppendingPathComponent:@"Contents/Developer/Applications"];
    NSString *deviceHub = [xcodeApps stringByAppendingPathComponent:@"DeviceHub.app"];
    NSString *instruments = [xcodeApps stringByAppendingPathComponent:@"Instruments.app"];
    NSString *simulator = [xcodeDevApps stringByAppendingPathComponent:@"Simulator.app"];
    NSString *fileMerge = [xcodeBeta stringByAppendingPathComponent:@"Contents/Applications/FileMerge.app"];
    makeApp(deviceHub, @{
        @"CFBundleIdentifier": @"com.apple.dt.Devices",
        @"CFBundleDisplayName": @"Device Hub",
        @"CFBundleName": @"DeviceHub",
    });
    makeApp(instruments, @{@"CFBundleIdentifier": @"com.apple.dt.Instruments", @"CFBundleName": @"Instruments"});
    makeApp(simulator, @{@"CFBundleIdentifier": @"com.apple.iphonesimulator", @"CFBundleName": @"Simulator"});
    makeApp(fileMerge, @{@"CFBundleIdentifier": @"com.apple.FileMerge", @"CFBundleName": @"FileMerge"});

    // Direct child claiming com.apple.dt.Xcode must not trigger a second level of descent.
    NSString *innerXcode = [xcodeApps stringByAppendingPathComponent:@"InnerXcode.app"];
    makeApp(innerXcode, @{@"CFBundleIdentifier": @"com.apple.dt.Xcode", @"CFBundleName": @"InnerXcode"});
    makeApp([innerXcode stringByAppendingPathComponent:@"Contents/Applications/TooDeep.app"],
            @{@"CFBundleIdentifier": @"com.example.too-deep", @"CFBundleName": @"TooDeep"});

    // Ignored: dot-hidden entries, deeper subdirectories, and non-Xcode Contents/Developer/Applications.
    SEC_CHECK([fm createDirectoryAtPath:[xcodeApps stringByAppendingPathComponent:@".HiddenTool.app/Contents"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createDirectoryAtPath:[xcodeApps stringByAppendingPathComponent:@"Sub/DeepTool.app/Contents"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createDirectoryAtPath:[xcodeDevApps stringByAppendingPathComponent:@".HiddenDev.app/Contents"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createDirectoryAtPath:[xcodeDevApps stringByAppendingPathComponent:@"Sub/DeepDev.app/Contents"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createDirectoryAtPath:[other stringByAppendingPathComponent:@"Contents/Developer/Applications/DevHelper.app/Contents"]
            withIntermediateDirectories:YES attributes:nil error:nil]);

    // Symlink in a lower-priority root must deduplicate against the canonical nested tool.
    SEC_CHECK([fm createSymbolicLinkAtPath:[homeApps stringByAppendingPathComponent:@"Instruments Link.app"]
                       withDestinationPath:instruments error:nil]);

    char devHubCanon[PATH_MAX], instCanon[PATH_MAX], simCanon[PATH_MAX], mergeCanon[PATH_MAX];
    SEC_CHECK(realpath(deviceHub.fileSystemRepresentation, devHubCanon) != NULL);
    SEC_CHECK(realpath(instruments.fileSystemRepresentation, instCanon) != NULL);
    SEC_CHECK(realpath(simulator.fileSystemRepresentation, simCanon) != NULL);
    SEC_CHECK(realpath(fileMerge.fileSystemRepresentation, mergeCanon) != NULL);
    NSString *devHubRow = [NSString stringWithFormat:@"%s\t%s\t%@\tcom.apple.dt.Devices\tDeviceHub\tDevice Hub\t\t3\t0\t0\t",
                           devHubCanon, devHubCanon, [[NSString stringWithUTF8String:devHubCanon] stringByDeletingLastPathComponent]];
    NSString *instRow = [NSString stringWithFormat:@"%s\t%s\t%@\tcom.apple.dt.Instruments\tInstruments\t\t\t3\t0\t0\t",
                         instCanon, instCanon, [[NSString stringWithUTF8String:instCanon] stringByDeletingLastPathComponent]];
    NSString *simRow = [NSString stringWithFormat:@"%s\t%s\t%@\tcom.apple.iphonesimulator\tSimulator\t\t\t3\t0\t0\t",
                        simCanon, simCanon, [[NSString stringWithUTF8String:simCanon] stringByDeletingLastPathComponent]];
    NSString *mergeRow = [NSString stringWithFormat:@"%s\t%s\t%@\tcom.apple.FileMerge\tFileMerge\t\t\t1\t0\t0\t",
                          mergeCanon, mergeCanon, [[NSString stringWithUTF8String:mergeCanon] stringByDeletingLastPathComponent]];

    // Pass 0: warm cache upgrade (5 new nested apps); pass 1: cached hit; pass 2: forced reload.
    for (int pass = 0; pass < 3; pass++) {
        uint32_t changedCount = 0;
        uint64_t xn = scan_app_roots(core, xroots, nil, NO, (const uint8_t *)path, strlen(path),
                                     pass == 2, xbuf, sizeof(xbuf), test_catalog_count_changed, &changedCount);
        NSString *xrows = [[NSString alloc] initWithBytes:xbuf length:xn encoding:NSUTF8StringEncoding];
        SEC_CHECK([xrows componentsSeparatedByString:@"\n"].count == 12 && [xrows hasSuffix:@"\n"]);
        SEC_CHECK([xrows containsString:devHubRow]);
        SEC_CHECK([xrows containsString:instRow]);
        SEC_CHECK([xrows containsString:simRow]);
        SEC_CHECK([xrows containsString:mergeRow]);
        SEC_CHECK([xrows containsString:@"\tcom.apple.dt.Xcode\tInnerXcode\t\t\t3\t0\t0\t"]);
        SEC_CHECK(![xrows containsString:@"TooDeep"]);
        SEC_CHECK(![xrows containsString:@".HiddenTool"]);
        SEC_CHECK(![xrows containsString:@"DeepTool"]);
        SEC_CHECK(![xrows containsString:@".HiddenDev"]);
        SEC_CHECK(![xrows containsString:@"DeepDev"]);
        SEC_CHECK(![xrows containsString:@"DevHelper"]);
        SEC_CHECK(![xrows containsString:@"DockHelper"]);
        SEC_CHECK(![xrows containsString:@"Helper"]);
        SEC_CHECK(![xrows containsString:@"Instruments Link"]);
        if (pass == 0) SEC_CHECK(changedCount == 5u);
        else SEC_CHECK(changedCount == 0u);
    }

    // #1285: localized app names from InfoPlist.loctable and <loc>.lproj/InfoPlist.strings
    // are added to alternate names (with soft hyphens stripped) without picking unmatched locales.
    NSString *locRoot = [tmp_root stringByAppendingPathComponent:@"LocalizedApps"];
    NSString *calc = [locRoot stringByAppendingPathComponent:@"Calculator.app"];
    NSString *calcRes = [calc stringByAppendingPathComponent:@"Contents/Resources"];
    SEC_CHECK([fm createDirectoryAtPath:calcRes withIntermediateDirectories:YES attributes:nil error:nil]);
    NSDictionary *calcInfo = @{@"CFBundleIdentifier": @"com.example.calc", @"CFBundleName": @"Calculator"};
    NSDictionary *calcLt = @{
        @"LocProvenance": @1,
        @"de": @{@"CFBundleDisplayName": @"Rechner", @"CFBundleName": @"Rechner"},
        @"fr": @{@"CFBundleDisplayName": @"Calculette"},
    };
    SEC_CHECK([calcLt writeToFile:[calcRes stringByAppendingPathComponent:@"InfoPlist.loctable"] atomically:YES]);
    SEC_CHECK([sb_app_collect_alts(calc, calcInfo, @"Calculator", @[@"de-DE", @"en-US"])
               isEqualToString:@"Rechner"]);
    SEC_CHECK([sb_app_collect_alts(calc, calcInfo, @"Calculator", @[@"fr-FR"])
               isEqualToString:@"Calculette"]);
    SEC_CHECK([sb_app_collect_alts(calc, calcInfo, @"Calculator", @[@"en-US"])
               isEqualToString:@""]);

    // Soft hyphen (U+00AD) in localized names is stripped, and CFBundleAlternateNames stay intact.
    NSString *prefs = [locRoot stringByAppendingPathComponent:@"System Settings.app"];
    NSString *prefsRes = [prefs stringByAppendingPathComponent:@"Contents/Resources"];
    SEC_CHECK([fm createDirectoryAtPath:prefsRes withIntermediateDirectories:YES attributes:nil error:nil]);
    NSDictionary *prefsInfo = @{
        @"CFBundleIdentifier": @"com.example.prefs",
        @"CFBundleName": @"System Settings",
        @"CFBundleAlternateNames": @[@"System Preferences", @"Settings"],
    };
    NSDictionary *prefsLt = @{@"de": @{@"CFBundleDisplayName": @"System\u00ADeinstellungen"}};
    SEC_CHECK([prefsLt writeToFile:[prefsRes stringByAppendingPathComponent:@"InfoPlist.loctable"] atomically:YES]);
    SEC_CHECK([sb_app_collect_alts(prefs, prefsInfo, @"System Settings", @[@"de"])
               isEqualToString:@"Systemeinstellungen|System Preferences|Settings"]);

    // Legacy <loc>.lproj/InfoPlist.strings fallback for apps without InfoPlist.loctable.
    NSString *notes = [locRoot stringByAppendingPathComponent:@"Notes.app"];
    NSString *notesDe = [notes stringByAppendingPathComponent:@"Contents/Resources/de.lproj"];
    SEC_CHECK([fm createDirectoryAtPath:notesDe withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([@"\"CFBundleDisplayName\" = \"Notizen\";\n"
               writeToFile:[notesDe stringByAppendingPathComponent:@"InfoPlist.strings"]
                atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    NSDictionary *notesInfo = @{@"CFBundleIdentifier": @"com.example.notes", @"CFBundleName": @"Notes"};
    SEC_CHECK([sb_app_collect_alts(notes, notesInfo, @"Notes", @[@"de-AT"]) isEqualToString:@"Notizen"]);
    SEC_CHECK([sb_app_collect_alts(notes, notesInfo, @"Notes", @[@"ja-JP"]) isEqualToString:@""]);

    // Preferred-language changes invalidate cached catalog fingerprints.
    SEC_CHECK(sb_app_lang_fingerprint(@[@"de", @"en"]) != sb_app_lang_fingerprint(@[@"en", @"de"]));
    SEC_CHECK(sb_app_lang_fingerprint(@[@"de"]) == sb_app_lang_fingerprint(@[@"de"]));

    // #1391: wrapped iOS/iPadOS apps (WrappedBundle -> Wrapper/<Name>.app/Info.plist) expose
    // their CFBundleIdentifier, CFBundleDisplayName, localized names, and running state, while
    // symlink escapes and non-regular Info.plist files fail closed.
    NSString *iosRoot = [tmp_root stringByAppendingPathComponent:@"WrappedApps"];
    NSString *macApp = [iosRoot stringByAppendingPathComponent:@"Mac Reader.app"];
    NSString *iosApp = [iosRoot stringByAppendingPathComponent:@"iPad Reader.app"];
    NSString *iosInner = [iosApp stringByAppendingPathComponent:@"Wrapper/Runner.app"];
    SEC_CHECK([fm createDirectoryAtPath:[macApp stringByAppendingPathComponent:@"Contents"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([(@{@"CFBundleIdentifier": @"com.example.macreader", @"CFBundleDisplayName": @"Journal Mac"})
               writeToFile:[macApp stringByAppendingPathComponent:@"Contents/Info.plist"] atomically:YES]);
    SEC_CHECK([fm createDirectoryAtPath:[iosInner stringByAppendingPathComponent:@"de.lproj"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    NSDictionary *iosInfo = @{@"CFBundleIdentifier": @"com.example.ipadreader", @"CFBundleDisplayName": @"Journal iPad"};
    SEC_CHECK([iosInfo writeToFile:[iosInner stringByAppendingPathComponent:@"Info.plist"] atomically:YES]);
    SEC_CHECK([@"\"CFBundleDisplayName\" = \"Tagebuch\";\n"
               writeToFile:[iosInner stringByAppendingPathComponent:@"de.lproj/InfoPlist.strings"]
                atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:[iosApp stringByAppendingPathComponent:@"WrappedBundle"]
                       withDestinationPath:@"Wrapper/Runner.app" error:nil]);

    // Adversarial wrapped layouts: traversal, absolute target, and symlinked Info.plist.
    NSString *outside = [tmp_root stringByAppendingPathComponent:@"Outside.app"];
    SEC_CHECK([fm createDirectoryAtPath:outside withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *outsidePlist = [outside stringByAppendingPathComponent:@"Info.plist"];
    SEC_CHECK([(@{@"CFBundleIdentifier": @"com.example.escaped", @"CFBundleDisplayName": @"Escaped"})
               writeToFile:outsidePlist atomically:YES]);

    NSString *escRel = [iosRoot stringByAppendingPathComponent:@"EscapeRel.app"];
    SEC_CHECK([fm createDirectoryAtPath:[escRel stringByAppendingPathComponent:@"Wrapper"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:[escRel stringByAppendingPathComponent:@"WrappedBundle"]
                       withDestinationPath:@"../../Outside.app" error:nil]);

    NSString *escAbs = [iosRoot stringByAppendingPathComponent:@"EscapeAbs.app"];
    SEC_CHECK([fm createDirectoryAtPath:[escAbs stringByAppendingPathComponent:@"Wrapper"]
            withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:[escAbs stringByAppendingPathComponent:@"WrappedBundle"]
                       withDestinationPath:outside error:nil]);

    NSString *escPlist = [iosRoot stringByAppendingPathComponent:@"EscapePlist.app"];
    NSString *escPlistInner = [escPlist stringByAppendingPathComponent:@"Wrapper/Bad.app"];
    SEC_CHECK([fm createDirectoryAtPath:escPlistInner withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:[escPlistInner stringByAppendingPathComponent:@"Info.plist"]
                       withDestinationPath:outsidePlist error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:[escPlist stringByAppendingPathComponent:@"WrappedBundle"]
                       withDestinationPath:@"Wrapper/Bad.app" error:nil]);

    NSString *iosCache = [tmp_root stringByAppendingPathComponent:@"wrapped.cache"];
    const char *iosCacheC = iosCache.fileSystemRepresentation;
    NSSet<NSString *> *prevBids = nil;
    if (!running_apps_lock) running_apps_lock = [NSObject new];
    @synchronized (running_apps_lock) {
        prevBids = g_run_bids;
        g_run_bids = [NSSet setWithArray:@[@"com.example.macreader", @"com.example.ipadreader"]];
    }
    for (int pass = 0; pass < 2; pass++) {
        uint8_t ibuf[8192];
        uint32_t ichanged = 0;
        uint64_t in = scan_app_roots(iosRoot, @[@[iosRoot, @3]], nil, NO,
                                     (const uint8_t *)iosCacheC, strlen(iosCacheC), 0,
                                     ibuf, sizeof(ibuf), test_catalog_count_changed, &ichanged);
        NSString *irows = [[NSString alloc] initWithBytes:ibuf length:in encoding:NSUTF8StringEncoding];
        SEC_CHECK([irows containsString:@"\tcom.example.macreader\tMac Reader\tJournal Mac\t\t3\t0\t1\t"]);
        SEC_CHECK([irows containsString:@"\tcom.example.ipadreader\tiPad Reader\tJournal iPad"]);
        SEC_CHECK([irows containsString:@"\t3\t0\t1\t"]);
        BOOL iosRunning = NO;
        for (NSString *row in [irows componentsSeparatedByString:@"\n"]) {
            NSArray<NSString *> *cols = [row componentsSeparatedByString:@"\t"];
            if (cols.count > 9 && [cols[4] isEqualToString:@"iPad Reader"]) {
                iosRunning = [cols[3] isEqualToString:@"com.example.ipadreader"] &&
                             [cols[5] hasPrefix:@"Journal iPad"] &&
                             [cols[9] isEqualToString:@"1"];
            }
        }
        SEC_CHECK(iosRunning);
        SEC_CHECK(![irows containsString:@"com.example.escaped"]);
        SEC_CHECK(![irows containsString:@"Escaped"]);
        if (pass == 1) SEC_CHECK(ichanged == 0u);
    }
    @synchronized (running_apps_lock) { g_run_bids = prevBids; }

    SEC_CHECK([sb_app_collect_alts(iosApp, iosInfo, @"iPad Reader", @[@"de-DE"])
               isEqualToString:@"Journal iPad|Tagebuch"]);

    test_localized_app_titles(tmp_root);
    test_catalog_title_invalidation(tmp_root);
    test_catalog_long_renamed_title(tmp_root);
}
