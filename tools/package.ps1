# Stages the customer-facing package.
#
# CMake's -E copy cannot handle the Chinese document filenames on a Windows
# build (the arguments reach MSBuild through the ANSI code page and come back
# mojibake), so the staging step lives here instead: PowerShell passes file
# names as UTF-16 and the docs keep the names the customer expects.
#
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File tools/package.ps1 `
#            -Src <project root> -Out <package dir> -ModDll <..> -ProxyDll <..>

param(
    [Parameter(Mandatory = $true)][string]$Src,
    [Parameter(Mandatory = $true)][string]$Out,
    [Parameter(Mandatory = $true)][string]$ModDll,
    [Parameter(Mandatory = $true)][string]$ProxyDll
)

$ErrorActionPreference = 'Stop'

if (Test-Path $Out) { Remove-Item -Recurse -Force $Out }
foreach ($d in 'Binaries\Win64', 'config', 'docs') {
    New-Item -ItemType Directory -Force -Path (Join-Path $Out $d) | Out-Null
}

Copy-Item -LiteralPath $ModDll   -Destination (Join-Path $Out 'Binaries\Win64') -Force
Copy-Item -LiteralPath $ProxyDll -Destination (Join-Path $Out 'Binaries\Win64') -Force
Copy-Item -LiteralPath (Join-Path $Src 'config\PetMod.example.json') `
          -Destination (Join-Path $Out 'config\PetMod.json') -Force

# The licence terms and the "Required Notice" line must travel with every copy of
# the software (PolyForm Noncommercial, section "Notices"), so the package carries
# the repo's LICENSE at its top level.
Copy-Item -LiteralPath (Join-Path $Src 'LICENSE') -Destination $Out -Force

# Every manual at the top of docs/ -- developer notes live in docs/dev/ and stay
# behind. No name literal is needed, so the script is encoding-independent.
Get-ChildItem -LiteralPath (Join-Path $Src 'docs') -File |
    Where-Object { $_.Extension -in '.txt', '.md' } |
    ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $Out 'docs') -Force }

# Nothing that helps debugging or reverse-engineering travels with the package.
Get-ChildItem -Path $Out -Recurse -File |
    Where-Object { $_.Extension -in '.pdb', '.map', '.lib', '.exp', '.ilk', '.obj' } |
    Remove-Item -Force

# Checksums so a customer can confirm the DLL was not altered in transit.
$sums = Get-ChildItem -Path $Out -Recurse -File |
    Where-Object { $_.Extension -eq '.dll' } |
    Sort-Object Name |
    ForEach-Object { '{0}  {1}' -f (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash, $_.Name }
$sums | Set-Content -LiteralPath (Join-Path $Out 'SHA256SUMS.txt') -Encoding ASCII

Write-Host "package staged: $Out"
$sums | ForEach-Object { Write-Host "  $_" }
