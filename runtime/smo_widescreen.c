/* smo_widescreen.c - graphics.ini widescreen = on | off (0.5.5, on by default): the 3D view fills a phone's wider screen.
 *
 * The game draws a 16:9 picture; on a 19.5:9 or 20:9 phone the present pass leaves bars at the sides. Here (our own design,
 * from the game's functions; nothing of other ports):
 *   1. al::getSceneFrameBufferMainAspect [main 0x9cf324] (the frame buffer's width / height, which the scene's cameras take as
 *      their aspect) answers the window's aspect instead of 16:9, so the cameras see more at the sides (Hor+: the same
 *      vertical view, wider horizontally) into the same 16:9 picture, squeezed;
 *   2. the present pass (nvn_vk_draw.c) stretches the picture over the whole window, which undoes the squeeze;
 *   3. nn::ui2d::DrawInfo::SetProjectionMtx [0xafeca0] (every layout: the HUD, menus, messages) gets its matrix's first row
 *      scaled by 16:9 / the window's aspect, so the layout is squeezed by what the stretch adds: it ends up undistorted, in
 *      the middle 16:9 of the screen. Only projections of a 16:9 layout are changed (a layout drawn into a texture of
 *      another shape is left alone); a 16:9 layout drawn into a texture would be squeezed (not seen yet: to be checked).
 * The picture keeps its pixels, so it is softer by the stretch (19.5:9: 22%); resolution_scale can make up for it.
 * Read at the start (the scenes take their aspect when they are made). libsmo.so is linked with -Wl,--wrap=f_40009cf324
 * and -Wl,--wrap=f_4000afeca0 (their callers are in other objects). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "plat.h"
#include "runtime.h"
#include "gfx_options.h"

void __real_f_40009cf324(Ctx *c);
void __real_f_4000afeca0(Ctx *c);
void __real_f_4000b0a35c(Ctx *c);
void __real_f_4000b0a798(Ctx *c);
void __real_f_4000b14150(Ctx *c);
void __real_f_4000b14ab4(Ctx *c);
float nvn_vk_window_aspect(void);                    /* nvn_vk_draw.c: the window's width / height as the app sees it (0 until the first present) */

static int ws_on(void) {
    static int on = -1;
    if (on < 0) { on = gfx_options()->widescreen != 0; if (on) printf("smo_widescreen: on: the 3D view fills the window in the stage, demo and ending scenes; the layouts stay 16:9 in the middle\n"); }
    return on;
}
static float ws_aspect(void) {                       /* the window's aspect when it is wider than 16:9, else 0 */
    float a = nvn_vk_window_aspect();
    return a > 16.0f / 9.0f + 0.01f && a < 4.0f ? a : 0.0f;
}

/* Which scene is widened: the title screen is a full-screen layout over a small 3D scene, which widened showed the scene's
 * white and black at the sides of the 16:9 layout; it keeps its shape (bars) and the stage, demo and ending scenes are
 * widened. The scene is known by the call: TitleMenuScene::init asks at main 0x5059b4 (return address 0x5059b8). */
static volatile int g_ws_active;
int smo_widescreen_active(void) { return g_ws_active; }
void __wrap_f_40009cf324(Ctx *c) {                   /* float al::getSceneFrameBufferMainAspect(const al::Scene *) */
    uint64_t lr = c->x[30];
    __real_f_40009cf324(c);
    if (!ws_on()) return;
    float game = c->v[0].f[0], a = ws_aspect();
    if ((lr & 0xfffffffULL) == 0x5059b8ULL) { g_ws_active = 0; return; }      /* the title screen: 16:9 */
    if (a > 0.0f && game > 1.76f && game < 1.79f) {  /* a 16:9 frame buffer: the window's aspect instead */
        g_ws_active = 1;
        static int logged;
        if (!logged) { logged = 1; printf("smo_widescreen: scene aspect %.4f -> %.4f\n", game, a); fflush(stdout); }
        vzero(&c->v[0]); c->v[0].f[0] = a;
    }
}

void __wrap_f_4000afeca0(Ctx *c) {                   /* nn::ui2d::DrawInfo::SetProjectionMtx(this, const MatrixColumnMajor4x4f &) */
    uint64_t self = c->x[0];
    __real_f_4000afeca0(c);
    if (!ws_on() || !g_ws_active) return;
    float a = ws_aspect();
    if (a <= 0.0f) return;
    uint64_t m = self + 16;                          /* the matrix the call stored (column-major: element row r, column c at c * 4 + r) */
    float m00, m11;
    uint32_t u = rd32(m + 0); memcpy(&m00, &u, 4);
    u = rd32(m + 20); memcpy(&m11, &u, 4);
    if (m00 == 0.0f || m11 == 0.0f) return;
    float shape = (m11 > 0 ? m11 : -m11) / (m00 > 0 ? m00 : -m00);      /* an orthographic projection of a w x h layout: m00 = 2 / w, m11 = 2 / h */
    if (shape < 1.76f || shape > 1.79f) return;      /* not a 16:9 layout */
    float k = (16.0f / 9.0f) / a;
    for (int col = 0; col < 4; col++) {
        uint64_t p = m + (uint64_t)col * 16;
        float v; uint32_t w = rd32(p); memcpy(&v, &w, 4);
        v *= k; memcpy(&w, &v, 4); wr32(p, w);
    }
    static int logged;
    if (!logged) { logged = 1; printf("smo_widescreen: a 16:9 layout projection squeezed by %.3f\n", k); fflush(stdout); }
}

/* iOS port: full-screen pictures of a squeezed layout. Step 3 keeps each layout 16:9 in the middle, and with it the pictures
 * meant to cover the whole screen: the pause menu's blurred picture of the game, the fades of a scene change, a stage's tint
 * over the view, all ended at the edges of the 16:9 middle (iPhone, 2026-11-30: the pause picture narrowed, a seam at the
 * 16:9 edges in the Cap Kingdom). A picture pane at least as large as the 1280 x 720 layout is made wider by what the
 * squeeze takes away (1 / k) while it is calculated and drawn, then given back its size: it covers the window again, the
 * others keep their shape. nn::ui2d::Pane fields (public nnheaders, Pane.h): mScale at 0x48, mSize (width, height) at 0x50,
 * mPanelName at 0xb8. Functions (OdysseyDecomp's list for 1.0.0): nn::ui2d::Picture::Calculate [0xb0a35c],
 * nn::ui2d::Picture::DrawSelf [0xb0a798]. */
static float pane_f(uint64_t a) { uint32_t u = rd32(a); float f; memcpy(&f, &u, 4); return f; }
static void pane_setf(uint64_t a, float f) { uint32_t u; memcpy(&u, &f, 4); wr32(a, u); }
int smo_capture_was_wide(void);                /* smo_capture.c */
static float absf_(float v) { return v < 0 ? -v : v; }
/* How a full-screen pane of a squeezed layout is made to cover the window (audit of 2026-12-02, the panes the logs named):
 *   WIDTH   only its width grows by 1/k: a capture of the widened view (PicCaptureUse in the pause menu: the picture in it is
 *           the squeezed 3D view, so stretched back it is right) and a band across the screen (PicBase, PicBaseB / T, the
 *           gradient under the button guide: a taller band would change the HUD);
 *           and a 16:9 pane (the fades, PicFade; the backgrounds PicBG00 / 01; panes that copy the frame buffer under them):
 *           widened it is exactly the frame buffer;
 *   UNIFORM width and height grow by 1/k (it overflows above and below, its shape stays): shapes that are not 16:9 or a
 *           band (PicWipe, the round wipe of a scene change: widened alone it became an ellipse; PicBG 1400 x 560);
 *   NONE    a pane with a movie (kept 16:9: covering would cut its top and bottom) and a capture of a 16:9 scene. */
enum { FULL_NONE, FULL_WIDTH, FULL_UNIFORM };
static void pane_name(uint64_t pane, char *name, int n) {
    int i;
    for (i = 0; i < n - 1; i++) { uint64_t q = pane + 0xb8 + i; name[i] = (char)(rd32(q & ~3ull) >> ((q & 3) * 8)); if (!name[i]) break; }
    name[i < n - 1 ? i : n - 1] = 0;
}
static int full_mode(uint64_t pane, float *kout) {
    if (!ws_on() || !g_ws_active) return FULL_NONE;
    float a = ws_aspect();
    if (a <= 0.0f) return FULL_NONE;
    float w = pane_f(pane + 0x50), h = pane_f(pane + 0x54);
    /* its size on the screen: by its global matrix (mMtx at 0x70, the last calculation's: the parents' scales too; a pane
     * made small and scaled up by its parent covers the screen as well), at least by its own scale */
    float gx = absf_(pane_f(pane + 0x70)), gy = absf_(pane_f(pane + 0x70 + 16));
    float gy2 = absf_(pane_f(pane + 0x70 + 20));
    if (gy2 > gy) gy = gy2;
    float sx = absf_(pane_f(pane + 0x48)), sy = absf_(pane_f(pane + 0x4c));
    if (gx < sx) gx = sx;
    if (gy < sy) gy = sy;
    float ew = w * gx, eh = h * gy;
    /* any height: a band across the whole width (the dark gradient under a stage's button guide, 2026-12-02 screenshot: the
     * seam only in the lower part of the screen) has to reach the window's edges as well */
    if (!(ew >= 1270.0f && eh >= 4.0f && ew < 20000.0f)) return FULL_NONE;
    float k = (16.0f / 9.0f) / a;
    char name[26];
    pane_name(pane, name, sizeof name);
    int mode;
    if (strstr(name, "Movie")) mode = FULL_NONE;
    else if (!strncmp(name, "PicCapture", 10)) mode = smo_capture_was_wide() ? FULL_WIDTH : FULL_NONE;
    else if (eh < ew * (9.0f / 16.0f) * 0.5f) mode = FULL_WIDTH;     /* a band */
    else if (ew / eh > 1.6f && ew / eh < 2.0f) mode = FULL_WIDTH;     /* 16:9: exactly the frame buffer once widened. Grown on both
        sides it reached past the buffer's top and bottom, and a pane that shows a copy of the frame buffer under it (the save
        menu's confirmation, 2026-12-02: the files showed through it; right with widescreen off) lost what it copies */
    else mode = FULL_UNIFORM;                                          /* other shapes (the round wipe) keep their shape */
    static uint64_t seen[48];
    static int nseen;
    uint64_t hsh = 1469598103934665603ull;
    for (int i = 0; name[i]; i++) hsh = (hsh ^ (uint8_t)name[i]) * 1099511628211ull;
    int known = 0;
    for (int i = 0; i < nseen; i++) known |= seen[i] == hsh;
    if (!known && nseen < 48) {
        seen[nseen++] = hsh;
        printf("smo_widescreen: full-screen pane \"%s\" (size %.0f x %.0f, on the screen %.0f x %.0f): %s by %.3f\n", name, w, h, ew, eh,
               mode == FULL_WIDTH ? "widened" : mode == FULL_UNIFORM ? "enlarged (both sides)" : "kept", 1.0f / k);
        fflush(stdout);
    }
    *kout = k;
    return mode;
}
static void widened_call(Ctx *c, void (*real)(Ctx *)) {
    uint64_t pane = c->x[0];
    float k = 0.0f;
    int mode = full_mode(pane, &k);
    if (mode == FULL_NONE || k <= 0.0f) { real(c); return; }
    float w = pane_f(pane + 0x50), h = pane_f(pane + 0x54);
    pane_setf(pane + 0x50, w / k);
    if (mode == FULL_UNIFORM) pane_setf(pane + 0x54, h / k);
    real(c);
    pane_setf(pane + 0x50, w);
    if (mode == FULL_UNIFORM) pane_setf(pane + 0x54, h);
}
void __wrap_f_4000b0a35c(Ctx *c) { widened_call(c, __real_f_4000b0a35c); }     /* nn::ui2d::Picture::Calculate(this, DrawInfo &, CalculateContext &, bool) */
/* A screen capture taken in a 16:9 scene and shown in a widened one: after New game the mode menu is captured at the press
 * and on the Switch the picture shown while the opening loads is black under "In the skies above Peach's castle..." (the
 * menu has faded out by then; a recording of the console, 2026-12-02). Here the capture held the menu at the press, so the
 * menu stayed behind the text for the whole load. Such a capture is not drawn: what is under it is the cleared frame. */
static int capture_hidden(uint64_t pane) {         /* also the other way: a capture of a widened scene (a squeezed picture) shown in a 16:9 one, as on the way back to the title */
    if (!ws_on() || !g_ws_active || smo_capture_was_wide()) return 0;    /* only a 16:9 capture in a widened scene (the other way hid the title's save-menu backdrop, 2026-12-02) */
    char name[12];
    pane_name(pane, name, sizeof name);
    if (strncmp(name, "PicCapture", 10)) return 0;
    static int logged;
    if (logged < 2) { logged++; printf("smo_widescreen: a capture of a %s scene is not drawn in the %s scene after it (black, as on the console after a fade)\n", g_ws_active ? "16:9" : "widened", g_ws_active ? "widened" : "16:9"); fflush(stdout); }
    return 1;
}
/* iOS diagnostic (2026-12-10, "smo_hud:"): Cap Kingdom's coin counter drew its underline but not its coin and digits until another
 * kingdom had been visited. Every picture pane drawn is named once, the first time, with the frame and where its centre is (layout
 * units, 0,0 the middle, +y up), and again when one not drawn for 10 s comes back: the panes of the counter that show up only
 * after the trip say which part the game leaves out. */
long long nvn_front_frame_next(void);
static void hud_note(uint64_t pane) {
    static struct { uint64_t h; long long last; } seen[1024];
    static int nseen, full;
    char name[26];
    pane_name(pane, name, sizeof name);
    uint64_t hsh = 1469598103934665603ull;
    for (int i = 0; name[i]; i++) hsh = (hsh ^ (uint8_t)name[i]) * 1099511628211ull;
    long long fr = nvn_front_frame_next();
    {   /* the top-left corner (the coin counter): every such pane once every 300 frames with its scale on the screen (its global
         * matrix) and the bytes after its size (nnheaders Pane.h: flag, alpha, global alpha) */
        float tx = pane_f(pane + 0x70 + 12), ty = pane_f(pane + 0x70 + 28);
        static long long window; static uint64_t done[64]; static int ndone;
        if (fr / 300 != window) { window = fr / 300; ndone = 0; }
        if (tx < -300.0f && ty > 180.0f && ndone < 64) {
            int dup = 0; for (int i = 0; i < ndone; i++) dup |= done[i] == hsh;
            if (!dup) {
                done[ndone++] = hsh;
                uint32_t fl = rd32(pane + 0x58);
                printf("smo_hud: frame %lld: top-left \"%s\" at (%.0f, %.0f) scale %.2f x %.2f, flag 0x%02x alpha %u global alpha %u\n", fr, name, tx, ty,
                       pane_f(pane + 0x70), pane_f(pane + 0x70 + 20), fl & 0xff, (fl >> 8) & 0xff, (fl >> 16) & 0xff);
            }
        }
    }
    for (int i = 0; i < nseen; i++) if (seen[i].h == hsh) {
        if (fr - seen[i].last > 600) printf("smo_hud: frame %lld: picture \"%s\" drawn again (at %.0f, %.0f) after %lld frames\n", fr, name, pane_f(pane + 0x70 + 12), pane_f(pane + 0x70 + 28), fr - seen[i].last);
        seen[i].last = fr; return;
    }
    if (nseen == 1024) { if (!full++) printf("smo_hud: 1024 picture panes named; no more\n"); return; }
    seen[nseen].h = hsh; seen[nseen].last = fr; nseen++;
    printf("smo_hud: frame %lld: picture \"%s\" drawn first (at %.0f, %.0f, size %.0f x %.0f)\n", fr, name, pane_f(pane + 0x70 + 12), pane_f(pane + 0x70 + 28), pane_f(pane + 0x50), pane_f(pane + 0x54));
}
void __wrap_f_4000b0a798(Ctx *c) {
#ifdef SMO_IOS
    hud_note(c->x[0]);
#endif
    if (capture_hidden(c->x[0])) return; widened_call(c, __real_f_4000b0a798);
}     /* nn::ui2d::Picture::DrawSelf(this, DrawInfo &, CommandBuffer &) */
void __wrap_f_4000b14150(Ctx *c) { widened_call(c, __real_f_4000b14150); }     /* nn::ui2d::Window::Calculate: a full-screen window pane (a frame or a backdrop) as a picture */
void __wrap_f_4000b14ab4(Ctx *c) { widened_call(c, __real_f_4000b14ab4); }     /* nn::ui2d::Window::DrawSelf */
