/* Track O (options), first set (track V session 4): config\graphics.ini.
 *
 * Path: SMO_GRAPHICS_CONFIG=<file> when set; else graphics.ini beside the file SMO_CONFIG names (SMO_CONFIG is the
 * path of controllers.ini, nnpad_sdl.c); else <exe folder>\..\config\graphics.ini. Written with the defaults and their
 * documentation when it does not exist. Read ONCE at start (the window, the device and the swapchain are made from it).
 * Environment switches of the test scripts (SMO_RENDERER, SMO_VK_DEVICE, SMO_VK_PRESENT) win over the file.
 * The controllers.ini reader of nnpad_sdl.c is built around its device sections and is not reusable here: this file has
 * its own 30-line reader (key = value, ';' or '#' comments, section headers ignored). */
#include "plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gfx_options.h"

/* 0.2, Android: the settings the 60 fps mode was measured with on a Galaxy S24 Ultra (Cascade, one run each: 58.1 fps at 310 MHz against 44.6 at
 * 231 MHz with the old defaults, which stay on the other platforms). None of them needs a particular chipset: mailbox falls back when a GPU
 * does not offer it. An existing graphics.ini keeps its values. */
#if defined(SMO_IOS)
/* iOS port (2026-11-30): the player's display spec. The picture is shown at every refresh of a 60 Hz display (vsync = on:
 * FIFO; the app does not ask for ProMotion's 120 Hz, so each 60 fps frame stays exactly one refresh), and drawn at the
 * screen's own height (resolution_scale = screen: 1320 lines on an iPhone 18 Pro Max, the width following the screen's
 * shape through widescreen). The rest as Android's. */
#define DEF_VSYNC "on"
#define DEF_SCALE "screen"
#define DEF_BOOST "on"
#define DEF_AA "off"            /* 2026-12-04: the picture as the Switch draws it (no FXAA, no sharpening) */
#define DEF_SHARPEN "0"
#define DEF_FG "on"             /* 2026-12-04: 120 Hz (60 real + 60 made frames; nvn_vk_motion.c) */
#elif defined(__ANDROID__)
#define DEF_VSYNC "mailbox"
#define DEF_SCALE "1.00"
#define DEF_FG "off"
#define DEF_BOOST "on"
#define DEF_AA "fxaa"
#define DEF_SHARPEN "75"
#else
#define DEF_VSYNC "clock"
#define DEF_SCALE "auto"
#define DEF_FG "off"
#define DEF_BOOST "auto"
#define DEF_AA "off"
#define DEF_SHARPEN "0"
#endif
static const char *const k_default_ini =
"; graphics.ini: display and rendering options of the native build (read once at start by gfx_options.c).\r\n"
"; Delete the file to get it written again with these defaults. A line starting with ';' is a comment.\r\n"
"; Every value below is the default.\r\n"
"\r\n"
"; renderer = vulkan | opengl\r\n"
";   vulkan: the default since 2026-10-09. opengl: the first renderer (NVIDIA only), kept as a fallback.\r\n"
"renderer = vulkan\r\n"
"\r\n"
"; window = borderless_window | borderless_fullscreen | windowed | fullscreen\r\n"
";   borderless_window:     a window without a frame or title bar, the size below, centred on the screen. Drag it\r\n"
";                          anywhere to move it; double-click it for borderless_fullscreen and back.\r\n"
";   borderless_fullscreen: no frame, covers the monitor the window is on (the desktop keeps its resolution).\r\n"
";   windowed:              a normal window with a title bar, the client size below.\r\n"
";   fullscreen:            as borderless_fullscreen, and always on top. (Exclusive fullscreen with a mode change is\r\n"
";                          not implemented.)\r\n"
";   F11 switches between covering the monitor and the window while the game runs.\r\n"
"window = borderless_window\r\n"
"width = 1280\r\n"
"height = 720\r\n"
"\r\n"
"; vsync = clock | on | off | mailbox      (Vulkan)\r\n"
";   clock:   frames are shown at once (mailbox when the GPU offers it, else immediate) and the game is paced by the\r\n"
";            program's own 60 Hz clock. Lowest latency; can tear only when mailbox is missing.\r\n"
";   on:      the display's own vertical sync (FIFO). No tearing; on a display that is not 60 Hz the two clocks drift.\r\n"
";   off:     immediate presentation, tearing allowed. The game still runs at 60 frames per second.\r\n"
";   mailbox: mailbox or nothing (falls back to clock's choice with a message when the GPU does not offer it).\r\n"
"vsync = " DEF_VSYNC "\r\n"
"\r\n"
"; gpu = auto | <number> | <part of the name>      (Vulkan)\r\n"
";   auto: a discrete GPU first, then an integrated one. The log lists the devices with their numbers:\r\n"
";   'nvn_vk: device 0: ...'. Examples: gpu = 1      gpu = Intel      gpu = RTX\r\n"
"gpu = auto\r\n"
"\r\n"
"; console_mode = docked | handheld\r\n"
";   What nn::oe::GetOperationMode answers. MEASURED on 13.0.4 (2026-10-09): with handheld the game still makes its\r\n"
";   1920x1080 window texture, so this alone does not lower the render size; kept for study, leave it at docked.\r\n"
"console_mode = docked\r\n"
"\r\n"
"; resolution_scale = 1.0\r\n"
";   Internal resolution scale, 0.25 to 1.0 (Vulkan only; OpenGL ignores it). 1.0 = the game's 1920x1080. 0.75 = 1440x810,\r\n"
";   0.5 = 960x540: the main switch for a weak GPU. The whole picture is drawn smaller, the 2D interface too (it gets\r\n"
";   softer), and is scaled to the window size. Details and limits: plan\\phases\\O1_options.md.\r\n"
"; Android port: auto draws as the console shows the game: docked 1920x1080 (1.2 x the game's 1600x900),\r\n"
";   handheld 1280x720 (the game's own size). A number (0.25 .. 2.0) is a scale of the game's own sizes instead.\r\n"
"resolution_scale = " DEF_SCALE "\r\n"
"\r\n"
"; fps_cap = 60      at most this many frames a second (20 .. 60; 60 = no limit). Below 60, turn on steady_speed,\r\n"
";   or the game runs in slow motion (it advances one step per frame). An old frame_rate = 30 line counts as fps_cap = 30.\r\n"
"fps_cap = 60\r\n"
"\r\n"
"; steady_speed = off | on\r\n"
";   on: the game keeps its full speed whatever the frame rate. Each frame its logic runs as many 1/60 s steps as the time\r\n"
";   since the last frame holds (1 to 3; at 40 fps, 1 and 2 by turns), so below 60 fps the game no longer slows down\r\n"
";   (down to 20 fps; long hitches and loading are not caught up). Movement is a little less even than at a steady 60.\r\n"
";   Needed with an fps_cap below 60. off: one step a frame, as the console.\r\n"
"steady_speed = off\r\n"
"\r\n"
"; frame_generation = off | on | auto      (Vulkan) on: after each real frame one more is made from it along the camera's\r\n"
";   and the moving objects' motion and shown on the next refresh: 30 real frames a second become 60 on a 60 Hz screen. The\r\n"
";   game runs at most at half the refresh then, at its full speed (as with steady_speed). It looks smoother but answers like\r\n"
";   30. auto: on only while the game cannot hold 60 but a real and a made frame fit, off again when it cannot keep up.\r\n"
"frame_generation = " DEF_FG "\r\n"
"; frame_generation_quality = high | fast      fast: made frames follow the camera only (characters move at 30 in them),\r\n"
";   for slower GPUs.\r\n"
"frame_generation_quality = high\r\n"
"\r\n"
"; boost = auto | on | off      (Android) auto: while frames come later than the frame rate asks, the threads that set it\r\n"
";   keep their CPUs busy instead of sleeping, so the phone raises the clocks (more fps in heavy scenes, more heat\r\n"
";   while it is on); it stops by itself when the frames are on time again. on: always, also where it gains nothing.\r\n"
"boost = " DEF_BOOST "\r\n"
"\r\n"
"; cpu_cores = fixed | free      (Android) fixed: each of the game's threads stays on the processor the console would give it, and\r\n"
";   the render thread on the fastest one. free: Android places them. Free can help where the system moves the game's threads\r\n"
";   itself (some Xiaomi phones). Read at the start.\r\n"
"cpu_cores = fixed\r\n"
"\r\n"
"; anti_aliasing = off | fxaa      (Vulkan) fxaa: edges smoothed on the final picture; a little softer, cheap\r\n"
"anti_aliasing = " DEF_AA "\r\n"
"\r\n"
"; upscaling = bilinear | bicubic | fsr | gsr      (Vulkan) how the final picture is enlarged to the screen when it is smaller\r\n"
";   (a resolution scale under 100%, or a screen taller than 900 pixels). Each works on any GPU.\r\n"
";   bilinear: soft. bicubic: Catmull-Rom, a little sharper, about as cheap.\r\n"
";   fsr: AMD FidelityFX Super Resolution 1 (EASU + RCAS, MIT): sharp edges, an extra pass at screen size.\r\n"
";   gsr: Snapdragon Game Super Resolution 1 (BSD-3-Clause): sharp edges in one pass, cheaper than fsr.\r\n"
";   bicubic, fsr and gsr replace FXAA where they enlarge; fsr and gsr use their own sharpening below instead of sharpening.\r\n"
"upscaling = bilinear\r\n"
"\r\n"
"; fsr_sharpness = 0 .. 100      (Vulkan) the sharpening of fsr (RCAS): 100 the strongest, 90 AMD's default\r\n"
"fsr_sharpness = 90\r\n"
"\r\n"
"; gsr_sharpness = 0 .. 100      (Vulkan) the edge sharpness of gsr: 50 Qualcomm's default\r\n"
"gsr_sharpness = 50\r\n"
"\r\n"
"; sharpening = 0 .. 100      (Vulkan) contrast-adaptive, with bilinear and bicubic: detail sharper, hard edges left alone (0 = off)\r\n"
"sharpening = " DEF_SHARPEN "\r\n"

"\r\n"
"; fps_counter = on | off      (Android: the frame rate in the corner)\r\n"
"fps_counter = on\r\n"
"\r\n"
"; driver = custom | system    (Android: custom = a Vulkan driver package in files/driver when there is one)\r\n"
"driver = custom\r\n"
"\r\n"
"; anisotropic_filtering = game | 2 | 4 | 8 | 16      (Vulkan)\r\n"
";   game: each texture sampler keeps the value the game gave it. A number: at least that much on every sampler that\r\n"
";   filters between mip levels (sharper textures at flat angles; changes the picture, costs little on any GPU).\r\n"
"anisotropic_filtering = game\r\n"
"\r\n"
"; shader_wait = hold | skip      (Vulkan)\r\n"
";   What happens when a draw needs a shader or pipeline that is not ready yet (mostly the first time something is shown\r\n"
";   on this PC). hold: the frame waits for it (a late frame, a correct picture). skip: in and around a fight the draw is\r\n"
";   left out until it is ready (no late frame; the object or effect is missing for some frames). The log counts both.\r\n"
"shader_wait = hold\r\n"
"\r\n"
"; output_size = auto | full | game      (Android)\r\n"
";   The size of the picture the game hands to the screen. game: the game's own picture size (at least 720 lines), and\r\n"
";   the phone's display hardware enlarges it to the screen at no GPU cost; the touch controls are a little softer. full: the\r\n"
";   screen's own size. auto: game on GPUs other than Snapdragon's with the Bilinear upscaler, else full.\r\n"
"output_size = auto\r\n"
"\r\n"
"; pass_barriers = auto | light | full      (Vulkan)\r\n"
";   How the GPU waits between two render passes. full: each pass waits until everything before it has finished (the\r\n"
";   safest, slow on Mali: the GPU empties at each of the ~50 passes of a frame). light: a pass waits only for the parts of the\r\n"
";   passes before it that it reads. auto: light on Mali GPUs, full elsewhere. Takes effect at the next start.\r\n"
"pass_barriers = auto\r\n"
"\r\n"
"; diagnostics = off | on      (Vulkan, test option)\r\n"
";   on: on Mali GPUs, about once a minute a frame is measured and small pictures of it are kept for the log export (a short hitch).\r\n"
"diagnostics = off\r\n"
"\r\n"
"; profile = custom | low\r\n"
";   custom: every key of this file as written. low: the set measured for a weak or integrated GPU (2026-10-12, Intel\r\n"
";   integrated: 4.2 ms of GPU time per fight frame instead of 9.0): resolution_scale = 0.5, anisotropic_filtering = game,\r\n"
";   vsync = clock; those three keys of the file are then not used. The log says which profile is active.\r\n"
"profile = custom\r\n"
"\r\n"
"; frame_time_overlay = off | on\r\n"
";   on: the average frame time of the last second in the window title ('.. fps - 16.67 ms per frame') and as a\r\n"
";   'frame-time:' line in the log. (Bars drawn into the picture are not implemented yet.)\r\n"
"frame_time_overlay = off\r\n";

#define GFX_LOW_SCALE 0.5f
#define GFX_LOW_SCALE_TEXT "0.50"
static GfxOptions g_opt;
static plat_once g_once = PLAT_ONCE_INIT;

static void trim(char *s) {
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    char *b = s;
    while (*b == ' ' || *b == '\t') b++;
    if (b != s) memmove(s, b, strlen(b) + 1);
}
static void opt_path(char *out) {
    const char *e = getenv("SMO_GRAPHICS_CONFIG"), *c = getenv("SMO_CONFIG");
    char tmp[PLAT_MAX_PATH], exe[PLAT_MAX_PATH];
    if (e && e[0]) { snprintf(out, PLAT_MAX_PATH, "%s", e); return; }
    if (c && c[0]) {
        snprintf(tmp, sizeof tmp, "%s", c);
        char *s = strrchr(tmp, '\\'), *s2 = strrchr(tmp, '/');
        if (s2 > s) s = s2;
        if (s) { *s = 0; snprintf(out, PLAT_MAX_PATH, "%s/graphics.ini", tmp); } else snprintf(out, PLAT_MAX_PATH, "graphics.ini");
        return;
    }
#ifdef _WIN32
    GetModuleFileNameA(NULL, exe, PLAT_MAX_PATH);
    char *s = strrchr(exe, '\\');
    if (s) *s = 0;
    snprintf(tmp, sizeof tmp, "%s\\..\\config\\graphics.ini", exe);
    if (!_fullpath(out, tmp, PLAT_MAX_PATH)) snprintf(out, PLAT_MAX_PATH, "%s", tmp);
#else
    (void)exe;
    snprintf(out, PLAT_MAX_PATH, "%s/config/graphics.ini", plat_data_root());   /* Android: the app's data folder */
#endif
}
/* one "key = value" of graphics.ini into o; 0: an unknown key */
static int opt_key(GfxOptions *o, const char *key, const char *val) {
    if (!plat_stricmp(key, "renderer")) o->renderer = !plat_stricmp(val, "opengl") || !plat_stricmp(val, "gl");
    else if (!plat_stricmp(key, "window")) o->window_mode = !plat_stricmp(val, "borderless_fullscreen") || !plat_stricmp(val, "borderless") ? 1 : !plat_stricmp(val, "fullscreen") ? 2 : !plat_stricmp(val, "windowed") ? 0 : 3;
    else if (!plat_stricmp(key, "width")) { int v = atoi(val); if (v >= 320 && v <= 16384) o->width = v; }
    else if (!plat_stricmp(key, "height")) { int v = atoi(val); if (v >= 180 && v <= 16384) o->height = v; }
    else if (!plat_stricmp(key, "vsync")) o->present = !plat_stricmp(val, "on") ? 1 : !plat_stricmp(val, "off") ? 2 : !plat_stricmp(val, "mailbox") ? 3 : 0;
    else if (!plat_stricmp(key, "gpu")) { if (plat_stricmp(val, "auto")) snprintf(o->gpu, sizeof o->gpu, "%s", val); }
    else if (!plat_stricmp(key, "console_mode")) o->handheld = !plat_stricmp(val, "handheld");
    else if (!plat_stricmp(key, "resolution_scale") && !plat_stricmp(val, "screen")) o->scale = -1.0f;      /* iOS port: the screen's height, worked out below */
    else if (!plat_stricmp(key, "resolution_scale")) { float v = (float)atof(val); o->scale = !plat_stricmp(val, "auto") ? 0.0f : v > 0 ? v : o->scale; }
    else if (!plat_stricmp(key, "anisotropic_filtering")) { int v = atoi(val); o->aniso = v == 2 || v == 4 || v == 8 || v == 16 ? v : 0; }
    else if (!plat_stricmp(key, "frame_time_overlay")) o->overlay = !plat_stricmp(val, "on") || !strcmp(val, "1");
    else if (!plat_stricmp(key, "profile")) o->profile = !plat_stricmp(val, "low");
    else if (!plat_stricmp(key, "frame_rate")) o->fps30 = atoi(val) == 30 ? 2 : 0;      /* 0.2.8: the 30 fps mode is gone; 2 = an old line, made fps_cap 30 below */
    else if (!plat_stricmp(key, "steady_speed")) o->steady = !plat_stricmp(val, "on") || !strcmp(val, "1");
    else if (!plat_stricmp(key, "frame_generation")) o->framegen = !plat_stricmp(val, "on") || !strcmp(val, "1") ? 1 : !plat_stricmp(val, "auto") ? 2 : 0;
    else if (!plat_stricmp(key, "frame_generation_quality")) o->fg_fast = !plat_stricmp(val, "fast");
    else if (!plat_stricmp(key, "dynamic_upscaling")) o->dynup = plat_stricmp(val, "off") != 0;
    else if (!plat_stricmp(key, "cpu_cores")) o->free_cores = !plat_stricmp(val, "free");
    else if (!plat_stricmp(key, "fps_cap")) { int v = (int)(atof(val) + 0.5); o->fps_cap = v >= 10 && v < 60 ? v : 0; }
    else if (!plat_stricmp(key, "sharpening")) { float v = (float)atof(val); o->sharpen = v < 0 ? 0 : v > 100 ? 1.0f : v / 100.0f; }
    else if (!plat_stricmp(key, "dynamic_resolution")) o->dynres = plat_stricmp(val, "off") != 0;
    else if (!plat_stricmp(key, "upscaling")) o->upscaler = !plat_stricmp(val, "gsr") ? 1 : !plat_stricmp(val, "fsr") ? 2 : !plat_stricmp(val, "bicubic") ? 3 : 0;
    else if (!plat_stricmp(key, "fsr_sharpness")) { float v = (float)atof(val); o->fsr_sharp = v < 0 ? 0 : v > 100 ? 1.0f : v / 100.0f; }
    else if (!plat_stricmp(key, "gsr_sharpness")) { float v = (float)atof(val); o->gsr_sharp = v < 0 ? 0 : v > 100 ? 1.0f : v / 100.0f; }
    else if (!plat_stricmp(key, "anti_aliasing")) o->fxaa = !plat_stricmp(val, "fxaa");
    else if (!plat_stricmp(key, "boost")) o->boost = !plat_stricmp(val, "off") ? 0 : !plat_stricmp(val, "on") ? 2 : 1;
    else if (!plat_stricmp(key, "fps_counter")) o->fps_counter = plat_stricmp(val, "off") != 0;
    else if (!plat_stricmp(key, "driver")) o->driver_system = !plat_stricmp(val, "system");
    else if (!plat_stricmp(key, "shader_wait")) o->shader_skip = !plat_stricmp(val, "skip");
    else if (!plat_stricmp(key, "diagnostics")) o->diag_off = plat_stricmp(val, "on") != 0;
    else if (!plat_stricmp(key, "output_size")) o->output = !plat_stricmp(val, "full") ? 1 : !plat_stricmp(val, "game") ? 2 : 0;
    else if (!plat_stricmp(key, "pass_barriers")) o->barriers = !plat_stricmp(val, "light") ? 1 : !plat_stricmp(val, "full") ? 2 : 0;
    else if (!plat_stricmp(key, "fps_average")) o->fps_avg = !plat_stricmp(val, "on");
    else if (!plat_stricmp(key, "fps_low")) o->fps_low = !plat_stricmp(val, "on");
    else if (!plat_stricmp(key, "frame_time")) o->frame_time = !plat_stricmp(val, "on");
    else if (!plat_stricmp(key, "overlay_gpu")) o->ov_gpu = !plat_stricmp(val, "on");
    else if (!plat_stricmp(key, "overlay_cpu")) o->ov_cpu = !plat_stricmp(val, "on");
    else if (!plat_stricmp(key, "overlay_battery")) o->ov_bat = !plat_stricmp(val, "on");
    else if (!plat_stricmp(key, "overlay_soc")) o->ov_soc = !plat_stricmp(val, "on");
    else if (!plat_stricmp(key, "overlay_ram")) o->ov_ram = !plat_stricmp(val, "on");
    else if (!plat_stricmp(key, "overlay_driver")) o->ov_drv = !plat_stricmp(val, "on");
    else if (!plat_stricmp(key, "overlay_thermal")) o->ov_thr = !plat_stricmp(val, "on");
    else if (!plat_stricmp(key, "overlay_graph")) o->ov_graph = !plat_stricmp(val, "on");
    else if (!plat_stricmp(key, "widescreen")) o->widescreen = !plat_stricmp(val, "on");
    else if (!plat_stricmp(key, "fps_size")) { float v = (float)atof(val); o->fps_size = v < 50 ? 0.5f : v > 200 ? 2.0f : v / 100.0f; }
    else return 0;
    return 1;
}
static void opt_load(void) {
    GfxOptions *o = &g_opt;
    int written = 0, unknown = 0;
    memset(o, 0, sizeof *o);
    o->widescreen = 1;      /* 0.5.5: on by default (smo_widescreen.c); graphics.ini widescreen = off turns it off */
    o->width = 1280; o->height = 720; o->scale = 0.0f; o->window_mode = 3; o->fps_counter = 1; o->dynres = 1; o->boost = 1; o->diag_off = 1; o->fsr_sharp = 0.9f; o->gsr_sharp = 0.5f; o->fps_size = 1.0f;
#if defined(SMO_IOS)
    o->present = 1; o->scale = -1.0f; o->boost = 2; o->fxaa = 0; o->sharpen = 0.0f; o->framegen = 1; o->dynup = 1;     /* iOS port: as DEF_* above (vsync = on, resolution_scale = screen, the Switch's picture, frame generation on) */
#elif defined(__ANDROID__)
    o->present = 3; o->scale = 1.0f; o->boost = 2; o->fxaa = 1; o->sharpen = 0.75f;      /* as DEF_* above: a file without these keys */
#endif
    opt_path(o->path);
#if defined(SMO_IOS)
    {   /* 2026-12-04, once: the Recomp menu no longer shows console_mode, resolution_scale, upscaling, steady_speed and fps_cap, and
         * the picture is the Switch's by default (no FXAA, no sharpening) with frame generation at 120 Hz. A graphics.ini written
         * before gets those values as lines at its end (the last line of a key wins); the menu changes the kept ones again. */
        char mk[PLAT_MAX_PATH];
        snprintf(mk, sizeof mk, "%s.defaults_1204", o->path);
        FILE *m = fopen(mk, "rb"), *g;
        if (m) fclose(m);
        else {
            if ((g = fopen(o->path, "rb")) && (fclose(g), g = fopen(o->path, "ab"))) {      /* a new file gets the defaults anyway */
                fputs("\r\n; 2026-12-04: the Switch's picture, 120 Hz with frame generation\r\nconsole_mode = docked\r\nresolution_scale = screen\r\n"
                      "upscaling = bilinear\r\nsteady_speed = off\r\nfps_cap = 60\r\nanti_aliasing = off\r\nsharpening = 0\r\n"
                      "anisotropic_filtering = game\r\nframe_generation = on\r\nframe_generation_quality = high\r\n", g);
                fclose(g);
                printf("graphics options: the Switch's picture and frame generation at 120 Hz written to graphics.ini (once)\n");
            }
            if ((m = fopen(mk, "wb"))) fclose(m);
        }
    }
#endif
    FILE *f = fopen(o->path, "rb");
    if (!f) {
        char b[PLAT_MAX_PATH];
        snprintf(b, sizeof b, "%s", o->path);
        { char *cut = strrchr(b, '/'), *cut2 = strrchr(b, '\\'); if (cut2 > cut) cut = cut2; if (cut) { *cut = 0; plat_mkdirs(b); } }
        if ((f = fopen(o->path, "wb")) != NULL) { fwrite(k_default_ini, 1, strlen(k_default_ini), f); fclose(f); written = 1; }
        f = fopen(o->path, "rb");
    }
    char line[512];
    while (f && fgets(line, sizeof line, f)) {
        char *eq, *key = line, *val;
        trim(line);
        if (!line[0] || line[0] == ';' || line[0] == '#' || line[0] == '[' || !(eq = strchr(line, '='))) continue;
        *eq = 0; val = eq + 1;
        trim(key); trim(val);
        if (!opt_key(o, key, val)) unknown++;
    }
    if (f) fclose(f);
    if (o->scale < 0.0f) {       /* iOS port: resolution_scale = screen: the game's own height (docked 900, handheld 720) scaled to the window's */
        int ww = 0, wh = 0;
        float base = o->handheld ? 720.0f : 900.0f;
        o->scale = plat_window_size(NULL, &ww, &wh) && wh > 0 ? (float)wh / base : 1.0f;
        if (o->scale > 2.0f) o->scale = 2.0f;
        printf("graphics options: resolution_scale = screen: %.4f (the window is %dx%d, the game's height %d)\n", o->scale, ww, wh, (int)base);
    }
    if (o->fps30) { if (!o->fps_cap) o->fps_cap = 30; o->fps30 = 0; }      /* 0.2.8: frame_rate = 30 from before (the launcher rewrites it as fps_cap 30 with steady_speed on) */
    if (o->profile == 1) {       /* the low-end profile wins over the three keys it sets, wherever they stand in the file (values: O1_options.md, session 9) */
        o->scale = GFX_LOW_SCALE; o->aniso = 0; o->present = 0;
    }
    printf("graphics profile: %s\n", o->profile == 1 ? "low (weak or integrated GPU): resolution_scale=" GFX_LOW_SCALE_TEXT ", anisotropic_filtering=game, vsync=clock; these three keys of the file are not used"
                                                     : "custom (every key of graphics.ini as written; 'profile = low' is the set for a weak or integrated GPU)");
    static const char *const k_win[4] = {"windowed", "borderless_fullscreen", "fullscreen", "borderless_window"}, *const k_vs[4] = {"clock", "on", "off", "mailbox"};
    printf("graphics options: %s (%s): renderer=%s window=%s %dx%d vsync=%s gpu=%s console_mode=%s resolution_scale=%.2f anisotropic_filtering=%d frame_time_overlay=%s%s\n", o->path,
           written ? "written with the defaults" : f ? "read" : "NOT readable, defaults used", o->renderer ? "opengl" : "vulkan", k_win[o->window_mode], o->width, o->height, k_vs[o->present],
           o->gpu[0] ? o->gpu : "auto", o->handheld ? "handheld" : "docked", o->scale, o->aniso, o->overlay ? "on" : "off", unknown ? " (lines with an unknown key were ignored)" : "");
    if (o->scale != 1.0f && o->renderer) printf("graphics options: resolution_scale=%.2f is ignored by the OpenGL renderer (Vulkan only)\n", o->scale);
    if (o->scale <= 0.0f) printf("graphics options: resolution_scale = auto (handheld 1.0, docked 1.2 of the game's size)\n");      /* 0.5: auto is 0 here; it was reported as out of range */
    else if (o->scale < 0.25f || o->scale > 2.0f) printf("graphics options: resolution_scale=%.2f is outside 0.25 .. 2.0: the nearest of the two is used\n", o->scale);
    fflush(stdout);
}
/* Android port, 0.2.3: the in-game menu (GameActivity) writes graphics.ini and calls this. The keys the present pass reads
 * every frame take effect at once: upscaling, fsr_sharpness, gsr_sharpness, sharpening, anti_aliasing, the performance overlay
 * (fps_counter, fps_average, fps_low, frame_time, fps_size). The
 * others need a new start, as before. */
void gfx_options_reload_live(void) {
    gfx_options();
    GfxOptions t = g_opt;
    FILE *f = fopen(g_opt.path, "rb");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *eq, *key = line, *val;
        trim(line);
        if (!line[0] || line[0] == ';' || line[0] == '#' || line[0] == '[' || !(eq = strchr(line, '='))) continue;
        *eq = 0; val = eq + 1;
        trim(key); trim(val);
        opt_key(&t, key, val);
    }
    fclose(f);
    if (t.fps30) { if (!t.fps_cap) t.fps_cap = 30; t.fps30 = 0; }
    g_opt.fps_cap = t.fps_cap;                     /* 0.2.8: the FPS limit is in the in-game menu (display.c reads it every frame) */
    g_opt.upscaler = t.upscaler; g_opt.fsr_sharp = t.fsr_sharp; g_opt.gsr_sharp = t.gsr_sharp; g_opt.sharpen = t.sharpen; g_opt.fxaa = t.fxaa; g_opt.fps_counter = t.fps_counter; g_opt.fps_avg = t.fps_avg; g_opt.fps_low = t.fps_low; g_opt.frame_time = t.frame_time; g_opt.ov_gpu = t.ov_gpu; g_opt.ov_cpu = t.ov_cpu; g_opt.ov_bat = t.ov_bat; g_opt.ov_soc = t.ov_soc; g_opt.ov_ram = t.ov_ram; g_opt.ov_drv = t.ov_drv; g_opt.ov_thr = t.ov_thr; g_opt.ov_graph = t.ov_graph; g_opt.fps_size = t.fps_size; g_opt.steady = t.steady;
    g_opt.framegen = t.framegen;                   /* 0.3.12: nvn_vk_motion.c fg_update switches it at the next real frame */
    g_opt.fg_fast = t.fg_fast;
    g_opt.dynup = t.dynup;
    static const char *k_up[] = {"bilinear", "gsr", "fsr", "bicubic"};
    printf("graphics options: changed in the game: upscaling=%s fsr_sharpness=%.0f gsr_sharpness=%.0f sharpening=%.0f anti_aliasing=%s fps_counter=%s steady_speed=%s fps_cap=%d frame_generation=%s frame_generation_quality=%s\n", k_up[t.upscaler & 3],
           100.0f * t.fsr_sharp, 100.0f * t.gsr_sharp, 100.0f * t.sharpen, t.fxaa ? "fxaa" : "off", t.fps_counter ? "on" : "off", t.steady ? "on" : "off", t.fps_cap ? t.fps_cap : 60, t.framegen == 2 ? "auto" : t.framegen ? "on" : "off", t.fg_fast ? "fast" : "high");
    fflush(stdout);
}
static int g_fg_auto_on;                          /* 0.3.22: frame_generation = auto, the render thread's decision */
void gfx_framegen_auto_set(int on) { __atomic_store_n(&g_fg_auto_on, on != 0, __ATOMIC_RELAXED); }
int gfx_framegen_on(void) {
    static int env = -2;
    if (env == -2) { const char *e = getenv("SMO_VK_FRAMEGEN"); env = e ? atoi(e) != 0 : -1; }
    if (env >= 0) return env;
    int m = gfx_options()->framegen;
    return m == 2 ? __atomic_load_n(&g_fg_auto_on, __ATOMIC_RELAXED) : m != 0;
}
/* frame generation halves the game's frame rate (a real and a made frame by turns on a 60 Hz display): not on iOS while the panel
 * runs at 120 Hz (runtime/ios/ios_app.m), where both fit in each 1/60 s and the game keeps 60 real frames (2026-12-04) */
int gfx_framegen_half(void) {
    if (!gfx_framegen_on()) return 0;
#ifdef SMO_IOS
    extern int ios_display_hz(void);
    if (ios_display_hz() >= 90) return 0;
#endif
    return 1;
}
int gfx_framegen_fast(void) {
    static int env = -2;
    if (env == -2) { const char *e = getenv("SMO_VK_FG_FAST"); env = e ? atoi(e) != 0 : -1; }
    return env >= 0 ? env : gfx_options()->fg_fast != 0;
}
const GfxOptions *gfx_options(void) {
    plat_once_run(&g_once, opt_load);
    return &g_opt;
}
