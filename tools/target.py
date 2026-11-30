"""Which game version a build is for, and where its files go (used by the tools, scripts and tests).

SMO_TARGET=1.0.0 (the default): the base package alone; its modules in build/dump/base, everything else under build/.
SMO_TARGET=<your update's version> (1.4.1): the update package applied; its modules in build/dump/update and a build
folder of its own, build/<version>/, laid out as build/ is (romfs, manual, functions, lift, obj, gen, bin, run, ...), so
the runtime's paths relative to its exe (..\\romfs, ..\\manual, ..\\userdata) work unchanged. build/dump is shared.
scripts/setup.py --target sets SMO_TARGET for every step it runs.

SMO_LAYOUT=console (the default) | android: where the guest's image, the SDK image and the placeholder ranges of the
runtime lie in the host's address space (guest pointers are host pointers, so the lifted code has them as constants).
console = the Switch's own addresses (0x71_0000_0000 ..); android = 0x40_0000_0000 .., below what Android maps on its
own (its libraries and heap above 0x70_0000_0000, the zygote's executable somewhere in 0x55 .. 0x65_0000_0000). The
android layout lifts into build/android/lift and writes its tables into build/android/gen; the rest is shared.
ios = the android layout's addresses (build/ios/lift, build/ios/gen; tools/ios/build_ios.py); SMO_IOS_BASE moves it.
"""
import os

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASE_VERSION = '1.0.0'
TARGET = os.environ.get('SMO_TARGET') or BASE_VERSION
IS_BASE = TARGET == BASE_VERSION
BUILD = os.path.join(REPO, 'build') if IS_BASE else os.path.join(REPO, 'build', TARGET)
DUMP_KIND = 'base' if IS_BASE else 'update'          # also the key of the package in build/dump/version.json
DUMP = os.path.join(REPO, 'build', 'dump', DUMP_KIND)
LAYOUT = os.environ.get('SMO_LAYOUT') or 'console'
_BASES = {'console': (0x7100000000, 0x7300000000, 0x7400000000, 0x7500000000),
          'android': (0x4000000000, 0x4100000000, 0x4200000000, 0x4300000000),
          # iOS port (2026-11-30): what the first device runs (iPhone 18 Pro Max, inside LiveContainer) showed: an
          # address space of 0x1_00f4_0000 .. 0x80_0000_0000 (extended virtual addressing), with 0x10_0000_0000 ..
          # 0x70_0000_0000 one region iOS keeps for itself and no gap of 4 GB below it. The one free stretch is
          # 0x70_0000_0000 .. 0x80_0000_0000 (64 GB): the four ranges sit inside it, clear of both of its ends.
          'ios': (0x7800000000, 0x7900000000, 0x7a00000000, 0x7b00000000)}
if os.environ.get('SMO_IOS_BASE'):          # iOS port: another place for the four ranges (0x1_0000_0000 apart), e.g. 0x300000000
    _b = int(os.environ['SMO_IOS_BASE'], 0)
    _BASES['ios'] = (_b, _b + 0x100000000, _b + 0x200000000, _b + 0x300000000)
if LAYOUT not in _BASES:
    raise SystemExit('SMO_LAYOUT=%s: not a layout (%s)' % (LAYOUT, ', '.join(_BASES)))
GUEST_BASE, IMPORT_BASE, HOSTFN_BASE, SDK_BASE = _BASES[LAYOUT]


def build(*parts):
    """A path in this target's build folder (the lifted code and the tables of a non-default layout: its own)."""
    if LAYOUT != 'console' and parts and parts[0] in ('lift', 'gen'):
        return os.path.join(BUILD, LAYOUT, *parts)
    return os.path.join(BUILD, *parts)


def elf(module):
    """The converted module (main, sdk, subsdk0, rtld) of this target's package."""
    return os.path.join(DUMP, 'elf', module + '.elf')


def update_version():
    """The display version of the extracted update package (from its NACP), or None."""
    p = os.path.join(REPO, 'build', 'dump', 'update', 'control.nacp')
    if not os.path.isfile(p):
        return None
    return open(p, 'rb').read()[0x3060:0x3070].split(b'\0')[0].decode('ascii', 'replace')
