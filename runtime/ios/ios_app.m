/* ios_app.m - the iOS host: the app, its window, the game's thread, sound, the background, the phone's sensors.
 *
 * iOS port (2026-11-30); the Android host it stands in for is runtime/android/android_main.c, and the runtime sees the
 * same plat_window_* / plat_audio_open / android_* calls. The player's spec (iPhone 18 Pro Max):
 *   - SCREEN: the whole display at its own pixels (2868 x 1320, SDL_WINDOW_HIGH_PIXEL_DENSITY; SDL's UIKit window is
 *     made high density anyway by tools/ios/patch_sdl_ios.py), landscape only, no status bar, the home indicator dimmed.
 *     The game draws at the screen's shape (widescreen) and height (graphics.ini resolution_scale = screen).
 *   - 60 Hz: a display link asks for exactly 60: every frame of a 60 fps game is one refresh; vsync = on (FIFO) presents
 *     at the refresh. With frame generation on it asks for 120 (60 real + 60 made frames; ios_display_fg).
 *   - BACKGROUND: iOS ends an app that uses the GPU in the background. When the app stops being active (control centre,
 *     app switcher, home) the game is held (display_background_hold: no refresh is signalled, so it does not catch up
 *     later), the renderer lets go of the window (android_window_changed(NULL): the GPU's work finished, the swapchain
 *     gone) and the sound stops. Back in the foreground: a new surface, the sound opened again (iOS may hand back a
 *     silent old output), the pads' haptics made ready again, the game let go. The notifications are UIKit's own, so
 *     this works inside LiveContainer too, where SDL does not see them.
 *   - The heat state and memory warnings go into the log.
 * The game runs on a thread of its own (64 MB stack, as on Android); the main thread runs UIKit and SDL's events. */
#import <UIKit/UIKit.h>
#import <CoreMotion/CoreMotion.h>
#import <QuartzCore/QuartzCore.h>
#import <AVFoundation/AVFoundation.h>
#import <BackgroundTasks/BackgroundTasks.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_metal.h>
#include <mach/mach.h>
#include <os/proc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "plat.h"
#include "../android/android_host.h"
#include "image.h"                 /* SMO_LAYOUT_GUEST_BASE: where the game is placed (generated) */
#include "ios_host.h"

static SDL_Window *g_win;
static SDL_MetalView g_view;
static void *volatile g_layer;                      /* the CAMetalLayer: the "window" the renderer is given */
static volatile int g_active, g_pix_w, g_pix_h, g_game_started, g_quit;
static volatile float g_inset[4];
static char g_docs[PLAT_MAX_PATH];
static int g_landscape_left;                        /* the interface's orientation, for the motion axes */
static volatile int g_battery[3] = {-1, -1, 0};      /* temperature x10 (none on iOS), level %, charging */

int ios_app_active(void) { return g_active; }
float ios_safe_inset(int side) { return side >= 0 && side < 4 ? g_inset[side] : 0; }
const char *ios_documents(void) { return g_docs; }

/* ---------------------------------------------------------------- plat.h: the window */
void *plat_window_wait(void) {
    while (!g_layer) usleep(1000);
    return g_layer;
}
int plat_window_size(void *win, int *w, int *h) {
    (void)win;
    if (g_pix_w <= 0 || g_pix_h <= 0) return 0;
    *w = g_pix_w; *h = g_pix_h;
    return 1;
}
int plat_window_minimized(void *win) { (void)win; return !g_active; }
int plat_window_focused(void) { return g_active; }      /* the Recomp menu is ours too: the game is held by it, not "obscured" */
void plat_window_set_title(void *win, const char *title) {
    (void)win;
    static uint64_t last;
    uint64_t now = plat_ms64();
    if (now - last >= 10000) { last = now; printf("%s\n", title); }
}
void plat_keep_screen_on(int on) {
    dispatch_async(dispatch_get_main_queue(), ^{ UIApplication.sharedApplication.idleTimerDisabled = on ? YES : NO; });
}
void plat_show_message(const char *title, const char *text) { printf("%s: %s\n", title, text); }
int guide_show(const char *url) { (void)url; return 0; }      /* the game's Help pages: no web view (nnapplet.c reports it) */

/* a hardware keyboard (nnhid.c's keys): SDL's key state, read as it is */
int plat_key_down(int vk) {
    const bool *k = SDL_GetKeyboardState(NULL);
    if (!k) return 0;
    SDL_Scancode s = SDL_SCANCODE_UNKNOWN;
    if (vk >= 'A' && vk <= 'Z') s = (SDL_Scancode)(SDL_SCANCODE_A + (vk - 'A'));
    else if (vk >= '1' && vk <= '9') s = (SDL_Scancode)(SDL_SCANCODE_1 + (vk - '1'));
    else if (vk == '0') s = SDL_SCANCODE_0;
    else switch (vk) {
        case PLAT_VK_RETURN: s = SDL_SCANCODE_RETURN; break;
        case PLAT_VK_BACK: s = SDL_SCANCODE_BACKSPACE; break;
        case PLAT_VK_LEFT: s = SDL_SCANCODE_LEFT; break;
        case PLAT_VK_UP: s = SDL_SCANCODE_UP; break;
        case PLAT_VK_RIGHT: s = SDL_SCANCODE_RIGHT; break;
        case PLAT_VK_DOWN: s = SDL_SCANCODE_DOWN; break;
        case PLAT_VK_ESCAPE: s = SDL_SCANCODE_ESCAPE; break;
        case PLAT_VK_SPACE: s = SDL_SCANCODE_SPACE; break;
        case PLAT_VK_F1: s = SDL_SCANCODE_F1; break;
        default: break;
    }
    return s != SDL_SCANCODE_UNKNOWN && k[s];
}

/* ---------------------------------------------------------------- the Android host's other calls, for iOS */
void android_meminfo(long *total_kb, long *avail_kb) {
    *total_kb = (long)(NSProcessInfo.processInfo.physicalMemory >> 10);
    *avail_kb = (long)(os_proc_available_memory() >> 10);      /* what this app may still use before iOS ends it */
}
void android_perf_add_thread(void) {}                 /* no hint sessions on iOS: the threads' QoS (plat_thread_set_priority) */
void android_perf_frame(void) {}
/* the performance overlay's items (nvn_vk_draw.c): {cpu %, chip temperature x10, game MB, used MB, total MB, battery
 * temperature x10, battery %, charging, heat state, headroom}; -1 = not known on iOS */
void android_ovstats(int out[10]) {
    task_vm_info_data_t vi;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    memset(&vi, 0, sizeof vi);
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &n);
    long total = (long)(NSProcessInfo.processInfo.physicalMemory >> 20);
    long avail = (long)(os_proc_available_memory() >> 20);
    out[0] = -1; out[1] = -1;
    out[2] = (int)(vi.phys_footprint >> 20);
    out[3] = (int)(total - avail);
    out[4] = (int)total;
    out[5] = g_battery[0]; out[6] = g_battery[1]; out[7] = g_battery[2];
    out[8] = (int)NSProcessInfo.processInfo.thermalState;      /* 0 nominal .. 3 critical */
    out[9] = -1;
}

/* ---------------------------------------------------------------- sound: an SDL audio stream the device pulls */
static plat_audio_fill g_fill;
static void *g_fill_ud;
static int g_rate = 48000, g_channels = 2;
static SDL_AudioStream *g_astream;
static pthread_mutex_t g_audio_lock = PTHREAD_MUTEX_INITIALIZER;
static void SDLCALL audio_cb(void *ud, SDL_AudioStream *s, int additional, int total) {
    (void)ud; (void)total;
    static int16_t buf[1024 * 8];
    int frames = additional / (int)(sizeof(int16_t) * g_channels);
    while (frames > 0) {
        int n = frames < 1024 ? frames : 1024;
        g_fill(buf, n, g_fill_ud);
        SDL_PutAudioStreamData(s, buf, n * (int)sizeof(int16_t) * g_channels);
        frames -= n;
    }
}
static int audio_start(void) {                       /* g_audio_lock held */
    SDL_AudioSpec spec = {SDL_AUDIO_S16, g_channels, g_rate};
    g_astream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, audio_cb, NULL);
    if (!g_astream) { printf("audio: no output (%s)\n", SDL_GetError()); return 0; }
    SDL_ResumeAudioStreamDevice(g_astream);
    printf("audio: SDL %d Hz %d channels, started\n", g_rate, g_channels);
    return 1;
}
int plat_audio_open(int rate, int channels, plat_audio_fill fill, void *ud) {
    pthread_mutex_lock(&g_audio_lock);
    g_fill = fill; g_fill_ud = ud; g_rate = rate; g_channels = channels;
    int ok = g_active ? audio_start() : 1;           /* in the background: opened when the app is back */
    pthread_mutex_unlock(&g_audio_lock);
    return ok;
}
static void audio_pause(void) {
    pthread_mutex_lock(&g_audio_lock);
    if (g_astream) { SDL_PauseAudioStreamDevice(g_astream); SDL_DestroyAudioStream(g_astream); g_astream = NULL; printf("audio: stopped (the app is not active)\n"); }
    pthread_mutex_unlock(&g_audio_lock);
}
static void audio_resume(void) {
    pthread_mutex_lock(&g_audio_lock);
    if (g_fill && !g_astream) audio_start();        /* a new output: iOS can hand back the old one silent */
    pthread_mutex_unlock(&g_audio_lock);
}

/* ---------------------------------------------------------------- the phone's sensors (CoreMotion) */
static CMMotionManager *g_motion;
int ios_motion_wanted(void);                          /* nnpad_ios.c: controls.ini motion = on */
static void motion_start(void) {
    if (!g_motion) g_motion = [CMMotionManager new];
    if (!ios_motion_wanted() || g_motion.deviceMotionActive) return;
    if (!g_motion.deviceMotionAvailable) { static int said; if (!said++) printf("motion: this device has no motion sensors\n"); return; }
    g_motion.deviceMotionUpdateInterval = 1.0 / 120.0;
    [g_motion startDeviceMotionUpdatesToQueue:[NSOperationQueue new] withHandler:^(CMDeviceMotion *m, NSError *e) {
        if (!m) return;
        /* CoreMotion's device axes (portrait: x right, y up, z out; accelerations in G, gravity pointing down) to the
         * screen's axes in landscape and Android's sign (the reaction to gravity, in m/s^2: what nnpad_ios.c expects) */
        float dx = (float)(m.gravity.x + m.userAcceleration.x), dy = (float)(m.gravity.y + m.userAcceleration.y), dz = (float)(m.gravity.z + m.userAcceleration.z);
        float gx = (float)m.rotationRate.x, gy = (float)m.rotationRate.y, gz = (float)m.rotationRate.z;
        float a[3], g[3];
        if (g_landscape_left) { a[0] = dy; a[1] = -dx; g[0] = gy; g[1] = -gx; }       /* the device's top to the right */
        else { a[0] = -dy; a[1] = dx; g[0] = -gy; g[1] = gx; }                         /* the device's top to the left */
        a[2] = dz; g[2] = gz;
        for (int i = 0; i < 3; i++) a[i] *= -9.80665f;
        ios_motion(a, g);
    }];
    printf("motion: phone sensors on (the console's motion controls)\n");
}
static void motion_stop(void) { if (g_motion.deviceMotionActive) [g_motion stopDeviceMotionUpdates]; }

/* ---------------------------------------------------------------- 60 Hz on a ProMotion display; 120 Hz with frame generation
 * Without CADisableMinimumFrameDurationOnPhone in Info.plist iOS keeps an app at 60 Hz. Inside LiveContainer the host
 * app's Info.plist counts, which may allow 120 Hz: there a 60 fps game on a 120 Hz FIFO swapchain showed frames for one
 * and three refreshes by turns (the Orta iOS port's finding). A display link asking for exactly 60 tells iOS what rate
 * this app's frames want, so the panel runs at 60 either way.
 * Frame generation (2026-12-04): the renderer presents a real frame and a made one for each 1/60 s of the game, so while it
 * is on the link asks for 120 (ios_display_fg, from the render thread): each present one 120 Hz refresh, 60 real + 60 made,
 * the game at its full 60. The link also MEASURES the panel's rate (targetTimestamp - timestamp): if iOS kept 60 (a host
 * without the Info.plist key) the renderer sees it (ios_display_hz) and makes its frames for 60 Hz as on Android (30 real). */
@interface SMORate : NSObject
@end
static volatile int g_panel_hz = 60;
@implementation SMORate
- (void)tick:(CADisplayLink *)l {
    double d = l.targetTimestamp - l.timestamp;
    if (d > 0.002 && d < 0.05) { int hz = (int)(1.0 / d + 0.5); if (hz != g_panel_hz) { g_panel_hz = hz; printf("ios: the panel now runs at %d Hz\n", hz); } }
}
@end
static CADisplayLink *g_rate_link;
static void set_rate(int hz) {
    if (@available(iOS 15.0, *)) g_rate_link.preferredFrameRateRange = CAFrameRateRangeMake(hz, hz, hz);
    else g_rate_link.preferredFramesPerSecond = hz;
}
static void ask_60hz(void) {
    static SMORate *target;
    target = [SMORate new];
    g_rate_link = [CADisplayLink displayLinkWithTarget:target selector:@selector(tick:)];
    set_rate(60);
    [g_rate_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    printf("ios: the display is asked for 60 Hz (maximum %ld Hz)\n", (long)UIScreen.mainScreen.maximumFramesPerSecond);
}
int ios_display_hz(void) { return g_panel_hz; }      /* any thread */
void ios_display_fg(int on) {                         /* any thread: frame generation on -> ask for 120 Hz, off -> 60 */
    long maxhz = UIScreen.mainScreen.maximumFramesPerSecond;
    int hz = on && maxhz >= 120 ? 120 : 60;
    printf("ios: the display is asked for %d Hz (frame generation %s, maximum %ld Hz)\n", hz, on ? "on" : "off", maxhz);
    dispatch_async(dispatch_get_main_queue(), ^{ if (g_rate_link) set_rate(hz); });
}

/* ---------------------------------------------------------------- the background */
static int g_keep_on;                                 /* the shader preparation's silent sound runs (keepalive) */
static void app_pause(const char *why) {             /* main thread */
    if (!g_active) return;
    g_active = 0;
    printf("ios: the app is %s: the game is held, nothing is drawn, the sound stops\n", why);
    display_background_hold(1);
    if (!g_keep_on) audio_pause();                 /* the shader preparation keeps the sound session (ios_warm_start): the game is held, silent */
    motion_stop();
    if (g_game_started) android_window_changed(NULL);     /* returns once the GPU's work is done and the swapchain is gone */
    if (g_game_started) dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ nvn_vk_pcache_save("the app went to the background"); });
    fflush(stdout);
}
static void app_resume(void) {                       /* main thread */
    if (g_active || !g_layer) return;
    g_active = 1;
    printf("ios: the app is active again: a new surface, the sound opened again, the game goes on\n");
    if (g_game_started) android_window_changed(g_layer);
    audio_resume();
    motion_start();
    ios_pads_warm();
    display_background_hold(0);
    fflush(stdout);
}
static void observe_app(void) {
    {   /* 2026-12-05: a first start after an install stayed black: the app went inactive while the game started and the
         * notice that it was active again never came. Each second: active in iOS's eyes but held here -> it goes on. */
        dispatch_source_t tm = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_timer(tm, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 4);
        dispatch_source_set_event_handler(tm, ^{
            if (!g_active && g_layer && UIApplication.sharedApplication.applicationState == UIApplicationStateActive) { printf("ios: active, but no notice of it came: the game goes on\n"); app_resume(); }
        });
        dispatch_resume(tm);
        static dispatch_source_t keep; keep = tm;
    }
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    NSOperationQueue *q = NSOperationQueue.mainQueue;
    [nc addObserverForName:UIApplicationWillResignActiveNotification object:nil queue:q usingBlock:^(NSNotification *n) { (void)n; app_pause("inactive"); }];
    [nc addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:q usingBlock:^(NSNotification *n) { (void)n; app_pause("in the background"); }];
    [nc addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:q usingBlock:^(NSNotification *n) { (void)n; app_resume(); }];
    [nc addObserverForName:NSProcessInfoThermalStateDidChangeNotification object:nil queue:q usingBlock:^(NSNotification *n) {
        (void)n;
        static const char *const k[4] = {"nominal", "fair", "serious", "critical"};
        NSProcessInfoThermalState s = NSProcessInfo.processInfo.thermalState;
        printf("ios: heat state %s\n", s <= 3 ? k[s] : "?");
    }];
    [nc addObserverForName:UIApplicationDidReceiveMemoryWarningNotification object:nil queue:q usingBlock:^(NSNotification *n) {
        (void)n;
        int s[10]; android_ovstats(s);
        printf("ios: MEMORY WARNING: the game uses %d MB, %ld MB left before iOS ends the app\n", s[2], (long)(os_proc_available_memory() >> 20));
        fflush(stdout);
    }];
    UIDevice.currentDevice.batteryMonitoringEnabled = YES;
}
static void battery_poll(void) {                     /* main thread, every 2 s: the performance overlay's battery */
    UIDevice *d = UIDevice.currentDevice;
    g_battery[1] = d.batteryLevel >= 0 ? (int)(d.batteryLevel * 100.0f + 0.5f) : -1;
    g_battery[2] = d.batteryState == UIDeviceBatteryStateCharging || d.batteryState == UIDeviceBatteryStateFull;
}
void ios_request_quit(void) {                         /* the menu's Exit (main thread) */
    printf("smo: leaving the game: waiting for any save in progress\n");
    fs_quiesce();
    nvn_vk_pcache_save("the game is left");
    printf("smo: leaving the game: done\n");
    fflush(stdout);
    plat_exit(0);
}

/* ---------------------------------------------------------------- the window's size, its safe area, the orientation */
static void window_metrics(void) {
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(g_win, &w, &h);
    if (w < h) { int t = w; w = h; h = t; }           /* landscape only: a portrait answer during the turn is turned */
    g_pix_w = w; g_pix_h = h;
    android_touch_aspect((float)w / (float)h);
    SDL_Rect safe;
    int pw = 0, ph = 0;
    SDL_GetWindowSize(g_win, &pw, &ph);
    if (pw > 0 && ph > 0 && SDL_GetWindowSafeArea(g_win, &safe)) {
        g_inset[0] = (float)safe.x / pw; g_inset[1] = (float)safe.y / ph;
        g_inset[2] = (float)(pw - safe.x - safe.w) / pw; g_inset[3] = (float)(ph - safe.y - safe.h) / ph;
    }
    UIWindowScene *sc = (UIWindowScene *)UIApplication.sharedApplication.connectedScenes.anyObject;
    if ([sc isKindOfClass:UIWindowScene.class]) g_landscape_left = sc.interfaceOrientation == UIInterfaceOrientationLandscapeLeft;
    static int said;
    if (said++ < 4) printf("ios: window %dx%d pixels (%dx%d points), safe area insets %.3f %.3f %.3f %.3f\n", w, h, pw, ph, g_inset[0], g_inset[1], g_inset[2], g_inset[3]);
}

/* ---------------------------------------------------------------- the game */
int smo_main(int argc, char **argv);                  /* boot.c */
static void *game_thread(void *arg) {
    (void)arg;
    static char *argv[] = {"smo", "../dump/base/elf/main.elf", NULL};
    int code = smo_main(2, argv);
    printf("smo_main returned %d\n", code);
    fflush(stdout);
    plat_exit(code);
    return NULL;
}
static int need_file(const char *rel, char *missing, size_t n) {
    char p[PLAT_MAX_PATH];
    snprintf(p, sizeof p, "%s/%s", g_docs, rel);
    if (plat_exists(p)) return 1;
    size_t l = strlen(missing);
    snprintf(missing + l, n - l, "%s\n", rel);
    return 0;
}
static int game_files(char *missing, size_t n) {
    missing[0] = 0;
    return need_file("dump/base/elf/main.elf", missing, n) & need_file("dump/base/elf/sdk.elf", missing, n) &
           need_file("dump/base/exefs/main.npdm", missing, n) & need_file("romfs", missing, n);
}
static void read_env_txt(void) {                      /* Documents/config/env.txt: KEY=VALUE lines, as on Android */
    char p[PLAT_MAX_PATH];
    static char line[16384];
    snprintf(p, sizeof p, "%s/config/env.txt", g_docs);
    FILE *f = fopen(p, "r");
    while (f && fgets(line, sizeof line, f)) {
        char *e = line + strlen(line);
        while (e > line && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq || eq == line) continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        printf("smo: env.txt: %s=%s\n", line, eq + 1);
    }
    if (f) fclose(f);
}
static void set_language(void) {                      /* SMO_LOCALE / SMO_COUNTRY for nnmisc.c / nnmii.c, SMO_TZ for nntime.c */
    NSLocale *l = NSLocale.currentLocale;
    NSString *lang = NSLocale.preferredLanguages.firstObject ?: l.languageCode;
    NSString *code = [[lang componentsSeparatedByString:@"-"] firstObject] ?: @"en";
    NSString *country = l.countryCode;
    char tag[16];
    snprintf(tag, sizeof tag, country ? "%s-%s" : "%s", code.UTF8String, country.UTF8String);
    setenv("SMO_LOCALE", tag, 0);
    if (country) setenv("SMO_COUNTRY", country.UTF8String, 0);
    setenv("SMO_TZ", NSTimeZone.localTimeZone.name.UTF8String, 0);
}
static void start_game(void) {
    if (g_game_started) return;
    g_game_started = 1;
    pthread_attr_t a;
    pthread_t t;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 64 << 20);
    pthread_create(&t, &a, game_thread, NULL);
    pthread_attr_destroy(&a);
}
static UIViewController *top_controller(void) {
    UIWindowScene *sc = (UIWindowScene *)UIApplication.sharedApplication.connectedScenes.anyObject;
    UIViewController *vc = [sc isKindOfClass:UIWindowScene.class] ? sc.windows.firstObject.rootViewController : nil;
    while (vc.presentedViewController) vc = vc.presentedViewController;
    return vc;
}
static void show_missing(const char *missing) {
    NSString *msg = [NSString stringWithFormat:
        @"Put the game's files in this app's folder with the Files app (On My iPhone > %@), then open the app again.\n\nMissing:\n%s\nSee docs/IOS.md.",
        NSBundle.mainBundle.infoDictionary[@"CFBundleDisplayName"] ?: @"Odyssey", missing];
    UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Game files missing" message:msg preferredStyle:UIAlertControllerStyleAlert];
    [ac addAction:[UIAlertAction actionWithTitle:@"Check again" style:UIAlertActionStyleDefault handler:^(UIAlertAction *x) { (void)x; }]];
    [top_controller() presentViewController:ac animated:YES completion:nil];
}


/* ---------------------------------------------------------------- the first-start preparation's progress bar
 * On the first start (and after a translation change) the renderer holds the game until it has made the stages of the game's
 * 26,185 programs (nvn_vk_m4.c, first_prep): minutes, behind a black screen. Android's GameActivity covers it with a bar it
 * polls; this is that bar on iOS, a UIKit view over SDL's, polled from the main loop. Polling also lets the preparation notice
 * its end and write its marker, so later starts skip it. "Skip" lets the game go on (the rest is made during play). */
int nvn_vk_first_prep(long long *done, long long *total);        /* nvn_vk_m4.c */
void nvn_vk_first_prep_skip(void);
static UIView *g_prep_view;
static UIProgressView *g_prep_bar;
static UILabel *g_prep_label;
static uint64_t g_prep_t0;
@interface SMOPrepTarget : NSObject
@end
@implementation SMOPrepTarget
- (void)skip:(id)sender { (void)sender; nvn_vk_first_prep_skip(); }
@end
static SMOPrepTarget *g_prep_target;
static void prep_overlay_show(void) {
    UIWindow *w = (__bridge UIWindow *)SDL_GetPointerProperty(SDL_GetWindowProperties(g_win), SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL);
    UIView *root = w.rootViewController.view ?: w;
    if (!root) return;
    g_prep_view = [[UIView alloc] initWithFrame:root.bounds];
    g_prep_view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    g_prep_view.backgroundColor = UIColor.blackColor;
    CGFloat W = root.bounds.size.width, H = root.bounds.size.height, bw = W * 0.5;
    g_prep_label = [[UILabel alloc] initWithFrame:CGRectMake(W * 0.1, H * 0.5 - 70, W * 0.8, 50)];
    g_prep_label.textColor = UIColor.whiteColor;
    g_prep_label.textAlignment = NSTextAlignmentCenter;
    g_prep_label.numberOfLines = 2;
    g_prep_label.font = [UIFont systemFontOfSize:15];
    g_prep_label.autoresizingMask = UIViewAutoresizingFlexibleLeftMargin | UIViewAutoresizingFlexibleRightMargin | UIViewAutoresizingFlexibleTopMargin | UIViewAutoresizingFlexibleBottomMargin;
    g_prep_bar = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
    g_prep_bar.frame = CGRectMake((W - bw) / 2, H * 0.5, bw, 8);
    g_prep_bar.autoresizingMask = g_prep_label.autoresizingMask;
    g_prep_target = [SMOPrepTarget new];
    UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
    [b setTitle:@"건너뛰기 (나머지는 플레이 중에 준비)" forState:UIControlStateNormal];
    b.frame = CGRectMake((W - 320) / 2, H * 0.5 + 40, 320, 40);
    b.autoresizingMask = g_prep_label.autoresizingMask;
    [b addTarget:g_prep_target action:@selector(skip:) forControlEvents:UIControlEventTouchUpInside];
    [g_prep_view addSubview:g_prep_label];
    [g_prep_view addSubview:g_prep_bar];
    [g_prep_view addSubview:b];
    [root addSubview:g_prep_view];
    g_prep_t0 = plat_ms64();
    printf("ios: first-start preparation: the progress bar is shown\n");
    fflush(stdout);
}
static void prep_overlay_poll(void) {                 /* main thread, every 250 ms while the game runs */
    if (!g_game_started) return;      /* polled for the whole run: a start can become a preparation later (set_over_budget) */
    long long d = 0, t = 0;
    int on = nvn_vk_first_prep(&d, &t);
    if (!on) {
        if (g_prep_view) { [g_prep_view removeFromSuperview]; g_prep_view = nil; printf("ios: first-start preparation over: the progress bar is gone\n"); fflush(stdout); }
        return;
    }
    if (!g_prep_view) prep_overlay_show();
    float f = t > 0 ? (float)d / (float)t : 0.0f;
    g_prep_bar.progress = f;
    unsigned sec = (unsigned)((plat_ms64() - g_prep_t0) / 1000);
    g_prep_label.text = [NSString stringWithFormat:@"첫 실행 셰이더 준비 중… %d%%  (%u분 %02u초)\n처음 한 번만 합니다. 몇 분 걸릴 수 있어요.", (int)(f * 100.0f), sec / 60, sec % 60];
}

/* ---------------------------------------------------------------- the shaders prepared ahead (2026-12-05)
 * Started from the Recomp menu (ios_menu.m, the game held behind it): nvn_vk_m4.c warm_main has Metal compile every fragment
 * stage of the cache, an hour or two. A screen over the menu shows how far it is; it goes on with the screen locked or the
 * app in the background: a silent sound keeps the app running (the host's Info.plist, LiveContainer's too, has the audio
 * background mode), and the screen is not dimmed while it runs. Stop: it resumes where it stopped next time. */
void nvn_vk_warm_begin(void);
void nvn_vk_warm_stop(void);
int nvn_vk_warm_state(long long *done, long long *total);
int nvn_vk_warm_finished(void);
static AVAudioEngine *g_keep_engine;
static AVAudioPlayerNode *g_keep_node;
static NSString *g_keep_cat;
static AVAudioSessionCategoryOptions g_keep_opt;
static void keepalive(int on) {
    AVAudioSession *as = AVAudioSession.sharedInstance;
    if (on && !g_keep_engine) {
        g_keep_cat = as.category; g_keep_opt = as.categoryOptions;
        NSError *err = nil;
        [as setCategory:AVAudioSessionCategoryPlayback withOptions:AVAudioSessionCategoryOptionMixWithOthers error:&err];
        [as setActive:YES error:&err];
        g_keep_engine = [AVAudioEngine new];
        g_keep_node = [AVAudioPlayerNode new];
        AVAudioFormat *fmt = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:44100 channels:2];
        [g_keep_engine attachNode:g_keep_node];
        [g_keep_engine connect:g_keep_node to:g_keep_engine.mainMixerNode format:fmt];
        AVAudioPCMBuffer *buf = [[AVAudioPCMBuffer alloc] initWithPCMFormat:fmt frameCapacity:44100];
        buf.frameLength = 44100;                       /* one second of silence, looped */
        [g_keep_node scheduleBuffer:buf atTime:nil options:AVAudioPlayerNodeBufferLoops completionHandler:nil];
        if (![g_keep_engine startAndReturnError:&err]) printf("ios: shader preparation: the silent sound did not start (%s): it stops in the background\n", err.localizedDescription.UTF8String);
        else { [g_keep_node play]; printf("ios: shader preparation: a silent sound keeps the app running in the background\n"); }
        UIApplication.sharedApplication.idleTimerDisabled = YES;
        g_keep_on = 1;
    } else if (!on && g_keep_engine) {
        [g_keep_node stop]; [g_keep_engine stop];
        g_keep_engine = nil; g_keep_node = nil;
        NSError *err = nil;
        if (g_keep_cat) [as setCategory:g_keep_cat withOptions:g_keep_opt error:&err];
        UIApplication.sharedApplication.idleTimerDisabled = NO;
        g_keep_on = 0;
        printf("ios: shader preparation: the silent sound stopped\n");
    }
    fflush(stdout);
}
/* iOS 26: a BGContinuedProcessingTask, the system's own way to finish work the user started after the app leaves the screen
 * (a progress line on the lock screen). The identifier is declared in Info.plist (BGTaskSchedulerPermittedIdentifiers,
 * <bundle id>.bgtask.shaderprep); inside LiveContainer its "fix background task identifiers" setting maps it to the host's
 * com.kdt.livecontainer.bgtask.* (TweakLoader/BackgroundTasks.m). If iOS refuses it, the silent sound above still keeps the
 * app running, and a stopped preparation goes on where it was. */
static id g_ctask;                                    /* BGContinuedProcessingTask, while it runs */
static int g_ctask_registered, g_ctask_again;      /* again: iOS ended it while the work goes on: asked for anew when the app is active again */
static NSString *ctask_id(void) {
    NSArray *ids = NSBundle.mainBundle.infoDictionary[@"BGTaskSchedulerPermittedIdentifiers"];
    for (NSString *i in ids) if ([i isKindOfClass:NSString.class] && [i hasSuffix:@".bgtask.shaderprep"]) return i;
    return nil;
}
/* The CI's SDK has no iOS 26 headers: the classes are found at run time and called through objc_msgSend. */
#include <objc/message.h>
static void ctask_begin(void) {
    Class reqc = NSClassFromString(@"BGContinuedProcessingTaskRequest");
    if (!reqc) { printf("ios: shader preparation: no continued processing task on this iOS (26 or later)\n"); fflush(stdout); return; }
    NSString *ident = ctask_id();
    if (!ident) { printf("ios: shader preparation: no task identifier in Info.plist\n"); fflush(stdout); return; }
    if (!g_ctask_registered) {
        BOOL ok = [BGTaskScheduler.sharedScheduler registerForTaskWithIdentifier:ident usingQueue:nil launchHandler:^(BGTask *t) {
            NSProgress *pr = [t respondsToSelector:@selector(progress)] ? ((NSProgress *(*)(id, SEL))objc_msgSend)(t, @selector(progress)) : nil;
            { long long d0 = 0, t0 = 0; nvn_vk_warm_state(&d0, &t0); pr.totalUnitCount = t0 > 0 ? t0 : 1000; }
            t.expirationHandler = ^{
                printf("ios: shader preparation: iOS ended the background task (it goes on while the app runs, and where it was next time)\n"); fflush(stdout);
                dispatch_async(dispatch_get_main_queue(), ^{ if (g_ctask) { [(BGTask *)g_ctask setTaskCompletedWithSuccess:NO]; g_ctask = nil; } g_ctask_again = 1; });
            };
            dispatch_async(dispatch_get_main_queue(), ^{ g_ctask = t; });
            printf("ios: shader preparation: the background task runs (iOS shows its progress)\n"); fflush(stdout);
        }];
        g_ctask_registered = 1;
        printf("ios: shader preparation: background task %s %s\n", ident.UTF8String, ok ? "registered" : "NOT registered (LiveContainer: turn on its fix for background task identifiers)");
    }
    id rq = ((id (*)(id, SEL, NSString *, NSString *, NSString *))objc_msgSend)([reqc alloc], NSSelectorFromString(@"initWithIdentifier:title:subtitle:"), ident, @"셰이더 준비", @"슈퍼 마리오 오디세이");
    NSError *err = nil;
    BOOL ok = rq && [BGTaskScheduler.sharedScheduler submitTaskRequest:(BGTaskRequest *)rq error:&err];
    printf("ios: shader preparation: background task %s%s\n", ok ? "asked for" : "refused: ", ok ? "" : (err ? err.localizedDescription.UTF8String : "no request"));
    fflush(stdout);
}
static void ctask_progress(float f, int over, int ok) {
    id ct = g_ctask;
    if (!ct) return;
    if ([ct respondsToSelector:@selector(progress)]) {      /* the compiles themselves as units: it moves every second (iOS ends a task whose progress stands still) */
        NSProgress *pr = ((NSProgress *(*)(id, SEL))objc_msgSend)(ct, @selector(progress));
        long long d = 0, t = 0; nvn_vk_warm_state(&d, &t);
        if (t > 0) { pr.totalUnitCount = t; pr.completedUnitCount = over && ok ? t : d; }
    }
    SEL ut = NSSelectorFromString(@"updateTitle:subtitle:");
    if ([ct respondsToSelector:ut]) ((void (*)(id, SEL, NSString *, NSString *))objc_msgSend)(ct, ut, @"셰이더 준비", [NSString stringWithFormat:@"%.1f%%", f * 100.0f]);
    if (over) { [(BGTask *)ct setTaskCompletedWithSuccess:ok]; g_ctask = nil; printf("ios: shader preparation: background task ended (%s)\n", ok ? "done" : "stopped"); fflush(stdout); }
}
static UIView *g_warm_view;
static UIProgressView *g_warm_bar;
static UILabel *g_warm_label;
static UIButton *g_warm_btn;
static int g_warm_shown, g_warm_over;
@interface SMOWarmTarget : NSObject
@end
@implementation SMOWarmTarget
- (void)tap:(id)sender {
    (void)sender;
    long long d, t;
    if (nvn_vk_warm_state(&d, &t)) { nvn_vk_warm_stop(); [g_warm_btn setTitle:@"멈추는 중…" forState:UIControlStateNormal]; }
    else { [g_warm_view removeFromSuperview]; g_warm_view = nil; g_warm_shown = 0; }
}
@end
static SMOWarmTarget *g_warm_target;
static void warm_overlay_poll(void);
/* Metal's shader cache, how big (2026-12-05: the preparation's size): the folders com.apple.metal under the process's own cache
 * folder (confstr: the real one, the host's inside LiveContainer) and under NSCachesDirectory (the guest's), walked on a
 * queue of its own every 10 minutes while the preparation runs. */
#include <fts.h>
static long long dir_bytes(const char *path) {
    char *pv[2] = {(char *)path, NULL}; long long n = 0;
    FTS *ft = fts_open(pv, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    if (!ft) return -1;
    FTSENT *e;
    while ((e = fts_read(ft))) if (e->fts_info == FTS_F && e->fts_statp) n += (long long)e->fts_statp->st_blocks * 512;
    fts_close(ft);
    return n;
}
static long long metal_bytes(const char *root, int *ndirs) {      /* the bytes in folders named like "*metal*" under root (not under Documents) */
    char *pv[2] = {(char *)root, NULL}; long long n = 0; int depth_in = -1;
    FTS *ft = fts_open(pv, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    if (!ft) return 0;
    FTSENT *e;
    while ((e = fts_read(ft))) {
        if (e->fts_info == FTS_D) {
            if (e->fts_level == 1 && !strcmp(e->fts_name, "Documents")) { fts_set(ft, e, FTS_SKIP); continue; }
            if (depth_in < 0 && strcasestr(e->fts_name, "metal")) { depth_in = e->fts_level; (*ndirs)++; static int said; if (said++ < 6) printf("ios: Metal's shader cache folder: %s\n", e->fts_path); }
        } else if (e->fts_info == FTS_DP) { if (e->fts_level == depth_in) depth_in = -1; }
        else if (e->fts_info == FTS_F && depth_in >= 0 && e->fts_statp) n += (long long)e->fts_statp->st_blocks * 512;
    }
    fts_close(ft);
    return n;
}
static void metal_cache_log(void) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        /* inside LiveContainer the guest's home is <host container>/Documents/Data/Application/<id>: Metal writes its cache under
         * the host's container (the process's own); the guest's Library and tmp are looked at too */
        NSString *home = NSHomeDirectory(), *host = home;
        NSRange r = [home rangeOfString:@"/Documents/Data/Application/"];
        if (r.location != NSNotFound) host = [home substringToIndex:r.location];
        int nd = 0;
        long long nh = metal_bytes(host.UTF8String, &nd), ng = 0;
        if (![host isEqualToString:home]) { ng = metal_bytes([home stringByAppendingPathComponent:@"Library"].UTF8String, &nd) + metal_bytes([home stringByAppendingPathComponent:@"tmp"].UTF8String, &nd); }
        long long d = 0, t = 0; nvn_vk_warm_state(&d, &t);
        long long all = nh + ng;
        printf("ios: Metal's shader cache: %.1f MB in %d folders (host %.1f MB, the app's own %.1f MB); shader preparation %lld of %lld\n", all / 1048576.0, nd, nh / 1048576.0, ng / 1048576.0, d, t);
        fflush(stdout);
    });
}
static void warm_timer_start(void) {               /* a timer of its own on the main queue (the Bayonetta 3 port): the progress reaches iOS whatever SDL's loop does in the background */
    static dispatch_source_t tm;
    if (tm) return;
    tm = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(tm, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 4);
    dispatch_source_set_event_handler(tm, ^{
        warm_overlay_poll();
        { long long d0 = 0, t0 = 0; if (g_ctask_again && g_active && !g_ctask && nvn_vk_warm_state(&d0, &t0)) { g_ctask_again = 0; printf("ios: shader preparation: the background task is asked for again\n"); ctask_begin(); } }
        static int n; static long long last = -1;
        task_vm_info_data_t vi; mach_msg_type_number_t c = TASK_VM_INFO_COUNT; memset(&vi, 0, sizeof vi);
        task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &c);
        long long fp = (long long)(vi.phys_footprint >> 20), d = 0, t = 0;
        int run = nvn_vk_warm_state(&d, &t);
        { static int m; if (run && (m++ % 600) == 30) metal_cache_log(); }      /* 30 s in, then every 10 minutes */
        if (run && (last < 0 || fp - last >= 150 || last - fp >= 150 || ++n % 60 == 0)) {
            printf("ios: memory: %lld MB, %lld MB left before iOS ends the app; shader preparation %lld of %lld\n", fp, (long long)(os_proc_available_memory() >> 20), d, t);
            fflush(stdout); last = fp;
        }
    });
    dispatch_resume(tm);
}
void ios_warm_start(void) {                        /* ios_menu.m: the menu's button */
    if (g_warm_shown) return;
    UIWindow *w = (__bridge UIWindow *)SDL_GetPointerProperty(SDL_GetWindowProperties(g_win), SDL_PROP_WINDOW_UIKIT_WINDOW_POINTER, NULL);
    UIView *root = w.rootViewController.view ?: w;
    if (!root) return;
    g_warm_view = [[UIView alloc] initWithFrame:root.bounds];
    g_warm_view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    g_warm_view.backgroundColor = UIColor.blackColor;
    CGFloat W = root.bounds.size.width, H = root.bounds.size.height, bw = W * 0.5;
    UIViewAutoresizing am = UIViewAutoresizingFlexibleLeftMargin | UIViewAutoresizingFlexibleRightMargin | UIViewAutoresizingFlexibleTopMargin | UIViewAutoresizingFlexibleBottomMargin;
    g_warm_label = [[UILabel alloc] initWithFrame:CGRectMake(W * 0.1, H * 0.5 - 110, W * 0.8, 90)];
    g_warm_label.textColor = UIColor.whiteColor; g_warm_label.textAlignment = NSTextAlignmentCenter; g_warm_label.numberOfLines = 4;
    g_warm_label.font = [UIFont systemFontOfSize:15]; g_warm_label.autoresizingMask = am;
    g_warm_bar = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
    g_warm_bar.frame = CGRectMake((W - bw) / 2, H * 0.5, bw, 8); g_warm_bar.autoresizingMask = am;
    g_warm_target = [SMOWarmTarget new];
    g_warm_btn = [UIButton buttonWithType:UIButtonTypeSystem];
    [g_warm_btn setTitle:@"중지 (다음에 이어서)" forState:UIControlStateNormal];
    g_warm_btn.frame = CGRectMake((W - 320) / 2, H * 0.5 + 40, 320, 40); g_warm_btn.autoresizingMask = am;
    [g_warm_btn addTarget:g_warm_target action:@selector(tap:) forControlEvents:UIControlEventTouchUpInside];
    [g_warm_view addSubview:g_warm_label]; [g_warm_view addSubview:g_warm_bar]; [g_warm_view addSubview:g_warm_btn];
    [root addSubview:g_warm_view];
    g_warm_shown = 1; g_warm_over = 0;
    nvn_vk_warm_begin();
    keepalive(1);
    ctask_begin();
    warm_timer_start();
    printf("ios: shader preparation started from the menu\n"); fflush(stdout);
}
static void warm_overlay_poll(void) {              /* main thread, every 250 ms (also in the background: the main loop runs) */
    if (!g_warm_shown) return;
    long long d = 0, t = 0;
    int run = nvn_vk_warm_state(&d, &t);
    float f = t > 0 ? (float)d / (float)t : 0.0f;
    if (run) {
        g_warm_bar.progress = f;
        g_warm_label.text = [NSString stringWithFormat:@"셰이더 미리 준비 중… %.1f%%  (%lld / %lld)\n화면을 잠그거나 다른 앱으로 가도 계속돼요.\n충전기에 연결해 두세요.", f * 100.0f, d, t];
        ctask_progress(f, 0, 0);
    } else if (!g_warm_over) {
        g_warm_over = 1;
        keepalive(0);
        ctask_progress(f, 1, nvn_vk_warm_finished());
        g_warm_bar.progress = f;
        long long nvn_vk_warm_left(void), left = nvn_vk_warm_left();
        g_warm_label.text = nvn_vk_warm_finished() ? @"셰이더 준비 완료! (실패 0개)\n처음 가는 장면의 끊김이 크게 줄어요." :
                            left > 0 ? [NSString stringWithFormat:@"끝났지만 %lld개가 실패했어요.\nlog.txt를 보내 주세요.", left] :
                            [NSString stringWithFormat:@"중지했어요 (%.1f%%).\n다음에 메뉴에서 다시 누르면 이어서 해요.", f * 100.0f];
        [g_warm_btn setTitle:@"닫기" forState:UIControlStateNormal];
    }
}

/* ---------------------------------------------------------------- main */
int main(int argc, char *argv[]) {
    (void)argc; (void)argv;
    @autoreleasepool {
        NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
        snprintf(g_docs, sizeof g_docs, "%s", docs.UTF8String);
    }
    plat_set_data_root(g_docs);
    {   char p[PLAT_MAX_PATH], prev[PLAT_MAX_PATH];
        snprintf(p, sizeof p, "%s/bin", g_docs); plat_mkdirs(p);
        if (chdir(p) != 0) printf("cannot enter %s\n", p);
        snprintf(p, sizeof p, "%s/config", g_docs); plat_mkdirs(p);
        snprintf(p, sizeof p, "%s/log.txt", g_docs);
        snprintf(prev, sizeof prev, "%s/log.prev.txt", g_docs);
        rename(p, prev);                              /* the run before (a crash's log survives starting again) */
        plat_log_init(p);
    }
    printf("smo: iOS host, data folder %s\n", g_docs);
    {   long t, a; android_meminfo(&t, &a); printf("ios: the phone has %ld MB of RAM, this app may use %ld MB now\n", t >> 10, a >> 10); }
    {   /* the address space this task has (the guest image needs its fixed addresses inside it: tools/target.py's ios layout) */
        task_vm_info_data_t vi;
        mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
        memset(&vi, 0, sizeof vi);
        task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &n);
        printf("ios: addresses 0x%llx .. 0x%llx (the game is placed at 0x%llx)\n", (unsigned long long)vi.min_address, (unsigned long long)vi.max_address, (unsigned long long)SMO_LAYOUT_GUEST_BASE);
    }
    set_language();
    setenv("SMO_CRASH_DUMP", "0x100", 0);          /* iOS port, while it is brought up: a crash also prints what the guest registers point to and the guest call stack (env.txt can change it) */
    setenv("SMO_VK_SPLIT_PASS", "0", 0);             /* 2026-12-08: no submit inside a pass (it ends Metal's render encoder: every attachment stored and loaded again on the tile GPU) */
    setenv("SMO_VK_PCACHE", "0", 0);                 /* 2026-12-06: no Vulkan pipeline cache object on iOS: MoltenVK held its 250 MB file (+411 MB) and every pipeline since in memory, and the app reached iOS's 6.1 GB limit (killed at a pause); Metal's own cache (the shader preparation) serves the compiles */
    setenv("SMO_VK_NOHOLD", "1", 0);                 /* iOS: shader_wait = skip in every scene (nvn_vk_m4.c skip_active): MoltenVK compiles each new pipeline with Metal; env.txt SMO_VK_NOHOLD=0 holds instead */
    read_env_txt();

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_IOS_HIDE_HOME_INDICATOR, "2");          /* dimmed: a first swipe shows it, a second leaves */
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "0");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) { printf("SDL_Init failed: %s\n", SDL_GetError()); fflush(stdout); return 1; }
    g_win = SDL_CreateWindow("Odyssey", 0, 0, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_BORDERLESS | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_METAL);
    if (!g_win) { printf("no window: %s\n", SDL_GetError()); fflush(stdout); return 1; }
    g_view = SDL_Metal_CreateView(g_win);
    window_metrics();
    g_layer = SDL_Metal_GetLayer(g_view);
    {   CAMetalLayer *l = (__bridge CAMetalLayer *)g_layer;
        l.opaque = YES;
        l.framebufferOnly = YES;
        /* (an iOS CAMetalLayer always presents at the display's refresh: displaySyncEnabled is macOS's) */
        l.maximumDrawableCount = 3;
    }
    g_active = UIApplication.sharedApplication.applicationState == UIApplicationStateActive;
    observe_app();
    ask_60hz();
    motion_start();
    battery_poll();

    char missing[1024];
    int have = game_files(missing, sizeof missing);
    if (have) start_game();
    else { printf("smo: the game's files are not in %s:\n%s", g_docs, missing); show_missing(missing); }

    uint64_t last_battery = plat_ms64(), last_check = plat_ms64(), last_prep = 0;
    while (!g_quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_EVENT_QUIT: case SDL_EVENT_TERMINATING: g_quit = 1; break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: case SDL_EVENT_WINDOW_RESIZED: case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED: window_metrics(); break;
            case SDL_EVENT_GAMEPAD_ADDED: ios_pad_added(e.gdevice.which); break;
            case SDL_EVENT_GAMEPAD_REMOVED: ios_pad_removed(e.gdevice.which); break;
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
                int down = e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                /* the guide (Home) button opens and closes the Recomp menu. What iOS does with that button (a short press:
                 * the Backbone app, the game overlay) is left to iOS: only what it passes on arrives here */
                if (e.gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE) { if (!down) ios_menu_toggle(); break; }
                if (ios_menu_open()) ios_pad_menu_button(e.gbutton.which, e.gbutton.button, down);
                break;
            }
            case SDL_EVENT_FINGER_DOWN: case SDL_EVENT_FINGER_MOTION: case SDL_EVENT_FINGER_UP:
                if (!ios_menu_open()) ios_touch((uint64_t)e.tfinger.fingerID, e.tfinger.x, e.tfinger.y, e.type != SDL_EVENT_FINGER_UP);
                else if (e.type == SDL_EVENT_FINGER_UP) ios_touch((uint64_t)e.tfinger.fingerID, e.tfinger.x, e.tfinger.y, 0);
                break;
            default: break;
            }
        }
        ios_pad_poll_main();
        uint64_t now = plat_ms64();
        if (now - last_battery >= 2000) { last_battery = now; battery_poll(); }
        if (now - last_prep >= 250) { last_prep = now; prep_overlay_poll(); }
        if (!g_game_started && g_active && now - last_check >= 1000) {      /* the files were put in meanwhile */
            last_check = now;
            if (game_files(missing, sizeof missing)) { printf("smo: the game's files are there now\n"); start_game(); }
        }
        SDL_Delay(4);
    }
    printf("smo: the app is closed\n");
    ios_request_quit();
    return 0;
}
