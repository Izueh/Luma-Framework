<#
.SYNOPSIS
    Runs clang-tidy's dead-code checks over Core and the selected game. Findings fail the command.
.EXAMPLE
    ./Scripts/Check-Luma2DeadCode.ps1 -Game 'Trails In The Sky 1st Chapter'
.EXAMPLE
    ./Scripts/Check-Luma2DeadCode.ps1 -Configuration Publishing-Release -Files Luma2/Source/Core/Utils/Format.cpp
.NOTES
    Requires LLVM, MSVC and the Windows SDK. Initialize submodules and restore the game's SDK dependencies first.
    Repeat for each game/configuration to cover conditional code. Clang cannot detect all unused externally
    linked functions or inline header helpers; those still require a repository-wide caller review.
#>
[CmdletBinding()]
param(
    [string]$Game = 'Final Fantasy VII Remake',
    [ValidateSet('Development-Debug', 'Development-Release', 'Test-Release', 'Publishing-Release')]
    [string]$Configuration = 'Development-Release',
    [string]$ClangTidy = 'clang-tidy',
    [string[]]$Files = @()
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
$luma2Root = Join-Path $repoRoot 'Luma2'
& (Join-Path $PSScriptRoot 'Generate-Luma2CompileCommands.ps1') -Game $Game -Configuration $Configuration
$entries = @(Get-Content -LiteralPath (Join-Path $luma2Root 'compile_commands.json') -Raw | ConvertFrom-Json)
if ($Files.Count) {
    $requested = @($Files | ForEach-Object { (Resolve-Path -LiteralPath $_).Path })
    foreach ($file in $requested) {
        if ($file -notin $entries.file) { throw "File is not in this game's compile database: $file" }
    }
    $entries = @($entries | Where-Object { $_.file -in $requested })
}
if (-not $entries.Count) { throw 'No translation units selected.' }

$checks = 'clang-analyzer-deadcode.DeadStores,clang-diagnostic-unused-*,clang-diagnostic-unreachable-code*,misc-unused-*'
$failed = 0
foreach ($entry in $entries) {
    Write-Host "Checking $($entry.file)"
    & $ClangTidy '-p' $luma2Root $entry.file "--checks=-*,$checks" "--warnings-as-errors=$checks"
    if ($LASTEXITCODE -ne 0) { $failed++ }
}
if ($failed) { throw "Dead-code analysis failed for $failed of $($entries.Count) translation units (findings or compiler errors)." }
Write-Host "Dead-code analysis passed for $($entries.Count) translation units."
