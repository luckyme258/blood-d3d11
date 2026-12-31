#!/usr/bin/env python3
"""p39_header_diff.py - 上游 `pkg/ui/win/ui_win.h` 逐版口径与差集（docs/39）

用途：把「上游这一版有没有动窗口 ABI」变成一个可复现的数字，而不是靠读 release notes。

用法：
    python p39_header_diff.py <目录>

`<目录>` 里放若干 `ui_vX.Y.Z.h` 文件（命名必须是 `ui_v0.0.25.h` 这种形态）。
取件方式（Windows，已登录的 gh）：

    $env:GH_PAGER=''
    $b64 = & gh api "repos/anomalyco/blood/contents/pkg/ui/win/ui_win.h?ref=v0.0.28" --jq '.content'
    [IO.File]::WriteAllBytes("$dir\\ui_v0.0.28.h", [Convert]::FromBase64String(($b64 -replace '\\s','')))

输出：每版一行（字节 / 行数 / 原型 strict / 原型 loose / ui_gpu_* 去重），
再逐对相邻版本给 added / removed。判读规则见 docs/39 §6：
**added 与 removed 都为空 = 这一版窗口侧不用动手。**

两种口径必须一起看（同 docs/37 记的那次计数歧义）：
  strict  只数行首函数声明，`name(...) ;` 结尾 —— 这是我们引用的口径（81 / 85）。
  loose   调 `type_regex` 去注释后任意位置 `name(...) ;` —— 会把 `memcpy` / `powf`
          这类 CRT 调用算进去，比 strict 多 2（83 / 87），不能用它对外报数。
"""

import os
import re
import sys


def read(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


def protos_strict(text):
    return set(re.findall(
        r"^[A-Za-z_][\w \*]*\b([A-Za-z_]\w*)\s*\([^;{]*\)\s*;", text, re.M))


def protos_loose(text):
    names = re.findall(r"([A-Za-z_]\w*)\s*\([^;{}]*\)\s*;", strip_comments(text), re.S)
    bad = {"if", "for", "while", "switch", "return", "sizeof"}
    return {n for n in names if n not in bad}


def gpu_symbols(text):
    return set(re.findall(r"\b(ui_gpu_\w+)\s*\(", text))


def version_key(name):
    m = re.search(r"ui_v(\d+)\.(\d+)\.(\d+)\.h$", name)
    return tuple(int(x) for x in m.groups()) if m else None


def main(argv):
    if len(argv) != 2:
        print(__doc__)
        return 2
    root = argv[1]
    files = []
    for name in sorted(os.listdir(root)):
        key = version_key(name)
        if key:
            files.append((key, name))
    if not files:
        print("no ui_v*.h in %s" % root)
        return 2
    files.sort()

    stats = {}
    print("%-10s %8s %6s %8s %8s %10s" % ("version", "bytes", "lines", "strict", "loose", "ui_gpu_*"))
    for key, name in files:
        path = os.path.join(root, name)
        text = read(path)
        stat = (os.path.getsize(path),
                len(text.splitlines()),
                len(protos_strict(text)),
                len(protos_loose(text)),
                len(gpu_symbols(text)))
        stats[key] = (name, text, stat)
        print("v%-9s %8d %6d %8d %8d %10d" % ("%d.%d.%d" % key, *stat))

    for (ka, _), (kb, _) in zip(files, files[1:]):
        (_, ta, sa) = stats[ka]
        (_, tb, sb) = stats[kb]
        pa, pb = protos_strict(ta), protos_strict(tb)
        ga, gb = gpu_symbols(ta), gpu_symbols(tb)
        print("\n--- v%d.%d.%d -> v%d.%d.%d" % (ka + kb))
        print("  identical bytes: %s" % ("yes" if sa[0] == sb[0] else "no"))
        print("  proto added   : %s" % (sorted(pb - pa) or "-"))
        print("  proto removed : %s" % (sorted(pa - pb) or "-"))
        print("  ui_gpu_ added : %s" % (sorted(gb - ga) or "-"))
        print("  ui_gpu_ removed: %s" % (sorted(ga - gb) or "-"))

    last_key, last_name = files[-1]
    text = stats[last_key][1]
    for needle in ("ui_gpu_set_theme", "ui_text_query_cleartype_params",
                   "blood_win_hwnd_for_host", "ui_win_title_to_wide"):
        lines = [i + 1 for i, ln in enumerate(text.splitlines()) if needle in ln]
        if lines:
            print("\nv%d.%d.%d  %s @ L%s" % (last_key + (needle, ",".join(map(str, lines)))))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
