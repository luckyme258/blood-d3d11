#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Publish the private backend repo to the public mirror, with a strict allowlist and scrubbing.

Why a script: the public mirror has to be reproducible. "Sync by hand" is how private
paths leak. Run it, read the report, then copy the staging tree into the public clone.

Allowlist (nothing else leaves the private repo):
    src/**, tools/**, verify/** (source only: .c .h .py .ps1 .md), docs/**/*.md,
    LICENSE, THIRD-PARTY-NOTICES.md

docs/ is split by language (zh-CN/ authoritative, en/ translation), both ship.
Not synced on purpose: root README.md / AGENTS.md / .gitignore — the public repo owns its own
outward-facing versions of those two, and the private copies are internal working rules.
Never published: ref/ (upstream MIT snapshot, fetch it from upstream instead),
build/, any binary (.exe/.pdb/.o/.obj/.bgra/.png), commit-message drafts, sessions.
Also never published: PRIVATE_ONLY documents — internal strategy that is ours to hold and
nobody else's to read (currently docs/zh-CN/07-*, the upstream-issue submission strategy).
They are matched by exact file name, not by chapter number, so a future chapter may take
07 again and ship normally. Their rows in the two doc indexes are rewritten to an empty
slot so the public index never points at a file that is not there (see PUBLIC_EDITS).

Scrub: absolute local paths, key paths, machine-specific tool locations are replaced by
stable placeholders, so the public tree builds from any checkout.

Usage:
    python tools/publish_public.py --out <local-path>
    python tools/publish_public.py --out <dir> --quiet      # only the summary

Note: PRIVATE_ONLY documents are never translated either — the en index marks
chapter 07 as private-only rather than pending, so no future batch picks it up.

Exit codes: 0 ok, 2 nothing matched (allowlist bug), 3 leftover suspicious pattern.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

ALLOW_EXACT = {"LICENSE", "THIRD-PARTY-NOTICES.md"}
ALLOW_DIRS = {
    "src": (".c", ".h"),
    "tools": (".c", ".h", ".py", ".ps1", ".md"),
    "verify": (".c", ".h", ".py", ".ps1", ".md", ".lock"),
    "docs": (".md",),
}

# Documents that stay in the private repo: internal communication lines that are ours to
# hold. Matched by exact file name, NOT by chapter number: the number is a stable cross-language
# key and is not reserved (docs/zh-CN/README.md: "新读者从这里进去，不用顺着编号读"), so a
# future document may take 07 again and must ship normally.
PRIVATE_ONLY = {
    "docs/zh-CN/07-上游issue提交策略.md",   # upstream-issue submission strategy
    "docs/en/07-upstream-issue-strategy.md",  # its translation, if ever written
    "docs/zh-CN/37-对外沟通记录.md",  # outbound communication ledger
    "docs/en/37-outbound-communication-log.md",  # its translation, if ever written
}

# After scrubbing, the two doc indexes still list the private chapter. Rewrite that row so a
# public reader sees a reserved slot instead of a link to a file that is not there.
PUBLIC_EDITS = {
    # A local cache layout is ours, not the reader's: publish the script with the
    # root turned back into a placeholder, the same way other machine paths are.
    "tools/blood-lowcpu.ps1": [
        (
            "# Caches and the Blood store live on E:, outside every checkout. Why: D: is the\n"
            "# small disk, and Blood's per-checkout store plus the zig caches regrow at GB\n"
            "# scale; the default locations are the C: user profile (Blood) and the checkout\n"
            "# itself (zig). Nothing here depends on where the repos live.\n"
            "$CacheRoot = 'E:\\codes\\_caches'",
            "# Caches and the Blood store live outside every checkout, on a separate disk.\n"
            "# Why: the per-checkout store plus the zig caches regrow at GB scale, and their\n"
            "# defaults land in the user profile (Blood) and inside the checkout (zig).\n"
            "# Nothing here depends on where the repos live.\n"
            "$CacheRoot = '<cache-root>'",
        ),
    ],
    "docs/zh-CN/README.md": [
        (
            "| 07 | `07-上游issue提交策略.md` | 要不要提 D3D11、怎么提、gate 与草稿骨架 |",
            "| 07 | （空号，暂不发布） | 原篇属内部沟通口径，只在私有仓；07 号不占位，留给后续公开文档 |",
        ),
        (
            '| 37 | `37-对外沟通记录.md` | 对外发言台账：先立人物表（仓主/提案人/评论者/我们/第三方仓）再落笔；逐条记谁在什么时间说了什么、我们怎么应；含 #8917 的数量错与人物错两次自纠 |',
            '| 37 | （空号，暂不发布） | 原篇是内部沟通台账，只在私有仓；37 号不占位，留给后续公开文档 |',
        ),
    ],
    "docs/en/README.md": [
        (
            "| 07 | `07-上游issue提交策略.md` | — | private-only |",
            "| 07 | — | — | slot free: the original is private-only, 07 is kept for a later public chapter |",
        ),
        (
            '| 37 | `37-对外沟通记录.md` | — | private-only |',
            '| 37 | — | — | slot free: the original is private-only, 37 is kept for a later public chapter |',
        ),
    ],
}

# Ordered: longest / most specific first, so a generic rule never eats a specific one.
SCRUB = [
    (r"<local-path>", "<repo>"),    (r"<local-path>", "<repo-public>"),
    (r"<local-path>", "<hero-checkout>"),
    (r"<local-path>", "<upstream-checkout>"),
    (r"<local-path>", "<tools>/ari2c"),
    (r"<local-path>", "<toolchain>/b025"),
    (r"<local-path>", "<toolchain>/b023"),
    (r"<local-path>", "<clang-shim>"),
    (r"<local-path>", "<clang-shim-dir>"),
    (r"<local-path>", "zig"),
    (r"<local-path>", "python"),
    (r"<local-path>", "adb"),
    (r"<local-path>", "ssh"),
    (r"<local-path>", "<work>"),
    # Network + host identity: the jump box address, any private/lan address (including
    # a "10.x.y.x" written with a literal x), and the local machine name.
    (r"\b10\.\d{1,3}\.\d{1,3}\.(?:x|\d{1,3})\b", "<pc-ip>"),
    (r"192\.168\.\d{1,3}\.(?:x|\d{1,3})", "<lan-ip>"),
    (r"<host>\w*", "<host>"),
    (r"D:[/\\]keys[/\\][\w./\\-]+", "<ssh-key>"),
    (r"<local-path>", "<ssh-key-dir>"),
    # Catch-all last: any remaining local absolute path (incl. C string literals with
    # doubled backslashes) becomes one stable placeholder.
    (r"D:(?:\\\\|\\|/)+[^\s\"'<>)|]+", "<local-path>"),
]

# Anything still looking like a local absolute path or a secret after SCRUB is a hard stop.
LEFTOVER = [
    (r"<local-path>", "local-path"),
    (r"(ghp_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,})", "github-token"),
    (r"\b10\.\d{1,3}\.\d{1,3}\.\d{1,3}\b", "private-ip"),
    (r"192\.168\.\d{1,3}\.\d{1,3}", "lan-ip"),
]


def tracked():
    # -z + quotepath=false: git otherwise octal-escapes non-ASCII (Chinese) file names,
    # which silently drops them from the allowlist.
    out = subprocess.run(
        ["git", "-C", REPO, "-c", "core.quotepath=false", "ls-files", "-z"],
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    if out.returncode != 0:
        sys.exit(f"git ls-files failed: {out.stderr.strip()}")
    return [l for l in out.stdout.split("\x00") if l]


def wanted(path):
    if path in ALLOW_EXACT:
        return True
    if path in PRIVATE_ONLY:
        return False
    parts = path.split("/")
    if len(parts) < 2:
        return False
    top = parts[0]
    # Evidence crops (rendered text A/B samples) referenced by docs; no capture of a
    # desktop, no personal data, so they ship with the docs that cite them.
    if top == "docs" and path.startswith("docs/img/") and path.lower().endswith(".png"):
        return True
    if top not in ALLOW_DIRS:
        return False
    return os.path.splitext(path)[1].lower() in ALLOW_DIRS[top]


def scrub(text):
    hits = {}
    for rx, repl in SCRUB:
        text, n = re.subn(rx, repl, text, flags=re.IGNORECASE if "keys" in rx else 0)
        if n:
            hits[rx] = n
    return text, hits


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    files = [f for f in tracked() if wanted(f)]
    private_hits = sorted(f for f in tracked() if f in PRIVATE_ONLY)
    if not files:
        sys.exit(2)

    if os.path.isdir(args.out):
        shutil.rmtree(args.out)
    os.makedirs(args.out)

    total_scrub = {}
    written = []
    copied_binary = []
    skipped_binary = []
    edit_hits = 0
    edit_missed = []
    for f in files:
        src = os.path.join(REPO, f.replace("/", os.sep))
        if not os.path.exists(src):
            continue
        raw = open(src, "rb").read()
        dst = os.path.join(args.out, f.replace("/", os.sep))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        if b"\x00" in raw[:4096]:
            # Binary evidence (docs/img crops). Copy verbatim - never decode and re-encode.
            if f.startswith("docs/img/") and f.lower().endswith(".png"):
                open(dst, "wb").write(raw)
                written.append(f)
                copied_binary.append(f)
            else:
                skipped_binary.append(f)
            continue
        text = raw.decode("utf-8", errors="replace")
        text, hits = scrub(text)
        for old, new in PUBLIC_EDITS.get(f, ()):
            if old in text:
                text = text.replace(old, new, 1)
                edit_hits += 1
            else:
                edit_missed.append(f)
        for k, v in hits.items():
            total_scrub[k] = total_scrub.get(k, 0) + v
        open(dst, "w", encoding="utf-8", newline="\n").write(text)
        written.append(f)

    leftovers = []
    for f in written:
        if f in copied_binary:
            continue
        p = os.path.join(args.out, f.replace("/", os.sep))
        t = open(p, encoding="utf-8").read()
        for rx, tag in LEFTOVER:
            for m in re.finditer(rx, t):
                leftovers.append((f, tag, m.group(0)))

    if not args.quiet:
        print(f"staged {len(written)} files into {args.out}")
        if copied_binary:
            print(f"copied verbatim (images): {len(copied_binary)}")
        if skipped_binary:
            print(f"skipped binary: {', '.join(skipped_binary)}")
        print("scrub hits:")
        for rx, n in sorted(total_scrub.items(), key=lambda x: -x[1]):
            print(f"  {n:4d}  {rx}")
        if private_hits:
            print(f"private-only, not published: {', '.join(private_hits)}")
        print(f"index rewrites applied: {edit_hits}")

    if edit_missed:
        print(
            "WARNING: index rewrite anchor not found (public index may point at a "
            f"private chapter): {', '.join(sorted(set(edit_missed)))}",
            file=sys.stderr,
        )

    if leftovers:
        print("LEFTOVERS (do not publish until fixed):", file=sys.stderr)
        for f, tag, s in leftovers[:40]:
            print(f"  {tag:12s} {f}: {s}", file=sys.stderr)
        sys.exit(3)

    print(f"OK: no leftover local paths / ips / tokens in {len(written)} files")
    return 0


if __name__ == "__main__":
    sys.exit(main())
