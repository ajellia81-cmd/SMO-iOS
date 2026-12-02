"""List what is inside .szs archives (Yaz0-compressed SARC): file names and sizes, and for each layout (.bflyt) the
fonts it names (its fnl1 section). For checking the Korean files against the game's own:

    python tools/ios/list_szs.py <file.szs> [<file.szs> ...]

Prints names only (no game data is copied anywhere).
"""
import struct
import sys


def yaz0(data):
    if data[:4] != b'Yaz0':
        return data
    size = struct.unpack_from('>I', data, 4)[0]
    out = bytearray()
    i = 16
    while len(out) < size:
        code = data[i]; i += 1
        for bit in range(8):
            if len(out) >= size:
                break
            if code & (0x80 >> bit):
                out.append(data[i]); i += 1
            else:
                b1, b2 = data[i], data[i + 1]; i += 2
                dist = ((b1 & 0x0f) << 8 | b2) + 1
                n = b1 >> 4
                if n == 0:
                    n = data[i] + 0x12; i += 1
                else:
                    n += 2
                for _ in range(n):
                    out.append(out[-dist])
    return bytes(out)


def sarc(data):
    if data[:4] != b'SARC':
        raise ValueError('not a SARC')
    bom = data[6:8]
    e = '<' if bom == b'\xff\xfe' else '>'
    hdr_len = struct.unpack_from(e + 'H', data, 4)[0]
    data_off = struct.unpack_from(e + 'I', data, 0x0c)[0]
    sfat = hdr_len
    node_count = struct.unpack_from(e + 'H', data, sfat + 6)[0]
    nodes = [struct.unpack_from(e + 'IIII', data, sfat + 12 + 16 * k) for k in range(node_count)]
    sfnt = sfat + 12 + 16 * node_count
    names_at = sfnt + 8
    files = []
    for h, attr, start, end in nodes:
        name = '?'
        if attr & 0x01000000:
            off = names_at + (attr & 0xffff) * 4
            name = data[off:data.index(b'\0', off)].decode('utf-8', 'replace')
        files.append((name, data[data_off + start:data_off + end]))
    return files


def fonts_of_layout(b):
    e = '<' if b[4:6] == b'\xff\xfe' else '>'
    hdr = struct.unpack_from(e + 'H', b, 6)[0]
    n = struct.unpack_from(e + 'H', b, 0x10)[0]
    off = hdr
    for _ in range(n):
        magic = b[off:off + 4]
        size = struct.unpack_from(e + 'I', b, off + 4)[0]
        if magic == b'fnl1':
            count = struct.unpack_from(e + 'H', b, off + 8)[0]
            base = off + 12
            out = []
            for k in range(count):
                o = struct.unpack_from(e + 'I', b, base + 4 * k)[0]
                s = base + o
                out.append(b[s:b.index(b'\0', s)].decode('utf-8', 'replace'))
            return out
        off += size
    return []


def main():
    for path in sys.argv[1:]:
        print('== %s' % path)
        try:
            files = sarc(yaz0(open(path, 'rb').read()))
        except Exception as ex:
            print('  (%s)' % ex)
            continue
        for name, b in files:
            extra = ''
            if name.endswith('.bflyt'):
                try:
                    extra = '  fonts: ' + ', '.join(fonts_of_layout(b))
                except Exception as ex:
                    extra = '  (fonts: %s)' % ex
            print('  %9d  %s%s' % (len(b), name, extra))


if __name__ == '__main__':
    main()
