# bloodclang：用 zig 自带的 clang 顶替真 clang，让 blood build/run 在本机可用
#
# 背景：Blood v0.0.23 的 build/run/test(native) 都要求外部 clang.exe + Windows SDK。
# 本机没有 LLVM、没有 VS Build Tools。但 zig 发行包内含完整 LLVM/clang 前端与 mingw 运行时，
# 所以用一个 .exe 垫片冒充 clang，把调用翻译给 `zig cc`，即可零安装打通。
#
# 用法（在本脚本所在目录执行）：
#   .\bloodclang-setup.ps1
# 之后当前会话内 BLOOD_CC / BLOOD_CPU 已设好，可直接 blood build / run / test。
# 新开终端需重跑一次，或把脚本最后两行写进 profile。

$ErrorActionPreference = 'Stop'

$zig     = 'zig'
$repo    = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)   # <local-path>
$outDir  = '<clang-shim-dir>'

if (-not (Test-Path $zig)) { throw "找不到 zig：$zig" }
if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Force -Path $outDir | Out-Null }

Write-Host '[1/3] 编译同步原语垫片 synch_shim.obj ...'
& $zig cc -c -O2 -target x86_64-windows-gnu -o "$outDir\synch_shim.obj" "$repo\tools\synch_shim.c"
if ($LASTEXITCODE -ne 0) { throw 'synch_shim.obj 编译失败' }

Write-Host '[2/3] 编译 clang 替身 clang.exe ...'
& $zig cc -O2 -o "$outDir\clang.exe" "$repo\tools\clang_shim.c"
if ($LASTEXITCODE -ne 0) { throw 'clang.exe 编译失败' }

Write-Host '[3/3] 设置环境变量 ...'
$env:BLOOD_CC  = "$outDir\clang.exe"
# 本机 AMD A4-5300 / HD 7480D 不支持 AVX2，必须钉 baseline，否则产物含 AVX2 指令会崩。
$env:BLOOD_CPU = 'x86-64'

Write-Host ''
Write-Host "BLOOD_CC  = $env:BLOOD_CC"
Write-Host "BLOOD_CPU = $env:BLOOD_CPU"
Write-Host ''
Write-Host '自检：blood build  应该输出 ok: built ...'
