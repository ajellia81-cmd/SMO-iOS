# SPDX-License-Identifier: GPL-3.0-or-later
"""The Android build's link wraps (-Wl,--wrap=f_..., tools/android/build_runtime.py), done in the lifted C for iOS.

Apple's linker has no --wrap. GNU ld's rule is: an undefined reference to f_X in an object goes to __wrap_f_X, and
__real_f_X goes to the definition of f_X; references inside the object that defines f_X stay with it. The same here,
by renaming in the generated sources:
  - the one lifted .c file that defines f_X: f_X -> __real_f_X (its definition and its own calls);
  - every other generated file (the other lifted files, funcs.h, table.c: the function table that indirect calls use,
    and the generated tables of build/ios/gen): f_X -> __wrap_f_X.
The runtime's files define __wrap_f_X and call __real_f_X, as on Android. The names are the ios layout's
(tools/target.py): the Android list's addresses moved by the difference of the two GUEST_BASEs. Idempotent: a marker
file in the lift folder records what was done. iOS port (2026-11-30)."""
import glob
import json
import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
import target as T  # noqa: E402

# tools/android/build_runtime.py's -Wl,--wrap list (android layout, GUEST_BASE 0x40_0000_0000)
ANDROID_WRAPS = ['f_400072e61c', 'f_4000731fdc', 'f_4000a58394', 'f_4000a2bc4c', 'f_400094ecc0', 'f_40008bcc3c', 'f_4000a57f58',
                 'f_4000a02adc', 'f_4000a80000', 'f_4000793860', 'f_40009d35b8', 'f_40009cf324', 'f_4000afeca0', 'f_4000a2b794',
                 'f_4000a2b81c', 'f_4000a2b8e0', 'f_40004ccaf8', 'f_400041dd34', 'f_4000b0a35c', 'f_4000b0a798', 'f_4000b14150', 'f_4000b14ab4', 'f_4000a80160', 'f_400052f6c4',
                 # iOS only (2026-12-10, runtime/smo_huddiag.c): the coin counter's steps and the text panes
                 'f_40001de774', 'f_40001de890', 'f_40001de73c', 'f_40001de4f8', 'f_40001de7dc', 'f_40001de9b0', 'f_400020cdbc', 'f_40008b873c', 'f_4000b0dc7c']


def names():
    shift = T.GUEST_BASE - 0x4000000000
    return ['f_%x' % (int(n[2:], 16) + shift) for n in ANDROID_WRAPS]


def apply(lift_dir, extra_files=()):
    marker = os.path.join(lift_dir, '.ios_wraps.json')
    want = names()
    if os.path.exists(marker) and json.load(open(marker)) == want:
        print('wraps: already applied (%d functions)' % len(want))
        return
    files = sorted(glob.glob(os.path.join(lift_dir, '*.c')) + glob.glob(os.path.join(lift_dir, '*.h'))) + [f for f in extra_files if os.path.exists(f)]
    text = {f: open(f, encoding='latin-1').read() for f in files}
    done = 0
    for n in want:
        word = re.compile(r'(?<![\w])%s\b' % n)
        # recomp.py writes `void f_X(Ctx *restrict c) {` (and one-line forwarders `void f_X(Ctx *c) { ... }`)
        definition = re.compile(r'^(?:static )?void %s\(Ctx \*(?:restrict )?c(?:, uint64_t rp)?\) \{' % n, re.M)
        owners = [f for f in files if f.endswith('.c') and definition.search(text[f])]
        if not owners:                             # wrapped by an earlier run (a lift folder kept with a shorter list): its definition is __real_ already
            done_def = re.compile(r'^(?:static )?void __real_%s\(Ctx \*(?:restrict )?c(?:, uint64_t rp)?\) \{' % n, re.M)
            if [f for f in files if f.endswith('.c') and done_def.search(text[f])]:
                done += 1
                continue
        if len(owners) != 1:
            sys.exit('wraps: %s is defined in %d lifted files (one expected): was it lifted? (%s)' % (n, len(owners), ', '.join(map(os.path.basename, owners))))
        sig = definition.search(text[owners[0]]).group(0)[:-2].rstrip()      # "void f_X(Ctx *restrict c...)"
        for f in files:
            new = word.sub(('__real_' if f == owners[0] else '__wrap_') + n, text[f])
            if new != text[f]:
                text[f] = new
        # its own file may call it above its definition (funcs.h now declares only __wrap_): a prototype after the includes
        o = text[owners[0]]
        proto = sig.replace(n, '__real_' + n) + ';\n'
        last = 0
        for m in re.finditer(r'^#include .*\n', o, re.M):
            last = m.end()
        text[owners[0]] = o[:last] + proto + o[last:]
        done += 1
    for f in files:
        with open(f, 'w', encoding='latin-1', newline='\n') as h:
            h.write(text[f])
    with open(marker, 'w') as f:
        json.dump(want, f)
    print('wraps: %d functions wrapped in the lifted C (Apple\'s linker has no --wrap)' % done)


if __name__ == '__main__':
    apply(sys.argv[1] if len(sys.argv) > 1 else T.build('lift', 'main'), sys.argv[2:])
