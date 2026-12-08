/* Track V, session 4 (M4, design section 5): stages, pipelines and the worker threads that make them AHEAD of the draw.
 * Included by nvn_vk_draw.c (not a build unit of its own); replaces that file's "stages" and "pipelines" sections and its
 * start-up workers of session 3.
 *
 *   - nvnProgramSetShaders (guest thread) -> nvn_vk_program_set: a copy of the program's machine code goes to the worker
 *     queue at once. A worker translates each stage (mx_translate -> glslang -> module, or the record on disk), then makes
 *     pipelines for the pair: the keys of ..\cache\vk\pipes.bin were all made at start; for a pair with no recorded key the
 *     keys are PREDICTED = the pair x the pass signatures most used so far (at most 3), triangles.
 *   - a draw looks up; when its stage or pipeline is being made by a worker it WAITS for it, when nobody makes it it makes
 *     it itself. Either way the render thread stands still at that draw: the present is late, no draw is dropped or
 *     reordered. Every such hold is counted (g_hold_*; "holds so far" in the nvn_vk_perf line).
 *   - with VK_EXT_extended_dynamic_state3 blend enable / equation / write mask, polygon mode, alpha to coverage, depth
 *     clamp and the sample mask are dynamic state, so the key is (stages, topology class, pass formats, samples, logic op,
 *     sample shading): few keys per pair, which is what makes the prediction possible.
 * One lock (g_sh_lock) guards the stage table, the pipeline table, the signature / pair tables and the job queue. */
#ifdef _WIN32
#include <psapi.h>
#endif
typedef struct { uint8_t unit, dim, shadow; uint16_t binding; } VSmp;
typedef struct VStage {
    uint64_t h, hb;                                /* h: this variant (code, constants, canonical key, forced outputs); hb: code and constants only */
    int stage, code_len, ok; volatile int32_t state, cp_state;      /* state: 1 being made, 2 made (ok says how it went); cp_state: compute pipeline 0 none, 1 being made, 2 made */
    int gprim;                                     /* SMO, a geometry stage: the primitive class of the draws it serves (MxIn.gs_in_prim; part of hb) */
    uint32_t images_w; uint16_t img_fmt[8]; uint8_t img_type[8];      /* SMO, a compute stage's images (MxOut): written ones, declared format and type */
    uint32_t key[4], fo, in_attr, out_attr, id, cbufs, ssbos, ssbo_w, images, dep, tex_units; int uses_alpha, nsmp, cp_recorded, from_rec, fragonly, temp;      /* fragonly (session 9): handed over by a program without a vertex stage */
    VkPipeline cp; VkPipelineLayout cl; VkDescriptorSetLayout cdl[2];      /* compute stage: its pipeline */
    uint32_t local[3];
    VSmp smp[64];
    VkShaderModule mod; struct VStage *next, *next_h;
    VkPipeline lib, lib2; volatile int32_t lib_state, lib2_state;      /* session 9 (SMO_VK_GPL=2): the stage's pipeline library; lib2: a vertex stage with the empty fragment shader state */
    int warp;                                      /* SMO 0.1.2: MxOut.warp (1 lane number, 2 values exchanged between lanes) */
    uint64_t spv; int mod_users, mod_rel;          /* spv: name of the stage's SPIR-V file; the module is used by mod_users threads now and may be released (mod_rel) once its library or compute pipeline is made (stage_mod_get) */
} VStage;
#define MX_VK_VERSION 15u                        /* part of every hash: change it when mx_translate's Vulkan text or these records change */
typedef struct { uint32_t magic; int32_t stage, code_len; uint32_t key[4], fo; uint64_t spv, hb; uint32_t cbufs, ssbos, ssbo_w, images, dep, tex_units, in_attr, out_attr; int32_t uses_alpha, nsmp; VSmp smp[64]; int32_t warp; } StageRec;      /* warp: 0.1.2 (version 11) */
typedef struct { uint32_t magic, key[4], fo, dep, tex; uint64_t vh; } VarRec;      /* ..\cache\vk\stage\<stage>_<hb>.var: the variants of one code */
#define STAGEREC_MAGIC (0x52545356u + MX_VK_VERSION)
typedef struct { int stage, code_len, serial; const uint8_t *code, *cdata; uint32_t cdata_size, local[3], smem, lmem; int gprim; /* SMO: geometry stage, as VStage; a vertex stage: 1 when a geometry stage follows it (module_from_glsl_ex) */ } SSrc;
static plat_mutex g_sh_lock;
static plat_cond g_sh_cv, g_jq_cv;        /* g_sh_cv: something was finished; g_jq_cv: a job was queued */
/* ---- Session 12: the freeze watchdog's wait registry (nvn_vk_wd.c writes the report). Every wait of ours that has no
 * time-out, and the long ones, are entered here with the function and line that waits; the report names them. */
typedef struct { volatile int32_t tid; const char *fn; int line; int64_t since; } WdWait;
static WdWait g_wd_wait[64];
static volatile int64_t g_wd_beat;                  /* QueryPerformanceCounter of the last present (normal or progress bar) */
static volatile int32_t g_wd_where;                   /* the render thread's place in a present (1 barrier, 2 acquire, 4 present) */
static volatile int32_t g_pcsave_want;                /* see pcache_save_at */
static void pcache_save_at(int where, int marker);
void nvn_vk_pcache_save(const char *why);           /* the Android port: written when the game is left or goes to the background */
static volatile int64_t g_wd_try;                 /* present attempts (one that failed or was skipped counts here, not in g_wd_beat) */
static int wd_enter(const char *fn, int line) {
    plat_li t; ((t).QuadPart = plat_qpc());
    int32_t me = (int32_t)plat_tid();
    for (int i = 0; i < 64; i++) if (!g_wd_wait[i].tid && plat_atomic_cas(&g_wd_wait[i].tid, me, 0) == 0) { g_wd_wait[i].fn = fn; g_wd_wait[i].line = line; g_wd_wait[i].since = t.QuadPart; return i; }
    return -1;
}
static void wd_leave(int i) { if (i >= 0) g_wd_wait[i].tid = 0; }
#define WD_SLEEP(cv, lock, ms) do { int wd_i_ = wd_enter(__func__, __LINE__); plat_cond_wait(cv, lock, ms); wd_leave(wd_i_); } while (0)
static VkPipelineCache g_pcache;
static int64_t g_pw_stages, g_pw_pipes, g_pw_failed, g_pipe_miss;
static VStage *g_vstage[4096], *g_vh[4096];        /* by hb, by h */
static uint32_t g_vstage_ids;
static int (*g_glsl_to_spirv)(int, const char *, uint32_t **, size_t *, char *, size_t);
static void (*g_spirv_free)(uint32_t *);
enum { H_STAGE_DRAW, H_STAGE_WAIT, H_PIPE_DRAW, H_PIPE_WAIT, H_N };
static int64_t g_hold_n[H_N], g_hold_tk[H_N], g_hold_max;
static volatile int32_t g_pipe_refused;            /* Android port: pipelines the driver refused (their draws are left out) */
static int64_t g_w_progs, g_w_stages, g_w_pipes, g_pred_made, g_pred_used, g_set_held, g_set_held_tk;
static void hold_note(int what, int64_t ticks) { g_hold_n[what]++; g_hold_tk[what] += ticks; if (ticks > g_hold_max) g_hold_max = ticks; }
static int holdlog_on(void) { static int on = -1; if (on < 0) on = getenv("SMO_VK_HOLDLOG") && atoi(getenv("SMO_VK_HOLDLOG")); return on; }      /* session 7: a "nvn_vk_hold:" line for every stage / pipeline made at a draw */
static volatile int32_t g_in_fight;
/* Session 7: the last frame that had compute dispatches. g_in_fight is per frame and some frames of a fight have none (run
 * s7fn2, frame 2072: nvnProgramSetShaders held the main thread 45 ms for background work in the middle of the countdown):
 * "in a fight" for the purpose of NOT holding a caller = a fight frame within the last 600 frames. */
static volatile int64_t g_fight_last = -100000;
static int fight_recent(void) { return g_in_fight || nvn_front_frame_next() - g_fight_last < 600; }
static int64_t g_var_known;
static int64_t g_jq_queued, g_jq_done, g_bq_queued, g_bq_done;
static int hold_scan(void);                        /* Android port: SMO_VK_HOLD_SCAN (defined before prewarm_start) */
/* SMO_VK_HOLDLOG=1 only: when and by whom a stage's code was first handed to the workers (0 = nvnProgramSetShaders,
 * 1 = the container scan's background queue), so that a hold can say whether anyone knew the code before its draw. */
static struct { uint64_t hb; int32_t frame; int32_t origin; } g_ho[65536];
static void ho_note(uint64_t hb, int origin) {
    unsigned i = (unsigned)(hb * 0x9E3779B97F4A7C15ull >> 48);
    for (int n = 0; n < 16; n++, i = (i + 1) & 65535) { if (g_ho[i].hb == hb) return; if (!g_ho[i].hb) { g_ho[i].hb = hb; g_ho[i].frame = (int32_t)nvn_front_frame_next(); g_ho[i].origin = origin; return; } }
}
static const char *ho_text(uint64_t hb) {
    static char b[96];
    unsigned i = (unsigned)(hb * 0x9E3779B97F4A7C15ull >> 48);
    for (int n = 0; n < 16; n++, i = (i + 1) & 65535) if (g_ho[i].hb == hb) { snprintf(b, sizeof b, "code first handed over at frame %d by %s", g_ho[i].frame, g_ho[i].origin == 2 ? "the preparation" : g_ho[i].origin ? "the container scan" : "nvnProgramSetShaders"); return b; }
    return "code never handed over before this draw";
}
static uint64_t fnv(uint64_t h, const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ULL; return h; }
/* 0.2.7: for tables that live in memory only (pipelines, the descriptor set lists of a command buffer): 8 bytes a step where fnv
 * takes one (a pipeline key is about 200 bytes, hashed at every draw). Never for anything on disk: fnv names the cache files. */
static inline uint64_t hfast(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; b += 8, n -= 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ULL; h ^= h >> 29; }
    if (n) { uint64_t w = 0; memcpy(&w, b, n); h = (h ^ w) * 0x9E3779B97F4A7C15ULL; h ^= h >> 29; }
    return h ^ (h >> 32);
}
#define PK_HASH(kp) hfast(0xcbf29ce484222325ULL, (kp), sizeof *(kp))      /* the bucket of g_pipes */
/* Session 7: the cache folder. SMO_VK_CACHE=<folder> (tests: a first run on a cache of one's own, without touching the
 * shared ..\cache\vk); first called on the starting thread, before the workers exist. */
static const char *vkc_dir(void) {
    static char d[200];
    if (!d[0]) { const char *e = getenv("SMO_VK_CACHE"); snprintf(d, sizeof d, "%s", e && e[0] ? e : D.has_dcc ? "../cache/vk" : "../cache/vk_dz"); }      /* vk_dz: depth-remapped vertex stages (module_from_glsl) */
    return d;
}
static const char *vkc_file(const char *name) { static char p[4][260]; static int32_t i; char *b = p[plat_atomic_inc(&i) & 3]; snprintf(b, 260, "%s/%s", vkc_dir(), name); return b; }
static void compute_pipe_make(VStage *v);
static uint64_t g_spv_unused;
static int g_offline;                              /* --prepare-shaders: stages are translated and written to ..\cache\vk, no Vulkan device exists */
static PFN_vkCmdSetColorBlendEnableEXT vkCmdSetColorBlendEnableEXT;
static PFN_vkCmdSetColorBlendEquationEXT vkCmdSetColorBlendEquationEXT;
static PFN_vkCmdSetColorWriteMaskEXT vkCmdSetColorWriteMaskEXT;
static PFN_vkCmdSetPolygonModeEXT vkCmdSetPolygonModeEXT;
static PFN_vkCmdSetAlphaToCoverageEnableEXT vkCmdSetAlphaToCoverageEnableEXT;
static PFN_vkCmdSetDepthClampEnableEXT vkCmdSetDepthClampEnableEXT;
static PFN_vkCmdSetSampleMaskEXT vkCmdSetSampleMaskEXT;

/* ---------------------------------------------------------------- stages: machine code -> Vulkan GLSL -> SPIR-V -> module */
static int ssrc_of(SSrc *o, const Prog *p, int s) {
    const Stage *st = &p->st[s];
    memset(o, 0, sizeof *o);
    if (!st->code || st->code_len <= 0) return 0;
    o->stage = s; o->code = st->code; o->code_len = st->code_len; o->serial = p->serial;
    if (st->ctl[3] && st->ctl[4]) { o->cdata = st->code - (s == 5 ? 0 : 0x30) + st->ctl[4]; o->cdata_size = st->ctl[3]; }      /* a compute stage has no program header */
    memcpy(o->local, st->local, sizeof o->local); o->smem = st->smem_bytes; o->lmem = st->lmem_bytes;
    return 1;
}
static uint64_t ssrc_hb(const SSrc *o) {
    uint32_t ver = MX_VK_VERSION;
    uint64_t h = fnv(0xcbf29ce484222325ULL ^ (uint64_t)o->stage, o->code, (size_t)o->code_len);
    if (mx_subgroup_wide) h = fnv(h, &mx_subgroup_wide, sizeof mx_subgroup_wide);
    if (mx_guard) h = fnv(h, "guard1", 6);      /* 0.1.6: another translation; without these two the hash is the one it always was */
    if (mx_precise && (o->stage == 0 || o->stage == 2)) h = fnv(h, "strict2", 7);
    if (mx_opt_fs && (o->stage == 1 || o->stage == 5)) h = fnv(h, "optfs1", 6);
    if (mx_fast_minmax) h = fnv(h, "fmm1", 4);      /* 0.2.5 */
    if (mx_ubo && o->stage != 5) { h = fnv(h, "ubo1", 4); h = fnv(h, &mx_ubo_vec4, 4); }      /* 0.2.5: constant buffers as uniform buffers */
    if (o->stage == 5) { h = fnv(h, o->local, sizeof o->local); h = fnv(h, &o->smem, 4); h = fnv(h, &o->lmem, 4); if (mx_max_invocations != 1024) h = fnv(h, &mx_max_invocations, 4); }      /* 0.1.2: a GPU with smaller compute groups splits them otherwise */
    if (o->cdata) h = fnv(h ^ o->cdata_size, o->cdata, o->cdata_size);
    if (o->cdata && (mx_c1_inline >> o->stage & 1)) h = fnv(h, "c1i1", 4);      /* 0.2.7: c1 read as literals */
    if (o->stage == 2) h = fnv(h, &o->gprim, sizeof o->gprim);      /* SMO: a geometry stage is translated for the draw's primitive class */
    if (!D.has_dcc && (o->stage == 2 || (o->stage == 0 && o->gprim))) h = fnv(h, "dz-last", 7);      /* Android port: where the depth remap goes (module_from_glsl_ex); records made before it are not used */
    if (o->stage == 1 && RS_ON) h = fnv(h, "rs1", 3);      /* track O: the fragment stages of a run with an internal resolution scale are another translation (MxIn.screen_scale); at 1.0 the hash is the one it always was */
    return fnv(h, &ver, 4);
}
static VkShaderModule module_from_spv(uint64_t h) {              /* any thread; NULL when the file is not there */
    char path[128];
    VkShaderModule mod = NULL;
    snprintf(path, sizeof path, "%s/spv/%016llx.spv", vkc_dir(), (unsigned long long)h);
    FILE *fp = fopen(path, "rb");
    if (!fp) {                                     /* iOS 2026-12-05: moved aside by the clean-up (warm_clean_spv) while a stage of this run names it: taken back */
        char old[160]; snprintf(old, sizeof old, "%s/spv_old/%016llx.spv", vkc_dir(), (unsigned long long)h);
        if (rename(old, path) == 0) fp = fopen(path, "rb");
        if (!fp) return NULL;
    }
    if (g_offline) { fclose(fp); return (VkShaderModule)(uintptr_t)1; }      /* --prepare-shaders: no device; the file being there is all that is asked */
    fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
    uint32_t *words = n > 20 && n % 4 == 0 ? malloc((size_t)n) : NULL;
    if (words && fread(words, 1, (size_t)n, fp) == (size_t)n && words[0] == 0x07230203) {
        VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = (size_t)n; ci.pCode = words;
        if (vkCreateShaderModule(V.device, &ci, NULL, &mod) != VK_SUCCESS) mod = NULL;
    }
    free(words); fclose(fp);
    return mod;
}
static VkShaderModule module_from_glsl_(int stage, const char *glsl, const char *what, uint64_t *spv_hash, int *on_disk);
/* Android port: NVN's depth mode NEAR_IS_MINUS_W (clip z -w..w, what SMO uses) on a GPU without VK_EXT_depth_clip_control
 * (the emulator, many phones): every vertex stage ends with z = (z + w) / 2, the same mapping to Vulkan's 0..w that
 * negativeOneToOne makes. Without it the near half of the depth range is clipped away (SMO's full-screen copy into the
 * window texture sits at z = -w: the picture was black). The text changes, so the SPIR-V hash and its cache file differ
 * from a GPU that has the extension. Only the last stage before the rasterizer is remapped (2026-11-04): with a geometry
 * stage it is that one, at every EmitVertex, and the vertex stage before it is left as it is (gs_next), because a
 * geometry stage may make its positions from what the vertex stage wrote in gl_Position (a position in the world, say)
 * instead of passing them on; remapping both was right only for a stage that passes them on. */
static VkShaderModule module_from_glsl_ex(int stage, const char *glsl, const char *what, uint64_t *spv_hash, int *on_disk, int gs_next) {
    const char *m = (stage == 0 && !gs_next) || stage == 2 ? strstr(glsl, "\nvoid main() {") : NULL;
    if (D.has_dcc || !m) return module_from_glsl_(stage, glsl, what, spv_hash, on_disk);
    size_t n = strlen(glsl), at = (size_t)(m - glsl);
    char *t;
    if (stage == 0) {
        static const char tail[] = "\nvoid main() { mx_main_dz(); gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5; }\n";
        t = malloc(n + sizeof tail + 16);
        memcpy(t, glsl, at); memcpy(t + at, "\nvoid mx_main_dz() {", 20); strcpy(t + at + 20, m + 14); strcat(t, tail);
    } else {                                       /* the position as the vertex is emitted, and back to what the code wrote (the code may emit it again) */
        static const char fn[] = "\nvoid mx_emit_dz() { vec4 p = gl_Position; gl_Position.z = (p.z + p.w) * 0.5; EmitVertex(); gl_Position = p; }";
        int emits = 0;
        for (const char *q = m; (q = strstr(q, "EmitVertex();")) != NULL; q += 13) emits++;
        t = malloc(n + sizeof fn + (size_t)emits * 2 + 16);
        memcpy(t, glsl, at); memcpy(t + at, fn, sizeof fn - 1);
        char *o = t + at + sizeof fn - 1;
        for (const char *q = m, *e; ; q = e + 13) {
            e = strstr(q, "EmitVertex();");
            if (!e) { strcpy(o, q); break; }
            memcpy(o, q, (size_t)(e - q)); o += e - q;
            memcpy(o, "mx_emit_dz();", 13); o += 13;
        }
    }
    VkShaderModule mod = module_from_glsl_(stage, t, what, spv_hash, on_disk);
    free(t);
    return mod;
}
static VkShaderModule module_from_glsl(int stage, const char *glsl, const char *what, uint64_t *spv_hash, int *on_disk) {
    return module_from_glsl_ex(stage, glsl, what, spv_hash, on_disk, 0);
}
static VkShaderModule module_from_glsl_(int stage, const char *glsl, const char *what, uint64_t *spv_hash, int *on_disk) {      /* any thread; *on_disk (may be NULL): the SPIR-V file is there to be read again */
    {   /* SMO port, debug aid SMO_VK_GLSLDUMP=<folder>: every freshly translated stage as <what>.glsl (stages found in the
         * stage cache are not translated again: clear build/cache/vk/stage and spv to dump everything) */
        const char *dir = getenv("SMO_VK_GLSLDUMP");
        if (dir) {
            static int32_t n;
            char dp[300]; snprintf(dp, sizeof dp, "%s/%s.glsl", dir, what); for (char *q = dp + strlen(dir) + 1; *q; q++) if (*q == ' ' || *q == '#') *q = '_';
            FILE *f = fopen(dp, "wb");
            if (f) { fputs(glsl, f); fclose(f); }
            if (plat_atomic_inc(&n) <= 2) printf("nvn_vk: GLSL dump %s: %s\n", dp, f ? "written" : "NOT written");
        }
    }
    char path[128], log[2000];
    uint32_t *words = NULL;
    size_t count = 0;
    VkShaderModule mod = NULL;
    uint64_t h = fnv(0xcbf29ce484222325ULL ^ (uint64_t)stage ^ 0x5601, glsl, strlen(glsl));
    *spv_hash = h;
    if (on_disk) *on_disk = 0;
    if ((mod = module_from_spv(h)) != NULL) { plat_atomic_inc(&R.modules); if (on_disk) *on_disk = 1; return mod; }
    if (!g_glsl_to_spirv(stage, glsl, &words, &count, log, sizeof log)) { printf("nvn_vk: %s: glslang rejected the translated text: %s\n", what, log); fflush(stdout); return NULL; }
    snprintf(path, sizeof path, "%s/spv/%016llx.spv", vkc_dir(), (unsigned long long)h);
    FILE *fp = fopen(path, "wb");
    if (fp) { int ok = fwrite(words, 4, count, fp) == count; if (fclose(fp) == 0 && ok && on_disk) *on_disk = 1; }
    if (g_offline) { g_spirv_free(words); plat_atomic_inc(&R.modules); return (VkShaderModule)(uintptr_t)1; }
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = count * 4; ci.pCode = words;
    VKC(vkCreateShaderModule(V.device, &ci, NULL, &mod));
    g_spirv_free(words);
    plat_atomic_inc(&R.modules);
    return mod;
}
static int stage_rec_read(int s, uint64_t vh, StageRec *r) {
    char path[128];
    snprintf(path, sizeof path, "%s/stage/%d_%016llx.st", vkc_dir(), s, (unsigned long long)vh);
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    size_t got = fread(r, 1, sizeof *r, fp);
    fclose(fp);
    return got == sizeof *r && r->magic == STAGEREC_MAGIC && r->stage == s && r->nsmp >= 0 && r->nsmp <= 64;
}
/* A stage's module once its library (or compute pipeline) is made: the driver keeps a copy of each module's SPIR-V (58 KB
 * on average, 15,800 modules after the game hands its programs over at start: about 0.9 GB per game) although nothing
 * needs the module again unless a pipeline of another kind is made from the stage (a pair library, a whole pipeline, a
 * vertex stage drawn alone). So the module is destroyed when no thread uses it, and made again from the SPIR-V file of the
 * stage cache when it is needed: the same words, so the same pipelines. SMO_VK_MODREL=0 keeps every module (as before). */
static int64_t g_mod_released, g_mod_again, g_mod_destroy_tk;
/* 0.4.2: 2 BY DEFAULT (released as soon as the stage is made). Mode 1 only released a module once its library was made, and
 * phones without pipeline libraries (the S24's Qualcomm driver, Turnip, most others: "pipeline libraries in use: no") kept
 * every module: 16,082 on the S24 in Cascade, 24,853 on a tester's 7.5 GB Xiaomi. Measured on the S24 (Cascade, one run each):
 * total PSS 5.90 -> 4.64 GB (native heap 1.65 GB + 259 MB swapped -> 0.76 GB, graphics 1.80 -> 1.61 GB), 14,357 modules
 * released, 52 made again from their SPIR-V files, fps 59.9-60 both, hitches 5 -> 2, the pipelines made ahead at start
 * 3.0 -> 2.2 s. SMO_VK_MODREL=1: as before. */
static int modrel_on(void) { static int on = -1; if (on < 0) on = getenv("SMO_VK_MODREL") ? atoi(getenv("SMO_VK_MODREL")) : 2; return on; }      /* 2 (measurement): released as soon as the stage is made */
static VkShaderModule module_from_spv(uint64_t h);
static VkShaderModule stage_mod_get(VStage *v) {   /* any thread, no lock held; stage_mod_put when the module is no longer used */
    plat_mutex_lock(&g_sh_lock);
    v->mod_users++;
    if (!v->mod && v->spv) {
        v->mod = module_from_spv(v->spv);
        if (!v->mod) { plat_mutex_unlock(&g_sh_lock); vkd_fail("the SPIR-V file %016llx of a stage whose module was released cannot be read again (was the stage cache folder removed while the game ran?)", (unsigned long long)v->spv); }
        g_mod_again++;
    }
    VkShaderModule m = v->mod;
    plat_mutex_unlock(&g_sh_lock);
    return m;
}
static void stage_mod_put(VStage *v) {
    VkShaderModule m = NULL;
    plat_mutex_lock(&g_sh_lock);
    if (--v->mod_users == 0 && v->mod_rel && v->spv && !v->temp && !g_offline && modrel_on()) { m = v->mod; v->mod = NULL; if (m) g_mod_released++; }
    plat_mutex_unlock(&g_sh_lock);
    if (m) { int64_t t0 = tk(); vkDestroyShaderModule(V.device, m, NULL); plat_atomic_add(&g_mod_destroy_tk, tk() - t0); }
}
static void stage_mod_releasable(VStage *v) {      /* its library or compute pipeline is made: the module goes when its last user is done */
    if (v->temp || !v->spv) return;                /* spv 0: no SPIR-V file to make it again from, the module is kept */
    plat_mutex_lock(&g_sh_lock);
    v->mod_rel = 1;
    plat_mutex_unlock(&g_sh_lock);
}
static void vstage_from_rec(VStage *v, const StageRec *r, uint64_t vh, VkShaderModule mod) {
    v->h = vh; v->hb = r->hb; v->code_len = r->code_len; memcpy(v->key, r->key, 16); v->fo = r->fo; v->spv = r->spv;
    v->cbufs = r->cbufs; v->ssbos = r->ssbos; v->ssbo_w = r->ssbo_w; v->images = r->images; v->dep = r->dep; v->tex_units = r->tex_units; v->in_attr = r->in_attr; v->out_attr = r->out_attr;
    v->uses_alpha = r->uses_alpha; v->nsmp = r->nsmp; memcpy(v->smp, r->smp, sizeof v->smp); v->warp = r->warp;
    v->mod = mod; v->ok = 1;
}
static int key_fits(int s, const uint32_t *want, const uint32_t *have, uint32_t dep, uint32_t tex) {
    uint32_t da = s == 0 ? dep : 0;
    return !((want[0] ^ have[0]) & da) && !((want[1] ^ have[1]) & da) && !((want[2] ^ have[2]) & tex) && !((want[3] ^ have[3]) & tex);
}
/* g_sh_lock held. The variant of this code that serves `key` (compared under the variant's own masks: a stage that reads no
 * integer attribute and no integer texture has ONE variant whatever the draw's state is). *busy: a variant of the same code
 * still in the making, whose masks are not known yet. */
static VStage *vstage_find(uint64_t hb, int s, int code_len, const uint32_t *key, uint32_t fo, VStage **busy) {
    *busy = NULL;
    for (VStage *v = g_vstage[hb & 4095]; v; v = v->next) {
        if (v->hb != hb || v->stage != s || v->code_len != code_len || v->fo != fo) continue;
        if (v->state < 2) { if (!memcmp(v->key, key, 16)) return v; *busy = v; continue; }
        if (key_fits(s, key, v->key, v->dep, v->tex_units)) return v;
    }
    return NULL;
}
static VStage *vstage_new(uint64_t hb, int s, int code_len, const uint32_t *key, uint32_t fo) {      /* g_sh_lock held */
    VStage *v = calloc(1, sizeof *v);
    v->hb = hb; v->stage = s; v->code_len = code_len; memcpy(v->key, key, 16); v->fo = fo; v->id = ++g_vstage_ids; v->state = 1;
    v->next = g_vstage[hb & 4095]; g_vstage[hb & 4095] = v;
    return v;
}
/* 0.5.5, WHICH .var FILES EXIST: vstage_build and variants_known opened stage/<s>_<hb>.var for every stage, found or not; on
 * Android the cache is on the app's external storage (FUSE), where even an open that fails is a round trip through the
 * storage daemon, and a first start asks for tens of thousands of files that do not exist yet (noticed in another port's
 * logs of this runtime: ~92,000 opens). The names are listed once at start (var_index_load) and each file written is added
 * (var_index_add); a name not in the table is not opened. Lock-free (keys are 64-bit, 0 = empty), any thread.
 * SMO_VK_VARINDEX=0: open every time, as before. */
#define VARIDX_N (1u << 18)
static uint64_t *g_varidx;
static int g_varidx_on = -1;
static int64_t g_varidx_skips, g_varidx_files;
static uint64_t var_key(int s, uint64_t hb) { uint64_t k = (hb * 0x9E3779B97F4A7C15ULL) ^ ((uint64_t)(s + 1) << 56); return k ? k : 1; }
static void var_index_add(int s, uint64_t hb) {
    if (g_varidx_on != 1) return;
    uint64_t k = var_key(s, hb);
    for (unsigned i = (unsigned)(k >> 40) & (VARIDX_N - 1), n = 0; n < VARIDX_N; i = (i + 1) & (VARIDX_N - 1), n++) {
        uint64_t cur = __atomic_load_n(&g_varidx[i], __ATOMIC_ACQUIRE);
        if (cur == k) return;
        if (!cur) { uint64_t z = 0; if (__atomic_compare_exchange_n(&g_varidx[i], &z, k, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || z == k) return; }
    }
}
static int var_index_has(int s, uint64_t hb) {     /* 1: the file may exist (or the index is off), 0: it does not */
    if (g_varidx_on != 1) return 1;
    uint64_t k = var_key(s, hb);
    for (unsigned i = (unsigned)(k >> 40) & (VARIDX_N - 1), n = 0; n < VARIDX_N; i = (i + 1) & (VARIDX_N - 1), n++) {
        uint64_t cur = __atomic_load_n(&g_varidx[i], __ATOMIC_ACQUIRE);
        if (cur == k) return 1;
        if (!cur) { plat_atomic_inc(&g_varidx_skips); return 0; }
    }
    return 1;
}
static void var_index_load(void) {                 /* prewarm_start, before any worker */
    const char *e = getenv("SMO_VK_VARINDEX");
    g_varidx_on = e ? atoi(e) != 0 : 1;
    if (!g_varidx_on) { printf("nvn_vk: SMO_VK_VARINDEX=0: every .var file is opened to see whether it exists\n"); return; }
    g_varidx = calloc(VARIDX_N, sizeof *g_varidx);
    if (!g_varidx) { g_varidx_on = 0; return; }
    g_varidx_on = 1;
    plat_dir *d = plat_dir_open(vkc_file("stage"));
    const char *name;
    int is_dir;
    int64_t size;
    while (d && plat_dir_next(d, &name, &is_dir, &size)) {
        int s; unsigned long long hb;
        size_t len = strlen(name);
        if (is_dir || len < 6 || strcmp(name + len - 4, ".var") || sscanf(name, "%d_%llx.var", &s, &hb) != 2) continue;
        var_index_add(s, (uint64_t)hb); g_varidx_files++;
    }
    plat_dir_close(d);
    if (g_varidx_files > (int64_t)(VARIDX_N / 2)) { g_varidx_on = 0; printf("nvn_vk: %lld .var files: too many for the index, every one is opened as before\n", (long long)g_varidx_files); return; }
    printf("nvn_vk: .var files listed: %lld (a stage without one is not looked up on disk)\n", (long long)g_varidx_files);
}
/* Any thread, no lock: fills v (in the table, state 1) from its record on disk, else with the translator and glslang. */
static void vstage_build(VStage *v, const SSrc *src) {
    int s = v->stage, done = 0;
    v->gprim = src->gprim;
    char path[128];
    StageRec r;
    snprintf(path, sizeof path, "%s/stage/%d_%016llx.var", vkc_dir(), s, (unsigned long long)v->hb);
    FILE *fp = var_index_has(s, v->hb) ? fopen(path, "rb") : NULL;
    if (fp) {
        VarRec e;
        while (!done && fread(&e, 1, sizeof e, fp) == sizeof e) {
            VkShaderModule mod;
            if (e.magic != STAGEREC_MAGIC || e.fo != v->fo || !key_fits(s, v->key, e.key, e.dep, e.tex)) continue;
            if (stage_rec_read(s, e.vh, &r) && !r.images && (mod = module_from_spv(r.spv)) != NULL) { vstage_from_rec(v, &r, e.vh, mod); v->from_rec = 1; plat_atomic_inc(&R.modules); done = 1; }      /* SMO: not a stage with images (their formats and types are not in the record) */
        }
        fclose(fp);
    }
    if (!done) {
        MxIn in;
        MxOut out;
        char what[64];
        memset(&in, 0, sizeof in); memset(&out, 0, sizeof out);
        in.stage = s; in.code = src->code; in.code_len = src->code_len; in.cdata = src->cdata; in.cdata_size = src->cdata ? src->cdata_size : 0;
        in.int_attrs = v->key[0]; in.sint_attrs = v->key[1]; in.int_tex = v->key[2]; in.sint_tex = v->key[3]; in.force_out = v->fo; in.gs_in_prim = s == 2 ? src->gprim : 0;
        in.target = 1; in.binding_base = 40u * (unsigned)s; in.ssbo_base = 40u * (unsigned)s + 20; in.tex_base = 40u * (unsigned)s; in.image_base = 40u * (unsigned)s + 32; in.wmask_binding = 40u * (unsigned)s + 38;
        if (s == 5) {                              /* compute has a layout of its own (design, section 4): the bindings of stage 0 */
            in.binding_base = 0; in.ssbo_base = 20; in.tex_base = 0; in.image_base = 32; in.wmask_binding = 38; in.track_writes = 1;
            memcpy(in.local_size, src->local, sizeof in.local_size); in.smem_bytes = src->smem; in.lmem_bytes = src->lmem;
        }
        snprintf(what, sizeof what, "program #%d %s stage", src->serial, s == 5 ? "compute" : s == 2 ? "geometry" : s ? "fragment" : "vertex");
        if (getenv("SMO_VK_GLSLDUMP")) { size_t l = strlen(what); snprintf(what + l, sizeof what - l, " %016llx", (unsigned long long)fnv(0xcbf29ce484222325ULL, src->code, (size_t)src->code_len)); }      /* 0.5.6: the code hash of nvn_vk_watch / nvn_vk_hash in the dump's name */
        if (s == 1 && RS_ON) in.screen_scale = 1;
        {   /* SMO debug aid: SMO_VK_DUMP_SERIAL=<n> writes the machine code of program n's stages (vk_prog_<n>_<stage>.bin in SMO_SHADERDUMP or the run folder) */
            static int want = -2; if (want == -2) want = getenv("SMO_VK_DUMP_SERIAL") ? atoi(getenv("SMO_VK_DUMP_SERIAL")) : -1;
            static long minb = -2; if (minb == -2) minb = getenv("SMO_VK_DUMP_MINBYTES") ? atol(getenv("SMO_VK_DUMP_MINBYTES")) : -1;
            if ((want >= 0 && src->serial == want) || (minb >= 0 && src->code_len >= minb)) { const char *dir = getenv("SMO_SHADERDUMP"); char path[300]; snprintf(path, sizeof path, "%s%svk_prog_%05d_%d.bin", dir ? dir : "", dir ? "/" : "", src->serial, s); FILE *f = fopen(path, "wb"); if (f) { fwrite(src->code, 1, (size_t)src->code_len, f); fclose(f); } }
        }
        if (!mx_translate(&in, &out)) {
            printf("nvn_vk: %s: machine code not translated: %s\n", what, out.why); fflush(stdout);
            {   /* SMO debug aid: SMO_SHADERDUMP=<dir> also writes the machine code of a stage the translator refuses (as the OpenGL path's b*.bin) */
                const char *dir = getenv("SMO_SHADERDUMP");
                if (dir) { char path[300]; snprintf(path, sizeof path, "%s/vk_fail_%05d_%d.bin", dir, src->serial, s); FILE *f = fopen(path, "wb"); if (f) { fwrite(src->code, 1, (size_t)src->code_len, f); fclose(f); } }
            }
        }
        else {
            uint64_t spv_hash = 0;
            if (in.screen_scale) { plat_atomic_inc(&g_rs_stages); if (strstr(out.glsl, "mx_fcs)")) plat_atomic_inc(&g_rs_fcs); if (strstr(out.glsl, "mx_tf(")) plat_atomic_inc(&g_rs_tf); }
            int on_disk;
            v->mod = module_from_glsl_ex(s, out.glsl, what, &spv_hash, &on_disk, s == 0 && src->gprim);
            v->spv = on_disk ? spv_hash : 0;       /* no SPIR-V file: the module is kept (stage_mod_releasable) */
            v->cbufs = out.cbufs; v->ssbos = out.ssbos; v->ssbo_w = out.ssbo_written; v->images = out.images; v->in_attr = out.in_attr; v->out_attr = out.out_attr;
            v->images_w = out.images_written; memcpy(v->img_fmt, out.image_gl_format, sizeof v->img_fmt); memcpy(v->img_type, out.image_type, sizeof v->img_type);
            v->dep = s == 0 ? out.int_dep : 0; v->tex_units = out.tex_units; v->uses_alpha = out.uses_alpha; v->nsmp = out.nsmp; v->warp = out.warp;
            for (int i = 0; i < out.nsmp && i < 64; i++) {
                const char *ty = out.smp[i].type;
                int arr = strstr(ty, "Array") != NULL, dim = strstr(ty, "Cube") ? (arr ? DIM_CUBEA : DIM_CUBE) : strstr(ty, "3D") ? DIM_3D : strstr(ty, "1D") ? (arr ? DIM_1DA : DIM_1D) : (arr ? DIM_2DA : DIM_2D);
                if (strstr(ty, "MS") || strstr(ty, "Rect") || strstr(ty, "Buffer")) { static char msg[96]; snprintf(msg, sizeof msg, "a shader sampler of type %s", ty); nvn_vk_missing(msg); }
                v->smp[i].unit = out.smp[i].unit; v->smp[i].dim = (uint8_t)dim; v->smp[i].shadow = out.smp[i].shadow; v->smp[i].binding = out.smp[i].binding;
            }
            free(out.glsl);
            v->ok = v->mod != NULL;
            if (v->ok) {                           /* the canonical key: only the bits the code looks at */
                VarRec e;
                v->key[0] &= v->dep; v->key[1] &= v->dep; v->key[2] &= v->tex_units; v->key[3] &= v->tex_units;
                v->h = fnv(fnv(v->hb, v->key, 16), &v->fo, 4);
                if (v->images) goto no_record;     /* SMO: a stage with images has no record (its images' formats and types are not in it; see above) */
                memset(&r, 0, sizeof r);
                r.magic = STAGEREC_MAGIC; r.stage = s; r.code_len = v->code_len; memcpy(r.key, v->key, 16); r.fo = v->fo; r.spv = spv_hash; r.hb = v->hb;
                r.cbufs = v->cbufs; r.ssbos = v->ssbos; r.ssbo_w = v->ssbo_w; r.images = v->images; r.dep = v->dep; r.tex_units = v->tex_units; r.in_attr = v->in_attr; r.out_attr = v->out_attr;
                r.uses_alpha = v->uses_alpha; r.nsmp = v->nsmp; memcpy(r.smp, v->smp, sizeof r.smp); r.warp = v->warp;
                snprintf(path, sizeof path, "%s/stage/%d_%016llx.st", vkc_dir(), s, (unsigned long long)v->h);
                if ((fp = fopen(path, "wb")) != NULL) { fwrite(&r, 1, sizeof r, fp); fclose(fp); }
                memset(&e, 0, sizeof e);
                e.magic = STAGEREC_MAGIC; memcpy(e.key, v->key, 16); e.fo = v->fo; e.dep = v->dep; e.tex = v->tex_units; e.vh = v->h;
                snprintf(path, sizeof path, "%s/stage/%d_%016llx.var", vkc_dir(), s, (unsigned long long)v->hb);
                if ((fp = fopen(path, "ab")) != NULL) { fwrite(&e, 1, sizeof e, fp); fclose(fp); var_index_add(s, v->hb); }
            no_record:;
            }
        }
    }
    if (v->ok && v->mod && modrel_on() == 2) { stage_mod_get(v); stage_mod_releasable(v); stage_mod_put(v); }
    plat_mutex_lock(&g_sh_lock);
    if (v->ok && !v->temp) { v->next_h = g_vh[v->h & 4095]; g_vh[v->h & 4095] = v; }      /* temp (session 10): a stage of the preparation that is in no table */
    v->state = 2;
    plat_cond_broadcast(&g_sh_cv);
    plat_mutex_unlock(&g_sh_lock);
}
/* Any thread: the variant of this code for (key, fo). *how: 0 it was there, 1 made by this call, 2 waited for the thread
 * that was making it. */
static void workers_boost(void);
static VStage *stage_ensure(const SSrc *src, uint64_t hb, const uint32_t *key, uint32_t fo, int *how) {
    VStage *v, *busy;
    *how = 0;
    plat_mutex_lock(&g_sh_lock);
    for (;;) {
        v = vstage_find(hb, src->stage, src->code_len, key, fo, &busy);
        if (v && v->state == 2) break;
        if (!v) v = busy;
        if (v) { if (!*how) { *how = 2; workers_boost(); } while (v->state < 2) WD_SLEEP(&g_sh_cv, &g_sh_lock, PLAT_INFINITE); continue; }
        v = vstage_new(hb, src->stage, src->code_len, key, fo);
        plat_mutex_unlock(&g_sh_lock);
        vstage_build(v, src);
        *how = 1;
        plat_mutex_lock(&g_sh_lock);
    }
    plat_mutex_unlock(&g_sh_lock);
    return v;
}
/* Render thread, at a draw or dispatch. */
/* ---- Session 9: shader_wait = skip (graphics.ini; SMO_VK_NOHOLD=1 / =0 wins). What emulators call asynchronous shader
 * compilation: near a fight (fight_recent) a draw whose stage or pipeline is not ready is NOT waited for: the draw is left
 * out, a worker makes what was missing, and the draw appears in a later frame. Every draw left out is counted
 * ("nvn_vk_skip:" lines, "nvn_vk_skipf:" per frame, total at exit). Compute stages (skinning) are never skipped. Off by
 * default: the picture is wrong for the frames in which something is left out. */
static int skip_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("SMO_VK_NOHOLD"); on = e ? atoi(e) != 0 : gfx_options()->shader_skip; } return on; }
static int fight_recent(void);
#ifdef SMO_IOS
/* iOS port: MoltenVK turns a pipeline into Metal code and has Metal compile it when it is created, on the thread that creates
 * it: a new pipeline at a draw held the render thread from tens of milliseconds up to 20 s for a scene's batch (an iPhone's
 * first stage: MVKMetalCompiler::compile on the render thread). So skip is active in every scene there, not only near a
 * fight; a loading screen still waits (nothing moves on it, and what it waits for is ready afterwards). */
double nvn_front_loading_screen_s(void);
static int skip_active(void) { return skip_on() && (fight_recent() || nvn_front_loading_screen_s() <= 0); }
#else
static int skip_active(void) { return skip_on() && fight_recent(); }
#endif
static int64_t g_skip_n, g_skip_frames, g_skip_fr_n, g_skip_stage, g_skip_pipe;
static int g_skip_flag;                            /* set by vstage_get when it returned NULL because the stage is being made */
static void skip_queue_stage(const SSrc *src, const uint32_t *key, uint32_t fo);
static void skip_note(int what, uint64_t vh, uint64_t fh) {
    g_skip_n++; g_skip_fr_n++; if (what) g_skip_pipe++; else g_skip_stage++;
    { static int nl; if (nl++ < 600) printf("nvn_vk_skip: frame %lld: a draw left out, its %s was not ready: vertex code %016llx, fragment code %016llx\n", (long long)nvn_front_frame_next(), what ? "pipeline (stage library or link)" : "stage", (unsigned long long)vh, (unsigned long long)fh); }
}
static VStage *vstage_get(Prog *p, int s, const uint32_t *key, uint32_t fo, int gprim) {      /* gprim: a geometry stage's primitive class (0 for the others) */
    Stage *st = &p->st[s];
    VStage *v = st->vk;
    SSrc src;
    int how;
    if (!st->code) return NULL;
    if (v && v->state == 2 && v->fo == fo && v->gprim == gprim && key_fits(s, key, v->key, v->dep, v->tex_units)) return v->ok ? v : NULL;
    if (!ssrc_of(&src, p, s)) return NULL;
    src.gprim = gprim;
    if (s != 5 && skip_active()) {                 /* shader_wait = skip: only what is ready */
        VStage *busy = NULL;
        uint64_t hb = ssrc_hb(&src);
        plat_mutex_lock(&g_sh_lock);
        v = vstage_find(hb, src.stage, src.code_len, key, fo, &busy);
        int ready = v && v->state == 2;
        plat_mutex_unlock(&g_sh_lock);
        if (!ready) { if (!v && !busy) skip_queue_stage(&src, key, fo); g_skip_flag = 1; skip_note(0, s ? 0 : hb, s ? hb : 0); return NULL; }
    }
    int64_t t0 = tk();
    v = stage_ensure(&src, ssrc_hb(&src), key, fo, &how);
    if (how) { int64_t dt = tk() - t0; hold_note(how == 1 ? H_STAGE_DRAW : H_STAGE_WAIT, dt); g_tm[6] += dt;
        if (holdlog_on()) { plat_li fq; ((fq).QuadPart = plat_qpf());
            printf("nvn_vk_hold: frame %lld (%s): %s STAGE %s, %.2f ms: program #%d, code %016llx, key asked %x %x %x %x (kept %x %x %x %x), forced outputs %x; %s\n", (long long)nvn_front_frame_next(), g_in_fight ? "fight" : "no fight",
                   s == 5 ? "compute" : s == 2 ? "geometry" : s ? "fragment" : "vertex", how == 1 ? "made at the draw" : "waited for (a worker was making it)", (double)dt * 1000.0 / (double)fq.QuadPart, p->serial, (unsigned long long)v->hb,
                   key[0], key[1], key[2], key[3], v->key[0], v->key[1], v->key[2], v->key[3], fo, v->from_rec ? "from its record on disk" : "translated now (no record)");
            plat_mutex_lock(&g_sh_lock);
            printf("nvn_vk_hold:     %s; jobs waiting now: %lld foreground, %lld background (container scan)\n", ho_text(v->hb), (long long)(g_jq_queued - g_jq_done), (long long)(g_bq_queued - g_bq_done));
            plat_mutex_unlock(&g_sh_lock); } }
    st->vk = v; memcpy(v->local, st->local, sizeof v->local);
    return v->ok ? v : NULL;
}

/* ---------------------------------------------------------------- pipelines */
/* Android port: on a GPU without VK_EXT_vertex_input_dynamic_state (D.has_vids 0: most phone GPUs, the emulator) the vertex
 * layout is part of the key (v*: zero otherwise): per binding the rate (0 per vertex, else per instance with that divisor),
 * per attribute (location = index) its binding, VkFormat and offset. The strides stay dynamic state (Vulkan 1.3
 * VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE), so a mesh with another stride does not make another pipeline. */
typedef struct { uint32_t vs, fs, chanmask, sample_mask; int32_t cfmt[8], dfmt; uint8_t topo_class, ncolor, samples, poly, a2c, dclamp, logic, sshade, blend_on, pad[3]; uint8_t blend[8][8];
                 uint8_t vnb, vna, vrate[17], vpad; uint8_t vbind[16], vfmt[16]; uint16_t voff[16]; } PKey;
typedef struct Pipe { PKey k; VkPipeline p, p_fast; /* p_fast: the pipeline linked at once, after the optimised one took its place */ VkPipelineLayout layout; VkDescriptorSetLayout dl[2]; int nb[2], push0, dyn0 /* buffers of set 0 at dynamic offsets (dyn0_pick) */, dl0_shared /* 1: dl[0], 2: dl[1] from dl0_get */; uint64_t dynm[2] /* which of set 0's writes are dynamic */; VStage *vs, *fs, *gs /* SMO: see gs_pipe_get */; volatile int32_t state; uint8_t recorded, predicted, used, libbed, lib_how, dt_tried[2], warm /* iOS: made for Metal's cache only (warm_main) */; VkDescriptorUpdateTemplate dt[2] /* 0.2.7: set 0 and set 1 written by template (draw_prepare) */; struct Pipe *next; } Pipe;      /* libbed: linked from libraries (layout and set layouts belong to the pair library); lib_how: 0 the pair library was there, 1 compiled by this build, 2 waited for */      /* state: 0 queued for a worker, 1 being made, 2 made */
static Pipe *g_pipes[1024];
static VkShaderModule g_gs_dbg_fs;                 /* SMO_VK_GS_DEBUG=3 (gs_pipe_get): the fragment stage of draws with a geometry stage */
/* SMO debug aid SMO_VK_GS_DEBUG=<mode> for the draws with a geometry stage (the lightning): 1 measures them (nvn_vk_draw.c
 * gsq_begin, gs_dbg_read: "nvn_vk_gs:" lines), 2 leaves them out (to compare pictures), 3 draws them in bright magenta (HDR
 * 200) without the depth test, and measures them as 1 does. */
static int gs_dbg_mode(void) { static int m = -1; if (m < 0) m = getenv("SMO_VK_GS_DEBUG") ? atoi(getenv("SMO_VK_GS_DEBUG")) : 0; return m; }
static void pkey_targets(PKey *k);
static int pkey_targets_of(PKey *k, int ncol, const TargetRef *col, const TargetRef *depth);
static VkBlendFactor blend_factor(unsigned f) {
    static const uint8_t m[9] = {VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
                                 VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE};
    if (f >= 3 && f <= 0xB) return (VkBlendFactor)m[f - 3];
    switch (f) { case 1: return VK_BLEND_FACTOR_ZERO; case 2: return VK_BLEND_FACTOR_ONE; case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR; case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR; case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
                 case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA; case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR; case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR; case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
                 case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; }
    return VK_BLEND_FACTOR_ONE;
}
static VkBlendOp blend_op(unsigned e) { static const uint8_t m[6] = {VK_BLEND_OP_ADD, VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX}; return (VkBlendOp)m[e < 6 ? e : 1]; }
static void layout_bindings(VStage *v, int s, VkDescriptorSetLayoutBinding *b0, int *n0, VkDescriptorSetLayoutBinding *b1, int *n1) {
    VkFlags sf = s == 2 ? VK_SHADER_STAGE_GEOMETRY_BIT : s ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
    for (unsigned n = 0; n < 18; n++) if (v->cbufs >> n & 1) { VkDescriptorSetLayoutBinding b = {40u * (unsigned)s + n, CB_DT, 1, sf, NULL}; b0[(*n0)++] = b; }      /* 0.2.5: from 0 (c0: the zero buffer) */
    for (unsigned k = 0; k < 16; k++) if (v->ssbos >> k & 1) { VkDescriptorSetLayoutBinding b = {40u * (unsigned)s + 20 + k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, sf, NULL}; b0[(*n0)++] = b; }
    for (int i = 0; i < v->nsmp; i++) { VkDescriptorSetLayoutBinding b = {v->smp[i].binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, sf, NULL}; b1[(*n1)++] = b; }
}
/* Android port: on a device without push descriptors (Mali-G615's driver, the emulator) set 0 used to be allocated and
 * written at every draw (on the emulator vkAllocateDescriptorSets was 44% of the render thread). Now up to D.dyn0 of its
 * buffers are dynamic: the draw passes their offsets, and a set is reused for every draw with the same layout, buffers and
 * ranges (draw_prepare). All of them when the device allows that many, else the uniform slots and storage buffers first
 * (binding % 40 >= 3), then c1 and c2. m: which of the n bindings (in order, = the draw's writes) are dynamic. */
static int dyn0_pick(VkDescriptorSetLayoutBinding *b, int n, uint64_t *m) {
    int nd = 0, ns = 0, nu = 0;                    /* 0.2.5: uniform (constant buffers, mx_ubo) and storage buffers each have their budget; 64 in all (the draw's offsets) */
    m[0] = m[1] = 0;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n && i < 128 && nd < 64; i++) {
            if ((m[i >> 6] >> (i & 63) & 1) || !(pass || b[i].binding % 40 >= 3)) continue;
            int u = b[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            if (u ? nu >= D.dyn0u : ns >= D.dyn0) continue;
            b[i].descriptorType = u ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
            m[i >> 6] |= 1ull << (i & 63); nd++; if (u) nu++; else ns++;
        }
    return nd;
}
/* Pipelines with the same set 0 bindings (without push descriptors), or the same set 1 bindings (every device), share
 * one layout (made once), so the draws of different pipelines can share sets (draw_prepare). Any thread. */
static plat_mutex g_dl0_lock;
static struct Dl0 { VkDescriptorSetLayout dl; int n; VkDescriptorSetLayoutBinding *b; struct Dl0 *next; } *g_dl0[512];
static int64_t g_dl0_made;
static VkDescriptorSetLayout dl0_get(const VkDescriptorSetLayoutCreateInfo *li) {
    uint64_t h = fnv(0xcbf29ce484222325ULL, li->pBindings, sizeof li->pBindings[0] * li->bindingCount);
    struct Dl0 *e;
    plat_mutex_lock(&g_dl0_lock);
    for (e = g_dl0[h & 511]; e; e = e->next) if (e->n == (int)li->bindingCount && !memcmp(e->b, li->pBindings, sizeof e->b[0] * (size_t)e->n)) break;
    if (!e) {
        e = calloc(1, sizeof *e);
        e->n = (int)li->bindingCount; e->b = malloc(sizeof e->b[0] * (size_t)(e->n ? e->n : 1)); memcpy(e->b, li->pBindings, sizeof e->b[0] * (size_t)e->n);
        VKC(vkCreateDescriptorSetLayout(V.device, li, NULL, &e->dl));
        e->next = g_dl0[h & 511]; g_dl0[h & 511] = e; g_dl0_made++;
    }
    plat_mutex_unlock(&g_dl0_lock);
    return e->dl;
}
static Pipe *pipe_find(const PKey *k, uint64_t h) { for (Pipe *p = g_pipes[h & 1023]; p; p = p->next) if (!memcmp(&p->k, k, sizeof *k)) return p; return NULL; }      /* g_sh_lock held */
static Pipe *pipe_new(const PKey *k, VStage *vs, VStage *fs, uint64_t h, int state) {                                                                                 /* g_sh_lock held */
    Pipe *p = calloc(1, sizeof *p);
    p->k = *k; p->vs = vs; p->fs = fs; p->state = state;
    p->next = g_pipes[h & 1023]; g_pipes[h & 1023] = p;
    return p;
}
/* ---- Session 9: graphics pipeline libraries (VK_EXT_graphics_pipeline_library; D.has_gpl, SMO_VK_GPL=1).
 * What a first run did not know at loading is (a) the pass formats a stage pair will be drawn with and (b) the topology
 * class: everything else of the key is dynamic state since session 4. With libraries the expensive part, the two shader
 * stages, is compiled WITHOUT those: one "pair library" per (vertex stage, fragment stage, samples, sample shading) holds
 * the pre-rasterization and the fragment shader state; it is made by the workers when the game hands the program over
 * (job_prog). The formats live in a "fragment output" library per pass signature and the topology class in a "vertex input"
 * library (three of them): both hold no shader and are made in microseconds. A draw LINKS the three (no compilation).
 * Not covered: a pair nobody announced (a fragment stage bound with the vertex stage of another program): its pair
 * library is compiled at the draw as the whole pipeline was before (counted: "pair library compiled at a draw"). */
typedef struct PairLib { VStage *vs, *fs; uint8_t samples, sshade; volatile int32_t state; VkPipeline lib; VkPipelineLayout layout; VkDescriptorSetLayout dl[2]; int nb[2], push0; struct PairLib *next; } PairLib;
static PairLib *g_plib[1024];
static plat_mutex g_gpl_lock;
static volatile int32_t g_in_fight;
static struct { PKey k; VkPipeline lib; } g_olib[1024];
static int g_nolib;
static VkPipeline g_vilib[3];
static int64_t g_gpl_made, g_gpl_made_tk, g_gpl_draw, g_gpl_draw_tk, g_gpl_draw_max, g_gpl_wait, g_gpl_wait_tk, g_gpl_link, g_gpl_link_tk, g_gpl_link_max, g_gpl_dlink, g_gpl_dlink_tk, g_gpl_dlink_max, g_gpl_dlink_fight;
static uint32_t g_render_tid;
static uint32_t pipe_dyn_list(VkDynamicState *dyn) {
    static const VkDynamicState base[20] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
        VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
    uint32_t ndyn = D.has_vids ? 20 : 19;          /* the libraries need dynamic vertex input (D.has_gpl implies it) */
    memcpy(dyn, base, sizeof base);
    if (D.has_eds3) {
        dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_SAMPLE_MASK_EXT;
        if (D.f2.features.depthClamp) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT;
    }
    return ndyn;
}
static void gpl_ms(VkPipelineMultisampleStateCreateInfo *ms, VkSampleMask *smask, int samples, int sshade) {      /* the same in the pair library and in the fragment output library */
    memset(ms, 0, sizeof *ms);
    ms->sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    *smask = 0xffffffffu;
    ms->rasterizationSamples = (VkSampleCountFlagBits)(samples ? samples : 1); ms->pSampleMask = smask;
    if (sshade == 1 && D.f2.features.sampleRateShading) { ms->sampleShadingEnable = VK_TRUE; ms->minSampleShading = 1.0f; }
}
/* Any thread, no lock held: the pair library; *how: 0 it was there, 1 compiled by this call, 2 waited for the thread compiling it. */
static PairLib *pairlib_ensure(VStage *vs, VStage *fs, int samples, int sshade, int *how) {
    unsigned h = (vs->id * 2654435761u ^ (fs ? fs->id * 40503u : 0) ^ (unsigned)(samples * 131 + sshade)) & 1023;
    PairLib *l;
    int mine = 0;
    int64_t t0 = tk();
    *how = 0;
    plat_mutex_lock(&g_sh_lock);
    for (l = g_plib[h]; l; l = l->next) if (l->vs == vs && l->fs == fs && l->samples == samples && l->sshade == sshade) break;
    if (!l) { l = calloc(1, sizeof *l); l->vs = vs; l->fs = fs; l->samples = (uint8_t)samples; l->sshade = (uint8_t)sshade; l->state = 1; l->next = g_plib[h]; g_plib[h] = l; mine = 1; }
    else if (l->state == 1) { *how = 2; while (l->state < 2) WD_SLEEP(&g_sh_cv, &g_sh_lock, PLAT_INFINITE); }
    plat_mutex_unlock(&g_sh_lock);
    if (!mine) { if (*how == 2) { plat_atomic_inc(&g_gpl_wait); plat_atomic_add(&g_gpl_wait_tk, tk() - t0); } return l; }
    *how = 1;
    VkDescriptorSetLayoutBinding b0[80], b1[140];
    layout_bindings(vs, 0, b0, &l->nb[0], b1, &l->nb[1]);
    if (fs) layout_bindings(fs, 1, b0, &l->nb[0], b1, &l->nb[1]);
    for (int i = 0; i < 2; i++) {
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = (uint32_t)l->nb[i]; li.pBindings = i ? b1 : b0;
        if (i == 0 && D.has_push && l->nb[0] <= 32) { li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR; l->push0 = 1; }
        VKC(vkCreateDescriptorSetLayout(V.device, &li, NULL, &l->dl[i]));
    }
    VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 2; pl.pSetLayouts = l->dl; pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pc;
    VKC(vkCreatePipelineLayout(V.device, &pl, NULL, &l->layout));
    VkPipelineShaderStageCreateInfo st[2];
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = stage_mod_get(vs); st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs ? stage_mod_get(fs) : NULL; st[1].pName = "main";
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1; vp.pNext = vk_vp_next();
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT};
    pv.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f;
    if (D.has_pv) rs.pNext = &pv;
    VkPipelineMultisampleStateCreateInfo ms; VkSampleMask smask;
    gpl_ms(&ms, &smask, samples, sshade);
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.maxDepthBounds = 1.0f;
    VkDynamicState dyn[32];
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = pipe_dyn_list(dyn); dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineLibraryCreateInfoEXT gl = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    gl.pNext = &ri; gl.flags = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.pNext = &gl; gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT; gi.stageCount = fs ? 2 : 1; gi.pStages = st; gi.pViewportState = &vp; gi.pRasterizationState = &rs; gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds; gi.pDynamicState = &dy; gi.layout = l->layout;
    VkResult r = vkCreateGraphicsPipelines(V.device, g_pcache, 1, &gi, NULL, &l->lib);
    stage_mod_put(vs); if (fs) stage_mod_put(fs);
    if (r != VK_SUCCESS) vkd_fail("vkCreateGraphicsPipelines, pair library (vertex stage %u, fragment stage %u): %s", vs->id, fs ? fs->id : 0, vk_result_name(r));
    int64_t dt = tk() - t0;
    plat_mutex_lock(&g_sh_lock);
    l->state = 2;
    plat_cond_broadcast(&g_sh_cv);
    plat_mutex_unlock(&g_sh_lock);
    if (plat_tid() == g_render_tid) {    /* compiled at a draw: the hold the libraries are there to remove */
        g_gpl_draw++; g_gpl_draw_tk += dt; if (dt > g_gpl_draw_max) g_gpl_draw_max = dt;
        if (holdlog_on()) { plat_li fq; ((fq).QuadPart = plat_qpf()); printf("nvn_vk_hold: frame %lld (%s): PAIR LIBRARY compiled at the draw, %.2f ms: vertex code %016llx (forced outputs %x), fragment code %016llx (%s)\n", (long long)nvn_front_frame_next(), g_in_fight ? "fight" : "no fight",
                                   (double)dt * 1000.0 / (double)fq.QuadPart, (unsigned long long)vs->hb, vs->fo, (unsigned long long)(fs ? fs->hb : 0), fs && fs->fragonly ? "a fragment stage of a program without a vertex stage" : "a program with both stages, or a pair the look-ahead met"); }
    } else { plat_atomic_inc(&g_gpl_made); plat_atomic_add(&g_gpl_made_tk, dt); }
    return l;
}
static VkPipeline gpl_vilib(int topo_class) {
    plat_mutex_lock(&g_gpl_lock);
    if (!g_vilib[topo_class]) {
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = topo_class == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : topo_class == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkDynamicState dyn[32];
        VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = pipe_dyn_list(dyn); dy.pDynamicStates = dyn;
        VkGraphicsPipelineLibraryCreateInfoEXT gl = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
        gl.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &gl; gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT; gi.pInputAssemblyState = &ia; gi.pDynamicState = &dy;
        VKC(vkCreateGraphicsPipelines(V.device, NULL, 1, &gi, NULL, &g_vilib[topo_class]));
    }
    VkPipeline p = g_vilib[topo_class];
    plat_mutex_unlock(&g_gpl_lock);
    return p;
}
static VkPipeline gpl_olib(const PKey *k0) {
    PKey k = *k0;
    k.vs = k.fs = 0; k.topo_class = 0;
    /* Android port: what is dynamic state on this driver is not part of a signature. Keys from pipes.bin written under
     * another driver (Qualcomm's: no extended dynamic state 3, the blend state in the key) otherwise made more than 128
     * signatures with Turnip on a Galaxy S24 Ultra; the vertex layout (PKey v*) is never part of one. */
    if (D.has_eds3) { k.chanmask = 0; k.sample_mask = 0; k.poly = 0; k.a2c = 0; k.dclamp = 0; k.blend_on = 0; memset(k.blend, 0, sizeof k.blend); }
    k.vnb = k.vna = 0; memset(k.vrate, 0, sizeof k.vrate); memset(k.vbind, 0, sizeof k.vbind); memset(k.vfmt, 0, sizeof k.vfmt); memset(k.voff, 0, sizeof k.voff);
    plat_mutex_lock(&g_gpl_lock);
    int i;
    for (i = 0; i < g_nolib; i++) if (!memcmp(&g_olib[i].k, &k, sizeof k)) break;
    if (i == g_nolib) {
        if (g_nolib == 1024) vkd_fail("more than 1024 pass signatures (fragment output libraries)");
        VkPipelineMultisampleStateCreateInfo ms; VkSampleMask smask;
        gpl_ms(&ms, &smask, k.samples, k.sshade);
        VkPipelineColorBlendAttachmentState ba[8];
        memset(ba, 0, sizeof ba);
        for (int c = 0; c < k.ncolor; c++) { ba[c].colorWriteMask = 15; ba[c].srcColorBlendFactor = ba[c].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; ba[c].dstColorBlendFactor = ba[c].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE; }      /* dynamic (extended dynamic state 3) */
        VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = k.ncolor; cb.pAttachments = ba;
        if (k.logic != 3 && D.f2.features.logicOp) { cb.logicOpEnable = VK_TRUE; cb.logicOp = (VkLogicOp)(k.logic & 15); }
        VkDynamicState dyn[32];
        VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = pipe_dyn_list(dyn); dy.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        VkFormat cf[8];
        for (int c = 0; c < 8; c++) cf[c] = (VkFormat)k.cfmt[c];
        ri.colorAttachmentCount = k.ncolor; ri.pColorAttachmentFormats = cf;
        if (fmt_aspect((VkFormat)k.dfmt) & VK_IMAGE_ASPECT_DEPTH_BIT) ri.depthAttachmentFormat = (VkFormat)k.dfmt;
        if (k.dfmt && (fmt_aspect((VkFormat)k.dfmt) & VK_IMAGE_ASPECT_STENCIL_BIT)) ri.stencilAttachmentFormat = (VkFormat)k.dfmt;
        VkGraphicsPipelineLibraryCreateInfoEXT gl = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
        gl.pNext = &ri; gl.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &gl; gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT; gi.pMultisampleState = &ms; gi.pColorBlendState = &cb; gi.pDynamicState = &dy;
        VKC(vkCreateGraphicsPipelines(V.device, NULL, 1, &gi, NULL, &g_olib[i].lib));
        g_olib[i].k = k; g_nolib++;
    }
    VkPipeline p = g_olib[i].lib;
    plat_mutex_unlock(&g_gpl_lock);
    return p;
}
/* ---- SMO_VK_GPL=2: one library per STAGE instead of per pair, so that no pair has to be known before its draw (a fragment
 * stage of a program without a vertex stage is drawn with the vertex stage of another program: 24 of the 30 libraries still
 * compiled at a draw in run s9gn2). Two libraries of one pipeline must agree on every descriptor set layout both use, and our
 * sets hold the bindings of both stages; so every stage library is made with ONE layout that declares every binding a vertex
 * or a fragment stage can have (set 0: 66 buffers, set 1: 128 samplers; a declared binding a shader does not use needs no
 * descriptor). The price: set 0 is too large for push descriptors (32), so a draw allocates and writes a set instead.
 * A draw links: vertex input + vertex stage library + fragment stage library + fragment output. A vertex stage drawn with no
 * fragment stage has a second library holding the (empty) fragment shader state as well. Sample shading (never met:
 * 0 of 1,380 recorded keys) takes the pair library path. */
static VkDescriptorSetLayout g_udl[2];
static VkPipelineLayout g_ulayout;
static int gpl_sep(void) { static int m = -1; if (m < 0) m = D.has_gpl && vk_gpl_mode() >= 2; return m; }
static void gpl_universal(void) {
    plat_mutex_lock(&g_gpl_lock);
    if (!g_ulayout) {
        static VkDescriptorSetLayoutBinding b0[68], b1[128];
        int n0 = 0, n1 = 0;
        for (unsigned s = 0; s < 2; s++) {
            VkFlags sf = s ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
            for (unsigned n = 0; n < 18; n++) { VkDescriptorSetLayoutBinding b = {40u * s + n, CB_DT, 1, sf, NULL}; b0[n0++] = b; }
            for (unsigned k = 0; k < 16; k++) { VkDescriptorSetLayoutBinding b = {40u * s + 20 + k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, sf, NULL}; b0[n0++] = b; }
            for (unsigned u = 0; u < 32; u++) { VkDescriptorSetLayoutBinding b = {40u * s + u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, sf, NULL}; b1[n1++] = b; b.binding += 240; b1[n1++] = b; }
        }
        for (int i = 0; i < 2; i++) {
            VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            li.bindingCount = (uint32_t)(i ? n1 : n0); li.pBindings = i ? b1 : b0;
            VKC(vkCreateDescriptorSetLayout(V.device, &li, NULL, &g_udl[i]));
        }
        VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 2; pl.pSetLayouts = g_udl; pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pc;
        VKC(vkCreatePipelineLayout(V.device, &pl, NULL, &g_ulayout));
    }
    plat_mutex_unlock(&g_gpl_lock);
}
static int gpl_opt_on(void);
static int stage_fits_universal(const VStage *v) { for (int i = 0; i < v->nsmp; i++) { unsigned b = v->smp[i].binding; if (b >= 240) b -= 240; if (b >= 80 || b % 40u >= 32) return 0; } return 1; }      /* texture units 0..31 only */
/* Any thread, no lock held: the library of one stage (alone: a vertex stage that is drawn without a fragment stage). */
static VkPipeline stagelib_ensure(VStage *v, int alone, int *how) {
    VkPipeline *lib = alone ? &v->lib2 : &v->lib;
    volatile int32_t *state = alone ? &v->lib2_state : &v->lib_state;
    int mine = 0;
    int64_t t0 = tk();
    *how = 0;
    gpl_universal();
    plat_mutex_lock(&g_sh_lock);
    if (*state == 0) { *state = 1; mine = 1; }
    else if (*state == 1) { *how = 2; workers_boost(); while (*state < 2) WD_SLEEP(&g_sh_cv, &g_sh_lock, PLAT_INFINITE); }
    plat_mutex_unlock(&g_sh_lock);
    if (!mine) { if (*how == 2) { plat_atomic_inc(&g_gpl_wait); plat_atomic_add(&g_gpl_wait_tk, tk() - t0); } return *lib; }
    *how = 1;
    int isfs = v->stage == 1;
    VkPipelineShaderStageCreateInfo st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    st.stage = isfs ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT; st.module = stage_mod_get(v); st.pName = "main";
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1; vp.pNext = vk_vp_next();
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT};
    pv.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f;
    if (D.has_pv) rs.pNext = &pv;
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.maxDepthBounds = 1.0f;
    VkDynamicState dyn[32];
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = pipe_dyn_list(dyn); dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineLibraryCreateInfoEXT gl = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    gl.pNext = &ri; gl.flags = isfs ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT : VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT | (alone ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT : 0);
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    /* session 10: the link-time-optimisation information is kept only when something will ask for it (SMO_VK_GPL_OPT=1) */
    gi.pNext = &gl; gi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | (gpl_opt_on() ? VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT : 0); gi.stageCount = 1; gi.pStages = &st; gi.pDynamicState = &dy; gi.layout = g_ulayout;
    if (!isfs) { gi.pViewportState = &vp; gi.pRasterizationState = &rs; }
    if (isfs || alone) gi.pDepthStencilState = &ds;
    {   /* SMO measurement switch SMO_VK_NOOPT_BYTES=<n>: a stage of more than n bytes of machine code is compiled by the driver
         * without optimisation (one SMO fragment stage of the opening, 1.7 MB of GLSL, kept the NVIDIA compiler busy > 40 s) */
        static long long lim = -2;
        if (lim == -2) { const char *e = getenv("SMO_VK_NOOPT_BYTES"); lim = e ? atoll(e) : -1; }
        if (lim >= 0 && v->code_len > lim) gi.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
    }
    int64_t tc0 = tk();
    VkResult r = vkCreateGraphicsPipelines(V.device, g_pcache, 1, &gi, NULL, lib);
    if (r != VK_SUCCESS) vkd_fail("vkCreateGraphicsPipelines, stage library (%s stage %u): %s", isfs ? "fragment" : "vertex", v->id, vk_result_name(r));
    if (!alone) stage_mod_releasable(v);
    stage_mod_put(v);
    {   plat_li fq; ((fq).QuadPart = plat_qpf());
        double sec = (double)(tk() - tc0) / (double)fq.QuadPart;
        if (sec > 1.0) printf("nvn_vk_gpl: stage library (%s stage %u, %d bytes of machine code%s) took %.1f s in the driver\n", isfs ? "fragment" : "vertex", v->id, v->code_len, (gi.flags & VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT) ? ", NOT optimised" : "", sec);
    }
    int64_t dt = tk() - t0;
    plat_mutex_lock(&g_sh_lock);
    *state = 2;
    plat_cond_broadcast(&g_sh_cv);
    plat_mutex_unlock(&g_sh_lock);
    if (plat_tid() == g_render_tid) {
        g_gpl_draw++; g_gpl_draw_tk += dt; if (dt > g_gpl_draw_max) g_gpl_draw_max = dt;
        if (holdlog_on()) { plat_li fq; ((fq).QuadPart = plat_qpf()); printf("nvn_vk_hold: frame %lld (%s): STAGE LIBRARY compiled at the draw, %.2f ms: %s code %016llx (key %x %x %x %x, forced outputs %x)%s\n", (long long)nvn_front_frame_next(), g_in_fight ? "fight" : "no fight",
                                   (double)dt * 1000.0 / (double)fq.QuadPart, isfs ? "fragment" : "vertex", (unsigned long long)v->hb, v->key[0], v->key[1], v->key[2], v->key[3], v->fo, alone ? " (a vertex stage drawn without a fragment stage)" : ""); }
    } else { plat_atomic_inc(&g_gpl_made); plat_atomic_add(&g_gpl_made_tk, dt); }
    return *lib;
}
static void gpl_destroy(void) {
    for (int i = 0; i < 4096; i++) for (VStage *v = g_vstage[i]; v; v = v->next) { if (v->lib) { vkDestroyPipeline(V.device, v->lib, NULL); v->lib = NULL; } if (v->lib2) { vkDestroyPipeline(V.device, v->lib2, NULL); v->lib2 = NULL; } }
    if (g_ulayout) { vkDestroyPipelineLayout(V.device, g_ulayout, NULL); vkDestroyDescriptorSetLayout(V.device, g_udl[0], NULL); vkDestroyDescriptorSetLayout(V.device, g_udl[1], NULL); g_ulayout = NULL; }
    for (int i = 0; i < 1024; i++) for (PairLib *l = g_plib[i], *n; l; l = n) { n = l->next; if (l->lib) vkDestroyPipeline(V.device, l->lib, NULL); if (l->layout) vkDestroyPipelineLayout(V.device, l->layout, NULL); for (int k = 0; k < 2; k++) if (l->dl[k]) vkDestroyDescriptorSetLayout(V.device, l->dl[k], NULL); free(l); g_plib[i] = NULL; }
    for (int i = 0; i < g_nolib; i++) vkDestroyPipeline(V.device, g_olib[i].lib, NULL);
    g_nolib = 0;
    for (int i = 0; i < 3; i++) if (g_vilib[i]) { vkDestroyPipeline(V.device, g_vilib[i], NULL); g_vilib[i] = NULL; }
}
/* A pipeline linked at once from libraries is not optimised across its stages (run s9g2n1, NVIDIA: 3.3 ms of GPU time per
 * fight frame against 1.6 ms). So every pipeline linked from stage libraries is linked AGAIN by a worker with
 * VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION (a full compilation, background queue) and the handle is exchanged; the first
 * one stays alive until shutdown (command buffers in flight use it). SMO_VK_GPL_OPT=0 turns this off. */
static void gpl_opt_push(struct Pipe *p);          /* g_sh_lock held (defined after the job queue) */
static int64_t g_gpl_opt_q, g_gpl_opt_n, g_gpl_opt_tk;
static int g_m4_quit;
/* MEASURED (runs s9g3n1 / s9g3i1 against s9g2n1 / s9g2i1, first runs): OFF by default. It cost 195 s (NVIDIA) and 304 s
 * (Intel) of worker time in one run, the GPU time per fight frame did not change (NVIDIA 3.23 against 3.34 ms, Intel 8.60
 * against 8.80) and the holds went UP (16 / 744 ms against 13 / 732 ms; Intel 53 / 2,055 ms against 37 / 1,199 ms). A second
 * run has the normal GPU time without it (s9g2n2: 1.59 ms), so the higher first-run number is not the missing optimisation. */
static int gpl_opt_on(void) { static int on = -1; if (on < 0) on = getenv("SMO_VK_GPL_OPT") && atoi(getenv("SMO_VK_GPL_OPT")); return on; }
static void gpl_optimise(Pipe *p) {                /* a worker */
    const PKey *k = &p->k;
    int64_t t0 = tk();
    int n = 0;
    VkPipeline libs[4], opt = NULL;
    libs[n++] = gpl_vilib(k->topo_class < 3 ? k->topo_class : 2);
    libs[n++] = p->fs ? p->vs->lib : p->vs->lib2;
    if (p->fs) libs[n++] = p->fs->lib;
    libs[n++] = gpl_olib(k);
    for (int i = 0; i < n; i++) if (!libs[i]) return;
    VkPipelineLibraryCreateInfoKHR pli = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
    pli.libraryCount = (uint32_t)n; pli.pLibraries = libs;
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.pNext = &pli; gi.layout = g_ulayout; gi.flags = VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT;
    if (vkCreateGraphicsPipelines(V.device, g_pcache, 1, &gi, NULL, &opt) != VK_SUCCESS || !opt) return;
    p->p_fast = plat_atomic_xchg((void *volatile *)&p->p, opt);
    plat_atomic_inc(&g_gpl_opt_n); plat_atomic_add(&g_gpl_opt_tk, tk() - t0);
}
/* Makes the pipeline of p->k (any thread, no lock: the device calls are thread-safe, the pipeline cache is synchronised by
 * the driver), then marks it made. Returns the milliseconds it took. */
static int g_warm_last_r;                          /* iOS: the VkResult of the last pipeline made for Metal's cache (warm_main) */
static double pipe_build(Pipe *p) {
    const PKey *k = &p->k;
    VStage *vs = p->vs, *fs = p->fs;
    int64_t t0 = tk();
    if (D.has_gpl && !p->gs && gpl_sep() && !k->sshade && stage_fits_universal(vs) && (!fs || stage_fits_universal(fs))) {      /* session 9, SMO_VK_GPL=2: linked from one library per stage */
        int how, how2 = 0, n = 0;
        VkPipeline libs[4];
        libs[n++] = gpl_vilib(k->topo_class < 3 ? k->topo_class : 2);
        libs[n++] = stagelib_ensure(vs, !fs, &how);
        if (fs) libs[n++] = stagelib_ensure(fs, 0, &how2);
        libs[n++] = gpl_olib(k);
        if (how2 == 1 || how == 1) how = 1; else if (how2 == 2 || how == 2) how = 2;
        int64_t t1 = tk();
        VkPipelineLibraryCreateInfoKHR pli = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
        pli.libraryCount = (uint32_t)n; pli.pLibraries = libs;
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &pli; gi.layout = g_ulayout;
        VkResult r = vkCreateGraphicsPipelines(V.device, g_pcache, 1, &gi, NULL, &p->p);
        if (r != VK_SUCCESS) vkd_fail("vkCreateGraphicsPipelines, link of stage libraries (vertex stage %u, fragment stage %u, %d colour targets, depth format %d): %s", k->vs, k->fs, k->ncolor, k->dfmt, vk_result_name(r));
        int64_t dt = tk() - t1;
        p->layout = g_ulayout; p->dl[0] = g_udl[0]; p->dl[1] = g_udl[1]; p->nb[0] = 68; p->nb[1] = 128; p->push0 = 0; p->libbed = 1; p->lib_how = (uint8_t)how;
        plat_atomic_inc(&R.pipelines);
        if (plat_tid() == g_render_tid) { g_gpl_dlink++; g_gpl_dlink_tk += dt; if (dt > g_gpl_dlink_max) g_gpl_dlink_max = dt; if (g_in_fight) g_gpl_dlink_fight++; }
        else { plat_atomic_inc(&g_gpl_link); plat_atomic_add(&g_gpl_link_tk, dt); }
        plat_mutex_lock(&g_sh_lock);
        p->state = 2;
        if (gpl_opt_on() && !g_m4_quit) gpl_opt_push(p);      /* the same pipeline again, optimised across its stages, on a worker */
        plat_cond_broadcast(&g_sh_cv);
        plat_mutex_unlock(&g_sh_lock);
        { plat_li fq; ((fq).QuadPart = plat_qpf()); return (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart; }
    }
    if (D.has_gpl && !p->gs) {                     /* session 9: linked from libraries */
        int how;
        PairLib *l = pairlib_ensure(vs, fs, k->samples, k->sshade, &how);
        VkPipeline libs[3];
        libs[0] = gpl_vilib(k->topo_class < 3 ? k->topo_class : 2); libs[1] = l->lib; libs[2] = gpl_olib(k);
        int64_t t1 = tk();
        VkPipelineLibraryCreateInfoKHR pli = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
        pli.libraryCount = 3; pli.pLibraries = libs;
        VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.pNext = &pli; gi.layout = l->layout;
        VkResult r = vkCreateGraphicsPipelines(V.device, g_pcache, 1, &gi, NULL, &p->p);
        if (r != VK_SUCCESS) vkd_fail("vkCreateGraphicsPipelines, link of libraries (vertex stage %u, fragment stage %u, %d colour targets, depth format %d): %s", k->vs, k->fs, k->ncolor, k->dfmt, vk_result_name(r));
        int64_t dt = tk() - t1;
        p->layout = l->layout; p->dl[0] = l->dl[0]; p->dl[1] = l->dl[1]; p->nb[0] = l->nb[0]; p->nb[1] = l->nb[1]; p->push0 = l->push0; p->libbed = 1; p->lib_how = (uint8_t)how;
        plat_atomic_inc(&R.pipelines);
        if (plat_tid() == g_render_tid) { g_gpl_dlink++; g_gpl_dlink_tk += dt; if (dt > g_gpl_dlink_max) g_gpl_dlink_max = dt; if (g_in_fight) g_gpl_dlink_fight++; }
        else { plat_atomic_inc(&g_gpl_link); plat_atomic_add(&g_gpl_link_tk, dt); }
        plat_mutex_lock(&g_sh_lock);
        p->state = 2;
        plat_cond_broadcast(&g_sh_cv);
        plat_mutex_unlock(&g_sh_lock);
        { plat_li fq; ((fq).QuadPart = plat_qpf()); return (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart; }
    }
    VkDescriptorSetLayoutBinding b0[120], b1[200];
    layout_bindings(vs, 0, b0, &p->nb[0], b1, &p->nb[1]);
    if (fs) layout_bindings(fs, 1, b0, &p->nb[0], b1, &p->nb[1]);
    if (p->gs) layout_bindings(p->gs, 2, b0, &p->nb[0], b1, &p->nb[1]);
    for (int i = 0; i < 2; i++) {
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = (uint32_t)p->nb[i]; li.pBindings = i ? b1 : b0;
        if (i == 0 && D.has_push && p->nb[0] <= 32) { li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR; p->push0 = 1; }      /* 32: the smallest maxPushDescriptors a device may have */
        if (i == 0 && !p->push0) { p->dyn0 = dyn0_pick(b0, p->nb[0], p->dynm); p->dl[0] = dl0_get(&li); p->dl0_shared |= 1; continue; }
        if (i == 1) { p->dl[1] = dl0_get(&li); p->dl0_shared |= 2; continue; }
        VKC(vkCreateDescriptorSetLayout(V.device, &li, NULL, &p->dl[i]));
    }
    VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 2; pl.pSetLayouts = p->dl; pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pc;
    VKC(vkCreatePipelineLayout(V.device, &pl, NULL, &p->layout));

    VkPipelineShaderStageCreateInfo st[3];
    uint32_t nst = 0;
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = st[2].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[nst].stage = VK_SHADER_STAGE_VERTEX_BIT; st[nst].module = stage_mod_get(vs); st[nst++].pName = "main";
    if (p->gs) { st[nst].stage = VK_SHADER_STAGE_GEOMETRY_BIT; st[nst].module = stage_mod_get(p->gs); st[nst++].pName = "main"; }
    if (fs) { st[nst].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[nst].module = stage_mod_get(fs); if (p->gs && g_gs_dbg_fs) st[nst].module = g_gs_dbg_fs; st[nst++].pName = "main"; }
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = k->topo_class == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : k->topo_class == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1; vp.pNext = vk_vp_next();
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT};
    pv.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = D.has_eds3 ? VK_POLYGON_MODE_FILL : k->poly == 0 ? VK_POLYGON_MODE_POINT : k->poly == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL; rs.depthClampEnable = k->dclamp; rs.lineWidth = 1.0f;
    if (D.has_pv) rs.pNext = &pv;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkSampleMask smask = D.has_eds3 ? 0xffffffffu : k->sample_mask;
    ms.rasterizationSamples = (VkSampleCountFlagBits)(k->samples ? k->samples : 1); ms.alphaToCoverageEnable = k->a2c; ms.pSampleMask = &smask;
    if (k->sshade == 1 && D.f2.features.sampleRateShading) { ms.sampleShadingEnable = VK_TRUE; ms.minSampleShading = 1.0f; }
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.maxDepthBounds = 1.0f;
    VkPipelineColorBlendAttachmentState ba[8];
    memset(ba, 0, sizeof ba);
    for (int i = 0; i < k->ncolor; i++) {
        const uint8_t *b = k->blend[i];
        ba[i].blendEnable = k->blend_on >> i & 1; ba[i].colorWriteMask = D.has_eds3 ? 15 : (k->chanmask >> (i * 4)) & 15;
        ba[i].srcColorBlendFactor = blend_factor(b[0]); ba[i].dstColorBlendFactor = blend_factor(b[1]); ba[i].srcAlphaBlendFactor = blend_factor(b[2]); ba[i].dstAlphaBlendFactor = blend_factor(b[3]);
        ba[i].colorBlendOp = blend_op(b[4]); ba[i].alphaBlendOp = blend_op(b[5]);
        if (ba[i].blendEnable && k->cfmt[i] && !fmt_supported((VkFormat)k->cfmt[i], VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) {      /* Mali: undefined (the driver takes it anyway, then draws garbage?): drawn without blending, unless SMO_VK_UNSUP_BLEND=1 */
            static int nl;
            if (nl++ < 40) printf("nvn_vk_fmt: pipeline of vertex stage %u, fragment stage %u blends into colour %d of Vulkan format %d, which this GPU cannot blend (factors %u %u %u %u, equations %u %u): drawn without blending\n",
                                  k->vs, k->fs, i, k->cfmt[i], b[0], b[1], b[2], b[3], b[4], b[5]);
            if (!(getenv("SMO_VK_UNSUP_BLEND") && atoi(getenv("SMO_VK_UNSUP_BLEND")))) ba[i].blendEnable = VK_FALSE;
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = k->ncolor; cb.pAttachments = ba;
    if (k->logic != 3 && D.f2.features.logicOp) { cb.logicOpEnable = VK_TRUE; cb.logicOp = (VkLogicOp)(k->logic & 15); }
    VkDynamicState dyn[32] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
        VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
    uint32_t ndyn = 20;
    if (D.has_eds3) {
        dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
        dyn[ndyn++] = VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT; dyn[ndyn++] = VK_DYNAMIC_STATE_SAMPLE_MASK_EXT;
        if (D.f2.features.depthClamp) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT;
    }
    /* Android port: the vertex layout of the key (PKey v*) when the GPU cannot take it as dynamic state */
    VkVertexInputBindingDescription vbd[17];
    VkVertexInputAttributeDescription vad[16];
    VkVertexInputBindingDivisorDescriptionEXT vdd[17];
    VkPipelineVertexInputDivisorStateCreateInfoEXT vds = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    if (!D.has_vids) {
        uint32_t ndiv = 0;
        dyn[19] = dyn[--ndyn];                     /* VK_DYNAMIC_STATE_VERTEX_INPUT_EXT out (it was the last of the base list) */
        if (k->vnb) dyn[ndyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;
        for (uint32_t i = 0; i < k->vnb && i < 17; i++) {
            vbd[i].binding = i; vbd[i].stride = 0; vbd[i].inputRate = k->vrate[i] ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
            if (k->vrate[i] > 1 && D.has_vad) { vdd[ndiv].binding = i; vdd[ndiv].divisor = k->vrate[i]; ndiv++; }
        }
        for (uint32_t i = 0; i < k->vna && i < 16; i++) { vad[i].location = i; vad[i].binding = k->vbind[i]; vad[i].format = (VkFormat)k->vfmt[i]; vad[i].offset = k->voff[i]; }
        vi.vertexBindingDescriptionCount = k->vnb; vi.pVertexBindingDescriptions = vbd; vi.vertexAttributeDescriptionCount = k->vna; vi.pVertexAttributeDescriptions = vad;
        if (ndiv) { vds.vertexBindingDivisorCount = ndiv; vds.pVertexBindingDivisors = vdd; vi.pNext = &vds; }
    }
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = ndyn; dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkFormat cf[8];
    for (int i = 0; i < 8; i++) cf[i] = (VkFormat)k->cfmt[i];
    ri.colorAttachmentCount = k->ncolor; ri.pColorAttachmentFormats = cf;
    if (fmt_aspect((VkFormat)k->dfmt) & VK_IMAGE_ASPECT_DEPTH_BIT) ri.depthAttachmentFormat = (VkFormat)k->dfmt;
    if (k->dfmt && (fmt_aspect((VkFormat)k->dfmt) & VK_IMAGE_ASPECT_STENCIL_BIT)) ri.stencilAttachmentFormat = (VkFormat)k->dfmt;
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.pNext = &ri; gi.stageCount = nst; gi.pStages = st; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp; gi.pRasterizationState = &rs; gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds; gi.pColorBlendState = &cb; gi.pDynamicState = &dy; gi.layout = p->layout;
    if (!D.has_vids) gi.pVertexInputState = &vi;
    VkResult r = vkCreateGraphicsPipelines(V.device, p->warm ? VK_NULL_HANDLE : g_pcache, 1, &gi, NULL, &p->p);      /* iOS warm: Metal's own cache keeps the compile; MoltenVK's pipeline cache would hold all 100,000 in memory (1.5 -> 3.4 GB in a log) */
    stage_mod_put(vs); if (p->gs) stage_mod_put(p->gs); if (fs) stage_mod_put(fs);
    if (p->warm) {                                 /* iOS: warm_main: made so that Metal compiles the stage into its cache, then let go */
        if (r == VK_SUCCESS) vkDestroyPipeline(V.device, p->p, NULL);
        vkDestroyPipelineLayout(V.device, p->layout, NULL);
        for (int i = 0; i < 2; i++) if (!(p->dl0_shared >> i & 1) && p->dl[i]) vkDestroyDescriptorSetLayout(V.device, p->dl[i], NULL);
        g_warm_last_r = (int)r;
        return r == VK_SUCCESS ? 1.0 : -1.0;
    }
    if (r != VK_SUCCESS) {
        /* Android port: a pipeline the driver refuses no longer stops the game (Adreno 750 answered VK_ERROR_UNKNOWN for one
         * of Cap Kingdom's first: the game stopped as the level loaded). The draws that need it are left out (draw_prepare)
         * and counted; the key and the stages' SPIR-V files are printed once, for tools/android: spirv-val. */
        static int nl;
        p->p = VK_NULL_HANDLE;
        plat_atomic_inc(&g_pipe_refused);
        if (nl++ < 20) {
            printf("nvn_vk: REFUSED by the driver (%s), its draws are left out: vkCreateGraphicsPipelines, vertex stage %u (spv %016llx), fragment stage %u (spv %016llx), geometry stage %u, %d colour targets (formats %d %d %d %d %d %d %d %d), depth format %d, samples %d, topology class %d, sample shading %d, logic op %d, blend on %x\n",
                   vk_result_name(r), k->vs, (unsigned long long)vs->spv, k->fs, (unsigned long long)(fs ? fs->spv : 0), p->gs ? p->gs->id : 0, k->ncolor, k->cfmt[0], k->cfmt[1], k->cfmt[2], k->cfmt[3], k->cfmt[4], k->cfmt[5], k->cfmt[6], k->cfmt[7],
                   k->dfmt, k->samples, k->topo_class, k->sshade, k->logic, k->blend_on);
            for (int i = 0; i < k->ncolor; i++)
                printf("nvn_vk:   colour %d format %d: render target %s, blending %s\n", i, k->cfmt[i], fmt_supported((VkFormat)k->cfmt[i], VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ? "yes" : "NO",
                       fmt_supported((VkFormat)k->cfmt[i], VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) ? "yes" : "NO");
            printf("nvn_vk:   depth format %d: depth target %s\n", k->dfmt, !k->dfmt || fmt_supported((VkFormat)k->dfmt, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? "yes" : "NO");
            fflush(stdout);
        }
    }
    plat_atomic_inc(&R.pipelines);
    plat_mutex_lock(&g_sh_lock);
    p->state = 2;
    plat_cond_broadcast(&g_sh_cv);
    plat_mutex_unlock(&g_sh_lock);
    { plat_li fq; ((fq).QuadPart = plat_qpf()); return (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart; }
}
/* ..\cache\vk\pipes.bin: every pipeline key a draw on this PC ever USED, with its stages named by their variant hashes.
 * Read at start by the workers. A predicted pipeline is written here only when a draw uses it. */
typedef struct { uint32_t magic, compute; uint64_t vs_h, fs_h; PKey k; } PipeRec;
#define PIPEREC_MAGIC (0x31455049u + MX_VK_VERSION + 0x10000u)      /* + 0x10000: PKey holds the vertex layout (Android port) */
static void piperec_append(const PKey *k, VStage *vs, VStage *fs, int compute) {
    PipeRec r;
    memset(&r, 0, sizeof r);
    r.magic = PIPEREC_MAGIC; r.compute = (uint32_t)compute; r.vs_h = vs->h; r.fs_h = fs ? fs->h : 0;
    if (k) { r.k = *k; r.k.vs = r.k.fs = 0; }
    FILE *fp = fopen(vkc_file("pipes.bin"), "ab");
    if (fp) { fwrite(&r, 1, sizeof r, fp); fclose(fp); }
}

/* ---- iOS (2026-12-05): THE SHADERS PREPARED AHEAD, for Metal's cache (after the Bayonetta 3 port, Witch-Time-iOS "warm").
 * MoltenVK has Metal compile a stage when a pipeline with it is made: ~250 ms for a fragment stage's text the first time, then
 * ~25-40 ms of code generation for another pass. Metal keeps what it compiled in its cache across runs, so a pipeline made
 * with each fragment stage of the cache (stage/1_*.st) for the passes the game draws with most (pipes.bin) leaves a first use
 * in play only the short part. Run from the Recomp menu (the game held), one compile at a time (Metal compiles one text at a
 * time whatever the threads), on and on in the background (the app kept awake: ios_app.m), resumed where it stopped
 * (warm_done.txt), done again after an iOS update (Metal empties its cache then: the marker holds the system's build). */
#ifdef SMO_IOS
#include <dirent.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
static volatile int g_warm_run, g_warm_stop;
static volatile int64_t g_warm_i, g_warm_total, g_warm_fail, g_warm_left = -1;
static int64_t g_warm_t0;
static char g_warm_os[64];
static VStage *g_warm_vs[256]; static int g_warm_nvs;
static const char *warm_osver(void) {
    if (!g_warm_os[0]) { size_t len = sizeof g_warm_os - 1; if (sysctlbyname("kern.osversion", g_warm_os, &len, NULL, 0) != 0) strcpy(g_warm_os, "unknown"); }
    return g_warm_os;
}
static int warm_pk_cmp(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
/* 2026-12-05, all of it: MoltenVK writes a stage's Metal text from the pipeline too. A fragment stage's outputs are padded and
 * typed by each colour target's format, so its text is one per set of target formats ("output shape") of the pass; a
 * vertex stage's text follows the formats of the attributes it reads. Metal's cache hits only an identical text. So every
 * fragment stage is compiled for every output shape the game's passes have (pipes.bin: all the pipelines ever made here),
 * and every vertex stage for every layout of the attributes it reads that the game's draws have used. */
/* What of a format reaches a stage's Metal text (MoltenVK -> SPIRV-Cross): a fragment output is padded to its target's
 * component count, a vertex input is told its component count and whether it is an 8- or 16-bit integer. A log with the
 * formats themselves as groups gave 966,478 compiles (18 hours); by these classes far fewer, and the same texts.
 * fmt_class: components * 16 + bits per component (8/16/32/64 -> 0..3) * 4 + kind (0 float/normalized/scaled/srgb, 1 uint,
 * 2 sint); a format not in the table: 1000 + the format (a class of its own). */
static int fmt_class(int32_t f) {
    int c = 0, b = 0, k = 0;
    if (f >= 2 && f <= 8) { c = (f == 4 || f == 5) ? 3 : 4; b = 0; }
    else if (f >= 9 && f <= 56) {                  /* 8-bit: R8, R8G8, R8G8B8, B8G8R8, R8G8B8A8, B8G8R8A8, A8B8G8R8 (7 each) */
        static const int comps[7] = {1, 2, 3, 3, 4, 4, 4};
        int g = (f - 9) / 7, o = (f - 9) % 7;
        c = comps[g]; b = 0; k = o == 4 ? 1 : o == 5 ? 2 : 0;
    }
    else if (f >= 57 && f <= 68) { c = 4; b = 2; int o = (f - 57) % 6; k = o == 4 ? 1 : o == 5 ? 2 : 0; }      /* 10:10:10:2 packs */
    else if (f >= 70 && f <= 97) {                 /* 16-bit: R16, R16G16, R16G16B16, R16G16B16A16 (7 each) */
        int g = (f - 70) / 7, o = (f - 70) % 7;
        c = g + 1; b = 1; k = o == 4 ? 1 : o == 5 ? 2 : 0;
    }
    else if (f >= 98 && f <= 109) { int g = (f - 98) / 3, o = (f - 98) % 3; c = g + 1; b = 2; k = o == 0 ? 1 : o == 1 ? 2 : 0; }      /* 32-bit */
    else if (f >= 110 && f <= 121) { int g = (f - 110) / 3, o = (f - 110) % 3; c = g + 1; b = 3; k = o == 0 ? 1 : o == 1 ? 2 : 0; }    /* 64-bit */
    else if (f == 122 || f == 123) { c = 3; b = 2; }
    else return 1000 + f;
    return c * 16 + b * 4 + k;
}
typedef struct { PKey k; uint64_t sig; } WGroup;
static WGroup *g_wfg; static int g_nwfg;           /* fragment: output shapes, each with one real pass of that shape */
typedef struct { uint8_t fmt[16], bind[16], rate[17]; uint8_t topo; } WLay;
static WLay *g_wlay; static int g_nwlay;           /* vertex: every layout (attributes by location) the game has drawn with */
static uint64_t warm_hash(const void *p, size_t n, uint64_t h) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull; return h; }
static void warm_groups(void) {
    FILE *fp = fopen(vkc_file("pipes.bin"), "rb");
    PipeRec r;
    g_nwfg = g_nwlay = 0;
    int cfg = 0, cl = 0;
    while (fp && fread(&r, sizeof r, 1, fp) == 1) {
        if (r.magic != PIPEREC_MAGIC || r.compute) continue;
        if (r.fs_h) {                              /* the pass's output shape */
            uint64_t sg = 0xcbf29ce484222325ull;
            int32_t sh[8] = {0};                   /* each target's class (fmt_class) */
            for (int i = 0; i < r.k.ncolor && i < 8; i++) sh[i] = fmt_class(r.k.cfmt[i]);
            sg = warm_hash(&r.k.ncolor, 1, sg); sg = warm_hash(sh, sizeof sh, sg); sg = warm_hash(&r.k.samples, 1, sg);
            sg = warm_hash(&r.k.sshade, 1, sg); sg = warm_hash(&r.k.a2c, 1, sg); sg = warm_hash(&r.k.sample_mask, 4, sg); { int dz = r.k.dfmt != 0; sg = warm_hash(&dz, 4, sg); }
            int i; for (i = 0; i < g_nwfg; i++) if (g_wfg[i].sig == sg) break;
            if (i == g_nwfg) {
                if (g_nwfg == cfg) g_wfg = realloc(g_wfg, (size_t)(cfg = cfg ? cfg * 2 : 32) * sizeof *g_wfg);
                PKey k = r.k; k.vs = k.fs = 0; k.topo_class = 2; memset(&k.vnb, 0, sizeof k - offsetof(PKey, vnb));
                g_wfg[g_nwfg].k = k; g_wfg[g_nwfg].sig = sg; g_nwfg++;
            }
        }
        {   WLay l; memset(&l, 0, sizeof l);        /* the layout, all its attributes (each vertex stage takes the ones it reads) */
            for (int i = 0; i < r.k.vna && i < 16; i++) { l.fmt[i] = r.k.vfmt[i]; l.bind[i] = r.k.vbind[i]; }
            for (int i = 0; i < r.k.vnb && i < 17; i++) l.rate[i] = r.k.vrate[i] ? 1 : 0;
            l.topo = r.k.topo_class == 0 ? 0 : 1;      /* points (a point size written) or not */
            int i; for (i = 0; i < g_nwlay; i++) if (!memcmp(&g_wlay[i], &l, sizeof l)) break;
            if (i == g_nwlay) { if (g_nwlay == cl) g_wlay = realloc(g_wlay, (size_t)(cl = cl ? cl * 2 : 64) * sizeof *g_wlay); g_wlay[g_nwlay++] = l; }
        }
    }
    if (fp) fclose(fp);
    printf("nvn_vk_warm: the game's pipelines (pipes.bin): %d fragment output shapes (by format class), %d vertex layouts\n", g_nwfg, g_nwlay);
    for (int i = 0; i < g_nwfg; i++) printf("nvn_vk_warm:   shape %d: %d colour (formats %d %d %d %d), depth %d, %d samples\n", i, g_wfg[i].k.ncolor, g_wfg[i].k.cfmt[0], g_wfg[i].k.cfmt[1], g_wfg[i].k.cfmt[2], g_wfg[i].k.cfmt[3], g_wfg[i].k.dfmt, g_wfg[i].k.samples);
}
static VStage *warm_vs_for(uint32_t in_attr) {     /* a vertex stage that writes exactly what the fragment stage reads */
    for (int i = 0; i < g_warm_nvs; i++) if (g_warm_vs[i]->out_attr == in_attr) return g_warm_vs[i];
    if (g_warm_nvs == 256) return NULL;
    char src[3000], *d = src;
    d += sprintf(d, "#version 450\n");
    for (unsigned n = 0; n < 32; n++) if (in_attr >> n & 1) d += sprintf(d, "layout(location = %u) out vec4 out_attr%u;\n", n, n);
    d += sprintf(d, "void main() {\n    gl_Position = vec4(0.0);\n");
    for (unsigned n = 0; n < 32; n++) if (in_attr >> n & 1) d += sprintf(d, "    out_attr%u = vec4(0.0);\n", n);
    sprintf(d, "}\n");
    uint64_t h;
    VStage *vs = calloc(1, sizeof *vs);
    vs->out_attr = in_attr; vs->ok = 1; vs->state = 2; vs->temp = 1; vs->stage = 0;
    vs->mod = module_from_glsl(0, src, "a vertex stage for the shaders prepared ahead", &h, NULL);
    if (!vs->mod) { free(vs); return NULL; }
    g_warm_vs[g_warm_nvs++] = vs;
    return vs;
}
/* The stage records of earlier builds (every stage kind; a whole record whose magic is another build's; one being written now,
 * shorter or of this build, is kept) are removed: at the preparation's start, and once a build at the app's start. */
static void warm_clean_old(void) {
    char dir[300]; snprintf(dir, sizeof dir, "%s/stage", vkc_dir());
    int gone = 0; long long bytes = 0;
    DIR *d2 = opendir(dir); struct dirent *e2;
    while (d2 && (e2 = readdir(d2))) {
        size_t L = strlen(e2->d_name);
        if (L < 5 || strcmp(e2->d_name + L - 3, ".st") || e2->d_name[1] != '_') continue;
        char path[600]; snprintf(path, sizeof path, "%s/%s", dir, e2->d_name);
        FILE *f = fopen(path, "rb"); uint32_t magic = 0; long sz = 0;
        if (!f) continue;
        if (fread(&magic, 4, 1, f) != 1) magic = STAGEREC_MAGIC;
        fseek(f, 0, SEEK_END); sz = ftell(f); fclose(f);
        if (magic != STAGEREC_MAGIC && sz >= (long)sizeof(StageRec) / 2) { if (!remove(path)) { gone++; bytes += sz; } }
    }
    if (d2) closedir(d2);
    printf("nvn_vk_warm: %d stage records of earlier builds removed (%.1f MB)\n", gone, bytes / 1048576.0);
    fflush(stdout);
}
/* 2026-12-05: the SPIR-V files no stage record names any more (left by the records of earlier builds), and the progress files
 * of earlier ways of the shader preparation. On a thread of its own while the game starts: a file is moved aside (spv_old/),
 * and module_from_spv takes it back if a stage of this run names it; what is still aside at the next clean-up is removed. */
static int spv_cmp(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static void warm_clean_spv(void) {
    char dir[300]; snprintf(dir, sizeof dir, "%s/stage", vkc_dir());
    uint64_t *used = NULL; int nu = 0, cu = 0;
    DIR *dd = opendir(dir); struct dirent *e;
    while (dd && (e = readdir(dd))) {
        size_t L = strlen(e->d_name);
        if (L < 5 || strcmp(e->d_name + L - 3, ".st") || e->d_name[1] != '_' || e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        StageRec r;
        if (!stage_rec_read(e->d_name[0] - '0', strtoull(e->d_name + 2, NULL, 16), &r)) continue;
        if (nu == cu) used = realloc(used, (size_t)(cu = cu ? cu * 2 : 8192) * sizeof *used);
        used[nu++] = r.spv;
    }
    if (dd) closedir(dd);
    if (!nu) { free(used); printf("nvn_vk_warm: no stage record read: the SPIR-V files are left alone\n"); return; }
    {   /* what an earlier run moved aside and no stage took back since: removed now */
        char odir[300]; snprintf(odir, sizeof odir, "%s/spv_old", vkc_dir());
        int n0 = 0; long long b0 = 0; DIR *od = opendir(odir); struct dirent *oe;
        while (od && (oe = readdir(od))) {
            if (oe->d_name[0] == '.') continue;
            char pth[600]; snprintf(pth, sizeof pth, "%s/%s", odir, oe->d_name);
            struct stat st2; long long sz = stat(pth, &st2) == 0 ? (long long)st2.st_size : 0;
            if (!remove(pth)) { n0++; b0 += sz; }
        }
        if (od) closedir(od);
        if (n0) printf("nvn_vk_warm: %d SPIR-V files moved aside by an earlier run removed (%.1f MB)\n", n0, b0 / 1048576.0);
        plat_mkdirs(odir);
    }
    qsort(used, (size_t)nu, sizeof *used, spv_cmp);
    char sdir[300]; snprintf(sdir, sizeof sdir, "%s/spv", vkc_dir());
    int gone = 0, kept = 0; long long bytes = 0;
    dd = opendir(sdir);
    while (dd && (e = readdir(dd))) {
        size_t L = strlen(e->d_name);
        if (L != 20 || strcmp(e->d_name + 16, ".spv")) continue;
        uint64_t h = strtoull(e->d_name, NULL, 16);
        if (bsearch(&h, used, (size_t)nu, sizeof *used, spv_cmp)) { kept++; continue; }
        char path[600], to[700]; snprintf(path, sizeof path, "%s/%s", sdir, e->d_name); snprintf(to, sizeof to, "%s/spv_old/%s", vkc_dir(), e->d_name);
        struct stat stt; long long sz = stat(path, &stt) == 0 ? (long long)stt.st_size : 0;
        if (!rename(path, to)) { gone++; bytes += sz; }      /* aside, not removed: module_from_spv takes one back if a stage of this run names it */
    }
    if (dd) closedir(dd);
    free(used);
    static const char *old[] = {"warm_done.txt", "warm_done2.txt", "warm_failed.txt", "warm_failed.tmp"};
    for (int i = 0; i < 4; i++) remove(vkc_file(old[i]));
    printf("nvn_vk_warm: %d SPIR-V files no stage record names moved aside (%.1f MB; removed at the next cleanup), %d kept\n", gone, bytes / 1048576.0, kept);
    fflush(stdout);
}
static void warm_clean_main(void *arg) {
    (void)arg;
    char mk[64]; snprintf(mk, sizeof mk, "old_removed3_%u.txt", (unsigned)STAGEREC_MAGIC);
    FILE *f = fopen(vkc_file(mk), "rb");
    if (f) { fclose(f); return; }
    warm_clean_old();
    warm_clean_spv();
    if (getenv("SMO_VK_PCACHE") && !atoi(getenv("SMO_VK_PCACHE"))) {      /* the pipeline cache file is not read any more: its space back */
        DIR *d3 = opendir(vkc_dir()); struct dirent *e3; int n3 = 0; long long b3 = 0;
        while (d3 && (e3 = readdir(d3))) {
            if (strncmp(e3->d_name, "pipelines_", 10) || !strstr(e3->d_name, ".bin")) continue;
            char pth[600]; snprintf(pth, sizeof pth, "%s/%s", vkc_dir(), e3->d_name);
            struct stat st3; long long sz = stat(pth, &st3) == 0 ? (long long)st3.st_size : 0;
            if (!remove(pth)) { n3++; b3 += sz; }
        }
        if (d3) closedir(d3);
        if (n3) printf("nvn_vk_warm: %d pipeline cache files removed (%.1f MB): SMO_VK_PCACHE=0\n", n3, b3 / 1048576.0);
    }
    if ((f = fopen(vkc_file(mk), "wb"))) fclose(f);
}
void nvn_vk_clean_old_start(void) { plat_thread_start(warm_clean_main, NULL, 1u << 20, "old records"); }      /* a thread of its own: the first start of a build is not held by it (a black screen at a first start: 2026-12-05) */      /* prewarm_start */
/* One compile: 0 done, else why it failed (1 record, 2 SPIR-V, 3 vertex stage, 4 pipeline refused). */
/* A job: a fragment stage with an output shape (kind 1), or a vertex stage with the formats of the attributes it reads in one
 * of the game's layouts (kind 0). */
typedef struct { uint64_t h; uint32_t g; uint8_t kind, pad[3]; uint64_t id; } WJob;
static VStage *g_warm_fs0;                          /* a fragment stage that reads nothing, for the vertex jobs */
static int warm_job(const WJob *j) {               /* 0 done, else why it failed (1 record, 2 SPIR-V, 3 the other stage, 4 pipeline refused) */
    static int nsaid;
    StageRec r; VkShaderModule mod;
    if (!stage_rec_read(j->kind, j->h, &r)) { if (nsaid++ < 8) printf("nvn_vk_warm: stage %d_%016llx: its record could not be read\n", j->kind, (unsigned long long)j->h); return 1; }
    if (!(mod = module_from_spv(r.spv))) { if (nsaid++ < 8) printf("nvn_vk_warm: stage %d_%016llx: no SPIR-V file %016llx\n", j->kind, (unsigned long long)j->h, (unsigned long long)r.spv); return 2; }
    VStage st; memset(&st, 0, sizeof st);
    vstage_from_rec(&st, &r, j->h, mod);
    st.stage = j->kind; st.state = 2; st.ok = 1; st.temp = 1; st.mod = mod;
    Pipe p; memset(&p, 0, sizeof p);
    p.warm = 1;
    int why = 0;
    if (j->kind == 1) {
        p.k = g_wfg[j->g].k; p.k.topo_class = 2; p.fs = &st; p.vs = warm_vs_for(st.in_attr);
        if (!p.vs) why = 3;
    } else {
        const WLay *l = &g_wlay[j->g];
        p.k = g_wfg[0].k; p.k.topo_class = l->topo ? 2 : 0; p.vs = &st; p.fs = g_warm_fs0;
        uint8_t nb = 0, na = 0;
        for (int loc = 0; loc < 16; loc++) if (st.in_attr >> loc & 1) { p.k.vfmt[loc] = l->fmt[loc]; p.k.vbind[loc] = l->bind[loc]; if (loc + 1 > na) na = (uint8_t)(loc + 1); if (l->bind[loc] + 1 > nb) nb = (uint8_t)(l->bind[loc] + 1); }
        p.k.vna = na; p.k.vnb = nb; for (int b2 = 0; b2 < nb && b2 < 17; b2++) p.k.vrate[b2] = l->rate[b2];
        if (!p.fs) why = 3;
    }
    if (!why && pipe_build(&p) < 0) { why = 4; if (nsaid++ < 8) printf("nvn_vk_warm: stage %d_%016llx (group %u, inputs %x, %d samplers): the pipeline was refused (VkResult %d)\n", j->kind, (unsigned long long)j->h, j->g, st.in_attr, st.nsmp, g_warm_last_r); }
    if (why == 3 && nsaid++ < 8) printf("nvn_vk_warm: stage %d_%016llx: no partner stage for it\n", j->kind, (unsigned long long)j->h);
    vkDestroyShaderModule(V.device, mod, NULL);
    return why;
}
/* The vertex inputs a stage's SPIR-V declares as integers (a bit per location). A float input fed an 8/16-bit integer
 * format is refused by MoltenVK ("Vertex attribute type mismatch between host and shader": the 2,411 failures of the first
 * full run, all vertex jobs): the game never draws so, so such a layout is no job. */
static uint32_t spv_int_inputs(uint64_t h) {
    char path[128]; snprintf(path, sizeof path, "%s/spv/%016llx.spv", vkc_dir(), (unsigned long long)h);
    FILE *fp = fopen(path, "rb"); if (!fp) return 0;
    fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
    uint32_t *w = n > 20 && n % 4 == 0 ? malloc((size_t)n) : NULL;
    uint32_t mask = 0;
    if (w && fread(w, 1, (size_t)n, fp) == (size_t)n && w[0] == 0x07230203) {
        uint32_t nw = (uint32_t)(n / 4), bound = w[3];
        if (bound < 1u << 22) {
            int32_t *loc = malloc(bound * 4); uint8_t *kind = calloc(bound, 1); uint32_t *ref = calloc(bound, 4);      /* kind: 1 int, 2 float, 3 vector, 4 pointer (input) */
            for (uint32_t i = 0; i < bound; i++) loc[i] = -1;
            for (uint32_t i = 5; i < nw; ) {
                uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
                if (!len || i + len > nw) break;
                if (op == 71 && len >= 4 && w[i + 2] == 30 && w[i + 1] < bound) loc[w[i + 1]] = (int32_t)w[i + 3];      /* OpDecorate Location */
                else if (op == 21 && w[i + 1] < bound) kind[w[i + 1]] = 1;                                                  /* OpTypeInt */
                else if (op == 22 && w[i + 1] < bound) kind[w[i + 1]] = 2;                                                  /* OpTypeFloat */
                else if (op == 23 && w[i + 1] < bound) { kind[w[i + 1]] = 3; ref[w[i + 1]] = w[i + 2]; }                    /* OpTypeVector */
                else if (op == 32 && w[i + 1] < bound && w[i + 2] == 1) { kind[w[i + 1]] = 4; ref[w[i + 1]] = w[i + 3]; }  /* OpTypePointer Input */
                else if (op == 59 && len >= 4 && w[i + 3] == 1 && w[i + 2] < bound && w[i + 1] < bound) {                    /* OpVariable Input */
                    uint32_t pt = w[i + 1], v = w[i + 2];
                    uint32_t ty = kind[pt] == 4 ? ref[pt] : 0;
                    if (ty < bound && kind[ty] == 3) ty = ref[ty];
                    if (ty < bound && kind[ty] == 1 && loc[v] >= 0 && loc[v] < 32) mask |= 1u << loc[v];
                }
                i += len;
            }
            free(loc); free(kind); free(ref);
        }
    }
    free(w); fclose(fp);
    return mask;
}
/* Jobs done (cache/vk/warm_jobs.bin: their ids, appended): a run resumed, or one after more play (new passes in pipes.bin),
 * does only what is new. cache/vk/warm_state.txt "<iOS build> <jobs> <failed left>": done when every job of the list is done
 * for this iOS build and none failed. An iOS update empties Metal's cache: the list is started again then. */
static uint64_t *g_wdone; static int64_t g_wdone_cap, g_wdone_n;
static int wdone_has(uint64_t id) { if (!g_wdone_cap) return 0; int64_t i = (int64_t)(id % (uint64_t)g_wdone_cap); while (g_wdone[i]) { if (g_wdone[i] == id) return 1; i = (i + 1) % g_wdone_cap; } return 0; }
static void wdone_add(uint64_t id) {
    if (!id) id = 1;
    if ((g_wdone_n + 1) * 2 > g_wdone_cap) {
        int64_t oc = g_wdone_cap; uint64_t *o = g_wdone;
        g_wdone_cap = oc ? oc * 2 : 1 << 20; g_wdone = calloc((size_t)g_wdone_cap, 8); g_wdone_n = 0;
        for (int64_t i = 0; i < oc; i++) if (o[i]) wdone_add(o[i]);
        free(o);
    }
    if (wdone_has(id)) return;
    int64_t i = (int64_t)(id % (uint64_t)g_wdone_cap); while (g_wdone[i]) i = (i + 1) % g_wdone_cap;
    g_wdone[i] = id; g_wdone_n++;
}
static int warm_list(int kind, uint64_t **out) {   /* the stage records of this build of a kind, sorted */
    uint64_t *vh = NULL; int n = 0, cap = 0;
    char dir[300]; snprintf(dir, sizeof dir, "%s/stage", vkc_dir());
    DIR *dd = opendir(dir); struct dirent *e;
    while (dd && (e = readdir(dd))) {
        if (e->d_name[0] != '0' + kind || e->d_name[1] != '_') continue;
        if (n == cap) vh = realloc(vh, (size_t)(cap = cap ? cap * 2 : 4096) * sizeof *vh);
        vh[n++] = strtoull(e->d_name + 2, NULL, 16);
    }
    if (dd) closedir(dd);
    int kept = 0; StageRec r;
    for (int i = 0; i < n; i++) if (stage_rec_read(kind, vh[i], &r)) vh[kept++] = vh[i];
    qsort(vh, (size_t)kept, sizeof *vh, warm_pk_cmp);
    *out = vh;
    return kept;
}
static void warm_main(void *arg) {
    (void)arg;
    warm_clean_old();
    warm_groups();
    uint64_t *fsh = NULL, *vsh = NULL;
    int nfs = warm_list(1, &fsh), nvs = warm_list(0, &vsh);
    if (!g_warm_fs0) {                             /* the fragment stage for the vertex jobs */
        uint64_t h; VStage *f = calloc(1, sizeof *f);
        f->ok = 1; f->state = 2; f->temp = 1; f->stage = 1;
        f->mod = module_from_glsl(1, "#version 450\nvoid main() {}\n", "a fragment stage for the shaders prepared ahead", &h, NULL);
        if (f->mod) g_warm_fs0 = f; else free(f);
    }
    /* the jobs */
    WJob *jobs = NULL; int64_t nj = 0, cj = 0;
    #define WJ_ADD(k_, h_, g_, id_) do { if (nj == cj) jobs = realloc(jobs, (size_t)(cj = cj ? cj * 2 : 65536) * sizeof *jobs); jobs[nj].kind = (k_); jobs[nj].h = (h_); jobs[nj].g = (g_); jobs[nj].id = (id_); nj++; } while (0)
    for (int g = 0; g < g_nwfg; g++)                /* shape by shape: the most used shapes come first in pipes.bin */
        for (int i = 0; i < nfs; i++) WJ_ADD(1, fsh[i], g, warm_hash(&g_wfg[g].sig, 8, fsh[i] * 3 + 1));
    int64_t nfj = nj;
    if (g_nwfg) {   StageRec r;
        for (int i = 0; i < nvs; i++) {
            if (!stage_rec_read(0, vsh[i], &r)) continue;
            VStage st; memset(&st, 0, sizeof st); vstage_from_rec(&st, &r, vsh[i], VK_NULL_HANDLE);
            uint32_t ints = spv_int_inputs(r.spv);
            uint64_t seen[256]; int ns = 0;
            for (int l = 0; l < g_nwlay; l++) {     /* the layouts that differ in what this stage reads */
                uint64_t sg = 0xcbf29ce484222325ull; int ok = 1;
                for (int loc = 0; loc < 16; loc++) if (st.in_attr >> loc & 1) {
                    if (!g_wlay[l].fmt[loc]) { ok = 0; break; }
                    /* MoltenVK tells SPIRV-Cross of a vertex input only whether it is an 8- or 16-bit integer (and its sign:
                     * Metal converts no signedness); everything else Metal's vertex fetch does. 410,080 vertex jobs by the full
                     * class, a few per stage by this. */
                    int fc = fmt_class(g_wlay[l].fmt[loc]), vc = 0;
                    if (fc < 1000) { int b = (fc >> 2) & 3, k = fc & 3; if (b <= 1 && k) vc = 1 + b * 2 + (k - 1); }
                    /* Metal converts no integer format into a float input nor a float one into an integer input ("Cannot
                     * convert attribute from MTLAttributeFormatFloat4 to int4": the 210 left of the second run): such a
                     * layout is never drawn with this stage, so it is no job */
                    if (fc < 1000 && ((fc & 3) != 0) != ((ints >> loc & 1) != 0)) { ok = 0; break; }
                    sg = warm_hash(&loc, 4, sg); sg = warm_hash(&vc, 4, sg);
                }
                sg = warm_hash(&g_wlay[l].topo, 1, sg);
                if (!ok) continue;
                int d = 0; for (int q = 0; q < ns; q++) if (seen[q] == sg) { d = 1; break; }
                if (d || ns == 256) continue;
                seen[ns++] = sg;
                WJ_ADD(0, vsh[i], (uint32_t)l, warm_hash(&sg, 8, vsh[i] * 5 + 2));
            }
        }
    }
    /* what is done already, for this iOS build */
    int fresh = 1;
    {   FILE *f = fopen(vkc_file("warm_state.txt"), "rb"); char os[64] = ""; long long a1 = 0, a2 = 0;
        if (f) { if (fscanf(f, "%63s %lld %lld", os, &a1, &a2) >= 1 && !strcmp(os, warm_osver())) fresh = 0; fclose(f); } }
    if (fresh) remove(vkc_file("warm_jobs.bin"));
    {   FILE *f = fopen(vkc_file("warm_jobs.bin"), "rb"); uint64_t id;
        while (f && fread(&id, 8, 1, f) == 1) wdone_add(id);
        if (f) fclose(f); }
    {   FILE *f = fopen(vkc_file("warm_state.txt"), "wb"); if (f) { fprintf(f, "%s %lld -1\n", warm_osver(), (long long)nj); fclose(f); } }
    int64_t already = 0; for (int64_t i = 0; i < nj; i++) if (wdone_has(jobs[i].id)) already++;
    g_warm_total = nj; g_warm_i = already;
    printf("nvn_vk_warm: %lld compiles by Metal: %d fragment stages x %d output shapes = %lld, %d vertex stages with their layouts = %lld; %lld done before (iOS %s)\n",
           (long long)nj, nfs, g_nwfg, (long long)nfj, nvs, (long long)(nj - nfj), (long long)already, warm_osver());
    fflush(stdout);
    FILE *jf = fopen(vkc_file("warm_jobs.bin"), "ab");
    int64_t last_said = tk(), why[5] = {0}, done = already;
    WJob *failed = NULL; int64_t nfail = 0, cfail = 0;
    for (int64_t i = 0; i < nj && !g_warm_stop; i++) {
        if (wdone_has(jobs[i].id)) continue;
        int w = warm_job(&jobs[i]);
        if (w) { g_warm_fail++; why[w]++; if (nfail == cfail) failed = realloc(failed, (size_t)(cfail = cfail ? cfail * 2 : 256) * sizeof *failed); failed[nfail++] = jobs[i]; }
        else { wdone_add(jobs[i].id); if (jf) { fwrite(&jobs[i].id, 8, 1, jf); if ((done & 255) == 0) fflush(jf); } }
        g_warm_i = ++done;
        if ((double)(tk() - last_said) > 60.0 * (double)plat_qpf()) {
            last_said = tk();
            printf("nvn_vk_warm: %lld of %lld (%.0f s); failed so far: record %lld, SPIR-V %lld, partner %lld, pipeline %lld\n", (long long)done, (long long)nj, (double)(tk() - g_warm_t0) / (double)plat_qpf(), (long long)why[1], (long long)why[2], (long long)why[3], (long long)why[4]);
            fflush(stdout);
        }
    }
    int64_t left = -1;
    if (!g_warm_stop) {                             /* the end: every failure tried once more */
        int64_t why2[5] = {0}; left = 0;
        for (int64_t k = 0; k < nfail && !g_warm_stop; k++) {
            int w2 = warm_job(&failed[k]);
            if (w2) { left++; why2[w2]++; }
            else { wdone_add(failed[k].id); if (jf) fwrite(&failed[k].id, 8, 1, jf); }
        }
        if (g_warm_stop) left = -1;
        else printf("nvn_vk_warm: the %lld failures tried again: %lld still fail (record %lld, SPIR-V %lld, partner %lld, pipeline %lld)\n", (long long)nfail, (long long)left, (long long)why2[1], (long long)why2[2], (long long)why2[3], (long long)why2[4]);
    }
    if (jf) fclose(jf);
    int fin = !g_warm_stop;
    {   FILE *f = fopen(vkc_file("warm_state.txt"), "wb"); if (f) { fprintf(f, "%s %lld %lld\n", warm_osver(), (long long)nj, fin ? (long long)left : -1LL); fclose(f); } }
    g_warm_left = left;
    printf("nvn_vk_warm: %s: %lld of %lld compiles, %lld failures in the pass, %lld left after the retry, %.0f s\n", fin ? "FINISHED" : "stopped", (long long)done, (long long)nj, (long long)g_warm_fail, (long long)left, (double)(tk() - g_warm_t0) / (double)plat_qpf());
    fflush(stdout);
    free(fsh); free(vsh); free(jobs); free(failed);
    g_warm_run = 0;
}
/* the Recomp menu (ios_menu.m, ios_app.m) */
void nvn_vk_warm_begin(void) {
    if (g_warm_run) return;
    g_warm_stop = 0; g_warm_run = 1; g_warm_fail = 0; g_warm_i = 0; g_warm_total = 0; g_warm_t0 = tk();
    plat_thread_start(warm_main, NULL, 8u << 20, "shader prep");
}
void nvn_vk_warm_stop(void) { g_warm_stop = 1; }
int nvn_vk_warm_state(long long *done, long long *total) {      /* 1 running; *done / *total */
    *done = g_warm_i; *total = g_warm_total;
    return g_warm_run;
}
int nvn_vk_warm_finished(void) {                   /* 1: every job done for this iOS build, none failed */
    FILE *f = fopen(vkc_file("warm_state.txt"), "rb"); char os[64] = ""; long long nj = 0, left = -1; int ok = 0;
    if (f) { if (fscanf(f, "%63s %lld %lld", os, &nj, &left) == 3 && !strcmp(os, warm_osver()) && nj > 0 && left == 0) ok = 1; fclose(f); }
    return ok;
}
long long nvn_vk_warm_left(void) { return g_warm_left; }      /* failures left after the last run's retry (-1: not known) */
#endif

/* ---- prediction: pass signatures seen so far, and the stage pairs the game handed over */
typedef struct { PKey k; int uses; } Sig;          /* k with vs = fs = 0, triangles, no sample shading */
typedef struct PairRec { VStage *vs, *fs; uint8_t drawn, npred, sshade; int16_t cont; uint64_t sigs, used; struct PairRec *next, *all; } PairRec;      /* cont: 1 + index of the shader container the pair was found in (session 6), used: the pass signatures draws used it with */
static Sig g_sig[64];
static int g_nsig, g_predict;
static PairRec *g_pair_tab[1024], *g_pair_all;
static PairRec *pair_get(VStage *vs, VStage *fs) {                 /* g_sh_lock held */
    unsigned h = (vs->id * 2654435761u ^ (fs ? fs->id * 40503u : 0)) & 1023;
    PairRec *r;
    for (r = g_pair_tab[h]; r; r = r->next) if (r->vs == vs && r->fs == fs) return r;
    r = calloc(1, sizeof *r);
    r->vs = vs; r->fs = fs; r->next = g_pair_tab[h]; g_pair_tab[h] = r; r->all = g_pair_all; g_pair_all = r;
    return r;
}
static int sig_note(const PKey *k, int *idx) {     /* g_sh_lock held: the index of the signature when it is NEW, else -1; *idx: its index either way (-1: table full) */
    PKey s = *k;
    s.vs = s.fs = 0; s.topo_class = 2; s.sshade = 0;
    for (int i = 0; i < g_nsig; i++) if (!memcmp(&g_sig[i].k, &s, sizeof s)) { g_sig[i].uses++; *idx = i; return -1; }
    *idx = -1;
    if (g_nsig == 64) return -1;
    g_sig[g_nsig].k = s; g_sig[g_nsig].uses = 1;
    *idx = g_nsig;
    return g_nsig++;
}
static void cont_learn(PairRec *pr);
static void gpl_shared_vs(VStage *vs);
/* ---- the job queue of the workers */
typedef struct Job { struct Job *next; int kind, sshade, cont, has[3], prep; /* prep (session 10): a variation of the preparation (queue g_pq) */ Pipe *pipe; VStage *lvs, *lfs; /* kind 5 (session 9): the pair library of these two stages */ PKey k; uint32_t key0[4], key1[4]; SSrc src[3]; uint64_t cbase, csize, cobase; /* kind 4 (session 7): a copy of a container to walk, its size, the address it was copied from */ uint8_t data[1]; } Job;      /* kind: 0 a program handed over, 1 one pipeline, 2 the stages and the pipeline of a draw the look-ahead met */
/* SMO debug aid: what each worker is doing now (printed when the loading barrier times out) */
static struct { volatile int32_t kind; volatile int32_t serial; volatile int64_t t0; volatile uint32_t tid; } g_wk[64];
static volatile int32_t g_wk_n;
static Job *g_jq_head, *g_jq_tail, *g_bq_head, *g_bq_tail;      /* g_bq: the background queue (container scan, session 6): taken only when g_jq is empty */
static int64_t g_jq_queued, g_jq_done, g_bq_queued, g_bq_done;
/* Session 10, the PREPARATION queue: every variation of every container of the game's data (prep_main, end of this file).
 * A worker takes from it only when the two queues above are empty, so whatever the game itself hands over or announces
 * (a fight's containers, at its loading screen) always goes first; nobody waits for this queue (not the barrier, not a
 * caller of nvnProgramSetShaders). */
static Job *g_pq_head, *g_pq_tail;
static int64_t g_pq_queued, g_pq_done, g_pq_running;
static int g_prep_state, g_prep_fight_cap = 0 /* run s10n2: 4 workers at the lowest priority compiling libraries during the fight = 35 frames per second (the render thread in "present": the driver), so the preparation PAUSES near a fight */, g_prep_cap = 8, g_prep_keep = 0;     /* state: 0 not started, 1 running, 2 finished, 3 no container source, 4 done by an earlier run; caps: workers on this queue at a time (in a fight / otherwise: the others stay free, at normal priority, for what the game hands over; run s10n1 had all 16 on it at low priority on a busy PC and the game's own programs waited 101 s); keep: the first n containers are made INTO MEMORY (stage + library stay), the rest into the cache only */
static plat_thread *g_prep_thread;
static int64_t g_pk_queued, g_pk_done, g_bar_keep_n, g_bar_keep_tk;      /* the jobs of the containers made into memory (prep == 1) */
static volatile int32_t g_prep_urgent;                /* a loading screen waits for them: every worker, normal priority */
static int64_t g_prep_t0, g_prep_t1, g_prep_vars, g_prep_fight_frames, g_boosts;
static int g_prep_nfiles, g_prep_read, g_prep_bad;
static void prep_start(void);
static void prep_line(const char *what);
static void job_push_prep(Job *j) {                /* g_sh_lock held; j->prep set by the caller: 1 into memory, 2 into the cache only */
    j->next = NULL;
    if (j->prep == 1) g_pk_queued++;
    if (g_pq_tail) g_pq_tail->next = j; else g_pq_head = j;
    g_pq_tail = j; g_pq_queued++;
    plat_cond_signal(&g_jq_cv);
}
static void job_push_bg(Job *j) {                  /* g_sh_lock held */
    j->next = NULL;
    if (g_bq_tail) g_bq_tail->next = j; else g_bq_head = j;
    g_bq_tail = j; g_bq_queued++;
    plat_cond_signal(&g_jq_cv);
}
static void job_push_front(Job *j);
static void job_copy_src(Job *j, uint8_t **d, int i, const SSrc *s);
static void skip_queue_stage(const SSrc *src, const uint32_t *key, uint32_t fo) {      /* render thread, no lock held: the stage a skipped draw needs, to the front of the workers' queue (once) */
    static uint64_t asked[2048]; static int nasked;
    uint64_t id = fnv(fnv(ssrc_hb(src), key, 16), &fo, 4) ^ (uint64_t)src->stage;
    for (int i = 0; i < nasked; i++) if (asked[i] == id) return;
    if (nasked < 2048) asked[nasked++] = id;
    Job *j = calloc(1, sizeof *j + (size_t)src->code_len + src->cdata_size + 16);
    uint8_t *d = j->data;
    j->kind = 7; j->sshade = (int)fo; memcpy(j->key1, key, 16);
    job_copy_src(j, &d, 1, src);
    plat_mutex_lock(&g_sh_lock);
    job_push_front(j);
    plat_mutex_unlock(&g_sh_lock);
}
static void gpl_opt_push(Pipe *p) { Job *j = calloc(1, sizeof *j); j->kind = 6; j->pipe = p; g_gpl_opt_q++; job_push_bg(j); }
static int g_m4_on, g_m4_quit, g_scan_on;
static int64_t g_scan_jobs, g_scan_pipes, g_cs_pairs;
static volatile int32_t g_in_fight;
static struct { int w, h, ncol, cf, df, lv; long long n, fight, first; } g_rtlog[256];      /* SMO_VK_RTLOG=1: render-target sizes (nvn_vk_draw.c, where a pass begins) */
static int g_rtlog_n;
static int g_ncont, g_cscan, g_cscan_log, g_cpredict, g_game_tables = 1;     /* the container scan (end of this file) */
static int64_t g_cs_scans, g_cs_vars, g_cs_jobs, g_cs_tk, g_cs_pred, g_cs_bytes;
static int64_t g_cs_neg_hit, g_cs_neg_ext, g_cs_search, g_cs_gaveup;      /* session 8: the container search's negative intervals and time budget */
static uint64_t g_cscan_reach = 64, g_cscan_step = 0x1000;    /* MB searched below a control section for the header of its container, and the alignment a header is looked for at (SMO_VK_CSCAN_STEP) */
static void job_push(Job *j) {                     /* g_sh_lock held */
    j->next = NULL;
    if (g_jq_tail) g_jq_tail->next = j; else g_jq_head = j;
    g_jq_tail = j; g_jq_queued++;
    plat_cond_signal(&g_jq_cv);
}
static void job_push_front(Job *j) {               /* g_sh_lock held: needed by the batch about to be replayed */
    j->next = g_jq_head;
    g_jq_head = j;
    if (!g_jq_tail) g_jq_tail = j;
    g_jq_queued++;
    plat_cond_signal(&g_jq_cv);
}
static void job_copy_src(Job *j, uint8_t **d, int i, const SSrc *s) {
    j->has[i] = 1; j->src[i] = *s;
    memcpy(*d, s->code, (size_t)s->code_len); j->src[i].code = *d; *d += (s->code_len + 7) & ~7;
    if (s->cdata) { memcpy(*d, s->cdata, s->cdata_size); j->src[i].cdata = *d; *d += (s->cdata_size + 7) & ~7u; }
}
/* g_sh_lock held: queues the pipeline of this pair for signature i, unless the pair was already drawn, has had its three
 * predictions, or the pipeline exists. */
/* Android port, SMO_VK_CPREDICT (default 0 on Android): pipelines made ahead for the pass signatures a program has not
 * been drawn with yet (predict_pair, cont_predict). With Turnip (extended dynamic state 3) the container scan predicted
 * 44,845 pipelines on a Galaxy S24 Ultra: 77% of the CPU went to the driver's shader compiler, the phone throttled, and
 * Vulkan memory grew past 1.8 GB. On a phone a pipeline is made when a draw needs it, and those of earlier runs
 * (pipes.bin) at the start. */
static int cpredict_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SMO_VK_CPREDICT");
#if defined(__ANDROID__) || defined(SMO_IOS)
        on = e ? atoi(e) != 0 : 0;
#else
        on = e ? atoi(e) != 0 : 1;
#endif
    }
    return on;
}
static void predict_pair(PairRec *pr, int i) {
    if (!cpredict_on()) return;
    if (!D.has_vids) return;                      /* the key holds the vertex layout, which a signature does not know */
    if (pr->drawn || pr->npred >= 3 || (pr->sigs >> i & 1)) return;
    PKey k = g_sig[i].k;
    k.vs = pr->vs->id; k.fs = pr->fs ? pr->fs->id : 0; k.sshade = pr->fs ? pr->sshade : 0;
    uint64_t h = PK_HASH(&k);
    pr->sigs |= 1ull << i;
    if (pipe_find(&k, h)) return;
    pr->npred++;
    Job *j = calloc(1, sizeof *j);
    j->kind = 1; j->pipe = pipe_new(&k, pr->vs, pr->fs, h, 0); j->pipe->predicted = 1;
    g_pred_made++;
    job_push(j);
}
/* Render thread, at a draw: the pipeline of the key; made here, or waited for, when it is not ready (the frame is late). */
static Pipe *pipe_get(const PKey *k, VStage *vs, VStage *fs) {
    uint64_t h = PK_HASH(k);
    int mine = 0, waited = 0;
    int64_t t0 = 0;
    plat_mutex_lock(&g_sh_lock);
    Pipe *p = pipe_find(k, h);
    int was_queued = 0;
    /* iOS port: only a draw into a target with depth (the 3D scene) is left out; one without (the post effects, full-screen
     * composites, fades, the layouts) waits for its pipeline. Turning the camera left a full-screen pass out and the frame
     * came out black (log of 2026-11-30, 1355 draws left out). */
#ifdef SMO_IOS
    int skippable = k->dfmt != 0;
#else
    int skippable = 1;
#endif
    if (skippable && skip_active() && !(p && p->state == 2)) {  /* shader_wait = skip: a pipeline that is not there is made by a worker; ready stage libraries are linked here (microseconds) */
        int libs_ready = D.has_gpl && gpl_sep() && !k->sshade && (fs ? vs->lib_state == 2 && fs->lib_state == 2 : vs->lib2_state == 2);
        if (!(libs_ready && (!p || p->state == 0))) {
            if (!p) { Job *j = calloc(1, sizeof *j); j->kind = 1; j->pipe = pipe_new(k, vs, fs, h, 0); job_push_front(j); }
            plat_mutex_unlock(&g_sh_lock);
            skip_note(1, vs->hb, fs ? fs->hb : 0);
            return NULL;
        }
    }
    if (!p) { p = pipe_new(k, vs, fs, h, 1); mine = 1; }
    else if (p->state == 0) { p->state = 1; mine = 1; was_queued = 1; }          /* queued, no worker has begun: made here rather than waited for behind the queue */
    else if (p->state == 1) { waited = 1; t0 = tk(); while (p->state < 2) WD_SLEEP(&g_sh_cv, &g_sh_lock, PLAT_INFINITE); }
    if (!p->used) {
        int idx, i = sig_note(k, &idx);
        PairRec *pr0 = pair_get(vs, fs);
        pr0->drawn = 1;
        if (idx >= 0) { pr0->used |= 1ull << idx; cont_learn(pr0); }
        if (D.has_gpl && !gpl_sep() && fs && fs->fragonly) gpl_shared_vs(vs);
        if (i >= 0 && g_predict) for (PairRec *pr = g_pair_all; pr; pr = pr->all) predict_pair(pr, i);      /* a pass signature never seen: the pairs not yet drawn get it now, on the workers */
    }
    plat_mutex_unlock(&g_sh_lock);
    if (waited) {
        int64_t dt = tk() - t0; hold_note(H_PIPE_WAIT, dt); g_tm[5] += dt;
        /* session 11: the line session 10 lacked (its "0 holds in fight frames" could not see these) */
        if (holdlog_on()) { plat_li fq; ((fq).QuadPart = plat_qpf()); printf("nvn_vk_hold: frame %lld (%s): PIPELINE waited for (a worker was making it), %.2f ms: vertex code %016llx (key %x %x %x %x, forced outputs %x), fragment code %016llx, topology class %d, %d colour (format %d), depth %d; made %s\n",
                                 (long long)nvn_front_frame_next(), g_in_fight ? "fight" : "no fight", (double)dt * 1000.0 / (double)fq.QuadPart, (unsigned long long)vs->hb, vs->key[0], vs->key[1], vs->key[2], vs->key[3], vs->fo, (unsigned long long)(fs ? fs->hb : 0),
                                 k->topo_class, k->ncolor, k->cfmt[0], k->dfmt, !D.has_gpl ? "whole (no libraries)" : p->lib_how == 0 ? "by a link of ready stage libraries" : "with a library compiled for it"); }
    }
    if (mine) {
        t0 = tk();
        g_render_tid = plat_tid();
        double ms = pipe_build(p);
        int64_t dt = tk() - t0;
        g_tm[5] += dt;
        if (!(D.has_gpl && p->lib_how == 0)) { hold_note(H_PIPE_DRAW, dt); g_pipe_miss++; }      /* session 9: a link of ready libraries is not a hold (counted on its own: "linked at a draw") */
        if (holdlog_on() && !(D.has_gpl && p->lib_how == 0)) printf("nvn_vk_hold: frame %lld (%s): PIPELINE made at the draw, %.2f ms: vertex code %016llx (variant key %x %x %x %x, forced outputs %x), fragment code %016llx, topology class %d, %d colour (format %d), depth %d, samples %d; it was %s\n",
                                 (long long)nvn_front_frame_next(), g_in_fight ? "fight" : "no fight", ms, (unsigned long long)vs->hb, vs->key[0], vs->key[1], vs->key[2], vs->key[3], vs->fo, (unsigned long long)(fs ? fs->hb : 0),
                                 k->topo_class, k->ncolor, k->cfmt[0], k->dfmt, k->samples, was_queued ? "queued for a worker that had not begun" : "not known to anyone (no record, no prediction)");
        if (D.debug) printf("nvn_vk: pipeline made at a draw (%lld): stages %u/%u, class %d, %d colour (format %d), depth %d, samples %d: %.1f ms\n", (long long)g_pipe_miss, k->vs, k->fs, k->topo_class, k->ncolor, k->cfmt[0], k->dfmt, k->samples, ms);
    }
    if (!p->used) {
        p->used = 1;
        if (p->predicted && !mine) g_pred_used++;
        if (!p->recorded) { piperec_append(k, vs, fs, 0); p->recorded = 1; }
    }
    return p;
}
/* SMO: a pipeline with a geometry stage (only the lightning effects of the game have one: three geometry stages in all). Render
 * thread: made at its first draw, whole (no libraries), and kept in a list of its own: not in pipes.bin, not predicted, as the
 * workers are never handed a program with a geometry stage (nvn_vk_program_set). The key is the draw's plus the geometry
 * variant, which holds the draw's primitive class. */
typedef struct GsPipe { PKey k; uint32_t gs; Pipe *p; struct GsPipe *next; } GsPipe;
static GsPipe *g_gspipes;
static int64_t g_gs_draws, g_gs_pipes;
static Pipe *gs_pipe_get(const PKey *k, VStage *vs, VStage *gs, VStage *fs) {
    static int dbg = -1;                           /* SMO_VK_GS_DEBUG=3: these draws in magenta, without the depth test (draw_prepare) */
    if (dbg < 0 && (dbg = gs_dbg_mode() == 3) != 0) {
        uint64_t h;
        g_gs_dbg_fs = module_from_glsl(1, "#version 460\nlayout(location = 0) out vec4 o0;\nvoid main() { o0 = vec4(200.0, 0.0, 200.0, 1.0); }\n", "geometry stage debug", &h, NULL);
    }
    for (GsPipe *q = g_gspipes; q; q = q->next) if (q->gs == gs->id && !memcmp(&q->k, k, sizeof *k)) return q->p;
    GsPipe *q = calloc(1, sizeof *q);
    Pipe *p = calloc(1, sizeof *p);
    q->k = *k; q->gs = gs->id; q->p = p;
    p->k = *k; p->vs = vs; p->fs = fs; p->gs = gs; p->state = 1; p->used = 1;
    int64_t t0 = tk();
    g_render_tid = plat_tid();
    double ms = pipe_build(p);
    hold_note(H_PIPE_DRAW, tk() - t0); g_pipe_miss++; g_gs_pipes++;
    printf("nvn_vk: pipeline with a geometry stage made at a draw: stages %u/%u/%u (geometry code %016llx, %d bytes, primitive class %d), %d colour (format %d), depth %d, samples %d: %.1f ms\n",
           k->vs, gs->id, k->fs, (unsigned long long)gs->hb, gs->code_len, gs->gprim, k->ncolor, k->cfmt[0], k->dfmt, k->samples, ms);
    q->next = g_gspipes; g_gspipes = q;
    return p;
}
/* Any thread: the compute pipeline of a stage. Returns 1 when this call made it, 2 when it waited for another thread, 0 when it was there. */
static int compute_pipe_ensure(VStage *v) {
    int how = 0;
    if (v->cp_state == 2) return 0;
    plat_mutex_lock(&g_sh_lock);
    if (v->cp_state == 0) { v->cp_state = 1; how = 1; }
    else if (v->cp_state == 1) { how = 2; while (v->cp_state < 2) WD_SLEEP(&g_sh_cv, &g_sh_lock, PLAT_INFINITE); }
    plat_mutex_unlock(&g_sh_lock);
    if (how == 1) {
        compute_pipe_make(v);
        plat_mutex_lock(&g_sh_lock);
        v->cp_state = 2;
        plat_cond_broadcast(&g_sh_cv);
        plat_mutex_unlock(&g_sh_lock);
    }
    return how;
}

/* ---------------------------------------------------------------- the workers */
static plat_thread *g_pw_thread[16];
static plat_event *g_pw_gate;
/* Session 10: the render thread is about to wait for something a worker is making, and that worker may be a preparation
 * job at the lowest priority: every worker back to normal priority (each sets its own again at its next job). */
static int g_pw_nthread;
static void workers_boost(void) {
    if (g_offline || plat_tid() != g_render_tid) return;
    for (int i = 0; i < g_pw_nthread; i++) if (g_pw_thread[i]) plat_thread_set_priority(g_pw_thread[i], PLAT_PRIO_NORMAL);
    g_boosts++;
}
static int g_pw_nthread, g_pw_n, g_pw_waited;
typedef struct { uint32_t magic, compute; uint64_t vs_h, fs_h; PKey k; } PipeRecIn;
static PipeRec *g_pw_rec;
static volatile int32_t g_pw_next, g_pw_left;
static int64_t g_pw_t0, g_pw_t1;
/* Android port, GameActivity's loading screen: the pipelines made ahead so far, of how many; 1 once they are all made */
int nvn_vk_load_progress(long long *done, long long *total) {
    int n = g_pw_n, next = g_pw_next;
    *total = n; *done = next < n ? next : n;
    return g_pw_t0 != 0 && g_pw_left == 0;
}
static char g_pcache_path[160];
static VStage *pw_stage(int s, uint64_t vh) {      /* g_sh_lock held: a variant named by pipes.bin, from its record */
    StageRec r;
    VkShaderModule mod;
    for (VStage *v = g_vh[vh & 4095]; v; v = v->next_h) if (v->h == vh && v->stage == s) return v;
    if (!stage_rec_read(s, vh, &r) || !(mod = module_from_spv(r.spv))) return NULL;
    VStage *v = vstage_new(r.hb, s, r.code_len, r.key, r.fo);
    vstage_from_rec(v, &r, vh, mod);
    v->next_h = g_vh[vh & 4095]; g_vh[vh & 4095] = v; v->state = 2;
    plat_atomic_inc(&R.modules); plat_atomic_inc(&g_pw_stages);
    return v;
}
/* A worker that is about to make a vertex stage gives the fragment stage of the same program to another worker first
 * (kind 3), so that a program created in the middle of a fight costs the longer of the two stages, not their sum. */
static void spawn_stage(const SSrc *src, const uint32_t *key) {
    Job *j = calloc(1, sizeof *j + (size_t)src->code_len + src->cdata_size + 16);
    uint8_t *d = j->data;
    j->kind = 3; memcpy(j->key1, key, 16);
    job_copy_src(j, &d, 1, src);
    plat_mutex_lock(&g_sh_lock);
    job_push_front(j);
    plat_mutex_unlock(&g_sh_lock);
}
/* ---- Session 9: pairs nobody announces. A program without a vertex stage (session 8, SMO_VK_FRAGONLY) is drawn with the
 * vertex stage of ANOTHER program, so its pair is only known at the draw. The vertex stages used that way are few (one
 * screen-quad stage made 13 of the 26 unknown pipelines of run s8n1): every vertex stage ever drawn with such a fragment
 * stage is remembered ("shared"), and the pair library of shared vertex stage x fragment stage without a program of its own
 * is made by the workers (background queue) as soon as both are known. */
static VStage *g_fo[8192], *g_shvs[64];
static int g_nfo, g_nshvs;
static int64_t g_gpl_cross;
/* SMO_VK_GPL_CROSS: 0 no such pairs are made ahead; 1 (default) only where the fragment stage reads EXACTLY what the vertex
 * stage writes; 2 wherever the draw would take this vertex variant (run s9gn1: 3,906 such fragment stages x 21 shared vertex
 * stages = 37,059 libraries asked for, 17,693 compiled in 1,216 s of worker time: the workers were busy through the whole
 * fight and the run was WORSE than without libraries: 82 holds, 5.8 s). */
static int gpl_cross_mode(void) { static int m = -1; if (m < 0) m = getenv("SMO_VK_GPL_CROSS") ? atoi(getenv("SMO_VK_GPL_CROSS")) : 1; return m; }
static int gpl_pair_fits(const VStage *vs, const VStage *fs) {
    if (gpl_cross_mode() == 1) return !vs->fo && fs->in_attr == vs->out_attr;
    return (fs->in_attr & ~(vs->out_attr & ~vs->fo)) == vs->fo;      /* the draw takes the vertex variant whose forced outputs are exactly the fragment inputs the code does not write */
}
static void gpl_cross_push(VStage *vs, VStage *fs) {       /* g_sh_lock held */
    if (!gpl_cross_mode() || !gpl_pair_fits(vs, fs)) return;
    Job *j = calloc(1, sizeof *j);
    j->kind = 5; j->lvs = vs; j->lfs = fs;
    g_gpl_cross++;
    job_push_bg(j);
}
static void gpl_fo_made(VStage *v) {               /* a worker: the fragment stage of a program without a vertex stage is ready */
    if (!D.has_gpl) return;
    plat_mutex_lock(&g_sh_lock);
    if (!v->fragonly && g_nfo < 8192) { v->fragonly = 1; g_fo[g_nfo++] = v; for (int i = 0; i < g_nshvs; i++) gpl_cross_push(g_shvs[i], v); }
    plat_mutex_unlock(&g_sh_lock);
}
static void gpl_shared_vs(VStage *vs) {            /* g_sh_lock held, render thread: vs was drawn with a fragment stage of a program without a vertex stage */
    for (int i = 0; i < g_nshvs; i++) if (g_shvs[i] == vs) return;
    if (g_nshvs == 64) return;
    g_shvs[g_nshvs++] = vs;
    for (int i = 0; i < g_nfo; i++) gpl_cross_push(vs, g_fo[i]);
}
static void spawn_stage_fo(const SSrc *src, const uint32_t *key) {      /* as spawn_stage, marked: the stage of a program without a vertex stage */
    Job *j = calloc(1, sizeof *j + (size_t)src->code_len + src->cdata_size + 16);
    uint8_t *d = j->data;
    j->kind = 3; j->cont = -7; memcpy(j->key1, key, 16);
    job_copy_src(j, &d, 1, src);
    plat_mutex_lock(&g_sh_lock);
    job_push_front(j);
    plat_mutex_unlock(&g_sh_lock);
}
/* The barrier (session 9): a frame that is a loading screen (at most 60 draws) is not presented while the workers still have
 * a queued stage, pair library or pipeline: the game leaves its loading screen only when everything handed over is ready.
 * On by default with pipeline libraries (SMO_VK_BARRIER=0 / =1 forces it). Time-out 20 s, logged loudly. */
static int64_t g_bar_n, g_bar_tk, g_bar_max, g_bar_timeout;
static void wd_dump(double stall_s, int64_t tries_since);     /* nvn_vk_wd.c */
/* 0.4.1, THE PIPELINE CACHE SAVED IN LOADING SCREENS ON EVERY PHONE: during play the live cache was only read out by m4_barrier's
 * held loading screen, which runs on the stage-library path only (most phones: "pipeline libraries in use: no"), and when the
 * game is left or goes to the background (GameActivity). A tester's Xiaomi (Turnip) played 16 minutes after a reinstall, the
 * system ended the app right after "the window went away", and every pipeline of the session was lost (the next start read
 * 0 KB). Now the render thread writes it in a loading screen: 30 frames in a row with at most 60 draws (m4_barrier's rule for
 * a loading screen), no fight in the last 600 frames, frame 300 on, at least 50 pipelines made since the last save and at
 * least 60 s since this point last wrote. Never during play. SMO_VK_QUIET_SAVE=0: as before. */
static int64_t g_pcsave_pipes = -1, g_qs_last_tk;
static int g_qs_run;
static void m4_quiet_save(int64_t frame, int64_t draws) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("SMO_VK_QUIET_SAVE"); on = !(e && !atoi(e)); }
    if (!on || !g_pcache) return;
    if (g_pcsave_pipes < 0) g_pcsave_pipes = (int64_t)R.pipelines;      /* what the start already had (made ahead from the list) */
    if (draws > 60 || frame < 300 || fight_recent()) { g_qs_run = 0; return; }
    if (++g_qs_run < 30 || (int64_t)R.pipelines - g_pcsave_pipes < 50) return;
    plat_li fq; fq.QuadPart = plat_qpf();
    if (g_qs_last_tk && tk() - g_qs_last_tk < fq.QuadPart * 60) return;
    g_qs_last_tk = tk(); g_qs_run = 0;
    printf("nvn_vk: pipeline cache: %lld pipelines made since the last save, written in this loading screen (frame %lld)\n", (long long)((int64_t)R.pipelines - g_pcsave_pipes), (long long)frame);
    g_pcsave_pipes = (int64_t)R.pipelines;
    pcache_save_at(1, plat_atomic_xchg(&g_pcsave_want, 0));      /* the first-start marker only when the preparation has finished */
}
static void m4_barrier(int64_t frame, int64_t draws) {
    static int on = -1;
    int want_dump = 0;
    if (on < 0) { const char *e = getenv("SMO_VK_BARRIER"); on = e ? atoi(e) != 0 : D.has_gpl && vk_gpl_mode() >= 2; }      /* Android port: the barrier belongs to the stage-library path */
    if (!on || draws > 60 || !g_pw_nthread) return;
    int save = 0;
    plat_mutex_lock(&g_sh_lock);
    if (g_jq_queued != g_jq_done || g_bq_queued != g_bq_done) {
        int64_t t0 = tk();
        plat_li fq; ((fq).QuadPart = plat_qpf());
        /* session 10: a loading screen that waits for the workers anyway (after the boot: frame 300 on) also waits for the
         * part of the preparation that is made into memory (the largest container: the one a fight hands over at "GO"), and
         * while it waits that part has every worker at normal priority */
        int keep = frame >= 300 && g_pk_queued != g_pk_done;
        if (keep) { g_prep_urgent = 1; g_bar_keep_n++; plat_cond_broadcast(&g_jq_cv); }
        int64_t d0 = g_jq_done + g_bq_done, tlast = t0;
        while ((g_jq_queued != g_jq_done || g_bq_queued != g_bq_done || (keep && g_pk_queued != g_pk_done)) && tk() - t0 < 20 * fq.QuadPart) {
            WD_SLEEP(&g_sh_cv, &g_sh_lock, 20);
            if (tk() - t0 > fq.QuadPart * 15 / 100 && tk() - tlast > fq.QuadPart / 10) {      /* session 11: held longer than 150 ms: the same picture again, with the progress bar, ten times a second */
                int64_t tot = g_jq_queued + g_bq_queued - d0, dn = g_jq_done + g_bq_done - d0;
                tlast = tk();
                plat_mutex_unlock(&g_sh_lock);
                present_progress(tot > 0 ? (float)dn / (float)tot : 0.0f);
                plat_mutex_lock(&g_sh_lock);
            }
        }
        g_prep_urgent = 0;
        int64_t dt = tk() - t0;
        if (keep) { g_bar_keep_tk += dt; printf("nvn_vk_barrier: frame %lld: the loading screen also waited for the preparation's containers kept in memory (%.0f ms in all for this frame)\n", (long long)frame, (double)dt * 1000.0 / (double)fq.QuadPart); }
        g_bar_n++; g_bar_tk += dt; if (dt > g_bar_max) g_bar_max = dt;
        if (g_jq_queued != g_jq_done || g_bq_queued != g_bq_done) {
            static int nrep;
            if (nrep == 0 && getenv("SMO_VK_BARRIER_DUMP")) want_dump = 1;      /* SMO debug aid: every thread's call stack, once (the watchdog's report) */
            if (nrep++ < 2) for (int w = 0; w < g_wk_n && w < 64; w++) if (g_wk[w].kind >= 0)
                printf("nvn_vk_barrier:   worker %d (thread %lu) busy for %.1f s with job kind %ld (queue %ld) of program #%ld\n", w, (unsigned long)g_wk[w].tid,
                       (double)(tk() - g_wk[w].t0) / (double)fq.QuadPart, (long)(g_wk[w].kind / 10), (long)(g_wk[w].kind % 10), (long)g_wk[w].serial);
        }
        if (g_jq_queued != g_jq_done || g_bq_queued != g_bq_done) { g_bar_timeout++; printf("nvn_vk_barrier: TIME-OUT at frame %lld: after 20 s the workers still have %lld + %lld jobs: the frame is presented, pipelines may be made at a draw\n", (long long)frame, (long long)(g_jq_queued - g_jq_done), (long long)(g_bq_queued - g_bq_done)); }
        else if (dt * 10 > fq.QuadPart) printf("nvn_vk_barrier: frame %lld (a loading screen: %lld draws) was held %.0f ms until the workers had finished every queued stage and pipeline\n", (long long)frame, (long long)draws, (double)dt * 1000.0 / (double)fq.QuadPart);
        save = g_pcsave_want && frame >= 300 && !fight_recent();
    }
    plat_mutex_unlock(&g_sh_lock);
    if (want_dump) wd_dump(20.0, 0);
    /* session 12: the one place where the live pipeline cache is read out while the game runs: this thread, in a loading screen it holds anyway */
    if (save && plat_atomic_xchg(&g_pcsave_want, 0)) pcache_save_at(1, 1);
}
/* Session 7. The variants of one code that only a draw decides (integer vertex attributes, integer textures, vertex outputs
 * forced by the fragment stage of the draw) are listed in the code's .var file by the run that first needed them. Here,
 * when the program is handed over (loading), each listed variant is made from its record, so the draw finds it. */
static void variants_known(const SSrc *src, uint64_t hb) {
    char path[300];
    VarRec e[32];
    int n, how;
    if (!var_index_has(src->stage, hb)) return;
    snprintf(path, sizeof path, "%s/stage/%d_%016llx.var", vkc_dir(), src->stage, (unsigned long long)hb);
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    n = (int)fread(e, sizeof e[0], 32, fp);
    fclose(fp);
    for (int i = 0; i < n; i++) {
        if (e[i].magic != STAGEREC_MAGIC || !(e[i].key[0] | e[i].key[1] | e[i].key[2] | e[i].key[3] | e[i].fo)) continue;
        stage_ensure(src, hb, e[i].key, e[i].fo, &how);
        if (how == 1) { plat_atomic_inc(&g_w_stages); plat_atomic_inc(&g_var_known); }
    }
}
static int g_pix_ready;
static int64_t g_pix_ambiguous;
static uint8_t g_pix_announced[1024];
static int pix_find(uint64_t hb, int *files);
static void pix_announce(int f, int why);
static void job_prog(Job *j) {
    static const uint32_t zero[4];
    int how;
    plat_atomic_inc(&g_w_progs);
    if (!j->prep && g_pix_ready) {                 /* session 10: a program of a container of the game's data: the whole container is announced */
        uint64_t hk[3] = {0, 0, 0};
        int files[4], nf;
        for (int i = 0; i < 3; i++) if (j->has[i]) hk[i] = ssrc_hb(&j->src[i]);
        nf = pix_find(fnv(0xcbf29ce484222325ULL, hk, sizeof hk), files);
        /* only a variation that ONE file holds names its container (run s10n4: 6,693 of 24,042 index entries are variations
         * several files hold; announcing each holder made the title screen wait 15 s for 4,800 variations of containers nobody had loaded) */
        if (nf == 1 && !g_pix_announced[files[0]]) pix_announce(files[0], 1);
        else if (nf > 1) plat_atomic_inc(&g_pix_ambiguous);
    }
    if (j->has[0] && j->has[1] && !j->prep) spawn_stage(&j->src[1], zero);      /* the preparation puts nothing on the foreground queue */
    if (j->has[2]) {
        VStage *c = stage_ensure(&j->src[2], ssrc_hb(&j->src[2]), zero, 0, &how);
        if (how == 1) plat_atomic_inc(&g_w_stages);
        if (!g_offline && c->ok && !c->images && c->nsmp <= 32) compute_pipe_ensure(c);
    }
    if (!j->has[0]) return;
    uint64_t hv = ssrc_hb(&j->src[0]);
    VStage *vs = stage_ensure(&j->src[0], hv, zero, 0, &how), *fs = NULL;
    if (how == 1) plat_atomic_inc(&g_w_stages);
    if (j->has[1]) { fs = stage_ensure(&j->src[1], ssrc_hb(&j->src[1]), zero, 0, &how); if (how == 1) plat_atomic_inc(&g_w_stages); }
    if (!vs->ok || (fs && !fs->ok)) return;
    variants_known(&j->src[0], hv);                /* session 7: what earlier runs needed of this code at a draw */
    if (fs) variants_known(&j->src[1], fs->hb);
    if (fs && (fs->in_attr & ~vs->out_attr)) {    /* fragment inputs the vertex code never writes: the variant that declares them */
        vs = stage_ensure(&j->src[0], hv, zero, fs->in_attr & ~vs->out_attr, &how);
        if (how == 1) plat_atomic_inc(&g_w_stages);
        if (!vs->ok) return;
    }
    if (j->cont) {                                 /* found by the container scan: the pair belongs to that container */
        plat_mutex_lock(&g_sh_lock);
        PairRec *pc = pair_get(vs, fs);
        if (!pc->cont) { pc->cont = (int16_t)j->cont; g_cs_pairs++; }
        cont_learn(pc);
        plat_mutex_unlock(&g_sh_lock);
    }
    if (D.has_gpl && !g_offline && gpl_sep() && !(fs && j->sshade) && stage_fits_universal(vs) && (!fs || stage_fits_universal(fs))) { int lh; stagelib_ensure(vs, 0, &lh); if (fs) stagelib_ensure(fs, 0, &lh); else stagelib_ensure(vs, 1, &lh); }      /* SMO_VK_GPL=2: a library per stage (a program without a fragment stage: both forms of its vertex stage) */
    else
    if (D.has_gpl && !g_offline && !j->prep) { int lh; pairlib_ensure(vs, fs, 1, fs ? j->sshade : 0, &lh); }      /* session 9: the pair's shaders compiled now, without pass formats; a draw links */
    if (!g_predict || j->prep) return;
    plat_mutex_lock(&g_sh_lock);
    PairRec *pr = pair_get(vs, fs);
    pr->sshade = (uint8_t)j->sshade;
    for (int n = 0; n < 3 && !pr->drawn; n++) {    /* the three signatures most used so far */
        int best = -1;
        for (int i = 0; i < g_nsig; i++) if (!(pr->sigs >> i & 1) && (best < 0 || g_sig[i].uses > g_sig[best].uses)) best = i;
        if (best < 0) break;
        predict_pair(pr, best);
    }
    plat_mutex_unlock(&g_sh_lock);
}
static void job_draw(Job *j) {                     /* a draw the look-ahead met whose stages were not all made yet */
    int how;
    VStage *fs = NULL;
    if (j->has[1]) spawn_stage(&j->src[1], j->key1);
    uint64_t hv = ssrc_hb(&j->src[0]);
    VStage *vs = stage_ensure(&j->src[0], hv, j->key0, 0, &how);
    if (how == 1) plat_atomic_inc(&g_w_stages);
    if (j->has[1]) { fs = stage_ensure(&j->src[1], ssrc_hb(&j->src[1]), j->key1, 0, &how); if (how == 1) plat_atomic_inc(&g_w_stages); if (!fs->ok) return; }
    if (!vs->ok) return;
    if (fs && (fs->in_attr & ~vs->out_attr)) { vs = stage_ensure(&j->src[0], hv, j->key0, fs->in_attr & ~vs->out_attr, &how); if (how == 1) plat_atomic_inc(&g_w_stages); if (!vs->ok) return; }
    if (!D.has_eds3 || !D.has_vids) return;        /* the key holds blend state (or the vertex layout) the look-ahead does not follow */
    PKey k = j->k;
    k.vs = vs->id; k.fs = fs ? fs->id : 0;
    uint64_t h = PK_HASH(&k);
    int mine = 0;
    plat_mutex_lock(&g_sh_lock);
    Pipe *p = pipe_find(&k, h);
    if (!p) { p = pipe_new(&k, vs, fs, h, 1); mine = 1; } else if (p->state == 0) { p->state = 1; mine = 1; }
    plat_mutex_unlock(&g_sh_lock);
    if (mine) { pipe_build(p); plat_atomic_inc(&g_w_pipes); }
}
static int cont_walk(uint64_t base, uint64_t size, int tag, int *njobs, uint64_t obase);
static int64_t g_cs_vars, g_cs_jobs, g_cs_tk;
/* ---- Session 10: the INDEX of the game's containers (made by the preparation thread in the first seconds of a run, no
 * translation: hashing only). Every stage code of every container file -> its file; and the first 1024 bytes of each file's
 * lowest graphics code -> its file. With it a container is ANNOUNCED whole (its file read from disk, every variation queued
 * for the workers, the loading barrier waits) as soon as the game shows any sign of it: (a) it lays a pool over the code
 * (loading; nvn_front_pool_made) or (b) it hands over ONE of its programs. Unlike the container scan this does not need the
 * container's header to be found in the game's memory (run s10n2: the searches around the programs handed over in the
 * fight all failed or were given up at their time budget, and those programs came one by one, in the fight). */
typedef struct { uint64_t hb; uint16_t file; } PixEnt;
static PixEnt g_pix[1 << 18];
static uint64_t g_pix_pool[1024], g_pix_lo;
static uint8_t g_pix_announced[1024];
static int g_pix_cur, g_pix_ready;
static int64_t g_pix_shared, g_cs_skipped;
static int64_t g_pix_n, g_pix_ann_pool, g_pix_ann_prog, g_pix_ann_vars, g_pix_ann_fight, g_pix_pool_hit, g_pix_pool_miss;
static char g_prep_dir[240];
static void pix_add(uint64_t hb, int file) {       /* the preparation thread only, before g_pix_ready */
    unsigned i = (unsigned)(hb * 0x9E3779B97F4A7C15ull >> 46);
    int same = 0;
    if (!hb) return;
    for (int n = 0; n < 4096; n++, i = (i + 1) & ((1u << 18) - 1)) {      /* the same variation in several files: up to 4 of them are kept */
        if (g_pix[i].hb == hb) { if (g_pix[i].file == file || ++same >= 4) return; continue; }
        if (!g_pix[i].hb) { g_pix[i].hb = hb; g_pix[i].file = (uint16_t)file; g_pix_n++; if (same) g_pix_shared++; return; }
    }
}
static int pix_find(uint64_t hb, int *files) {     /* any thread: the container files (at most 4) that hold this variation; returns their count */
    unsigned i = (unsigned)(hb * 0x9E3779B97F4A7C15ull >> 46);
    int nf = 0;
    if (!g_pix_ready || !hb) return 0;
    for (int n = 0; n < 4096 && nf < 4; n++, i = (i + 1) & ((1u << 18) - 1)) { if (g_pix[i].hb == hb) files[nf++] = g_pix[i].file; else if (!g_pix[i].hb) break; }
    return nf;
}
typedef struct { char name[40]; uint32_t size; uint8_t layout /* a layout archive's container ("...ArchiveShader...") */, late /* its pool was laid inside a fight (this run or an earlier one) */; } PrepFile;
static PrepFile g_prep_file[1024];
/* A worker: container file `f` is read and every variation goes to the background queue (the barrier and the callers of
 * nvnProgramSetShaders outside a fight wait for that queue). why: 0 a pool was laid over its code, 1 one of its programs was handed over. */
static void pix_announce(int f, int why) {
    char path[400];
    if (f < 0 || f >= 1024) return;
    plat_mutex_lock(&g_sh_lock);
    int was = g_pix_announced[f];
    g_pix_announced[f] = 1;
    plat_mutex_unlock(&g_sh_lock);
    if (was) return;
    snprintf(path, sizeof path, "%s/%s", g_prep_dir, g_prep_file[f].name);
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    size_t n = g_prep_file[f].size;
    uint8_t *raw = malloc(n + 128), *buf = raw ? raw + 16 : NULL;
    int nj = 0, nv = -1;
    if (buf && fread(buf, 1, n, fp) == n) nv = cont_walk((uint64_t)(uintptr_t)buf, (uint64_t)n, -4, &nj, 0);
    free(raw);
    fclose(fp);
    plat_atomic_inc(why ? &g_pix_ann_prog : &g_pix_ann_pool); plat_atomic_add(&g_pix_ann_vars, nv > 0 ? nv : 0);
    if (g_in_fight) plat_atomic_inc(&g_pix_ann_fight);
    if (g_in_fight && !g_prep_file[f].late) {       /* session 11: a pool laid inside a fight: remembered, so that the next start prepares this file first */
        g_prep_file[f].late = 1;
        plat_mutex_lock(&g_sh_lock);
        FILE *lf = fopen(vkc_file("late_containers.txt"), "ab");
        if (lf) { fprintf(lf, "%s\n", g_prep_file[f].name); fclose(lf); }
        plat_mutex_unlock(&g_sh_lock);
    }
    printf("nvn_vk_prep: container file %s (%u KB, %d variations) ANNOUNCED at frame %lld (%s) because %s: every variation queued for the workers\n", g_prep_file[f].name, (unsigned)(n >> 10), nv, (long long)nvn_front_frame_next(),
           g_in_fight ? "IN A FIGHT" : "no fight", why ? "the game handed over one of its programs" : "the game laid a pool over its code");
    fflush(stdout);
}
static void job_scan(Job *j) {                     /* session 7: a container met by the game's thread, walked here on its copy */
    int64_t t0 = tk();
    int njobs = 0, nvar = cont_walk(j->cbase, j->csize, j->cont, &njobs, j->cobase);
    plat_atomic_add(&g_cs_vars, nvar > 0 ? nvar : 0); plat_atomic_add(&g_cs_jobs, njobs); plat_atomic_add(&g_cs_tk, tk() - t0);
    if (nvar < 0) { printf("nvn_vk_cscan: container #%d (%llu KB, copied from %llx): NOT UNDERSTOOD (no grsc block or variation array out of the file)\n", j->cont - 1, (unsigned long long)(j->csize >> 10), (unsigned long long)j->cobase); fflush(stdout); }
    free((void *)(uintptr_t)j->cbase);
}
/* Session 10, the preparation's variation job in its normal form (prep == 2, "to the cache"): each stage is translated
 * (record + SPIR-V on disk), its library is compiled (into the driver's pipeline cache) and BOTH are destroyed again: nothing
 * stays in memory (measured, run s10n1: 9,324 stage libraries kept = 4.5 GB more private memory on NVIDIA; the game has about
 * 25,000 stage variants). When the game later hands the container over, each stage is a record read and its library a hit
 * of the pipeline cache. A code the game has handed over itself is left to that path. Compute stages are few: made and kept. */
typedef struct { uint64_t key; uint32_t in_attr, out_attr; int ok, done; } PrepSt;
static PrepSt g_prep_st[1 << 17];
static int64_t g_prep_stages, g_prep_fromrec, g_prep_dup, g_prep_had, g_prep_libs, g_prep_tr_tk, g_prep_lib_tk;
static PrepSt prep_stage(const SSrc *src, uint32_t fo, int alone) {
    static const uint32_t zero[4];
    PrepSt r;
    uint64_t hb = ssrc_hb(src), key = fnv(fnv(hb, &fo, 4), &src->stage, 4) * 2 + (uint64_t)(alone != 0);
    VStage *busy = NULL, *v;
    unsigned i = (unsigned)(key * 0x9E3779B97F4A7C15ull >> 47);
    int how;
    memset(&r, 0, sizeof r);
    if (!key) key = 2;
    plat_mutex_lock(&g_sh_lock);
    v = vstage_find(hb, src->stage, src->code_len, zero, fo, &busy);
    if (!v && !busy) {
        for (;; i = (i + 1) & ((1u << 17) - 1)) {
            if (g_prep_st[i].key == key) { while (!g_prep_st[i].done) WD_SLEEP(&g_sh_cv, &g_sh_lock, PLAT_INFINITE); r = g_prep_st[i]; g_prep_dup++; plat_mutex_unlock(&g_sh_lock); return r; }
            if (!g_prep_st[i].key) { g_prep_st[i].key = key; break; }
        }
    }
    plat_mutex_unlock(&g_sh_lock);
    if (v || busy) {                               /* the game handed this code over itself */
        v = stage_ensure(src, hb, zero, fo, &how);
        r.ok = v->ok; r.in_attr = v->in_attr; r.out_attr = v->out_attr; r.done = 1;
        plat_atomic_inc(&g_prep_had);
        return r;
    }
    VStage *t = calloc(1, sizeof *t);
    int64_t t0 = tk();
    t->hb = hb; t->stage = src->stage; t->code_len = src->code_len; t->fo = fo; t->state = 1; t->temp = 1;
    vstage_build(t, src);
    int64_t t1 = tk();
    plat_atomic_inc(&g_prep_stages); if (t->from_rec) plat_atomic_inc(&g_prep_fromrec);
    plat_atomic_add(&g_prep_tr_tk, t1 - t0);
    if (t->ok && D.has_gpl && gpl_sep() && stage_fits_universal(t)) {
        int lh;
        stagelib_ensure(t, 0, &lh); plat_atomic_inc(&g_prep_libs);
        if (alone) { stagelib_ensure(t, 1, &lh); plat_atomic_inc(&g_prep_libs); }
        plat_atomic_add(&g_prep_lib_tk, tk() - t1);
    }
    if (t->lib) vkDestroyPipeline(V.device, t->lib, NULL);
    if (t->lib2) vkDestroyPipeline(V.device, t->lib2, NULL);
    if (t->mod) vkDestroyShaderModule(V.device, t->mod, NULL);
    r.key = key; r.ok = t->ok; r.in_attr = t->in_attr; r.out_attr = t->out_attr; r.done = 1;
    free(t);
    plat_mutex_lock(&g_sh_lock);
    g_prep_st[i] = r;
    plat_cond_broadcast(&g_sh_cv);
    plat_mutex_unlock(&g_sh_lock);
    return r;
}
static void job_prep(Job *j) {
    static const uint32_t zero[4];
    if (j->has[2]) {
        int how;
        VStage *c = stage_ensure(&j->src[2], ssrc_hb(&j->src[2]), zero, 0, &how);
        if (c->ok && !c->images && c->nsmp <= 32) compute_pipe_ensure(c);
    }
    if (!j->has[0]) return;
    PrepSt vs = prep_stage(&j->src[0], 0, !j->has[1]), fs;
    memset(&fs, 0, sizeof fs);
    if (j->has[1]) fs = prep_stage(&j->src[1], 0, 0);
    if (vs.ok && fs.ok && (fs.in_attr & ~vs.out_attr)) prep_stage(&j->src[0], fs.in_attr & ~vs.out_attr, 0);      /* fragment inputs the vertex code never writes: the variant that declares them */
}
static uint32_t  pw_main(void *arg) {
    (void)arg;
    int32_t wslot = plat_atomic_inc(&g_wk_n) - 1;
    if (wslot < 64) { g_wk[wslot].kind = -1; g_wk[wslot].tid = plat_tid(); }
    for (;;) {                                     /* 1. the keys of earlier runs */
        int32_t i = plat_atomic_inc(&g_pw_next) - 1;
        if (i >= g_pw_n) break;
        PipeRec *r = &g_pw_rec[i];
        plat_mutex_lock(&g_sh_lock);
        VStage *vs = pw_stage(r->compute ? 5 : 0, r->vs_h), *fs = r->fs_h ? pw_stage(1, r->fs_h) : NULL;
        Pipe *p = NULL;
        if (vs && !r->compute && (!r->fs_h || fs)) {
            r->k.vs = vs->id; r->k.fs = fs ? fs->id : 0;
            uint64_t h = PK_HASH(&r->k);
            if (!pipe_find(&r->k, h)) { p = pipe_new(&r->k, vs, fs, h, 1); p->recorded = 1; }
            int idx;
            sig_note(&r->k, &idx);
            PairRec *pr0 = pair_get(vs, fs);
            pr0->drawn = 1;                        /* a pair with recorded keys needs no prediction */
            if (idx >= 0) pr0->used |= 1ull << idx;
        }
        plat_mutex_unlock(&g_sh_lock);
        if (!vs || (r->fs_h && !fs)) { plat_atomic_inc(&g_pw_failed); continue; }      /* a stage record or SPIR-V file is gone: made when the game hands the program over, as on a first run */
        if (r->compute) { vs->cp_recorded = 1; if (compute_pipe_ensure(vs) == 1) plat_atomic_inc(&g_pw_pipes); continue; }
        if (p) { pipe_build(p); plat_atomic_inc(&g_pw_pipes); }
    }
    plat_atomic_xchg(&g_pw_t1, tk());
    if (plat_atomic_dec(&g_pw_left) == 0) {
        plat_event_set(g_pw_gate);
        plat_li pfq; ((pfq).QuadPart = plat_qpf());
        if (g_pw_t1 - g_pw_t0 > pfq.QuadPart * 10) nvn_vk_pcache_save("after the pipelines made ahead (10 s or more: not all of them were in it)");      /* the last worker; the game holds a loading screen now */
    }
    int prio = PLAT_PRIO_NORMAL;
    for (;;) {                                     /* 2. what the game hands over while it runs */
        {   /* Session 7: in a fight the workers run BELOW the game's threads (measured, run s7fn1 frames 2101-2118: the 16
             * workers making the container scan's pipelines kept the CPU 80% busy and the main thread's frames took 32-40 ms).
             * SMO_VK_WORKER_PRIO=0 keeps them at normal priority. */
            static int on = -1;
            if (on < 0) on = !(getenv("SMO_VK_WORKER_PRIO") && !atoi(getenv("SMO_VK_WORKER_PRIO")));
            int want = on && g_in_fight ? PLAT_PRIO_BELOW : PLAT_PRIO_NORMAL;
            if (want != prio) { plat_thread_set_priority(NULL, want); prio = want; }
        }
        plat_mutex_lock(&g_sh_lock);
        /* session 10: a preparation job may be taken when nothing else waits; in a fight by at most g_prep_fight_cap workers */
#define PQ_OK (g_pq_head && g_pq_running < (g_prep_urgent ? 64 : fight_recent() ? g_prep_fight_cap : g_prep_cap))
        while (!g_jq_head && !g_bq_head && !PQ_OK && !g_m4_quit) plat_cond_wait(&g_jq_cv, &g_sh_lock, g_pq_head ? 50 : PLAT_INFINITE);
        Job *j = g_jq_head;
        int bg = 0;
        if (j) { g_jq_head = j->next; if (!g_jq_head) g_jq_tail = NULL; }
        else if (!g_m4_quit && (j = g_bq_head) != NULL) { g_bq_head = j->next; if (!g_bq_head) g_bq_tail = NULL; bg = 1; }      /* at exit the background work is left undone */
        else if (!g_m4_quit && PQ_OK) { j = g_pq_head; g_pq_head = j->next; if (!g_pq_head) g_pq_tail = NULL; bg = 2; g_pq_running++; }
        Pipe *p = NULL;
        if (j && j->kind == 1 && j->pipe->state == 0) { p = j->pipe; p->state = 1; }
        plat_mutex_unlock(&g_sh_lock);
        if (!j) break;
        if (bg == 1 && !hold_scan()) {             /* Android port: nothing waits for the container scan: it runs below the game */
            if (prio != PLAT_PRIO_LOWEST) { plat_thread_set_priority(NULL, PLAT_PRIO_LOWEST); prio = PLAT_PRIO_LOWEST; }
        } else if (bg == 0 && prio == PLAT_PRIO_LOWEST) { plat_thread_set_priority(NULL, PLAT_PRIO_NORMAL); prio = PLAT_PRIO_NORMAL; }      /* a program the game waits for */
        if (bg == 2) {                             /* the preparation runs BELOW everything of the game: below normal in menus, lowest in a fight */
            int want = g_prep_urgent ? PLAT_PRIO_NORMAL : g_in_fight ? PLAT_PRIO_LOWEST : PLAT_PRIO_BELOW;
            plat_thread_set_priority(NULL, want); prio = -99;      /* set again at the next job (workers_boost may have changed it meanwhile) */
        }
        if (wslot < 64) { g_wk[wslot].serial = j->has[1] ? j->src[1].serial : j->has[0] ? j->src[0].serial : 0; g_wk[wslot].t0 = tk(); g_wk[wslot].kind = j->kind * 10 + (bg > 1 ? 2 : bg); }
        if (j->kind == 0) { if (j->prep == 2) job_prep(j); else job_prog(j); }
        else if (j->kind == 2) job_draw(j);
        else if (j->kind == 3) { int how; VStage *v = stage_ensure(&j->src[1], ssrc_hb(&j->src[1]), j->key1, 0, &how); if (how == 1) plat_atomic_inc(&g_w_stages); if (v && v->ok && D.has_gpl && gpl_sep() && !g_offline && stage_fits_universal(v)) { int lh; stagelib_ensure(v, 0, &lh); } else if (j->cont == -7 && v && v->ok) gpl_fo_made(v); }
        else if (j->kind == 5) { int lh; pairlib_ensure(j->lvs, j->lfs, 1, 0, &lh); }
        else if (j->kind == 6) gpl_optimise(j->pipe);
        else if (j->kind == 7) { int how, lh; VStage *v = stage_ensure(&j->src[1], ssrc_hb(&j->src[1]), j->key1, (uint32_t)j->sshade, &how); if (how == 1) plat_atomic_inc(&g_w_stages); if (v && v->ok && D.has_gpl && gpl_sep() && stage_fits_universal(v)) stagelib_ensure(v, 0, &lh); }      /* the stage a skipped draw waits for */
        else if (j->kind == 4) job_scan(j);
        else if (j->kind == 8) pix_announce(j->cont, 0);
        else if (p) { pipe_build(p); plat_atomic_inc(&g_w_pipes); }
        int pk = j->prep == 1;
        if (wslot < 64) g_wk[wslot].kind = -1;
        free(j);
        plat_mutex_lock(&g_sh_lock);
        if (bg == 2) { g_pq_done++; g_pq_running--; if (pk) g_pk_done++; } else if (bg) g_bq_done++; else g_jq_done++;
        plat_cond_broadcast(&g_sh_cv);
        plat_mutex_unlock(&g_sh_lock);
    }
    return 0;
}
/* nvnProgramSetShaders, GUEST thread (called by the front end when the renderer is Vulkan): the program's stages go to
 * the workers now. The caller is held only while more jobs wait than there are workers (a burst of a loading thread),
 * so that loading ends when its shaders are ready; a single program created during a fight does not hold its caller. */
/* Session 7 (SMO_VK_STAGECOPY=1; OFF by default until it has a whole verification). Measured in a first run (s7gn1, hold
 * log): 32 of the 34 stages made or waited for at a draw had a code hash that NOBODY had handed over, although their programs
 * were set long before: Stage.code points into the GAME's memory and that memory no longer held at the draw what it held at
 * nvnProgramSetShaders (a console's driver compiles at that call and never reads the memory again). With the switch the
 * stage's bytes (program header, code, constant-buffer-1 data, in their relative places) are copied at the call and the
 * stage points at the copy; the copy of an earlier call for the same stage is freed. */
static struct { Stage *st; void *blk; } g_scopy[65536];
static int64_t g_scopy_n, g_scopy_bytes;
static void stage_copy(Stage *st, int s) {
    if (!st->code || st->code_len <= 0) return;
    const uint8_t *lo = st->code - (s == 5 ? 0 : 0x30), *hi = st->code + st->code_len;
    if (st->ctl[3] && st->ctl[4] && lo + st->ctl[4] + st->ctl[3] > hi) hi = lo + st->ctl[4] + st->ctl[3];
    size_t n = (size_t)(hi - lo);
    if (n > (16u << 20)) return;
    unsigned i = (unsigned)(((uintptr_t)st * 0x9E3779B97F4A7C15ull) >> 48);
    int k;
    for (k = 0; k < 64; k++, i = (i + 1) & 65535) if (g_scopy[i].st == st || !g_scopy[i].st) break;
    if (k == 64) return;                           /* table neighbourhood full: the stage keeps pointing at the game's memory */
    if (g_scopy[i].st == st && st->code >= (const uint8_t *)g_scopy[i].blk && st->code < (const uint8_t *)g_scopy[i].blk + (16u << 20) && lo == (const uint8_t *)g_scopy[i].blk) return;      /* already the copy */
    uint8_t *blk = malloc(n);
    if (!blk) return;
    memcpy(blk, lo, n);
    free(g_scopy[i].blk);
    g_scopy[i].st = st; g_scopy[i].blk = blk;
    st->code = blk + (st->code - lo);
    g_scopy_n++; g_scopy_bytes += (int64_t)n;
}
/* 0.2.1, a limit on the wait above (Android 90 s in all per start, SMO_VK_HOLD_BUDGET_S=<s>, 0 = no limit; other platforms none). On a first
 * start the game hands over about 40,000 programs on the Joy-Con screen, and with the hold it stays there until the
 * workers have translated them: 2.5 min on a Galaxy S24 Ultra, 3.5 on a Dimensity 8300 Ultra, reports of 17 min and more on slower
 * phones. Past the limit the game is no longer held and a program over the backlog is not queued: most are never drawn in
 * a session, the container scan goes on below the game and fills the cache, and a draw that needs a stage makes it. The price
 * is holds at draws in the first session. g_sh_lock held. */
static int64_t g_set_budget_tk = -1, g_set_dropped;
/* 0.2.2, THE FIRST-START PREPARATION (Android). The game sets all its programs on the Joy-Con screen, so that hand-over is the
 * preparation: until it has been seen through once on this cache (the file first_prep_done.txt) the game is held with no
 * limit and GameActivity covers it with a progress bar, serial against FIRST_PREP_PROGRAMS, the count at which game 1.0.0 leaves
 * that screen (S24 Ultra and Poco X6 Pro alike). A skip uses the 0.2.1 path (no hold, the rest later) and the next start goes on where this
 * one stopped, because finished stages are on disk. A start that holds a limit of its own (SMO_VK_HOLD_BUDGET_S) has no preparation. */
#define FIRST_PREP_PROGRAMS 26185
static volatile int g_fp_state = -1;               /* 0 none, 1 running, 2 finished in this start, 3 skipped */
static volatile int32_t g_fp_serial;
static int64_t g_fp_t0;
/* 0.2.11: the marker names the translation it was made for (the parts of ssrc_hb that do not depend on the stage). Until then one
 * finished preparation counted for good: after 0.2.5 and 0.2.7 changed the translation every stage was made again during play, the
 * game held at each new program (a S24 session of 0.2.9: 441 holds, 12.6 s; 0.2.10: 1,453, 43 s) and the bar never came back. */
static const char *first_prep_marker(void) {
    static char name[64];
    uint32_t ver = MX_VK_VERSION; int rs = RS_ON, d = D.has_dcc;
    uint64_t h = fnv(0xcbf29ce484222325ULL, &ver, 4);
    h = fnv(h, &mx_subgroup_wide, sizeof mx_subgroup_wide); h = fnv(h, &mx_guard, sizeof mx_guard); h = fnv(h, &mx_precise, sizeof mx_precise);
    h = fnv(h, &mx_opt_fs, sizeof mx_opt_fs); h = fnv(h, &mx_fast_minmax, sizeof mx_fast_minmax); h = fnv(h, &mx_ubo, sizeof mx_ubo);
    h = fnv(h, &mx_ubo_vec4, sizeof mx_ubo_vec4); h = fnv(h, &mx_c1_inline, sizeof mx_c1_inline); h = fnv(h, &mx_max_invocations, sizeof mx_max_invocations);
    h = fnv(h, &rs, sizeof rs); h = fnv(h, &d, sizeof d);
    snprintf(name, sizeof name, "first_prep_done_%016llx.txt", (unsigned long long)h);
    return name;
}
static void first_prep_init(void) {
    g_fp_state = 0;
#if defined(__ANDROID__) || defined(SMO_IOS)
    if (getenv("SMO_VK_HOLD_BUDGET_S") || plat_exists(vkc_file(first_prep_marker()))) return;
    g_fp_state = 1; g_fp_t0 = tk();
    printf("nvn_vk: first-start preparation: the game waits for its %d programs, with a progress bar (no %s yet)\n", FIRST_PREP_PROGRAMS, vkc_file(first_prep_marker()));
#endif
}
/* GameActivity's progress bar: 1 while it runs, with the programs seen and their number. It also notices the end: all handed over and translated
 * (the marker is written); or, for a game whose count differs, nothing new for 15 s with the workers idle (no marker: the next start shows the bar again). */
/* 0.4.2, THE CONTAINER SCAN BEHIND THE BAR (SMO_VK_FIRST_PREP_SCAN=1, a test): the bar also waits until the scan has made every
 * variation of the game's shader containers (the background queue g_bq: 10,475 on an Exynos tester's first start, 29,781 on a
 * Xiaomi's), which otherwise ran below the game for minutes and left first starts at 5-24 fps. Two halves of the bar:
 * the programs, then the scan. Only this one time: later starts and loading screens are not held (SMO_VK_HOLD_SCAN is). */
static int fp_scan_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("SMO_VK_FIRST_PREP_SCAN"); on = e ? atoi(e) != 0 : 1; } return on; }      /* 0.4.2: on by default (S24, empty cache: bar 129 s instead of 151, first minutes 10.7 s of hitches instead of 13.1); SMO_VK_FIRST_PREP_SCAN=0 off */
/* the second half holds the game too: its present call waits here (nvn_gl.c queue_present) while the bar shows the scan */
int nvn_vk_fp_scan_hold(void) { return g_fp_state == 1 && fp_scan_on() && g_fp_serial >= FIRST_PREP_PROGRAMS && g_jq_queued <= g_jq_done && g_bq_queued > g_bq_done; }
int nvn_vk_first_prep(long long *done, long long *total) {
    static int last; static int64_t last_t, last_bq;
    if (g_fp_state != 1) return 0;
    int s = g_fp_serial;
    int idle = g_jq_queued <= g_jq_done;
    int scan_left = fp_scan_on() && g_bq_queued > g_bq_done;
    int64_t now = tk();
    if (s != last || !last_t || !idle || (scan_left && (int64_t)g_bq_done != last_bq)) { last = s; last_t = now; last_bq = (int64_t)g_bq_done; }
    /* iOS port: the scan fills its queue a container at a time, so for a moment it can have made all it was given while more
     * is still to come: on an iPhone the bar ended at about half of the scan (13,146 of 29,778) and the rest ran under the
     * game's first minutes. The scan counts as done once its queue has also not grown for 3 s. */
    static int64_t q_seen = -1, q_t;
    if ((int64_t)g_bq_queued != q_seen) { q_seen = (int64_t)g_bq_queued; q_t = now; }
    int scan_settled = !fp_scan_on() || now - q_t > 3 * plat_qpf();
    int whole = s >= FIRST_PREP_PROGRAMS && idle && !scan_left && scan_settled;
    if (whole || (s > 1000 && now - last_t > 15 * plat_qpf())) {
        g_fp_state = 2;
        printf("nvn_vk: first-start preparation %s after %.0f s: program %d, the game held %.0f s\n", whole ? "finished" : "ended, nothing new for 15 s,", (double)(now - g_fp_t0) / (double)plat_qpf(), s, (double)g_set_held_tk / (double)plat_qpf());
        fflush(stdout);
        if (whole) { FILE *f = fopen(vkc_file(first_prep_marker()), "wb"); if (f) { fprintf(f, "%d programs\n", s); fclose(f); } }
        return 0;
    }
    *done = s < FIRST_PREP_PROGRAMS ? s : FIRST_PREP_PROGRAMS; *total = FIRST_PREP_PROGRAMS;
    if (fp_scan_on()) {                           /* the second half: the scan's share done */
        long long q = (long long)g_bq_queued, dn = (long long)g_bq_done;
        *total = 2LL * FIRST_PREP_PROGRAMS;
        if (s >= FIRST_PREP_PROGRAMS && idle) *done += q > 0 ? (long long)FIRST_PREP_PROGRAMS * (dn < q ? dn : q) / q : 0;
        static int64_t said_at;
        if (now - said_at > 10 * plat_qpf()) { said_at = now; printf("nvn_vk: first-start preparation: programs %d of %d, container scan %lld of %lld variations made\n", s, FIRST_PREP_PROGRAMS, dn, q); fflush(stdout); }
    }
    return 1;
}
void nvn_vk_first_prep_skip(void) {
    if (g_fp_state != 1) return;
    g_fp_state = 3;
    printf("nvn_vk: first-start preparation skipped by the player after %.0f s, at program %d; the next start goes on from there\n", (double)(tk() - g_fp_t0) / (double)plat_qpf(), (int)g_fp_serial);
    fflush(stdout);
}
/* iOS port: 30 s instead of 5. With the stages on disk an iPhone still spends 5 to 10 s at the start reading them back and
 * having MoltenVK take them in (logs of 2026-11-30: "held 5.0 s at program 15947/16881" on every start after a finished
 * preparation), so the bar came back at each start, covered the title screen and showed 50% at once. A cache that really
 * lacks the stages holds far longer than 30 s (the first start: 85 s). */
#ifdef SMO_IOS
#define FP_AFTER_ALL_S 30
#else
#define FP_AFTER_ALL_S 5
#endif
static int set_over_budget(void) {
#if defined(__ANDROID__) || defined(SMO_IOS)
    /* 0.5.1, THE BAR AGAIN WHEN THE CACHE LACKS THE STAGES (GitHub issue 42, an Infinix X6720B, Mali-G57 MC2): the marker of a
     * finished preparation was there, but the game's programs were not in the cache (another translation, or stage files
     * gone), so each program on the Joy-Con screen held the game about 20 ms behind a black screen; the player saw a black
     * screen with the touch buttons for a minute and gave up. When the game has been held 5 s before it has handed over its
     * programs, the start becomes a first-start preparation after all: the progress bar (GameActivity polls for it), no time
     * limit, and the marker written again when it is done. */
    if (g_fp_state == 0 && !getenv("SMO_VK_HOLD_BUDGET_S") && g_fp_serial < FIRST_PREP_PROGRAMS && g_set_held_tk > FP_AFTER_ALL_S * plat_qpf()) {
        g_fp_state = 1; g_fp_t0 = tk();
        printf("nvn_vk: first-start preparation after all: the game was held %.1f s for shaders at program %d although %s is there (the cache lacks this translation's stages); the progress bar is shown\n",
               (double)g_set_held_tk / (double)plat_qpf(), (int)g_fp_serial, vkc_file(first_prep_marker()));
        fflush(stdout);
    }
#endif
    if (g_fp_state == 1 || g_fp_state == 2) return 0;
    if (g_fp_state == 3) return 1;
    if (g_set_budget_tk < 0) {
        const char *e = getenv("SMO_VK_HOLD_BUDGET_S");
#if defined(__ANDROID__) || defined(SMO_IOS)
        int s = e ? atoi(e) : 90;
#else
        int s = e ? atoi(e) : 0;
#endif
        g_set_budget_tk = s > 0 ? (int64_t)s * plat_qpf() : 0;
        printf("nvn_vk: the game waits for shaders at most %d s per start (0 = no limit; SMO_VK_HOLD_BUDGET_S)\n", s);
    }
    return g_set_budget_tk > 0 && g_set_held_tk >= g_set_budget_tk;
}
void nvn_vk_program_set(void *prog) {
    Prog *p = prog;
    SSrc s[3];
    if (p->serial > g_fp_serial) g_fp_serial = p->serial;
    {   static volatile int32_t first;                /* the process before any stage, library or pipeline of the game exists (nvn_vk_mem lines follow every 300 frames) */
        if (!first && plat_atomic_xchg(&first, 1) == 0) {
            size_t ws = 0, priv = 0;
            plat_process_memory(&ws, &priv, NULL);
            printf("nvn_vk_mem: the game hands its first program over (frame %lld): working set %llu MB, private bytes %llu MB\n", (long long)nvn_front_frame_next(), (unsigned long long)(ws >> 20), (unsigned long long)(priv >> 20));
        }
    }
    if (p->st[2].state) { static int nl; if (nl++ < 20) printf("nvn_vk: program #%d has a geometry stage (%d bytes): its stages and pipelines are made at its first draw\n", p->serial, p->st[2].code_len); }
    if (!g_m4_on || p->st[2].state || p->st[3].state || p->st[4].state) return;
    {   static int on = -1;
        if (on < 0) on = getenv("SMO_VK_STAGECOPY") && atoi(getenv("SMO_VK_STAGECOPY"));
        if (on) { plat_mutex_lock(&g_sh_lock); stage_copy(&p->st[0], 0); stage_copy(&p->st[1], 1); stage_copy(&p->st[5], 5); plat_mutex_unlock(&g_sh_lock); }
    }
    int has[3] = {ssrc_of(&s[0], p, 0), ssrc_of(&s[1], p, 1), ssrc_of(&s[2], p, 5)};
    if (!has[0] && !has[2] && has[1]) {
        /* Session 7, SMO_VK_FRAGONLY=1 (written at the end of the session, compiled, NOT RUN: off by default). A program
         * with a fragment stage and no vertex stage (the game binds stages of different programs) was never handed over:
         * its fragment stage was translated at its first draw. Believed to be the "code never handed over" stages of the
         * hold log (28-32 of the 29-34 stage holds of a first run: all fragment stages of programs set at start). */
        /* Session 8: RUN, and ON by default (SMO_VK_FRAGONLY=0 = as before). First run on an empty cache, same exe, quiet PC:
         * off (s8e0) 24 stages made at a draw (297 ms) + 13 waited for (127 ms), 123 holds / 730 ms in all, 0 of 6 fight
         * windows clean; on (s8e1) 0 made + 4 waited for (29 ms), 81 holds / 250 ms, 6 of 8 clean. The price is at loading:
         * 7,740 stages made by the workers instead of 3,872, callers of nvnProgramSetShaders held 17.5 s instead of 7.4 s
         * over the whole first run (a second run reads them from the cache). */
        static int on = -1;
        if (on < 0) on = !(getenv("SMO_VK_FRAGONLY") && !atoi(getenv("SMO_VK_FRAGONLY")));
        if (on) { static const uint32_t zero[4]; if (holdlog_on()) { plat_mutex_lock(&g_sh_lock); ho_note(ssrc_hb(&s[1]), 0); plat_mutex_unlock(&g_sh_lock); } spawn_stage_fo(&s[1], zero); }
        return;
    }
    if (!has[0] && !has[2]) return;
    int64_t ta = tk();
    size_t need = 0;
    for (int i = 0; i < 3; i++) if (has[i]) need += (size_t)s[i].code_len + s[i].cdata_size + 16;
    Job *j = calloc(1, sizeof *j + need);
    uint8_t *d = j->data;
    j->sshade = p->sample_shading;
    for (int i = 0; i < 3; i++) if (has[i]) job_copy_src(j, &d, i, &s[i]);
    uint64_t hn[2] = {0, 0};
    if (holdlog_on()) for (int i = 0; i < 2; i++) if (has[i]) hn[i] = ssrc_hb(&s[i]);      /* session 8: hashed before the lock is taken */
    int64_t tb = tk();
    nvn_setsh_part[5] += tb - ta;
    plat_mutex_lock(&g_sh_lock);
    nvn_setsh_part[6] += tk() - tb;
    if (holdlog_on()) for (int i = 0; i < 2; i++) if (has[i]) ho_note(hn[i], 0);
    int over = set_over_budget();
    if (over && g_jq_queued - g_jq_done > g_pw_nthread * 8) {      /* see set_over_budget: left to the container scan or its first draw; a queue without a limit would hold hundreds of MB of code */
        g_set_dropped++;
        if (g_set_dropped == 1 || !(g_set_dropped % 5000)) printf("nvn_vk: %lld programs left to the background scan or their first draw (the game waited %.0f s in all)\n", (long long)g_set_dropped, (double)g_set_held_tk / (double)plat_qpf());
        plat_mutex_unlock(&g_sh_lock);
        free(j);
        return;
    }
    job_push(j);
    /* session 6: outside a fight (no compute dispatch in the last frame) the caller is also held while the container scan
     * still has work: loading ends when everything the container holds is ready */
    int fr = fight_recent();
    /* session 7: in a fight the caller (the game's main thread) is not held at all: a draw that needs the program waits for it
     * on the render thread, a program not drawn in this frame costs nothing */
    int hs = hold_scan();
    if (!fr && !over && (g_jq_queued - g_jq_done > g_pw_nthread || (hs && g_bq_queued > g_bq_done))) {
        int64_t t0 = tk();
        plat_li fq; ((fq).QuadPart = plat_qpf());
        while ((g_jq_queued - g_jq_done > g_pw_nthread || (hs && g_bq_queued > g_bq_done)) && tk() - t0 < 30 * fq.QuadPart && !(g_set_budget_tk > 0 && g_set_held_tk + (tk() - t0) >= g_set_budget_tk)) WD_SLEEP(&g_sh_cv, &g_sh_lock, 100);
        g_set_held++; g_set_held_tk += tk() - t0;
        nvn_setsh_part[7] += tk() - t0;
    }
    plat_mutex_unlock(&g_sh_lock);
}
static int piperec_cmp(const void *a, const void *b) { return memcmp(a, b, sizeof(PipeRec)); }
/* Android port, SMO_VK_HOLD_SCAN: whether the game is held until the CONTAINER SCAN (the background queue: every variation
 * of the game's shader containers, about 10,000 on a first start) is done. 1 is the design of the Windows build (loading
 * ends when everything is ready: no compiling later). On a phone that held the game 30 s (the time limit) at a time while
 * loading, so there the default is 0, as an emulator like Eden does it: the game waits only for the programs it sets,
 * the scan goes on below it (at the lowest priority) and fills the cache for later. */
static int hold_scan(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SMO_VK_HOLD_SCAN");
#if defined(__ANDROID__) || defined(SMO_IOS)
        on = e ? atoi(e) != 0 : 0;
#else
        on = e ? atoi(e) != 0 : 1;
#endif
        printf("nvn_vk: the game %s held until the container scan is done (SMO_VK_HOLD_SCAN=%d)%s\n", on ? "IS" : "is NOT", on, on ? "" : "; the scan runs at the lowest priority");
    }
    return on;
}
static void prewarm_start(void) {
    plat_mutex_init(&g_sh_lock); plat_mutex_init(&g_gpl_lock); plat_mutex_init(&g_dl0_lock);
    plat_cond_init(&g_sh_cv); plat_cond_init(&g_jq_cv);
    plat_mkdirs(vkc_dir()); plat_mkdirs(vkc_file("spv")); plat_mkdirs(vkc_file("stage"));
#ifdef SMO_IOS
    nvn_vk_clean_old_start();                      /* 2026-12-05: the stage records of earlier builds and the SPIR-V files no record names, once a build, before any worker */
#endif
    var_index_load();
    if (getenv("SMO_VK_CACHE")) printf("nvn_vk: cache folder %s (SMO_VK_CACHE)\n", vkc_dir());
    first_prep_init();
    {   smo_glsl_bind(&g_glsl_to_spirv, &g_spirv_free);
        if (!g_glsl_to_spirv || !g_spirv_free) vkd_fail("smo_glslang.dll cannot be loaded (build_glslang.bat makes it)");
    }
    /* The pipeline cache object costs its entries in the driver's memory: about 640 MB of a game's working set in the Sand
     * Kingdom (1.4.1), the same whether read from the file or filled while the game hands its programs over, and destroying
     * it after the boot frees nothing (the driver keeps the memory). It stays: the NVIDIA driver's own shader disk cache
     * would serve the same pipelines, but it keeps one cache per executable, so an exe started under a new name (every
     * test copy's first run) would compile everything again (several minutes of every processor). SMO_VK_PCACHE=0 makes
     * pipelines without the object (nothing read or saved): 640 MB less for an exe whose name the driver has seen. */
    if (getenv("SMO_VK_PCACHE") && !atoi(getenv("SMO_VK_PCACHE"))) printf("nvn_vk: SMO_VK_PCACHE=0: no pipeline cache object: pipelines are made without one (the driver's own disk cache, kept per executable, serves them); nothing is read or saved\n");
    else {   /* the driver's pipeline cache, ours on disk: keyed by GPU and driver version (the driver checks its own header too) */
        VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        void *data = NULL;
        snprintf(g_pcache_path, sizeof g_pcache_path, "%s/pipelines_%04x_%04x_%08x.bin", vkc_dir(), (unsigned)V.props.vendorID, (unsigned)V.props.deviceID, (unsigned)V.props.driverVersion);
        int64_t tp0 = tk(), tp1;
        plat_li pfq; ((pfq).QuadPart = plat_qpf());
        FILE *fp = fopen(g_pcache_path, "rb");
        if (fp) { plat_fseek64(fp, 0, SEEK_END); long long n = plat_ftell64(fp); plat_fseek64(fp, 0, SEEK_SET); if (n > 0 && (data = malloc((size_t)n)) && fread(data, 1, (size_t)n, fp) == (size_t)n) { ci.initialDataSize = (size_t)n; ci.pInitialData = data; } fclose(fp); }
        tp1 = tk();
        size_t ws0 = 0, pv0 = 0, ws1 = 0, pv1 = 0;
        plat_process_memory(&ws0, &pv0, NULL);
        if (vkCreatePipelineCache(V.device, &ci, NULL, &g_pcache) != VK_SUCCESS) { ci.initialDataSize = 0; ci.pInitialData = NULL; VKC(vkCreatePipelineCache(V.device, &ci, NULL, &g_pcache)); }
        plat_process_memory(&ws1, &pv1, NULL);
        printf("nvn_vk_mem: the driver took the pipeline cache in with %+lld MB private bytes, %+lld MB working set\n", ((long long)pv1 - (long long)pv0) >> 20, ((long long)ws1 - (long long)ws0) >> 20);
        /* session 11: what the whole-file read costs at every start (file read, then the driver taking the data) */
        printf("nvn_vk: pipeline cache %s: %llu KB read (file read %.0f ms, driver took it in %.0f ms: start-up time on the thread that creates the device)\n", g_pcache_path, (unsigned long long)(ci.initialDataSize >> 10), (double)(tp1 - tp0) * 1000.0 / (double)pfq.QuadPart, (double)(tk() - tp1) * 1000.0 / (double)pfq.QuadPart);
        free(data);
    }
    /* Blind prediction (pair x most used pass signatures) is OFF unless SMO_VK_PREDICT=1: measured on a first run it made
     * 8,418 pipelines of which draws used 324, and kept the workers from the programs being handed over. The look-ahead
     * (scan_list below) names exactly what a batch needs instead. */
    g_predict = D.has_eds3 && getenv("SMO_VK_PREDICT") && atoi(getenv("SMO_VK_PREDICT"));
    g_scan_on = D.has_eds3 && !(getenv("SMO_VK_LOOKAHEAD") && !atoi(getenv("SMO_VK_LOOKAHEAD")));
    g_cscan = !(getenv("SMO_VK_CSCAN") && !atoi(getenv("SMO_VK_CSCAN")));                              /* session 6: the container scan */
    g_cpredict = D.has_eds3 && !(getenv("SMO_VK_CPREDICT") && !atoi(getenv("SMO_VK_CPREDICT")));      /* and the pipelines of a container's pass signatures for all its pairs */
    g_cscan_log = getenv("SMO_VK_CSCAN_LOG") && atoi(getenv("SMO_VK_CSCAN_LOG"));
    if (getenv("SMO_VK_CSCAN_STEP") && atoi(getenv("SMO_VK_CSCAN_STEP")) >= 8) g_cscan_step = (uint64_t)atoi(getenv("SMO_VK_CSCAN_STEP")) & ~7ull;
    if (getenv("SMO_VK_CSCAN_REACH") && atoi(getenv("SMO_VK_CSCAN_REACH")) > 0) g_cscan_reach = (uint64_t)atoi(getenv("SMO_VK_CSCAN_REACH"));
    int ahead = !(getenv("SMO_VK_PREWARM") && !atoi(getenv("SMO_VK_PREWARM")));
    FILE *fp = ahead ? fopen(vkc_file("pipes.bin"), "rb") : NULL;
    if (fp) {
        fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
        g_pw_rec = malloc((size_t)n + 1);
        g_pw_n = (int)(fread(g_pw_rec, sizeof(PipeRec), (size_t)n / sizeof(PipeRec), fp));
        fclose(fp);
        int kept = 0;
        qsort(g_pw_rec, (size_t)g_pw_n, sizeof(PipeRec), piperec_cmp);
        for (int i = 0; i < g_pw_n; i++) if (g_pw_rec[i].magic == PIPEREC_MAGIC && (!kept || memcmp(&g_pw_rec[kept - 1], &g_pw_rec[i], sizeof(PipeRec)))) g_pw_rec[kept++] = g_pw_rec[i];
        g_pw_n = kept;
    } else printf(ahead ? "nvn_vk: no ../cache/vk/pipes.bin: a first run on this PC; stages and pipelines are made when the game hands its programs over\n" : "nvn_vk: SMO_VK_PREWARM=0: the pipeline list of earlier runs is not read\n");
    int si_n = plat_cpu_count();
    g_pw_nthread = si_n - 2;
    if (g_pw_nthread < 1) g_pw_nthread = 1;
    if (g_pw_nthread > 16) g_pw_nthread = 16;
    if (getenv("SMO_VK_WORKERS") && atoi(getenv("SMO_VK_WORKERS")) > 0 && atoi(getenv("SMO_VK_WORKERS")) <= 16) g_pw_nthread = atoi(getenv("SMO_VK_WORKERS"));
    g_pw_gate = plat_event_create(1, 0);
    g_pw_left = g_pw_nthread;
    g_pw_t0 = tk();
    for (int i = 0; i < g_pw_nthread; i++) g_pw_thread[i] = plat_thread_start32(pw_main, NULL, 0, "pw_main");
    g_m4_on = !(getenv("SMO_VK_HANDOVER") && !atoi(getenv("SMO_VK_HANDOVER")));
    printf("nvn_vk: %d pipelines listed in ../cache/vk/pipes.bin; %d worker threads; programs are handed to them when the game sets their shaders: %s; key prediction: %s\n", g_pw_n, g_pw_nthread,
           g_m4_on ? "yes" : "no (SMO_VK_HANDOVER=0)", g_predict ? "blind (SMO_VK_PREDICT=1)" : g_scan_on ? "look-ahead of every batch" : D.has_eds3 ? "none (SMO_VK_LOOKAHEAD=0)" : "none (blend state is part of the key on this GPU)");
    prep_start();
}
/* ---------------------------------------------------------------- look-ahead: what a batch will draw, before it is replayed
 * The lists of a submitted batch are read once for the (stage pair, pass formats, topology class) of every draw. A
 * combination not met before whose stages or pipeline do not exist goes to the FRONT of the worker queue; the replay that
 * follows then finds them made, waits for the one being made, or makes a queued one itself: the work of a frame that needs
 * many new pipelines at once (the first frame of a fight) is spread over all cores instead of done one by one at the draws.
 * Not followed: integer texture formats (taken as bound now) and, without extended dynamic state 3, anything. */
typedef struct { Prog *prog[2], *gprog /* SMO: a geometry stage is bound (its draws are not followed: gs_pipe_get) */; int ncol, nattr, sig_ok, attr_new; TargetRef col[8], depth; uint32_t vattr[32], ints, sints, sig_tag; uint8_t logic; PKey sig; } Scan;
static uint64_t g_scan_seen[8192];
static void scan_sig(Scan *s) {
    memset(&s->sig, 0, sizeof s->sig);
    s->sig_ok = pkey_targets_of(&s->sig, s->ncol, s->col, &s->depth) && (s->ncol || s->depth.tex);
    s->sig_tag = (uint32_t)fnv(0xcbf29ce484222325ULL, &s->sig, sizeof s->sig);
}
static void scan_begin(Scan *s) {
    s->prog[0] = R.prog[0]; s->prog[1] = R.prog[1]; s->gprog = R.prog[2]; s->ncol = R.ncol; memcpy(s->col, R.col, sizeof s->col); s->depth = R.depth;
    s->nattr = R.nattr; memcpy(s->vattr, R.vattr, sizeof s->vattr); s->attr_new = 1; s->logic = R.logic;
    scan_sig(s);
}
static void scan_draw(Scan *s, unsigned prim) {
    static const uint8_t tclass[7] = {0, 1, 1, 1, 2, 2, 2};
    Prog *p0 = s->prog[0], *p1 = s->prog[1];
    if (!p0 || prim > 6 || !s->sig_ok || !p0->st[0].code || (p1 && !p1->st[1].code) || p0->dead || (p1 && p1->dead) || s->gprog) return;
    if (s->attr_new) {                             /* which attributes are integers (as draw_prepare) */
        s->ints = s->sints = 0; s->attr_new = 0;
        for (int i = 0; i < 16 && i < s->nattr; i++) {
            int nf = (int)(s->vattr[i] & 0xff), k = nf >= 0x6D ? nf - 0x6D : (nf - 1) % 12;
            if (((nf >= 1 && nf <= 0x30) || (nf >= 0x6D && nf <= 0x78)) && (k == 2 || k == 3 || k == 7 || k == 8 || k == 10 || k == 11)) { s->ints |= 1u << i; if (k == 3 || k == 8 || k == 11) s->sints |= 1u << i; }
            if (nf == 0x3E) s->ints |= 1u << i;
            if (nf == 0x6A) { s->ints |= 1u << i; s->sints |= 1u << i; }
        }
    }
    uint64_t w[6] = {(uint64_t)(uintptr_t)p0->st[0].code ^ ((uint64_t)p0->serial << 44), p1 ? (uint64_t)(uintptr_t)p1->st[1].code ^ ((uint64_t)p1->serial << 44) : 0, s->sig_tag, tclass[prim] | (uint64_t)s->logic << 8 | (uint64_t)(p1 ? p1->sample_shading & 1 : 0) << 16,
                     (uint64_t)s->ints << 32 | s->sints, (uint64_t)R.tex_int[0] << 32 | R.tex_int[1]};
    uint64_t tag = fnv(0xcbf29ce484222325ULL, w, sizeof w) | 1;
    unsigned slot = (unsigned)(tag >> 20) & 8191;
    if (g_scan_seen[slot] == tag) return;
    g_scan_seen[slot] = tag;
    uint32_t key0[4] = {s->ints, s->sints, R.tex_int[0], R.tex_sint[0]}, key1[4] = {0, 0, R.tex_int[1], R.tex_sint[1]};
    VStage *vs = p0->st[0].vk, *fs = p1 ? p1->st[1].vk : NULL;
    int fs_made = !p1 || (fs && fs->state == 2 && fs->fo == 0 && key_fits(1, key1, fs->key, fs->dep, fs->tex_units));
    int vs_made = fs_made && vs && vs->state == 2 && key_fits(0, key0, vs->key, vs->dep, vs->tex_units) && vs->fo == (fs && fs->ok ? fs->in_attr & ~(vs->out_attr & ~vs->fo) : 0);
    PKey k = s->sig;
    k.topo_class = tclass[prim]; k.logic = s->logic; k.sshade = p1 ? (uint8_t)p1->sample_shading : 0;
    if (vs_made && fs_made) {
        if (!vs->ok || (fs && !fs->ok)) return;
        k.vs = vs->id; k.fs = fs ? fs->id : 0;
        uint64_t h = PK_HASH(&k);
        plat_mutex_lock(&g_sh_lock);
        Pipe *pf = pipe_find(&k, h);
        if (!pf || pf->state == 0) {               /* not there, or waiting in the background queue: to the front */
            Job *j = calloc(1, sizeof *j);
            j->kind = 1; j->pipe = pf ? pf : pipe_new(&k, vs, fs, h, 0);
            job_push_front(j);
            g_scan_pipes++;
        }
        plat_mutex_unlock(&g_sh_lock);
        return;
    }
    SSrc a, b;
    if (!ssrc_of(&a, p0, 0)) return;
    int has_f = p1 && ssrc_of(&b, p1, 1);
    Job *j = calloc(1, sizeof *j + (size_t)a.code_len + a.cdata_size + 16 + (has_f ? (size_t)b.code_len + b.cdata_size + 16 : 0));
    uint8_t *d = j->data;
    j->kind = 2; j->k = k; memcpy(j->key0, key0, 16); memcpy(j->key1, key1, 16);
    job_copy_src(j, &d, 0, &a);
    if (has_f) job_copy_src(j, &d, 1, &b);
    plat_mutex_lock(&g_sh_lock);
    job_push_front(j);
    g_scan_jobs++;
    plat_mutex_unlock(&g_sh_lock);
}
static void scan_list(uint64_t handle, int depth, Scan *s) {
    size_t len = 0;
    uint8_t *data = nvn_front_list(handle, &len);
    if (!data) return;
    for (size_t off = 0; off + sizeof(Cmd) <= len;) {
        const Cmd *m = (const Cmd *)(data + off);
        const uint64_t *a = m->a;
        if (m->size < sizeof(Cmd)) break;
        switch (m->op) {
        case OP_PROGRAM: for (int st = 0; st < 2; st++) if (a[1] & (1u << st)) { Prog *p = P(a[0]); s->prog[st] = p && !p->dead && p->st[st].state ? p : NULL; }
            if (a[1] & 4u) { Prog *p = P(a[0]); s->gprog = p && !p->dead && p->st[2].state ? p : NULL; }
            break;
        case OP_TARGETS: {
            const TargetRef *col = (const TargetRef *)BLOB(m), *dep = col + 8;
            int n = (int)a[0] < 8 ? (int)a[0] : 8;
            memset(s->col, 0, sizeof s->col); memset(&s->depth, 0, sizeof s->depth); s->ncol = 0;
            for (int i = 0; i < n; i++) if (col[i].tex && !col[i].tex->dead) { s->col[i] = col[i]; s->ncol = i + 1; }
            if (dep->tex && !dep->tex->dead) s->depth = *dep;
            scan_sig(s);
            break;
        }
        case OP_VATTR: s->nattr = (int)a[0] < 32 ? (int)a[0] : 32; memcpy(s->vattr, BLOB(m), (size_t)s->nattr * 4); s->attr_new = 1; break;
        case OP_COLOR: s->logic = ((const uint8_t *)&a[0])[1]; break;
        case OP_DRAW_ARRAYS: case OP_DRAW_ELEMENTS: scan_draw(s, (unsigned)a[0]); break;
        case OP_CALL: for (int i = 0; i < (int)a[0]; i++) { uint64_t h; memcpy(&h, BLOB(m) + i * 8, 8); if (depth < 8) scan_list(h, depth + 1, s); } break;
        default: break;
        }
        off += m->size;
    }
}
static void prewarm_wait(void) {                   /* render thread, before its first batch */
    if (g_pw_waited) return;
    g_pw_waited = 1;
    plat_li fq; ((fq).QuadPart = plat_qpf());
    int64_t t0 = tk();
    plat_event_wait(g_pw_gate, PLAT_INFINITE);
    printf("nvn_vk: pipelines made ahead: %lld of %d listed (%lld stages from their records, %lld entries without their stage files) in %.0f ms on %d threads; the first batch waited %.0f ms for them\n",
           (long long)g_pw_pipes, g_pw_n, (long long)g_pw_stages, (long long)g_pw_failed, (double)(g_pw_t1 - g_pw_t0) * 1000.0 / (double)fq.QuadPart, g_pw_nthread, (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart);
    fflush(stdout);
    free(g_pw_rec); g_pw_rec = NULL;
}
void nvn_vk_hold_counts(long long *holds, long long *hold_ms, long long *dummies) {     /* smo_nerve.c (SMO_STAGE_LIST): so far */
    plat_li fq;
    ((fq).QuadPart = plat_qpf());
    *holds = g_bar_n; *hold_ms = (long long)((double)g_bar_tk * 1000.0 / (double)fq.QuadPart); *dummies = R.dummy_kind;
}

static void m4_report(void) {
    plat_li fq; ((fq).QuadPart = plat_qpf());
    if (D.has_gpl) {
        double q = 1000.0 / (double)fq.QuadPart;
        printf("nvn_vk_gpl: pair libraries compiled by the workers: %lld (%.0f ms of worker time; %lld of them asked for as shared vertex stage x fragment stage without a program of its own: %d such fragment stages, %d shared vertex stages); "
               "PAIR LIBRARY COMPILED AT A DRAW (a hold): %lld, %.1f ms, longest %.2f ms; waited for at a draw or by a worker: %lld, %.1f ms | pipelines LINKED at a draw from ready libraries: %lld (%lld in fight frames), %.1f ms in all, longest %.2f ms; linked by workers: %lld, %.0f ms; %d fragment output libraries\n",
               (long long)g_gpl_made, (double)g_gpl_made_tk * q, (long long)g_gpl_cross, g_nfo, g_nshvs, (long long)g_gpl_draw, (double)g_gpl_draw_tk * q, (double)g_gpl_draw_max * q, (long long)g_gpl_wait, (double)g_gpl_wait_tk * q,
               (long long)g_gpl_dlink, (long long)g_gpl_dlink_fight, (double)g_gpl_dlink_tk * q, (double)g_gpl_dlink_max * q, (long long)g_gpl_link, (double)g_gpl_link_tk * q, g_nolib);
    }
    if (D.has_gpl) printf("nvn_vk_gpl: mode %s; pipelines linked again with optimisation by the workers: %lld of %lld queued, %.0f ms of worker time\n", gpl_sep() ? "2 (a library per stage)" : "1 (a library per stage pair)", (long long)g_gpl_opt_n, (long long)g_gpl_opt_q, (double)g_gpl_opt_tk * 1000.0 / (double)fq.QuadPart);
    printf("nvn_vk_skip: shader_wait = %s; draws left out because a stage or pipeline was not ready: %lld in %lld frames (stage not ready %lld, pipeline not ready %lld)\n", skip_on() ? "skip (near a fight)" : "hold (the default)", (long long)g_skip_n, (long long)g_skip_frames, (long long)g_skip_stage, (long long)g_skip_pipe);
    if (g_pix_ready) printf("nvn_vk_prep: containers announced whole from the index: %lld because a pool was laid over their code, %lld because one of their programs was handed over (%lld of all these while IN A FIGHT), %lld variations queued; pools looked up: %lld found in the index, %lld not; programs handed over whose variation several files hold (no container named): %lld; header searches not made near a fight: %lld\n",
                            (long long)g_pix_ann_pool, (long long)g_pix_ann_prog, (long long)g_pix_ann_fight, (long long)g_pix_ann_vars, (long long)g_pix_pool_hit, (long long)g_pix_pool_miss, (long long)g_pix_ambiguous, (long long)g_cs_skipped);
    if (g_prep_state == 1 || g_prep_state == 2) { prep_line(g_prep_state == 2 ? "report (finished)" : "report (NOT finished)"); printf("nvn_vk_prep: fight frames that passed while it ran: %lld; times the render thread raised the workers' priority because it had to wait for one: %lld; loading-screen frames that also waited for the containers kept in memory: %lld, %.0f ms in all\n", (long long)g_prep_fight_frames, (long long)g_boosts, (long long)g_bar_keep_n, (double)g_bar_keep_tk * 1000.0 / (double)fq.QuadPart); }
    printf("nvn_vk_barrier: loading-screen frames held for the workers: %lld, %.0f ms in all, longest %.0f ms, time-outs %lld | progress bar: %lld extra presents of a held loading screen, %lld normal frames with the thin bar (store / preparation running, no fight near)\n", (long long)g_bar_n, (double)g_bar_tk * 1000.0 / (double)fq.QuadPart, (double)g_bar_max * 1000.0 / (double)fq.QuadPart, (long long)g_bar_timeout, (long long)g_ovl_presents, (long long)g_ovl_frames);
    for (int i = 0; i < g_rtlog_n; i++) printf("nvn_vk_rt: %d x %d (mip level %d), %d colour targets (first format 0x%x), depth format 0x%x: %lld passes, %lld of them in fight frames, first in frame %lld\n", g_rtlog[i].w, g_rtlog[i].h, g_rtlog[i].lv, g_rtlog[i].ncol, g_rtlog[i].cf, g_rtlog[i].df, g_rtlog[i].n, g_rtlog[i].fight, g_rtlog[i].first);
    double k = 1000.0 / (double)fq.QuadPart;
    int64_t n = 0, t = 0;
    for (int i = 0; i < H_N; i++) { n += g_hold_n[i]; t += g_hold_tk[i]; }
    printf("nvn_vk: texture descriptor sets: %lld reused after a full comparison of their lists, %lld hash hits with a different list (given a set of their own); samplers given a dummy because the texture is of another kind than the shader declares: %lld\n", (long long)R.sets_reused, (long long)R.tset_collisions, (long long)R.dummy_kind);
    if (!D.has_push) printf("nvn_vk: buffer descriptor sets (no push descriptors, %d dynamic at most): %lld made, %lld reused (counted in the reuses above as well); %lld set layouts shared by the pipelines\n", D.dyn0, (long long)g_bset_made, (long long)g_bset_hits, (long long)g_dl0_made);
    printf("nvn_vk_m4: holds of the render thread at a draw: %lld, %.0f ms in all, longest %.1f ms (stage made at the draw %lld / %.0f ms, stage waited for %lld / %.0f ms, pipeline made at the draw %lld / %.0f ms, pipeline waited for %lld / %.0f ms)\n",
           (long long)n, (double)t * k, (double)g_hold_max * k, (long long)g_hold_n[0], (double)g_hold_tk[0] * k, (long long)g_hold_n[1], (double)g_hold_tk[1] * k, (long long)g_hold_n[2], (double)g_hold_tk[2] * k, (long long)g_hold_n[3], (double)g_hold_tk[3] * k);
    printf("nvn_vk_m4: workers: %lld programs handed over, %lld stages made by them, %lld pipelines made by them; look-ahead: %lld pipelines and %lld draws with stages still to make sent ahead, %.0f ms of reading in all; blind prediction: %lld keys, %lld used; pass signatures %d; nvnProgramSetShaders held its caller %lld times, %.0f ms in all\n",
           (long long)g_w_progs, (long long)g_w_stages, (long long)g_w_pipes, (long long)g_scan_pipes, (long long)g_scan_jobs, (double)g_tm[9] * k, (long long)g_pred_made, (long long)g_pred_used, g_nsig, (long long)g_set_held, (double)g_set_held_tk * k);
    printf("nvn_vk_cscan: searches for a container header: %lld made (%lld given up at their time budget); answered by an interval a failed search had proved empty: %lld at once, %lld after looking at the steps above it\n", (long long)g_cs_search, (long long)g_cs_gaveup, (long long)g_cs_neg_hit, (long long)g_cs_neg_ext);
    printf("nvn_vk_cscan: container scan %s: %lld containers scanned (%d known), %lld variations, %lld handed to the workers (%lld KB of code copied), %lld pairs found, %.0f ms of the guest threads' time; pipelines made for a container's pass signatures: %lld (counted in the keys above), background jobs %lld queued / %lld done\n",
           g_cscan ? "on" : "off (SMO_VK_CSCAN=0)", (long long)g_cs_scans, g_ncont, (long long)g_cs_vars, (long long)g_cs_jobs, (long long)(g_cs_bytes >> 10), (long long)g_cs_pairs, (double)g_cs_tk * k, (long long)g_cs_pred, (long long)g_bq_queued, (long long)g_bq_done);
}
static void m4_stop(void) {
    if (!g_pw_nthread) return;
    prewarm_wait();
    plat_mutex_lock(&g_sh_lock);
    g_m4_on = 0; g_m4_quit = 1;
    plat_cond_broadcast(&g_jq_cv);
    plat_mutex_unlock(&g_sh_lock);
    plat_threads_wait_all(g_pw_thread, g_pw_nthread, 60000);
    for (int i = 0; i < g_pw_nthread; i++) { plat_thread_detach(g_pw_thread[i]); g_pw_thread[i] = NULL; }
    g_pw_nthread = 0;
    if (g_prep_thread) { plat_thread_wait(g_prep_thread, 30000); plat_thread_detach(g_prep_thread); g_prep_thread = NULL; }
    m4_report();
}
/* ---- Session 12: WHERE the driver's pipeline cache is written. The owner's freeze (2026-10-12): the preparation thread, at
 * its end, called vkGetPipelineCacheData on the ONE live cache (0.9-1 GB; twice: size, then data) while the game was being
 * played. The driver serialises under the cache's own lock; every pipeline creation and every library link of a draw takes
 * the same lock, so the render thread stood still for as long as the serialisation took, and the serialising thread ran BELOW
 * normal priority: on a PC whose CPUs are busy it is hardly scheduled, so seconds became a minute (a priority inversion
 * through the driver's lock). Now the live cache is serialised only (1) by the render thread itself while the loading barrier
 * holds a loading screen (no draw is waiting, the thread that holds the lock is the one that would wait for it, the file is
 * written by a thread of its own), and (2) on the exit path. The preparation's marker is written with the file, not before:
 * a run that dies before either leaves no marker and the next start prepares again (record reads and cache hits).
 * One call with a buffer sized from the file on disk instead of two (the size query serialises too); the two-call form is
 * the fallback. SMO_VK_PCSAVE=prep = the old behaviour (the preparation thread saves at once): for the comparison only. */
static char g_prep_marker[240];
static volatile int32_t g_pcsave_want;                /* the preparation finished: cache + marker to be written at the next safe point */
static volatile int64_t g_gap_prev, g_gap_max;      /* nvn_vk_draw.c vk_present2: the longest time between two frames that reached the window since g_gap_max was cleared */
static int g_prep_limited;                         /* SMO_VK_PREP_LIMIT (test): not the whole game: no marker */
static plat_thread *g_pcw_thread;
typedef struct { void *data; size_t n; int marker, where, one_call, prio; int64_t t_get, t_q; } PcWrite;
static void pcache_write(PcWrite *w) {
    plat_li fq; ((fq).QuadPart = plat_qpf());
    char tmp[176];
    int64_t t0 = tk();
    int ok = 0;
    snprintf(tmp, sizeof tmp, "%s.tmp", g_pcache_path);
    FILE *fp = fopen(tmp, "wb");
    if (fp) { ok = fwrite(w->data, 1, w->n, fp) == w->n; fclose(fp); if (ok) ok = plat_rename(tmp, g_pcache_path); }
    int64_t t1 = tk();
    if (w->where == 2) plat_sleep_ms(300);                 /* the frame that was held behind the driver's lock has been presented by now */
    printf("nvn_vk: pipeline cache %s: %llu KB, %s; vkGetPipelineCacheData %.0f ms (%s), on a thread of priority %d; file written in %.0f ms%s; longest time between two presented frames while the cache was read out: %.0f ms (frame %lld, %s)\n",
           ok ? "saved" : "NOT SAVED (the file could not be written)", (unsigned long long)(w->n >> 10),
           w->where == 0 ? "on the exit path" : w->where == 1 ? "by the render thread inside a held loading screen" : w->where == 3 ? "the game left, in the background or after the start (nvn_vk_pcache_save)" : "BY THE PREPARATION THREAD DURING PLAY (SMO_VK_PCSAVE=prep: the behaviour before session 12)",
           (double)w->t_get * 1000.0 / (double)fq.QuadPart, w->one_call ? "one call" : "two calls: size, then data", w->prio, (double)(t1 - t0) * 1000.0 / (double)fq.QuadPart, w->where == 1 ? " by a thread of its own" : "",
           (double)g_gap_max * 1000.0 / (double)fq.QuadPart, (long long)nvn_front_frame_next(), g_in_fight ? "IN A FIGHT" : "no fight");
    if (ok && w->marker && !g_prep_limited && g_prep_marker[0]) {
        FILE *mf = fopen(g_prep_marker, "wb");
        if (mf) { fprintf(mf, "%d containers, %lld variations\n", g_prep_nfiles, (long long)g_prep_vars); fclose(mf); printf("nvn_vk_prep: marker %s written with the pipeline cache: the next start skips the preparation\n", g_prep_marker); }
    }
    fflush(stdout);
    free(w->data);
}
static uint32_t  pcw_main(void *arg) { PcWrite *w = arg; pcache_write(w); free(w); return 0; }
/* TEST ONLY (with SMO_VK_PCSAVE=prep): while the preparation thread reads the cache out, this thread (normal priority) makes
 * the library of a stage that already has one, again and again: a hit of the same pipeline cache, what a draw's link or a
 * worker does. Its longest call says whether the driver makes pipeline creation wait behind vkGetPipelineCacheData. */
static volatile int32_t g_pcprobe_stop;
static int64_t g_pcprobe_max, g_pcprobe_n, g_pcprobe_before;
static uint32_t  pcprobe_main(void *arg) {
    VStage *src = NULL;
    (void)arg;
    plat_mutex_lock(&g_sh_lock);
    for (int i = 0; i < 4096 && !src; i++) for (VStage *v = g_vstage[i]; v; v = v->next) if (v->ok && v->stage == 1 && v->lib_state == 2 && (v->mod || v->spv) && !v->temp) { src = v; break; }
    plat_mutex_unlock(&g_sh_lock);
    if (!src) return 0;
    VkShaderModule src_mod = stage_mod_get(src);      /* the copies below use src's module: not released meanwhile */
    for (int round = 0; !g_pcprobe_stop || round < 20; round++) {
        static VStage t;
        int how;
        t = *src; t.mod = src_mod; t.lib = NULL; t.lib2 = NULL; t.lib_state = 0; t.lib2_state = 0; t.temp = 1;
        int64_t t0 = tk();
        stagelib_ensure(&t, 0, &how);
        int64_t dt = tk() - t0;
        if (t.lib) vkDestroyPipeline(V.device, t.lib, NULL);
        if (round < 20) { if (dt > g_pcprobe_before) g_pcprobe_before = dt; if (round == 19) plat_event_set((plat_event *)arg); }      /* 20 calls before the read-out begins */
        else { g_pcprobe_n++; if (dt > g_pcprobe_max) g_pcprobe_max = dt; }
        plat_sleep_ms(2);
    }
    stage_mod_put(src);
    return 0;
}
/* where: 0 the exit path, 1 the render thread inside a held loading screen, 2 the preparation thread at once (old behaviour),
 * 3 nvn_vk_pcache_save */
static void pcache_save_at(int where, int marker) {
    size_t n = 0;
    VkResult r = VK_INCOMPLETE;
    void *data = NULL;
    int one = 0;
    if (!g_pcache) return;
    if (g_pcw_thread) { plat_thread_wait(g_pcw_thread, where ? 0 : 60000); if (where && !plat_thread_wait(g_pcw_thread, 0)) return; plat_thread_detach(g_pcw_thread); g_pcw_thread = NULL; }
    plat_thread *probe = NULL;
    plat_event *ready = NULL;
    if (where == 2) { ready = plat_event_create(1, 0); g_pcprobe_stop = 0; probe = plat_thread_start32(pcprobe_main, ready, 0, "pcprobe_main"); plat_event_wait(ready, 3000); }
    g_gap_max = 0;
    int64_t t0 = tk();
    if (where != 2) {                             /* one call: the buffer is sized from the file of the last save */
        uint64_t fsize = 0;
        if (plat_file_stamp(g_pcache_path, &fsize, NULL) && fsize) {
            n = (size_t)fsize;
            n += n / 8 + (64u << 20);
            if ((data = malloc(n)) != NULL) { r = vkGetPipelineCacheData(V.device, g_pcache, &n, data); if (r == VK_SUCCESS) one = 1; else { free(data); data = NULL; } }
        }
    }
    if (!data) {
        n = 0;
        if (vkGetPipelineCacheData(V.device, g_pcache, &n, NULL) != VK_SUCCESS || !n) return;
        if (!(data = malloc(n))) return;
        if (vkGetPipelineCacheData(V.device, g_pcache, &n, data) != VK_SUCCESS) { free(data); return; }
    }
    if (probe) {
        plat_li fq; ((fq).QuadPart = plat_qpf());
        g_pcprobe_stop = 1; plat_thread_wait(probe, 30000); plat_thread_detach(probe); plat_event_destroy(ready);
        printf("nvn_vk: TEST probe: a stage library made again from the same cache by another thread (normal priority): longest call %.1f ms in the 20 calls BEFORE the read-out, %.1f ms in the %lld calls DURING it (read-out %.0f ms)\n",
               (double)g_pcprobe_before * 1000.0 / (double)fq.QuadPart, (double)g_pcprobe_max * 1000.0 / (double)fq.QuadPart, (long long)g_pcprobe_n, (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart);
    }
    PcWrite *w = calloc(1, sizeof *w);
    w->data = data; w->n = n; w->marker = marker; w->where = where; w->one_call = one; w->prio = plat_thread_get_priority(); w->t_get = tk() - t0;
    if (where == 1 && (g_pcw_thread = plat_thread_start32(pcw_main, w, 0, "pcw_main")) != NULL) return;
    pcache_write(w); free(w);
}
static void pcache_save(void) { pcache_save_at(0, plat_atomic_xchg(&g_pcsave_want, 0)); }      /* the exit path (vkd_shutdown) */
/* Android port: the process ends without the exit path (android_main.c _exit), and the held loading screen that writes the
 * cache belongs to the stage-library path phones do not take, so nothing wrote it there: every start made its ~4,400
 * pipelines from nothing again (about 100 s before the title screen on the S24 Ultra, the phone's own driver). Written
 * now when the game is left or goes to the background (GameActivity: Exit, onStop) and after a start whose pipelines
 * made ahead were not in it; skipped when the driver's data is the size of the file (nothing new). */
static volatile int32_t g_pcsave_busy;
void nvn_vk_pcache_save(const char *why) {
    if (!g_pcache) return;
    while (plat_atomic_xchg(&g_pcsave_busy, 1)) plat_sleep_ms(20);
    size_t n = 0;
    uint64_t fsize = 0;
    int have = plat_file_stamp(g_pcache_path, &fsize, NULL);
    if (vkGetPipelineCacheData(V.device, g_pcache, &n, NULL) == VK_SUCCESS && n && (!have || fsize != (uint64_t)n)) {
        printf("nvn_vk: pipeline cache, %s: the driver has %llu KB, the file %llu KB: writing it\n", why, (unsigned long long)(n >> 10), (unsigned long long)(fsize >> 10));
        fflush(stdout);
        pcache_save_at(3, plat_atomic_xchg(&g_pcsave_want, 0));
    } else printf("nvn_vk: pipeline cache, %s: nothing new (%llu KB)\n", why, (unsigned long long)(n >> 10));
    fflush(stdout);
    plat_atomic_xchg(&g_pcsave_busy, 0);
}

/* ---------------------------------------------------------------- session 6: the shader container scan
 * The game keeps its Maxwell stages in "BNSH" containers (a file of their own, or embedded in an effect / shader-database
 * file) and creates a program from a variation only when something first draws with it: FUN_71000382a0 (13.0.4) takes the
 * six stage-code pointers of one variation's program and calls nvnProgramInitialize / nvnProgramSetShaders; its caller
 * FUN_710009c9e0 sets a container up either eagerly (every variation at once) or lazily (flag bit 0).
 * Layout, read from that code and checked against the memory of the running game (SMO_VK_CSCAN_LOG=1 prints it):
 *   file header: "BNSH", byte-order mark 0xFEFF at +0x0C, offset of the file name at +0x10, offset of the first block at
 *                +0x16 (u16), file size at +0x1C;
 *   block "grsc": variation count at +0x1C (s32), pointer to the variation array at +0x20;
 *   variation (0x40 bytes): three program pointers (source / intermediate / binary) at the offsets the table the game keeps
 *                at *0x71052a32d8 names; a program holds its six stage-code pointers at the offsets of the table 0x7104470aa8;
 *   stage code: among its first words a pointer to the control section (magic 0x98761234) and one to the code section
 *                (magic 0x12345678), the two blocks nvnProgramSetShaders is given.
 * The pointers are absolute once the game has relocated the file; before that they are offsets from the file start: both
 * are accepted. The scan runs on the GUEST thread that hands over the first program of a container not seen before: every
 * variation becomes a background job (stages translated -> SPIR-V -> modules, as for a program handed over), and every
 * pair found gets the pipelines of the pass signatures other pairs of the SAME container were drawn with (now or in
 * earlier runs: pipes.bin), so a container's unseen variations are ready before the game first draws with them. */
typedef struct { uint64_t base, size, id; uint8_t head[32]; int nvar; uint64_t sigs; } Cont;
static Cont g_cont[1024];
static uint64_t g_cont_neg[1024];
static uint32_t g32(uint64_t a) { uint32_t v; memcpy(&v, (const void *)(uintptr_t)a, 4); return v; }
static uint64_t g64(uint64_t a) { uint64_t v; memcpy(&v, (const void *)(uintptr_t)a, 8); return v; }
static void cont_predict(PairRec *pr, int i) {     /* g_sh_lock held */
    if (!cpredict_on() || !D.has_vids || (pr->sigs >> i & 1)) return;  /* !has_vids: the key holds the vertex layout, which a signature does not know */
    pr->sigs |= 1ull << i;
    PKey k = g_sig[i].k;
    k.vs = pr->vs->id; k.fs = pr->fs ? pr->fs->id : 0; k.sshade = pr->fs ? pr->sshade : 0;
    uint64_t h = PK_HASH(&k);
    if (pipe_find(&k, h)) return;
    Job *j = calloc(1, sizeof *j);
    j->kind = 1; j->pipe = pipe_new(&k, pr->vs, pr->fs, h, 0); j->pipe->predicted = 1;
    g_pred_made++; g_cs_pred++;
    job_push_bg(j);
}
static void cont_learn(PairRec *pr) {              /* g_sh_lock held: a pair of a container was drawn, or was just found by the scan */
    if (!pr->cont || !g_cpredict) return;
    Cont *c = &g_cont[pr->cont - 1];
    uint64_t fresh = pr->used & ~c->sigs;
    if (fresh) {
        c->sigs |= fresh;
        for (PairRec *q = g_pair_all; q; q = q->all) if (q->cont == pr->cont) for (int i = 0; i < g_nsig; i++) if (fresh >> i & 1) cont_predict(q, i);
    }
    for (int i = 0; i < g_nsig; i++) if (c->sigs >> i & 1) cont_predict(pr, i);
}
/* The container around a control section: the nearest "BNSH" header below it whose file size reaches it; 0 when none. */
/* Session 8: *neg_lo (when the search fails) = the lowest address for which this failure also holds: no header lies at a
 * step between it and `control`, and what lies below does not reach it. */
/* `budget` (ticks, 0 = none): the search gives up after that long, as a failure. Measured without it (runs s8a..s8d): the
 * search below ONE pool of the loading's last frames, where no header is found, took 346-407 ms on the render thread
 * (VirtualQuery over an area cut into very many regions, memory not touched before) = the frame of 362-441 ms at the
 * start of the fight. A search that finds its container takes 0.0-0.6 ms, 5.4 ms for the largest container seen. */
static int64_t g_cs_gaveup;
static uint64_t cont_find(uint64_t control, uint64_t *size, uint64_t *neg_lo, int64_t budget) {
    uint64_t step = g_cscan_step, a = control & ~(step - 1), stop = control > (g_cscan_reach << 20) ? control - (g_cscan_reach << 20) : 0x10000;
    int64_t t0 = tk();
    unsigned nstep = 0;
    *neg_lo = 0;
    if ((control - GUEST_BASE < 0x10000000)) return 0;        /* inside the game's own image (0x7100000000 + 256 MB): a program built into the exe, no container; the image is thousands of small regions for VirtualQuery (40 ms a search, measured) */
    for (int regions = 0; a >= stop && regions < 256; regions++) {
        plat_vm_info mi;
        if (!plat_vm_query((const void *)(uintptr_t)a, &mi) || !(mi.prot & PLAT_PROT_R)) break;
        uint64_t lo = (uint64_t)mi.base;
        if (lo < stop) lo = stop;
        if (budget && tk() - t0 > budget) { plat_atomic_inc(&g_cs_gaveup); *neg_lo = a + step; return 0; }
        for (; a >= lo; a -= step) {
            if (budget && (++nstep & 255) == 0 && tk() - t0 > budget) { plat_atomic_inc(&g_cs_gaveup); *neg_lo = a + step; return 0; }
            if (g32(a) == 0x48534E42u && (g32(a + 0xC) & 0xffff) == 0xFEFFu) {
                uint64_t sz = g32(a + 0x1C);
                if (sz < 0x60 || control >= a + sz) { *neg_lo = a + (sz < step ? step : sz); return 0; }
                *size = sz;
                return a;
            }
        }
    }
    *neg_lo = a + step;
    return 0;
}
/* Session 8. A search that finds nothing reads up to 64 MB of the game's memory, one word per 4 KB: 5-8 ms, and 346 ms
 * once on cold memory (measured, run s8a). When the fighters enter, the game makes ten and more programs in ONE frame whose
 * variation lies in no container the search can find (frame 2029 of s8a: 10 searches of 7-8 ms = the 70 ms hitch), and the
 * old negative cache knew only the exact address. A failed search now leaves the INTERVAL it proved empty; an address in it
 * fails at once, an address up to 1 MB above it only has the steps in between looked at. The intervals are dropped when the
 * game lays a pool over a container's code (nvn_front_pool_made: new containers are announced that way) and after 600 frames. */
typedef struct { uint64_t lo, hi; long long frame; } NegIv;
static NegIv g_negiv[16];
static int g_negiv_i;
static int64_t g_cs_neg_hit, g_cs_neg_ext, g_cs_search;
static int cont_range_empty(uint64_t above, uint64_t control) {      /* 1: readable and no header at a step in (above, control] */
    uint64_t step = g_cscan_step, a = control & ~(step - 1);
    while (a > above) {
        plat_vm_info mi;
        if (!plat_vm_query((const void *)(uintptr_t)a, &mi) || !(mi.prot & PLAT_PROT_R)) return 0;
        uint64_t lo = (uint64_t)mi.base;
        for (; a > above && a >= lo; a -= step) if (g32(a) == 0x48534E42u) return 0;
    }
    return 1;
}
static int cont_stage(uint64_t control, uint64_t data, SSrc *o) {      /* as nvnProgramSetShaders reads a stage (nvn_gl.c prog_set_shaders): 0 vertex, 1 fragment, 2 compute, -1 none, -2 a stage this back end does not take */
    static const int8_t stage_of_type[16] = {-1, 0, 3, 4, 2, 1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
    uint32_t ctl[8];
    memset(o, 0, sizeof *o);
    int len = (int)g32(control + 0x6f8);
    if (len <= 0 || len > (4 << 20)) return -1;
    memcpy(ctl, (const void *)(uintptr_t)(control + 0x6f0), 32);
    if (g32(control + 0x714) == 5) {
        o->stage = 5; o->code = (const uint8_t *)(uintptr_t)data; o->code_len = len;
        for (int k = 0; k < 3; k++) o->local[k] = g32(control + 0x748 + (uint64_t)k * 4);
        o->smem = g32(control + 0x754); o->lmem = g32(control + 0x758);
        if (ctl[3] && ctl[4]) { o->cdata = o->code + ctl[4]; o->cdata_size = ctl[3]; }
        {   static int nl; if (getenv("SMO_VK_CSLOG") && nl++ < 40) {      /* SMO debug aid: the compute control section as read */
                printf("nvn_vk_cs: compute %d bytes: group %u x %u x %u, smem %u, lmem %u | control +0x740..+0x760:", len, o->local[0], o->local[1], o->local[2], o->smem, o->lmem);
                for (int k = 0; k < 8; k++) printf(" %08x", g32(control + 0x740 + (uint64_t)k * 4));
                printf("\n"); } }
        return 2;
    }
    if (g32(data) != 0x12345678u) return -1;
    int s = stage_of_type[(g32(data + 0x30) >> 10) & 15];
    if (s < 0) return -1;
    if (s > 1) return -2;
    o->stage = s; o->code = (const uint8_t *)(uintptr_t)(data + 0x30); o->code_len = len;
    if (ctl[3] && ctl[4]) { o->cdata = o->code - 0x30 + ctl[4]; o->cdata_size = ctl[3]; }
    return s;
}
/* Walks the container at base (size bytes, all readable): one background job per variation. Returns the variation count;
 * `tag` = 1 + the container's index, for the pairs. */
/* obase (session 7): the container is a COPY at `base` of what lies at obase in the game's memory (walked on a worker, not
 * on the game's thread): a pointer into the original is moved into the copy. 0 = walked in place / a file. */
#define CW_RB(p) ((obase && (p) >= obase && (p) < obase + size) ? (p) - obase + base : (p))
static int cont_walk(uint64_t base, uint64_t size, int tag, int *njobs, uint64_t obase) {
    uint64_t end = base + size, blk = base + (g32(base + 0x14) >> 16), voff[3] = {0, 8, 0x10}, soff[6] = {8, 0x10, 0x18, 0x20, 0x28, 0x30};
    *njobs = 0;
    if (blk + 0x28 > end || g32(blk) != 0x63737267u) return -1;      /* "grsc" */
    int nvar = (int)g32(blk + 0x1C);
    uint64_t vars = g64(blk + 0x20);
    vars = CW_RB(vars);
    if (vars < size) vars += base;                 /* not relocated yet */
    if (nvar <= 0 || nvar > 200000 || vars < base || vars + (uint64_t)nvar * 0x40 > end) return -1;
    if (g_game_tables) {                           /* the game's own offset tables (13.0.4); the defaults above are what they held when read */
        uint64_t t = SMO_UNPORTED ? g64(0) : 0;   /* SSBU 13.0.4 table address: no SMO equivalent yet */
        for (int i = 0; i < 3 && t; i++) { uint64_t v = g64(t + (uint64_t)i * 8); if (v < 0x40) voff[i] = v; }
        for (int i = 0; i < 6; i++) { uint64_t v = 0; (void)i;   /* SSBU 13.0.4 table address */ if (v && v < 0x70) soff[i] = v; }
    }
    for (int v = 0; v < nvar; v++) {
        SSrc s[3];
        int has[3] = {0, 0, 0}, bad = 0;
        for (int pi = 2; pi >= 0 && !has[0] && !has[2]; pi--) {      /* binary program first */
            uint64_t prog = g64(vars + (uint64_t)v * 0x40 + voff[pi]);
            prog = CW_RB(prog);
            if (prog && prog < size) prog += base;
            if (prog < base || prog + 0x70 > end) continue;
            for (int st = 0; st < 6; st++) {
                uint64_t code = g64(prog + soff[st]), control = 0, data = 0;
                code = CW_RB(code);
                if (code && code < size) code += base;
                if (code < base || code + 0x40 > end) continue;
                /* stage code: {u64 GPU address (the game fills it), control pointer, code pointer, u32 code size, u32 control size} */
                control = g64(code + 8); data = g64(code + 16);
                control = CW_RB(control); data = CW_RB(data);
                if (control && control < size) control += base;
                if (data && data < size) data += base;
                if (control < base || control + 0x760 > end || g32(control) != 0x98761234u) control = 0;
                if (data < base || data + 0x40 > end) data = 0;
                if (g_cscan_log && v == 0) { printf("nvn_vk_cscan:   variation 0 program %d stage slot %d: code struct at +%llx: %016llx %016llx %016llx %016llx | control +%llx, data +%llx\n", pi, st, (unsigned long long)(code - base),
                                                    (unsigned long long)g64(code), (unsigned long long)g64(code + 8), (unsigned long long)g64(code + 16), (unsigned long long)g64(code + 24), (unsigned long long)(control ? control - base : 0), (unsigned long long)(data ? data - base : 0)); }
                if (!control || !data) continue;
                SSrc one;
                int k = cont_stage(control, data, &one);
                if (k == -2) bad = 1;
                if (k < 0) continue;
                if ((uint64_t)(uintptr_t)one.code + (uint64_t)one.code_len > end || (one.cdata && ((uint64_t)(uintptr_t)one.cdata < base || (uint64_t)(uintptr_t)one.cdata + one.cdata_size > end))) continue;
                one.serial = -(v + 1);
                s[k] = one; has[k] = 1;
            }
        }
        if (bad || (!has[0] && !has[2])) continue;
        if (tag == -3) {                           /* session 10: the index only (which code belongs to which container file) */
            uint64_t hk[3] = {0, 0, 0};
            for (int i = 0; i < 3; i++) if (has[i]) { hk[i] = ssrc_hb(&s[i]); if (i < 2 && (!g_pix_lo || (uint64_t)(uintptr_t)s[i].code < g_pix_lo)) g_pix_lo = (uint64_t)(uintptr_t)s[i].code; }
            pix_add(fnv(0xcbf29ce484222325ULL, hk, sizeof hk), g_pix_cur);      /* the key is the VARIATION (all its stages): single stage codes are shared by many containers (first attempt, run s10n3: one program announced a container, whose variations announced others: 40 files in four frames) */
            (*njobs)++;
            continue;
        }
        size_t need = 0;
        for (int i = 0; i < 3; i++) if (has[i]) need += (size_t)s[i].code_len + s[i].cdata_size + 16;
        Job *j = calloc(1, sizeof *j + need);
        uint8_t *d = j->data;
        j->cont = tag < 0 ? 0 : tag;               /* tag -1 / -2 (session 10): a container of the preparation, read from the game's data: no pair bookkeeping, its own queue (-1 made into memory, -2 into the cache only); -4: a container file announced from the index (background queue, as the scan's) */
        j->prep = tag == -4 ? 3 : tag < 0 ? -tag : 0;
        for (int i = 0; i < 3; i++) if (has[i]) job_copy_src(j, &d, i, &s[i]);
        if (tag >= 0) plat_atomic_add(&g_cs_bytes, (int64_t)need);
        plat_mutex_lock(&g_sh_lock);
        if (holdlog_on() && !g_offline) for (int i = 0; i < 2; i++) if (has[i]) ho_note(ssrc_hb(&s[i]), tag < 0 ? 2 : 1);
        if (tag < 0 && tag != -4) job_push_prep(j); else job_push_bg(j);
        plat_mutex_unlock(&g_sh_lock);
        (*njobs)++;
    }
    return nvar;
}
/* GUEST thread, nvnProgramSetShaders (front end), once per stage handed over: `control` = the guest address of its control
 * section. A container not met before is scanned whole. */
void nvn_vk_container_seen(uint64_t control, uint64_t prog) {
    if (!g_cscan || !g_m4_on || !control || !prog) return;
    if (g_cscan_log) { static int32_t nl; if (plat_atomic_inc(&nl) <= 6) { printf("nvn_vk_cscan: control %llx, variation program %llx:", (unsigned long long)control, (unsigned long long)prog); for (int i = 0; i < 16; i++) printf(" %llx", (unsigned long long)g64(prog + (uint64_t)i * 8)); printf("\n"); } }
    int from_pool = control == prog;               /* nvn_front_pool_made: a container's code section was given a pool */
    control = prog;                                /* the address the container is looked for around */
    if (from_pool && g_pix_ready) {                /* session 10: the pool's first code, looked up in the index of the game's containers: no header search needed */
        plat_vm_info mi;
        if (plat_vm_query((const void *)(uintptr_t)control, &mi) && (mi.prot & PLAT_PROT_R) && control + 0x30 + 1024 <= (uint64_t)mi.base + mi.size) {
            uint64_t k = fnv(0xcbf29ce484222325ULL, (const void *)(uintptr_t)(control + 0x30), 1024);
            int hit = 0;
            for (int f = 0; f < 1024; f++) if (g_pix_pool[f] == k && k) {
                hit = 1;
                if (g_pix_announced[f]) continue;
                Job *j = calloc(1, sizeof *j);
                j->kind = 8; j->cont = f;
                plat_mutex_lock(&g_sh_lock);
                job_push(j);
                plat_mutex_unlock(&g_sh_lock);
            }
            plat_atomic_inc(hit ? &g_pix_pool_hit : &g_pix_pool_miss);
            if (hit) return;
            {   /* session 11: which pools the index does not know (first 12) */
                static int32_t nl;
                if (plat_atomic_inc(&nl) <= 12) {
                    const uint8_t *b = (const uint8_t *)(uintptr_t)control;
                    printf("nvn_vk_prep: pool at %llx NOT in the index (frame %lld, %s): region of %llu KB from %llx; first words %02x%02x%02x%02x %02x%02x%02x%02x, at +0x30: %02x%02x%02x%02x %02x%02x%02x%02x\n", (unsigned long long)control, (long long)nvn_front_frame_next(), g_in_fight ? "IN A FIGHT" : "no fight",
                           (unsigned long long)(mi.size >> 10), (unsigned long long)mi.base, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[0x30], b[0x31], b[0x32], b[0x33], b[0x34], b[0x35], b[0x36], b[0x37]);
                }
            }
        }
    }
    unsigned ns = (unsigned)((control * 0x9E3779B97F4A7C15ull) >> 54);
    static int negiv_on = -1;
    if (negiv_on < 0) negiv_on = !(getenv("SMO_VK_CSCAN_NEGIV") && !atoi(getenv("SMO_VK_CSCAN_NEGIV")));      /* =0: every address searched, as before session 8 */
    long long frame = nvn_front_frame_next();
    int ext = -1;
    uint64_t ext_hi = 0;
    plat_mutex_lock(&g_sh_lock);
    for (int i = 0; i < g_ncont; i++) if (control - g_cont[i].base < g_cont[i].size) {
        if (!memcmp(g_cont[i].head, (const void *)(uintptr_t)g_cont[i].base, 32)) { plat_mutex_unlock(&g_sh_lock); return; }
        g_cont[i].size = 0;                        /* the memory holds something else now */
    }
    if (g_cont_neg[ns] == control) { plat_mutex_unlock(&g_sh_lock); return; }
    /* Session 10: near a fight a program handed over is NOT searched for its container when the index of the game's
     * containers exists. PINNED (runs s10ip Intel, s10n5 NVIDIA): the main thread's 100-300 ms inside nvnProgramSetShadersExt
     * in fight frames were this search (27-272 ms a call, "search" part of the nvn_setsh line; its 10 ms budget is only
     * looked at every 256 steps and a step can be a page fault on memory the system had trimmed). The index names the
     * container from the program's variation instead (job_prog), and its stages are in the cache from the preparation. */
    if (!from_pool && g_pix_ready && fight_recent()) { g_cs_skipped++; plat_mutex_unlock(&g_sh_lock); return; }
    if (from_pool) memset(g_negiv, 0, sizeof g_negiv);
    else if (negiv_on) for (int i = 0; i < 16; i++) {
        NegIv *v = &g_negiv[i];
        if (!v->hi || frame - v->frame >= 600) continue;
        if (control >= v->lo && control <= v->hi) { g_cs_neg_hit++; plat_mutex_unlock(&g_sh_lock); return; }
        if (control > v->hi && control - v->hi <= (1u << 20)) { ext = i; ext_hi = v->hi; }
    }
    plat_mutex_unlock(&g_sh_lock);
    int64_t t0 = tk();
    if (ext >= 0 && cont_range_empty(ext_hi, control)) {      /* nothing new between the proved interval and this address: the same failure */
        plat_mutex_lock(&g_sh_lock);
        if (g_negiv[ext].hi == ext_hi) g_negiv[ext].hi = control;
        g_cs_neg_ext++;
        plat_mutex_unlock(&g_sh_lock);
        nvn_setsh_part[2] += tk() - t0; plat_atomic_add(&g_cs_tk, tk() - t0);
        return;
    }
    uint64_t size = 0, neg_lo = 0, base = 0;
    {   /* the budget: 10 ms; 20 ms for a pool outside a fight (loading). SMO_VK_CSCAN_BUDGET=<ms> (0 = none, as before session 8) */
        static int bms = -1; static int64_t fqq;
        if (bms < 0) { plat_li f; ((f).QuadPart = plat_qpf()); fqq = f.QuadPart; bms = getenv("SMO_VK_CSCAN_BUDGET") ? atoi(getenv("SMO_VK_CSCAN_BUDGET")) : 10; }
        base = cont_find(control, &size, &neg_lo, (int64_t)bms * (from_pool && !fight_recent() ? 2 : 1) * fqq / 1000);
    }
    plat_atomic_inc(&g_cs_search);
    nvn_setsh_part[2] += tk() - t0;
    if (g_cscan_log && (control - GUEST_BASE >= 0x10000000)) {
        static int32_t nl, nl2;
        plat_li fq; ((fq).QuadPart = plat_qpf());
        double ms = (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart;
        if (plat_atomic_inc(&nl) <= 40 || (ms > 2.0 && plat_atomic_inc(&nl2) <= 200)) { printf("nvn_vk_cscan: frame %lld: control %llx -> container %llx (%llu KB), %.1f ms%s\n", frame, (unsigned long long)control, (unsigned long long)base, (unsigned long long)(size >> 10), ms, from_pool ? " (pool)" : ""); fflush(stdout); }
    }
    if (!base) {
        plat_mutex_lock(&g_sh_lock);
        g_cont_neg[ns] = control;
        if (neg_lo && !from_pool) { NegIv *v = &g_negiv[g_negiv_i++ & 15]; v->lo = neg_lo < control ? neg_lo : control; v->hi = control; v->frame = frame; }
        plat_mutex_unlock(&g_sh_lock);
        plat_atomic_add(&g_cs_tk, tk() - t0);
        return;
    }
    uint64_t id = fnv(0xcbf29ce484222325ULL, (const void *)(uintptr_t)base, 32);
    {   uint32_t no = g32(base + 0x10);            /* the file name */
        if (no && no + 2 < size) id = fnv(id, (const void *)(uintptr_t)(base + no), strnlen((const char *)(uintptr_t)(base + no), (size_t)(size - no) < 96 ? (size_t)(size - no) : 96)); }
    int idx = -1, known = 0;
    plat_mutex_lock(&g_sh_lock);
    for (int i = 0; i < g_ncont; i++) if (g_cont[i].id == id) { idx = i; known = g_cont[i].size != 0 || g_cont[i].nvar > 0; if (g_cont[i].base == base && g_cont[i].size) { plat_mutex_unlock(&g_sh_lock); return; } }
    if (idx < 0 && g_ncont < 1024) { idx = g_ncont++; memset(&g_cont[idx], 0, sizeof g_cont[idx]); g_cont[idx].id = id; }
    if (idx >= 0) { g_cont[idx].base = base; g_cont[idx].size = size; memcpy(g_cont[idx].head, (const void *)(uintptr_t)base, 32); }
    plat_mutex_unlock(&g_sh_lock);
    if (idx < 0 || known) return;                  /* the same file loaded again at another address: its pairs are known */
    if (!(getenv("SMO_VK_CSCAN_INLINE") && atoi(getenv("SMO_VK_CSCAN_INLINE")))) {
        /* Session 7: the walk (hashing and copying every variation: 20-70 ms for a fighter's effect container, measured as
         * "main: graphics call: nvnProgramSetShadersExt" in the frames where the fighters enter, runs s7fn2 / s7fi2 / s7gn2)
         * is done by a worker on a COPY of the container; the game's thread only pays the copy. SMO_VK_CSCAN_INLINE=1 = as before. */
        Job *j = calloc(1, sizeof *j);
        void *copy = malloc((size_t)size);
        if (j && copy) {
            int64_t tc = tk();
            memcpy(copy, (const void *)(uintptr_t)base, (size_t)size);
            nvn_setsh_part[3] += tk() - tc;
            j->kind = 4; j->cont = idx + 1; j->cbase = (uint64_t)(uintptr_t)copy; j->csize = size; j->cobase = base;
            g_cont[idx].nvar = 1;
            plat_atomic_inc(&g_cs_scans); plat_atomic_add(&g_cs_tk, tk() - t0);
            plat_mutex_lock(&g_sh_lock);
            job_push(j);
            plat_mutex_unlock(&g_sh_lock);
            return;
        }
        free(j); free(copy);
    }
    int njobs = 0, nvar = cont_walk(base, size, idx + 1, &njobs, 0);
    g_cont[idx].nvar = nvar > 0 ? nvar : 1;
    plat_atomic_inc(&g_cs_scans); plat_atomic_add(&g_cs_vars, nvar > 0 ? nvar : 0); plat_atomic_add(&g_cs_jobs, njobs); plat_atomic_add(&g_cs_tk, tk() - t0);
    if (g_cscan_log || nvar < 0) {
        uint32_t no = g32(base + 0x10);
        char name[64] = "";
        if (no && no + 2 < size) snprintf(name, sizeof name, "%.60s", (const char *)(uintptr_t)(base + no));
        printf("nvn_vk_cscan: container #%d \"%s\" at %llx, %llu KB, %d variations, %d queued (frame %lld, %s)%s\n", idx, name, (unsigned long long)base, (unsigned long long)(size >> 10), nvar, njobs, nvn_front_frame_next(),
               g_in_fight ? "IN A FIGHT" : "no fight", nvar < 0 ? ": NOT UNDERSTOOD (no grsc block or variation array out of the file)" : "");
        fflush(stdout);
    }
}
/* ---------------------------------------------------------------- Session 10: the PREPARATION, in the game, in the background
 * Whether a stage is ready must not depend on WHEN the game hands its container over (session 9: every hold left in a fight
 * came from one container handed over about 300 frames into the fight). With a library per stage (SMO_VK_GPL=2) a stage
 * needs no partner and no pass, so every stage of every container of the game's data can be made ahead: this thread reads the
 * containers (the folder tools_vk/bnsh_extract.py writes from data.arc: ..\cache\vk_containers, or SMO_VK_CONTAINERS), largest
 * first (the largest is the effect container every fight of the test hands over at "GO"), and queues each variation on g_pq.
 * The workers make stage + module + library exactly as for a program the game hands over, keyed by the same code hash, so
 * when the game does hand the container over every stage is found made. Workers on this queue run below normal priority
 * (lowest, and at most g_prep_fight_cap of them, in a fight); the game's own work always goes first; nobody waits for it.
 * At the end the driver's pipeline cache is written, so a later start pays file reads and cache hits only.
 * SMO_VK_PREP=0 off, =1 on also without libraries (stages only); SMO_VK_PREP_FIGHT=<n> workers in a fight (0 = pause). */
#ifdef _WIN32
#include <psapi.h>
#endif
static int g_prep_nfiles, g_prep_read, g_prep_bad;
static int64_t g_prep_t0, g_prep_t1, g_prep_vars, g_prep_fight_frames;
static plat_thread *g_prep_thread;
static char g_prep_marker[240];
static int g_prep_marked;
static void pcache_save(void);
static volatile int g_store_pct;
#include "nvn_vk_store.c"                          /* session 11: the container store made by the host from data.arc */
static int prepfile_cmp(const void *a, const void *b) { const PrepFile *x = a, *y = b; return x->size < y->size ? 1 : x->size > y->size ? -1 : strcmp(x->name, y->name); }
static void prep_line(const char *what) {
    size_t pm_ws = 0, pm_priv = 0;
    plat_li fq; ((fq).QuadPart = plat_qpf());
    long long made = 0, libs = 0;
    plat_process_memory(&pm_ws, &pm_priv, NULL);
    plat_mutex_lock(&g_sh_lock);
    for (int i = 0; i < 4096; i++) for (VStage *v = g_vstage[i]; v; v = v->next) { if (v->ok) made++; if (v->lib) libs++; if (v->lib2) libs++; }
    long long q = (long long)g_pq_queued, d = (long long)g_pq_done;
    plat_mutex_unlock(&g_sh_lock);
    printf("nvn_vk_prep: %s: %d of %d containers read, %lld variations, %lld of %lld done by the workers, %.1f s after its start (frame %lld, %s); stage variants in memory %lld, stage libraries %lld; process memory: %llu MB private, %llu MB working set\n",
           what, g_prep_read, g_prep_nfiles, (long long)g_prep_vars, d, q, (double)((g_prep_t1 ? g_prep_t1 : tk()) - g_prep_t0) / (double)fq.QuadPart, (long long)nvn_front_frame_next(), g_in_fight ? "IN A FIGHT" : "no fight",
           made, libs, (unsigned long long)(pm_priv >> 20), (unsigned long long)(pm_ws >> 20));
    fflush(stdout);
}
static int prep_list(const char *dir) {
    g_prep_nfiles = 0;
    plat_dir *d = plat_dir_open(dir);
    const char *name;
    int is_dir;
    int64_t size;
    while (d && plat_dir_next(d, &name, &is_dir, &size)) {
        size_t len = strlen(name);
        if (is_dir || len < 6 || plat_stricmp(name + len - 5, ".bnsh")) continue;
        if (g_prep_nfiles < 1024 && len < 40) { strcpy(g_prep_file[g_prep_nfiles].name, name); g_prep_file[g_prep_nfiles++].size = (uint32_t)size; }
    }
    plat_dir_close(d);
    return g_prep_nfiles;
}
static uint32_t  prep_main(void *arg) {
    /* session 11: the default store is the one the HOST writes (nvn_vk_store.c: 393 containers of effect / container files
     * + the layout archives' ones); the folder of the Python tool (..\cache\vk_containers) is used only when named. */
    const char *dir = getenv("SMO_VK_CONTAINERS") ? getenv("SMO_VK_CONTAINERS") : "../cache/vk_containers2";
    char path[400];
    plat_li fq; ((fq).QuadPart = plat_qpf());
    (void)arg;
    /* Session 12: the store belongs to ONE data.arc. `store_source.txt` in the store's folder holds the archive's size and
     * modification time; an archive that differs (a game update, another dump) makes the store stale: its *.bnsh files and
     * the preparation's marker are removed and the store is built again. A store without the file (made before session 12)
     * is taken as belonging to the archive that is there now and gets the file. */
    char stamp[96] = "", spath[400];
    int stale = 0;
    {   const char *rom = getenv("SMO_ROMFS");
        char arc[400];
        uint64_t asize = 0, atime = 0;
        snprintf(arc, sizeof arc, "%s/data.arc", rom && rom[0] ? rom : "../romfs");
        if (plat_file_stamp(arc, &asize, &atime)) snprintf(stamp, sizeof stamp, "data.arc size %llu time %016llx\n", (unsigned long long)asize, (unsigned long long)atime);
        snprintf(spath, sizeof spath, "%s/store_source.txt", dir);
        FILE *sf = fopen(spath, "rb");
        char was[96] = "";
        if (sf) { if (!fgets(was, sizeof was, sf)) was[0] = 0; fclose(sf); }
        if (stamp[0] && was[0] && strcmp(stamp, was)) {
            stale = 1;
            printf("nvn_vk_store: STALE: the container store in %s was made from another data.arc (%.60s now: %.60s): its files and the preparation's marker are removed, the store is built again\n", dir, was, stamp);
            if (prep_list(dir)) for (int i = 0; i < g_prep_nfiles; i++) { snprintf(path, sizeof path, "%s/%s", dir, g_prep_file[i].name); plat_remove(path); }
            plat_remove(g_prep_marker); g_prep_marked = 0;
            plat_remove(spath);
        }
    }
    snprintf(path, sizeof path, "%s/store_building.txt", dir);
    if (!prep_list(dir) || plat_exists(path)) {
        g_prep_state = 5;                          /* the store is being built: the progress overlay says so */
        vks_build(dir);
        prep_list(dir);
        stale = 1;
    }
    if (stamp[0] && g_prep_nfiles && (stale ||!plat_exists(spath))) { FILE *sf = fopen(spath, "wb"); if (sf) { fputs(stamp, sf); fclose(sf); } }
    if (!g_prep_nfiles) {
        g_prep_state = 3;
        printf("nvn_vk_prep: NO PREPARATION: no *.bnsh file in %s and none could be made from data.arc. A container the game hands over inside a fight will be translated and compiled at its draws.\n", dir);
        return 0;
    }
    g_prep_state = 0;
    qsort(g_prep_file, (size_t)g_prep_nfiles, sizeof g_prep_file[0], prepfile_cmp);
    snprintf(g_prep_dir, sizeof g_prep_dir, "%s", dir);
    {   /* the index: every stage code of every file -> its file (hashing only) */
        int64_t ti = tk();
        long long bytes = 0;
        for (int i = 0; i < g_prep_nfiles && !g_m4_quit; i++) {
            snprintf(path, sizeof path, "%s/%s", dir, g_prep_file[i].name);
            FILE *fp = fopen(path, "rb");
            if (!fp) continue;
            size_t n = g_prep_file[i].size;
            uint8_t *raw = n >= 0x60 ? malloc(n + 128) : NULL, *buf = raw ? raw + 16 : NULL;
            if (buf && fread(buf, 1, n, fp) == n && g32((uint64_t)(uintptr_t)buf) == 0x48534E42u) {
                int nj = 0;
                g_pix_cur = i; g_pix_lo = 0;
                cont_walk((uint64_t)(uintptr_t)buf, (uint64_t)n, -3, &nj, 0);
                if (g_pix_lo && g_pix_lo + 1024 <= (uint64_t)(uintptr_t)buf + n) g_pix_pool[i] = fnv(0xcbf29ce484222325ULL, (const void *)(uintptr_t)g_pix_lo, 1024);
                bytes += (long long)n;
                {   uint32_t no = g32((uint64_t)(uintptr_t)buf + 0x10);
                    char nm[48] = "";
                    if (no && no + 40 < n) snprintf(nm, sizeof nm, "%.40s", (const char *)buf + no);
                    g_prep_file[i].layout = strstr(nm, "ArchiveShader") != NULL;
                }
            }
            free(raw);
            fclose(fp);
        }
        for (int i = 0; i < g_prep_keep && i < 1024; i++) g_pix_announced[i] = 1;      /* made into memory by this thread anyway */
        g_pix_ready = 1;
        printf("nvn_vk_prep: index of the game's containers ready %.1f s after the start of the preparation (frame %lld): %d files, %lld MB, %lld (variation, file) entries, %lld of them a variation that another file holds too\n", (double)(tk() - ti) / (double)fq.QuadPart, (long long)nvn_front_frame_next(), g_prep_nfiles, bytes >> 20, (long long)g_pix_n, (long long)g_pix_shared);
        fflush(stdout);
    }
    int todo = g_prep_marked && g_prep_nfiles > g_prep_keep ? g_prep_keep : g_prep_nfiles;      /* marked: an earlier run prepared everything; only the containers kept in memory */
    if (getenv("SMO_VK_PREP_LIMIT") && atoi(getenv("SMO_VK_PREP_LIMIT")) > 0 && atoi(getenv("SMO_VK_PREP_LIMIT")) < todo) { todo = atoi(getenv("SMO_VK_PREP_LIMIT")); g_prep_limited = 1; printf("nvn_vk_prep: TEST: only the first %d containers are prepared (SMO_VK_PREP_LIMIT): no marker will be written\n", todo); }
    plat_thread_set_priority(NULL, PLAT_PRIO_BELOW);
    g_prep_t0 = tk();
    g_prep_state = 1;
    prep_line("start");
    int64_t last = tk();
    /* session 11, the ORDER: (1) the files whose pool an earlier run saw laid INSIDE a fight (late_containers.txt), (2) the
     * layout archives' containers, smallest first (124 files, 9.6 MB: 12 of the 13 pools laid inside the first fight of run
     * s11n1 were of this kind: the fight's own screen layouts), (3) the others, largest first as before. Containers kept in
     * memory (SMO_VK_PREP_KEEP, off) keep their old place: the first g_prep_keep of the size order. */
    static int ord[1024];
    int no = 0, nlate = 0, nlay = 0;
    {   FILE *lf = fopen(vkc_file("late_containers.txt"), "rb");
        char ln[80];
        while (lf && fgets(ln, sizeof ln, lf)) { ln[strcspn(ln, "\r\n")] = 0; for (int i = 0; i < g_prep_nfiles; i++) if (!strcmp(ln, g_prep_file[i].name)) g_prep_file[i].late = 1; }
        if (lf) fclose(lf);
    }
    for (int i = 0; i < g_prep_keep && i < g_prep_nfiles; i++) ord[no++] = i;
    for (int i = g_prep_keep > 0 ? g_prep_keep : 0; i < g_prep_nfiles; i++) if (g_prep_file[i].late) { ord[no++] = i; nlate++; }
    for (int i = g_prep_nfiles - 1; i >= (g_prep_keep > 0 ? g_prep_keep : 0); i--) if (!g_prep_file[i].late && g_prep_file[i].layout) { ord[no++] = i; nlay++; }
    for (int i = g_prep_keep > 0 ? g_prep_keep : 0; i < g_prep_nfiles; i++) if (!g_prep_file[i].late && !g_prep_file[i].layout) ord[no++] = i;
    printf("nvn_vk_prep: order: %d file(s) whose pool an earlier run saw laid inside a fight, then %d layout-archive containers (smallest first), then %d others (largest first)\n", nlate, nlay, no - nlate - nlay);
    for (int oi = 0; oi < todo && !g_m4_quit; oi++) {
        int i = ord[oi];
        snprintf(path, sizeof path, "%s/%s", dir, g_prep_file[i].name);
        FILE *fp = fopen(path, "rb");
        if (!fp) continue;
        size_t n = g_prep_file[i].size;
        uint8_t *raw = n >= 0x60 ? malloc(n + 128) : NULL, *buf = raw ? raw + 16 : NULL;
        if (buf && fread(buf, 1, n, fp) == n && g32((uint64_t)(uintptr_t)buf) == 0x48534E42u) {
            int nj = 0, nv = cont_walk((uint64_t)(uintptr_t)buf, (uint64_t)n, i < g_prep_keep ? -1 : -2, &nj, 0);
            if (nv < 0) g_prep_bad++; else g_prep_vars += nv;
        }
        free(raw);                                  /* the jobs hold their own copy of the code */
        fclose(fp);
        g_prep_read = oi + 1;
        if (i == g_prep_keep - 1) {                /* the containers made into memory alone, so that their end is in the log */
            plat_mutex_lock(&g_sh_lock);
            while (g_pq_done < g_pq_queued && !g_m4_quit) plat_cond_wait(&g_sh_cv, &g_sh_lock, 100);
            plat_mutex_unlock(&g_sh_lock);
            prep_line("the containers made into memory (the largest first) are done");
        }
        plat_mutex_lock(&g_sh_lock);          /* not more than 600 copies of code waiting */
        while (g_pq_queued - g_pq_done > 600 && !g_m4_quit) {
            plat_cond_wait(&g_sh_cv, &g_sh_lock, 200);
            if (tk() - last > 10 * fq.QuadPart) { last = tk(); plat_mutex_unlock(&g_sh_lock); prep_line("progress"); plat_mutex_lock(&g_sh_lock); }
        }
        plat_mutex_unlock(&g_sh_lock);
    }
    plat_mutex_lock(&g_sh_lock);
    while (g_pq_done < g_pq_queued && !g_m4_quit) {
        plat_cond_wait(&g_sh_cv, &g_sh_lock, 200);
        if (tk() - last > 10 * fq.QuadPart) { last = tk(); plat_mutex_unlock(&g_sh_lock); prep_line("progress"); plat_mutex_lock(&g_sh_lock); }
    }
    int whole = g_pq_done == g_pq_queued && g_prep_read == todo;
    plat_mutex_unlock(&g_sh_lock);
    {   /* TEST ONLY, SMO_VK_PREP_END_AT=<frame>: the end below is held back until that game frame (to place it in a fight or a loading screen) */
        int64_t at = getenv("SMO_VK_PREP_END_AT") ? atoll(getenv("SMO_VK_PREP_END_AT")) : 0;
        while (whole && at > 0 && nvn_front_frame_next() < at && !g_m4_quit) plat_sleep_ms(5);
        while (whole && at < 0 && g_battle_frames < -at && !g_m4_quit) plat_sleep_ms(1);      /* a negative value: that many battle frames after the first one */
        if (g_m4_quit && at) whole = 0;
    }
    g_prep_t1 = tk();
    printf("nvn_vk_prep: into the cache only: %lld stage variants (%lld read from a record of an earlier run, the others translated now), %lld stage libraries compiled and released, %lld met again in a later variation, %lld left to the game's own path (already handed over); worker time: %.0f s stages, %.0f s libraries; at most %d workers at a time (%d in a fight)\n",
           (long long)g_prep_stages, (long long)g_prep_fromrec, (long long)g_prep_libs, (long long)g_prep_dup, (long long)g_prep_had, (double)g_prep_tr_tk / (double)fq.QuadPart, (double)g_prep_lib_tk / (double)fq.QuadPart, g_prep_cap, g_prep_fight_cap);
    if (whole && g_prep_marked) { g_prep_state = 2; prep_line("FINISHED (the containers kept in memory; the rest was prepared by an earlier run)"); }
    else if (whole) {
        g_prep_state = 2;
        prep_line("FINISHED: every stage of every container of the game's data is made");
        /* session 12: NOT saved here any more (see pcache_save_at: this thread serialising the live cache during play was the
         * owner's freeze). The render thread writes cache and marker inside the next held loading screen, or the exit path does. */
        if (getenv("SMO_VK_PCSAVE") && !strcmp(getenv("SMO_VK_PCSAVE"), "prep")) pcache_save_at(2, 1);
        else plat_atomic_xchg(&g_pcsave_want, 1);
        printf("nvn_vk_prep: %d containers not understood; frames of a fight that passed while the preparation ran: %lld; %s\n", g_prep_bad, (long long)g_prep_fight_frames,
               g_pcsave_want ? "the pipeline cache and the marker are written inside the next held loading screen or at exit (not by this thread during play)" : "pipeline cache written by this thread at once (SMO_VK_PCSAVE=prep)");
        fflush(stdout);
    } else prep_line("STOPPED before its end (the game is closing)");
    return 0;
}
/* SMO_VK_SWEEP_LOG=1 (a measurement, off by default): WHEN do a container's bytes arrive in the game's memory? Every 2 s a
 * thread looks at the first words of every committed, writable 4 KB step of the process (ReadProcessMemory: memory given
 * back meanwhile is a failed call, not a fault) and prints each container header the first time it is seen at an address. */
static uint32_t  sweep_main(void *arg) {
    static struct { uint64_t a; uint32_t size; } seen[4096];
    int nseen = 0;
    plat_li fq; ((fq).QuadPart = plat_qpf());
    (void)arg;
    plat_thread_set_priority(NULL, PLAT_PRIO_BELOW);
    while (!g_m4_quit) {
        plat_sleep_ms(2000);
        int64_t t0 = tk();
        long long steps = 0, frame0 = nvn_front_frame_next();
        int fresh = 0;
        uint64_t a = 0x10000;
        plat_vm_info mi;
        while (a < 0x7ffffffe0000ull && !g_m4_quit) {
            if (!plat_vm_query((const void *)(uintptr_t)a, &mi)) { a += 0x10000; continue; }   /* a gap: the next 64 KB (Linux lists only mappings) */
            uint64_t lo = (uint64_t)mi.base, hi = lo + mi.size;
            if (mi.prot == PLAT_PROT_RW && (lo - GUEST_BASE >= 0x10000000))
                for (uint64_t p = (lo + 0xfff) & ~0xfffull; p + 0x40 <= hi; p += 0x1000) {
                    uint32_t hd[8];
                    steps++;
                    if (!plat_read_safe(hd, (const void *)(uintptr_t)p, 32)) break;
                    if (hd[0] != 0x48534E42u || (hd[3] & 0xffff) != 0xFEFFu || hd[7] < 0x60 || hd[7] > (64u << 20)) continue;
                    int k;
                    for (k = 0; k < nseen; k++) if (seen[k].a == p && seen[k].size == hd[7]) break;
                    if (k < nseen || nseen == 4096) continue;
                    seen[nseen].a = p; seen[nseen++].size = hd[7];
                    fresh++;
                    if (hd[7] >= (256u << 10)) printf("nvn_vk_sweep: a container of %u KB is in memory at %llx, first seen by the sweep that began at frame %lld (%s)\n", hd[7] >> 10, (unsigned long long)p, frame0, fight_recent() ? "near a fight" : "no fight");
                }
            a = hi;
        }
        if (fresh) { printf("nvn_vk_sweep: sweep from frame %lld: %d new container headers (%d so far), %lld steps of 4 KB read in %.0f ms\n", frame0, fresh, nseen, steps, (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart); fflush(stdout); }
    }
    return 0;
}
static void prep_start(void) {
    const char *e = getenv("SMO_VK_PREP");
    if (getenv("SMO_VK_SWEEP_LOG") && atoi(getenv("SMO_VK_SWEEP_LOG"))) plat_thread_detach(plat_thread_start32(sweep_main, NULL, 0, "sweep_main"));
    int on = e ? atoi(e) != 0 : (D.has_gpl && gpl_sep());
    if (getenv("SMO_VK_PREP_FIGHT")) g_prep_fight_cap = atoi(getenv("SMO_VK_PREP_FIGHT"));
    g_prep_cap = g_pw_nthread > 1 ? g_pw_nthread / 2 : 1;
    if (getenv("SMO_VK_PREP_WORKERS") && atoi(getenv("SMO_VK_PREP_WORKERS")) > 0) g_prep_cap = atoi(getenv("SMO_VK_PREP_WORKERS"));
    if (getenv("SMO_VK_PREP_KEEP")) g_prep_keep = atoi(getenv("SMO_VK_PREP_KEEP"));
    snprintf(g_prep_marker, sizeof g_prep_marker, "%s/prepared_v%u_s%d_%s_%04x_%04x_%08x.txt", vkc_dir(), MX_VK_VERSION, RS_ON ? 1 : 0, D.has_gpl && gpl_sep() ? "lib" : "nolib" /* a pass without libraries (SMO_VK_PREP=1, run s10n0) must not make a later run with libraries skip theirs */, (unsigned)V.props.vendorID, (unsigned)V.props.deviceID, (unsigned)V.props.driverVersion);
    if (on && plat_exists(g_prep_marker) && !(e && atoi(e) == 2)) {
        printf("nvn_vk_prep: every container of the game's data was prepared for this GPU and driver by an earlier run (%s): only the %d container(s) kept in memory are made again, from their records (SMO_VK_PREP=2 does everything again)\n", g_prep_marker, g_prep_keep > 0 ? g_prep_keep : 0);
        g_prep_marked = 1;
        /* session 11: the thread still runs: it makes the INDEX (hashing, under a second), so that a container is announced
         * whole at its loading screen on every start; it queues nothing (before: no thread, so no index, on a marked start) */
    }
    if (!on || !g_m4_on) { printf("nvn_vk_prep: the preparation of every container is off (%s)\n", e ? "SMO_VK_PREP=0" : "no stage libraries: SMO_VK_GPL is not 2 or the driver lacks VK_EXT_graphics_pipeline_library"); return; }
    g_prep_thread = plat_thread_start32(prep_main, NULL, 0, "prep_main");
}
/* `smo_vk1.exe --prepare-shaders [folder]` (boot.c): no game, no window, no Vulkan device. Every *.bnsh file of the folder
 * (tools_vk/bnsh_extract.py writes them from data.arc) is walked as the scan above walks a container in the game's memory
 * (file offsets instead of pointers) and its stages are translated on the workers: ..\cache\vk\stage and \spv are then
 * what a run finds when the game loads the container. Pipelines are NOT made here: they need the GPU and the pass a pair
 * is drawn in, which only a run knows (pipes.bin). */
int nvn_vk_prepare_shaders(const char *dir) {
    char path[400];
    plat_li fq; ((fq).QuadPart = plat_qpf());
    int64_t t0 = tk(), last = t0;
    int files = 0, bad = 0;
    long long vars = 0, jobs = 0;
    if (!dir) dir = "../cache/vk_containers";
    g_offline = 1; g_game_tables = 0; g_cpredict = 0;
    plat_mutex_init(&g_sh_lock); plat_mutex_init(&g_gpl_lock); plat_mutex_init(&g_dl0_lock);
    plat_cond_init(&g_sh_cv); plat_cond_init(&g_jq_cv);
    plat_mkdirs("../cache"); plat_mkdirs(vkc_dir()); plat_mkdirs(vkc_file("spv")); plat_mkdirs(vkc_file("stage"));
    {   smo_glsl_bind(&g_glsl_to_spirv, &g_spirv_free);
        if (!g_glsl_to_spirv || !g_spirv_free) { printf("prepare-shaders: smo_glslang.dll cannot be loaded (build_glslang.bat makes it)\n"); return 2; }
    }
    int si_n = plat_cpu_count();
    g_pw_nthread = si_n > 16 ? 16 : si_n;
    g_pw_gate = plat_event_create(1, 0);
    g_pw_left = g_pw_nthread;
    for (int i = 0; i < g_pw_nthread; i++) g_pw_thread[i] = plat_thread_start32(pw_main, NULL, 0, "pw_main");
    plat_dir *dh = plat_dir_open(dir);
    const char *fname = NULL;
    int fis_dir;
    int64_t fsz;
    int any = 0;
    while (dh && plat_dir_next(dh, &fname, &fis_dir, &fsz)) {
        size_t flen = strlen(fname);
        if (fis_dir || flen < 6 || plat_stricmp(fname + flen - 5, ".bnsh")) continue;
        any = 1;
        snprintf(path, sizeof path, "%s/%s", dir, fname);
        FILE *fp = fopen(path, "rb");
        if (!fp) continue;
        fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
        uint8_t *buf = n >= 0x60 ? plat_aligned_malloc((size_t)n + 64, 4096) : NULL;
        if (buf && fread(buf, 1, (size_t)n, fp) == (size_t)n && g32((uint64_t)(uintptr_t)buf) == 0x48534E42u) {
            int nj = 0, nv = cont_walk((uint64_t)(uintptr_t)buf, (uint64_t)n, 0, &nj, 0);
            if (nv < 0) { bad++; printf("prepare-shaders: %s: not understood (no grsc block, or its variation array lies outside the file)\n", fname); }
            else { vars += nv; jobs += nj; }
            files++;
        }
        if (buf) plat_aligned_free(buf);                /* the jobs hold their own copy of the code */
        fclose(fp);
        if (tk() - last > 2 * fq.QuadPart) { last = tk(); printf("prepare-shaders: %d containers read, %lld variations, %lld of %lld translated (%.0f s)\n", files, vars, (long long)g_bq_done, (long long)g_bq_queued, (double)(last - t0) / (double)fq.QuadPart); }
        plat_mutex_lock(&g_sh_lock);          /* not more than 4,000 copies of code waiting */
        while (g_bq_queued - g_bq_done > 4000) plat_cond_wait(&g_sh_cv, &g_sh_lock, 200);
        plat_mutex_unlock(&g_sh_lock);
    }
    plat_dir_close(dh);
    if (!any) { printf("prepare-shaders: no *.bnsh file in %s (run: python tools_vk/bnsh_extract.py)\n", dir); return 2; }
    plat_mutex_lock(&g_sh_lock);
    while (g_bq_done < g_bq_queued) {
        plat_cond_wait(&g_sh_cv, &g_sh_lock, 500);
        if (tk() - last > 2 * fq.QuadPart) { last = tk(); printf("prepare-shaders: %d containers read, %lld variations, %lld of %lld translated (%.0f s)\n", files, vars, (long long)g_bq_done, (long long)g_bq_queued, (double)(last - t0) / (double)fq.QuadPart); }
    }
    g_m4_quit = 1;
    plat_cond_broadcast(&g_jq_cv);
    plat_mutex_unlock(&g_sh_lock);
    plat_threads_wait_all(g_pw_thread, g_pw_nthread, 60000);
    long long made = 0, failed = 0;
    for (int i = 0; i < 4096; i++) for (VStage *v = g_vstage[i]; v; v = v->next) { if (v->ok) made++; else failed++; }
    printf("prepare-shaders: done in %.0f s on %d threads: %d containers (%d not understood), %lld variations, %lld handed to the workers, %lld distinct stage variants ready in ../cache/vk (%lld could not be translated)\n",
           (double)(tk() - t0) / (double)fq.QuadPart, g_pw_nthread, files, bad, vars, jobs, made, failed);
    return bad || failed ? 1 : 0;
}
