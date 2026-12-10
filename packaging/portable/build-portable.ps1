# packaging/portable/build-portable.ps1 - Assemble the portable directory package
# (TASK.md T7.1, FR-DEP-02). A `portable.flag` next to aurorazip-gui.exe makes the
# GUI keep `aurorazip.json` in the same directory, isolated from an installed copy.
#
# Usage: powershell -File packaging/portable/build-portable.ps1 -BinDir <Release dir> -OutDir <staging dir>
param(
    [Parameter(Mandatory = $true)][string]$BinDir,
    [Parameter(Mandatory = $true)][string]$OutDir
)

$ErrorActionPreference = 'Stop'
$files = @('aurorazip-gui.exe', 'aurorazip.exe', 'azapi.dll', 'azshext.dll', 'messages_en.bin')

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
foreach ($name in $files) {
    Copy-Item -LiteralPath (Join-Path $BinDir $name) -Destination $OutDir -Force
}
# The flag is the portable switch itself; empty on purpose.
New-Item -ItemType File -Force -Path (Join-Path $OutDir 'portable.flag') | Out-Null

$total = (Get-ChildItem $OutDir | Measure-Object Length -Sum).Sum
Write-Output ("portable package ready: {0} ({1:N0} bytes)" -f $OutDir, $total)
