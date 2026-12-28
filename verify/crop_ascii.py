# 把 BMP 的一块区域按像素打成 ASCII，用来肉眼看字形轮廓。
# 用法：crop_ascii.py <bmp> <x0> <y0> <x1> <y1>
import sys, struct

RAMP = ' .:-=+*#%@'

def load(path):
    d = open(path, 'rb').read()
    off = struct.unpack_from('<I', d, 10)[0]
    w = struct.unpack_from('<i', d, 18)[0]
    h = struct.unpack_from('<i', d, 22)[0]
    stride = (w * 3 + 3) // 4 * 4
    flip = h > 0
    h = abs(h)
    out = []
    for y in range(h):
        src = h - 1 - y if flip else y
        row = off + src * stride
        line = []
        for x in range(w):
            b, g, r = d[row + x*3], d[row + x*3 + 1], d[row + x*3 + 2]
            line.append((r + g + b) // 3)
        out.append(line)
    return w, h, out

def main():
    path, x0, y0, x1, y1 = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5])
    w, h, px = load(path)
    x1 = min(x1, w); y1 = min(y1, h)
    print('%s crop x%d..%d y%d..%d (%dx%d)' % (path, x0, x1, y0, y1, x1-x0, y1-y0))
    for y in range(y0, y1):
        s = ''
        for x in range(x0, x1):
            v = px[y][x]
            s += RAMP[min(len(RAMP)-1, v * len(RAMP) // 256)]
        print('%3d|%s|' % (y, s))

if __name__ == '__main__':
    main()
