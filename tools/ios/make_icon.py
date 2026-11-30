#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The iOS app icon: the Android port's own launcher icon (tools/android/make_icon.py: original art, nothing from the
game: a night sky behind a ringed planet and a four-pointed star), as one square picture. iOS rounds the corners itself.

    python3 tools/ios/make_icon.py [out.png]          # default packaging/ios/icon.png (1024 x 1024)
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), 'android'))
import make_icon as A  # noqa: E402
from PIL import Image  # noqa: E402


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.dirname(HERE)), 'packaging', 'ios', 'icon.png')
    img = A.background().convert('RGBA')
    img.alpha_composite(A.foreground())
    m = A.SS * 18 // 108                     # the 72 dp a launcher shows of the 108 dp adaptive icon, as on Android
    img = img.crop((m, m, A.SS - m, A.SS - m)).resize((1024, 1024), Image.LANCZOS).convert('RGB')
    img.save(out)
    print('icon:', out)


if __name__ == '__main__':
    main()
