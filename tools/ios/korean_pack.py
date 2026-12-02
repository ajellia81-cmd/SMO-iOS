"""Korean for game 1.0.0 (iOS port): a mod made of the Korean files of YOUR update package.

    python tools/ios/korean_pack.py [--version 1.1.0] [--out build/SMO-korean.zip]

Game 1.0.0 already has Korean in its code (al's language list ends with KRko, CNzh, TWzh; OdysseyDecomp's
LanguageUtil.h), but not its files: they came with update 1.1.0 ("Korean is now supported", the only change of it). The
runtime asked 1.0.0 for "ko" and it crashed loading the Korean font (2026-11-30), so the port offers ko only when a mod
brings these files (runtime/nnmisc.c).

First extract your update's RomFS with the existing tool (its NSP, [0100000000010800] in its name, next to the base's):
    python tools/extract/romfs.py --dir <folder with the NSPs> --keys <prod.keys> --update
That writes build/<version>/romfs and build/<version>/romfs_changes.txt. This script takes from it:
  - every file under LocalizedData/KRko (the Korean messages and the Korean font, LayoutData/FontData.szs: each language
    has its own),
and nothing else: the rest of the game stays 1.0.0's. It writes a zip holding mods/korean/romfs/<path>; unzip it into
the Odyssey folder on the iPhone (Files app), so that Odyssey/mods/korean/romfs/LocalizedData/KRko exists.

The files are your game's data: the zip stays on your PC and your iPhone, it is not uploaded anywhere.
"""
import argparse
import os
import sys
import struct
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from list_szs import yaz0  # noqa: E402


def yaz0_store(raw):
    """Yaz0 with every byte a literal (the game decompresses any Yaz0; nothing is gained by packing 1.4 MB)."""
    out = bytearray(b'Yaz0' + struct.pack('>I', len(raw)) + bytes(8))
    for i in range(0, len(raw), 8):
        out.append(0xff)
        out += raw[i:i + 8]
    return bytes(out)


def rename_in_sarc(data, rename):
    """The same SARC with some files renamed: names table rewritten (padded to its old length so the data section, and with
    it every file's alignment, stays where it was), nodes re-sorted by the new names' hashes."""
    assert data[:4] == b'SARC' and data[6:8] == b'\xff\xfe', 'a little-endian SARC'
    hdr = struct.unpack_from('<H', data, 4)[0]
    data_off = struct.unpack_from('<I', data, 0x0c)[0]
    sfat = hdr
    count, mult = struct.unpack_from('<HI', data, sfat + 6)
    nodes = [struct.unpack_from('<IIII', data, sfat + 12 + 16 * k) for k in range(count)]
    sfnt = sfat + 12 + 16 * count
    names_at = sfnt + 8
    entries = []
    for h, attr, start, end in nodes:
        off = names_at + (attr & 0xffff) * 4
        name = data[off:data.index(b'\0', off)].decode()
        entries.append((rename.get(name, name), start, end))

    def hsh(n):
        v = 0
        for ch in n.encode():
            v = (v * mult + ch) & 0xffffffff
        return v
    entries.sort(key=lambda e: hsh(e[0]))
    table = bytearray()
    sfat_nodes = bytearray()
    for name, start, end in entries:
        sfat_nodes += struct.pack('<IIII', hsh(name), 0x01000000 | (len(table) // 4), start, end)
        table += name.encode() + b'\0'
        table += bytes(-len(table) % 4)
    room = data_off - names_at
    if len(table) > room:
        raise ValueError('renamed names do not fit (%d > %d)' % (len(table), room))
    table += bytes(room - len(table))
    out = bytearray(data)
    out[sfat + 12:sfat + 12 + 16 * count] = sfat_nodes
    out[names_at:data_off] = table
    return bytes(out)


# 1.3.0 names the Korean fonts with the language (TitleFont60KRko.bffnt, MessageFont38KRko.bffnt); 1.0.0's code asks every
# language's FontData.szs for TitleFont60.bffnt and MessageFont38.bffnt, found nothing and crashed in
# nn::ui2d::TextBox::GetFont (2026-12-02, LayoutData/SaveMessage.szs). The Korean ones are given the names 1.0.0 asks for.
def fix_font_names(raw):
    files = raw
    sarc = yaz0(files)
    names = []
    hdr = struct.unpack_from('<H', sarc, 4)[0]
    count = struct.unpack_from('<H', sarc, hdr + 6)[0]
    rename = {}
    names_at = hdr + 12 + 16 * count + 8
    for k in range(count):
        attr = struct.unpack_from('<I', sarc, hdr + 12 + 16 * k + 4)[0]
        off = names_at + (attr & 0xffff) * 4
        n = sarc[off:sarc.index(b'\0', off)].decode()
        names.append(n)
        if n.endswith('KRko.bffnt'):
            rename[n] = n[:-len('KRko.bffnt')] + '.bffnt'
    for a, b in rename.items():
        print('  font renamed: %s -> %s' % (a, b))
    return yaz0_store(rename_in_sarc(sarc, rename)) if rename else raw

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BUILD = os.path.join(REPO, 'build')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--version', help='the update version folder under build/ (default: the only one with romfs_changes.txt)')
    ap.add_argument('--out', default=os.path.join(BUILD, 'SMO-korean.zip'))
    a = ap.parse_args()
    versions = [v for v in sorted(os.listdir(BUILD)) if os.path.isfile(os.path.join(BUILD, v, 'romfs_changes.txt'))] if os.path.isdir(BUILD) else []
    if a.version:
        versions = [a.version]
    if len(versions) != 1:
        sys.exit('korean_pack: give --version (found: %s); extract your update first: '
                 'python tools/extract/romfs.py --dir <NSP folder> --keys <prod.keys> --update' % (', '.join(versions) or 'none'))
    ver = versions[0]
    root = os.path.join(BUILD, ver, 'romfs')
    picked = []
    with open(os.path.join(BUILD, ver, 'romfs_changes.txt'), encoding='utf-8') as f:
        for line in f:
            if line.startswith('#'):
                continue
            kind, size, _, path = line.rstrip('\n').split('\t', 3)
            p = path.replace('\\', '/').lstrip('/')
            # only the KRko folder: the fonts are per language (LocalizedData/<lang>/LayoutData/FontData.szs, so Korean's own
            # font is there too) and the other languages keep 1.0.0's files. By path, not by kind: without the base's RomFS
            # extracted (build/romfs) every file of the update is listed as added.
            # and the message project shared by every language (LocalizedData/Common/ProjectData.szs: the tag groups,
            # styles and attributes the messages refer to by number). 1.0.0's crashed reading 1.3.0's Korean messages
            # (2026-12-02: SIGSEGV right after ProjectData.szs was read): the Korean messages need their own version's.
            if '/KRko/' in '/' + p or p == 'LocalizedData/Common/ProjectData.szs':
                picked.append((kind, int(size), p))
    if not any('KRko' in p for _, _, p in picked):
        sys.exit('korean_pack: update %s adds no KRko files: Korean came with 1.1.0, use that update or a later one' % ver)
    total = 0
    with zipfile.ZipFile(a.out, 'w', zipfile.ZIP_STORED) as z:
        for kind, size, p in picked:
            src = os.path.join(root, *p.split('/'))
            if not os.path.isfile(src):
                sys.exit('korean_pack: %s is listed but not in %s (extract the update again)' % (p, root))
            if p.endswith('KRko/LayoutData/FontData.szs'):
                z.writestr('mods/korean/romfs/' + p, fix_font_names(open(src, 'rb').read()))
            else:
                z.write(src, 'mods/korean/romfs/' + p)
            total += size
            print('  %-7s %9d  %s' % (kind, size, p))
    print('korean_pack: %d files, %.1f MB from update %s -> %s' % (len(picked), total / 2 ** 20, ver, a.out))
    print('Unzip it into the Odyssey folder on the iPhone (Odyssey/mods/korean/romfs/...), then set the iPhone to Korean or put '
          'SMO_LANGUAGE=ko in Odyssey/config/env.txt.')


if __name__ == '__main__':
    main()
