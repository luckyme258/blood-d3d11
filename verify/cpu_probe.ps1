<#
  cpu_probe.ps1 - per-PID CPU accounting for one `blood build` run.

  Why per-PID: aggregating by process NAME overwrites the per-tick baseline when
  several processes share a name (blood spawns zig/clang children), which
  inflates the numbers (an early version reported 83.4 s CPU / 449% on 2 cores).

  Usage (PowerShell 5.1+):
    powershell -ExecutionPolicy Bypass -File verify\cpu_probe.ps1
    powershell -ExecutionPolicy Bypass -File verify\cpu_probe.ps1 -Target bench/ui

  Requires a prepared dev source tree at build/<blood-dev-tree> (see docs/28).
  Output: wall clock + per-process cpu_s / %1core / %machine. ASCII only.
#>
[CmdletBinding()]
param(
  [string]$Target = 'bench/ui',
  [string]$Tree   = 'build\anomalyco-blood-5c0f91d',
  [string]$Blood  = '<toolchain>/b023\bin\blood.exe',
  [int]$MaxSeconds = 600
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$root = Join-Path $repo $Tree
if (-not (Test-Path $root)) { throw "dev tree not found: $root" }
if (-not (Test-Path $Blood)) { throw "blood.exe not found: $Blood" }

$env:BLOOD_CC = '<clang-shim>'
$env:BLOOD_CPU = 'x86-64'
$env:ZIG_LOCAL_CACHE_DIR = Join-Path $repo '.zig-local'
$env:ZIG_GLOBAL_CACHE_DIR = Join-Path $repo '.zig-global'

$cores = [Environment]::ProcessorCount
$out = Join-Path $repo 'build\cpuprobe.out'
$err = Join-Path $repo 'build\cpuprobe.err'

$p = Start-Process -FilePath $Blood -ArgumentList 'build', $Target `
     -WorkingDirectory $root -NoNewWindow -PassThru `
     -RedirectStandardOutput $out -RedirectStandardError $err

$sw = [Diagnostics.Stopwatch]::StartNew()
$seen = @{}
while (-not $p.HasExited -and $sw.Elapsed.TotalSeconds -lt $MaxSeconds) {
  $procs = Get-Process -ErrorAction SilentlyContinue |
           Where-Object { $_.Name -match '^(blood|clang|zig|lld|lld-link|ld|cc1)' }
  foreach ($pr in $procs) {
    $k = "$($pr.Id)"
    $c = $pr.TotalProcessorTime.TotalSeconds
    if (-not $seen.ContainsKey($k)) { $seen[$k] = @{ name = $pr.Name; first = $c; last = $c } }
    else { $seen[$k].last = $c }
  }
  Start-Sleep -Milliseconds 200
}
$sw.Stop()
$wall = $sw.Elapsed.TotalSeconds

$byName = @{}
foreach ($v in $seen.Values) {
  $d = $v.last - $v.first
  if ($d -lt 0) { $d = 0 }
  if (-not $byName.ContainsKey($v.name)) { $byName[$v.name] = 0.0 }
  $byName[$v.name] += $d
}

"cores=$cores wall=$([math]::Round($wall,1))s procs=$($seen.Count) target=$Target"
"{0,-10} {1,10} {2,12} {3,10}" -f 'proc','cpu_s','%1core','%machine'
foreach ($e in ($byName.GetEnumerator() | Sort-Object Value -Descending)) {
  "{0,-10} {1,10:N1} {2,12:N0} {3,10:N0}" -f $e.Key, $e.Value, (100*$e.Value/$wall), (100*$e.Value/($wall*$cores))
}
"stdout tail:"; Get-Content $out -Encoding UTF8 -ErrorAction SilentlyContinue | Select-Object -Last 1
"stderr tail:"; Get-Content $err -Encoding UTF8 -ErrorAction SilentlyContinue | Select-Object -Last 2
