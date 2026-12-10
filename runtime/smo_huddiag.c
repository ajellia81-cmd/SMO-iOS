/* smo_huddiag.c - iOS (2026-12-10): pass-throughs for functions wrapped by tools/ios/wraps.py for a diagnostic of Cap Kingdom's
 * coin counter (found: smo_widescreen.c capture_hidden hid the counters' capture panes). The lift cache keeps them wrapped, so
 * the wrappers stay; they only call the game's code now. */
#ifdef SMO_IOS
#include "runtime.h"
void __real_f_40001de774(Ctx *c);
void __wrap_f_40001de774(Ctx *c) { __real_f_40001de774(c); }
void __real_f_40001de890(Ctx *c);
void __wrap_f_40001de890(Ctx *c) { __real_f_40001de890(c); }
void __real_f_40001de73c(Ctx *c);
void __wrap_f_40001de73c(Ctx *c) { __real_f_40001de73c(c); }
void __real_f_40001de4f8(Ctx *c);
void __wrap_f_40001de4f8(Ctx *c) { __real_f_40001de4f8(c); }
void __real_f_40001de7dc(Ctx *c);
void __wrap_f_40001de7dc(Ctx *c) { __real_f_40001de7dc(c); }
void __real_f_40001de9b0(Ctx *c);
void __wrap_f_40001de9b0(Ctx *c) { __real_f_40001de9b0(c); }
void __real_f_400020cdbc(Ctx *c);
void __wrap_f_400020cdbc(Ctx *c) { __real_f_400020cdbc(c); }
void __real_f_40008b873c(Ctx *c);
void __wrap_f_40008b873c(Ctx *c) { __real_f_40008b873c(c); }
void __real_f_4000b0dc7c(Ctx *c);
void __wrap_f_4000b0dc7c(Ctx *c) { __real_f_4000b0dc7c(c); }
#endif
