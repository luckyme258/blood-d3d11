# verify/p20_atlasstat.ps1 -- UI_D3D11_ATLAS_STAT 显存账判据（docs/31）
#
# 只做两件事：给 env、跑 build\p20_atlasstat.exe、从 stderr 里抓 atlas-stat 行逐字段断言。
# 编译（改后端后必须先 Copy-Item src\win\d3d11_win.c build\p9_backend.c -Force）：
#   zig cc -target x86_64-windows-gnu -O2 -I <tree>\pkg\ui -I <tree>\pkg\ui\win -I src
#     -o build\p20_atlasstat.exe verify\p20_atlasstat.c build\p9_backend.c build\text_win_ct.o
#     -ld3d11 -ldxgi -ldwrite -lgdi32 -luser32 -lole32 -luuid
#
# 用法： powershell -NoProfile -ExecutionPolicy Bypass -File verify\p20_atlasstat.ps1
# 判据（每条能单独失败）：
#   A1 CT 开 + STAT=1 + 2 帧 -> 两行都 dim=2048 r8=4194304 rgba_tex=1 rgba=16777216
#                                target=307200 total=21278720
#   A2 CT 关 + STAT=1 + 2 帧 -> rgba_tex=0 rgba=0 total=4501504（惰性 RGBA 图集不该建）
#   A3 不设 STAT            -> 0 行（默认零开销）
#   A4 STAT=2 + 4 帧        -> 恰好 frame=2 / frame=4 两行，frame=1/3 静默
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$exe  = Join-Path $root 'build\p20_atlasstat.exe'
if (-not (Test-Path -LiteralPath $exe)) { Write-Host "FAIL exe missing: $exe"; exit 1 }

function Run-Case([string]$tag, [string]$ct, [string]$stat, [int]$frames) {
    if ($ct -eq '') { Remove-Item Env:\BLOOD_UI_CLEARTYPE -ErrorAction SilentlyContinue }
    else { $env:BLOOD_UI_CLEARTYPE = $ct }
    if ($stat -eq '') { Remove-Item Env:\UI_D3D11_ATLAS_STAT -ErrorAction SilentlyContinue }
    else { $env:UI_D3D11_ATLAS_STAT = $stat }
    $err = Join-Path $root "build\p20_$tag.err"
    $out = Join-Path $root "build\p20_$tag.out"
    $p = Start-Process -FilePath $exe -ArgumentList @((Join-Path $root "build\p20_$tag"), "$frames") -NoNewWindow -Wait -PassThru -RedirectStandardError $err -RedirectStandardOutput $out
    $lines = @()
    if (Test-Path -LiteralPath $err) { $lines = @(Get-Content -LiteralPath $err | Where-Object { $_ -like '*atlas-stat*' }) }
    return @{ code = $p.ExitCode; lines = $lines }
}

function Has-All([string]$line, [string[]]$needles) {
    foreach ($n in $needles) { if ($line -notlike "*$n*") { return $false } }
    return $true
}

$A1 = Run-Case 'a1' '1' '1' 2
$A2 = Run-Case 'a2' '0' '1' 2
$A3 = Run-Case 'a3' '1' ''  2
$A4 = Run-Case 'a4' '1' '2' 4

$ok = $true
function Chk([string]$name, [bool]$cond, [string]$detail) {
    if ($cond) { Write-Host ("CHECK {0,-46} =PASS  {1}" -f $name, $detail) }
    else { Write-Host ("CHECK {0,-46} =FAIL  {1}" -f $name, $detail); $script:ok = $false }
}

# A1
$a1need = @('dim=2048', 'r8=4194304', 'rgba_tex=1', 'rgba=16777216', 'target=307200', 'total=21278720')
$p1 = ($A1.code -eq 0) -and ($A1.lines.Count -eq 2) -and
      (Has-All $A1.lines[0] $a1need) -and (Has-All $A1.lines[1] $a1need) -and
      ($A1.lines[0] -like '*frame=1*') -and ($A1.lines[1] -like '*frame=2*')
Chk 'A1 CT 开：R8+RGBA 伴随图集+target 都入账' $p1 "lines=$($A1.lines.Count) exit=$($A1.code)"

# A2
$p2 = ($A2.code -eq 0) -and ($A2.lines.Count -eq 2) -and
      (Has-All $A2.lines[0] @('dim=2048', 'rgba_tex=0', 'rgba=0', 'target=307200', 'total=4501504')) -and
      (Has-All $A2.lines[1] @('rgba_tex=0', 'total=4501504'))
Chk 'A2 CT 关：RGBA 图集不建、total 少 16 MB' $p2 "lines=$($A2.lines.Count) exit=$($A2.code)"

# A3
$p3 = ($A3.code -eq 0) -and ($A3.lines.Count -eq 0)
Chk 'A3 未设 STAT：一行都不打（默认零开销）' $p3 "lines=$($A3.lines.Count) exit=$($A3.code)"

# A4
$p4 = ($A4.code -eq 0) -and ($A4.lines.Count -eq 2) -and
      ($A4.lines[0] -like '*frame=2*') -and ($A4.lines[1] -like '*frame=4*')
Chk 'A4 STAT=2：只打 frame=2/4（第 1/3 帧静默）' $p4 "lines=$($A4.lines.Count) exit=$($A4.code)"

Remove-Item Env:\BLOOD_UI_CLEARTYPE -ErrorAction SilentlyContinue
Remove-Item Env:\UI_D3D11_ATLAS_STAT -ErrorAction SilentlyContinue

Write-Host ("P20=" + $(if ($ok) { 'OK' } else { 'FAIL' }))
exit $(if ($ok) { 0 } else { 2 })