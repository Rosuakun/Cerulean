"""Compare two same-size 8-bit RGB/RGBA PNG screenshots (adb screencap) without third-party modules.

  py -3 tools/pngdiff.py a.png b.png [--ignore-top 60]

Prints how many pixels differ, by how much at most, the share over a threshold and the bounding box of the differences.
--ignore-top skips rows at the top (the FPS overlay).
"""
import argparse
import struct
import zlib


def read_png(path):
    data = open(path, 'rb').read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n', path
    pos, idat, w = 8, b'', 0
    while pos < len(data):
        n, kind = struct.unpack('>I4s', data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        if kind == b'IHDR':
            w, h, depth, ctype, _, _, inter = struct.unpack('>IIBBBBB', body)
            assert depth == 8 and ctype in (2, 6) and not inter, (depth, ctype, inter)
            bpp = 4 if ctype == 6 else 3
        elif kind == b'IDAT':
            idat += body
        pos += 12 + n
    raw = zlib.decompress(idat)
    stride = w * bpp
    out = bytearray(h * stride)
    prev = bytearray(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if f == 1: line[x] = (line[x] + a) & 255
            elif f == 2: line[x] = (line[x] + b) & 255
            elif f == 3: line[x] = (line[x] + ((a + b) >> 1)) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out[y * stride:(y + 1) * stride] = line
        prev = line
    return w, h, bpp, out


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('a')
    ap.add_argument('b')
    ap.add_argument('--ignore-top', type=int, default=60)
    ap.add_argument('--threshold', type=int, default=8)
    a = ap.parse_args()
    wa, ha, ba, pa = read_png(a.a)
    wb, hb, bb, pb = read_png(a.b)
    assert (wa, ha) == (wb, hb), ((wa, ha), (wb, hb))
    diff = over = mx = 0
    box = [wa, ha, -1, -1]
    for y in range(a.ignore_top, ha):
        for x in range(wa):
            i, j = (y * wa + x) * ba, (y * wa + x) * bb
            d = max(abs(pa[i] - pb[j]), abs(pa[i + 1] - pb[j + 1]), abs(pa[i + 2] - pb[j + 2]))
            if d:
                diff += 1
                mx = max(mx, d)
                if d > a.threshold:
                    over += 1
                    box = [min(box[0], x), min(box[1], y), max(box[2], x), max(box[3], y)]
    n = wa * (ha - a.ignore_top)
    print(f'{diff} of {n} pixels differ ({100 * diff / n:.3f}%), max {mx}; over {a.threshold}: {over} ({100 * over / n:.3f}%)'
          + (f', box {box}' if over else ''))


if __name__ == '__main__':
    main()
