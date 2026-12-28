#!/usr/bin/env python3
"""列出 PE 文件的导入 DLL 名称。

没有 dumpbin（本机无 Windows SDK），用纯 struct 解析 PE 导入目录。
用法: python pe_imports.py <exe|dll> [...]
"""
import struct
import sys


def sections(data, opt, nsec, opt_size):
    sec_off = opt + opt_size
    out = []
    for i in range(nsec):
        o = sec_off + i * 40
        name = data[o:o + 8].rstrip(b"\0").decode("ascii", "replace")
        vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, o + 8)
        out.append((name, vaddr, vsize, rawptr, rawsize))
    return out


def rva2off(secs, rva):
    for _name, vaddr, vsize, rawptr, rawsize in secs:
        if vaddr <= rva < vaddr + max(vsize, rawsize):
            off = rawptr + (rva - vaddr)
            if 0 <= off < 2 ** 31:
                return off
    return None


def imports(path):
    data = open(path, "rb").read()
    if data[:2] != b"MZ":
        raise SystemExit(f"{path}: not MZ")
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if data[e_lfanew:e_lfanew + 4] != b"PE\0\0":
        raise SystemExit(f"{path}: not PE")
    coff = e_lfanew + 4
    nsec = struct.unpack_from("<H", data, coff + 2)[0]
    opt_size = struct.unpack_from("<H", data, coff + 16)[0]
    opt = coff + 20
    magic = struct.unpack_from("<H", data, opt)[0]
    dd_off = opt + (112 if magic == 0x20B else 96)
    imp_rva, _imp_size = struct.unpack_from("<II", data, dd_off + 1 * 8)

    secs = sections(data, opt, nsec, opt_size)
    names = []
    if imp_rva == 0:
        return names
    off = rva2off(secs, imp_rva)
    while off is not None:
        ilt, _ts, _fc, name_rva, iat = struct.unpack_from("<IIIII", data, off)
        if ilt == 0 and name_rva == 0 and iat == 0:
            break
        no = rva2off(secs, name_rva)
        if no is None:
            break
        end = data.index(b"\0", no)
        names.append(data[no:end].decode("ascii", "replace"))
        off += 20
    return names


def main():
    for path in sys.argv[1:]:
        try:
            deps = imports(path)
        except Exception as exc:  # noqa: BLE001
            print(f"{path}: ERROR {exc}")
            continue
        print(f"== {path}")
        for d in deps:
            print(f"   {d}")


if __name__ == "__main__":
    main()
