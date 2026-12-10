/* smo_huddiag.c - iOS diagnostic (2026-12-10): Cap Kingdom's coin counter (top left) showed its underline but not its coin and
 * digits until another kingdom had been visited; with English too, so not the Korean files. The picture panes there were drawn
 * as they should be (smo_hud lines), so the counter's own steps and its text are followed here:
 *   CoinCounter::tryStart [0x1de774], ::tryEnd [0x1de890], ::kill [0x1de73c], ::updatePanel(u32 count, int) [0x1de4f8],
 *   ::updateCountImmidiate [0x1de7dc], ::exeAppear [0x1de9b0], StageSceneLayout::appearCoinCounterForDemo [0x20cdbc],
 *   al::setTextBoxString(nn::ui2d::TextBox *, const char16_t *) [0x8b873c] (the pane's name and the string set),
 *   nn::ui2d::TextBox::DrawSelf [0xb0dc7c] (the text panes drawn at the top left: scale, alpha).
 * Addresses: OdysseyDecomp's data/file_list.yml for 1.0.0. Lines "smo_coin:". */
#ifdef SMO_IOS
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "runtime.h"

long long nvn_front_frame_next(void);
void __real_f_40001de774(Ctx *c);
void __real_f_40001de890(Ctx *c);
void __real_f_40001de73c(Ctx *c);
void __real_f_40001de4f8(Ctx *c);
void __real_f_40001de7dc(Ctx *c);
void __real_f_40001de9b0(Ctx *c);
void __real_f_400020cdbc(Ctx *c);
void __real_f_40008b873c(Ctx *c);
void __real_f_4000b0dc7c(Ctx *c);

static float hf(uint64_t a) { uint32_t u = rd32(a); float f; memcpy(&f, &u, 4); return f; }
static void hname(uint64_t pane, char *name, int n) {
    int i;
    for (i = 0; i < n - 1; i++) { uint64_t q = pane + 0xb8 + i; name[i] = (char)(rd32(q & ~3ull) >> ((q & 3) * 8)); if (!name[i]) break; }
    name[i < n - 1 ? i : n - 1] = 0;
}
static void u16str(uint64_t s, char *out, int n) {       /* UTF-16 to ASCII, others as '?' (and \uXXXX for private-use icons) */
    int o = 0;
    for (int i = 0; s && i < 64 && o < n - 8; i++) {
        uint64_t q = s + (uint64_t)i * 2;
        uint32_t ch = (rd32(q & ~3ull) >> ((q & 3) * 8)) & 0xffff;
        if (!ch) break;
        if (ch >= 0x20 && ch < 0x7f) out[o++] = (char)ch;
        else o += snprintf(out + o, (size_t)(n - o), "\\u%04x", ch);
    }
    out[o] = 0;
}
static void step(const char *what, Ctx *c, void (*real)(Ctx *)) {
    static struct { const char *w; long long n; } k[16];
    int i;
    for (i = 0; i < 16 && k[i].w && k[i].w != what; i++) {}
    long long n = 0;
    if (i < 16) { k[i].w = what; n = ++k[i].n; }
    if (n <= 20 || n % 600 == 0) printf("smo_coin: frame %lld: CoinCounter %s (call %lld, this %llx)\n", nvn_front_frame_next(), what, n, (unsigned long long)c->x[0]);
    real(c);
}
void __wrap_f_40001de774(Ctx *c) { step("tryStart", c, __real_f_40001de774); }
void __wrap_f_40001de890(Ctx *c) { step("tryEnd", c, __real_f_40001de890); }
void __wrap_f_40001de73c(Ctx *c) { step("kill", c, __real_f_40001de73c); }
void __wrap_f_40001de7dc(Ctx *c) { step("updateCountImmidiate", c, __real_f_40001de7dc); }
void __wrap_f_40001de9b0(Ctx *c) { step("exeAppear", c, __real_f_40001de9b0); }
void __wrap_f_400020cdbc(Ctx *c) { step("appearCoinCounterForDemo (StageSceneLayout)", c, __real_f_400020cdbc); }
void __wrap_f_40001de4f8(Ctx *c) {                          /* updatePanel(this, u32 count, int) */
    static long long n; static uint32_t last = 0xffffffffu;
    uint32_t cnt = (uint32_t)c->x[1];
    if (++n <= 20 || cnt != last) printf("smo_coin: frame %lld: CoinCounter updatePanel count %u, %d (call %lld)\n", nvn_front_frame_next(), cnt, (int)c->x[2], n);
    last = cnt;
    __real_f_40001de4f8(c);
}
void __wrap_f_40008b873c(Ctx *c) {                          /* al::setTextBoxString(TextBox *, const char16_t *) */
    char name[26], s[200];
    hname(c->x[0], name, sizeof name);
    static struct { uint64_t pane; char s[48]; } seen[256];
    static int nseen;
    u16str(c->x[1], s, sizeof s);
    int i;
    for (i = 0; i < nseen && seen[i].pane != c->x[0]; i++) {}
    if (i == nseen && nseen < 256) { seen[nseen].pane = c->x[0]; seen[nseen].s[0] = 1; nseen++; }
    if (i < 256 && strncmp(seen[i].s, s, sizeof seen[i].s - 1)) {
        snprintf(seen[i].s, sizeof seen[i].s, "%s", s);
        static long long said;
        if (said++ < 400) printf("smo_coin: frame %lld: text pane \"%s\" (%llx) set to \"%s\"\n", nvn_front_frame_next(), name, (unsigned long long)c->x[0], s);
    }
    __real_f_40008b873c(c);
}
void __wrap_f_4000b0dc7c(Ctx *c) {                          /* nn::ui2d::TextBox::DrawSelf: the top-left ones every 300 frames */
    uint64_t p = c->x[0];
    float tx = hf(p + 0x70 + 12), ty = hf(p + 0x70 + 28);
    if (tx < -300.0f && ty > 150.0f) {
        static long long window = -1; static uint64_t done[32]; static int nd;
        long long fr = nvn_front_frame_next();
        if (fr / 300 != window) { window = fr / 300; nd = 0; }
        int dup = 0; for (int i = 0; i < nd; i++) dup |= done[i] == p;
        if (!dup && nd < 32) {
            done[nd++] = p;
            char name[26]; hname(p, name, sizeof name);
            uint32_t fl = rd32(p + 0x58);
            printf("smo_coin: frame %lld: text pane \"%s\" (%llx) drawn at (%.0f, %.0f) scale %.2f x %.2f size %.0f x %.0f, flag 0x%02x alpha %u global alpha %u\n", fr, name, (unsigned long long)p,
                   tx, ty, hf(p + 0x70), hf(p + 0x70 + 20), hf(p + 0x50), hf(p + 0x54), fl & 0xff, (fl >> 8) & 0xff, (fl >> 16) & 0xff);
        }
    }
    __real_f_4000b0dc7c(c);
}
#endif
