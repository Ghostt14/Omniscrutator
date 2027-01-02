// Quit and Apple Event termination regression tests for libs/ui/mac/shell_mac.m (#1629).
// Included by tests/shell_mac_test.m so each test file stays within the 800-line budget.
#include <spawn.h>
#include <sys/time.h>
#include <sys/wait.h>

extern char **environ;

@interface QuitSpyPanel : NSPanel
@property (nonatomic, assign) int orderFrontCount;
@property (nonatomic, assign) int makeKeyCount;
@end

@implementation QuitSpyPanel
- (void)orderFrontRegardless {
    self.orderFrontCount++;
}
- (void)makeKeyAndOrderFront:(id)sender {
    (void)sender;
    self.makeKeyCount++;
}
@end

static void reset_quit_test_state(void) {
    resume_suspended_quit_events();
    atomic_store_explicit(&g_quit_requested, false, memory_order_release);
    atomic_store_explicit(&g_launch_ae_checked, false, memory_order_release);
}

static uint32_t drain_quit_events(uint64_t h) {
    HostEvent ev[16];
    uint32_t quits = 0u;
    for (uint64_t n; (n = blood_ui_poll(h, 0, ev, 16)) > 0;) {
        for (uint64_t i = 0; i < n; i++) {
            if (ev[i].kind == 10u) quits++;
        }
    }
    return quits;
}

static QuitSpyPanel *make_quit_spy_panel(void) {
    QuitSpyPanel *p = [[QuitSpyPanel alloc] initWithContentRect:NSMakeRect(0, 0, 120, 60)
                                                      styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                                        backing:NSBackingStoreBuffered
                                                          defer:YES];
    p.releasedWhenClosed = NO;
    return p;
}

static double quit_test_now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

static void run_quit_ae_child(void) {
    alarm(5);
    register_quit_ae_atexit();
    g_app_delegate = [[UiAppDelegate alloc] init];
    [NSApp setDelegate:g_app_delegate];
    [NSApp finishLaunching];
    g_app_inited = true;

    uint64_t h = blood_ui_open(120, 60, (const uint8_t *)"quit-ae", 7,
                               UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X | UI_WINDOW_START_HIDDEN);
    assert(h != 0);
    MacShell *s = shell_for_handle(h);
    QuitSpyPanel *spy = make_quit_spy_panel();
    s->headless = false;
    s->is_panel = true;
    s->window = spy;

    // One non-blocking poll registers the Apple Event port before signaling the parent.
    HostEvent ev[16];
    (void)blood_ui_poll(h, 0, ev, 16);

    const char *fd_env = getenv("SB_QUIT_AE_READY_FD");
    assert(fd_env != NULL);
    int ready_fd = atoi(fd_env);
    const char msg[] = "READY\n";
    ssize_t wr = write(ready_fd, msg, sizeof(msg) - 1u);
    assert(wr == (ssize_t)(sizeof(msg) - 1u));
    close(ready_fd);

    bool saw_quit = false;
    for (int i = 0; i < 20 && !saw_quit; i++) {
        uint64_t n = blood_ui_poll(h, 200, ev, 16);
        for (uint64_t j = 0; j < n; j++) {
            if (ev[j].kind == 10u) saw_quit = true;
        }
    }
    assert(saw_quit);
    assert(atomic_load_explicit(&g_quit_requested, memory_order_acquire));
    pthread_mutex_lock(&g_quit_ae_mu);
    uint32_t suspended = g_quit_ae_count;
    pthread_mutex_unlock(&g_quit_ae_mu);
    assert(suspended == 1u);

    // A show requested while quitting must never order the panel front.
    assert(blood_ui_set_visible(h, 1) == 1u);
    assert(!atomic_load_explicit(&s->visible, memory_order_acquire));
    assert(spy.orderFrontCount == 0 && spy.makeKeyCount == 0);

    // Simulate async host shutdown; the sender's kAEWaitReply must stay blocked until exit(0).
    usleep(200 * 1000);
    s->window = nil;
    s->headless = true;
    blood_ui_close(h);
    exit(0);
}

static void test_quit_ae_subprocess_waits_for_shutdown(void) {
    char **argv = *_NSGetArgv();
    assert(argv && argv[0]);

    int pfd[2] = { -1, -1 };
    assert(pipe(pfd) == 0);

    posix_spawn_file_actions_t fa;
    assert(posix_spawn_file_actions_init(&fa) == 0);
    assert(posix_spawn_file_actions_addclose(&fa, pfd[0]) == 0);

    char fd_buf[32];
    snprintf(fd_buf, sizeof(fd_buf), "%d", pfd[1]);
    setenv("SB_QUIT_AE_READY_FD", fd_buf, 1);

    char *child_argv[] = { argv[0], (char *)"--quit-ae-child", NULL };
    pid_t cpid = 0;
    int sp = posix_spawn(&cpid, argv[0], &fa, NULL, child_argv, environ);
    unsetenv("SB_QUIT_AE_READY_FD");
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[1]);
    assert(sp == 0 && cpid > 0);

    char buf[16] = { 0 };
    ssize_t rd = read(pfd[0], buf, sizeof(buf) - 1u);
    close(pfd[0]);
    assert(rd > 0 && strncmp(buf, "READY", 5) == 0);

    NSAppleEventDescriptor *target = [NSAppleEventDescriptor descriptorWithProcessIdentifier:cpid];
    NSAppleEventDescriptor *ae = [NSAppleEventDescriptor appleEventWithEventClass:kCoreEventClass
                                                                          eventID:kAEQuitApplication
                                                                 targetDescriptor:target
                                                                         returnID:kAutoGenerateReturnID
                                                                    transactionID:kAnyTransactionID];
    AEDesc reply = { typeNull, NULL };
    double t0 = quit_test_now_ms();
    OSStatus st = AESendMessage(ae.aeDesc, &reply, kAEWaitReply | kAENeverInteract, 300);
    double dt = quit_test_now_ms() - t0;

    if (st == errAEEventNotPermitted || st == procNotFound) {
        // Headless environment without Apple Event delivery: terminate child cleanly and skip IPC timing.
        kill(cpid, SIGKILL);
        int status = 0;
        (void)waitpid(cpid, &status, 0);
        AEDisposeDesc(&reply);
        printf("shell_mac_test: skipped quit AE IPC timing (st=%d)\n", (int)st);
        return;
    }

    SInt32 err_num = 0;
    DescType actual = typeNull;
    Size actual_sz = 0;
    OSErr ge = AEGetParamPtr(&reply, keyErrorNumber, typeSInt32, &actual, &err_num, sizeof(err_num), &actual_sz);
    assert(st == noErr);
    assert(reply.descriptorType == typeAppleEvent);
    assert(ge != noErr || err_num == noErr);
    assert(dt >= 150.0);
    AEDisposeDesc(&reply);

    int status = 0;
    assert(waitpid(cpid, &status, 0) == cpid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_quit_lifecycle(void) {
    int argc = *_NSGetArgc();
    char **argv = *_NSGetArgv();
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--quit-ae-child") == 0) run_quit_ae_child();
    }

    UiAppDelegate *del = [[UiAppDelegate alloc] init];
    reset_quit_test_state();

    // 1. Zero live shells: applicationShouldTerminate: returns NSTerminateNow immediately.
    assert([del applicationShouldTerminate:NSApp] == NSTerminateNow);
    assert(atomic_load_explicit(&g_quit_requested, memory_order_acquire));

    // 2. Quit requested before blood_ui_open: starts hidden and immediately delivers Quit (10).
    uint64_t early = blood_ui_open(120, 60, (const uint8_t *)"early-quit", 10,
                                   UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X);
    assert(early != 0);
    assert(!atomic_load_explicit(&shell_for_handle(early)->visible, memory_order_acquire));
    assert(drain_quit_events(early) == 1u);
    blood_ui_close(early);

    // 3. Only closing shells left: applicationShouldTerminate: returns NSTerminateNow.
    reset_quit_test_state();
    uint64_t h = blood_ui_open(120, 60, (const uint8_t *)"quit", 4,
                               UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X | UI_WINDOW_START_HIDDEN);
    assert(h != 0);
    uint32_t slot = (uint32_t)(h & 0xFFFFFFFFu) - 1u;
    g_shell_closing[slot] = true;
    assert([del applicationShouldTerminate:NSApp] == NSTerminateNow);
    g_shell_closing[slot] = false;
    assert(drain_quit_events(h) == 0u);

    // 4. Live shell: [NSApp terminate:nil] must not deadlock and delivers Quit (10).
    reset_quit_test_state();
    id<NSApplicationDelegate> prev_del = NSApp.delegate;
    NSApp.delegate = del;
    alarm(3);
    [NSApp terminate:nil];
    alarm(0);
    NSApp.delegate = prev_del;
    assert(atomic_load_explicit(&g_quit_requested, memory_order_acquire));
    assert(drain_quit_events(h) == 1u);

    // 5. While g_quit_requested is set, showing/focusing/reopening never orders the panel front.
    MacShell *s = shell_for_handle(h);
    QuitSpyPanel *spy = make_quit_spy_panel();
    s->headless = false;
    s->is_panel = true;
    s->window = spy;
    assert(blood_ui_set_visible(0, 1) == 0u);
    assert(blood_ui_set_visible(h, 1) == 1u);
    assert(!atomic_load_explicit(&s->visible, memory_order_acquire));
    s->no_key = true;
    assert(blood_ui_set_visible(h, 1) == 1u);
    s->no_key = false;
    s->activating = true;
    assert(blood_ui_set_visible(h, 1) == 1u);
    s->activating = false;
    focus_nonactivating_panel(s);
    focus_window(s);
    assert([del applicationShouldHandleReopen:NSApp hasVisibleWindows:NO] == NO);
    assert(spy.orderFrontCount == 0 && spy.makeKeyCount == 0 && !spy.isVisible);
    assert(s->inbox_head == s->inbox_tail);

    // 5b. First show before blood_ui_poll peeks once and suppresses orderFront if quit fires.
    // Drain any queued NSEvent first so nextEventMatchingMask: enters the default run loop, and
    // schedule via CFRunLoopPerformBlock (synchronous on the run-loop pass, unlike GCD's port).
    while ([NSApp nextEventMatchingMask:NSEventMaskAny
                              untilDate:[NSDate distantPast]
                                 inMode:NSDefaultRunLoopMode
                                dequeue:YES] != nil) {}
    reset_quit_test_state();
    bool prev_inited = g_app_inited;
    g_app_inited = true;
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopDefaultMode, ^{ (void)fan_out_quit(); });
    CFRunLoopWakeUp(CFRunLoopGetMain());
    assert(blood_ui_set_visible(h, 1) == 1u);
    g_app_inited = prev_inited;
    assert(atomic_load_explicit(&g_launch_ae_checked, memory_order_acquire));
    assert(atomic_load_explicit(&g_quit_requested, memory_order_acquire));
    assert(!atomic_load_explicit(&s->visible, memory_order_acquire));
    assert(spy.orderFrontCount == 0 && spy.makeKeyCount == 0 && !spy.isVisible);
    assert(drain_quit_events(h) == 1u);

    // 5c. Bare Cmd+Q reaches the host as a Key (7) event instead of being swallowed by the
    //     main-menu Quit item (#1833), while clicking Quit (cmdQuit:) still delivers Quit (10).
    reset_quit_test_state();
    NSMenu *prev_menu = NSApp.mainMenu;
    build_native_menus(del, @"Switchblade");
    NSPanel *key_panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 120, 60)
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
    key_panel.releasedWhenClosed = NO;
    s->window = key_panel;
    // Pick the hardware key that yields 'q' with Command on the active layout (e.g. Dvorak).
    unsigned short q_kc = kVK_ANSI_Q;
    for (unsigned short cand = 0; cand < 128; cand++) {
        NSEvent *probe = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint
                                     modifierFlags:NSEventModifierFlagCommand timestamp:0
                                      windowNumber:key_panel.windowNumber context:nil
                                        characters:@"q" charactersIgnoringModifiers:@"q"
                                         isARepeat:NO keyCode:cand];
        NSString *mapped = [probe charactersByApplyingModifiers:NSEventModifierFlagCommand];
        if ([mapped.lowercaseString isEqualToString:@"q"]) { q_kc = cand; break; }
    }
    NSEvent *cmd_q = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                      location:NSZeroPoint
                                 modifierFlags:NSEventModifierFlagCommand
                                     timestamp:0
                                  windowNumber:key_panel.windowNumber
                                       context:nil
                                    characters:@"q"
                   charactersIgnoringModifiers:@"q"
                                     isARepeat:NO
                                       keyCode:q_kc];
    [NSApp postEvent:cmd_q atStart:YES];
    bool saw_q_key = false;
    bool saw_q_quit = false;
    HostEvent qev[16];
    for (int pass = 0; pass < 4; pass++) {
        uint64_t qn = blood_ui_poll(h, 0, qev, 16);
        for (uint64_t i = 0; i < qn; i++) {
            if (qev[i].kind == 7u && qev[i].a == 'q' && (qev[i].mods & UI_MOD_CMD) != 0u) saw_q_key = true;
            if (qev[i].kind == 10u) saw_q_quit = true;
        }
    }
    assert(saw_q_key && !saw_q_quit);
    assert(!atomic_load_explicit(&g_quit_requested, memory_order_acquire));

    // 5d. While shortcut capture is active, Control+Command+F reaches the host as a Key (7) event
    //     instead of being swallowed by the View > Enter Full Screen menu item (#1903).
    unsigned short f_kc = kVK_ANSI_F;
    for (unsigned short cand = 0; cand < 128; cand++) {
        NSEvent *probe = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint
                                     modifierFlags:NSEventModifierFlagCommand timestamp:0
                                      windowNumber:key_panel.windowNumber context:nil
                                        characters:@"f" charactersIgnoringModifiers:@"f"
                                         isARepeat:NO keyCode:cand];
        NSString *mapped = [probe charactersByApplyingModifiers:NSEventModifierFlagCommand];
        if ([mapped.lowercaseString isEqualToString:@"f"]) { f_kc = cand; break; }
    }
    assert(blood_mac_set_shortcut_capture(h, 1) == 1u);
    NSArray<NSString *> *f_chars = @[ @"f", @"\x06" ];
    for (NSString *ch in f_chars) {
        NSEvent *ctrl_cmd_f = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                               location:NSZeroPoint
                                          modifierFlags:(NSEventModifierFlagCommand | NSEventModifierFlagControl)
                                              timestamp:0
                                           windowNumber:key_panel.windowNumber
                                                context:nil
                                             characters:ch
                            charactersIgnoringModifiers:@"f"
                                              isARepeat:NO
                                                keyCode:f_kc];
        [NSApp postEvent:ctrl_cmd_f atStart:YES];
        bool saw_f_key = false;
        HostEvent fev[16];
        for (int pass = 0; pass < 4; pass++) {
            uint64_t fn = blood_ui_poll(h, 0, fev, 16);
            for (uint64_t i = 0; i < fn; i++) {
                uint32_t want = UI_MOD_CMD | UI_MOD_CTRL;
                if (fev[i].kind == 7u && fev[i].a == 'f' && (fev[i].mods & want) == want) {
                    saw_f_key = true;
                }
            }
        }
        assert(saw_f_key);
    }
    assert(blood_mac_set_shortcut_capture(h, 0) == 1u);

    [NSApp setMainMenu:prev_menu];
    [key_panel close];

    // 6. cmdQuit: delivers Quit (10) and blood_ui_close tears down cleanly.
    reset_quit_test_state();
    s->window = nil;
    s->headless = true;
    [del cmdQuit:nil];
    assert(atomic_load_explicit(&g_quit_requested, memory_order_acquire));
    assert(drain_quit_events(h) == 1u);
    blood_ui_close(h);

    // 7. Real kAEQuitApplication stays suspended until process exit (no early userCanceledErr).
    reset_quit_test_state();
    test_quit_ae_subprocess_waits_for_shutdown();
    reset_quit_test_state();

    // 8. Uploaded sRGB RGBA8 images convert to the Display P3 target without oversaturating,
    //    matching app quad fills converted with the same D65 matrix (#1890).
    {
        static const uint8_t swatches[4][3] = {
            { 128, 128, 128 },
            { 200,  60,  40 },
            {  40, 160,  60 },
            { 222, 184, 150 },
        };
        uint64_t ch = blood_ui_open(128, 64, (const uint8_t *)"cs", 2,
                                    UI_WINDOW_HEADLESS_DAEMON | UI_WINDOW_SCALE_1X);
        assert(ch != 0);
        ImageInst imgs[4];
        QuadInst quads[4];
        memset(imgs, 0, sizeof(imgs));
        memset(quads, 0, sizeof(quads));
        for (uint32_t i = 0; i < 4; i++) {
            uint8_t px[4 * 4 * 4];
            for (size_t k = 0; k < 16; k++) {
                px[k * 4 + 0] = swatches[i][0];
                px[k * 4 + 1] = swatches[i][1];
                px[k * 4 + 2] = swatches[i][2];
                px[k * 4 + 3] = 255;
            }
            uint64_t slot = blood_ui_image(ch, 0, px, sizeof(px), 4, 4);
            assert(slot != 0);
            imgs[i].rect = (blood_f32x4){ (float)(i * 32), 0.0f, 32.0f, 32.0f };
            imgs[i].uv = (blood_f32x4){ 0.0f, 0.0f, 1.0f, 1.0f };
            imgs[i].tint = (blood_f16x4){ 1.0f, 1.0f, 1.0f, 1.0f };
            imgs[i].image = (uint32_t)slot;

            float lin[3];
            for (int c = 0; c < 3; c++) {
                float v = (float)swatches[i][c] / 255.0f;
                lin[c] = (v <= 0.04045f) ? (v / 12.92f) : powf((v + 0.055f) / 1.055f, 2.4f);
            }
            float pr = 0.8224620f * lin[0] + 0.1775380f * lin[1];
            float pg = 0.0331942f * lin[0] + 0.9668058f * lin[1];
            float pb = 0.0170826f * lin[0] + 0.0723974f * lin[1] + 0.9105199f * lin[2];
            quads[i].rect = (blood_f32x4){ (float)(i * 32), 32.0f, 32.0f, 32.0f };
            quads[i].fill = (blood_f16x4){ (_Float16)pr, (_Float16)pg, (_Float16)pb, 1.0f };
        }
        (void)blood_ui_present_frame(ch, quads, 4, NULL, 0, NULL, 0, NULL, 0, NULL, 0,
                                     NULL, 0, imgs, 4, NULL, 0, 2u, 0);
        char dir_tmpl[] = "/private/tmp/sb_img_cs.XXXXXX";
        char *dir = mkdtemp(dir_tmpl);
        assert(dir != NULL);
        char png_path[256];
        snprintf(png_path, sizeof(png_path), "%s/frame.png", dir);
        assert(blood_ui_screenshot(ch, (const uint8_t *)png_path, strlen(png_path)) == 1u);
        blood_ui_close(ch);

        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)png_path, (CFIndex)strlen(png_path), false);
        CGImageSourceRef src = url ? CGImageSourceCreateWithURL(url, NULL) : NULL;
        CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
        assert(img != NULL && CGImageGetWidth(img) == 128 && CGImageGetHeight(img) == 64);
        uint8_t *out = calloc(128 * 64, 4);
        assert(out != NULL);
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef ctx = CGBitmapContextCreate(out, 128, 64, 8, 128 * 4, srgb,
                                                 (CGBitmapInfo)(kCGBitmapByteOrder32Big | kCGImageAlphaPremultipliedLast));
        assert(ctx != NULL);
        CGContextDrawImage(ctx, CGRectMake(0, 0, 128, 64), img);
        CGContextRelease(ctx);
        CGColorSpaceRelease(srgb);
        CGImageRelease(img);
        CFRelease(src);
        CFRelease(url);
        unlink(png_path);
        rmdir(dir);

        for (uint32_t i = 0; i < 4; i++) {
            size_t cx = i * 32u + 16u;
            const uint8_t *ip = out + (16u * 128u + cx) * 4u;
            const uint8_t *qp = out + (48u * 128u + cx) * 4u;
            for (int c = 0; c < 3; c++) {
                int di = (int)ip[c] - (int)swatches[i][c];
                int dq = (int)qp[c] - (int)swatches[i][c];
                assert(di >= -2 && di <= 2);
                assert(dq >= -2 && dq <= 2);
            }
        }
        free(out);
    }
}
