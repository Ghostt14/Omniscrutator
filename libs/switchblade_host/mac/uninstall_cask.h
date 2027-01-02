// Local Homebrew receipt inspection, included by uninstall_mac.m only.
// No brew process, shell, Ruby evaluation, or package network access during scan.
static NSDictionary *uninstall_json(NSString *path) {
    struct stat st;
    if (!uninstall_identity(path) || lstat(path.fileSystemRepresentation, &st) ||
        !S_ISREG(st.st_mode) || st.st_size > 2 * 1024 * 1024) return nil;
    NSData *data = [NSData dataWithContentsOfFile:path];
    id obj = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
    return [obj isKindOfClass:NSDictionary.class] ? obj : nil;
}

static bool uninstall_token(NSString *s) {
    if (![s isKindOfClass:NSString.class] || s.length == 0 || s.length >= 128 ||
        [s containsString:@".."]) return false;
    NSRange r = [s rangeOfString:@"^[a-z0-9][a-z0-9+_.@-]*$" options:NSRegularExpressionSearch];
    return r.location == 0 && r.length == s.length;
}

// Canonical Homebrew tap name ("owner/repo", lowercased by Tap#initialize).
// Both segments must start with an ASCII alphanumeric to block leading '-' or '.'.
static bool uninstall_tap(id value) {
    if (![value isKindOfClass:NSString.class]) return false;
    NSString *s = value;
    if (s.length < 3 || s.length >= 160 || [s containsString:@".."]) return false;
    NSRange r = [s rangeOfString:@"^[a-z0-9][a-z0-9._-]*/[a-z0-9][a-z0-9._-]*$"
                         options:NSRegularExpressionSearch];
    return r.location == 0 && r.length == s.length;
}

static bool uninstall_cask_ref(id value) {
    if (![value isKindOfClass:NSString.class]) return false;
    NSString *s = value;
    NSRange slash = [s rangeOfString:@"/" options:NSBackwardsSearch];
    if (slash.location == NSNotFound) return uninstall_token(s);
    return uninstall_tap([s substringToIndex:slash.location]) &&
        uninstall_token([s substringFromIndex:slash.location + 1]);
}

// Require a single app artifact, the staged symlink left by Homebrew's
// post_move, and agreement with the install receipt and configured appdir.
static NSDictionary *uninstall_match_receipt(NSString *token, NSString *version, NSString *source,
                                             NSString *app, NSDictionary *receipt, NSDictionary *definition,
                                             NSDictionary *config) {
    NSDictionary *origin = receipt[@"source"];
    if (!uninstall_token(token) || ![origin isKindOfClass:NSDictionary.class] ||
        ![origin[@"version"] isEqual:version] || !uninstall_tap(origin[@"tap"]) ||
        !definition || (definition[@"token"] && ![definition[@"token"] isEqual:token]) ||
        (definition[@"version"] && ![definition[@"version"] isEqual:version])) return nil;
    NSString *tap = origin[@"tap"];
    NSString *full_token = [tap isEqual:@"homebrew/cask"]
        ? token
        : [NSString stringWithFormat:@"%@/%@", tap, token];
    if ((definition[@"tap"] && ![definition[@"tap"] isEqual:tap]) ||
        (definition[@"full_token"] && ![definition[@"full_token"] isEqual:full_token])) return nil;
    NSString *dir = @"/Applications";
    for (NSString *key in @[@"default", @"env", @"explicit"]) {
        NSDictionary *opts = config[key];
        if (opts && ![opts isKindOfClass:NSDictionary.class]) return nil;
        if (opts[@"appdir"]) dir = opts[@"appdir"];
    }
    if (![dir isKindOfClass:NSString.class] || ![dir.stringByExpandingTildeInPath isEqual:app.stringByDeletingLastPathComponent]) return nil;
    NSArray *artifacts = receipt[@"uninstall_artifacts"] ?: definition[@"artifacts"];
    if (![artifacts isKindOfClass:NSArray.class]) return nil;
    bool found = false, zap = false;
    for (NSDictionary *a in artifacts) {
        if (![a isKindOfClass:NSDictionary.class]) return nil;
        if (a[@"zap"]) zap = true;
        NSArray *args = a[@"app"];
        if (!args) continue;
        if (found || ![args isKindOfClass:NSArray.class] || ![args.firstObject isEqual:source] || args.count > 2) return nil;
        NSDictionary *options = args.count == 2 ? args[1] : @{};
        if (![options isKindOfClass:NSDictionary.class]) return nil;
        NSString *name = options[@"target"] ?: source.lastPathComponent;
        if (![name isEqual:app.lastPathComponent] || (a[@"target"] && ![a[@"target"] isEqual:app])) return nil;
        found = true;
    }
    if (!found) return nil;
    return @{@"token":token, @"tap":tap, @"full_token":full_token,
             @"version":version, @"source":source, @"zap":@(zap),
             @"receipt":receipt, @"definition":definition, @"config":config ?: @{}};
}

// nil = linked but ambiguous; empty = no matching installation. Do not
// downgrade a stale, unsupported or multiply-owned link to manual removal.
static NSDictionary *uninstall_find_cask(NSString *app, NSArray<NSString *> *prefixes) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSDictionary *match = @{};
    for (NSString *prefix in prefixes) {
        NSString *room = [prefix stringByAppendingPathComponent:@"Caskroom"];
        NSString *brew = [prefix stringByAppendingPathComponent:@"bin/brew"];
        for (NSString *token in [fm contentsOfDirectoryAtPath:room error:nil]) {
            if ([token hasPrefix:@"."]) continue;
            NSString *root = [room stringByAppendingPathComponent:token];
            if (!uninstall_identity(root)) continue;
            for (NSString *version in [fm contentsOfDirectoryAtPath:root error:nil]) {
                if ([version hasPrefix:@"."]) continue;
                NSString *stage = [root stringByAppendingPathComponent:version];
                if (!uninstall_identity(stage)) continue;
                for (NSString *source in [fm contentsOfDirectoryAtPath:stage error:nil]) {
                    if (![source.pathExtension.lowercaseString isEqual:@"app"]) continue;
                    NSString *link = [stage stringByAppendingPathComponent:source];
                    NSString *target = [fm destinationOfSymbolicLinkAtPath:link error:nil];
                    if (!target) continue;
                    char resolved[PATH_MAX];
                    if (!realpath(link.fileSystemRepresentation, resolved) ||
                        !uninstall_same_canonical_path(app, resolved)) continue;
                    if (match.count || ![target isEqual:app] || ![fm isExecutableFileAtPath:brew]) return nil;
                    NSString *meta = [root stringByAppendingPathComponent:@".metadata"];
                    NSDictionary *receipt = uninstall_json([meta stringByAppendingPathComponent:@"INSTALL_RECEIPT.json"]);
                    NSString *cfg = [meta stringByAppendingPathComponent:@"config.json"];
                    NSDictionary *config = uninstall_json(cfg);
                    if (!config && [fm fileExistsAtPath:cfg]) return nil;
                    for (NSString *other in [fm contentsOfDirectoryAtPath:meta error:nil]) {
                        if ([other isEqual:version] || [other hasPrefix:@"."]) continue;
                        BOOL directory = NO;
                        if ([fm fileExistsAtPath:[meta stringByAppendingPathComponent:other] isDirectory:&directory] && directory) return nil;
                    }
                    NSString *history = [meta stringByAppendingPathComponent:version];
                    NSArray *times = [fm contentsOfDirectoryAtPath:history error:nil];
                    if (times.count != 1) return nil;
                    NSString *file = [NSString stringWithFormat:@"%@/%@/Casks/%@.json", history, times.firstObject, token];
                    NSDictionary *definition = uninstall_json(file);
                    NSDictionary *verified = uninstall_match_receipt(token, version, source, app, receipt, definition, config);
                    if (!verified) return nil;
                    NSMutableDictionary *result = verified.mutableCopy;
                    result[@"brew"] = brew;
                    match = result;
                }
            }
        }
    }
    return match;
}

static NSDictionary *uninstall_cask(NSString *app) {
    return uninstall_find_cask(app, @[@"/opt/homebrew", @"/usr/local"]);
}

static NSArray<NSString *> *uninstall_brew_args(NSString *ref, bool zap) {
    if (!uninstall_cask_ref(ref)) return nil;
    return zap ? @[@"uninstall", @"--cask", @"--zap", ref] : @[@"uninstall", @"--cask", ref];
}

static NSString *uninstall_brew_run(NSDictionary *brew, bool zap) {
    NSArray<NSString *> *args = uninstall_brew_args(brew[@"full_token"], zap);
    if (!args) return @"Couldn’t verify the Homebrew cask.";
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:brew[@"brew"]];
    task.arguments = args;
    task.currentDirectoryURL = [NSURL fileURLWithPath:@"/"];
    task.environment = @{@"HOME":NSHomeDirectory(), @"USER":NSUserName(), @"PATH":@"/usr/bin:/bin:/usr/sbin:/sbin",
                         @"HOMEBREW_NO_AUTO_UPDATE":@"1", @"HOMEBREW_NO_AUTOREMOVE":@"1",
                         @"HOMEBREW_NO_ANALYTICS":@"1", @"NONINTERACTIVE":@"1"};
    task.standardInput = task.standardOutput = task.standardError = NSFileHandle.fileHandleWithNullDevice;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    task.terminationHandler = ^(NSTask *t) { (void)t; dispatch_semaphore_signal(done); };
    if (![task launchAndReturnError:nil]) return @"Couldn’t start Homebrew.";
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 120 * NSEC_PER_SEC))) {
        if (task.running) [task terminate];
        return @"Homebrew timed out. Check the cask before retrying.";
    }
    if (task.terminationReason != NSTaskTerminationReasonExit || task.terminationStatus != 0)
        return [NSString stringWithFormat:@"Homebrew failed (%d). Check the cask before retrying.", task.terminationStatus];
    return @"";
}
