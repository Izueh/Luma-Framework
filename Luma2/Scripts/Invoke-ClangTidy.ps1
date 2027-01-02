<#
.SYNOPSIS
    Generates Luma2/compile_commands.json and runs clang-tidy over Luma 2.0 sources using Luma2/.clang-tidy.
.EXAMPLE
    ./Luma2/Scripts/Invoke-ClangTidy.ps1 -Game 'Trails In The Sky 1st Chapter'
.EXAMPLE
    ./Luma2/Scripts/Invoke-ClangTidy.ps1 -Configuration Publishing-Release -Files Luma2/Source/Core/Utils/Format.cpp
.EXAMPLE
    ./Luma2/Scripts/Invoke-ClangTidy.ps1 -CompileCommandsOnly
.NOTES
    Requires LLVM (clang-tidy), MSVC and the Windows SDK. Initialize submodules and restore the game's SDK dependencies first.
#>
[CmdletBinding()]
param(
    [string]$Game = 'Final Fantasy VII Remake',
    [ValidateSet('Development-Debug', 'Development-Release', 'Test-Release', 'Publishing-Release')]
    [string]$Configuration = 'Development-Release',
    [string]$OutFile = (Join-Path (Split-Path -Parent $PSScriptRoot) 'compile_commands.json'),
    [string]$ClangTidy = 'clang-tidy',
    [string[]]$Files = @(),
    [string]$Checks = '',
    [switch]$WarningsAsErrors,
    [switch]$CompileCommandsOnly
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$luma2Root = Split-Path -Parent $PSScriptRoot
$repoRoot = Split-Path -Parent $luma2Root
$coreDir = Join-Path $luma2Root 'Source\Core'
$gameDir = Join-Path $luma2Root "Source\Games\$Game"
$gameResources = Join-Path $luma2Root "Resources\$Game\Shaders"
$globalResources = Join-Path $luma2Root 'Resources\Global\Shaders'
$externalDir = Join-Path $luma2Root 'External'
$sharedExternalDir = Join-Path $repoRoot 'Source\External'
$projectFile = Join-Path $gameDir "$Game.vcxproj"
if (-not (Test-Path -LiteralPath $projectFile)) {
    throw "Game project not found: $projectFile"
}

# SDK switches are declared in the game's unconditional Globals, before the shared props.
# This is a tooling database, not an MSBuild evaluator; user property sheets are not applied.
[xml]$project = Get-Content -LiteralPath $projectFile -Raw
$features = @{}
foreach ($node in $project.SelectNodes("//*[local-name()='PropertyGroup' and @Label='Globals']/*[starts-with(local-name(), 'UseLuma')]")) {
    if ($node.HasAttribute('Condition')) { throw "Conditional feature $($node.LocalName) requires an MSBuild-generated database." }
    $value = $node.InnerText.Trim()
    if ($value -notin @('true', 'false')) { throw "Feature $($node.LocalName) requires a literal true/false value for this tooling database." }
    $features[$node.LocalName] = $value -eq 'true'
}
if (-not $features.ContainsKey('UseLumaD3D12Interop')) {
    $features['UseLumaD3D12Interop'] = @(@('UseLumaFSR4', 'UseLumaXeSS', 'UseLumaXeSSFG', 'UseLumaStreamline', 'UseLumaFSRFG') | Where-Object { $features[$_] -eq $true }).Count -gt 0
}
$featureDefines = @{
    UseLumaUE = 'LUMA_USE_UE'
    UseLumaDXP = 'LUMA_USE_DXP'; UseLumaNGX = 'LUMA_USE_NGX'
    UseLumaFSR = 'LUMA_USE_FSR'; UseLumaFSR4 = 'LUMA_USE_FSR4'
    UseLumaXeSS = 'LUMA_USE_XESS'; UseLumaXeSSFG = 'LUMA_USE_XESS_FG'
    UseLumaStreamline = 'LUMA_USE_STREAMLINE'; UseLumaFSRFG = 'LUMA_USE_FSR_FG'
    UseLumaD3D12Interop = 'LUMA_USE_D3D12_INTEROP'
}

$includes = @(
    $coreDir
    (Join-Path $repoRoot 'Source\Shared')
    $gameResources
    $globalResources
    (Join-Path $externalDir 'imgui')
    (Join-Path $externalDir 'glaze\include')
    (Join-Path $externalDir 'concurrentqueue')
    (Join-Path $externalDir 'Fonts\FontAwesome')
    (Join-Path $externalDir 'DirectXTex')
    (Join-Path $externalDir 'DirectXTex\Shim')
    (Join-Path $externalDir 'Streamline\include')
    (Join-Path $externalDir 'Vulkan')
    (Join-Path $sharedExternalDir 'NGX')
    (Join-Path $sharedExternalDir 'FidelityFX')
    (Join-Path $sharedExternalDir 'FidelityFX\FG\Kits\FidelityFX')
    (Join-Path $sharedExternalDir 'XeSS\inc')
    (Join-Path $gameDir 'vcpkg_installed\x64-windows\include')
    (Join-Path $gameDir 'vcpkg_installed\x64-windows\x64-windows\include')
    (Join-Path $sharedExternalDir 'safetyhook\include')
    (Join-Path $sharedExternalDir 'zydis\include')
    (Join-Path $sharedExternalDir 'zydis\dependencies\zycore\include')
    (Join-Path $sharedExternalDir 'NVAPI')
)

$commonArgs = @(
    'clang-cl'
    '/std:c++latest'
    '/EHsc'
    '/W4'
    '/FIPch.hpp'
    '/DUNICODE'
    '/D_UNICODE'
    '/DWIN32_LEAN_AND_MEAN'
    '/DNOMINMAX'
    '/D_CRT_SECURE_NO_WARNINGS'
    '/DZYDIS_STATIC_BUILD'
    '/DZYCORE_STATIC_BUILD'
    '/Dglz=luma_glz'
    "/DLUMA_PROJECT_NAME=`"$Game`""
)

if ($Configuration -like 'Development-*') {
    $commonArgs += '/DDEVELOPMENT=1'
    $commonArgs += "/DLUMA_RESOURCES_DIR=L`"$($luma2Root.Replace('\', '/'))/Resources`""
}
if ($Configuration -eq 'Test-Release') { $commonArgs += '/DTEST=1' }
if ($Configuration -eq 'Development-Debug') { $commonArgs += @('/D_DEBUG', '/MDd') } else { $commonArgs += @('/DNDEBUG', '/MD') }
if (-not $features.ContainsKey('UseLumaNVAPI') -or $features['UseLumaNVAPI']) { $commonArgs += '/DLUMA_USE_NVAPI=1' }
foreach ($feature in ($featureDefines.Keys | Sort-Object)) {
    if ($features[$feature]) { $commonArgs += "/D$($featureDefines[$feature])=1" }
}

foreach ($inc in $includes) {
    if (Test-Path $inc) {
        $commonArgs += "/I$inc"
    }
}

$sourceFiles = @()
$sourceFiles += Get-ChildItem -Path $coreDir -Recurse -File -Filter '*.cpp' | Where-Object { $_.FullName -notmatch '[/\\]vcpkg_installed[/\\]' }
if (Test-Path $gameDir) {
    $sourceFiles += Get-ChildItem -Path $gameDir -Recurse -File -Filter '*.cpp' | Where-Object { $_.FullName -notmatch '[/\\]vcpkg_installed[/\\]' }
}

if (-not $features.ContainsKey('UseLumaUE') -or -not $features['UseLumaUE']) {
    $sourceFiles = @($sourceFiles | Where-Object { $_.FullName -notmatch '[/\\]Core[/\\]Engine[/\\]UE3?[/\\]' })
}

$entries = New-Object System.Collections.Generic.List[object]
foreach ($file in $sourceFiles) {
    $args = @($commonArgs) + @('/c', $file.FullName)
    $entries.Add([ordered]@{
        directory = $luma2Root
        file      = $file.FullName
        arguments = $args
    })
}

$json = $entries | ConvertTo-Json -Depth 4
Set-Content -Path $OutFile -Value $json -Encoding UTF8
Write-Host "Wrote $($entries.Count) compile commands to $OutFile"

if ($CompileCommandsOnly) {
    return
}

$selected = @($entries)
if ($Files.Count) {
    $requested = @($Files | ForEach-Object { (Resolve-Path -LiteralPath $_).Path })
    foreach ($file in $requested) {
        if ($file -notin $selected.file) { throw "File is not in this game's compile database: $file" }
    }
    $selected = @($selected | Where-Object { $_.file -in $requested })
}
if (-not $selected.Count) { throw 'No translation units selected.' }

$tidyArgs = @('-p', $luma2Root)
if ($Checks) { $tidyArgs += "--checks=$Checks" }
if ($WarningsAsErrors) { $tidyArgs += '--warnings-as-errors=*' }

$failed = 0
foreach ($entry in $selected) {
    Write-Host "Checking $($entry.file)"
    & $ClangTidy @tidyArgs $entry.file
    if ($LASTEXITCODE -ne 0) { $failed++ }
}
if ($failed) { throw "clang-tidy failed for $failed of $($selected.Count) translation units." }
Write-Host "clang-tidy passed for $($selected.Count) translation units."
