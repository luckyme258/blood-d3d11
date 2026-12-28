# blood-lowcpu.ps1 -- run the Blood toolchain with a hard 50% CPU ceiling.
#
# Why: this host has 2 logical CPUs (1 core / 2 threads, AMD A4-5300). A bare
# `blood build` already eats one core, i.e. ~50% of the machine; anything that
# runs next to it (zig cc, a probe, video playback) pushes it to 100% and the
# box has already frozen once that way (2026-12-23). User rule 2026-12-28:
# builds must stay at or below 50% of total CPU.
#
# How: pin the toolchain process to logical CPU 0 only and drop it to
# BelowNormal. On a 2-thread host that is exactly 50%. On a wider host the same
# rule means "half the logical CPUs", so we compute it from ProcessorCount
# instead of hardcoding 1.
#
# Usage (same args as blood.exe):
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\blood-lowcpu.ps1 build gallery.main -o gallery.exe
#   ... -Wait        wait for exit and echo the exit code
#   ... -NoAffinity  skip the pin (diagnostics only; violates the rule)
#
# Output goes to build\p025\logs\ whenever the current directory is the
# migration workspace; otherwise the child inherits the console.

[CmdletBinding()]
param(
    [switch]$Wait,
    [switch]$NoAffinity,
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$BloodArgs
)

$ErrorActionPreference = 'Stop'

$BloodExe = '<toolchain>/b025\bin\blood.exe'
if (-not (Test-Path -LiteralPath $BloodExe)) {
    $BloodExe = '<toolchain>/b023\bin\blood.exe'
}
if (-not (Test-Path -LiteralPath $BloodExe)) {
    Write-Error "blood.exe not found (looked in <toolchain>/b025 and <toolchain>/b023)"
    exit 2
}

# Toolchain env: every fresh PowerShell needs these (see AGENTS.md 1.1).
$env:BLOOD_CC  = '<clang-shim>'
$env:BLOOD_CPU = 'x86-64'                          # never omit: -march=x86-64-v3 -> 0xc000001d
# Caches and the Blood store live outside every checkout, on a separate disk.
# Why: the per-checkout store plus the zig caches regrow at GB scale, and their
# defaults land in the user profile (Blood) and inside the checkout (zig).
# Nothing here depends on where the repos live.
$CacheRoot = '<cache-root>'
if (-not $env:BLOOD_CACHE_DIR)      { $env:BLOOD_CACHE_DIR      = Join-Path $CacheRoot 'blood-cache' }
if (-not $env:BLOOD_DB)             { $env:BLOOD_DB             = Join-Path $CacheRoot 'blood-db' }
if (-not $env:ZIG_LOCAL_CACHE_DIR)  { $env:ZIG_LOCAL_CACHE_DIR  = Join-Path $CacheRoot 'zig\local' }
if (-not $env:ZIG_GLOBAL_CACHE_DIR) { $env:ZIG_GLOBAL_CACHE_DIR = Join-Path $CacheRoot 'zig\global' }

# Blood creates its own cache dir, zig does not; make sure all four exist.
foreach ($dir in @($env:BLOOD_CACHE_DIR, $env:BLOOD_DB, $env:ZIG_LOCAL_CACHE_DIR, $env:ZIG_GLOBAL_CACHE_DIR)) {
    if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
}

# CPU ceiling: half the logical CPUs, minimum one.
$logical = [Environment]::ProcessorCount
$cores   = [Math]::Max(1, [int][Math]::Floor($logical / 2))
$mask    = [int]((1 -shl $cores) - 1)               # e.g. 1 core -> 1, 2 cores -> 3

Write-Host ("[blood-lowcpu] exe={0}" -f $BloodExe)
Write-Host ("[blood-lowcpu] cache={0} db={1}" -f $env:BLOOD_CACHE_DIR, $env:BLOOD_DB)
Write-Host ("[blood-lowcpu] logical={0} pinned={1} mask=0x{2:x} prio=BelowNormal args={3}" -f `
    $logical, $cores, $mask, ($BloodArgs -join ' '))

$p = Start-Process -FilePath $BloodExe -ArgumentList $BloodArgs -PassThru -NoNewWindow
if (-not $NoAffinity) {
    try {
        $p.ProcessorAffinity = [IntPtr]$mask
        $p.PriorityClass = [System.Diagnostics.ProcessPriorityClass]::BelowNormal
        Write-Host ("[blood-lowcpu] pid={0} affinity=0x{1:x} prio={2}" -f $p.Id, $p.ProcessorAffinity, $p.PriorityClass)
    } catch {
        Write-Warning ("affinity/priority apply failed: {0}" -f $_.Exception.Message)
    }
}

if ($Wait) {
    $p.WaitForExit()
    Write-Host ("[blood-lowcpu] exit={0} cpu={1}s" -f $p.ExitCode, [math]::Round($p.TotalProcessorTime.TotalSeconds, 1))
    exit $p.ExitCode
}

Write-Host ("[blood-lowcpu] started pid={0}; this call does not wait" -f $p.Id)
