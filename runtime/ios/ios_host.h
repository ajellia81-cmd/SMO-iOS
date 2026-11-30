/* ios_host.h - what the iOS host files tell each other (ios_app.m, nnpad_ios.c, ios_menu.m, ios_host.c).
 * iOS port (2026-11-30). The renderer and the rest of the runtime see the same calls as on Android (android_host.h). */
#ifndef IOS_HOST_H
#define IOS_HOST_H
#include <stdint.h>

/* ios_app.m: the app's state, read from any thread */
int ios_app_active(void);                 /* 1 while the app is in the foreground and active (drawing allowed) */
float ios_safe_inset(int side);           /* parts of the window: 0 left, 1 top, 2 right, 3 bottom (the Dynamic Island, the home indicator) */
const char *ios_documents(void);          /* the app's Documents folder: the game's files, saves, config, logs */
void ios_request_quit(void);              /* the menu's Exit: saves are waited for, then the app closes */

/* nnpad_ios.c <- ios_app.m (main thread) */
void ios_pad_added(uint32_t id);          /* an SDL_JoystickID */
void ios_pad_removed(uint32_t id);
void ios_pad_poll_main(void);             /* every pass of the main loop: the pads' state read, the rumble asked for applied */
void ios_touch(uint64_t finger, float x, float y, int down);   /* x, y: 0..1 of the window */
void ios_motion(const float *accel, const float *gyro);         /* m/s^2 and rad/s in the screen's axes (x right, y up, z out) */
int ios_pad_menu_button(uint32_t id, int button, int down);     /* a pad's button while the menu is open: 1 = the menu took it */
void ios_pads_warm(void);                 /* the app is active again: the pads' haptics are made ready before the first rumble */

/* ios_menu.m: the Recomp menu (the Android port's in-game menu), on the main thread */
void ios_menu_toggle(void);
int ios_menu_open(void);
void ios_menu_nav(int dx, int dy, int ok, int back);           /* a pad drives the menu */

/* display.c, nvn_vk.c */
void display_background_hold(int on);
void display_menu_hold(int on);
void android_window_changed(void *window);
void gfx_options_reload_live(void);
void nvn_vk_present_info(int out[5]);
void fs_quiesce(void);
void nvn_vk_pcache_save(const char *why);
#endif
