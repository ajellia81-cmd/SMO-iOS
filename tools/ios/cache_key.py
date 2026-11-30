#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Prints the key of the lift cache (.github/workflows/ios.yml): your dump, the lifter, the wraps and how the lifted C
is compiled. The cache itself (lifted C and its objects, made from your game) lives only in the private repository."""
import hashlib
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build_ios as B  # noqa: E402

h = hashlib.sha256(B.dump_key().encode())
with open(os.path.join(B.REPO, 'tools', 'lifter', 'build_main.py'), 'rb') as f:
    h.update(f.read())
h.update((B.IOS_MIN + os.environ.get('RECOMP_OPT', '-O2') + os.environ.get('SMO_IOS_BASE', '')).encode())
for n in ('runtime.h', 'neon.h', 'fpexact.h'):
    with open(os.path.join(B.REPO, 'runtime', n), 'rb') as f:
        h.update(f.read())
print(h.hexdigest()[:20])
