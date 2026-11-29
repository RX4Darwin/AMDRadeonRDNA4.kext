#!/usr/bin/env python3
# jpeg-compare: the card's JPEG decode (vtdecode's "native" output, userspace/video/vtdecode.m) against a CPU decode of the same
# image or motion-JPEG movie (ffmpeg's, with its default IDCT and with the IJG integer one): per plane, how many samples differ
# and by how much. Exit 1 if, against both, some sample differs by more than --tolerance (default 1).
#
#   jpeg-compare.py card.yuv image.jpg|movie.mov 420f|yuvf|444f|grey [--tolerance N]
import subprocess
import sys


def ffmpeg(path, pix_fmt, idct):
    return subprocess.run(['ffmpeg', '-loglevel', 'error', '-idct', idct, '-i', path, '-f', 'rawvideo', '-pix_fmt', pix_fmt, '-'],
                          check=True, capture_output=True).stdout


def size(path):
    out = subprocess.run(['ffprobe', '-v', 'error', '-select_streams', 'v:0', '-show_entries', 'stream=width,height', '-of', 'csv=p=0',
                          path], check=True, capture_output=True, text=True).stdout
    w, h = out.strip().split(',')[:2]
    return int(w), int(h)


def card_planes(data, fmt, w, h):
    """One frame of vtdecode's output as planar Y, Cb, Cr (Cb, Cr None for grey)."""
    cw2 = (w + 1) // 2
    if fmt in ('420f', 'grey'):
        y = data[:w * h]
        uv = data[w * h:w * h + cw2 * 2 * ((h + 1) // 2)]
        return y, uv[0::2], uv[1::2], w * h + len(uv)
    if fmt == 'yuvf':
        rows = [data[r * cw2 * 4:(r + 1) * cw2 * 4] for r in range(h)]
        y = b''.join(r[0::2][:w] for r in rows)
        return y, b''.join(r[1::4] for r in rows), b''.join(r[3::4] for r in rows), cw2 * 4 * h
    if fmt == '444f':
        y = data[:w * h]
        uv = data[w * h:3 * w * h]
        return y, uv[0::2], uv[1::2], 3 * w * h
    raise SystemExit('format ' + fmt)


def ref_planes(data, fmt, w, h):
    cw = {'420f': (w + 1) // 2, 'yuvf': (w + 1) // 2, '444f': w, 'grey': 0}[fmt]
    ch = {'420f': (h + 1) // 2, 'yuvf': h, '444f': h, 'grey': 0}[fmt]
    y = data[:w * h]
    u = data[w * h:w * h + cw * ch]
    v = data[w * h + cw * ch:w * h + 2 * cw * ch]
    return y, u, v, w * h + 2 * cw * ch


def diff(a, b):
    n = sum(1 for x, y in zip(a, b) if x != y)
    m = max((abs(x - y) for x, y in zip(a, b)), default=0)
    return n, m, len(a) == len(b)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    tol = int(sys.argv[sys.argv.index('--tolerance') + 1]) if '--tolerance' in sys.argv else 1
    if '--tolerance' in sys.argv:
        args.remove(str(tol))
    card_path, src, fmt = args
    w, h = size(src)
    card = open(card_path, 'rb').read()
    pix = {'420f': 'yuvj420p', 'yuvf': 'yuvj422p', '444f': 'yuvj444p', 'grey': 'gray'}[fmt]
    best = None
    for idct in ('auto', 'int'):
        ref = ffmpeg(src, pix, idct)
        at_c = at_r = frame = 0
        totals = [[0, 0], [0, 0], [0, 0]]
        while at_r < len(ref) and at_c < len(card):
            cy, cu, cv, nc = card_planes(card[at_c:], fmt, w, h)
            ry, ru, rv, nr = ref_planes(ref[at_r:], fmt, w, h)
            pairs = [(cy, ry)] + ([] if fmt == 'grey' else [(cu, ru), (cv, rv)])
            for i, (c, r) in enumerate(pairs):
                n, m, same = diff(c, r)
                if not same:
                    raise SystemExit(f'frame {frame}: plane {i} sizes differ ({len(c)} vs {len(r)})')
                totals[i][0] += n
                totals[i][1] = max(totals[i][1], m)
            if fmt == 'grey' and any(x != 128 for x in cu + cv):
                raise SystemExit(f'frame {frame}: grey picture with chroma other than 128')
            at_c += nc
            at_r += nr
            frame += 1
        if at_c != len(card) or at_r != len(ref):
            raise SystemExit(f'frame counts differ (card {len(card)} bytes, CPU {len(ref)} bytes, {frame} frames compared)')
        print(f'{src} vs ffmpeg -idct {idct}: {frame} frame(s); differing samples Y {totals[0][0]} (max {totals[0][1]}), '
              f'Cb {totals[1][0]} (max {totals[1][1]}), Cr {totals[2][0]} (max {totals[2][1]})')
        m = max(t[1] for t in totals)
        best = m if best is None else min(best, m)
    sys.exit(1 if best > tol else 0)


main()
