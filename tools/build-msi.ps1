# tools/build-msi.ps1 - Build the AuroraZip MSI with WiX (TASK.md T7.1, FR-DEP-01).
#
# Usage: powershell -File tools/build-msi.ps1 -BinDir <Release dir> [-OutDir <dir>]
# WiX:   dotnet tool install --global wix (v5.x)
param(
    [Parameter(Mandatory = $true)][string]$BinDir,
    [string]$OutDir
)

$ErrorActionPreference = 'Stop'
if (-not $OutDir) {
    $OutDir = Join-Path (Split-Path -Parent $PSScriptRoot) 'build\msi'
}
$wxs = Join-Path (Split-Path -Parent $PSScriptRoot) 'packaging\msi\product.wxs'

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$msi = Join-Path $OutDir 'aurorazip-0.1.0-x64.msi'

wix build -arch x64 `
    -define "BinDir=$BinDir" `
    -intermediatefolder (Join-Path $OutDir 'obj') `
    -out $msi `
    $wxs

if ($LASTEXITCODE -ne 0) { throw "wix build failed ($LASTEXITCODE)" }

$size = (Get-Item $msi).Length
# Package gate (FR-DEP-01 / T7.5): the payload is ~11 MB; the 20 MB budget also
# covers the runtime prerequisites, so assert here to catch regressions early.
if ($size -gt 20MB) { throw "MSI exceeds the 20 MB budget: $size bytes" }
Write-Output ("MSI ready: {0} ({1:N0} bytes)" -f $msi, $size)
