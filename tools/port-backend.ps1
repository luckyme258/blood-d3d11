<#
.SYNOPSIS
    Port the local Blood D3D11 UI backend into an upstream Blood 0.0.25 source tree.

.DESCRIPTION
    Copies the required D3D11 backend artifacts into <Tree>\pkg\ui\win and patches only
    the windows: Link block in <Tree>\pkg\ui\package.blood.

    The script is intentionally narrow:
      * d3d11_win.c and shaders_sm5.h are copied into pkg\ui\win.
      * win/d3d12_win.c is changed to win/d3d11_win.c on the windows c_sources line.
      * the windows libs token "d3d12" is changed to "d3d11".
      * dcomp and dwmapi are preserved because shell_win.c uses them.
      * ui_win.h is not overwritten: upstream 0.0.25 owns the newer ABI header.

    Run with -WhatIf first to inspect the plan without writing files.

.PARAMETER Tree
    Root of the target Blood source tree. The script requires
    <Tree>\pkg\ui\win\shell_win.c to exist before any write.

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File <repo>\tools\port-backend.ps1 -Tree <repo>\build\blood-0.0.25 -WhatIf

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File <repo>\tools\port-backend.ps1 -Tree <repo>\build\blood-0.0.25
#>
[CmdletBinding(SupportsShouldProcess = $true)]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$Tree,

    [string]$SourceRoot = ''
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'

# Read-only discovery must not be intercepted by -WhatIf. Capture the mode and use explicit
# dry-run branches around the only two write operations: file copy and package.blood update.
$DryRun = [bool]$WhatIfPreference
$WhatIfPreference = $false

function Write-Info {
    param([string]$Message)
    Write-Host "[INFO] $Message"
}

function Write-Ok {
    param([string]$Message)
    Write-Host "[OK]   $Message" -ForegroundColor Green
}

function Write-WarnLine {
    param([string]$Message)
    Write-Host "[WARN] $Message" -ForegroundColor Yellow
}

function Fail {
    param([string]$Message)
    Write-Host "[ERROR] $Message" -ForegroundColor Red
    exit 2
}

function Get-Sha256 {
    param([string]$Path)
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
}

function Get-NormalizedSha256 {
    param([string]$Path)
    $text = [IO.File]::ReadAllText($Path)
    $normalized = $text -replace "`r`n", "`n"
    $bytes = [Text.Encoding]::UTF8.GetBytes($normalized)
    $hash = [Security.Cryptography.SHA256]::Create().ComputeHash($bytes)
    return ([BitConverter]::ToString($hash)).Replace('-', '')
}

function Find-WindowsBlock {
    param([string[]]$Lines)

    $start = -1
    for ($i = 0; $i -lt $Lines.Count; $i++) {
        if ($Lines[$i] -match '^\s*windows\s*:\s*Link\s*\{') {
            $start = $i
            break
        }
    }
    if ($start -lt 0) {
        throw 'Could not find the windows: Link block in package.blood.'
    }

    $depth = 0
    $end = -1
    for ($i = $start; $i -lt $Lines.Count; $i++) {
        $depth += ([regex]::Matches($Lines[$i], '\{')).Count
        $depth -= ([regex]::Matches($Lines[$i], '\}')).Count
        if ($depth -eq 0) {
            $end = $i
            break
        }
    }
    if ($end -lt 0) {
        throw 'Could not find the closing brace of the windows: Link block.'
    }

    return @($start, $end)
}

if ([string]::IsNullOrWhiteSpace($Tree)) {
    Fail '-Tree is required.'
}

try {
    $TreeAbs = [IO.Path]::GetFullPath($Tree)
}
catch {
    Fail "Invalid -Tree path '$Tree': $($_.Exception.Message)"
}

$UiDir = Join-Path $TreeAbs 'pkg\ui'
$WinDir = Join-Path $UiDir 'win'
$ShellPath = Join-Path $WinDir 'shell_win.c'
$PackagePath = Join-Path $UiDir 'package.blood'

# Hard precheck: an unfamiliar or wrong tree must be rejected before any copy or edit.
if (-not (Test-Path -LiteralPath $ShellPath -PathType Leaf)) {
    Fail "Precheck failed: $ShellPath does not exist. Refusing to modify an unfamiliar tree."
}
if (-not (Test-Path -LiteralPath $PackagePath -PathType Leaf)) {
    Fail "Precheck failed: $PackagePath does not exist."
}

if ([string]::IsNullOrWhiteSpace($SourceRoot)) {
    $SourceRoot = Join-Path $PSScriptRoot '..'
}
try {
    $SourceAbs = [IO.Path]::GetFullPath($SourceRoot)
}
catch {
    Fail "Invalid -SourceRoot path '$SourceRoot': $($_.Exception.Message)"
}

# N=2 files are required by the D3D11 backend.
# ui_win.h is intentionally absent from this manifest for 0.0.25: the upstream header is newer.
$manifest = @(
    [pscustomobject]@{
        SourceRelative      = 'src\win\d3d11_win.c'
        DestinationRelative = 'pkg\ui\win\d3d11_win.c'
    },
    [pscustomobject]@{
        SourceRelative      = 'src\shaders_sm5.h'
        DestinationRelative = 'pkg\ui\win\shaders_sm5.h'
    }
)

foreach ($item in $manifest) {
    $sourcePath = Join-Path $SourceAbs $item.SourceRelative
    if (-not (Test-Path -LiteralPath $sourcePath -PathType Leaf)) {
        Fail "Missing source file: $sourcePath"
    }
}

Write-Info "Target tree: $TreeAbs"
Write-Info "Source root: $SourceAbs"
Write-Info "Precheck passed: shell_win.c exists."

# Evidence that dcomp/dwmapi must remain linked.
$shellText = [IO.File]::ReadAllText($ShellPath)
$dcompCallCount = ([regex]::Matches($shellText, 'DCompositionCreateDevice\s*\(')).Count
$dwmCallCount = ([regex]::Matches($shellText, 'DwmSetWindowAttribute\s*\(')).Count
Write-Info ("shell_win.c link evidence: DCompositionCreateDevice calls={0}; DwmSetWindowAttribute calls={1}" -f $dcompCallCount, $dwmCallCount)
if ($dcompCallCount -eq 0 -or $dwmCallCount -eq 0) {
    Write-WarnLine 'Expected DComp/DWM symbols were not found. Inspect this tree before changing libraries.'
}

# Header/ABI mode report. This is informational only; the target header is never overwritten.
$targetHeaderPath = Join-Path $WinDir 'ui_win.h'
if (Test-Path -LiteralPath $targetHeaderPath -PathType Leaf) {
    $targetHeaderText = [IO.File]::ReadAllText($targetHeaderPath)
    $targetHeaderSha = Get-Sha256 $targetHeaderPath
    $hasRefresh = $targetHeaderText.Contains('ui_gpu_refresh_cleartype')
    $hasCtMacro = [regex]::IsMatch($targetHeaderText, '(?m)^\s*#define\s+BLOOD_WIN_TITLEBAR_NO_F11\b')
    Write-Info ("Target ui_win.h sha256={0}; refreshPrototype={1}; titlebarMacro={2}" -f $targetHeaderSha, $hasRefresh, $hasCtMacro)
    if ($hasCtMacro) {
        Write-Info 'Target header defines BLOOD_WIN_TITLEBAR_NO_F11: the D3D11 backend selects the ClearType dual-atlas path.'
        Write-Info 'Keeping the target ui_win.h unchanged to preserve the 0.0.25 ABI.'
    }
    else {
        Write-Info 'Target header does not define BLOOD_WIN_TITLEBAR_NO_F11: the D3D11 backend selects the legacy A8 single-atlas path.'
    }
}
else {
    Write-WarnLine "Target ui_win.h was not found: $targetHeaderPath"
}

$localHeaderPath = Join-Path $SourceAbs 'src\win\ui_win.h'
if (Test-Path -LiteralPath $localHeaderPath -PathType Leaf) {
    $localHeaderText = [IO.File]::ReadAllText($localHeaderPath)
    $localGpuCount = ([regex]::Matches($localHeaderText, '\bui_gpu_[A-Za-z0-9_]+\s*\(')).Count
    Write-Info ("Local src\win\ui_win.h ui_gpu_* prototype/name count={0} (expected 27; not copied to 0.0.25)" -f $localGpuCount)
    if ($localGpuCount -ne 27) {
        Write-WarnLine 'Local ui_win.h does not contain 27 ui_gpu_* declarations.'
    }
}

# Shared root headers are audited but never overwritten by this backend port.
# CRLF-only differences are noise; real target drift must be merged manually.
$referenceHeaders = @(
    [pscustomobject]@{ SourceRelative = 'src\ui_clips.h';        TargetRelative = 'pkg\ui\ui_clips.h' },
    [pscustomobject]@{ SourceRelative = 'src\ui_host_abi.h';      TargetRelative = 'pkg\ui\ui_host_abi.h' },
    [pscustomobject]@{ SourceRelative = 'src\ui_host_abi_gen.h'; TargetRelative = 'pkg\ui\ui_host_abi_gen.h' }
)

foreach ($header in $referenceHeaders) {
    $referenceSource = Join-Path $SourceAbs $header.SourceRelative
    $referenceTarget = Join-Path $TreeAbs $header.TargetRelative
    if (-not (Test-Path -LiteralPath $referenceSource -PathType Leaf)) {
        Write-WarnLine "Reference header source is missing: $referenceSource"
        continue
    }
    if (-not (Test-Path -LiteralPath $referenceTarget -PathType Leaf)) {
        Write-WarnLine "Reference header target is missing: $referenceTarget"
        continue
    }

    $sourceSha = Get-Sha256 $referenceSource
    $targetSha = Get-Sha256 $referenceTarget
    $sourceNormSha = Get-NormalizedSha256 $referenceSource
    $targetNormSha = Get-NormalizedSha256 $referenceTarget
    $byteSame = ($sourceSha -eq $targetSha)
    $normalizedSame = ($sourceNormSha -eq $targetNormSha)

    if ($normalizedSame) {
        $action = 'SKIP-EOL-ONLY'
    }
    else {
        $action = 'SKIP-TARGET-DRIFT-MANUAL-MERGE'
    }

    Write-Info ("REF-HEADER {0}: {1}; bytes src={2} dst={3}; byteSame={4}; normalizedSame={5}; srcSha256={6}; dstSha256={7}" -f `
        $header.TargetRelative, $action, (Get-Item -LiteralPath $referenceSource).Length, (Get-Item -LiteralPath $referenceTarget).Length, `
        $byteSame, $normalizedSame, $sourceSha, $targetSha)
}

$crashAutoSource = Join-Path $SourceAbs 'src\win\crash_auto.c'
if (Test-Path -LiteralPath $crashAutoSource -PathType Leaf) {
    Write-Info 'NOT-COPIED src\win\crash_auto.c: external BLOOD_CC_EXTRA_OBJ helper; it is not a package.blood c_sources member.'
}

# Parse and validate package.blood before any write.
$packageBeforeSha = Get-Sha256 $PackagePath
$packageRaw = [IO.File]::ReadAllText($PackagePath)
$crlfCount = ([regex]::Matches($packageRaw, "`r`n")).Count
$lfCount = ([regex]::Matches($packageRaw, "(?<!`r)`n")).Count
if ($crlfCount -gt 0 -and $crlfCount -ge $lfCount) {
    $packageNewline = "`r`n"
}
else {
    $packageNewline = "`n"
}
$packageEndsWithNewline = $packageRaw.EndsWith("`n")
$packageLines = [string[]]($packageRaw -split "`r?`n")

$block = Find-WindowsBlock -Lines $packageLines
$blockStart = [int]$block[0]
$blockEnd = [int]$block[1]

$csOldIndex = -1
$csNewIndex = -1
$libOldIndex = -1
$libNewIndex = -1

for ($i = $blockStart; $i -le $blockEnd; $i++) {
    $line = $packageLines[$i]

    if ($line -match '^\s*c_sources\s*:') {
        if ($line -match 'win/d3d12_win\.c') {
            $csOldIndex = $i
        }
        elseif ($line -match 'win/d3d11_win\.c') {
            $csNewIndex = $i
        }
    }

    if ($line -match '^\s*libs\s*:') {
        if ($line -match '"d3d12"') {
            $libOldIndex = $i
        }
        elseif ($line -match '"d3d11"') {
            $libNewIndex = $i
        }
    }
}

if ($csOldIndex -ge 0 -and $csNewIndex -ge 0) {
    Fail 'Ambiguous windows c_sources block: both d3d12_win.c and d3d11_win.c anchors were found.'
}
if ($libOldIndex -ge 0 -and $libNewIndex -ge 0) {
    Fail 'Ambiguous windows libs block: both "d3d12" and "d3d11" tokens were found.'
}
if ($csOldIndex -lt 0 -and $csNewIndex -lt 0) {
    Fail 'Could not find a windows c_sources line containing win/d3d12_win.c or win/d3d11_win.c.'
}
if ($libOldIndex -lt 0 -and $libNewIndex -lt 0) {
    Fail 'Could not find a windows libs line containing "d3d12" or "d3d11".'
}

$newPackageLines = [string[]]$packageLines.Clone()
$packageChanges = @()

if ($csOldIndex -ge 0) {
    $beforeLine = $packageLines[$csOldIndex]
    $afterLine = $beforeLine.Replace('win/d3d12_win.c', 'win/d3d11_win.c')
    if ($afterLine -eq $beforeLine) {
        Fail 'Failed to replace the c_sources d3d12_win.c anchor.'
    }
    $newPackageLines[$csOldIndex] = $afterLine
    $packageChanges += [pscustomobject]@{
        LineNumber = $csOldIndex + 1
        Kind       = 'c_sources'
        Before     = $beforeLine.Trim()
        After      = $afterLine.Trim()
    }
}

if ($libOldIndex -ge 0) {
    $beforeLine = $packageLines[$libOldIndex]
    $afterLine = $beforeLine.Replace('"d3d12"', '"d3d11"')
    if ($afterLine -eq $beforeLine) {
        Fail 'Failed to replace the libs "d3d12" anchor.'
    }
    $newPackageLines[$libOldIndex] = $afterLine
    $packageChanges += [pscustomobject]@{
        LineNumber = $libOldIndex + 1
        Kind       = 'libs'
        Before     = $beforeLine.Trim()
        After      = $afterLine.Trim()
    }
}

$finalBlockText = [string]::Join($packageNewline, $newPackageLines[$blockStart..$blockEnd])
if ($finalBlockText -notmatch 'dcomp') {
    Fail 'Refusing to write: the windows block would lose dcomp, which shell_win.c requires.'
}
if ($finalBlockText -notmatch 'dwmapi') {
    Fail 'Refusing to write: the windows block would lose dwmapi, which shell_win.c requires.'
}
if ($finalBlockText -match 'd3d12_win\.c' -or $finalBlockText -match '"d3d12"') {
    Fail 'Refusing to write: an active d3d12 source/library anchor remains in the windows block.'
}
if ($finalBlockText -notmatch 'd3d11_win\.c' -or $finalBlockText -notmatch '"d3d11"') {
    Fail 'Refusing to write: the finalized windows block is missing the D3D11 source or library.'
}

Write-Info ("package.blood sha256 before: {0}" -f $packageBeforeSha)
if ($packageChanges.Count -gt 0) {
    foreach ($change in $packageChanges) {
        Write-Info ("PACKAGE LINE {0} [{1}]" -f $change.LineNumber, $change.Kind)
        Write-Host "  BEFORE: $($change.Before)"
        Write-Host "  AFTER : $($change.After)"
    }
}
else {
    Write-Info 'package.blood windows block already uses D3D11; no package edit is needed.'
}

# Copy backend files.
foreach ($item in $manifest) {
    $sourcePath = Join-Path $SourceAbs $item.SourceRelative
    $destinationPath = Join-Path $TreeAbs $item.DestinationRelative
    $sourceSha = Get-Sha256 $sourcePath
    $destinationExists = Test-Path -LiteralPath $destinationPath -PathType Leaf

    if ($DryRun) {
        Write-Info ("[DRY-RUN] COPY {0} -> {1}; sourceSha256={2}; destinationExists={3}" -f `
            $item.SourceRelative, $item.DestinationRelative, $sourceSha, $destinationExists)
        continue
    }

    if ($destinationExists) {
        $oldDestinationSha = Get-Sha256 $destinationPath
        Write-Info ("Replacing existing {0}; oldSha256={1}" -f $item.DestinationRelative, $oldDestinationSha)
    }

    [IO.File]::Copy($sourcePath, $destinationPath, $true)
    $destinationSha = Get-Sha256 $destinationPath
    $destinationItem = Get-Item -LiteralPath $destinationPath
    $match = ($sourceSha -eq $destinationSha)
    if (-not $match) {
        Fail "SHA256 mismatch after copying $($item.SourceRelative)."
    }
    Write-Ok ("COPIED {0} bytes={1} sha256={2} match=True" -f `
        $item.DestinationRelative, $destinationItem.Length, $destinationSha)
}

# Persist package.blood with UTF-8 without BOM and the detected newline style.
if ($DryRun) {
    if ($packageChanges.Count -gt 0) {
        Write-Info '[DRY-RUN] package.blood would be updated; no package file was written.'
    }
    else {
        Write-Info '[DRY-RUN] package.blood needs no edit; no package file was written.'
    }
}
elseif ($packageChanges.Count -gt 0) {
    $newPackageRaw = [string]::Join($packageNewline, $newPackageLines)
    if ($packageEndsWithNewline -and -not $newPackageRaw.EndsWith("`n")) {
        $newPackageRaw += $packageNewline
    }
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [IO.File]::WriteAllText($PackagePath, $newPackageRaw, $utf8NoBom)

    $packageAfterSha = Get-Sha256 $PackagePath
    Write-Ok ("PACKAGE-UPDATED {0}; sha256 {1} -> {2}" -f $PackagePath, $packageBeforeSha, $packageAfterSha)
}
else {
    Write-Ok "PACKAGE-UNCHANGED $PackagePath"
}

# Print the final windows block for direct audit.
if ($DryRun) {
    $auditLines = $newPackageLines
    $auditBlock = Find-WindowsBlock -Lines $auditLines
    $auditStart = [int]$auditBlock[0]
    $auditEnd = [int]$auditBlock[1]
    Write-Info 'Planned windows block after the run:'
    for ($i = $auditStart; $i -le $auditEnd; $i++) {
        Write-Host ('{0,5}: {1}' -f ($i + 1), $auditLines[$i])
    }
}
else {
    $readBackLines = [string[]]([IO.File]::ReadAllLines($PackagePath))
    $readBackBlock = Find-WindowsBlock -Lines $readBackLines
    $readBackStart = [int]$readBackBlock[0]
    $readBackEnd = [int]$readBackBlock[1]
    Write-Info 'package.blood windows block after the run:'
    for ($i = $readBackStart; $i -le $readBackEnd; $i++) {
        Write-Host ('{0,5}: {1}' -f ($i + 1), $readBackLines[$i])
    }

    foreach ($item in $manifest) {
        $destinationPath = Join-Path $TreeAbs $item.DestinationRelative
        Write-Info ("DEST-SHA256 {0} = {1}" -f $item.DestinationRelative, (Get-Sha256 $destinationPath))
    }
}

Write-Ok 'Port-backend script finished.'
