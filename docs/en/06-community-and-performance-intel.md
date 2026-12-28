# 06 - Blood community feedback and performance intel

> Collected 2026-12-25 02:00 (Beijing time). The upstream is in a fast-moving pre-alpha phase, so the numbers below carry the collection date; quote the date along with them.
> This document records **external intel only** and does not repeat our own measurements (performance is in document 05).

---

## 0. One-sentence conclusion

The community's verdict on Blood is: **the editing experience (`blood check`) is genuinely surprisingly fast, program runtime performance has real advantages in specific scenarios, but compilation (`blood build`) is an order of magnitude slower than Rust, the ecosystem is nearly zero, the degree of AI generation is questioned, and pre-alpha is explicitly not production-ready.**

Our verdict for this project (fork + hand-written D3D11 backend): **it is an upstream worth following, not a toolchain worth migrating to.**

---

## 1. Popularity and activity

| Metric | Value | Collection date |
| --- | --- | --- |
| Hacker News first post | 582 points, 300 comments | posted 12-22 |
| GitHub Star | 5.4k | 12-23 |
| GitHub Star | 6.7k | 12-24 |
| GitHub Star | 7.9k (reviews say "within two days") | 12-24 |
| Fork | 135 ~ 200 | 12-23 / 12-24 |
| Open issues | 1,181 | 12-23 |
| Open issues | 1,405 | 12-24 17:34 UTC (measured by this project) |
| Open PR | 279 | 12-24 17:34 UTC (measured) |

**Judgement**: the attention is real, but 1,400+ open issues on a repo barely two weeks old means an extremely high bug density. The number is not a virtue.

> Open question: a Korean report claims "about 35,000 commits currently", two orders of magnitude away from another outlet's "887 commits", probably a different counting convention (including agent branches?). **This project accepts neither and has not verified either.**

---

## 2. Runtime performance (is the program fast once it runs)

### 2.1 Officially published numbers

| Scenario | Blood | Comparison | Ratio |
| --- | --- | --- | --- |
| Regex search over 50MB of logs | 36.3 ms | ripgrep 86.2 ms | 2.37x |
| 15MB JSON filtering | — | jq | 15x |
| 15MB JSON filtering | — | simdjson | 1.42x |
| Compression | — | libdeflate | 1.38x speed, 1.1% smaller files |
| wasm artifact (after gzip) | — | the Rust equivalent | 25% ~ 27% smaller |

### 2.2 Independent retest (Sulat, Linux 6.6 source tree)

| Scenario | bgrep vs ripgrep 16 |
| --- | --- |
| Ordinary search | about 10% faster (users would not notice) |
| File-name listing `-l` | 1.18x |
| Counting `-c` | 2.26x |
| Three-way alternation | 1.08x |
| `struct [a-z_]+ \{` | a tie |
| Case-insensitive | 1.16x |
| Whole-word matching | 1.10x |
| Listing files `--files` | **3.99x** |
| PCRE backreference | **26.9x** |
| PCRE lookbehind | **8.25x** |
| 40 gzip files with `-z` | 1.90x |
| `\w{5}` | 1.62x |
| `-c '[a-z]{10,100}'` | **7% slower (the only loss)** |

**Judgement**: **every large ratio comes from scenarios where ripgrep hands the work to PCRE2** (backreferences, lookbehind). Ordinary search is only a tenth faster, in the "you will not feel it slow" range. The official 2.37x used a cherry-picked regex.

---

## 3. Compilation experience (check ≠ build) ★ the key divergence

This is the core of the community dispute, and the single thing worth watching most when judging upstream engineering maturity.

| Stage | Number | Measured by |
| --- | --- | --- |
| `blood check` after a one-line edit (3.6M-line codebase) | **about 0.2 s** | official README |
| `blood build` after editing a leaf function body | **12.8x slower than Rust (9.5 s)** | an HN commenter's own measurement |

Both can be true — **the check loop is fast, the build loop is not, and check is what Blood sells**.

Sulat's summary in their own words: *"By Anomaly's own numbers, Blood checks a big project faster than Rust and takes longer to build it."*

**What it means for this project**:
- we write no Blood business code, we only consume its `pkg/ui`. The real compilation burden = the blood compiler itself + our single C backend file.
- the "is compilation fast" we care about is really **the time `zig cc` takes on `d3d11_win.c` (about 4.8 s)**, unrelated to Blood's slow build.
- but conversely: as soon as we need to change upstream package layout or rebuild the blood binary itself, that 12.8x magnitude has to go into the budget.

---

## 4. Real pitfalls of the language and toolchain

From the `flaviocopes.com` deep review plus the official security page/README:

1. **No `import` statement** — outside `@prelude` everything is a full path, e.g. `std.sys.Fs`.
2. **Closures are second-class citizens** and cannot declare their own failures.
3. **The ownership checker has known gaps** and still accepts some unsafe programs. Memory safety is a work in progress, not a finished product.
4. **Renaming re-runs the tests** (Unison does not, because names do not enter the fingerprint).
5. **The `.blood` test cache directory is not shareable** — change directory or machine and everything re-runs; the security page explicitly requires deleting any `.blood` that arrived with untrusted code.
6. **crypto / TLS has had no independent audit** (`std.crypto`, BLAKE3, `pkg/tls` and so on). The official advice is to terminate TLS in front with Caddy/nginx/HAProxy/Cloudflare.
7. **External PRs are not accepted**, issues only.
8. **Windows is experimental for all of 0.x**; Intel macOS can only cross-compile; musl is unsupported; Linux needs glibc 2.27+.
9. **Zero backward compatibility across 0.x**: `AGENTS.md` explicitly forbids `@deprecated`, compatibility layers and legacy wrappers, and requires deleting old paths outright.
10. **The UI kit needs Vulkan or a full graphics stack by default** (D3D12 on the Windows side) — this single point decides this project's technical route.

---

## 5. Positioning comparison: Blood / Rust / Zig

Blood has never used Zig as a reference point; what it means to replace is **Rust** (English-language discussion keeps returning to "Rust compiles slowly and eats disk"). So "is Blood better than Zig" is not a valid question; the dimensions can only be laid side by side:

| Dimension | Blood | Rust | Zig |
| --- | --- | --- | --- |
| Version / maturity | 0.0.22, pre-alpha, zero compatibility | stable | years of iteration, syntax settling |
| Memory model | compile-time ownership inference, no lifetime, no GC | ownership + explicit lifetime | manual + allocator, no hidden control flow |
| `check` speed | extremely fast (0.2 s / 3.6M lines) | slow | no equivalent mechanism |
| `build` speed | slow (community measured 12.8x Rust) | the baseline | on the slow side but controllable |
| Ecosystem | nearly zero, stdlib lives in the compiler repo | huge | has an ecosystem, `zig cc` works as a C toolchain |
| Existing stock in this project | 0 | 0 | zfly / douyinLite / watchTV are all Zig |
| Graphics stack | Vulkan / D3D12 | — | our hand-written D3D11 already runs |

**Conclusion: Blood cannot replace Zig today.** Migration cost = rewriting everything, in exchange for a toolchain that compiles more slowly, has zero ecosystem and whose API changes daily.

---

## 6. Direct conclusions for this project (D3D11 backend)

1. **Our route is the only viable one**. The upstream UI kit defaults to Vulkan/D3D12, Windows is marked experimental, and nobody in the community is paving the way for old D3D11 cards. Forks + a hand-written `win/d3d11_win.c` is not over-engineering, it is forced.
2. **Upstream responsiveness really is fast**. Issue #3129 (`blood.exe v0.0.21` hitting `0xc000001d` on Ivy Bridge) → PR #3519 filed and merged the same day, about 3 hours 21 minutes end to end.
3. **Upstream has added a hard gate**. `tools/check-release-tarball.sh` now rejects Windows compiler packages containing AVX/VEX, BMI1/BMI2, `lzcnt`, `movbe` or `popcnt`. Run it against the v0.0.21 zip and `blood.exe` hits 781,133 times and `bdev.exe` 73,021 times, so it is rejected outright. **The next Windows release cannot ship a broken package.**
4. **Do not expect the community to hand you answers**. The core users of this language are people who "let agents write code", not people "squeezing a graphics backend out of old hardware". Every D3D11 conclusion has to be proven by us.

---

## 7. Re-check method (use this next time)

```
# latest release tag
curl -sS -o $null -w "%{http_code} -> %{redirect_url}`n" https://github.com/anomalyco/blood/releases/latest

# version list and times
curl -sSL https://github.com/anomalyco/blood/releases.atom | Select-String "<title>|<updated>"

# the default branch is dev (not main)
curl -sSL https://github.com/anomalyco/blood/commits.atom | Select-String "<title>|<updated>"
```

Notes:
- **Do not use the GitHub API** (it rate-limited us with 403).
- Direct access to `raw.githubusercontent.com` often times out; prefix with `https://gh-proxy.com/`.
- The default branch is **`dev`**; `main` is not the trunk.

---

## 8. Sources

| Source | Link | Published |
| --- | --- | --- |
| DEV Community deep dive | https://dev.to/dishant0406/blood-ships-a-language-with-a-skill-file-for-coding-agents-n9o | 12-24 |
| Sulat: Kit Langton interview, seven points + Unison comparison | https://news.sulat.com/2026/12/24/kit-langton-blood-interview/ | 12-24 |
| Sulat: independent bgrep retest (Linux kernel tree) | https://news.sulat.com/2026/12/11/blood-language/ | 12-11 |
| Flavio Copes deep review | https://flaviocopes.com/blood/ | 12-24 |
| OSCHINA (Chinese report) | https://www.oschina.net/news/504503/blood-lang | 12-23 |
| GIGAZINE (Japanese report) | https://gigazine.net/gsc_news/en/20261224-blood-language/ | 12-24 |
| GeekNews (Korean commentary) | https://news.hada.io/topic?id=39011 | 12-15 |
| decodigo (Spanish, launch-period record) | https://decodigo.com/2026/12/blood-lenguaje-anomaly-cero-unsafe.html | 12-15 |

> Note: every third-party number in this document is a retelling and was not reproduced on this machine. Blood's own run performance is irrelevant to our D3D11 backend and serves only as an upstream-maturity reference. This project's own performance numbers are in document 05.
