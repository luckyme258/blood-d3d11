# 逐行测量 BMP 里的文字包围盒：每段连续非背景行给出 y 范围、x 范围、像素数。
# 用来判断中文是否真的画出了字形（宽度应≈字数×字号），还是缩成方块/被裁掉。
import sys, struct

def load(path):
    d = open(path, 'rb').read()
    off = struct.unpack_from('<I', d, 10)[0]
    w = struct.unpack_from('<i', d, 18)[0]
    h = struct.unpack_from('<i', d, 22)[0]
    bpp = struct.unpack_from('<H', d, 28)[0]
    if bpp != 24:
        raise SystemExit('need 24bpp, got %d' % bpp)
    stride = (w * 3 + 3) // 4 * 4
    flip = h > 0
    h = abs(h)
    px = {}
    for y in range(h):
        src = h - 1 - y if flip else y          # 归一化成 top-down
        row = off + src * stride
        line = []
        for x in range(w):
            b, g, r = d[row + x*3], d[row + x*3 + 1], d[row + x*3 + 2]
            line.append((r, g, b))
        px[y] = line
    return w, h, px

def main():
    path = sys.argv[1]
    thr = int(sys.argv[2]) if len(sys.argv) > 2 else 12
    w, h, px = load(path)
    # 背景取(0,0)与四角的众数近似
    bg = px[0][0]
    print('size=%dx%d bg(rgb)=%s thr=%d' % (w, h, bg, thr))

    def lit(c):
        return abs(c[0]-bg[0]) + abs(c[1]-bg[1]) + abs(c[2]-bg[2]) > thr

    # 每行统计
    rows = []
    for y in range(h):
        xs = [x for x in range(w) if lit(px[y][x])]
        rows.append(xs)

    # 找出连续有内容的行段
    segs = []
    y = 0
    while y < h:
        if rows[y]:
            y0 = y
            while y < h and rows[y]:
                y += 1
            y1 = y - 1
            xs = set()
            n = 0
            for yy in range(y0, y1+1):
                xs.update(rows[yy])
                n += len(rows[yy])
            if n > 20:
                segs.append((y0, y1, min(xs), max(xs), n))
        else:
            y += 1

    print('text bands: %d' % len(segs))
    for i, (y0, y1, x0, x1, n) in enumerate(segs):
        print('  band%d y=%3d..%3d (h=%2d)  x=%3d..%3d (w=%3d)  px=%d' %
              (i, y0, y1, y1-y0+1, x0, x1, x1-x0+1, n))

if __name__ == '__main__':
    main()
