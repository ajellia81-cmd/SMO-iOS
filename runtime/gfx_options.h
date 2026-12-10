/* Track O (options), first set: config\graphics.ini. See gfx_options.c and plan\phases\O1_options.md. */
#ifndef GFX_OPTIONS_H
#define GFX_OPTIONS_H
typedef struct {
    char path[1024];         /* iOS port: 260 -> 1024 (PLAT_MAX_PATH): opt_path writes up to PLAT_MAX_PATH, which Darwin's fortified
                              * snprintf stops at once when the buffer is smaller (the fourth device run) */
    int renderer;            /* 0 Vulkan (default), 1 OpenGL                               env SMO_RENDERER=vk|gl wins */
    int window_mode;         /* 0 windowed, 1 borderless fullscreen (desktop size), 2 fullscreen (borderless, topmost, covering the
                              * monitor), 3 borderless window (the default: no frame, width x height, centred) */
    int width, height;       /* client size of the windowed modes (windowed, borderless window) */
    int present;             /* 0 clock (mailbox, else immediate, paced by our 60 Hz clock), 1 vsync on (fifo), 2 vsync off (immediate), 3 mailbox;   env SMO_VK_PRESENT wins */
    char gpu[64];            /* "" = discrete first; an index of the printed list, or a part of the device name   env SMO_VK_DEVICE wins */
    float scale;             /* internal resolution scale asked for (Vulkan: nvn_vk_draw.c rs_scale, 0.25 .. 1.0; env SMO_VK_SCALE wins) */
    int handheld;            /* 1: the game is told it runs handheld = it makes its own 1280x720 render targets instead of 1920x1080 */
    int aniso;               /* 0 = the game's own value; 2, 4, 8, 16 = at least that on samplers that filter between mip levels */
    int overlay;             /* 1: frame time in the title bar and a "frame-time:" log line every second */
    int shader_skip;         /* shader_wait: 0 hold (a draw waits for its shader or pipeline: the frame is late), 1 skip (near a fight the draw is left out until they are ready; nvn_vk_m4.c skip_on; env SMO_VK_NOHOLD wins) */
    int profile;            /* 0 custom (the keys as written), 1 low: scale, aniso and present are set by the profile (gfx_options.c) */
    int fps_counter;         /* fps_counter = on (default) | off: the frame rate in the corner (Android present pass; env SMO_FPS=0 wins) */
    int ov_gpu, ov_cpu, ov_bat, ov_soc, ov_ram, ov_drv, ov_thr, ov_graph;
    int widescreen;                     /* 0.5.5 TEST: widescreen = on | off (smo_widescreen.c), read at the start */   /* 0.5.3: overlay_gpu / _cpu / _battery / _soc / _ram / _driver / _thermal = on | off: more overlay lines (android_ovstats.c) */
    int fps_avg, fps_low, frame_time;   /* fps_average, fps_low, frame_time = on | off: more lines of the performance overlay (the present pass, nvn_vk_draw.c ov_text) */
    float fps_size;          /* fps_size = 50..200 (%): its size */
    int driver_system;       /* driver = custom (default: a custom Vulkan driver when one is installed, Android) | system (env SMO_DRIVER=system wins) */
    int fxaa;                /* anti_aliasing = fxaa: edges smoothed in the present pass (nvn_vk_draw.c) */
    int dynres;              /* dynamic_resolution = on: the game caps its 3D size by its quality setting; off: full size (smo_quality.c) */
    int upscaler;            /* upscaling = bilinear (0, default) | gsr (1) | fsr (2) | bicubic (3): how the present pass enlarges the picture (nvn_vk_draw.c up_mode; env SMO_UPSCALE wins) */
    float fsr_sharp, gsr_sharp;  /* fsr_sharpness, gsr_sharpness = 0..100 (%): the sharpening of FSR 1 (RCAS) and of GSR; sharpening is for bilinear and bicubic */
    float sharpen;           /* sharpening = 0..100 (%): contrast-adaptive sharpening in the present pass (0 = off) */
    int fps_cap;             /* fps_cap = 20..59: at most that many frames a second (0 or 60 = none; frame_rate = 30 wins); the game runs slower below 60 */
    int steady;              /* steady_speed = on: the game's logic runs as often as the time since the last frame asks (1..3 steps, smo_framerate.c), so the game keeps its speed below 60 fps; re-read in the game (gfx_options_reload_live) */
    int fps30;               /* frame_rate = 30: 30 frames a second are drawn and the game's logic runs twice a frame (full speed, smo_framerate.c) */
    int diag_off;            /* diagnostics = off (default, 1; an old "auto" line counts as off) | on (ARM GPUs: nvn_vk_draw.c diag_present, eq_begin) */
    int barriers;            /* pass_barriers = auto (0) | light (1) | full (2): the barrier between two render passes (nvn_vk_draw.c image_barrier, 0.3.4) */
    int output;              /* output_size = auto (0) | full (1) | game (2): the size of the picture handed to the screen (nvn_vk_draw.c present_pass, 0.3.1) */
    int boost;               /* boost = auto (default, 1) | on (2, always) | off (0): the frame's threads keep their CPUs' clocks up while frames are late (Android, android_perf.c) */
    int framegen;            /* frame_generation = off (default, 0) | on (1) | auto (2): a frame made after each real frame (nvn_vk_motion.c; 0.3.12; auto 0.3.22: fg_auto_tick); live; env SMO_VK_FRAMEGEN wins */
    int free_cores;          /* cpu_cores = fixed (default, 0) | free (1): the console core model off, Android places the game's threads (os_threads.c; 0.4.1); at start */
    int dynup;               /* iOS: dynamic_upscaling = on (default) | off: with frame generation the 3D's width follows the GPU so a real and a made frame fit in 1/60 s (nvn_vk_motion.c fg_ios_tick, smo_quality.c), the picture sharpened when it is smaller; live */
    int fg_fast;             /* frame_generation_quality = high (default, 0) | fast (1): made frames moved along the camera only (no moving objects, no forward pass; 0.3.22); live */
} GfxOptions;
const GfxOptions *gfx_options(void);      /* any thread; read once (the file is written with defaults when it does not exist) */
void gfx_options_reload_live(void);   /* the in-game menu: re-reads the keys that take effect at once (gfx_options.c) */
int gfx_framegen_on(void);            /* 0.3.12: frame generation wanted now (SMO_VK_FRAMEGEN=0/1, else frame_generation; auto: what fg_auto_tick decided); any thread */
void gfx_framegen_auto_set(int on);   /* 0.3.22: frame_generation = auto: the render thread's decision (nvn_vk_motion.c fg_auto_tick) */
int gfx_framegen_half(void);          /* frame generation runs the game at 30 (not at 120 Hz on iOS) */
int gfx_framegen_fast(void);          /* 0.3.22: frame_generation_quality = fast (SMO_VK_FG_FAST=0/1 wins) */
#endif
