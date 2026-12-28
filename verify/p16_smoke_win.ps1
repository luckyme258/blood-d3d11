# p16_smoke_win.ps1 - smoke.exe 上屏判据（P16）
#
# 背景：上游 pkg/ui/examples/smoke.blood 的 main() 不解析 argv（文件头注释里的
#   --frames / --headless-render 未实现），run() 的主循环 `while open` 只在
#   关窗或 Esc 时结束。故自动化里"跑 smoke 超时"不是挂死，是没人按键。
#
# 本脚本用"起窗 -> 确认窗口存在且进程活着 -> WM_CLOSE -> 退出码必须 0"给出判据：
#   退出码 0 说明 run() 已越过 5/2/3/4/6/7 全部早退点（含离屏像素校验 verify_offscreen_frame）。
#
# 用法：
#   pwsh -File verify\p16_smoke_win.ps1              # 用已有 exe
#   pwsh -File verify\p16_smoke_win.ps1 -Build      # 先 blood build ui.smoke.main -o smoke.exe
#   pwsh -File verify\p16_smoke_win.ps1 -Exe <path> # 指定 exe

[CmdletBinding()]
param(
  [string]$Exe = '',
  [switch]$Build,
  [int]$WindowWaitSec = 25,
  [int]$ExitWaitSec = 20
)

$ErrorActionPreference = 'Stop'
$tree = Join-Path $PSScriptRoot '..\build\anomalyco-blood-5c0f91d' | Resolve-Path | ForEach-Object { $_.Path }
if (-not $Exe) { $Exe = Join-Path $tree 'smoke.exe' }

if ($Build -or -not (Test-Path -LiteralPath $Exe)) {
  $env:BLOOD_CC = '<clang-shim>'
  $env:BLOOD_CPU = 'x86-64'
  $env:ZIG_LOCAL_CACHE_DIR = (Join-Path $PSScriptRoot '..\.zig-local') | Resolve-Path -ErrorAction SilentlyContinue | ForEach-Object { $_.Path }
  $env:ZIG_GLOBAL_CACHE_DIR = (Join-Path $PSScriptRoot '..\.zig-global') | Resolve-Path -ErrorAction SilentlyContinue | ForEach-Object { $_.Path }
  Write-Host "[p16] building smoke.exe ..."
  Push-Location $tree
  try { & '<toolchain>/b023\bin\blood.exe' build ui.smoke.main -o smoke.exe; if ($LASTEXITCODE -ne 0) { Write-Host "[p16] FAIL build exit=$LASTEXITCODE"; exit 1 } }
  finally { Pop-Location }
}
if (-not (Test-Path -LiteralPath $Exe)) { Write-Host "[p16] FAIL exe not found: $Exe"; exit 1 }

if (-not ('P16Win' -as [type])) {
  Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public class P16Win {
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindowW(string cls, string title);
  [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint msg, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern int GetWindowThreadProcessId(IntPtr h, out int pid);
}
'@
}

Write-Host "[p16] exe=$Exe"
$p = Start-Process -FilePath $Exe -WorkingDirectory (Split-Path -Parent $Exe) -PassThru

# 等窗口出现（标题 'Blood UI smoke'，见 smoke.blood:235）
$h = [IntPtr]::Zero
$sw = [Diagnostics.Stopwatch]::StartNew()
while ($sw.Elapsed.TotalSeconds -lt $WindowWaitSec) {
  if ($p.HasExited) { break }
  $h = [P16Win]::FindWindowW([NullString]::Value, 'Blood UI smoke')
  if ($h -ne [IntPtr]::Zero) { break }
  Start-Sleep -Milliseconds 400
}
if ($p.HasExited) {
  Write-Host ("[p16] FAIL process exited before window found, ExitCode=" + $p.ExitCode)
  exit 1
}
if ($h -eq [IntPtr]::Zero) {
  Write-Host "[p16] FAIL no window 'Blood UI smoke' within ${WindowWaitSec}s (process alive)"
  $p.Kill(); exit 1
}

$ownerPid = 0
[void][P16Win]::GetWindowThreadProcessId($h, [ref]$ownerPid)
Write-Host ("[p16] window hwnd=0x{0:X} ownerPid={1} open_after={2:N1}s" -f $h.ToInt64(), $ownerPid, $sw.Elapsed.TotalSeconds)

# 进程存活 + 有 CPU 消耗（证明主循环在跑，不是卡死在某个同步调用）
# 注意：窗口在 WM_CREATE 后才 ShowWindow，刚找到 hwnd 时 IsWindowVisible 可能还是 false，
# 故可见性在 3s 稳定后复查（同一 hwnd）。
$c1 = $p.TotalProcessorTime.TotalSeconds
Start-Sleep -Seconds 3
$p.Refresh()
$c2 = $p.TotalProcessorTime.TotalSeconds
$vis = [P16Win]::IsWindowVisible($h)
Write-Host ("[p16] cpu over 3s = {0:N3}s  visible={1} (settled)" -f ($c2 - $c1), $vis)

$ownerOk = ($ownerPid -eq $p.Id)
$aliveOk = -not $p.HasExited

# WM_CLOSE -> 应当走 Msg.Quit 分支干净退出，退出码 0
[void][P16Win]::PostMessageW($h, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
$exited = $p.WaitForExit($ExitWaitSec * 1000)
if (-not $exited) { Write-Host "[p16] FAIL not exited within ${ExitWaitSec}s after WM_CLOSE"; $p.Kill(); exit 1 }
$code = $p.ExitCode
Write-Host "[p16] exited after WM_CLOSE, ExitCode=$code"

if (-not $ownerOk) { Write-Host "[p16] FAIL window owner pid $ownerPid != process $($p.Id)"; exit 1 }
if (-not $vis)     { Write-Host "[p16] FAIL window not visible"; exit 1 }
if (-not $aliveOk) { Write-Host "[p16] FAIL process was not alive before WM_CLOSE"; exit 1 }
if ($code -ne 0)   { Write-Host "[p16] FAIL ExitCode $code (2=window not open,3=font/measure,4=capability,5=post_event,6=upload,7=offscreen pixel)"; exit 1 }

Write-Host "[p16] PASS  (smoke 起窗、离屏校验通过、WM_CLOSE 后退出码 0)"
exit 0
