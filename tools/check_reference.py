#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Check a Blood tree against this backend's reference lock.

Why a script: "the renderer still matches the release I claim" has to be answerable
without trusting a document. This re-checks the two anchors, the two added files, the
reference header and the declaration drift in one pass, and exits non-zero if a hard
check fails.

Usage:
    python tools/check_reference.py --tree <local-path>
    python tools/check_reference.py --tree <pkg/ui> --lock verify/reference.lock
    python tools/check_reference.py --tree <pkg/ui> --json

Hard checks (exit 1 on failure):
    - package.blood selects win/d3d11_win.c and libs "d3d11"
    - the two added files exist, and match byte size + sha256

Soft reports (never fatal):
    - pkg/ui/win/ui_win.h vs the recorded reference hash
    - declaration drift between that header and src/win/ui_win.h
"""
import argparse
import hashlib
import json
import os
import re
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DECL = re.compile(r'\b([A-Za-z_][A-Za-z0-9_]*)\s*\(')
SKIP = {
    'if', 'for', 'while', 'switch', 'return', 'sizeof', 'defined', 'memcpy', 'memset',
    'assert', 'static', 'inline', 'void', 'bool', 'int', 'unsigned', 'const',
}


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def load_lock(path):
    with open(path, 'r', encoding='utf-8') as f:
        return json.load(f)


def declarations(header_path):
    """Names declared in a C header: an identifier immediately before '(' at line start-ish."""
    names = set()
    with open(header_path, 'r', encoding='utf-8', errors='replace') as f:
        for line in f:
            stripped = line.strip()
            if stripped.startswith('//') or stripped.startswith('*') or stripped.startswith('#'):
                continue
            m = DECL.search(stripped)
            if not m:
                continue
            name = m.group(1)
            if name in SKIP or name.isupper():
                continue
            names.add(name)
    return names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--tree', required=True, help='path to a Blood checkout\'s pkg/ui')
    ap.add_argument('--lock', default=os.path.join(REPO, 'verify', 'reference.lock'))
    ap.add_argument('--json', action='store_true')
    args = ap.parse_args()

    tree = os.path.abspath(args.tree)
    lock = load_lock(args.lock)
    results = []
    hard_fail = False

    def hard(name, ok, detail):
        nonlocal hard_fail
        results.append({'check': name, 'kind': 'hard', 'ok': bool(ok), 'detail': detail})
        if not ok:
            hard_fail = True

    def soft(name, ok, detail):
        results.append({'check': name, 'kind': 'soft', 'ok': bool(ok), 'detail': detail})

    # 1. anchors
    pkg = os.path.join(tree, 'package.blood')
    if not os.path.isfile(pkg):
        hard('package.blood', False, 'missing: %s' % pkg)
    else:
        with open(pkg, 'r', encoding='utf-8', errors='replace') as f:
            body = f.read()
        for a in lock['anchors']:
            want, old = a['to'], a['from']
            hard('anchor %s' % want, want in body, 'present' if want in body else 'absent')
            soft('anchor cleared %s' % old, old not in body,
                 'gone' if old not in body else 'still present')

    # 2. added files
    for entry in lock['added_files']:
        p = os.path.join(tree, entry['path'][len('pkg/ui/'):])
        if not os.path.isfile(p):
            hard('file %s' % os.path.basename(p), False, 'missing')
            continue
        size = os.path.getsize(p)
        digest = sha256_of(p)
        ok = size == entry['bytes'] and digest == entry['sha256']
        hard('file %s' % os.path.basename(p), ok,
             'size=%d sha=%s' % (size, 'match' if digest == entry['sha256'] else digest[:12]))

    # 3. reference header
    for entry in lock['reference_headers']:
        p = os.path.join(tree, entry['path'][len('pkg/ui/'):])
        if not os.path.isfile(p):
            soft('reference header', False, 'missing: %s' % entry['path'])
            continue
        digest = sha256_of(p)
        same = digest == entry['sha256']
        soft('reference header', same, 'unmodified' if same else 'differs: %s' % digest[:12])
        # 4. drift against the local trimmed copy
        local = os.path.join(REPO, lock['local_headers'][0]['path'])
        if os.path.isfile(local):
            up = declarations(p)
            ours = declarations(local)
            added = sorted(up - ours)
            removed = sorted(ours - up)
            soft('declaration drift', True,
                 'header=%d local=%d new=%d gone=%d %s' % (
                     len(up), len(ours), len(added), len(removed),
                     (('new: ' + ', '.join(added[:8])) if added else 'no new declarations')))

    if args.json:
        print(json.dumps({'tree': tree, 'upstream': lock['upstream'], 'results': results},
                         ensure_ascii=False, indent=2))
    else:
        print('reference: %s %s (%s)' % (lock['upstream']['repo'], lock['upstream']['tag'],
                                         lock['upstream']['commit'][:12]))
        print('tree:      %s' % tree)
        for r in results:
            mark = 'PASS' if r['ok'] else ('FAIL' if r['kind'] == 'hard' else 'warn')
            print('  %-4s %-28s %s' % (mark, r['check'], r['detail']))
        print('HARD: %s' % ('FAILED' if hard_fail else 'ok'))
    return 1 if hard_fail else 0


if __name__ == '__main__':
    sys.exit(main())
