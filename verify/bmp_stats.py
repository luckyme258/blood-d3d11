#!/usr/bin/env python3
"""把 24 位 BMP 变成可读的数字 + ASCII 缩略图。

用途：本机 Read 不渲染图片，只能靠数字判断窗口里到底画了什么 ——
非黑占比、分区平均色、边缘密度、以及一张 96x30 的灰度缩略图。
用法: python bmp_stats.py <file.bmp> [cols]
"""
import struct
import sys


def load_bmp(path):
    data = open(path, "rb").read()
    if data[:2] != b"BM":
        raise SystemExit("not BMP")
    off = struct.unpack_from("<I", data, 10)[0]
    w, h = struct.unpack_from("<ii", data, 18)
    bpp = struct.unpack_from("<H", data, 28)[0]
    if bpp != 24:
        raise SystemExit(f"only 24bpp supported, got {bpp}")
    flip = h < 0
    h = abs(h)
    stride = ((w * 3 + 3) // 4) * 4
    rows = []
    for y in range(h):
        start = off + y * stride
        line = data[start:start + w * 3]
        if len(line) < w * 3:
            raise SystemExit("truncated")
        # BGR -> RGB
        px = [(line[i + 2], line[i + 1], line[i]) for i in range(0, w * 3, 3)]
        rows.append(px)
    if not flip:
        rows.reverse()  # BMP 默认自下而上
    return w, h, rows


def luma(p):
    return 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]


def main():
    path = sys.argv[1]
    cols = int(sys.argv[2]) if len(sys.argv) > 2 else 96
    w, h, rows = load_bmp(path)
    total = w * h

    nonblack = sum(1 for y in range(h) for p in rows[y] if p != (0, 0, 0))
    print(f"size={w}x{h}  nonblack={nonblack}/{total} ({100.0*nonblack/total:.1f}%)")

    # 分区平均色 4x3
    print("\n-- 分区平均色 (4 列 x 3 行) --")
    for gy in range(3):
        line = []
        y0, y1 = gy * h // 3, (gy + 1) * h // 3
        for gx in range(4):
            x0, x1 = gx * w // 4, (gx + 1) * w // 4
            sr = sg = sb = n = 0
            for y in range(y0, y1):
                row = rows[y]
                for x in range(x0, x1):
                    p = row[x]
                    sr += p[0]; sg += p[1]; sb += p[2]; n += 1
            line.append(f"({sr//n:3d},{sg//n:3d},{sb//n:3d})")
        print("  ".join(line))

    # 边缘密度：水平方向相邻像素差 > 24 的比例（文字/描边会把它抬高）
    edges = 0
    pairs = 0
    for y in range(h):
        row = rows[y]
        for x in range(1, w):
            a, b = row[x - 1], row[x]
            if abs(a[0] - b[0]) + abs(a[1] - b[1]) + abs(a[2] - b[2]) > 24:
                edges += 1
            pairs += 1
    print(f"\n水平边缘密度 = {100.0*edges/pairs:.2f}%")

    # 颜色种数（量化到 16 级）
    seen = set()
    for y in range(0, h, 3):
        row = rows[y]
        for x in range(0, w, 3):
            p = row[x]
            seen.add((p[0] >> 4, p[1] >> 4, p[2] >> 4))
    print(f"量化颜色种数 = {len(seen)}")

    # ASCII 缩略图
    ramp = " .:-=+*#%@"
    print(f"\n-- 缩略图 {cols} 列（亮度） --")
    step_x = w / cols
    rows_out = max(1, int(cols * h / w / 2.1))
    step_y = h / rows_out
    for oy in range(rows_out):
        y0 = int(oy * step_y)
        y1 = max(y0 + 1, int((oy + 1) * step_y))
        buf = []
        for ox in range(cols):
            x0 = int(ox * step_x)
            x1 = max(x0 + 1, int((ox + 1) * step_x))
            acc = n = 0
            for y in range(y0, min(y1, h)):
                row = rows[y]
                for x in range(x0, min(x1, w)):
                    acc += luma(row[x]); n += 1
            v = acc / n if n else 0.0
            idx = min(len(ramp) - 1, int(v / 256.0 * len(ramp)))
            buf.append(ramp[idx])
        print("|" + "".join(buf) + "|")


if __name__ == "__main__":
    main()
