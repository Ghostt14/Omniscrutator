// Media transport and Now Playing for Switchblade (libs/switchblade_host/mac/media_mac.m): MediaRemote first
// (private but dlopen-able, no TCC grant), then the running Music/Spotify app over AppleScript,
// then a single active-tab sweep of a running Brave/Chrome/Safari for a media page. Both
// fallbacks are gated on an existing Automation grant (never prompting in the background). Reads run on a
// background queue with one bounded wait, last-wins, so the panel never blocks and never polls at
// 1 Hz. Transport prefers MRMediaRemoteSendCommand and falls back to the HID media keys.
#import <Cocoa/Cocoa.h>
#import <ImageIO/ImageIO.h>
#import <ApplicationServices/ApplicationServices.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// IOKit publishes the NX media key codes; the plain __APPLE__ SDK provides them inline.
#include <IOKit/hidsystem/ev_keymap.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"
#include "ae_perm_mac.h"

static G2AePermPool g_ae_perm_pool = G2_AE_PERM_POOL_INIT;

OSStatus g2_ae_permission(NSString *target_id, bool ask_user) {
    if (!g2_bundle_is_running(target_id)) return procNotFound;
    if (ask_user && [NSThread isMainThread]) ask_user = false;
    const char *utf8 = target_id.UTF8String;
    if (!utf8 || utf8[0] == '\0') return paramErr;
    return g2_ae_perm_check(&g_ae_perm_pool, utf8, ask_user, G2_AE_PERM_TIMEOUT_MS,
                            g2_ae_perm_system_probe, NULL, g2_ae_perm_default_log, NULL);
}

#define MEDIA_TSV_CAP      4096u
#define MEDIA_ART_MAX_PX   128u
#define MEDIA_WAIT_MS      300
#define MEDIA_FIELD_MAX    192u
#define MEDIA_PATH_MAX     512u

// ============================================================================
// MediaRemote.framework, loaded once and never required
// ============================================================================
typedef Boolean (*MRMediaSendFn)(int32_t command, CFDictionaryRef options);
typedef void (*MRMediaInfoFn)(dispatch_queue_t queue, void (^block)(CFDictionaryRef info));
typedef void (*MRMediaPlayingFn)(dispatch_queue_t queue, void (^block)(Boolean playing));
typedef void (*MRMediaPidFn)(dispatch_queue_t queue, void (^block)(int32_t pid));

static MRMediaSendFn    g_mr_send = NULL;
static MRMediaInfoFn    g_mr_info = NULL;
static MRMediaPlayingFn g_mr_playing = NULL;
static MRMediaPidFn     g_mr_pid = NULL;

static void media_load_mediaremote(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/PrivateFrameworks/MediaRemote.framework/MediaRemote", RTLD_LAZY);
        if (!h) return;
        g_mr_send = (MRMediaSendFn)dlsym(h, "MRMediaRemoteSendCommand");
        g_mr_info = (MRMediaInfoFn)dlsym(h, "MRMediaRemoteGetNowPlayingInfo");
        g_mr_playing = (MRMediaPlayingFn)dlsym(h, "MRMediaRemoteGetNowPlayingApplicationIsPlaying");
        g_mr_pid = (MRMediaPidFn)dlsym(h, "MRMediaRemoteGetNowPlayingApplicationPID");
    });
}

// The MediaRemote dictionary keys are their own names; the framework exports them as data symbols
// only in some builds, so the literals keep this file load-order independent.
static NSString *const kMediaTitle = @"kMRMediaRemoteNowPlayingInfoTitle";
static NSString *const kMediaArtist = @"kMRMediaRemoteNowPlayingInfoArtist";
static NSString *const kMediaAlbum = @"kMRMediaRemoteNowPlayingInfoAlbum";
static NSString *const kMediaDuration = @"kMRMediaRemoteNowPlayingInfoDuration";
static NSString *const kMediaElapsed = @"kMRMediaRemoteNowPlayingInfoElapsedTime";
static NSString *const kMediaArtwork = @"kMRMediaRemoteNowPlayingInfoArtworkData";

// ============================================================================
// The snapshot every path fills, and the one TSV row it becomes
// ============================================================================
typedef struct {
    char status[16];
    char app[MEDIA_FIELD_MAX];
    char bundle[MEDIA_FIELD_MAX];
    char title[MEDIA_FIELD_MAX];
    char artist[MEDIA_FIELD_MAX];
    char album[MEDIA_FIELD_MAX];
    int64_t pos_ms;
    int64_t dur_ms;
    char art_path[MEDIA_PATH_MAX];
} MediaSnap;

static void media_snap_reset(MediaSnap *s) {
    memset(s, 0, sizeof(*s));
    snprintf(s->status, sizeof(s->status), "%s", "stopped");
}

// "playing", "paused" or "stopped" from a script or MediaRemote word.
static void media_status_word(const char *raw, char *out, size_t cap) {
    if (!raw || !raw[0]) {
        snprintf(out, cap, "%s", "stopped");
        return;
    }
    if (strcmp(raw, "playing") == 0 || strcmp(raw, "Playing") == 0 ||
        strcmp(raw, "fast forwarding") == 0 || strcmp(raw, "rewinding") == 0) {
        snprintf(out, cap, "%s", "playing");
    } else if (strcmp(raw, "paused") == 0 || strcmp(raw, "Paused") == 0) {
        snprintf(out, cap, "%s", "paused");
    } else {
        snprintf(out, cap, "%s", "stopped");
    }
}

static void media_snap_tsv(const MediaSnap *s, NSMutableString *out) {
    [out appendFormat:@"NOW\t%s\t%s\t%s\t%s\t%s\t%s\t%lld\t%lld\t%s\n",
        s->status, s->app, s->bundle, s->title, s->artist, s->album,
        (long long)s->pos_ms, (long long)s->dur_ms, s->art_path];
}

// ============================================================================
// Artwork: at most 128x128 PNG, 0600, named from the artwork bytes so a repeat is free
// ============================================================================
static void media_save_artwork(NSData *data, NSString *dir, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!data || data.length == 0 || dir.length == 0) return;

    uint64_t h = g2_fnv1a64_nonzero(data.bytes, (size_t)data.length);
    NSString *path = [dir stringByAppendingPathComponent:
        [NSString stringWithFormat:@"np-%016llx.png", (unsigned long long)h]];
    const char *fs_path = path.fileSystemRepresentation;
    if (!fs_path) return;

    if ([[NSFileManager defaultManager] fileExistsAtPath:path]) {
        snprintf(out, cap, "%s", fs_path);
        return;
    }

    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data,
        (__bridge CFDictionaryRef)@{ (__bridge NSString *)kCGImageSourceShouldCache: @NO });
    if (!src) return;
    NSDictionary *opts = @{
        (__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
        (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize: @(MEDIA_ART_MAX_PX),
        (__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform: @YES,
        (__bridge NSString *)kCGImageSourceShouldCache: @NO,
        (__bridge NSString *)kCGImageSourceShouldCacheImmediately: @NO,
    };
    CGImageRef img = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
    CFRelease(src);
    if (!img) return;

    NSData *png = g2_encode_cgimage(img, CFSTR("public.png"));
    CGImageRelease(img);
    if (png.length > 0 &&
        switchblade_mac_write_private_file((const uint8_t *)fs_path, strlen(fs_path),
                                    (const uint8_t *)png.bytes, png.length)) {
        snprintf(out, cap, "%s", fs_path);
    }
}

// ============================================================================
// Step 1: MediaRemote (bounded wait, ARC-owned per-call probe so overlapping or late callbacks never race)
// ============================================================================
@interface Gui2MediaProbe : NSObject {
@public
    pthread_mutex_t mu;
    bool    closed;
    bool    got_playing;
    bool    got_pid;
    Boolean playing;
    int32_t pid;
    int64_t pos_ms;
    int64_t dur_ms;
    char    title[MEDIA_FIELD_MAX];
    char    artist[MEDIA_FIELD_MAX];
    char    album[MEDIA_FIELD_MAX];
    char    art_path[MEDIA_PATH_MAX];
}
@end

@implementation Gui2MediaProbe
- (instancetype)init {
    if ((self = [super init])) {
        pthread_mutex_init(&mu, NULL);
    }
    return self;
}
- (void)dealloc {
    pthread_mutex_destroy(&mu);
}
@end

static double media_number(NSDictionary *info, NSString *key) {
    id v = [info objectForKey:key];
    if ([v isKindOfClass:[NSNumber class]]) return [(NSNumber *)v doubleValue];
    if ([v isKindOfClass:[NSString class]]) return [(NSString *)v doubleValue];
    return 0.0;
}

static NSString *media_text(NSDictionary *info, NSString *key) {
    id v = [info objectForKey:key];
    if ([v isKindOfClass:[NSString class]]) return (NSString *)v;
    if ([v isKindOfClass:[NSNumber class]]) return [(NSNumber *)v stringValue];
    return @"";
}

static void media_app_from_pid(int32_t pid, char *app, size_t app_cap, char *bundle, size_t bundle_cap) {
    if (pid <= 0) return;
    NSRunningApplication *ra = [NSRunningApplication runningApplicationWithProcessIdentifier:(pid_t)pid];
    if (!ra) return;
    g2_copy_tsv_field(ra.localizedName ?: @"", app, app_cap);
    g2_copy_tsv_field(ra.bundleIdentifier ?: @"", bundle, bundle_cap);
}

// Direct unentitled MediaRemote metadata reads are denied by mediaremoted (Code=3) on macOS 15.4+.
// Transport commands (MRMediaRemoteSendCommand) stay enabled.
static bool media_mr_reads_allowed_for_version(NSOperatingSystemVersion v) {
    if (v.majorVersion != 15) return v.majorVersion < 15;
    return v.minorVersion < 4;
}

static bool media_mr_reads_allowed(void) {
    return media_mr_reads_allowed_for_version(NSProcessInfo.processInfo.operatingSystemVersion);
}

static bool media_mr_snapshot(MediaSnap *snap, NSString *art_dir) {
    if (!media_mr_reads_allowed()) return false;
    media_load_mediaremote();
    if (!g_mr_info) return false;

    Gui2MediaProbe *p = [[Gui2MediaProbe alloc] init];
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);

    g_mr_info(q, ^(CFDictionaryRef info) {
        @autoreleasepool {
            NSDictionary *dict = info ? (__bridge NSDictionary *)info : nil;
            if (dict) {
                NSString *title = media_text(dict, kMediaTitle);
                NSString *artist = media_text(dict, kMediaArtist);
                NSString *album = media_text(dict, kMediaAlbum);
                double dur = media_number(dict, kMediaDuration);
                double pos = media_number(dict, kMediaElapsed);
                char art[MEDIA_PATH_MAX];
                art[0] = '\0';
                id art_data = [dict objectForKey:kMediaArtwork];
                if ([art_data isKindOfClass:[NSData class]]) {
                    media_save_artwork((NSData *)art_data, art_dir, art, sizeof(art));
                }
                pthread_mutex_lock(&p->mu);
                if (!p->closed) {
                    g2_copy_tsv_field(title, p->title, sizeof(p->title));
                    g2_copy_tsv_field(artist, p->artist, sizeof(p->artist));
                    g2_copy_tsv_field(album, p->album, sizeof(p->album));
                    p->dur_ms = dur > 0.0 ? (int64_t)(dur * 1000.0) : 0;
                    p->pos_ms = pos > 0.0 ? (int64_t)(pos * 1000.0) : 0;
                    memcpy(p->art_path, art, sizeof(p->art_path));
                }
                pthread_mutex_unlock(&p->mu);
            }
        }
        dispatch_semaphore_signal(sem);
    });

    if (g_mr_playing) {
        g_mr_playing(q, ^(Boolean playing) {
            pthread_mutex_lock(&p->mu);
            if (!p->closed) {
                p->playing = playing;
                p->got_playing = true;
            }
            pthread_mutex_unlock(&p->mu);
            dispatch_semaphore_signal(sem);
        });
    } else {
        dispatch_semaphore_signal(sem);
    }

    if (g_mr_pid) {
        g_mr_pid(q, ^(int32_t pid) {
            pthread_mutex_lock(&p->mu);
            if (!p->closed) {
                p->pid = pid;
                p->got_pid = true;
            }
            pthread_mutex_unlock(&p->mu);
            dispatch_semaphore_signal(sem);
        });
    } else {
        dispatch_semaphore_signal(sem);
    }

    dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, (int64_t)MEDIA_WAIT_MS * NSEC_PER_MSEC);
    for (int i = 0; i < 3; i++) {
        if (dispatch_semaphore_wait(sem, deadline) != 0) break;
    }

    pthread_mutex_lock(&p->mu);
    p->closed = true;
    memcpy(snap->title, p->title, sizeof(snap->title));
    memcpy(snap->artist, p->artist, sizeof(snap->artist));
    memcpy(snap->album, p->album, sizeof(snap->album));
    snap->pos_ms = p->pos_ms;
    snap->dur_ms = p->dur_ms;
    memcpy(snap->art_path, p->art_path, sizeof(snap->art_path));
    Boolean got_playing = p->got_playing;
    Boolean playing = p->playing;
    int32_t pid = p->got_pid ? p->pid : 0;
    pthread_mutex_unlock(&p->mu);

    if (got_playing) {
        media_status_word(playing ? "playing" : "paused", snap->status, sizeof(snap->status));
    }
    media_app_from_pid(pid, snap->app, sizeof(snap->app), snap->bundle, sizeof(snap->bundle));
    return snap->title[0] != '\0';
}

// ============================================================================
// Step 2: the running Music or Spotify app over AppleScript (only when already granted; never prompts)
// ============================================================================
typedef struct {
    bool    ok;
    char    status[16];
    char    title[MEDIA_FIELD_MAX];
    char    artist[MEDIA_FIELD_MAX];
    char    album[MEDIA_FIELD_MAX];
    int64_t pos_ms;
    int64_t dur_ms;
} ScriptMedia;

static dispatch_queue_t media_script_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = g2_serial_queue("switchblade.media.script", QOS_CLASS_USER_INITIATED);
    });
    return q;
}

static os_log_t media_log(void) {
    static os_log_t log;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ log = os_log_create("com.anomaly.switchblade", "media"); });
    return log;
}

static NSString *media_run_script(NSString *source) {
    if (source.length == 0) return @"";
    __block NSString *result = @"";
    dispatch_sync(media_script_queue(), ^{
        @autoreleasepool {
            NSAppleScript *script = [[NSAppleScript alloc] initWithSource:source];
            if (!script) return;
            NSDictionary *err = nil;
            NSAppleEventDescriptor *desc = [script executeAndReturnError:&err];
            if (!desc || err) {
                id code = err[NSAppleScriptErrorNumber];
                if ([code isKindOfClass:[NSNumber class]]) {
                    os_log_error(media_log(), "media: AppleScript failed (error=%{public}ld)",
                                 (long)[(NSNumber *)code integerValue]);
                }
                return;
            }
            NSString *s = [desc stringValue];
            if (s.length > 0) result = s;
        }
    });
    return result;
}

static NSString *media_music_source(NSString *bundle_id) {
    return [NSString stringWithFormat:
        @"with timeout of 4 seconds\n"
         "tell application id \"%@\"\n"
         "  if it is not running then return \"\"\n"
         "  try\n"
         "    set playState to (player state as text)\n"
         "    set tn to (name of current track)\n"
         "    set ar to (artist of current track)\n"
         "    set al to (album of current track)\n"
         "    set p to (player position) as integer\n"
         "    set d to (duration of current track) as integer\n"
         "    return playState & tab & tn & tab & ar & tab & al & tab & (p as text) & tab & (d as text)\n"
         "  on error\n"
         "    return \"\"\n"
         "  end try\n"
         "end tell\n"
         "end timeout", bundle_id];
}

static ScriptMedia media_script_snapshot(NSString *bundle_id, bool spotify) {
    ScriptMedia out;
    memset(&out, 0, sizeof(out));
    NSString *raw = media_run_script(media_music_source(bundle_id));
    if (raw.length == 0) return out;
    NSString *trimmed = [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    NSArray<NSString *> *f = [trimmed componentsSeparatedByString:@"\t"];
    if (f.count < 6) return out;
    media_status_word(f[0].UTF8String, out.status, sizeof(out.status));
    g2_copy_tsv_field(f[1], out.title, sizeof(out.title));
    g2_copy_tsv_field(f[2], out.artist, sizeof(out.artist));
    g2_copy_tsv_field(f[3], out.album, sizeof(out.album));
    // Both apps report the position in seconds; Spotify's duration is milliseconds, Music's seconds.
    int64_t pos = (int64_t)[f[4] longLongValue];
    int64_t dur = (int64_t)[f[5] longLongValue];
    out.pos_ms = pos > 0 ? pos * 1000 : 0;
    out.dur_ms = dur > 0 ? (spotify ? dur : dur * 1000) : 0;
    out.ok = out.title[0] != '\0';
    return out;
}

// Higher rank wins: playing (2) > paused (1) > stopped (0).
static int media_status_rank(const char *status) {
    if (strcmp(status, "playing") == 0) return 2;
    if (strcmp(status, "paused") == 0) return 1;
    return 0;
}

// Returns true once a playing track is selected so callers can skip polling remaining apps.
static bool media_consider_native(MediaSnap *snap, int *best_rank,
                                  NSString *name, NSString *bundle, const ScriptMedia *sm) {
    if (!sm || !sm->ok) return false;
    int rank = media_status_rank(sm->status);
    if (rank <= *best_rank) return false;
    *best_rank = rank;
    snprintf(snap->status, sizeof(snap->status), "%s", sm->status);
    g2_copy_tsv_field(name, snap->app, sizeof(snap->app));
    g2_copy_tsv_field(bundle, snap->bundle, sizeof(snap->bundle));
    memcpy(snap->title, sm->title, sizeof(snap->title));
    memcpy(snap->artist, sm->artist, sizeof(snap->artist));
    memcpy(snap->album, sm->album, sizeof(snap->album));
    snap->pos_ms = sm->pos_ms;
    snap->dur_ms = sm->dur_ms;
    return rank == 2;
}

// Supported Automation targets for Now Playing: native players first (Music, Spotify), then
// browsers (Brave, Chrome, Safari). Shared by silent polls and explicit permission requests.
#define MEDIA_PERM_TARGET_COUNT 5u
static NSString *const kMediaPermTargets[MEDIA_PERM_TARGET_COUNT] = {
    @"com.apple.Music",
    @"com.spotify.client",
    @"com.brave.Browser",
    @"com.google.Chrome",
    @"com.apple.Safari",
};

// Packed at bits 9..10 in switchblade_mac_permissions_status.
typedef enum {
    MediaPermAsk = 0,
    MediaPermGranted = 1,
    MediaPermDenied = 2,
    MediaPermNoRunningApp = 3,
} MediaPermState;

typedef enum {
    MediaPermActPrompt = 0,
    MediaPermActOpenPane = 1,
    MediaPermActNoPlayer = 2,
} MediaPermAction;

typedef OSStatus (*MediaAeCheckFn)(NSString *target_id, bool ask_user, void *ctx);

static _Atomic uint32_t g_media_perm_state = (uint32_t)MediaPermNoRunningApp;
static _Atomic bool     g_media_perm_prompt_active = false;
static _Atomic bool     g_media_perm_request_inflight = false;
static _Atomic bool     g_media_perm_refocus = false;

static MediaPermState media_perm_aggregate(const OSStatus *statuses, size_t count) {
    bool any_granted = false;
    bool any_ask = false;
    bool any_denied = false;
    for (size_t i = 0; i < count; i++) {
        OSStatus st = statuses[i];
        if (st == noErr) any_granted = true;
        else if (st == errAEEventWouldRequireUserConsent) any_ask = true;
        else if (st == errAEEventNotPermitted) any_denied = true;
    }
    if (any_ask) return MediaPermAsk;
    if (any_denied) return MediaPermDenied;
    if (any_granted) return MediaPermGranted;
    return MediaPermNoRunningApp;
}

static MediaPermAction media_perm_action(MediaPermState state) {
    switch (state) {
        case MediaPermAsk: return MediaPermActPrompt;
        case MediaPermDenied:
        case MediaPermGranted: return MediaPermActOpenPane;
        case MediaPermNoRunningApp:
        default: return MediaPermActNoPlayer;
    }
}

static OSStatus media_ae_check_system(NSString *target_id, bool ask_user, void *ctx) {
    (void)ctx;
    return g2_ae_permission(target_id, ask_user);
}

// Background preflight is strictly non-prompting (ask_user = false) and never launches closed apps.
static MediaPermState media_perm_collect_with(OSStatus out[MEDIA_PERM_TARGET_COUNT],
                                              MediaAeCheckFn check_fn, void *ctx) {
    for (size_t i = 0; i < MEDIA_PERM_TARGET_COUNT; i++) {
        out[i] = check_fn(kMediaPermTargets[i], false, ctx);
    }
    return media_perm_aggregate(out, MEDIA_PERM_TARGET_COUNT);
}

static MediaPermState media_perm_collect_silent(OSStatus out[MEDIA_PERM_TARGET_COUNT]) {
    MediaPermState state = media_perm_collect_with(out, media_ae_check_system, NULL);
    atomic_store(&g_media_perm_state, (uint32_t)state);
    return state;
}

bool gui2_media_perm_prompt_active(void) {
    return atomic_load(&g_media_perm_prompt_active);
}

bool gui2_media_perm_take_refocus(void) {
    return atomic_exchange(&g_media_perm_refocus, false);
}

uint64_t gui2_media_perm_bits(void) {
    return (uint64_t)(atomic_load(&g_media_perm_state) & 3u);
}

static dispatch_queue_t media_perm_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = g2_serial_queue("switchblade.media.perm", QOS_CLASS_USER_INITIATED);
    });
    return q;
}

uint64_t gui2_media_manage_access(uint64_t host) {
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h) return 0uLL;
    bool expected = false;
    if (!atomic_compare_exchange_strong(&g_media_perm_request_inflight, &expected, true)) {
        return 1uLL;
    }
    dispatch_async(media_perm_queue(), ^{
        @autoreleasepool {
            OSStatus perms[MEDIA_PERM_TARGET_COUNT];
            MediaPermState state = media_perm_collect_silent(perms);
            MediaPermAction act = media_perm_action(state);
            if (act == MediaPermActPrompt) {
                bool prompted = false;
                atomic_store(&g_media_perm_prompt_active, true);
                for (size_t i = 0; i < MEDIA_PERM_TARGET_COUNT; i++) {
                    if (g2_ae_decide(perms[i], true) != G2AeAsk) continue;
                    (void)g2_ae_permission(kMediaPermTargets[i], true);
                    prompted = true;
                }
                atomic_store(&g_media_perm_prompt_active, false);
                (void)media_perm_collect_silent(perms);
                if (prompted) atomic_store(&g_media_perm_refocus, true);
                if (!switchblade_mac_media_request(h, NULL, 0)) {
                    switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_MEDIA_READY);
                }
            } else if (act == MediaPermActOpenPane) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (switchblade_desktop_is_headless()) return;
                    (void)desktop_open_pref_pane(@"x-apple.systempreferences:com.apple.preference.security?Privacy_Automation");
                });
                switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_MEDIA_READY);
            } else {
                switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_MEDIA_READY);
            }
        }
        atomic_store(&g_media_perm_request_inflight, false);
    });
    return 1uLL;
}

static bool media_try_native_apps(MediaSnap *snap, const OSStatus perms[MEDIA_PERM_TARGET_COUNT]) {
    const size_t order[2] = { 1u, 0u }; // Spotify first, then Music (keeps paused tie-break).
    NSString *names[2] = { @"Spotify", @"Music" };
    int best_rank = -1;
    for (int i = 0; i < 2; i++) {
        size_t ti = order[i];
        // Background Now Playing polls must never trigger an Automation TCC prompt.
        if (g2_ae_decide(perms[ti], false) != G2AeRun) continue;
        NSString *app_id = kMediaPermTargets[ti];
        ScriptMedia sm = media_script_snapshot(app_id, i == 0);
        if (media_consider_native(snap, &best_rank, names[i], app_id, &sm)) break;
    }
    return best_rank >= 0;
}

// ============================================================================
// Step 3: the front tab of a running Brave/Chrome/Safari (only when already granted; never prompts)
// ============================================================================
// Use the browsers' scripting dictionary codes directly. Compiling even a short
// AppleScript for every poll loads the scripting runtime into the launcher.
static NSAppleEventDescriptor *media_spec(DescType type, DescType form,
                                         NSAppleEventDescriptor *key, NSAppleEventDescriptor *parent) {
    NSAppleEventDescriptor *record = [NSAppleEventDescriptor recordDescriptor];
    [record setDescriptor:[NSAppleEventDescriptor descriptorWithTypeCode:type] forKeyword:keyAEDesiredClass];
    [record setDescriptor:[NSAppleEventDescriptor descriptorWithEnumCode:form] forKeyword:keyAEKeyForm];
    [record setDescriptor:key forKeyword:keyAEKeyData];
    [record setDescriptor:parent forKeyword:keyAEContainer];
    return [record coerceToDescriptorType:typeObjectSpecifier];
}

static NSAppleEventDescriptor *media_property(NSAppleEventDescriptor *object, DescType property) {
    return media_spec(cProperty, formPropertyID, [NSAppleEventDescriptor descriptorWithTypeCode:property], object);
}

static NSAppleEventDescriptor *media_tab_event(NSString *bundle_id, bool title) {
    bool safari = [bundle_id isEqualToString:@"com.apple.Safari"];
    NSAppleEventDescriptor *target = [NSAppleEventDescriptor descriptorWithBundleIdentifier:bundle_id];
    NSAppleEventDescriptor *window = media_spec(cWindow, formAbsolutePosition,
        [NSAppleEventDescriptor descriptorWithInt32:1], [NSAppleEventDescriptor nullDescriptor]);
    NSAppleEventDescriptor *tab = media_property(window, safari ? 'cTab' : 'acTa');
    DescType property = title ? pName : (safari ? 'pURL' : 'URL ');
    NSAppleEventDescriptor *event = [NSAppleEventDescriptor appleEventWithEventClass:kAECoreSuite
        eventID:kAEGetData targetDescriptor:target returnID:kAutoGenerateReturnID transactionID:kAnyTransactionID];
    [event setParamDescriptor:media_property(tab, property) forKeyword:keyDirectObject];
    return event;
}

static NSString *media_tab_value(NSString *bundle_id, bool title) {
    NSAppleEventDescriptor *event = media_tab_event(bundle_id, title);
    NSAppleEventDescriptor *reply = [event sendEventWithOptions:NSAppleEventSendWaitForReply | NSAppleEventSendNeverInteract
                                                       timeout:4 error:NULL];
    if ([reply paramDescriptorForKeyword:keyErrorNumber].int32Value != 0) return nil;
    return [reply paramDescriptorForKeyword:keyDirectObject].stringValue;
}

static bool media_url_is_playback(NSString *url) {
    NSString *lower = url.lowercaseString;
    if (lower.length == 0) return false;
    return [lower containsString:@"youtube.com/watch"] ||
           [lower containsString:@"music.youtube.com"] ||
           [lower containsString:@"open.spotify.com"] ||
           [lower containsString:@"soundcloud.com"];
}

static NSString *media_strip_suffix(NSString *title, NSString *suffix) {
    if (title.length > suffix.length && [title.lowercaseString hasSuffix:suffix.lowercaseString]) {
        return [title substringToIndex:title.length - suffix.length];
    }
    return title;
}

static bool media_try_browser_tabs(MediaSnap *snap, const OSStatus perms[MEDIA_PERM_TARGET_COUNT]) {
    NSString *names[3] = { @"Brave", @"Chrome", @"Safari" };
    for (size_t i = 0; i < 3; i++) {
        size_t ti = 2u + i;
        // Background Now Playing polls must never trigger an Automation TCC prompt.
        if (g2_ae_decide(perms[ti], false) != G2AeRun) continue;
        NSString *app_id = kMediaPermTargets[ti];
        NSString *url = media_tab_value(app_id, false);
        if (!media_url_is_playback(url)) continue;
        NSString *name = media_tab_value(app_id, true);
        if (!name.length) continue;
        NSString *title = media_strip_suffix(name, @" - YouTube");
        snprintf(snap->status, sizeof(snap->status), "%s", "playing");
        g2_copy_tsv_field(names[i], snap->app, sizeof(snap->app));
        g2_copy_tsv_field(app_id, snap->bundle, sizeof(snap->bundle));
        g2_copy_tsv_field(title, snap->title, sizeof(snap->title));
        snap->pos_ms = 0;
        snap->dur_ms = 0;
        return true;
    }
    return false;
}

// ============================================================================
// Transport: MediaRemote first, HID media keys second (never in headless or demo runs)
// ============================================================================
static uint64_t media_hid_key(uint64_t cmd) {
    int32_t key = NX_KEYTYPE_PLAY;
    if (cmd == 4u) key = NX_KEYTYPE_NEXT;
    else if (cmd == 5u) key = NX_KEYTYPE_PREVIOUS;
    for (int down = 1; down >= 0; down--) {
        NSInteger flags = down ? 0xa00 : 0xb00;
        int32_t state = down ? 0xa : 0xb;
        NSEvent *event = [NSEvent otherEventWithType:NSEventTypeSystemDefined
                                            location:NSZeroPoint
                                       modifierFlags:(NSEventModifierFlags)flags
                                           timestamp:0.0
                                        windowNumber:0
                                             context:nil
                                             subtype:8
                                               data1:(key << 16) | (state << 8)
                                               data2:-1];
        CGEventRef cg = event.CGEvent;
        if (!cg) return 0;
        CGEventPost(kCGHIDEventTap, cg);
    }
    return 1;
}

uint64_t switchblade_mac_media_command(uint64_t host, uint64_t cmd) {
    if (!switchblade_desktop_live_host(host) || cmd < 1u || cmd > 5u) return 0;
    static const int32_t map[6] = { 0, 2, 0, 1, 4, 5 };
    media_load_mediaremote();
    if (g_mr_send) {
        Boolean sent = g_mr_send(map[cmd], NULL);
        if (sent) return 1;
    }
    return media_hid_key(cmd);
}

// ============================================================================
// The Blood seam: request off the main thread, read the last row, command pass-through
// ============================================================================
static char      g_media_buf[MEDIA_TSV_CAP];
static G2TsvSlot g_media_slot = G2_TSV_SLOT_INIT(g_media_buf, false);

static dispatch_queue_t media_poll_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = g2_serial_queue("switchblade.media.poll", QOS_CLASS_USER_INITIATED);
    });
    return q;
}

uint64_t switchblade_mac_media_request(uint64_t host, const uint8_t *art_dir, uint64_t art_dir_len) {
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h) return 0;
    NSString *dir = g2_ns_from_utf8(art_dir, art_dir_len) ?: @"";
    uint64_t seq = g2_tsv_slot_next_seq(&g_media_slot);

    dispatch_async(media_poll_queue(), ^{
        pthread_mutex_lock(&g_media_slot.mu);
        bool latest = (seq == g_media_slot.seq);
        pthread_mutex_unlock(&g_media_slot.mu);
        if (!latest) return;
        bool stored = false;
        @autoreleasepool {
            MediaSnap snap;
            media_snap_reset(&snap);
            OSStatus perms[MEDIA_PERM_TARGET_COUNT];
            (void)media_perm_collect_silent(perms);
            if (!media_mr_snapshot(&snap, dir)) {
                media_snap_reset(&snap);
                if (!media_try_native_apps(&snap, perms)) {
                    media_snap_reset(&snap);
                    (void)media_try_browser_tabs(&snap, perms);
                }
            }
            NSMutableString *tsv = [NSMutableString stringWithCapacity:512];
            media_snap_tsv(&snap, tsv);
            stored = g2_tsv_slot_store(&g_media_slot, seq, tsv);
        }
        if (stored) switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_MEDIA_READY);
    });
    return 1;
}

uint64_t switchblade_mac_media_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_slot_read(&g_media_slot, buf, cap, true);
}
