# verify-luna-pak.ps1 -- one-shot check of a Luna skin pak before it is installed.
#
# Every cycle of this feature has failed in a different place, so the checks are the
# things that actually broke, in the order they broke:
#   * the override entry must be the ONE vanilla asset the pet's class renders, and
#     nothing else under ConZ_Files (the first bad pak silently shipped 8 empty
#     material slots; a later idea would have overridden RootMeshV3 for 28 classes);
#   * the pak must not carry a Prisoner3 skeleton copy -- the override mesh has to
#     reference SCUM's own skeleton, or the character's AnimBP will not drive it;
#   * the Luna materials and the mesh must be present at the paths the client will
#     ask for;
#   * the index must be unencrypted and the mount point exactly ../../../.
#
# Usage:  powershell -ExecutionPolicy Bypass -File verify-luna-pak.ps1 -Pak <path>

param(
    [string] $Pak = '<workdir>\PetSkinPak\Dist\LunaS5Pet_P.pak'
)

$ErrorActionPreference = 'Continue'
$unrealPak = 'E:\UE_4.27\Engine\Binaries\Win64\UnrealPak.exe'
$failures  = 0

function Check([string] $name, [bool] $ok, [string] $detail) {
    if ($ok) { Write-Host ("  [ok]   {0}{1}" -f $name, $(if ($detail) { " -- $detail" } else { '' })) }
    else     { Write-Host ("  [FAIL] {0}{1}" -f $name, $(if ($detail) { " -- $detail" } else { '' })); $script:failures++ }
}

if (-not (Test-Path $Pak)) { Write-Host "[FAIL] pak not found: $Pak"; exit 1 }
$pakItem = Get-Item $Pak
Write-Host ("pak : {0}" -f $pakItem.FullName)
Write-Host ("      {0} bytes, sha256 {1}" -f $pakItem.Length, (Get-FileHash $Pak -Algorithm SHA256).Hash)

# -List needs no key for an unencrypted index; run it from its own directory so it
# finds the sibling DLLs it was built against.
Push-Location (Split-Path $unrealPak)
$listing = & $unrealPak $Pak -List 2>&1 | ForEach-Object { $_.ToString() }
Pop-Location

# UnrealPak prints one entry per line as:
#   LogPakFile: Display: "ConZ_Files/....uasset" offset: 0, size: 4041 bytes, sha1: ...
# so the quoted path does NOT start the line -- matching an anchored quote silently
# found zero files the first time this script ran.
$assets = $listing | Where-Object { $_ -match '"[^"]+\.(uasset|uexp|ubulk)"' }
Write-Host ("`nfiles in pak : {0}" -f $assets.Count)

Write-Host "`n--- index ---"
Check 'index is readable without a key (unencrypted)' ($assets.Count -gt 0) "$($assets.Count) entries listed"

Write-Host "`n--- the vanilla override ---"
$conz = $assets | Where-Object { $_ -match 'ConZ_Files' }
$expectedOverride = 'ConZ_Files/Characters/NPCs/Armed_NPCs/NPC_LVL_05/LVL_05_V01_Radiation/SK_NPC_LVL_05_V01_Radiation'
Check 'exactly one vanilla asset is overridden (2 lines: .uasset + .uexp)' ($conz.Count -eq 2) "$($conz.Count) line(s) under ConZ_Files"
if ($conz.Count -gt 0) {
    foreach ($line in $conz) { Write-Host ("         {0}" -f ($line -replace '^\s*"([^"]+)".*$', '$1')) }
    Check 'the overridden asset is the one the pet class renders' (($conz -join "`n") -match [regex]::Escape($expectedOverride)) $expectedOverride
}

Write-Host "`n--- skeleton must NOT be overridden ---"
$skeletonCopies = $assets | Where-Object { $_ -match 'Prisoner3' }
Check 'no Prisoner3 copy in the pak (the mesh must reference SCUM''s own skeleton)' ($skeletonCopies.Count -eq 0) "$($skeletonCopies.Count) match(es)"

Write-Host "`n--- the skin assets the client asks for ---"
foreach ($needle in @('PetSkin/SK_LunaS5.uasset', 'PetSkin/BP_PetSkin.uasset')) {
    $hit = $assets | Where-Object { $_ -match [regex]::Escape($needle) }
    Check $needle ($hit.Count -ge 1) "$($hit.Count) match(es)"
}
$mats = $assets | Where-Object { $_ -match 'PetSkin/Materials/M_Luna_.*\.uasset' }
Check 'six Luna materials' ($mats.Count -eq 6) "$($mats.Count) found"
$tex = $assets | Where-Object { $_ -match 'PetSkin/Textures/.*\.u(asset|bulk)' }
Check 'Luna textures' ($tex.Count -ge 17) "$($tex.Count) files"

Write-Host "`n--- mount point ---"
$mount = $listing | Where-Object { $_ -match 'Mount point' } | Select-Object -First 1
Check 'mount point is ../../../' ($mount -match '\.\./\.\./\.\./$') $mount

Write-Host ""
if ($failures -eq 0) { Write-Host "=== ALL PAK CHECKS PASSED ==="; exit 0 }
Write-Host ("=== {0} CHECK(S) FAILED ===" -f $failures)
exit 1
