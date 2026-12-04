/* nnpad_ios.c - nnpad.h on iOS: the touch controls, game controllers (SDL3 gamepads: Backbone, DualSense, Xbox, ...)
 * and the phone's motion sensors.
 *
 * iOS port (2026-11-30) of runtime/android/nnpad_android.c. Kept from it as they are: the players (player 1 = the touch
 * controls together with the first controller; touch_player = 2 makes the touch controls player 2 beside a controller),
 * the touch controls (layout, floating sticks, SHAKE, pos_ lines of controls.ini), the motion mapping and controls.ini's
 * keys. Changed for iOS:
 *   - touch = auto as in the player's other iOS ports: the controls are shown and used only while no controller is
 *     connected (no on/off ring on the screen; Recomp menu > Touch controls: Auto / Always / Off);
 *   - the controls sit inside the screen's safe area (the Dynamic Island and the home indicator): touch coordinates come
 *     in as parts of the window and are worked with as parts of the safe area; the shapes go out the other way;
 *   - controllers are SDL3 gamepads, read on the main thread (ios_pad_poll_main) into a snapshot the game reads;
 *     buttons by position (layout = positional) or by label (layout = labels) as on Android;
 *   - the controller's guide (Home) button opens the Recomp menu (ios_app.m); it never reaches the game;
 *   - rumble: the game's two bands go to the gamepad's two motors (SDL_RumbleGamepad), applied on the main thread. SDL's
 *     MFi rumble is replaced (tools/ios/sdl/mfi_rumble.m) so the haptics engines are ready before the first rumble;
 *   - the EXIT touch button opens the Recomp menu (Android: the leave question).
 * Not on iOS: bind_ lines (Android key codes); the hardware keyboard keys of nnhid.c's table still work through
 * plat_key_down (ios_app.m). */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>
#include "plat.h"
#include "nnpad.h"
#include "../android/android_host.h"      /* TouchShape, android_touch_shapes: the renderer draws the controls */
#include "ios_host.h"

enum { B_A, B_B, B_X, B_Y, B_LS, B_RS, B_L, B_R, B_ZL, B_ZR, B_PLUS, B_MINUS, B_LEFT, B_UP, B_RIGHT, B_DOWN, B_SHAKE = 32,
       B_EXIT = 33 };
#define STICK_MAX 32767
#define MAXPAD 8

typedef struct {
    int used, player;
    SDL_JoystickID id;
    SDL_Gamepad *pad;              /* main thread only */
    uint64_t buttons, latched;     /* snapshot (g_lock) */
    float ax[6];                   /* left x y, right x y, left trigger, right trigger: -1..1 / 0..1 */
    int rumble_dirty;              /* g_lock: the game asked for new strengths */
    float rumble_low, rumble_high;
    int name_said;
} Pad;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static Pad g_pad[MAXPAD];
static struct { int layout_labels, touch_mode, motion, camera_stick; float opacity, scale, deadzone, camera; int touch_p2, rumble; } g_cfg = {0, 0, 1, 1, 0.45f, 1.0f, 0.15f, 1.0f, 0, 1};
static int pad_on(int player) { for (int i = 0; i < MAXPAD; i++) if (g_pad[i].used && g_pad[i].player == player) return 1; return 0; }
static int touch_player(void) { return g_cfg.touch_p2 && pad_on(0) ? 1 : 0; }
static float g_accel[3] = {0, -9.80665f, 0}, g_gyro[3];
static int g_has_sensors;
static int64_t g_last_touch_ms, g_last_pad_ms, g_shake_until;

/* ---------------------------------------------------------------- the touch controls (as nnpad_android.c) */
typedef struct { float x, y, r; int bit; char label[4]; const char *key; } TButton;
static const TButton k_buttons[] = {
    {0.930f, 0.700f, 0.070f, B_A, "A", "A"}, {0.855f, 0.835f, 0.070f, B_B, "B", "B"}, {0.855f, 0.565f, 0.070f, B_X, "X", "X"}, {0.780f, 0.700f, 0.070f, B_Y, "Y", "Y"},
    {0.090f, 0.200f, 0.060f, B_L, "L", "L"}, {0.090f, 0.070f, 0.055f, B_ZL, "ZL", "ZL"}, {0.910f, 0.200f, 0.060f, B_R, "R", "R"}, {0.910f, 0.070f, 0.055f, B_ZR, "ZR", "ZR"},
    {0.420f, 0.060f, 0.045f, B_MINUS, "-", "MINUS"}, {0.580f, 0.060f, 0.045f, B_PLUS, "+", "PLUS"}, {0.690f, 0.880f, 0.050f, B_RS, "R3", "R3"},
    {0.690f, 0.540f, 0.055f, B_SHAKE, "~", "SHAKE"},
    {0.250f, 0.870f, 0.042f, B_LEFT, "<", "LEFT"}, {0.330f, 0.870f, 0.042f, B_RIGHT, ">", "RIGHT"}, {0.290f, 0.790f, 0.042f, B_UP, "^", "UP"}, {0.290f, 0.950f, 0.042f, B_DOWN, "v", "DOWN"},
    {0.250f, 0.060f, 0.040f, B_EXIT, "EX", "EXIT"},
};
#define NBUTTONS ((int)(sizeof k_buttons / sizeof k_buttons[0]))
static TButton g_btn[NBUTTONS];
static const float k_stick[2][3] = {{0.14f, 0.70f, 1.0f}, {0.56f, 0.72f, 1.0f}};
static float g_stick[2][3];
#define STICK_R(i) (0.13f * g_cfg.scale * g_stick[i][2])
#define KNOB_R(i) (0.06f * g_cfg.scale * g_stick[i][2])
static int stick_side(float x) {
    float mid = (g_stick[0][0] + g_stick[1][0]) * 0.5f;
    return g_stick[0][0] <= g_stick[1][0] ? (x < mid + 0.10f ? 1 : 2) : (x > mid - 0.10f ? 1 : 2);
}
typedef struct { uint64_t id; int kind, button; float x0, y0, x, y, px, py; } Finger;
static Finger g_fingers[10];
static float g_win_aspect = 2868.0f / 1320.0f;       /* width / height of the window (the renderer tells it) */
static float g_cam[2];

/* the safe area as parts of the window: x0, y0, w, h */
static void safe_rect(float r[4]) {
    float l = ios_safe_inset(0), t = ios_safe_inset(1), rr = ios_safe_inset(2), b = ios_safe_inset(3);
    if (l + rr > 0.5f) l = rr = 0;
    if (t + b > 0.5f) t = b = 0;
    r[0] = l; r[1] = t; r[2] = 1 - l - rr; r[3] = 1 - t - b;
}
static float safe_aspect(void) { float r[4]; safe_rect(r); return g_win_aspect * r[2] / r[3]; }
static float dist_h(float ax, float ay, float bx, float by) {
    float dx = (ax - bx) * safe_aspect(), dy = ay - by;
    return sqrtf(dx * dx + dy * dy);
}
/* As the player's other iOS ports (doaxbv-macos-ios touch_overlay.m): touch = auto shows and uses the touch controls only
 * while no controller is connected, always = also beside one, off = never. No switch on the screen: the setting is in the
 * Recomp menu (Controls) and controls.ini. Called with g_lock held. */
static int any_pad(void) { for (int i = 0; i < MAXPAD; i++) if (g_pad[i].used) return 1; return 0; }
static int touch_active(void) {
    static int env = -2;
    if (env == -2) env = getenv("SMO_TOUCH_SHOW") ? atoi(getenv("SMO_TOUCH_SHOW")) != 0 : -1;
    if (env >= 0) return env;
    if (g_cfg.touch_mode == 2) return 0;
    if (g_cfg.touch_mode == 1) return 1;
    return !any_pad();
}
static int touch_visible(int64_t now) { (void)now; return touch_active(); }
static int hit_button(float x, float y) {
    int best = -1;
    float bd = 1e9f;
    for (int i = 0; i < NBUTTONS; i++) {
        float d = dist_h(x, y, g_btn[i].x, g_btn[i].y), r = g_btn[i].r * g_cfg.scale * 1.25f;
        if (d < r && d < bd) { bd = d; best = i; }
    }
    return best;
}
void ios_touch(uint64_t finger, float wx, float wy, int down) {
    float sr[4];
    safe_rect(sr);
    float x = (wx - sr[0]) / sr[2], y = (wy - sr[1]) / sr[3];       /* parts of the safe area (may lie just outside it) */
    int64_t now = (int64_t)plat_ms64();
    int open_menu = 0;
    pthread_mutex_lock(&g_lock);
    g_last_touch_ms = now;
    Finger *f = NULL;
    for (int i = 0; i < 10; i++) if (g_fingers[i].kind && g_fingers[i].id == finger) f = &g_fingers[i];
    if (!down) { if (f) f->kind = 0; pthread_mutex_unlock(&g_lock); return; }
    if (!f) {
        for (int i = 0; i < 10 && !f; i++) if (!g_fingers[i].kind) f = &g_fingers[i];
        if (!f) { pthread_mutex_unlock(&g_lock); return; }
        int b = hit_button(x, y);
        f->id = finger; f->x0 = f->x = f->px = x; f->y0 = f->y = f->py = y;
        if (!touch_active()) f->kind = 5;                /* hidden: the touch is not the game's */
        else if (b >= 0) { f->kind = 3; f->button = b; open_menu = g_btn[b].bit == B_EXIT; }
        else f->kind = stick_side(x);
    } else {
        f->x = x; f->y = y;
        if (f->kind == 3 && g_btn[f->button].bit <= B_Y) {
            int b = hit_button(x, y);
            if (b >= 0 && g_btn[b].bit <= B_Y) f->button = b;
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (open_menu && !ios_menu_open()) ios_menu_toggle();      /* main thread (ios_app.m delivers touches there) */
}
static void touch_state(NnPadState *o, int64_t now) {      /* g_lock held */
    float lx = 0, ly = 0, cx = 0, cy = 0, asp = safe_aspect();
    for (int i = 0; i < 10; i++) {
        Finger *f = &g_fingers[i];
        if (f->kind == 3) {
            int bit = g_btn[f->button].bit;
            if (bit == B_SHAKE) g_shake_until = now + 120;
            else if (bit <= B_DOWN) o->buttons |= 1ull << bit;
        } else if (f->kind == 1) {
            float r = STICK_R(0), dx = (f->x - f->x0) * asp / r, dy = (f->y - f->y0) / r, m = sqrtf(dx * dx + dy * dy);
            if (m > 1) { dx /= m; dy /= m; }
            lx = dx; ly = -dy;
        } else if (f->kind == 2 && g_cfg.camera_stick) {
            float r = STICK_R(1), dx = (f->x - f->x0) * asp / r, dy = (f->y - f->y0) / r, m = sqrtf(dx * dx + dy * dy);
            if (m > 1) { dx /= m; dy /= m; }
            if (m > 0.08f) { cx = dx * (g_cfg.camera < 1 ? g_cfg.camera : 1); cy = dy * (g_cfg.camera < 1 ? g_cfg.camera : 1); }
        } else if (f->kind == 2) {
            cx += (f->x - f->px) * asp * 40.0f * g_cfg.camera;
            cy += (f->y - f->py) * 40.0f * g_cfg.camera;
            f->px = f->x; f->py = f->y;
        }
    }
    if (g_cfg.camera_stick) { g_cam[0] = cx; g_cam[1] = cy; }
    else { g_cam[0] = g_cam[0] * 0.5f + cx * 0.5f; g_cam[1] = g_cam[1] * 0.5f + cy * 0.5f; }
    float c0 = g_cam[0] > 1 ? 1 : g_cam[0] < -1 ? -1 : g_cam[0], c1 = g_cam[1] > 1 ? 1 : g_cam[1] < -1 ? -1 : g_cam[1];
    if (lx || ly) { o->lx = (int)(lx * STICK_MAX); o->ly = (int)(ly * STICK_MAX); }
    if (fabsf(c0) > 0.02f || fabsf(c1) > 0.02f) { o->rx = (int)(c0 * STICK_MAX); o->ry = (int)(-c1 * STICK_MAX); }
}
/* the shapes in parts of the WINDOW (the renderer's coordinates); radii in parts of the window's height */
static void to_window(TouchShape *s, const float sr[4]) { s->x = sr[0] + s->x * sr[2]; s->y = sr[1] + s->y * sr[3]; s->r *= sr[3]; }
int android_touch_shapes(TouchShape *out, int max, float *opacity) {
    int n = 0;
    int64_t now = (int64_t)plat_ms64();
    float sr[4], asp;
    safe_rect(sr);
    asp = safe_aspect();
    pthread_mutex_lock(&g_lock);
    if (touch_visible(now)) {
        uint64_t held = 0;
        for (int i = 0; i < 10; i++) if (g_fingers[i].kind == 3) held |= 1ull << g_fingers[i].button;
        for (int i = 0; i < NBUTTONS && n < max; i++) {
            TouchShape *s = &out[n++];
            s->x = g_btn[i].x; s->y = g_btn[i].y; s->r = g_btn[i].r * g_cfg.scale; s->round = 1; s->pressed = (int)(held >> i & 1);
            snprintf(s->label, sizeof s->label, "%s", g_btn[i].label);
        }
        float bx = g_stick[0][0], by = g_stick[0][1], kx = bx, ky = by;
        for (int i = 0; i < 10; i++) if (g_fingers[i].kind == 1) {
            bx = g_fingers[i].x0; by = g_fingers[i].y0;
            float r = STICK_R(0), dx = (g_fingers[i].x - bx) * asp, dy = g_fingers[i].y - by, m = sqrtf(dx * dx + dy * dy);
            if (m > r) { dx *= r / m; dy *= r / m; }
            kx = bx + dx / asp; ky = by + dy;
        }
        if (n + 2 <= max) {
            out[n].x = bx; out[n].y = by; out[n].r = STICK_R(0); out[n].round = 2; out[n].pressed = 0; out[n].label[0] = 0; n++;
            out[n].x = kx; out[n].y = ky; out[n].r = KNOB_R(0); out[n].round = 1; out[n].pressed = kx != bx || ky != by; snprintf(out[n].label, sizeof out[n].label, "LS"); n++;
        }
        if (g_cfg.camera_stick && n + 2 <= max) {
            float cbx = g_stick[1][0], cby = g_stick[1][1], ckx, cky;
            for (int i = 0; i < 10; i++) if (g_fingers[i].kind == 2) { cbx = g_fingers[i].x0; cby = g_fingers[i].y0; }
            ckx = cbx; cky = cby;
            for (int i = 0; i < 10; i++) if (g_fingers[i].kind == 2) {
                float r = STICK_R(1), dx = (g_fingers[i].x - cbx) * asp, dy = g_fingers[i].y - cby, m = sqrtf(dx * dx + dy * dy);
                if (m > r) { dx *= r / m; dy *= r / m; }
                ckx = cbx + dx / asp; cky = cby + dy;
            }
            out[n].x = cbx; out[n].y = cby; out[n].r = STICK_R(1); out[n].round = 2; out[n].pressed = 0; out[n].label[0] = 0; n++;
            out[n].x = ckx; out[n].y = cky; out[n].r = KNOB_R(1); out[n].round = 1; out[n].pressed = ckx != cbx || cky != cby; snprintf(out[n].label, sizeof out[n].label, "RS"); n++;
        }
    }
    *opacity = g_cfg.opacity;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < n; i++) to_window(&out[i], sr);
    return n;
}
void android_touch_aspect(float aspect) { if (aspect > 0.2f) g_win_aspect = aspect; }

/* ---------------------------------------------------------------- game controllers (SDL3) */
static int player_for_new_pad(int self) {           /* g_lock held: as nnpad_android.c ctl_for */
    int p = 0;
    for (int taken = 1; taken; ) {
        taken = 0;
        if (p == 1 && g_cfg.touch_p2) { taken = 1; p++; continue; }
        for (int k = 0; k < MAXPAD; k++) if (k != self && g_pad[k].used && g_pad[k].player == p) { taken = 1; p++; }
    }
    return p;
}
void ios_pad_added(uint32_t id) {                  /* main thread */
    SDL_Gamepad *gp = SDL_OpenGamepad((SDL_JoystickID)id);
    if (!gp) { printf("nnpad: gamepad %u could not be opened (%s)\n", (unsigned)id, SDL_GetError()); return; }
    pthread_mutex_lock(&g_lock);
    int slot = -1;
    for (int i = 0; i < MAXPAD; i++) if (g_pad[i].used && g_pad[i].id == id) slot = i;
    for (int i = 0; i < MAXPAD && slot < 0; i++) if (!g_pad[i].used) slot = i;
    if (slot < 0) { pthread_mutex_unlock(&g_lock); SDL_CloseGamepad(gp); return; }
    Pad *p = &g_pad[slot];
    if (!p->used) { memset(p, 0, sizeof *p); p->used = 1; p->id = id; p->player = player_for_new_pad(slot); }
    p->pad = gp;
    g_last_pad_ms = (int64_t)plat_ms64();
    int player = p->player;
    pthread_mutex_unlock(&g_lock);
    printf("nnpad: controller \"%s\" (gamepad %u) is player %d%s\n", SDL_GetGamepadName(gp) ? SDL_GetGamepadName(gp) : "?", (unsigned)id, player + 1,
           SDL_GetNumGamepadTouchpads(gp) ? "" : "");
}
void ios_pad_removed(uint32_t id) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAXPAD; i++) if (g_pad[i].used && g_pad[i].id == id) {
        if (g_pad[i].pad) SDL_CloseGamepad(g_pad[i].pad);
        printf("nnpad: controller of player %d disconnected\n", g_pad[i].player + 1);
        memset(&g_pad[i], 0, sizeof g_pad[i]);
    }
    pthread_mutex_unlock(&g_lock);
}
static int sdl_button_bit(SDL_GamepadButton b, int labels, SDL_Gamepad *gp) {
    /* positional (the default): the button where the console's A sits (east) is A. labels: the printed letter decides,
     * which SDL tells through the button's label */
    if (labels) {
        SDL_GamepadButtonLabel l = SDL_GetGamepadButtonLabel(gp, b);
        switch (l) {
        case SDL_GAMEPAD_BUTTON_LABEL_A: return B_A;
        case SDL_GAMEPAD_BUTTON_LABEL_B: return B_B;
        case SDL_GAMEPAD_BUTTON_LABEL_X: return B_X;
        case SDL_GAMEPAD_BUTTON_LABEL_Y: return B_Y;
        default: break;
        }
    }
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return B_B;
    case SDL_GAMEPAD_BUTTON_EAST: return B_A;
    case SDL_GAMEPAD_BUTTON_WEST: return B_Y;
    case SDL_GAMEPAD_BUTTON_NORTH: return B_X;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return B_L;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return B_R;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return B_LS;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return B_RS;
    case SDL_GAMEPAD_BUTTON_START: return B_PLUS;
    case SDL_GAMEPAD_BUTTON_BACK: return B_MINUS;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return B_LEFT;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return B_UP;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return B_RIGHT;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return B_DOWN;
    default: return -1;                            /* GUIDE: the Recomp menu (ios_app.m); MISC1 (share): not the game's */
    }
}
/* the Recomp menu (ios_menu.m) confirms and goes back with the buttons the game uses for A and B (2026-12-04): 1 A, 2 B, 0 neither */
int nnpad_ios_menu_role(uint32_t id, int button) {
    int bit = sdl_button_bit((SDL_GamepadButton)button, g_cfg.layout_labels, SDL_GetGamepadFromID((SDL_JoystickID)id));
    return bit == B_A ? 1 : bit == B_B ? 2 : 0;
}
static float axis(SDL_Gamepad *gp, SDL_GamepadAxis a) { return (float)SDL_GetGamepadAxis(gp, a) / 32767.0f; }
void ios_pad_poll_main(void) {                      /* main thread */
    int menu = ios_menu_open();
    pthread_mutex_lock(&g_lock);
    int64_t now = (int64_t)plat_ms64();
    for (int i = 0; i < MAXPAD; i++) {
        Pad *p = &g_pad[i];
        if (!p->used || !p->pad) continue;
        if (!SDL_GamepadConnected(p->pad)) {        /* a removal SDL did not report as an event (seen with a Backbone): the slot is freed
                                                       here, so touch = auto brings the touch controls back */
            printf("nnpad: controller of player %d is gone (found by polling)\n", p->player + 1);
            SDL_CloseGamepad(p->pad);
            memset(p, 0, sizeof *p);
            continue;
        }
        uint64_t b = 0;
        float ax[6] = {0};
        if (!menu) {                                 /* while the Recomp menu is open the game gets nothing from the pads */
            for (int k = 0; k < SDL_GAMEPAD_BUTTON_COUNT; k++) {
                if (!SDL_GetGamepadButton(p->pad, (SDL_GamepadButton)k)) continue;
                int bit = sdl_button_bit((SDL_GamepadButton)k, g_cfg.layout_labels, p->pad);
                if (bit >= 0) b |= 1ull << bit;
            }
            ax[0] = axis(p->pad, SDL_GAMEPAD_AXIS_LEFTX); ax[1] = axis(p->pad, SDL_GAMEPAD_AXIS_LEFTY);
            ax[2] = axis(p->pad, SDL_GAMEPAD_AXIS_RIGHTX); ax[3] = axis(p->pad, SDL_GAMEPAD_AXIS_RIGHTY);
            ax[4] = axis(p->pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER); ax[5] = axis(p->pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
        }
        int moved = b != 0;
        for (int k = 0; k < 6; k++) if (fabsf(ax[k] - p->ax[k]) > 0.2f) moved = 1;
        if (moved && (b || fabsf(ax[0]) > 0.3f || fabsf(ax[1]) > 0.3f || fabsf(ax[2]) > 0.3f || fabsf(ax[3]) > 0.3f || ax[4] > 0.3f || ax[5] > 0.3f)) g_last_pad_ms = now;
        p->latched |= b & ~p->buttons;
        p->buttons = b;
        memcpy(p->ax, ax, sizeof ax);
        if (p->rumble_dirty) {
            p->rumble_dirty = 0;
            float lo = g_cfg.rumble ? p->rumble_low : 0, hi = g_cfg.rumble ? p->rumble_high : 0;
            /* a long duration, renewed with every change: the game sends its strengths often (HD rumble every frame) and
             * zero to stop; SDL's MFi rumble (patched) keeps the motors' players alive past iOS's 30 s */
            SDL_RumbleGamepad(p->pad, (Uint16)(lo * 65535.0f), (Uint16)(hi * 65535.0f), lo > 0 || hi > 0 ? 10000 : 0);
        }
    }
    pthread_mutex_unlock(&g_lock);
}
static void stick(float x, float y, int *ox, int *oy) {
    float m = sqrtf(x * x + y * y), dz = g_cfg.deadzone;
    if (m <= dz) { *ox = *oy = 0; return; }
    float k = (m > 1 ? 1 : m - dz) / (1 - dz) / m;
    if (m > 1) k = 1 / m;
    *ox = (int)(x * k * STICK_MAX); *oy = (int)(-y * k * STICK_MAX);
}
static void pad_state(Pad *p, NnPadState *o) {      /* g_lock held */
    o->buttons |= p->buttons | p->latched;
    p->latched = 0;
    int lx, ly, rx, ry;
    stick(p->ax[0], p->ax[1], &lx, &ly);
    stick(p->ax[2], p->ax[3], &rx, &ry);
    if (lx || ly) { o->lx = lx; o->ly = ly; }
    if (rx || ry) { o->rx = rx; o->ry = ry; }
    if (p->ax[4] > 0.33f) o->buttons |= 1ull << B_ZL;
    if (p->ax[5] > 0.33f) o->buttons |= 1ull << B_ZR;
}

/* ---------------------------------------------------------------- motion (player of the touch controls) */
void ios_motion(const float *accel, const float *gyro) {
    pthread_mutex_lock(&g_lock);
    if (accel) memcpy(g_accel, accel, sizeof g_accel);
    if (gyro) memcpy(g_gyro, gyro, sizeof g_gyro);
    g_has_sensors = 1;
    pthread_mutex_unlock(&g_lock);
}
static void motion_state(NnPadState *o, int64_t now) {      /* g_lock held; as nnpad_android.c */
    float a[3] = {g_accel[0], g_accel[1], g_accel[2]}, g[3] = {g_gyro[0], g_gyro[1], g_gyro[2]};
    if (now < g_shake_until) {
        float t = (float)(g_shake_until - now) / 120.0f;
        a[0] += (t > 0.5f ? 30.0f : -30.0f);
        g[2] += 12.0f;
    }
    o->has_motion = g_cfg.motion && (g_has_sensors || now < g_shake_until);
    o->accel[0] = -a[0] / 9.80665f; o->accel[1] = a[1] / 9.80665f; o->accel[2] = -a[2] / 9.80665f;
    o->gyro[0] = -g[0] / 6.2831853f; o->gyro[1] = g[1] / 6.2831853f; o->gyro[2] = -g[2] / 6.2831853f;
}
int ios_motion_wanted(void) { return g_cfg.motion; }

/* ---------------------------------------------------------------- config/controls.ini (the Android port's keys) */
static const char k_default_ini[] =
"; Controls (iOS). Written with these defaults at the first start; read again when it changes.\n"
"; layout: positional = the face button in the console's A position (right) acts as A (B bottom, X top, Y left);\n"
";         labels = the printed letter decides.\n"
"layout = positional\n"
"; touch: auto = shown while no controller is connected; on = always (beside a controller too); off\n"
"touch = auto\n"
"touch_opacity = 0.45\n"
"touch_scale = 1.0\n"
"; controller sticks: the dead zone (0..0.5)\n"
"deadzone = 0.15\n"
"; the touch camera: stick = a floating right stick (as the left one); drag = the camera follows the finger\n"
"camera_touch = stick\n"
"; the touch camera's speed (0.2..4; with the stick, below 1 slows it)\n"
"camera_speed = 1.0\n"
"; the phone's own motion sensors as the console's (Cappy throws, motion aiming): on | off\n"
"motion = on\n"
"; the controller's rumble: on | off\n"
"rumble = on\n"
"; who the touch controls are while a controller is connected: 1 = player 1 together with the first controller; 2 = player 2\n"
";   (the game's two-player mode: pause menu, Two Players; player 2 plays Cappy). Without a controller they are player 1.\n"
"touch_player = 1\n";
static uint64_t g_ini_stamp;
static void load_config(int force) {
    char path[PLAT_MAX_PATH], line[256];
    uint64_t stamp = 0;
    snprintf(path, sizeof path, "%s/config/controls.ini", plat_data_root());
    if (!plat_file_stamp(path, NULL, &stamp)) {
        snprintf(line, sizeof line, "%s/config", plat_data_root());
        plat_mkdirs(line);
        FILE *f = fopen(path, "w");
        if (f) { fputs(k_default_ini, f); fclose(f); }
        plat_file_stamp(path, NULL, &stamp);
    }
    if (!force && stamp == g_ini_stamp) return;
    g_ini_stamp = stamp;
    TButton btn[NBUTTONS];
    float st[2][3];
    int moved = 0;
    memcpy(btn, k_buttons, sizeof btn);
    memcpy(st, k_stick, sizeof st);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) {
        char key[64], val[64];
        float x, y, size = 1;
        if (line[0] != ';' && sscanf(line, " pos_%63[^= ] = %f %f %f", key, &x, &y, &size) >= 3) {
            x = x < 0 ? 0 : x > 1 ? 1 : x; y = y < 0 ? 0 : y > 1 ? 1 : y; size = size < 0.5f ? 0.5f : size > 2.5f ? 2.5f : size;
            if (!strcmp(key, "LSTICK") || !strcmp(key, "RSTICK")) { float *p = st[key[0] == 'R']; p[0] = x; p[1] = y; p[2] = size; moved++; }
            else for (int i = 0; i < NBUTTONS; i++) if (!strcmp(key, k_buttons[i].key)) { btn[i].x = x; btn[i].y = y; btn[i].r = k_buttons[i].r * size; moved++; }
            continue;
        }
        if (line[0] == ';' || sscanf(line, " %63[^= ] = %63s", key, val) != 2) continue;
        if (!strcmp(key, "layout")) g_cfg.layout_labels = !strcmp(val, "labels");
        else if (!strcmp(key, "touch")) g_cfg.touch_mode = !strcmp(val, "on") ? 1 : !strcmp(val, "off") ? 2 : 0;
        else if (!strcmp(key, "touch_opacity")) { float v = (float)atof(val); g_cfg.opacity = v < 0 ? 0 : v > 1 ? 1 : v; }
        else if (!strcmp(key, "touch_scale")) { float v = (float)atof(val); g_cfg.scale = v < 0.6f ? 0.6f : v > 1.6f ? 1.6f : v; }
        else if (!strcmp(key, "deadzone")) { float v = (float)atof(val); g_cfg.deadzone = v < 0 ? 0 : v > 0.5f ? 0.5f : v; }
        else if (!strcmp(key, "camera_speed")) { float v = (float)atof(val); g_cfg.camera = v < 0.2f ? 0.2f : v > 4 ? 4 : v; }
        else if (!strcmp(key, "motion")) g_cfg.motion = strcmp(val, "off") != 0;
        else if (!strcmp(key, "rumble")) g_cfg.rumble = strcmp(val, "off") != 0;
        else if (!strcmp(key, "camera_touch")) g_cfg.camera_stick = strcmp(val, "drag") != 0;
        else if (!strcmp(key, "touch_player")) g_cfg.touch_p2 = atoi(val) == 2;
    }
    if (f) fclose(f);
    {   /* once: the on/off ring of the earlier builds wrote "touch = off" when it was tapped; the ring is gone and touch = auto
         * now shows the controls only without a controller, so a saved off from those builds is made auto (a line added at the
         * end wins; the Recomp menu sets off again if that is wanted) */
        char mk[PLAT_MAX_PATH];
        snprintf(mk, sizeof mk, "%s/config/.touch_ring_gone", plat_data_root());
        FILE *m = fopen(mk, "rb");
        if (m) fclose(m);
        else {
            if (g_cfg.touch_mode == 2) {
                FILE *a = fopen(path, "ab");
                if (a) { fputs("touch = auto\n", a); fclose(a); }
                g_cfg.touch_mode = 0;
                printf("nnpad: controls: touch = off from the old on/off ring made auto (once)\n");
            }
            m = fopen(mk, "wb");
            if (m) fclose(m);
        }
    }
    pthread_mutex_lock(&g_lock);
    memcpy(g_btn, btn, sizeof g_btn);
    memcpy(g_stick, st, sizeof g_stick);
    pthread_mutex_unlock(&g_lock);
    if (moved) printf("nnpad: controls: %d touch controls placed by the player\n", moved);
    printf("nnpad: controls: layout %s, touch %s (opacity %.2f, scale %.2f), dead zone %.2f, camera %s speed %.2f, motion %s, rumble %s, touch is player %d beside a controller\n",
           g_cfg.layout_labels ? "labels" : "positional", g_cfg.touch_mode == 1 ? "on" : g_cfg.touch_mode == 2 ? "off" : "auto",
           g_cfg.opacity, g_cfg.scale, g_cfg.deadzone, g_cfg.camera_stick ? "stick" : "drag", g_cfg.camera, g_cfg.motion ? "on" : "off",
           g_cfg.rumble ? "on" : "off", g_cfg.touch_p2 ? 2 : 1);
}

/* ---------------------------------------------------------------- nnpad.h */
int nnpad_init(void) { load_config(1); return 1; }
void nnpad_poll(int force) {
    static uint64_t last;
    uint64_t now = plat_ms64();
    if (!force && now - last < 1000) return;
    last = now;
    load_config(0);
}
int nnpad_present(int player) {
    pthread_mutex_lock(&g_lock);
    int any = player == touch_player() && touch_active();
    for (int i = 0; i < MAXPAD; i++) any |= g_pad[i].used && g_pad[i].player == player;
    pthread_mutex_unlock(&g_lock);
    return any;
}
int nnpad_get(int player, NnPadState *out) {
    int64_t now = (int64_t)plat_ms64();
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_lock);
    int tp = touch_player(), any = player == tp && touch_active();
    for (int i = 0; i < MAXPAD; i++) if (g_pad[i].used && g_pad[i].player == player) { pad_state(&g_pad[i], out); any = 1; }
    if (player == tp && touch_active() && !ios_menu_open()) {
        touch_state(out, now);
        motion_state(out, now);
    }
    pthread_mutex_unlock(&g_lock);
    out->buttons &= 0xffff;
    out->wired = 1;
    {   static int on = -1; static int64_t last;
        if (on < 0) on = getenv("SMO_PADLOG") && atoi(getenv("SMO_PADLOG"));
        if (on && player == 0 && (out->lx || out->ly || out->rx || out->ry || out->buttons) && now - last >= 1000) {
            last = now;
            printf("nnpad: player 1: buttons %llx, left stick %d %d, right stick %d %d\n", (unsigned long long)out->buttons, out->lx, out->ly, out->rx, out->ry);
        }
    }
    return any;
}
void nnpad_rumble(int player, float low, float high) {     /* the game's thread: only the strengths are recorded */
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAXPAD; i++) {
        Pad *p = &g_pad[i];
        if (!p->used || p->player != player) continue;
        if (fabsf(p->rumble_low - low) < 0.01f && fabsf(p->rumble_high - high) < 0.01f) continue;
        p->rumble_low = low; p->rumble_high = high; p->rumble_dirty = 1;
    }
    pthread_mutex_unlock(&g_lock);
}
void ios_pads_warm(void) {
    /* the app is active again. SDL's patched MFi rumble readies the haptics engines itself when the app becomes active
     * and when a pad is opened (tools/ios/sdl/mfi_rumble.m); here only the game's last strengths are sent again, since
     * iOS stopped the motors in the background */
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAXPAD; i++) if (g_pad[i].used && (g_pad[i].rumble_low > 0 || g_pad[i].rumble_high > 0)) g_pad[i].rumble_dirty = 1;
    pthread_mutex_unlock(&g_lock);
    printf("nnpad: back in the foreground: the pads' haptics are made ready again (SDL's MFi rumble)\n");
}
void nnpad_disconnect(int player) { (void)player; }
void nnpad_swap(int a, int b) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAXPAD; i++) if (g_pad[i].used) { if (g_pad[i].player == a) g_pad[i].player = b; else if (g_pad[i].player == b) g_pad[i].player = a; }
    pthread_mutex_unlock(&g_lock);
}
int nnpad_keyboard_player(void) { return 0; }
int nnpad_kb_vk(int idx) {
    static const int k[24] = {'Z', 'X', 'C', 'V', 0, 0, 'Q', 'E', 'A', 'S', PLAT_VK_RETURN, PLAT_VK_BACK, 'J', 'I', 'L', 'K',
                              PLAT_VK_LEFT, PLAT_VK_UP, PLAT_VK_RIGHT, PLAT_VK_DOWN, '4', '8', '6', '2'};
    return idx >= 0 && idx < 24 ? k[idx] : 0;
}
int nnpad_hotkey_vk(int which) { return which == 0 ? PLAT_VK_F1 : 0; }
unsigned nnpad_hotkey_combo(void) { return (1u << B_LS) | (1u << B_RS); }
int nnpad_tool(int argc, char **argv) { (void)argc; (void)argv; return -1; }
int nnpad_selftest(const NnHidHooks *h) { (void)h; printf("nnpad: the SDL pad self-test is a desktop test\n"); return 0; }
