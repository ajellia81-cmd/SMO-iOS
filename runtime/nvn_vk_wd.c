/* nvn_vk_wd.c (session 12; included at the end of nvn_vk_draw.c: not a build unit of its own).
 *
 * THE FREEZE WATCHDOG. On by default in the Vulkan renderer (SMO_VK_WATCHDOG=0 off, =<seconds> another limit; default 5).
 * A thread looks twice a second at the time of the last frame that reached the window. When no frame was presented for the
 * limit while the process is alive, a report is printed and appended to <exe name>_freeze.txt next to the exe:
 *   - what the renderer was doing (frames, present attempts, failures, queues of the workers, the preparation's state);
 *   - our locks (g_sh_lock, g_gpl_lock): the thread that owns each;
 *   - every wait of ours that was entered through WD_SLEEP (function, line, how long);
 *   - EVERY thread of the process: its name (guest thread name / render / main), whether it used CPU in the last 300 ms,
 *     and its call stack: host functions by name when <exe name>.map is next to the exe (tests\s12_link.py writes it; without
 *     it: module + offset), functions of the lifted game as "guest f_<address>", system and driver DLLs by nearest export.
 * The report is repeated after 4x the time (5 s, 20 s, 80 s, ...), at most 6 times a run; a line says when frames come back.
 * It only reads: nothing is unblocked or killed. Threads are suspended one at a time for the few microseconds of the unwind;
 * nothing is printed or allocated while one is suspended. */
#ifdef _WIN32
#include <tlhelp32.h>
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#include <pthread.h>
#endif
const char *guest_thread_name_of(uint32_t tid);       /* os_threads.c */
int display_menu_held(void);                       /* display.c */
/* fn_table / fn_table_count (runtime.h; -Dfn_table=(*game_fn_table_p)): the lifted game's functions, by guest address */
static volatile int32_t g_wd_quit;
static double g_wd_loading;                         /* 0.4.2: > 0 while the report is for a loading screen that does not end */
static plat_thread *g_wd_thread;
static FILE *g_wd_fp;
static uint32_t g_wd_main_tid;
#ifdef _WIN32
typedef struct { uint32_t rva; char name[68]; } WdSym;
static WdSym *g_wd_sym;
static int g_wd_nsym, g_wd_map_tried;
#endif
static void wdp(const char *fmt, ...) {
    char b[1400];
    va_list ap;
    va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    fputs(b, stdout);
    if (g_wd_fp) fputs(b, g_wd_fp);
}
#ifdef _WIN32
static int wd_sym_cmp(const void *a, const void *b) { const WdSym *x = a, *y = b; return x->rva < y->rva ? -1 : x->rva > y->rva; }
static void wd_map_load(void) {                    /* the linker's map of this exe, if it is there: "<exe without .exe>.map" */
    char path[PLAT_MAX_PATH + 8], ln[1024], t1[64], t2[512], t3[64];
    unsigned long long base = 0x140000000ull;
    g_wd_map_tried = 1;
    uint32_t n = GetModuleFileNameA(NULL, path, PLAT_MAX_PATH);
    if (n < 5) return;
    strcpy(path + n - 4, ".map");
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    int cap = 0;
    while (fgets(ln, sizeof ln, fp)) {
        const char *p = strstr(ln, "Preferred load address is ");
        if (p) { base = strtoull(p + 26, NULL, 16); continue; }
        if (sscanf(ln, " %63s %511s %63s", t1, t2, t3) != 3 || strlen(t1) != 13 || t1[4] != ':' || strlen(t3) != 16) continue;
        unsigned long long va = strtoull(t3, NULL, 16);
        if (va <= base || va - base > 0x7fffffffull) continue;
        if (g_wd_nsym == cap) { cap = cap ? cap * 2 : 8192; g_wd_sym = realloc(g_wd_sym, (size_t)cap * sizeof *g_wd_sym); if (!g_wd_sym) { g_wd_nsym = 0; break; } }
        g_wd_sym[g_wd_nsym].rva = (uint32_t)(va - base);
        snprintf(g_wd_sym[g_wd_nsym].name, sizeof g_wd_sym[0].name, "%s", t2);
        g_wd_nsym++;
    }
    fclose(fp);
    if (g_wd_nsym) qsort(g_wd_sym, (size_t)g_wd_nsym, sizeof *g_wd_sym, wd_sym_cmp);
}
static void wd_export(HMODULE m, uint32_t rva, char *out, size_t n) {      /* the nearest exported name at or below rva */
    const uint8_t *b = (const uint8_t *)m;
    const IMAGE_DOS_HEADER *dh = (const IMAGE_DOS_HEADER *)b;
    out[0] = 0;
    if (dh->e_magic != IMAGE_DOS_SIGNATURE) return;
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(b + dh->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.NumberOfRvaAndSizes < 1) return;
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[0];
    if (!dd.VirtualAddress || !dd.Size) return;
    const IMAGE_EXPORT_DIRECTORY *ed = (const IMAGE_EXPORT_DIRECTORY *)(b + dd.VirtualAddress);
    const uint32_t *fn = (const uint32_t *)(b + ed->AddressOfFunctions), *nm = (const uint32_t *)(b + ed->AddressOfNames);
    const uint16_t *od = (const uint16_t *)(b + ed->AddressOfNameOrdinals);
    uint32_t best = 0;
    const char *bn = NULL;
    for (uint32_t i = 0; i < ed->NumberOfNames; i++) {
        uint32_t f = od[i] < ed->NumberOfFunctions ? fn[od[i]] : 0;
        if (!f || f > rva || f < best || (f >= dd.VirtualAddress && f < dd.VirtualAddress + dd.Size)) continue;
        best = f; bn = (const char *)(b + nm[i]);
    }
    if (bn) snprintf(out, n, "%.60s+0x%x", bn, (unsigned)(rva - best));
}
static void wd_addr(uint64_t pc, char *out, size_t n) {
    HMODULE m = NULL, exe = GetModuleHandleA(NULL), game = NULL;
    char mod[PLAT_MAX_PATH] = "", sym[96] = "";
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)pc, &m) || !m) { snprintf(out, n, "%llx (in no module)", (unsigned long long)pc); return; }
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)&fn_table[0], &game);
    GetModuleFileNameA(m, mod, sizeof mod);
    const char *bn = strrchr(mod, '\\');
    bn = bn ? bn + 1 : mod;
    uint32_t rva = (uint32_t)(pc - (uint64_t)(uintptr_t)m);
    if (m == exe) {
        if (!g_wd_map_tried) wd_map_load();
        int lo = 0, hi = g_wd_nsym - 1, at = -1;
        while (lo <= hi) { int mid = (lo + hi) / 2; if (g_wd_sym[mid].rva <= rva) { at = mid; lo = mid + 1; } else hi = mid - 1; }
        if (at >= 0) snprintf(sym, sizeof sym, "%s+0x%x", g_wd_sym[at].name, (unsigned)(rva - g_wd_sym[at].rva));
    } else if (m == game) {
        uint64_t best = 0, guest = 0;
        for (int i = 0; i < fn_table_count; i++) { uint64_t f = (uint64_t)(uintptr_t)fn_table[i].fn; if (f <= pc && f > best) { best = f; guest = fn_table[i].addr; } }
        if (best && pc - best < 0x400000) snprintf(sym, sizeof sym, "guest f_%llx (host +0x%x)", (unsigned long long)guest, (unsigned)(pc - best));
    } else wd_export(m, rva, sym, sizeof sym);
    snprintf(out, n, "%s+0x%x%s%s%s", bn, (unsigned)rva, sym[0] ? " [" : "", sym, sym[0] ? "]" : "");
}
/* The return addresses of another thread (suspended by the caller). Unwind data that cannot be read ends the walk. */
static int wd_walk(CONTEXT *ctx, uint64_t *pcs, int max) {
    int n = 0;
    __try {
        while (n < max && ctx->Rip) {
            uint64_t base = 0, ef = 0;
            void *hd = NULL;
            pcs[n++] = ctx->Rip;
            PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ctx->Rip, &base, NULL);
            if (!rf) { ctx->Rip = *(const uint64_t *)(uintptr_t)ctx->Rsp; ctx->Rsp += 8; }      /* a leaf function: the return address is at the stack pointer */
            else RtlVirtualUnwind(0 /* UNW_FLAG_NHANDLER */, base, ctx->Rip, rf, ctx, &hd, &ef, NULL);
        }
    } __except (1) { }
    return n;
}
#endif
static const char *wd_tname(uint32_t tid, char *buf, size_t n) {
    const char *g = tid == g_render_tid ? "render (host)" : tid == g_wd_main_tid ? "the process's first thread (boot.c main: waits for the game)" : guest_thread_name_of(tid);
    if (g) return g;
    for (int i = 0; i < g_pw_nthread; i++) if (g_pw_thread[i] && plat_thread_id(g_pw_thread[i]) == tid) { snprintf(buf, n, "shader worker %d (host)", i); return buf; }
    if (g_prep_thread && plat_thread_id(g_prep_thread) == tid) return "preparation (host)";
    return "host thread";
}
static void wd_owner(const char *name, plat_mutex *cs) {
#ifndef _WIN32
    if (!plat_mutex_trylock(cs)) { wdp("  lock %s: HELD by another thread (a pthread mutex does not name its owner)\n", name); return; }
    plat_mutex_unlock(cs);
    wdp("  lock %s: free\n", name);
#else
    char tb[48];
    uint32_t o = (uint32_t)(uintptr_t)cs->OwningThread;
    if (o) wdp("  lock %s: OWNED by thread %lu (%s), recursion %ld, lock count %ld\n", name, (unsigned long)o, wd_tname(o, tb, sizeof tb), (long)cs->RecursionCount, (long)cs->LockCount);
    else wdp("  lock %s: free\n", name);
#endif
}
#ifdef _WIN32
static void wd_dump(double stall_s, int64_t tries_since) {
    static struct { uint32_t tid; uint64_t cpu0, cpu1, born; int prio, nfr; uint64_t pc[28]; } th[400];
    char path[PLAT_MAX_PATH + 16], tb[48], ab[400];
    plat_li fq; ((fq).QuadPart = plat_qpf());
    SYSTEMTIME st; GetLocalTime(&st);
    uint32_t me = plat_tid(), pid = plat_pid(), n = GetModuleFileNameA(NULL, path, PLAT_MAX_PATH);
    int nt = 0;
    if (n > 4) { strcpy(path + n - 4, "_freeze.txt"); g_wd_fp = fopen(path, "ab"); }
    wdp("\nnvn_vk_watchdog: ======== NO FRAME PRESENTED FOR %.1f s ======== %04d-%02d-%02d %02d:%02d:%02d, process %lu, game frame %lld\n", stall_s, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, (unsigned long)pid, (long long)nvn_front_frame_next());
    wdp("  presents: %lld frames reached the window so far; present attempts since the last one that did: %lld (%s); frames not presented %lld, failed Vulkan calls %lld, swapchain made again %lld times; window %s\n",
        (long long)g_vk_frames, (long long)tries_since, tries_since ? "the game still presents but nothing reaches the window: see the failures" : "none: the game's present never came, or the render thread is held",
        (long long)g_vk_skipped, (long long)g_vk_errors, (long long)g_vk_recreated, IsIconic((HWND)nvn_front_hwnd()) ? "MINIMISED" : "not minimised");
    wdp("  render thread %lu, place in its present: %s; %s; fight near: %s\n", (unsigned long)g_render_tid, g_wd_where == 1 ? "the loading barrier (waits for the workers, at most 20 s)" : g_wd_where == 2 ? "vkAcquireNextImageKHR" : g_wd_where == 3 ? "blit and submit" : g_wd_where == 4 ? "vkQueuePresentKHR" : "not in a present",
        g_in_fight ? "the last frame was a FIGHT frame" : "the last frame was not a fight frame", fight_recent() ? "yes" : "no");
    wdp("  workers: %d threads; foreground jobs %lld queued / %lld done, background %lld / %lld, preparation %lld / %lld (%lld running); preparation state %d (0 not started, 1 running, 2 finished, 3 no containers, 5 store being built)%s, %d of %d containers read; loading-barrier holds %lld (time-outs %lld)\n",
        g_pw_nthread, (long long)g_jq_queued, (long long)g_jq_done, (long long)g_bq_queued, (long long)g_bq_done, (long long)g_pq_queued, (long long)g_pq_done, (long long)g_pq_running, g_prep_state, g_prep_marked ? ", marked start" : "", g_prep_read, g_prep_nfiles,
        (long long)g_bar_n, (long long)g_bar_timeout);
    wd_owner("g_sh_lock (stage, pipeline and job tables)", &g_sh_lock);
    wd_owner("g_gpl_lock (vertex-input / fragment-output libraries, universal layout)", &g_gpl_lock);
    {   int any = 0;
        for (int i = 0; i < 64; i++) {
            WdWait w = g_wd_wait[i];
            if (!w.tid) continue;
            wdp("  wait of ours: thread %lu (%s) in %s, line %d of nvn_vk_m4.c / nvn_vk_draw.c, for %.1f s\n", (unsigned long)w.tid, wd_tname((uint32_t)w.tid, tb, sizeof tb), w.fn ? w.fn : "?", w.line, (double)(tk() - w.since) / (double)fq.QuadPart);
            any = 1;
        }
        if (!any) wdp("  waits of ours (stage / library / pipeline being made by another thread, queues): none entered\n");
    }
    for (int pass = 0; pass < 2; pass++) {         /* CPU time of every thread, twice, 300 ms apart: who is running and who is blocked */
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te;
        te.dwSize = sizeof te;
        if (snap == INVALID_HANDLE_VALUE) break;
        for (int ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
            int i;
            for (i = 0; i < nt && th[i].tid != te.th32ThreadID; i++) {}
            if (i == nt) { if (pass || nt == 400) continue; th[nt].tid = te.th32ThreadID; th[nt].cpu0 = th[nt].cpu1 = 0; th[nt].nfr = 0; th[nt].prio = 0; th[nt].born = ~0ull; nt++; }
            HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, 0, te.th32ThreadID);
            FILETIME c, e, k, u;
            if (!h) continue;
            if (GetThreadTimes(h, &c, &e, &k, &u)) { uint64_t cpu = (((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime); if (pass) th[i].cpu1 = cpu; else th[i].cpu0 = th[i].cpu1 = cpu; th[i].born = ((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime; }
            th[i].prio = GetThreadPriority(h);
            CloseHandle(h);
        }
        CloseHandle(snap);
        if (!pass) plat_sleep_ms(300);
    }
    for (int i = 0; i < nt; i++) {                 /* the stacks: one thread suspended at a time, nothing else done meanwhile */
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, 0, th[i].tid);
        static CONTEXT ctx;
        if (!h) continue;
        if (SuspendThread(h) != (uint32_t)-1) {
            memset(&ctx, 0, sizeof ctx);
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(h, &ctx)) th[i].nfr = wd_walk(&ctx, th[i].pc, 28);
            ResumeThread(h);
        }
        CloseHandle(h);
    }
    { uint64_t first = ~0ull; for (int i = 0; i < nt; i++) if (th[i].born < first) { first = th[i].born; g_wd_main_tid = th[i].tid; } }      /* the process's first thread runs the guest's main thread (boot.c) */
    wdp("  threads: %d (the watchdog's own not listed); \"cpu\" = CPU time used in 300 ms: 0.0 means blocked or idle\n", nt);
    for (int i = 0; i < nt; i++) {
        wdp("  thread %lu  %s  priority %d  cpu %.1f ms of 300\n", (unsigned long)th[i].tid, wd_tname(th[i].tid, tb, sizeof tb), th[i].prio, (double)(th[i].cpu1 - th[i].cpu0) / 10000.0);
        for (int f = 0; f < th[i].nfr; f++) { wd_addr(th[i].pc[f], ab, sizeof ab); wdp("      %2d  %s\n", f, ab); }
    }
    wdp("nvn_vk_watchdog: ======== end of the report%s%s ========\n\n", g_wd_fp ? "; also appended to " : "", g_wd_fp ? path : "");
    fflush(stdout);
    if (g_wd_fp) { fclose(g_wd_fp); g_wd_fp = NULL; }
}
#else
static void wd_dump(double stall_s, int64_t tries_since) {
    /* Android port: the renderer's state, our locks and waits and every guest thread's last function; the host call
     * stacks of other threads are not walked here (on Android: debuggerd's tombstone or `simpleperf` give them) */
    char path[PLAT_MAX_PATH + 16], tb[48];
    plat_li fq; ((fq).QuadPart = plat_qpf());
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    snprintf(path, sizeof path, "%s/freeze.txt", plat_data_root());
    g_wd_fp = fopen(path, "ab");
    wdp("\nnvn_vk_watchdog: ======== %s %.1f s ======== %04d-%02d-%02d %02d:%02d:%02d, process %lu, game frame %lld\n", g_wd_loading > 0 ? "ONLY A LOADING SCREEN (24 draws a frame or fewer) FOR" : "NO FRAME PRESENTED FOR", stall_s, lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec, (unsigned long)plat_pid(), (long long)nvn_front_frame_next());
    wdp("  presents: %lld frames reached the window so far; present attempts since the last one that did: %lld; frames not presented %lld, failed Vulkan calls %lld, swapchain made again %lld times; window %s\n",
        (long long)g_vk_frames, (long long)tries_since, (long long)g_vk_skipped, (long long)g_vk_errors, (long long)g_vk_recreated, plat_window_minimized(nvn_front_hwnd()) ? "NOT VISIBLE" : "visible");
    wdp("  render thread %lu, place in its present: %d (1 loading barrier, 2 acquire, 3 blit and submit, 4 present, 0 none)\n", (unsigned long)g_render_tid, g_wd_where);
    wdp("  workers: %d threads; foreground jobs %lld queued / %lld done, background %lld / %lld, preparation %lld / %lld (%lld running); preparation state %d\n",
        g_pw_nthread, (long long)g_jq_queued, (long long)g_jq_done, (long long)g_bq_queued, (long long)g_bq_done, (long long)g_pq_queued, (long long)g_pq_done, (long long)g_pq_running, g_prep_state);
    wd_owner("g_sh_lock (stage, pipeline and job tables)", &g_sh_lock);
    wd_owner("g_gpl_lock (vertex-input / fragment-output libraries, universal layout)", &g_gpl_lock);
    for (int i = 0; i < 64; i++) {
        WdWait w = g_wd_wait[i];
        if (!w.tid) continue;
        wdp("  wait of ours: thread %lu (%s) in %s, line %d, for %.1f s\n", (unsigned long)w.tid, wd_tname((uint32_t)w.tid, tb, sizeof tb), w.fn ? w.fn : "?", w.line, (double)(tk() - w.since) / (double)fq.QuadPart);
    }
    { void dump_guest_threads(FILE *out); dump_guest_threads(stdout); if (g_wd_fp) dump_guest_threads(g_wd_fp); }
    {   static char ms[2048]; int boot_main_sample(char *out, size_t n);      /* 0.4.2: the main thread's busy loop (boot.c) */
        if (boot_main_sample(ms, sizeof ms)) wdp("%s", ms); }
    {   /* 0.4.2: host call stacks of the threads that decide whether frames come (hostrt.c host_stack_of_thread) */
        int host_stack_of_thread(int tid, char *out, size_t n); int guest_thread_tid_named(const char *name); extern int g_guest_main_tid;
        static char hs[8192];
        struct { const char *what; int tid; } th[3] = {{"render thread", (int)g_render_tid}, {"Presentation Thread", guest_thread_tid_named("Presentation Thread")}, {"main thread", g_guest_main_tid}};
        for (int k = 0; k < 3; k++) {
            if (!th[k].tid) continue;
            host_stack_of_thread(th[k].tid, hs, sizeof hs);
            wdp("  host call stack of the %s (%d), innermost first:\n%s", th[k].what, th[k].tid, hs);
        }
#ifdef __APPLE__
        {   /* iOS port: EVERY thread of the app (game, renderer, workers, sound, UIKit): its name, state, CPU use and host
             * call stack, so the thread that holds what the others wait for is in the report too */
            thread_act_array_t list; mach_msg_type_number_t cnt = 0;
            if (task_threads(mach_task_self(), &list, &cnt) == KERN_SUCCESS) {
                wdp("  all %u threads of the app:\n", (unsigned)cnt);
                for (mach_msg_type_number_t i = 0; i < cnt; i++) {
                    thread_identifier_info_data_t ii; mach_msg_type_number_t ic = THREAD_IDENTIFIER_INFO_COUNT;
                    thread_basic_info_data_t bi; mach_msg_type_number_t bc = THREAD_BASIC_INFO_COUNT;
                    char name[64] = "";
                    uint32_t t = 0;
                    if (thread_info(list[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&ii, &ic) == KERN_SUCCESS) t = (uint32_t)ii.thread_id;
                    int have_b = thread_info(list[i], THREAD_BASIC_INFO, (thread_info_t)&bi, &bc) == KERN_SUCCESS;
                    pthread_t pt = pthread_from_mach_thread_np(list[i]);
                    if (pt) pthread_getname_np(pt, name, sizeof name);
                    const char *gn = guest_thread_name_of(t);
                    static const char *rs[] = {"?", "running", "stopped", "waiting", "uninterruptible", "halted"};
                    wdp("  thread %u \"%s\"%s%s%s: %s, cpu %.1f%%, user %d.%03d s\n", (unsigned)t, name, gn ? " (guest thread " : "", gn ? gn : "", gn ? ")" : "",
                        have_b && bi.run_state >= 1 && bi.run_state <= 5 ? rs[bi.run_state] : "?", have_b ? bi.cpu_usage / 10.0 : 0.0,
                        have_b ? bi.user_time.seconds : 0, have_b ? bi.user_time.microseconds / 1000 : 0);
                    mach_port_deallocate(mach_task_self(), list[i]);
                    if (t && t != plat_tid()) { host_stack_of_thread((int)t, hs, sizeof hs); wdp("%s", hs); }
                }
                vm_deallocate(mach_task_self(), (vm_address_t)list, cnt * sizeof(thread_act_t));
            }
        }
#endif
    }
    wdp("nvn_vk_watchdog: ======== end of the report; also appended to %s ========\n\n", path);
    fflush(stdout);
    if (g_wd_fp) { fclose(g_wd_fp); g_wd_fp = NULL; }
}
#endif
static uint32_t  wd_main(void *arg) {
    double limit = *(double *)arg, next = limit, reported = 0;
    int64_t seen = 0, try0 = 0;
    int dumps = 0;
    plat_li fq; ((fq).QuadPart = plat_qpf());
    while (!g_wd_quit) {
        plat_sleep_ms(500);
        int64_t b = g_wd_beat;
#ifdef __APPLE__
        {   /* iOS port: a start that never shows a frame (a hang before the first present) is reported too: after 20 s with no
             * frame and no program handed to the renderer, again after 80 and 320 s; time in the background does not count */
            static int64_t t0, away; static double snext = 20; static int sdumps;
            int64_t nowt = tk();
            if (!t0) t0 = nowt;
            if (!b && !g_wd_quit) {
                if (plat_window_minimized(nvn_front_hwnd())) { away += (int64_t)(fq.QuadPart / 2); continue; }
                double s0 = (double)(nowt - t0 - away) / (double)fq.QuadPart;
                if (s0 >= snext && sdumps < 3 && g_fp_serial == 0) { sdumps++; printf("nvn_vk_watchdog: no frame and no program %.0f s after the start: a report of the threads\n", s0); wd_dump(s0, g_wd_try); snext = s0 * 4; }
                continue;
            }
        }
#endif
        if (!b || !V.alive || g_wd_quit) continue;  /* armed by the first frame that reaches the window */
        {   /* 0.4.2: a loading screen that does not end while frames still reach the window (issues 31, 34): the same report
             * after 60 s of only a loading screen, again after 3 and 9 times as long. Not during the first-start bar
             * (g_fp_state 1) or a menu that holds the game on purpose. */
            double nvn_front_loading_screen_s(void);
            static int ldumps; static double lnext = 60;
            double ls = nvn_front_loading_screen_s();
            if (ls < 1) lnext = 60;
            else if (ls >= lnext && ldumps < 3 && g_fp_state != 1 && !display_menu_held()) {
                ldumps++; g_wd_loading = ls;
                wd_dump(ls, 0);
                g_wd_loading = 0; lnext = ls * 3;
            }
        }
        if (b != seen) {
            if (reported > 0) { printf("nvn_vk_watchdog: frames reach the window again (the stall lasted between %.1f and %.1f s)\n", reported, reported + (double)(b - seen) / (double)fq.QuadPart); fflush(stdout); }
            seen = b; try0 = g_wd_try; next = limit; reported = 0;
            continue;
        }
        double s = (double)(tk() - b) / (double)fq.QuadPart;
        if (s < next || dumps >= 6) continue;
        if (plat_window_minimized(nvn_front_hwnd()) && g_wd_try != try0) { next = s + limit; continue; }      /* a minimised window: presents are skipped, the game runs */
        if (display_menu_held()) { next = s + limit; continue; }       /* the game is held on purpose (the Help page, smo_guide.c) */
        dumps++;
        wd_dump(s, g_wd_try - try0);
        reported = s; next = s * 4;
    }
    return 0;
}
/* SMO_HOSTPROF=<start s>,<seconds>[,<threads>] (debug aid): samples the stacks of the busiest threads (default 4, by CPU
 * time in half a second at the start) about every millisecond for that long, then prints per thread the functions met
 * most often: "self" when the sampled pc is in the function, "total" when the function is anywhere on the stack, in % of
 * the thread's samples. Names as in the watchdog's report: this exe's functions by the linker map, the lifted game's as
 * "guest f_<address>" (tools/dev/profnames.py adds their names from the function list), other modules by nearest
 * export. A thread is suspended only for the few microseconds of its unwind; nothing is allocated or printed meanwhile. */
#ifdef _WIN32
#define HP_SLOTS 32768
#define HP_DEPTH 160
typedef struct { uint64_t key; unsigned self, total; } HpEnt;
typedef struct { uint32_t tid; HANDLE h; unsigned samples, used, waits, wused; HpEnt *t, *w; char name[80]; double cpu_ms; } HpThread;
static uint64_t hp_mod_end(HMODULE m) {           /* end address of a loaded module (its SizeOfImage) */
    const IMAGE_DOS_HEADER *dh = (const IMAGE_DOS_HEADER *)m;
    if (!m || dh->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)((const uint8_t *)m + dh->e_lfanew);
    return (uint64_t)(uintptr_t)m + nt->OptionalHeader.SizeOfImage;
}
static int hp_cmp_self(const void *a, const void *b) { const HpEnt *x = a, *y = b; return x->self < y->self ? 1 : x->self > y->self ? -1 : 0; }
static int hp_cmp_total(const void *a, const void *b) { const HpEnt *x = a, *y = b; return x->total < y->total ? 1 : x->total > y->total ? -1 : 0; }
static uint64_t hp_func(uint64_t pc) {             /* the start of the function holding pc (pc itself in code without unwind data) */
    uint64_t base = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(pc, &base, NULL);
    return rf ? base + rf->BeginAddress : pc;
}
static void hp_window(double secs, int want) {
    uint32_t pid = plat_pid(), me = plat_tid();
    static struct { uint32_t tid; uint64_t c0, c1; } th[512];
    int nt = 0;
    for (int pass = 0; pass < 2; pass++) {         /* CPU time of every thread, half a second apart */
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te;
        te.dwSize = sizeof te;
        if (snap == INVALID_HANDLE_VALUE) return;
        for (int ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
            int i;
            for (i = 0; i < nt && th[i].tid != te.th32ThreadID; i++) {}
            if (i == nt) { if (pass || nt == 512) continue; th[nt].tid = te.th32ThreadID; th[nt].c0 = th[nt].c1 = 0; nt++; }
            HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, 0, te.th32ThreadID);
            FILETIME c, x, k, u;
            if (!h) continue;
            if (GetThreadTimes(h, &c, &x, &k, &u)) {
                uint64_t cpu = (((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime);
                if (pass) th[i].c1 = cpu; else th[i].c0 = cpu;
            }
            CloseHandle(h);
        }
        CloseHandle(snap);
        if (!pass) plat_sleep_ms(500);
    }
    static HpThread hp[8];
    int n = 0;
    memset(hp, 0, sizeof hp);
    for (int k = 0; k < want; k++) {
        int best = -1;
        for (int i = 0; i < nt; i++) if (th[i].c1 > th[i].c0 && (best < 0 || th[i].c1 - th[i].c0 > th[best].c1 - th[best].c0)) best = i;
        if (best < 0) break;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, 0, th[best].tid);
        if (h && (hp[n].t = calloc(HP_SLOTS, sizeof(HpEnt))) != NULL && (hp[n].w = calloc(HP_SLOTS, sizeof(HpEnt))) != NULL) {
            char tb[80];
            hp[n].tid = th[best].tid; hp[n].h = h;
            hp[n].cpu_ms = (double)(th[best].c1 - th[best].c0) / 10000.0;
            snprintf(hp[n].name, sizeof hp[n].name, "%s", wd_tname(hp[n].tid, tb, sizeof tb));
            n++;
        } else if (h) CloseHandle(h);
        th[best].c1 = th[best].c0;
    }
    HANDLE tm = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    plat_li fq, t0, now;
    ((fq).QuadPart = plat_qpf());
    ((t0).QuadPart = plat_qpc());
    printf("hostprof: sampling %d threads for %.0f s\n", n, secs);
    fflush(stdout);
    static uint64_t pcs[HP_DEPTH], seen[HP_DEPTH];
    static CONTEXT ctx;
    /* a sample whose pc is in ntdll or win32u is a thread blocked in a system call: it is also counted under the
     * innermost function of the lifted game on its stack ("waits under"), to see what the game was waiting for */
    HMODULE m_nt = GetModuleHandleA("ntdll.dll"), m_w32 = GetModuleHandleA("win32u.dll"), m_game = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)&fn_table[0], &m_game);
    uint64_t nt0 = (uint64_t)(uintptr_t)m_nt, nt1 = hp_mod_end(m_nt), w0 = (uint64_t)(uintptr_t)m_w32, w1 = hp_mod_end(m_w32);
    uint64_t g0 = (uint64_t)(uintptr_t)m_game, g1 = hp_mod_end(m_game);
    for (;;) {
        ((now).QuadPart = plat_qpc());
        if ((double)(now.QuadPart - t0.QuadPart) / (double)fq.QuadPart >= secs || g_wd_quit) break;
        for (int i = 0; i < n; i++) {
            int np = 0, ns = 0;
            if (SuspendThread(hp[i].h) == (uint32_t)-1) continue;
            memset(&ctx, 0, sizeof ctx);
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(hp[i].h, &ctx)) np = wd_walk(&ctx, pcs, HP_DEPTH);
            ResumeThread(hp[i].h);
            if (!np) continue;
            hp[i].samples++;
            if ((pcs[0] >= nt0 && pcs[0] < nt1) || (pcs[0] >= w0 && pcs[0] < w1)) {
                uint64_t key = 0;
                for (int f = 1; f < np && !key; f++) if (pcs[f] >= g0 && pcs[f] < g1) key = hp_func(pcs[f]);
                if (!key) key = 1;                 /* no game function on the stack (a host thread's own wait) */
                unsigned h = (unsigned)((key >> 4) * 2654435761u) % HP_SLOTS;
                while (hp[i].w[h].key && hp[i].w[h].key != key) h = (h + 1) % HP_SLOTS;
                if (hp[i].w[h].key || hp[i].wused < HP_SLOTS * 3 / 4) {
                    if (!hp[i].w[h].key) { hp[i].w[h].key = key; hp[i].wused++; }
                    hp[i].w[h].self++;
                    hp[i].waits++;
                }
            }
            for (int f = 0; f < np; f++) {
                uint64_t key = hp_func(pcs[f]);
                int dup = 0;
                for (int s = 0; s < ns && !dup; s++) dup = seen[s] == key;
                if (dup) continue;
                seen[ns++] = key;
                unsigned h = (unsigned)((key >> 4) * 2654435761u) % HP_SLOTS;
                while (hp[i].t[h].key && hp[i].t[h].key != key) h = (h + 1) % HP_SLOTS;
                if (!hp[i].t[h].key) { if (hp[i].used >= HP_SLOTS * 3 / 4) continue; hp[i].t[h].key = key; hp[i].used++; }
                hp[i].t[h].total++;
                if (f == 0) hp[i].t[h].self++;
            }
        }
        if (tm) { plat_li due; due.QuadPart = -10000; SetWaitableTimer(tm, &due, 0, NULL, NULL, 0); WaitForSingleObject(tm, 20); } else plat_sleep_ms(1);
    }
    if (tm) CloseHandle(tm);
    for (int i = 0; i < n; i++) {
        HpEnt *e = calloc(hp[i].used ? hp[i].used : 1, sizeof *e);
        int m = 0;
        if (!e) break;
        for (int s = 0; s < HP_SLOTS; s++) if (hp[i].t[s].key) e[m++] = hp[i].t[s];
        printf("hostprof: thread %lu (%s): %.0f ms of CPU in the half second before sampling; %u samples\n", (unsigned long)hp[i].tid, hp[i].name, hp[i].cpu_ms, hp[i].samples);
        for (int pass = 0; pass < 2 && hp[i].samples; pass++) {
            qsort(e, (size_t)m, sizeof *e, pass ? hp_cmp_total : hp_cmp_self);
            printf("hostprof:   %s\n", pass ? "most often anywhere on the stack (total %, self %):" : "most often running (self %, total %):");
            for (int k = 0; k < m && k < (pass ? 40 : 30); k++) {
                char ab[300];
                wd_addr(e[k].key, ab, sizeof ab);
                double sf = 100.0 * e[k].self / hp[i].samples, tt = 100.0 * e[k].total / hp[i].samples;
                printf("hostprof:   %5.1f %5.1f  %s\n", pass ? tt : sf, pass ? sf : tt, ab);
            }
        }
        if (hp[i].waits) {
            int mw = 0;
            HpEnt *we = calloc(hp[i].wused ? hp[i].wused : 1, sizeof *we);
            if (we) {
                for (int s = 0; s < HP_SLOTS; s++) if (hp[i].w[s].key) we[mw++] = hp[i].w[s];
                qsort(we, (size_t)mw, sizeof *we, hp_cmp_self);
                printf("hostprof:   blocked in a system call %.1f%% of the samples; by the innermost game function on the stack (%% of all samples):\n", 100.0 * hp[i].waits / hp[i].samples);
                for (int k = 0; k < mw && k < 12; k++) {
                    char ab[300];
                    if (we[k].key == 1) snprintf(ab, sizeof ab, "(no game function on the stack)"); else wd_addr(we[k].key, ab, sizeof ab);
                    printf("hostprof:   %5.1f        %s\n", 100.0 * we[k].self / hp[i].samples, ab);
                }
                free(we);
            }
        }
        free(e);
        free(hp[i].t);
        free(hp[i].w);
        CloseHandle(hp[i].h);
    }
    fflush(stdout);
}
static uint32_t  hp_main(void *arg) {           /* SMO_HOSTPROF=<start>,<seconds>[,<threads>][;<start>,<seconds>[,<threads>] ...] */
    char spec[256];
    plat_li fq, t0, now;
    (void)arg;
    snprintf(spec, sizeof spec, "%s", getenv("SMO_HOSTPROF"));
    ((fq).QuadPart = plat_qpf());
    ((t0).QuadPart = plat_qpc());
    for (char *w = spec; w && *w && !g_wd_quit; w = strchr(w, ';') ? strchr(w, ';') + 1 : NULL) {
        double start = 0, secs = 0;
        int want = 4;
        if (sscanf(w, "%lf,%lf,%d", &start, &secs, &want) < 2 || secs <= 0) continue;
        if (want < 1) want = 1;
        if (want > 8) want = 8;
        ((now).QuadPart = plat_qpc());
        double el = (double)(now.QuadPart - t0.QuadPart) / (double)fq.QuadPart;
        if (start > el) plat_sleep_ms((uint32_t)((start - el) * 1000));
        if (g_wd_quit) break;
        printf("hostprof: window from %.0f s after the renderer started, frame %lld\n", start, nvn_front_frame_next());
        hp_window(secs, want);
    }
    return 0;
}
#endif
static void hp_start(void) {
    static int done;
    if (done || !getenv("SMO_HOSTPROF")) return;
    done = 1;
#ifndef _WIN32
    printf("hostprof: SMO_HOSTPROF is Windows only (on Android: simpleperf record -p <pid>)\n");
#else
    plat_thread *t = plat_thread_start32(hp_main, NULL, 0, "hp_main");
    if (t) { plat_thread_set_priority(t, PLAT_PRIO_TIME_CRITICAL); plat_thread_detach(t); }
#endif
}
static void wd_start(void) {
    static double limit = 5.0;
    hp_start();
    const char *e = getenv("SMO_VK_WATCHDOG");
    if (e) limit = atof(e);
    if (limit <= 0 || g_offline) { printf("nvn_vk_watchdog: off (SMO_VK_WATCHDOG=0)\n"); return; }
    if (limit < 1) limit = 1;
    g_wd_thread = plat_thread_start32(wd_main, &limit, 0, "wd_main");
    if (g_wd_thread) plat_thread_set_priority(g_wd_thread, PLAT_PRIO_ABOVE);
    printf("nvn_vk_watchdog: on: a report of every thread (locks, waits, call stacks) is written to the log and to <exe>_freeze.txt when no frame reaches the window for %.0f s (SMO_VK_WATCHDOG=<seconds>, 0 = off)\n", limit);
}
static void wd_stop(void) {
    g_wd_quit = 1;
    if (g_wd_thread) { plat_thread_wait(g_wd_thread, 3000); plat_thread_detach(g_wd_thread); g_wd_thread = NULL; }
}
