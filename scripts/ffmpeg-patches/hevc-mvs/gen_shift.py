#!/usr/bin/env python3
"""Generate a raw YUV420p clip where every frame is the previous one shifted.

The point is to know the ground truth: if frame i is frame 0 translated by
(dx*i, dy*i) pixels, then a correct motion-vector export must report
motion = (-dx, -dy) pixels for the interior of every inter frame, because the
block at (x, y) is copied from (x - dx, y - dy) in the reference.

Usage: gen_shift.py <out.yuv> <dx> <dy> [frames] [width] [height]
"""

import sys

W, H = 320, 240
N = 30
GW, GH = 16, 12  # coarse control grid, bilinearly upscaled


def make_base(seed=12345):
    """Smooth, aperiodic luma: keeps the SAD surface with one unique minimum."""
    state = seed
    grid = []
    for _ in range(GH + 1):
        row = []
        for _ in range(GW + 1):
            state = (state * 1103515245 + 12345) & 0xFFFFFFFF
            row.append((state >> 16) & 0xFF)
        grid.append(row)

    plane = bytearray(W * H)
    for y in range(H):
        gy = y * GH / H
        y0 = min(int(gy), GH - 1)
        fy = gy - y0
        for x in range(W):
            gx = x * GW / W
            x0 = min(int(gx), GW - 1)
            fx = gx - x0
            v = (grid[y0][x0] * (1 - fx) * (1 - fy) + grid[y0][x0 + 1] * fx * (1 - fy) +
                 grid[y0 + 1][x0] * (1 - fx) * fy + grid[y0 + 1][x0 + 1] * fx * fy)
            plane[y * W + x] = max(0, min(255, int(v)))
    return plane


def main():
    global W, H
    out = sys.argv[1]
    dx = int(sys.argv[2])
    dy = int(sys.argv[3])
    n = int(sys.argv[4]) if len(sys.argv) > 4 else N
    w = int(sys.argv[5]) if len(sys.argv) > 5 else W
    h = int(sys.argv[6]) if len(sys.argv) > 6 else H

    W, H = w, h
    base = make_base()
    cw, ch = W // 2, H // 2
    chroma = bytes([128]) * (cw * ch)

    with open(out, "wb") as f:
        for i in range(n):
            sx, sy = dx * i, dy * i
            luma = bytearray(W * H)
            for y in range(H):
                syy = y - sy
                if syy < 0:
                    syy = 0
                elif syy >= H:
                    syy = H - 1
                row = syy * W
                for x in range(W):
                    sxx = x - sx
                    if sxx < 0:
                        sxx = 0
                    elif sxx >= W:
                        sxx = W - 1
                    luma[y * W + x] = base[row + sxx]
            f.write(luma)
            f.write(chroma)
            f.write(chroma)

    print("wrote %s: %d frames, shift (%d,%d) px/frame, %dx%d" % (out, n, dx, dy, W, H))


if __name__ == "__main__":
    main()
