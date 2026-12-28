# 34 · Publishing the public mirror and scrubbing it

Conclusion: the contents of the public repo `blood-d3d11` are generated from this repo by `tools/publish_public.py` — the allowlist decides "what may leave", the placeholder table decides "whether what leaves is this machine".
Both are constants in the script, not judgement calls made at publish time; a run must end with `exit 0` (no leftovers) before anything may be committed.

## 1. Why hand-sync is gone

Hand-sync fails in very concrete ways, and this repo has already been bitten: the SSH command in AGENTS §4 once had the real private-key path written into the prose (it only became a placeholder from `1e66dcf` on, and older commits still contain it).
A hand-written list also misses things — `git ls-files` defaults to `core.quotepath=true`, so Chinese file names come out octal-escaped, and an extension-based filter then **misses all 35 `docs/*.md` at once** (that is exactly why the first run staged only 67 files).
So the rule is fixed at two points: the path list comes only from `git ls-files -z`; scrubbing only goes through one ordered replacement table.

## 2. The allowlist (what may leave)

| Path | Handling |
| --- | --- |
| `src/**` (`.c` `.h`) | backend implementation and contract headers, verbatim after scrubbing |
| `tools/**` (`.c` `.h` `.py` `.ps1` `.md`) | the shim, shader generation, backend porting, CPU budget wrapper, this publisher |
| `verify/**` (`.c` `.h` `.py` `.ps1` `.md`) | criteria-probe sources, 48 of them |
| `docs/**/*.md` | `zh-CN/` the Chinese authoritative source + `en/` the English translation (each with an index), **except** the private-only chapters (see §7) |
| `docs/img/**/*.png` | 12 ClearType A/B crops that corroborate the body of `27`; copied verbatim, never re-encoded |
| `LICENSE` | verbatim |

**Not synced**: the root `README.md`, `AGENTS.md`, `.gitignore` — the public repo keeps its own outward-facing versions (`AGENTS.md` is this repo's internal working rules and should not leave); the `ref/` upstream snapshot (upstream has it; fetch it at the commit in `ref/NOTICE.md`); `build/`, any binary, commit-message drafts, session directories.

## 3. The scrub table (matched in order, specific before generic)

| Hit | Replaced with | Measured count (this run) |
| --- | --- | --- |
| this repo's absolute path `<repo>` literal | `<repo>` | 72 |
| `<toolchain>\b023` / `\b025` | `<toolchain>/b023` `/b025` | 14 / 5 |
| `<clang-shim>` / `<clang-shim-dir>` | same-named placeholders | 12 / 1 |
| `zig.exe` / `python.exe` / `adb.exe` / `ssh.exe` | `zig` / `python` / `adb` / `ssh` | 21 / 3 / — / — |
| `<upstream-checkout>` / `<work>` / `<tools>/ari2c` | same-named placeholders | 2 / 10 / 1 |
| private-key paths (`keys\*\*`) | `<ssh-key>` | 0 this run (already cleaned in earlier commits) |
| `10.x.y.x` / `192.168.x.x` (including ranges written with a literal `x`) | `<pc-ip>` / `<lan-ip>` | 1 |
| the machine name `<host>*` | `<host>` | 1 |
| catch-all: any remaining `<local-path> (including the doubled-backslash form inside C string literals) | `<local-path>` | 29 |

The catch-all is **mandatory**: probe sources write their default output prefix as `"<local-path>"`, and a rule that only replaced the "this repo's absolute path" literal missed them (first run `exit 3`, 19 leftovers).

## 4. The leftover gate

After copying, the publisher re-scans the staging tree and refuses to publish (`exit 3`) on any hit:

- any local path starting with `<local-path>
- GitHub token prefixes (`ghp_` and `github_pat_`; the regexes live in the publisher)
- private IPs (`10.*`), LAN IPs (`192.168.*`)

Two runs measured (the only difference being whether this document and the publisher itself were in the list): the first run `staged 113 files`, the rerun after this document and the publisher were committed `staged 114 files`, both ending `OK: no leftover local paths / ips / tokens`, `exit 0`.
Each class was also re-checked item by item (secondary account name, private-key file name, dedicated client name, Android device serial, phone model, local daemon name, account e-mail, key placeholders) — 0 hits for all. Those literal values are not written into the document; the rules live only in the publisher's `SCRUB` and gate regexes.

## 5. The publish steps

```
# 1) generate the staging tree (must exit 0)
python tools\publish_public.py --out <stage>

# 2) copy into the public repo's working tree (add/modify only; the public repo's own 4 root files are not deleted)
robocopy <stage> <repo-public> /E

# 3) commit and push in the public repo (set GIT_SSH_COMMAND first; real paths never enter the repo)
git -C <repo-public> add -A
git -C <repo-public> -c user.name=… -c user.email=… commit -F <msgfile>
git -C <repo-public> push origin main
```

## 5.1 Traps already hit (on the public side)

- The public repo's own `.gitignore` originally listed `tools/` (treating it as build output), so after the first commit `git add -A` blocked all 8 tool sources
  and the remote had only 110 files; it was fixed by ignoring only `build/`, `zig-*`, `out/` and binaries. **To verify a publish, compare
  `git ls-tree -r --name-only origin/main` against the staging tree — `git status` alone is not enough.**
- `git ls-tree` / `git status` escape Chinese names in their default output, so comparisons need `-z` + `core.quotepath=false` as well.

## 6. Known boundaries

- The public repo's history **never** receives this repo's history (the user explicitly rejected a wholesale public conversion), so the risk "an old commit still contains a key path" does not exist; cleaning this repo's history (`filter-repo`) is only needed if it ever really goes fully public.
- Images leave only as `docs/img/**/*.png`; no other binary is whitelisted. A new image directory means editing the script, not remembering a rule.
- Scrubbing is text-level only; images are copied byte for byte: if screenshots containing the desktop or a window are ever added, personal information must be cropped out before they enter the repo.

## 7. Private-only chapters (rule: never leave)

The allowlist works "by directory", so by construction it cannot stop "one particular document should not leave". Such chapters are removed separately by the publisher's `PRIVATE_ONLY` set, after the allowlist and before copying:

| Chapter | Reason |
| --- | --- |
| `docs/zh-CN/07-上游issue提交策略.md` | when to file an upstream issue, what wording to use, the gate and the draft skeleton are an internal communication line; public readers do not need it, and it should not set the tone on our behalf |
| `docs/en/07-upstream-issue-strategy.md` | the translation name of the previous entry — **decided not to translate**: private-only chapters produce no translation, and `docs/en/README.md` marks that row `private-only` rather than `pending`, so no later translation batch picks it up |

**Matched by exact file name, not by chapter-number prefix** — and that is deliberate. The number is only a stable cross-language key (`docs/README.md`: "the number prefix is a stable cross-language key"), not a reading order: `docs/zh-CN/README.md` opens with "a new reader enters from here and does not read in number order", and the §2.3 table is literally `10、12、06、07` out of order. Since the number is not reserved, chapter 07 can perfectly well be taken over by a new public document later; if we excluded by the `07-` prefix, that new document would be silently blocked and the report would not say which one. The report now prints each excluded file name (`private-only, not published: …`), so what the exact match matched is what is excluded.

This brings a side effect that must be solved together: each of the two indexes has one row pointing at 07, and removing the file turns that into a dangling reference. The fix is `PUBLIC_EDITS` in the publisher — rewrite that one row **in the staging tree only** into an "empty slot", leaving this repo's original untouched and unreserved:

```
docs/zh-CN/README.md  | 07 | `07-上游issue提交策略.md` | 要不要提 D3D11、怎么提、gate 与草稿骨架 |
                   →  | 07 | （空号，暂不发布） | 原篇属内部沟通口径，只在私有仓；07 号不占位，留给后续公开文档 |
docs/en/README.md     | 07 | `07-上游issue提交策略.md` | `07-upstream-issue-strategy.md` | pending |
                   →  | 07 | — | — | slot free: the original is private-only, 07 is kept for a later public chapter |
```

Three rules:

- Removing the file and rewriting the index must happen **as a pair**. Remove without rewriting and the public index points at a file that does not exist; rewrite without removing and the file still leaves. The publisher puts the number of index rewrites into the report (`index rewrites applied: N`) and prints a `WARNING` on stderr when an anchor is not found, because that means the index text changed again and the rewrite rule is stale.
- The public repo is copied "add/modify only, never delete" (`robocopy /E` without `/MIR`), so **the first time a chapter becomes private you must `git rm` it once on the public side**; afterwards every publish simply stops generating it, so it cannot come back.
- **When chapter 07 is taken over by a new public document**: the row in this repo's index changes to the new file name, the `PUBLIC_EDITS` anchor stops matching, and the publisher prints a `WARNING` telling you to delete that rewrite rule — that is a designed prompt, not a fault; once the rule is deleted, 07 publishes like any other chapter.

Measured this run: `staged 126 files` (1 fewer than the previous 127 — chapter 07), `private-only, not published: docs/zh-CN/07-上游issue提交策略.md`, `index rewrites applied: 2`, `exit 0`; after `git rm docs/zh-CN/07-上游issue提交策略.md` on the public side the index holds 130 files, matching the staging tree.
