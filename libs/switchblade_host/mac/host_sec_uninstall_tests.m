// An inert stand-in for NSRunningApplication. No process or Apple event.
@interface SBQuitFixture : NSObject
@property(copy) NSString *bundleIdentifier;
@property(copy) NSURL *bundleURL;
@property BOOL acceptsQuit;
@property BOOL exitsOnQuit;
@property(getter=isTerminated) BOOL terminated;
@property NSUInteger requests;
@end
@implementation SBQuitFixture
- (BOOL)terminate {
    self.requests++;
    self.terminated = self.exitsOnQuit;
    return self.acceptsQuit;
}
@end

static void test_uninstall_quit(NSString *app, NSString *bid) {
    SBUninstallPlan *p = [SBUninstallPlan new];
    p.app = app;
    p.bid = bid;
    SBQuitFixture *target = [SBQuitFixture new];
    target.bundleIdentifier = bid;
    target.bundleURL = [NSURL fileURLWithPath:@"/Other/Sample.app"];
    NSArray *live = @[target];
    p.running = @[];
    SEC_CHECK(!uninstall_quit(p, @[], 0).length);
    SEC_CHECK(uninstall_quit(p, live, 0).length); // launched after scan
    p.running = live;
    SEC_CHECK(uninstall_quit(p, live, 0).length); // another copy
    target.bundleURL = [NSURL fileURLWithPath:app];
    SEC_CHECK(uninstall_quit(p, @[], 0).length); // exit not verified
    NSArray *replacement = @[[SBQuitFixture new]];
    SEC_CHECK(uninstall_quit(p, replacement, 0).length);
    SEC_CHECK(uninstall_quit(p, [live arrayByAddingObjectsFromArray:replacement], 0).length);
    SEC_CHECK(target.requests == 0);
    SEC_CHECK(uninstall_quit(p, live, 0).length && target.requests == 1); // refused
    target.acceptsQuit = YES;
    SEC_CHECK(uninstall_quit(p, live, 0).length && target.requests == 2); // cancelled / still saving
    target.exitsOnQuit = YES;
    SEC_CHECK(!uninstall_quit(p, live, 1).length && target.requests == 3);
    SEC_CHECK(!uninstall_quit(p, @[], 0).length && target.requests == 3);
}

// Synthetic only. Exercise discovery and planning, never Trash or NSTask.
static void test_uninstall_safety_gates(NSString *tmp_root) {
    // A suffix is meaningful only inside its own folder. Never trust a
    // helper prefix, team prefix, shared group or exact display name.
    NSString *bid = @"com.example.sample";
    SEC_CHECK(uninstall_matches_bundle_id(bid, bid, @"Caches"));
    SEC_CHECK(uninstall_matches_bundle_id(@"com.example.sample.plist", bid, @"Preferences"));
    SEC_CHECK(uninstall_matches_bundle_id(@"com.example.sample.savedState", bid, @"Saved Application State"));
    SEC_CHECK(uninstall_matches_bundle_id(@"com.example.sample.88888888-1234-1234-1234-000000000000.plist", bid, @"Preferences/ByHost"));
    SEC_CHECK(!uninstall_matches_bundle_id(@"com.example.sample.helper.plist", bid, @"Preferences"));
    SEC_CHECK(!uninstall_matches_bundle_id(@"com.example.sample.helper.plist", bid, @"Preferences/ByHost"));
    SEC_CHECK(!uninstall_matches_bundle_id(@"com.example.sample2", bid, @"Caches"));
    SEC_CHECK(!uninstall_matches_bundle_id(@"TEAM.com.example.sample", bid, @"Group Containers"));
    SEC_CHECK(!uninstall_matches_bundle_id(@"TEAM.com.example.sample.data", bid, @"Group Containers"));
    SEC_CHECK(!uninstall_matches_bundle_id(@"TEAM.com.example.sample", bid, @"Caches"));
    SEC_CHECK(!uninstall_matches_bundle_id(@"slack", @"slack", @"Caches"));
    SEC_CHECK(!uninstall_matches_bundle_id(@"a.b", @"a.b", @"Caches"));
    for (NSString *name in @[@"Sample", @"sample", @"SampleHelper", @"App", @"Google", @"Helper", @"ab"]) {
        SEC_CHECK(!uninstall_matches_bundle_id(name, bid, @"Application Support"));
    }

    // 3. Removable .app validation: refuses /System, /usr, /Library/Apple, traversal, and Switchblade itself.
    SEC_CHECK(uninstall_is_removable_app_path(@"/Applications/Figma.app") == true);
    SEC_CHECK(uninstall_is_removable_app_path(@"/Users/test/Applications/Demo.app") == true);
    SEC_CHECK(uninstall_is_removable_app_path(@"/System/Applications/Safari.app") == false);
    SEC_CHECK(uninstall_is_removable_app_path(@"/System/Library/CoreServices/Finder.app") == false);
    SEC_CHECK(uninstall_is_removable_app_path(@"/Library/Apple/Something.app") == false);
    SEC_CHECK(uninstall_is_removable_app_path(@"/Applications/Switchblade.app") == false);
    SEC_CHECK(uninstall_is_removable_app_path(@"/Applications/../System/Applications/Notes.app") == false);
    SEC_CHECK(uninstall_is_removable_app_path(@"/Applications/NotAnApp") == false);
    SEC_CHECK(uninstall_is_removable_app_path(@"/Applications/Xcode.app") == true);
    SEC_CHECK(uninstall_is_removable_app_path(@"/Applications/Xcode.app/Contents/Applications/DeviceHub.app") == false);
    SEC_CHECK(uninstall_is_removable_app_path(@"/Applications/Xcode.app/Contents/Developer/Applications/Simulator.app") == false);
    SEC_CHECK(uninstall_is_removable_app_path(@"/Users/test/Applications/Xcode-beta.app/Contents/Applications/Instruments.app") == false);

    // 4. Trash path allowlist: accepts only removable .app or direct child of allowlisted ~/Library subdir.
    NSString *fakeHome = @"/Users/fakeuser";
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Applications/Figma.app", fakeHome) == true);
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Users/fakeuser/Library/Application Support/Figma", fakeHome) == true);
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Users/fakeuser/Library/Preferences/com.figma.Desktop.plist", fakeHome) == true);
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Users/fakeuser/Library/Preferences/ByHost/com.figma.Desktop.123.plist", fakeHome) == true);
    // Reject parent dirs themselves, nested paths, traversal, Documents, Desktop, System.
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Users/fakeuser/Library/Application Support", fakeHome) == false);
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Users/fakeuser/Library/Caches/", fakeHome) == false);
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Users/fakeuser/Library/Application Support/Figma/sub", fakeHome) == false);
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Users/fakeuser/Documents/secret.txt", fakeHome) == false);
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Users/fakeuser/Desktop/notes.md", fakeHome) == false);
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Users/fakeuser/Library/Caches/../Documents/secret.txt", fakeHome) == false);
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Users/fakeuser", fakeHome) == false);
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/System/Applications/Calculator.app", fakeHome) == false);
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Applications/Xcode.app/Contents/Applications/DeviceHub.app", fakeHome) == false);
    SEC_CHECK(uninstall_path_is_allowed_for_trash(@"/Applications/Xcode.app/Contents/Developer/Applications/Simulator.app", fakeHome) == false);

    // 5. Symlink-safe bounded size calculation.
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *dir = [tmp_root stringByAppendingPathComponent:@"uninstall-size-test"];
    SEC_CHECK([fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil]);
    NSData *payload = [NSMutableData dataWithLength:1234];
    SEC_CHECK([payload writeToFile:[dir stringByAppendingPathComponent:@"a.bin"] atomically:YES]);
    // Symlink pointing outside should NOT follow target size.
    SEC_CHECK([fm createSymbolicLinkAtPath:[dir stringByAppendingPathComponent:@"link"] withDestinationPath:@"/System" error:nil]);
    bool sz_partial = true;
    uint64_t sz = uninstall_path_size_bytes_limited(dir, UNINSTALL_SIZE_MAX_ENT, UNINSTALL_SIZE_MAX_NS, &sz_partial);
    SEC_CHECK(sz >= 1234 && sz < 2000 && !sz_partial);
    // Hitting the entry or time budget marks the reported size as partial.
    bool ent_partial = false;
    (void)uninstall_path_size_bytes_limited(dir, 1u, UNINSTALL_SIZE_MAX_NS, &ent_partial);
    SEC_CHECK(ent_partial);
    bool time_partial = false;
    (void)uninstall_path_size_bytes_limited(dir, UNINSTALL_SIZE_MAX_ENT, 0uLL, &time_partial);
    SEC_CHECK(time_partial);

    char canonical[PATH_MAX];
    SEC_CHECK(realpath(tmp_root.fileSystemRepresentation, canonical) != NULL);
    NSString *prefix = [NSString stringWithUTF8String:canonical];
    NSString *app = [prefix stringByAppendingPathComponent:@"Apps/Sample.app"];
    NSString *exe = [app stringByAppendingPathComponent:@"Contents/MacOS/Sample"];
    NSString *stage = [prefix stringByAppendingPathComponent:@"Caskroom/sample-tool/2"];
    NSString *meta = [prefix stringByAppendingPathComponent:@"Caskroom/sample-tool/.metadata"];
    NSString *history = [meta stringByAppendingPathComponent:@"2/20261212/Casks"];
    NSString *brew = [prefix stringByAppendingPathComponent:@"bin/brew"];
    for (NSString *d in @[exe.stringByDeletingLastPathComponent, stage, history, brew.stringByDeletingLastPathComponent]) {
        SEC_CHECK([fm createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:nil]);
    }
    test_uninstall_quit(app, bid);
    NSString *info = [app stringByAppendingPathComponent:@"Contents/Info.plist"];
    SEC_CHECK([@"sample" writeToFile:info atomically:NO encoding:NSUTF8StringEncoding error:nil]);
    NSString *reviewed = uninstall_identity(info);
    SEC_CHECK(reviewed && [reviewed isEqual:uninstall_identity(info)]);
    SEC_CHECK([@"changed" writeToFile:info atomically:NO encoding:NSUTF8StringEncoding error:nil]);
    SEC_CHECK(![reviewed isEqual:uninstall_identity(info)]);
    // Copy this executable as inert fixture data, preserving executable bits.
    SEC_CHECK([fm copyItemAtPath:NSProcessInfo.processInfo.arguments.firstObject toPath:exe error:nil]);
    SEC_CHECK([fm copyItemAtPath:exe toPath:brew error:nil]);
    NSDictionary *agent = @{@"Label":@"com.example.sample.login", @"ProgramArguments":@[exe], @"RunAtLoad":@YES};
    NSString *file = @"com.example.sample.login.plist";
    SEC_CHECK([uninstall_agent_kind(agent, file, app, bid) isEqual:@"Login item"]);
    SEC_CHECK(!uninstall_agent_kind(agent, @"com.example.sample.plist", app, bid));
    SEC_CHECK(!uninstall_agent_kind(agent, file, app, @"com.example.samp"));
    SEC_CHECK(!uninstall_agent_kind(agent, file, [app stringByAppendingString:@"2"], bid));
    NSMutableDictionary *changed = agent.mutableCopy;
    changed[@"RunAtLoad"] = @NO;
    SEC_CHECK([uninstall_agent_kind(changed, file, app, bid) isEqual:@"Background item"]);
    changed[@"Program"] = brew;
    SEC_CHECK(!uninstall_agent_kind(changed, file, app, bid));
    NSString *redirect = [exe stringByAppendingString:@"Alias"];
    SEC_CHECK([fm createSymbolicLinkAtPath:redirect withDestinationPath:brew error:nil]);
    SEC_CHECK(!uninstall_identity(redirect));
    changed[@"ProgramArguments"] = @[redirect];
    changed[@"Program"] = redirect;
    SEC_CHECK(!uninstall_agent_kind(changed, file, app, bid));

    NSDictionary *receipt = @{@"source":@{@"tap":@"homebrew/cask", @"version":@"2"},
                              @"uninstall_artifacts":@[@{@"app":@[@"Sample.app"]}, @{@"zap":@[]}]};
    NSDictionary *config = @{@"explicit":@{@"appdir":app.stringByDeletingLastPathComponent}};
    NSDictionary *definition = @{@"token":@"sample-tool", @"version":@"2"};
    NSDictionary *files = @{[meta stringByAppendingPathComponent:@"INSTALL_RECEIPT.json"]:receipt,
                            [meta stringByAppendingPathComponent:@"config.json"]:config,
                            [history stringByAppendingPathComponent:@"sample-tool.json"]:definition};
    for (NSString *path in files) {
        NSData *json = [NSJSONSerialization dataWithJSONObject:files[path] options:0 error:nil];
        SEC_CHECK([json writeToFile:path atomically:NO]);
    }
    SEC_CHECK(uninstall_find_cask(app, @[prefix]).count == 0);
    SEC_CHECK([fm createSymbolicLinkAtPath:[stage stringByAppendingPathComponent:@"Sample.app"] withDestinationPath:app error:nil]);
    NSDictionary *cask = uninstall_find_cask(app, @[prefix]);
    SEC_CHECK([cask[@"token"] isEqual:@"sample-tool"] && [cask[@"tap"] isEqual:@"homebrew/cask"] &&
              [cask[@"full_token"] isEqual:@"sample-tool"] && [cask[@"zap"] boolValue]);
    SEC_CHECK(!uninstall_match_receipt(@"sample-tool", @"1", @"Sample.app", app, receipt, definition, config));
    SEC_CHECK(!uninstall_match_receipt(@"sample-tool", @"2", @"Other.app", app, receipt, definition, config));
    SEC_CHECK(!uninstall_match_receipt(@"sample-tool", @"2", @"Sample.app", app, receipt, definition, nil));
    SEC_CHECK(!uninstall_match_receipt(@"other", @"2", @"Sample.app", app, receipt, definition, config));
    for (NSString *badTok in @[@"", @"--force", @"-a", @".", @"..", @".hidden", @"a..b", @"a/b", @"a; b", @"a\n", @"Sample"]) {
        SEC_CHECK(!uninstall_token(badTok));
    }
    SEC_CHECK(([uninstall_brew_args(cask[@"full_token"], false) isEqual:@[@"uninstall", @"--cask", @"sample-tool"]]));
    SEC_CHECK(([uninstall_brew_args(cask[@"full_token"], true) isEqual:@[@"uninstall", @"--cask", @"--zap", @"sample-tool"]]));
    SEC_CHECK(uninstall_find_cask(app, (@[prefix, prefix])) == nil);

    // Third-party tap validation, full_token argv, definition agreement, and ambiguity gating.
    for (NSString *goodTap in @[@"homebrew/cask", @"example/tap", @"some-org/my_tap.v2", @"a/b"]) {
        SEC_CHECK(uninstall_tap(goodTap));
    }
    NSString *longTap = [[@"" stringByPaddingToLength:158 withString:@"a" startingAtIndex:0]
                         stringByAppendingString:@"/b"];
    for (id badTap in @[@"", @"a", @"homebrew", @"a/", @"/b", @"/", @"a/b/c",
                        @"-owner/tap", @"--force/tap", @"owner/-tap", @"owner/--zap",
                        @"../tap", @"owner/..", @"./tap", @"owner/.", @".owner/tap", @"owner/.tap",
                        @"a..b/tap", @"owner/a..b", @"owner/tap\n", @"owner/tap\t", @"owner/tap;rm",
                        @"owner/tap name", @"https://example.com/a/b", @"Owner/Tap", @"owner\\x/tap",
                        longTap, NSNull.null, @123, @[]]) {
        SEC_CHECK(!uninstall_tap(badTap));
        NSDictionary *badReceipt = @{@"source":@{@"tap":badTap, @"version":@"2"},
                                     @"uninstall_artifacts":@[@{@"app":@[@"Sample.app"]}]};
        SEC_CHECK(!uninstall_match_receipt(@"sample-tool", @"2", @"Sample.app", app, badReceipt, @{}, config));
    }
    NSDictionary *noTapReceipt = @{@"source":@{@"version":@"2"},
                                  @"uninstall_artifacts":@[@{@"app":@[@"Sample.app"]}]};
    SEC_CHECK(!uninstall_match_receipt(@"sample-tool", @"2", @"Sample.app", app, noTapReceipt, @{}, config));
    for (NSString *badRef in @[@"", @"--force", @"example/tap", @"example/tap/--force",
                               @"example/tap/a..b", @"../tap/tool", @"a/b/c/d", @"example/tap/tool\n"]) {
        SEC_CHECK(uninstall_brew_args(badRef, false) == nil);
        SEC_CHECK(uninstall_brew_args(badRef, true) == nil);
    }

    // Single unambiguous third-party tap cask with compact installed JSON ({}) and full JSON.
    NSString *tapApp = [prefix stringByAppendingPathComponent:@"Apps/TapTool.app"];
    NSString *tapStage = [prefix stringByAppendingPathComponent:@"Caskroom/tap-tool/1.0"];
    NSString *tapMeta = [prefix stringByAppendingPathComponent:@"Caskroom/tap-tool/.metadata"];
    NSString *tapHistory = [tapMeta stringByAppendingPathComponent:@"1.0/20261229/Casks"];
    for (NSString *d in @[tapApp, tapStage, tapHistory]) {
        SEC_CHECK([fm createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:nil]);
    }
    NSDictionary *tapReceipt = @{@"source":@{@"tap":@"example/tap", @"version":@"1.0"},
                                 @"uninstall_artifacts":@[@{@"app":@[@"TapTool.app"]}, @{@"zap":@[]}]};
    NSDictionary *tapFiles = @{[tapMeta stringByAppendingPathComponent:@"INSTALL_RECEIPT.json"]:tapReceipt,
                               [tapMeta stringByAppendingPathComponent:@"config.json"]:config,
                               [tapHistory stringByAppendingPathComponent:@"tap-tool.json"]:@{}};
    for (NSString *path in tapFiles) {
        NSData *json = [NSJSONSerialization dataWithJSONObject:tapFiles[path] options:0 error:nil];
        SEC_CHECK([json writeToFile:path atomically:NO]);
    }
    SEC_CHECK([fm createSymbolicLinkAtPath:[tapStage stringByAppendingPathComponent:@"TapTool.app"]
                       withDestinationPath:tapApp error:nil]);
    NSDictionary *tapCask = uninstall_find_cask(tapApp, @[prefix]);
    SEC_CHECK([tapCask[@"token"] isEqual:@"tap-tool"] && [tapCask[@"tap"] isEqual:@"example/tap"] &&
              [tapCask[@"full_token"] isEqual:@"example/tap/tap-tool"] && [tapCask[@"zap"] boolValue]);
    SEC_CHECK(([uninstall_brew_args(tapCask[@"full_token"], false)
                isEqual:@[@"uninstall", @"--cask", @"example/tap/tap-tool"]]));
    SEC_CHECK(([uninstall_brew_args(tapCask[@"full_token"], true)
                isEqual:@[@"uninstall", @"--cask", @"--zap", @"example/tap/tap-tool"]]));
    // Unrelated core cask in the same Caskroom remains unambiguous.
    SEC_CHECK([uninstall_find_cask(app, @[prefix])[@"full_token"] isEqual:@"sample-tool"]);

    // Full definition metadata must agree with receipt tap and full_token when present.
    NSDictionary *fullDef = @{@"token":@"tap-tool", @"version":@"1.0",
                              @"tap":@"example/tap", @"full_token":@"example/tap/tap-tool"};
    SEC_CHECK(uninstall_match_receipt(@"tap-tool", @"1.0", @"TapTool.app", tapApp, tapReceipt, fullDef, config) != nil);
    SEC_CHECK(!uninstall_match_receipt(@"tap-tool", @"1.0", @"TapTool.app", tapApp, tapReceipt,
                                       @{@"tap":@"other/tap"}, config));
    SEC_CHECK(!uninstall_match_receipt(@"tap-tool", @"1.0", @"TapTool.app", tapApp, tapReceipt,
                                       @{@"tap":NSNull.null}, config));
    SEC_CHECK(!uninstall_match_receipt(@"tap-tool", @"1.0", @"TapTool.app", tapApp, tapReceipt,
                                       @{@"full_token":@"tap-tool"}, config));
    SEC_CHECK(!uninstall_match_receipt(@"tap-tool", @"1.0", @"TapTool.app", tapApp, tapReceipt,
                                       @{@"full_token":@"other/tap/tap-tool"}, config));
    // Core cask definition with mismatched tap is also rejected.
    SEC_CHECK(!uninstall_match_receipt(@"sample-tool", @"2", @"Sample.app", app, receipt,
                                       @{@"tap":@"example/tap"}, config));

    // Malformed tap on disk fails closed as nil (ambiguous), never empty (manual Trash).
    NSString *tapReceiptPath = [tapMeta stringByAppendingPathComponent:@"INSTALL_RECEIPT.json"];
    NSDictionary *evilReceipt = @{@"source":@{@"tap":@"../evil", @"version":@"1.0"},
                                  @"uninstall_artifacts":@[@{@"app":@[@"TapTool.app"]}]};
    SEC_CHECK([[NSJSONSerialization dataWithJSONObject:evilReceipt options:0 error:nil]
               writeToFile:tapReceiptPath atomically:NO]);
    SEC_CHECK(uninstall_find_cask(tapApp, @[prefix]) == nil);

    // Changing the tap between scans changes the planned cask dictionary (caught by preflight).
    NSDictionary *otherTapReceipt = @{@"source":@{@"tap":@"other/tap", @"version":@"1.0"},
                                      @"uninstall_artifacts":@[@{@"app":@[@"TapTool.app"]}, @{@"zap":@[]}]};
    SEC_CHECK([[NSJSONSerialization dataWithJSONObject:otherTapReceipt options:0 error:nil]
               writeToFile:tapReceiptPath atomically:NO]);
    NSDictionary *changedTapCask = uninstall_find_cask(tapApp, @[prefix]);
    SEC_CHECK([changedTapCask[@"full_token"] isEqual:@"other/tap/tap-tool"] && ![changedTapCask isEqual:tapCask]);
    SEC_CHECK([[NSJSONSerialization dataWithJSONObject:tapReceipt options:0 error:nil]
               writeToFile:tapReceiptPath atomically:NO]);

    // Two distinct casks claiming the same .app (same prefix or across prefixes) fail closed as nil.
    NSString *prefix2 = [prefix stringByAppendingPathComponent:@"brew2"];
    NSString *p2Stage = [prefix2 stringByAppendingPathComponent:@"Caskroom/tap-tool/1.0"];
    NSString *p2Meta = [prefix2 stringByAppendingPathComponent:@"Caskroom/tap-tool/.metadata"];
    NSString *p2History = [p2Meta stringByAppendingPathComponent:@"1.0/20261229/Casks"];
    NSString *p2Brew = [prefix2 stringByAppendingPathComponent:@"bin/brew"];
    for (NSString *d in @[p2Stage, p2History, p2Brew.stringByDeletingLastPathComponent]) {
        SEC_CHECK([fm createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:nil]);
    }
    SEC_CHECK([fm copyItemAtPath:exe toPath:p2Brew error:nil]);
    NSDictionary *p2Files = @{[p2Meta stringByAppendingPathComponent:@"INSTALL_RECEIPT.json"]:otherTapReceipt,
                              [p2Meta stringByAppendingPathComponent:@"config.json"]:config,
                              [p2History stringByAppendingPathComponent:@"tap-tool.json"]:@{}};
    for (NSString *path in p2Files) {
        SEC_CHECK([[NSJSONSerialization dataWithJSONObject:p2Files[path] options:0 error:nil]
                   writeToFile:path atomically:NO]);
    }
    SEC_CHECK([fm createSymbolicLinkAtPath:[p2Stage stringByAppendingPathComponent:@"TapTool.app"]
                       withDestinationPath:tapApp error:nil]);
    SEC_CHECK(uninstall_find_cask(tapApp, (@[prefix, prefix2])) == nil);

    NSString *dupStage = [prefix stringByAppendingPathComponent:@"Caskroom/tap-tool-alt/1.0"];
    NSString *dupMeta = [prefix stringByAppendingPathComponent:@"Caskroom/tap-tool-alt/.metadata"];
    NSString *dupHistory = [dupMeta stringByAppendingPathComponent:@"1.0/20261229/Casks"];
    for (NSString *d in @[dupStage, dupHistory]) {
        SEC_CHECK([fm createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:nil]);
    }
    NSDictionary *dupFiles = @{[dupMeta stringByAppendingPathComponent:@"INSTALL_RECEIPT.json"]:otherTapReceipt,
                               [dupMeta stringByAppendingPathComponent:@"config.json"]:config,
                               [dupHistory stringByAppendingPathComponent:@"tap-tool-alt.json"]:@{}};
    for (NSString *path in dupFiles) {
        SEC_CHECK([[NSJSONSerialization dataWithJSONObject:dupFiles[path] options:0 error:nil]
                   writeToFile:path atomically:NO]);
    }
    SEC_CHECK([fm createSymbolicLinkAtPath:[dupStage stringByAppendingPathComponent:@"TapTool.app"]
                       withDestinationPath:tapApp error:nil]);
    SEC_CHECK(uninstall_find_cask(tapApp, @[prefix]) == nil);

    SBUninstallPlan *plan = [SBUninstallPlan new];
    plan.scan = 42;
    plan.brew = cask;
    plan.rows = [@[@{}, @{}] mutableCopy];
    NSString *strategy;
    SEC_CHECK(uninstall_selection(plan, @"42\tbrew\t0\t1", &strategy).count == 2);
    SEC_CHECK(uninstall_selection(plan, @"42\tzap\t0", &strategy).count == 1);
    SEC_CHECK(uninstall_selection(plan, @"42\ttrash\t1", &strategy).count == 1);
    for (NSString *invalid in @[@"41\tbrew\t0", @"42\ttrash\t0", @"42\tbrew\t1", @"42\tzap\t1",
                                 @"42\tzap\t0\t1", @"42\tbrew\t0\t0", @"42\tbrew\t0\t2", @"42\tbrew\t/foo"]) {
        SEC_CHECK(!uninstall_selection(plan, invalid, &strategy));
    }
    plan.brew = @{};
    SEC_CHECK(!uninstall_selection(plan, @"42\tbrew\t0", &strategy));
    SEC_CHECK(!uninstall_selection(plan, @"42\tzap\t0", &strategy));
    SEC_CHECK(uninstall_selection(plan, @"42\ttrash\t0", &strategy).count == 1);

    // 6. Wrapped iOS app layout, symlink safety, UUID containers, and permission errors.
    uninstall_ensure_init();
    NSString *iosRoot = [prefix stringByAppendingPathComponent:@"ios-468"];
    NSString *home = [iosRoot stringByAppendingPathComponent:@"home"];
    NSString *containers = [home stringByAppendingPathComponent:@"Library/Containers"];
    NSString *outside = [iosRoot stringByAppendingPathComponent:@"outside/Evil.app"];
    SEC_CHECK([fm createDirectoryAtPath:containers withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createDirectoryAtPath:outside withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *outsideInfo = [outside stringByAppendingPathComponent:@"Info.plist"];
    SEC_CHECK([@{@"CFBundleIdentifier":@"com.example.sb468.evil"} writeToFile:outsideInfo atomically:YES]);

    // Standard macOS app package still resolves Contents/Info.plist and skips UUID scan.
    NSString *macBid = @"com.example.sb468.mac";
    NSString *macApp = [iosRoot stringByAppendingPathComponent:@"Mac.app"];
    NSString *macContents = [macApp stringByAppendingPathComponent:@"Contents"];
    SEC_CHECK([fm createDirectoryAtPath:macContents withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *macInfo = [macContents stringByAppendingPathComponent:@"Info.plist"];
    SEC_CHECK([@{@"CFBundleIdentifier":macBid} writeToFile:macInfo atomically:YES]);
    bool isWrapped = true;
    SEC_CHECK([uninstall_info_plist_path(macApp, &isWrapped) isEqual:macInfo] && !isWrapped);
    SEC_CHECK([uninstall_bundle_id(macApp) isEqual:macBid]);

    NSString *macUuid = @"11111111-2222-3333-4444-555555555555";
    NSString *macUuidDir = [containers stringByAppendingPathComponent:macUuid];
    SEC_CHECK([fm createDirectoryAtPath:macUuidDir withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([@{@"MCMMetadataIdentifier":macBid}
        writeToFile:[macUuidDir stringByAppendingPathComponent:@".com.apple.containermanagerd.metadata.plist"] atomically:YES]);
    NSString *macScan = uninstall_scan_in(macApp, 100, home);
    SEC_CHECK([macScan containsString:@"META\tcom.example.sb468.mac\t"]);
    SEC_CHECK(![macScan containsString:macUuid]);
    SEC_CHECK(!uninstall_preflight(uninstall_plan, [NSIndexSet indexSetWithIndex:0], @"trash").length);

    // Wrapped iOS app with distinct inner .app name (WrappedBundle -> Wrapper/Runner.app).
    NSString *iosBid = @"com.example.sb468.ios";
    NSString *iosApp = [iosRoot stringByAppendingPathComponent:@"Reader.app"];
    NSString *iosWrapper = [iosApp stringByAppendingPathComponent:@"Wrapper"];
    NSString *iosInner = [iosWrapper stringByAppendingPathComponent:@"Runner.app"];
    SEC_CHECK([fm createDirectoryAtPath:iosInner withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *iosInfo = [iosInner stringByAppendingPathComponent:@"Info.plist"];
    SEC_CHECK([@{@"CFBundleIdentifier":iosBid} writeToFile:iosInfo atomically:YES]);
    SEC_CHECK([@{@"itemName":@"Reader"} writeToFile:[iosWrapper stringByAppendingPathComponent:@"iTunesMetadata.plist"] atomically:YES]);
    NSString *iosLink = [iosApp stringByAppendingPathComponent:@"WrappedBundle"];
    SEC_CHECK([fm createSymbolicLinkAtPath:iosLink withDestinationPath:@"Wrapper/Runner.app" error:nil]);

    isWrapped = false;
    SEC_CHECK([uninstall_info_plist_path(iosApp, &isWrapped) isEqual:iosInfo] && isWrapped);
    SEC_CHECK([uninstall_bundle_id(iosApp) isEqual:iosBid]);

    // UUID container matching: valid match, mismatch, non-UUID, symlink dir, symlink plist, oversized plist.
    NSString *iosUuid = @"AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE";
    NSString *iosUuidDir = [containers stringByAppendingPathComponent:iosUuid];
    NSString *iosMeta = [iosUuidDir stringByAppendingPathComponent:@".com.apple.containermanagerd.metadata.plist"];
    SEC_CHECK([fm createDirectoryAtPath:iosUuidDir withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([@{@"MCMMetadataIdentifier":iosBid} writeToFile:iosMeta atomically:YES]);
    SEC_CHECK(uninstall_container_matches_id(iosUuidDir, iosUuid, iosBid));
    SEC_CHECK(!uninstall_container_matches_id(iosUuidDir, iosUuid, @"com.example.sb468.other"));
    SEC_CHECK(!uninstall_container_matches_id(iosUuidDir, @"not-a-uuid", iosBid));

    NSString *linkUuid = @"BBBBBBBB-BBBB-CCCC-DDDD-EEEEEEEEEEEE";
    NSString *linkUuidDir = [containers stringByAppendingPathComponent:linkUuid];
    SEC_CHECK([fm createSymbolicLinkAtPath:linkUuidDir withDestinationPath:iosUuidDir error:nil]);
    SEC_CHECK(!uninstall_container_matches_id(linkUuidDir, linkUuid, iosBid));

    NSString *metaLinkUuidDir = [containers stringByAppendingPathComponent:@"CCCCCCCC-BBBB-CCCC-DDDD-EEEEEEEEEEEE"];
    SEC_CHECK([fm createDirectoryAtPath:metaLinkUuidDir withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:[metaLinkUuidDir stringByAppendingPathComponent:@".com.apple.containermanagerd.metadata.plist"]
                       withDestinationPath:iosMeta error:nil]);
    SEC_CHECK(!uninstall_container_matches_id(metaLinkUuidDir, metaLinkUuidDir.lastPathComponent, iosBid));

    NSString *bigUuidDir = [containers stringByAppendingPathComponent:@"DDDDDDDD-BBBB-CCCC-DDDD-EEEEEEEEEEEE"];
    SEC_CHECK([fm createDirectoryAtPath:bigUuidDir withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([[NSMutableData dataWithLength:UNINSTALL_MAX_CONTAINER_META + 1]
        writeToFile:[bigUuidDir stringByAppendingPathComponent:@".com.apple.containermanagerd.metadata.plist"] atomically:YES]);
    SEC_CHECK(!uninstall_container_matches_id(bigUuidDir, bigUuidDir.lastPathComponent, iosBid));

    NSString *iosScan = uninstall_scan_in(iosApp, 101, home);
    SEC_CHECK([iosScan containsString:@"META\tcom.example.sb468.ios\t"]);
    SEC_CHECK([iosScan containsString:[@"/Library/Containers/" stringByAppendingString:iosUuid]]);
    SBUninstallPlan *iosPlan = uninstall_plan;
    SEC_CHECK(iosPlan && iosPlan.wrapped && iosPlan.rows.count == 2);
    SEC_CHECK([iosPlan.rows[1][@"kind"] isEqual:@"Containers"] && [iosPlan.rows[1][@"path"] isEqual:iosUuidDir]);
    SEC_CHECK(!uninstall_preflight(iosPlan, [NSIndexSet indexSetWithIndex:0], @"trash").length);

    // Direct ~/Library/Containers/<id> takes precedence over UUID fallback.
    NSString *directDir = [containers stringByAppendingPathComponent:iosBid];
    SEC_CHECK([fm createDirectoryAtPath:directDir withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *directScan = uninstall_scan_in(iosApp, 102, home);
    SEC_CHECK([directScan containsString:[@"/Library/Containers/" stringByAppendingString:iosBid]]);
    SEC_CHECK(![directScan containsString:iosUuid]);

    // Preflight rejects a modified Info.plist and a retargeted WrappedBundle.
    SBUninstallPlan *guardPlan = uninstall_plan;
    SEC_CHECK(([@{@"CFBundleIdentifier":iosBid, @"CFBundleVersion":@"2"} writeToFile:iosInfo atomically:NO]));
    SEC_CHECK(uninstall_preflight(guardPlan, [NSIndexSet indexSetWithIndex:0], @"trash").length > 0);
    (void)uninstall_scan_in(iosApp, 103, home);
    guardPlan = uninstall_plan;
    NSString *otherInner = [iosWrapper stringByAppendingPathComponent:@"Other.app"];
    SEC_CHECK([fm createDirectoryAtPath:otherInner withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([@{@"CFBundleIdentifier":iosBid} writeToFile:[otherInner stringByAppendingPathComponent:@"Info.plist"] atomically:YES]);
    SEC_CHECK([fm removeItemAtPath:iosLink error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:iosLink withDestinationPath:@"Wrapper/Other.app" error:nil]);
    SEC_CHECK(uninstall_preflight(guardPlan, [NSIndexSet indexSetWithIndex:0], @"trash").length > 0);

    // Non-writable App Store and standard apps return a clear Finder message in preflight.
    if (geteuid() != 0) {
        SEC_CHECK(chmod(iosApp.fileSystemRepresentation, 0555) == 0);
        (void)uninstall_scan_in(iosApp, 104, home);
        SEC_CHECK(!uninstall_app_is_writable(iosApp));
        NSString *masMsg = uninstall_preflight(uninstall_plan, [NSIndexSet indexSetWithIndex:0], @"trash");
        SEC_CHECK([masMsg isEqual:@"App Store apps can’t be removed here. Remove this app in Finder."]);
        SEC_CHECK(chmod(iosApp.fileSystemRepresentation, 0755) == 0);

        SEC_CHECK(chmod(macApp.fileSystemRepresentation, 0555) == 0);
        (void)uninstall_scan_in(macApp, 105, home);
        NSString *roMsg = uninstall_preflight(uninstall_plan, [NSIndexSet indexSetWithIndex:0], @"trash");
        SEC_CHECK([roMsg isEqual:@"Permission denied for this app. Remove it in Finder."]);
        SEC_CHECK(chmod(macApp.fileSystemRepresentation, 0755) == 0);

        NSString *receiptDir = [macContents stringByAppendingPathComponent:@"_MASReceipt"];
        SEC_CHECK([fm createDirectoryAtPath:receiptDir withIntermediateDirectories:YES attributes:nil error:nil]);
        SEC_CHECK([@"r" writeToFile:[receiptDir stringByAppendingPathComponent:@"receipt"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
        SEC_CHECK([uninstall_app_permission_message(macApp) isEqual:@"App Store apps can’t be removed here. Remove this app in Finder."]);
        SEC_CHECK([uninstall_app_permission_message(@"/System") isEqual:@"This app is owned by an administrator. Remove it in Finder."]);
    }
    NSError *afpErr = [NSError errorWithDomain:NSOSStatusErrorDomain code:-5000 userInfo:nil];
    NSError *wrappedErr = [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileWriteUnknownError
                                          userInfo:@{NSUnderlyingErrorKey:afpErr}];
    SEC_CHECK(uninstall_is_permission_error([NSError errorWithDomain:NSCocoaErrorDomain code:NSFileWriteNoPermissionError userInfo:nil]));
    SEC_CHECK(uninstall_is_permission_error([NSError errorWithDomain:NSPOSIXErrorDomain code:EACCES userInfo:nil]));
    SEC_CHECK(uninstall_is_permission_error([NSError errorWithDomain:NSPOSIXErrorDomain code:EPERM userInfo:nil]));
    SEC_CHECK(uninstall_is_permission_error(wrappedErr));
    SEC_CHECK(!uninstall_is_permission_error([NSError errorWithDomain:NSCocoaErrorDomain code:NSFileNoSuchFileError userInfo:nil]));

    // Adversarial WrappedBundle links, symlinked Wrapper, symlinked Info.plist, and bad Contents/.
    NSArray<NSString *> *badTargets = @[
        outside,
        @"../outside/Evil.app",
        @"Wrapper/../Wrapper/Good.app",
        @"Wrapper/Sub/Good.app",
        @"Wrapper/Plain",
        @"Wrapper/.app",
        @"Wrapper/Escape.app",
    ];
    for (NSUInteger i = 0; i < badTargets.count; i++) {
        NSString *bad = [iosRoot stringByAppendingPathComponent:[NSString stringWithFormat:@"Bad%lu.app", (unsigned long)i]];
        NSString *bw = [bad stringByAppendingPathComponent:@"Wrapper"];
        for (NSString *sub in @[@"Good.app", @"Sub/Good.app", @"Plain", @".app"]) {
            NSString *d = [bw stringByAppendingPathComponent:sub];
            SEC_CHECK([fm createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:nil]);
            SEC_CHECK([@{@"CFBundleIdentifier":iosBid} writeToFile:[d stringByAppendingPathComponent:@"Info.plist"] atomically:YES]);
        }
        SEC_CHECK([fm createSymbolicLinkAtPath:[bw stringByAppendingPathComponent:@"Escape.app"]
                           withDestinationPath:@"../../outside/Evil.app" error:nil]);
        SEC_CHECK([fm createSymbolicLinkAtPath:[bad stringByAppendingPathComponent:@"WrappedBundle"]
                           withDestinationPath:badTargets[i] error:nil]);
        SEC_CHECK(!uninstall_info_plist_path(bad, NULL));
        SEC_CHECK(!uninstall_bundle_id(bad));
        SEC_CHECK([uninstall_scan_in(bad, 200 + i, home) containsString:@"ERROR\tCouldn’t verify"]);
    }

    // Wrapper itself as a symlink is rejected.
    NSString *symWrap = [iosRoot stringByAppendingPathComponent:@"SymWrap.app"];
    SEC_CHECK([fm createDirectoryAtPath:symWrap withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:[symWrap stringByAppendingPathComponent:@"Wrapper"]
                       withDestinationPath:outside.stringByDeletingLastPathComponent error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:[symWrap stringByAppendingPathComponent:@"WrappedBundle"]
                       withDestinationPath:@"Wrapper/Evil.app" error:nil]);
    SEC_CHECK(!uninstall_bundle_id(symWrap));

    // WrappedBundle as a real directory (not a symlink) is rejected.
    NSString *dirWrap = [iosRoot stringByAppendingPathComponent:@"DirWrap.app"];
    SEC_CHECK([fm createDirectoryAtPath:[dirWrap stringByAppendingPathComponent:@"Wrapper"] withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createDirectoryAtPath:[dirWrap stringByAppendingPathComponent:@"WrappedBundle"] withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([@{@"CFBundleIdentifier":iosBid} writeToFile:[dirWrap stringByAppendingPathComponent:@"WrappedBundle/Info.plist"] atomically:YES]);
    SEC_CHECK(!uninstall_bundle_id(dirWrap));

    // Symlinked Info.plist inside Wrapper/Foo.app is rejected.
    NSString *symInfo = [iosRoot stringByAppendingPathComponent:@"SymInfo.app"];
    NSString *symInfoInner = [symInfo stringByAppendingPathComponent:@"Wrapper/Foo.app"];
    SEC_CHECK([fm createDirectoryAtPath:symInfoInner withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:[symInfoInner stringByAppendingPathComponent:@"Info.plist"]
                       withDestinationPath:outsideInfo error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:[symInfo stringByAppendingPathComponent:@"WrappedBundle"]
                       withDestinationPath:@"Wrapper/Foo.app" error:nil]);
    SEC_CHECK(!uninstall_bundle_id(symInfo));

    // Empty Contents/ does not fall back to WrappedBundle.
    SEC_CHECK([fm createDirectoryAtPath:[iosApp stringByAppendingPathComponent:@"Contents"] withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK(!uninstall_bundle_id(iosApp));

    // Missing Info.plist, invalid CFBundleIdentifier, and self identifier are rejected.
    NSString *badId = [iosRoot stringByAppendingPathComponent:@"BadId.app"];
    NSString *badIdInner = [badId stringByAppendingPathComponent:@"Wrapper/BadId.app"];
    NSString *badIdInfo = [badIdInner stringByAppendingPathComponent:@"Info.plist"];
    SEC_CHECK([fm createDirectoryAtPath:badIdInner withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:[badId stringByAppendingPathComponent:@"WrappedBundle"]
                       withDestinationPath:@"Wrapper/BadId.app" error:nil]);
    SEC_CHECK(!uninstall_bundle_id(badId));
    for (id val in @[@"bad", @"a.b", @"com.example/bad", @"anomaly.switchblade", @123]) {
        SEC_CHECK([@{@"CFBundleIdentifier":val} writeToFile:badIdInfo atomically:YES]);
        SEC_CHECK(!uninstall_bundle_id(badId));
    }

    // Accented app names stored in NFC (POSIX mkdir preserves raw UTF-8 bytes on APFS)
    // and NFD both pass identity and scan checks, while symlinks remain rejected.
    NSString *accRoot = [prefix stringByAppendingPathComponent:@"accent-1082"];
    SEC_CHECK([fm createDirectoryAtPath:accRoot withIntermediateDirectories:YES attributes:nil error:nil]);
    const char *accRootC = accRoot.UTF8String;
    const char *accNames[2] = { "Caf\xc3\xa9 Notes.app", "Cafe\xcc\x81 Pad.app" };
    for (int i = 0; i < 2; i++) {
        char appC[PATH_MAX], contentsC[PATH_MAX], plistC[PATH_MAX];
        snprintf(appC, sizeof appC, "%s/%s", accRootC, accNames[i]);
        snprintf(contentsC, sizeof contentsC, "%s/Contents", appC);
        snprintf(plistC, sizeof plistC, "%s/Info.plist", contentsC);
        SEC_CHECK(mkdir(appC, 0755) == 0);
        SEC_CHECK(mkdir(contentsC, 0755) == 0);
        NSString *plistPath = [NSString stringWithUTF8String:plistC];
        SEC_CHECK([@{@"CFBundleIdentifier":@"com.example.cafenotes"} writeToFile:plistPath atomically:YES]);
        NSString *appPath = [NSString stringWithUTF8String:appC];
        for (NSString *variant in @[appPath.precomposedStringWithCanonicalMapping,
                                    appPath.decomposedStringWithCanonicalMapping]) {
            SEC_CHECK(uninstall_identity(variant) != nil);
            NSString *scan = uninstall_scan_in(variant, (uint64_t)(300 + i), home);
            SEC_CHECK([scan containsString:@"ITEM\tApplication\t"]);
            SEC_CHECK(![scan containsString:@"ERROR\t"]);
        }
    }

    // Wrapped iOS app with an NFC-encoded accented name also passes verification.
    char wAppC[PATH_MAX], wWrapC[PATH_MAX], wInnerC[PATH_MAX], wLinkC[PATH_MAX];
    snprintf(wAppC, sizeof wAppC, "%s/Caf\xc3\xa9 iOS.app", accRootC);
    snprintf(wWrapC, sizeof wWrapC, "%s/Wrapper", wAppC);
    snprintf(wInnerC, sizeof wInnerC, "%s/Caf\xc3\xa9.app", wWrapC);
    snprintf(wLinkC, sizeof wLinkC, "%s/WrappedBundle", wAppC);
    SEC_CHECK(mkdir(wAppC, 0755) == 0);
    SEC_CHECK(mkdir(wWrapC, 0755) == 0);
    SEC_CHECK(mkdir(wInnerC, 0755) == 0);
    SEC_CHECK(symlink("Wrapper/Caf\xc3\xa9.app", wLinkC) == 0);
    NSString *wInfo = [[NSString stringWithUTF8String:wInnerC] stringByAppendingPathComponent:@"Info.plist"];
    SEC_CHECK([@{@"CFBundleIdentifier":@"com.example.cafeios"} writeToFile:wInfo atomically:YES]);
    NSString *wApp = [NSString stringWithUTF8String:wAppC];
    bool wFlag = false;
    SEC_CHECK(uninstall_info_plist_path(wApp, &wFlag) != nil && wFlag);
    NSString *wScan = uninstall_scan_in(wApp, 310, home);
    SEC_CHECK([wScan containsString:@"ITEM\tApplication\t"] && ![wScan containsString:@"ERROR\t"]);

    // Leaf symlink and symlinked parent pointing to the NFC app are still refused.
    NSString *nfcApp = [accRoot stringByAppendingPathComponent:@"Caf\u00e9 Notes.app"];
    NSString *leafLink = [accRoot stringByAppendingPathComponent:@"Link.app"];
    NSString *parentLink = [prefix stringByAppendingPathComponent:@"accent-link"];
    SEC_CHECK([fm createSymbolicLinkAtPath:leafLink withDestinationPath:nfcApp error:nil]);
    SEC_CHECK([fm createSymbolicLinkAtPath:parentLink withDestinationPath:accRoot error:nil]);
    NSString *viaParent = [parentLink stringByAppendingPathComponent:@"Caf\u00e9 Notes.app"];
    SEC_CHECK(!uninstall_identity(leafLink));
    SEC_CHECK(!uninstall_identity(viaParent));
    SEC_CHECK([uninstall_scan_in(leafLink, 311, home) containsString:@"ERROR\tCouldn’t verify"]);
    SEC_CHECK([uninstall_scan_in(viaParent, 312, home) containsString:@"ERROR\tCouldn’t verify"]);
    uninstall_plan = nil;
}
