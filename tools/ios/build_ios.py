#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the iOS app: build/ios/SMO.ipa, unsigned (for LiveContainer, or to sign yourself with Sideloadly / AltStore).

    python3 tools/ios/build_ios.py [--check] [--steps deps,lift,compile,runtime,app] [-j N]

On a Mac with Xcode (opened once), CMake 3.24+, Ninja and Python 3.11+ (brew install cmake ninja python), or on
GitHub's macOS runners (.github/workflows/ios.yml). iOS lets an app run no code it did not bring, so the game's code is
lifted and compiled HERE, on the build machine, from your own dump; the app then holds code made from your game and is
for you only: keep it in a private repository, never in a public release.

Input: build/dump (what `scripts/setup.py --only extract` wrote from your own NSP / XCI and keys: base/elf/main.elf,
base/elf/sdk.elf, base/exefs/, version.json). Only Super Mario Odyssey 1.0.0 (the base package), as the Android port.
--check: no dump, no lift - the runtime and the iOS host are compiled for iOS against stand-in tables, nothing linked
(the CI's compile check).

Steps (each skipped when its output is there and up to date):
  deps     SDL3 (patched: tools/ios/patch_sdl_ios.py), Vulkan-Headers, MoltenVK, shaderc for iOS   -> build/ios/deps
  lift     functions, lift, tables, SDK lift with SMO_LAYOUT=ios (tools/target.py)               -> build/ios/lift, gen
  compile  the lifted main for arm64 iOS (tools/lifter/build_main.py's time-bounded rules)        -> build/ios/obj/main
  runtime  the runtime + runtime/ios + the Android port's movie player and shader compiler       -> build/ios/obj/host
  app      link, bundle, ad hoc signature, .ipa                                                   -> build/ios/SMO.ipa

What differs from the Android build (tools/android/build_runtime.py):
  - Apple's linker has no --wrap: the same functions are wrapped by renaming in the lifted C (tools/ios/wraps.py);
  - the runtime's references to lifted functions by name (f_40..., the android layout's addresses) are renamed for the
    ios layout in a copy of runtime/ (build/ios/rt);
  - MoltenVK is linked in (an iOS app loads no Vulkan driver), its functions kept exported for SDL and the renderer.
"""
import concurrent.futures
import glob
import hashlib
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
import time

os.environ['SMO_LAYOUT'] = 'ios'
HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, 'tools'))
sys.path.insert(0, HERE)
import target as T  # noqa: E402
import wraps as W  # noqa: E402

IOS_MIN = '16.0'
BUILD = os.path.join(REPO, 'build', 'ios')
DEPS = os.environ.get('SMO_IOS_DEPS') or os.path.join(BUILD, 'deps')
BUNDLE_ID = os.environ.get('SMO_BUNDLE_ID', 'io.github.ajellia81cmd.smo')
APP_NAME = 'SMO'
VERSION = os.environ.get('SMO_IOS_VERSION', '0.1.0')
PINS = {
    'sdl': ('https://github.com/libsdl-org/SDL.git', 'release-3.4.16'),        # the DOAXBV port's SDL (its rumble patch is made for it)
    'vulkan_headers': ('https://github.com/KhronosGroup/Vulkan-Headers.git', 'v1.4.368'),     # as the Orta iOS port
    'shaderc': ('https://github.com/google/shaderc.git', None),                                # the newest vYYYY.N tag (logged)
    'moltenvk': ('https://github.com/KhronosGroup/MoltenVK/releases/download/v1.4.2/MoltenVK-ios.tar', 'v1.4.2'),     # as the Orta iOS port
}
# as tools/android/build_runtime.py: Windows-only files, and those nvn_vk.c #includes
WINDOWS_ONLY = {'smo_guide.c', 'nnmovie_mf.c', 'nnpad_sdl.c', 'vk_glslang_shim.c', 'vk_shaderc_shim.c', 'gamedll.c', 'game_shim.c',
                'nvn_vk_draw.c', 'nvn_vk_store.c', 'nvn_vk_m4.c', 'nvn_vk_wd.c', 'nvn_vk_motion.c', 'nvn_vk_objmo.c'}
ANDROID_SHARED = ['android/android_movie.c', 'android/vk_shaderc_android.c']     # built for iOS unchanged (runtime/ios/compat)
GEN_SOURCES = ['sdkdata.c', 'sdklift_gen.c']
FRAMEWORKS = ['Metal', 'QuartzCore', 'IOSurface', 'UIKit', 'Foundation', 'CoreGraphics', 'GameController', 'CoreHaptics',
              'AVFoundation', 'BackgroundTasks', 'CoreMedia', 'CoreVideo', 'CoreMotion', 'AudioToolbox', 'CoreAudio', 'UniformTypeIdentifiers',
              'IOKit', 'CoreBluetooth', 'Security']


def log(*a):
    print(*a, flush=True)


def run(cmd, cwd=None, env=None, check=True):
    log('  $ ' + ' '.join(str(c) for c in cmd)[:400])
    r = subprocess.run([str(c) for c in cmd], cwd=cwd, env=env)
    if check and r.returncode:
        sys.exit('build_ios: failed (%d): %s' % (r.returncode, cmd[0]))
    return r.returncode


def out(cmd):
    return subprocess.run(cmd, capture_output=True, text=True, check=True).stdout.strip()


def sdk():
    return out(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'])


def clang():
    return out(['xcrun', '--sdk', 'iphoneos', '-f', 'clang'])


def target_flags():
    return ['-target', 'arm64-apple-ios' + IOS_MIN, '-isysroot', sdk()]


def newest_tag(url, pattern):
    tags = re.findall(r'refs/tags/(%s)$' % pattern, out(['git', 'ls-remote', '--tags', url]), re.M)
    if not tags:
        sys.exit('build_ios: no tag like %s at %s' % (pattern, url))
    return max(tags, key=lambda t: [int(x) for x in re.findall(r'\d+', t)])


def clone(name, dst):
    url, tag = PINS[name]
    if os.path.isdir(os.path.join(dst, '.git')):
        return dst
    if tag is None:
        tag = newest_tag(url, r'v\d{4}\.\d+')
        PINS[name] = (url, tag)
        log('%s: the newest release tag is %s' % (name, tag))
    run(['git', 'clone', '-q', '--depth', '1', '--branch', tag, url, dst])
    return dst


def cmake_ios(src, bld, *defs, target=None):
    run(['cmake', '-S', src, '-B', bld, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_SYSTEM_NAME=iOS',
         '-DCMAKE_OSX_ARCHITECTURES=arm64', '-DCMAKE_OSX_DEPLOYMENT_TARGET=' + IOS_MIN, '-DBUILD_SHARED_LIBS=OFF'] + list(defs))
    run(['cmake', '--build', bld, '-j', str(os.cpu_count() or 4)] + (['--target', target] if target else []))


# ---------------------------------------------------------------- deps
def step_deps():
    os.makedirs(os.path.join(DEPS, 'src'), exist_ok=True)
    # SDL3, patched for iOS (native pixels; the MFi rumble: no stutter at the first rumble, rumble again after the background)
    sdl_lib = os.path.join(DEPS, 'sdl3', 'libSDL3.a')
    if not os.path.exists(sdl_lib):
        s = clone('sdl', os.path.join(DEPS, 'src', 'SDL'))
        run([sys.executable, os.path.join(HERE, 'patch_sdl_ios.py'), s])
        b = os.path.join(DEPS, 'build-sdl')
        cmake_ios(s, b, '-DSDL_SHARED=OFF', '-DSDL_STATIC=ON', '-DSDL_TEST_LIBRARY=OFF', '-DSDL_EXAMPLES=OFF', '-DSDL_TESTS=OFF')
        os.makedirs(os.path.dirname(sdl_lib), exist_ok=True)
        shutil.copy(os.path.join(b, 'libSDL3.a'), sdl_lib)
    clone('vulkan_headers', os.path.join(DEPS, 'src', 'Vulkan-Headers'))
    # MoltenVK: the release's static library for iOS devices
    mvk = os.path.join(DEPS, 'moltenvk', 'libMoltenVK.a')
    if not os.path.exists(mvk):
        url, tag = PINS['moltenvk']
        tmp = os.path.join(DEPS, 'moltenvk-' + tag)
        os.makedirs(tmp, exist_ok=True)
        tar = None
        for asset in ('MoltenVK-ios.tar', 'MoltenVK-all.tar'):     # as the Orta iOS port: the iOS archive, else the one with every platform
            t = os.path.join(tmp, asset)
            if os.path.exists(t) or run(['curl', '-fL', '--retry', '3', '-o', t, url.rsplit('/', 1)[0] + '/' + asset], check=False) == 0:
                tar = t
                break
        if not tar:
            sys.exit('build_ios: MoltenVK %s could not be downloaded' % tag)
        run(['tar', '-xf', tar, '-C', tmp])
        found = [p for p in glob.glob(os.path.join(tmp, '**', 'libMoltenVK.a'), recursive=True)
                 if 'ios-arm64' in p and 'simulator' not in p and 'static' in p.lower()]
        if not found:
            sys.exit('build_ios: no static ios-arm64 libMoltenVK.a in the MoltenVK release')
        os.makedirs(os.path.dirname(mvk), exist_ok=True)
        shutil.copy(found[0], mvk)
        lic = glob.glob(os.path.join(tmp, '**', 'LICENSE'), recursive=True)
        if lic:
            shutil.copy(lic[0], os.path.join(DEPS, 'moltenvk', 'LICENSE'))
    # shaderc (glslang + SPIRV-Tools inside): the renderer translates the game's shaders on the phone
    sc_lib = os.path.join(DEPS, 'shaderc', 'libshaderc_combined.a')
    if not os.path.exists(sc_lib):
        s = clone('shaderc', os.path.join(DEPS, 'src', 'shaderc'))
        if not os.path.isdir(os.path.join(s, 'third_party', 'glslang')):
            run([sys.executable, os.path.join(s, 'utils', 'git-sync-deps')], cwd=s)
        b = os.path.join(DEPS, 'build-shaderc')
        # (no *_SKIP_INSTALL: skipping SPIRV-Tools' install rules while glslang keeps its export set fails at configure time)
        cmake_ios(s, b, '-DSHADERC_SKIP_TESTS=ON', '-DSHADERC_SKIP_EXAMPLES=ON', '-DSHADERC_SKIP_COPYRIGHT_CHECK=ON',
                  '-DSPIRV_SKIP_EXECUTABLES=ON', '-DSPIRV_SKIP_TESTS=ON', '-DENABLE_GLSLANG_BINARIES=OFF',
                  '-DGLSLANG_TESTS=OFF', '-DSPIRV_TOOLS_BUILD_STATIC=ON', '-DSHADERC_ENABLE_SHARED_CRT=OFF',
                  target='shaderc_combined')
        found = glob.glob(os.path.join(b, '**', 'libshaderc_combined.a'), recursive=True)
        if not found:
            sys.exit('build_ios: shaderc_combined was not built')
        os.makedirs(os.path.dirname(sc_lib), exist_ok=True)
        shutil.copy(found[0], sc_lib)
        inc = os.path.join(DEPS, 'shaderc', 'include')
        shutil.rmtree(inc, ignore_errors=True)
        shutil.copytree(os.path.join(s, 'libshaderc', 'include'), inc)
    log('deps: SDL3 %s, Vulkan-Headers %s, MoltenVK %s, shaderc %s' % (PINS['sdl'][1], PINS['vulkan_headers'][1], PINS['moltenvk'][1], PINS['shaderc'][1]))


# ---------------------------------------------------------------- lift
def dump_key():
    h = hashlib.sha256()
    for p in (T.elf('main'), T.elf('sdk')):
        with open(p, 'rb') as f:
            for b in iter(lambda: f.read(1 << 20), b''):
                h.update(b)
    h.update(('%x' % T.GUEST_BASE).encode())          # the layout (SMO_IOS_BASE)
    for p in sorted(glob.glob(os.path.join(REPO, 'tools', 'lifter', '*.py')) + glob.glob(os.path.join(REPO, 'tools', 'extract', 'functions.py'))
                    + [os.path.join(REPO, 'tools', 'target.py'), os.path.join(HERE, 'wraps.py')]):
        with open(p, 'rb') as f:
            h.update(f.read())
    return h.hexdigest()[:16]


def step_lift():
    for p in (T.elf('main'), T.elf('sdk'), os.path.join(REPO, 'build', 'dump', 'version.json')):
        if not os.path.exists(p):
            sys.exit('build_ios: %s is missing: build/dump comes from `scripts/setup.py --only extract` on your PC (docs/IOS.md)' % p)
    if T.TARGET != T.BASE_VERSION:
        sys.exit('build_ios: only the base game %s is supported' % T.BASE_VERSION)
    key = dump_key()
    stamp = os.path.join(BUILD, 'lift.key')
    if os.path.exists(stamp) and open(stamp).read().strip() == key and os.path.exists(os.path.join(T.build('gen'), 'image.h')):
        log('lift: up to date (%s)' % key)
        return
    py = sys.executable
    t0 = time.time()
    if not os.path.exists(T.build('functions', 'main_functions.tsv')):
        run([py, os.path.join(REPO, 'tools', 'extract', 'functions.py')])
    run([py, os.path.join(REPO, 'tools', 'lifter', 'recomp.py'), 'full'])
    run([py, os.path.join(REPO, 'tools', 'lifter', 'gen_tables.py')])
    run([py, os.path.join(REPO, 'tools', 'lifter', 'gen_sdktest.py')])
    run([py, os.path.join(REPO, 'tools', 'lifter', 'sdklift.py'), 'gen'])
    W.apply(T.build('lift', 'main'), [os.path.join(T.build('gen'), n) for n in GEN_SOURCES])
    with open(stamp, 'w') as f:
        f.write(key)
    log('lift: done in %.0f s (%d C files)' % (time.time() - t0, len(glob.glob(os.path.join(T.build('lift', 'main'), '*.c')))))


# ---------------------------------------------------------------- compile (the lifted main)
def compile_key(flags):
    """What the lifted objects depend on besides their own C: the runtime headers they include and the flags. A
    checkout gives those headers a new time, so objects from the lift cache would all look stale to build_main.py:
    when this key is the one they were made with, they are taken as they are."""
    h = hashlib.sha256(' '.join(flags).encode())
    for n in ('runtime.h', 'neon.h', 'fpexact.h'):
        with open(os.path.join(REPO, 'runtime', n), 'rb') as f:
            h.update(f.read())
    return h.hexdigest()[:16]


def step_compile(jobs):
    sys.path.insert(0, os.path.join(REPO, 'tools', 'lifter'))
    import build_main as B
    B.CLANG = clang()
    B.OPT = os.environ.get('RECOMP_OPT', '-O2')
    B.OBJ = os.path.join(BUILD, 'obj', 'main')
    B.BASE_FLAGS = ['-target', 'arm64-apple-ios' + IOS_MIN, '-isysroot', sdk(), '-ffunction-sections'] + B.BASE_FLAGS
    key = compile_key([B.OPT] + B.BASE_FLAGS[:2] + B.BASE_FLAGS[4:])      # not the SDK's path (it differs between machines)
    stamp = os.path.join(B.OBJ, '.key')
    if os.path.exists(stamp) and open(stamp).read().strip() == key:
        now = time.time()
        for o in glob.glob(os.path.join(B.OBJ, '*.obj')):
            os.utime(o, (now, now))
    argv, sys.argv = sys.argv, [sys.argv[0], str(jobs)]
    try:
        r = B.main()                                  # ends with sys.exit(0 | 1)
    except SystemExit as e:
        r = e.code
    sys.argv = argv
    if r:
        sys.exit('build_ios: the lifted main did not compile')
    os.makedirs(B.OBJ, exist_ok=True)
    with open(stamp, 'w') as f:
        f.write(key)


# ---------------------------------------------------------------- runtime
LIFTED_NAME = re.compile(r'f_40([0-9a-f]{8})\b')


def relayout_runtime():
    """runtime/ -> build/ios/rt with the android layout's names of lifted functions (f_40xxxxxxxx: the runtime calls
    and wraps a few by name) made the ios layout's (same offset from GUEST_BASE)."""
    dst = os.path.join(BUILD, 'rt')
    src = os.path.join(REPO, 'runtime')
    shift = T.GUEST_BASE - 0x4000000000
    n = 0
    for root, dirs, files in os.walk(src):
        rel = os.path.relpath(root, src)
        os.makedirs(os.path.join(dst, rel), exist_ok=True)
        for fn in files:
            s, d = os.path.join(root, fn), os.path.join(dst, rel, fn)
            if fn.endswith(('.c', '.h', '.inc', '.m')):
                text = open(s, encoding='utf-8', errors='surrogateescape').read()
                new = LIFTED_NAME.sub(lambda m: 'f_%x' % (int('40' + m.group(1), 16) + shift), text)
                n += new != text
                if not os.path.exists(d) or open(d, encoding='utf-8', errors='surrogateescape').read() != new:
                    with open(d, 'w', encoding='utf-8', errors='surrogateescape') as f:
                        f.write(new)
            elif not os.path.exists(d) or os.path.getmtime(d) < os.path.getmtime(s):
                shutil.copy2(s, d)
    return dst, n


def runtime_sources(rt, check):
    src = [os.path.join(rt, n) for n in sorted(os.listdir(rt)) if n.endswith('.c') and n not in WINDOWS_ONLY]
    src += [os.path.join(rt, n) for n in ANDROID_SHARED]
    src += sorted(glob.glob(os.path.join(rt, 'ios', '*.c')) + glob.glob(os.path.join(rt, 'ios', '*.m')))
    if not check:
        src += [os.path.join(T.build('gen'), n) for n in GEN_SOURCES]
    return src


def runtime_flags(rt, gen):
    d = DEPS
    # -D_FORTIFY_SOURCE=0: the iOS SDK turns Darwin's checked string functions on, which end the app when a size passed
    # is larger than the buffer it is for, even if what is written fits (snprintf(buf260, PLAT_MAX_PATH, ...): the
    # fourth device run). The runtime was written and tested without that check (Windows, Android).
    return target_flags() + ['-O2', '-g0', '-w', '-fno-strict-aliasing', '-D_GNU_SOURCE', '-DSMO_IOS=1', '-ffunction-sections',
                             '-U_FORTIFY_SOURCE', '-D_FORTIFY_SOURCE=0',
                             '-I', rt, '-I', os.path.join(rt, 'ios', 'compat'), '-I', os.path.join(rt, 'ios'), '-I', os.path.join(rt, 'android'),
                             '-I', gen, '-I', T.build('lift', 'main'), '-I', os.path.join(rt, 'third_party', 'khronos'),
                             '-I', os.path.join(d, 'src', 'Vulkan-Headers', 'include'), '-I', os.path.join(d, 'src', 'SDL', 'include'),
                             '-I', os.path.join(d, 'shaderc', 'include')]


def compile_one(job):
    cmd, src, obj = job
    r = subprocess.run(cmd + ['-c', src, '-o', obj], capture_output=True, text=True)
    return src, r.returncode, r.stdout + r.stderr


def check_gen():
    """--check: stand-in generated headers (no dump), so the runtime compiles for iOS in CI. Never linked, never used
    for a real build (a folder of its own: build/ios/check-gen)."""
    g = os.path.join(BUILD, 'check-gen')
    os.makedirs(g, exist_ok=True)
    sys.path.insert(0, os.path.join(REPO, 'tools', 'lifter'))
    import gen_tables as G                           # its lists of the game's symbols; nothing is read from a dump here
    h = ['/* tools/ios/build_ios.py --check: stand-in values, NOT a game: the runtime is only compiled */',
         '#ifndef SMO_IMAGE_H', '#define SMO_IMAGE_H', '#define GAME_VERSION "1.0.0"', '#define SMO_LAYOUT "ios"',
         '#define SMO_LAYOUT_GUEST_BASE 0x%xULL' % T.GUEST_BASE, '#define SMO_LAYOUT_IMPORT_BASE 0x%xULL' % T.IMPORT_BASE,
         '#define SMO_LAYOUT_HOSTFN_BASE 0x%xULL' % T.HOSTFN_BASE, '#define SMO_LAYOUT_SDK_BASE 0x%xULL' % T.SDK_BASE,
         '#define SDK_VERSION 0x03050100u', '#define GAME_ELF_DEFAULT "../dump/base/elf/main.elf"', '#define GAME_BUILD_ID "0"']
    for n in ('GUEST_FILE_IMAGE', 'GUEST_IMAGE_SIZE', 'GUEST_RO_END', 'GUEST_TEXT_SIZE'):
        h.append('#define %s 0x1000ULL' % n)
    for n in ('GUEST_RELA', 'GUEST_RELASZ', 'GUEST_JMPREL', 'GUEST_PLTRELSZ', 'GUEST_DYNSYM', 'GUEST_DYNSTR', 'GUEST_INIT_ARRAY_SIZE'):
        h.append('#define %s 0x0ULL' % n)
    h.append('#define GUEST_INIT_ARRAY (GUEST_BASE + 0x0ULL)')
    h += ['#define GAME_SYM_%s 0ULL' % n for n in G.GAME_SYMS + G.GAME_SYMS_OPTIONAL]
    h += ['#define GAME_VSYM_%s 0ULL' % short for _, _, short in G.GAME_VSYMS]
    h += ['#define GAME_FN_%s 0ULL' % short for _, short in G.GAME_FUNCS]
    h += ['#define SDK_IMAGE_SIZE_GEN 0x1000ULL', '#define SDK_TEXT_SIZE_GEN 0x1000ULL', '#endif', '']
    with open(os.path.join(g, 'image.h'), 'w') as f:
        f.write('\n'.join(h))
    for name, var in (('fake_whitelist.h', 'audit_whitelist'), ('fake_openlist.h', 'audit_openlist')):
        with open(os.path.join(g, name), 'w') as f:
            f.write('/* stand-in */\nstatic const char *const %s[] = { "" };\n' % var)
    with open(os.path.join(g, 'sdklift_install.h'), 'w') as f:
        f.write('/* stand-in */\nstatic const char *const sdk_install_names[] = { 0 };\n')
    with open(os.path.join(g, 'funcs.h'), 'w') as f:
        f.write('/* stand-in */\n')
    # the SDK self-test's reference data does not come from the game: made as the real build makes it
    src = open(os.path.join(REPO, 'tools', 'lifter', 'gen_sdktest.py')).read()
    src = src.replace("OUT = T.build('gen', 'sdktest_data.h')", 'OUT = %r' % os.path.join(g, 'sdktest_data.h'))
    exec(compile(src, 'gen_sdktest.py', 'exec'), {'__name__': '__main__', '__file__': os.path.join(REPO, 'tools', 'lifter', 'gen_sdktest.py')})
    return g


def step_runtime(jobs, check=False):
    rt, renamed = relayout_runtime()
    log('runtime: %s (%d files with lifted-function names made the ios layout\'s)' % (rt, renamed))
    gen = check_gen() if check else T.build('gen')
    if not check and not os.path.exists(os.path.join(gen, 'image.h')):
        sys.exit('build_ios: no %s: run the lift step first' % os.path.join(gen, 'image.h'))
    obj_dir = os.path.join(BUILD, 'obj', 'check' if check else 'host')
    os.makedirs(obj_dir, exist_ok=True)
    cc = clang()
    base = runtime_flags(rt, gen)
    deps = glob.glob(os.path.join(rt, '*.h')) + glob.glob(os.path.join(rt, '*.inc')) + glob.glob(os.path.join(rt, 'ios', '*.h')) + \
        glob.glob(os.path.join(rt, 'android', '*.h')) + glob.glob(os.path.join(gen, '*.h')) + \
        [os.path.join(rt, n) for n in ('nvn_vk_draw.c', 'nvn_vk_store.c', 'nvn_vk_m4.c', 'nvn_vk_wd.c', 'nvn_vk_motion.c', 'nvn_vk_objmo.c')]
    newest = max(os.path.getmtime(d) for d in deps if os.path.exists(d))
    todo, objs = [], []
    for src in runtime_sources(rt, check):
        obj = os.path.join(obj_dir, os.path.basename(src).rsplit('.', 1)[0] + '.o')
        objs.append(obj)
        flags = base + (['-fobjc-arc', '-fmodules'] if src.endswith('.m') else ['-std=gnu11'])
        if not os.path.exists(obj) or os.path.getmtime(obj) < max(os.path.getmtime(src), newest):
            todo.append(([cc] + flags, src, obj))
    t0 = time.time()
    failed = []
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        for src, code, text in pool.map(compile_one, todo):
            if code:
                failed.append(src)
                log('FAILED %s\n%s' % (os.path.relpath(src, rt), text[-6000:]))
    log('runtime: %d of %d files compiled for iOS, %d failed (%.0f s)' % (len(todo), len(objs), len(failed), time.time() - t0))
    if failed:
        sys.exit(1)
    return objs


# ---------------------------------------------------------------- app
def step_app(host_objs):
    game = sorted(glob.glob(os.path.join(BUILD, 'obj', 'main', '*.obj')))
    if len(game) < 200:
        sys.exit('build_ios: only %d lifted objects: run the compile step first' % len(game))
    app = os.path.join(BUILD, 'Payload', APP_NAME + '.app')
    shutil.rmtree(os.path.join(BUILD, 'Payload'), ignore_errors=True)
    os.makedirs(app)
    exe = os.path.join(app, APP_NAME)
    rsp = os.path.join(BUILD, 'link.rsp')
    with open(rsp, 'w') as f:
        f.write('\n'.join('"%s"' % p for p in host_objs + game))
    libs = [os.path.join(DEPS, 'sdl3', 'libSDL3.a'), os.path.join(DEPS, 'moltenvk', 'libMoltenVK.a'), os.path.join(DEPS, 'shaderc', 'libshaderc_combined.a')]
    cmd = [out(['xcrun', '--sdk', 'iphoneos', '-f', 'clang++'])] + target_flags() + ['-o', exe, '@' + rsp] + libs + \
        sum([['-framework', fw] for fw in FRAMEWORKS], []) + \
        ['-lc++', '-Wl,-dead_strip', '-Wl,-export_dynamic',
         # SDL and the renderer look the Vulkan functions up in the process itself (MoltenVK is linked in)
         '-Wl,-u,_vkGetInstanceProcAddr', '-Wl,-u,_vkEnumerateInstanceExtensionProperties', '-Wl,-u,_vkCreateInstance',
         '-Wl,-map,' + os.path.join(BUILD, 'SMO.map')]
    t0 = time.time()
    run(cmd)
    log('linked %s: %.0f MB in %.0f s' % (exe, os.path.getsize(exe) / 2 ** 20, time.time() - t0))
    # Info.plist
    with open(os.path.join(REPO, 'packaging', 'ios', 'Info.plist'), 'rb') as f:
        info = plistlib.load(f)
    info.update({'CFBundleIdentifier': BUNDLE_ID, 'CFBundleExecutable': APP_NAME, 'CFBundleShortVersionString': VERSION,
                 'CFBundleVersion': VERSION, 'MinimumOSVersion': IOS_MIN})
    with open(os.path.join(app, 'Info.plist'), 'wb') as f:
        plistlib.dump(info, f)
    # the icon: SMO_ICON (your own picture, e.g. from the private repository), else the port's own
    icon = os.environ.get('SMO_ICON') or os.path.join(REPO, 'packaging', 'ios', 'icon.png')
    if os.path.exists(icon):
        for size, name in ((120, 'AppIcon60x60@2x.png'), (180, 'AppIcon60x60@3x.png')):
            run(['sips', '-s', 'format', 'png', '-z', str(size), str(size), icon, '--out', os.path.join(app, name)])
    # licences
    lic = os.path.join(app, 'licenses')
    os.makedirs(lic)
    shutil.copy(os.path.join(REPO, 'LICENSE'), os.path.join(lic, 'SMO-port_GPL-3.0.txt'))
    for name, path in (('SDL3_zlib.txt', os.path.join(DEPS, 'src', 'SDL', 'LICENSE.txt')), ('MoltenVK_Apache-2.0.txt', os.path.join(DEPS, 'moltenvk', 'LICENSE')),
                       ('shaderc_Apache-2.0.txt', os.path.join(DEPS, 'src', 'shaderc', 'LICENSE'))):
        if os.path.exists(path):
            shutil.copy(path, os.path.join(lic, name))
    for p in glob.glob(os.path.join(REPO, 'docs', 'licenses', '*')):
        shutil.copy(p, lic)
    ent = os.path.join(REPO, 'packaging', 'ios', 'SMO.entitlements')
    run(['codesign', '--force', '--sign', '-', '--timestamp=none', '--entitlements', ent, app], check=False)
    ipa = os.path.join(BUILD, 'SMO.ipa')
    if os.path.exists(ipa):
        os.remove(ipa)
    run(['zip', '-qry', ipa, 'Payload'], cwd=BUILD)
    log('Done: %s (%.0f MB). It holds code made from your own game: keep it to yourself (a private repository).' % (ipa, os.path.getsize(ipa) / 2 ** 20))


# names the lifted game and the generated tables define (build/ios/lift, build/ios/gen): the link check leaves them out
GENERATED = re.compile(r'^_(?:__real_|__wrap_)?(?:f_[0-9a-f]+|imp_\w+|h_\w+|call_indirect|fn_table\w*|dyn_sym\w*|sdk_\w+|g_import_addr|'
                       r'guest_\w+_gen|lifted_\w+)$')


def step_linkcheck(host_objs):
    """--check: the runtime linked without the game: every symbol it lacks must be one the lifted game or the generated
    tables define. Anything else (a host function iOS does not provide) is an error."""
    exe = os.path.join(BUILD, 'linkcheck')
    libs = [os.path.join(DEPS, 'sdl3', 'libSDL3.a'), os.path.join(DEPS, 'moltenvk', 'libMoltenVK.a'), os.path.join(DEPS, 'shaderc', 'libshaderc_combined.a')]
    cmd = [out(['xcrun', '--sdk', 'iphoneos', '-f', 'clang++'])] + target_flags() + ['-o', exe] + host_objs + libs + \
        sum([['-framework', fw] for fw in FRAMEWORKS], []) + ['-lc++', '-Wl,-dead_strip']
    r = subprocess.run(cmd, capture_output=True, text=True)
    missing = sorted(set(re.findall(r'^\s*"(_[^"]+)", referenced from:', r.stderr, re.M)))
    host = [m for m in missing if not GENERATED.match(m)]
    log('linkcheck: %d symbols the game and its tables will bring, %d missing on the host' % (len(missing) - len(host), len(host)))
    for m in host:
        log('  MISSING ' + m)
    if host or (r.returncode and not missing):
        log(r.stderr[-6000:])
        sys.exit('build_ios: the iOS host lacks %d symbols' % len(host))


def main():
    args = sys.argv[1:]
    check = '--check' in args
    jobs = int(args[args.index('-j') + 1]) if '-j' in args else max(1, os.cpu_count() or 4)
    steps = args[args.index('--steps') + 1].split(',') if '--steps' in args else (['deps', 'runtime', 'linkcheck'] if check else ['deps', 'lift', 'compile', 'runtime', 'app'])
    os.makedirs(BUILD, exist_ok=True)
    host = None
    for s in steps:
        log('== %s' % s)
        if s == 'deps':
            step_deps()
        elif s == 'lift':
            step_lift()
        elif s == 'compile':
            step_compile(jobs)
        elif s == 'runtime':
            host = step_runtime(jobs, check)
        elif s == 'linkcheck':
            step_linkcheck(host if host is not None else step_runtime(jobs, check))
        elif s == 'app':
            step_app(host if host is not None else step_runtime(jobs))
        else:
            sys.exit('build_ios: unknown step %s' % s)
    if check:
        log('Compile check passed: the runtime and the iOS host build for arm64 iOS.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
