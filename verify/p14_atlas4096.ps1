# verify/p14_atlas4096.ps1 -- 图集 2048 vs 4096 实测（探针副本，不改上游源码、不改本仓后端）
#
# 做什么：把上游 pkg/ui/win/{text_win.c,ui_win.h} 复制到 build\p14* 镜像目录，只改两个常量
#   UI_ATLAS_DIM  2048u -> 4096u
#   GLYPH_BITS      14u -> 15u   （GLYPH_CAP 16384 -> 32768）
# 然后原样编 verify/atlas_cap.c，跑同一套语料矩阵，对比真实 high_water 行数与丢字。
# 另编一份「4096 + 14bit」做归因：区分「图集不够」还是「字形表不够」。
#
# 用法：pwsh -File verify\p14_atlas4096.ps1            （全矩阵）
#       pwsh -File verify\p14_atlas4096.ps1 -Lite      （只 1500x6 / 3000x4 / 7000x3）
# 前置：build\anomalyco-blood-5c0f91d 为 Blood dev 测试树（docs/27 §8）
param([switch]$Lite)
$ErrorActionPreference = 'Stop'

$Repo = Split-Path -Parent $PSScriptRoot
$Tree = Join-Path $Repo 'build\anomalyco-blood-5c0f91d'
$Ui   = Join-Path $Tree 'pkg\ui'
if (-not (Test-Path $Ui)) { throw "dev 树不存在：$Ui（先按 docs/27 §8 搭）" }

$env:BLOOD_CC = '<clang-shim>'
$env:BLOOD_CPU = 'x86-64'
$env:ZIG_LOCAL_CACHE_DIR = Join-Path $Repo '.zig-local'
$env:ZIG_GLOBAL_CACHE_DIR = Join-Path $Repo '.zig-global'
$zig = 'zig'
$utf8 = New-Object System.Text.UTF8Encoding($false)

function New-Mirror([string]$dst, [string]$dimLine, [string]$bitsLine) {
    New-Item -ItemType Directory -Force -Path (Join-Path $dst 'win') | Out-Null
    Copy-Item (Join-Path $Ui '*.h') $dst -Force
    Copy-Item (Join-Path $Ui 'win\*') (Join-Path $dst 'win') -Force
    $h = Join-Path $dst 'win\ui_win.h'
    $t = Get-Content $h -Raw -Encoding UTF8
    $t2 = $t -replace '#define UI_ATLAS_DIM         2048u', $dimLine
    if ($t2 -eq $t -and -not ($t -match [regex]::Escape($dimLine))) { throw "ui_win.h 未命中 UI_ATLAS_DIM：$h" }
    [System.IO.File]::WriteAllText($h, $t2, $utf8)
    $c = Join-Path $dst 'win\text_win.c'
    $t = Get-Content $c -Raw -Encoding UTF8
    $t2 = $t -replace '#define GLYPH_BITS            14u', $bitsLine
    if ($t2 -eq $t -and -not ($t -match [regex]::Escape($bitsLine))) { throw "text_win.c 未命中 GLYPH_BITS：$c" }
    [System.IO.File]::WriteAllText($c, $t2, $utf8)
    return $dst
}

# 镜像目录优先，缺的 mac/* 等头文件回落到原 dev 树
function IncArgs([string]$dst) {
    return @('-I', $dst, '-I', (Join-Path $dst 'win'),
             '-I', (Join-Path $Tree 'pkg'), '-I', $Ui, '-I', (Join-Path $Ui 'win'))
}

function Build-Variant([string]$tag, [string]$mirror) {
    $inc = IncArgs $mirror
    $obj = Join-Path $Repo "build\p14\${tag}.o"
    $exe = Join-Path $Repo "build\p14\atlas_cap_$tag.exe"
    & $zig cc -target x86_64-windows-gnu -O2 -c @inc -o $obj (Join-Path $mirror 'win\text_win.c')
    if ($LASTEXITCODE -ne 0) { throw "compile $tag failed" }
    & $zig cc -target x86_64-windows-gnu -O2 @inc -o $exe (Join-Path $Repo 'verify\atlas_cap.c') $obj `
        -ldwrite -lgdi32 -luser32 -lole32 -luuid
    if ($LASTEXITCODE -ne 0) { throw "link $tag failed" }
    return $exe
}

Write-Host '[1/4] 准备镜像副本 ...'
$m4096   = New-Mirror (Join-Path $Repo 'build\p14\pkg\ui')   '#define UI_ATLAS_DIM         4096u' '#define GLYPH_BITS            15u'
$m4096_14 = New-Mirror (Join-Path $Repo 'build\p14b\pkg\ui') '#define UI_ATLAS_DIM         4096u' '#define GLYPH_BITS            14u'

Write-Host '[2/4] 编 2048 基线（上游原样）...'
$inc2048 = @('-I', (Join-Path $Tree 'pkg'), '-I', $Ui, '-I', (Join-Path $Ui 'win'))
$obj = Join-Path $Repo 'build\p14\text_win_2048.o'
& $zig cc -target x86_64-windows-gnu -O2 -c @inc2048 -o $obj (Join-Path $Ui 'win\text_win.c')
if ($LASTEXITCODE -ne 0) { throw 'compile 2048 failed' }
$exe2048 = Join-Path $Repo 'build\p14\atlas_cap_2048.exe'
& $zig cc -target x86_64-windows-gnu -O2 @inc2048 -o $exe2048 (Join-Path $Repo 'verify\atlas_cap.c') $obj `
    -ldwrite -lgdi32 -luser32 -lole32 -luuid
if ($LASTEXITCODE -ne 0) { throw 'link 2048 failed' }

Write-Host '[3/4] 编 4096+15bit 与 4096+14bit ...'
$exe4096 = Build-Variant '4096_15' $m4096
$exe4096_14 = Build-Variant '4096_14' $m4096_14

$scen = @(
    @{ c = 'cjk';   n = 1500; s = '12,13,14,16,20,24' },
    @{ c = 'cjk';   n = 3000; s = '13,16,20,32' },
    @{ c = 'cjk';   n = 7000; s = '13,16,20' },
    @{ c = 'cjk';   n = 3000; s = '16' },
    @{ c = 'mixed'; n = 3000; s = '14,16,20' }
)
if ($Lite) { $scen = @($scen[0], $scen[1], $scen[2]) }

Write-Host '[4/4] 跑矩阵 ...'
foreach ($e in @($exe2048, $exe4096, $exe4096_14)) {
    Write-Host ("===== " + (Split-Path -Leaf $e) + " =====")
    foreach ($s in $scen) {
        $env:AC_CORPUS = $s.c; $env:AC_COUNT = "$($s.n)"; $env:AC_SIZES = $s.s
        Write-Host ("--- corpus={0} count={1} sizes={2}" -f $s.c, $s.n, $s.s)
        & $e | Where-Object { $_ -match '^(corpus|size)=' } | ForEach-Object { Write-Host $_ }
    }
}
Write-Host 'done'
