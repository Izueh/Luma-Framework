# Emit paths relative to Global\Shaders for LumaCopyInstallFiles. The game tree is copied separately.
param([Parameter(Mandatory)][string]$Game, [string]$Sets = '')
$ErrorActionPreference = 'Stop'
$resources = [IO.Path]::GetFullPath("$PSScriptRoot\..\Resources")
$globalRoot = "$resources\Global\Shaders\"
$gameRoot = "$resources\$Game\Shaders\"
$queue = [Collections.Generic.Queue[string]]::new()
$seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
$files = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
$selected = $Sets.Split(';')
$optional = 'SMAA', 'Bloom', 'XeGTAO'

function Add-ShaderFile([string]$Relative) {
    $path = [IO.Path]::GetFullPath($gameRoot + $Relative)
    if (![IO.File]::Exists($path)) {
        $path = [IO.Path]::GetFullPath($globalRoot + $Relative)
    }
    if (!$path.StartsWith($globalRoot, 'OrdinalIgnoreCase') -and !$path.StartsWith($gameRoot, 'OrdinalIgnoreCase')) { return $false }
    if (![IO.File]::Exists($path)) { return $false }
    if ($seen.Add($path)) { $queue.Enqueue($path) }
    return $true
}

function Add-ShaderTree([string]$Root, [string]$Folder) {
    $directory = $Root + $Folder
    if (![IO.Directory]::Exists($directory)) { return }
    foreach ($file in [IO.Directory]::EnumerateFiles($directory, '*.hlsl', 'AllDirectories')) {
        $relative = $file.Substring($Root.Length)
        if ($relative -match '^(Cache|Dump)\\' -or ($Root -eq $globalRoot -and $relative -like 'Core\Samples\*')) { continue }
        if ($Root -eq $globalRoot -and $relative -match '^Core\\Luma_(\w+)\.hlsl$' -and
            $optional -contains $Matches[1] -and $selected -notcontains $Matches[1]) { continue }
        if ($Root -eq $globalRoot -and $selected -notcontains 'UESR' -and $relative -eq 'UE\Luma_MotionVec_UE4_Decode.hlsl') { continue }
        # HDR is independent of UE3 motion vectors and game-specific UE shaders.
        if ($Root -eq $globalRoot -and $selected -notcontains 'UEHDR' -and
            $relative -match '^UE3?\\Luma_(CombineLUT|Tonemap|UpgradeTonemapLUT)') { continue }
        if ($Root -eq $globalRoot -and $relative -match '^UE3?\\Includes\\') { continue }
        [void](Add-ShaderFile $relative)
    }
}

Add-ShaderTree $gameRoot ''
Add-ShaderTree $globalRoot 'Core'
foreach ($folder in $selected) {
    if ($folder -and $optional -notcontains $folder) { Add-ShaderTree $globalRoot $folder }
}

while ($queue.Count) {
    $path = $queue.Dequeue()
    $root = $gameRoot
    if ($path.StartsWith($globalRoot, 'OrdinalIgnoreCase')) {
        $root = $globalRoot
        [void]$files.Add($path.Substring($root.Length))
        $stem = [IO.Path]::GetFileNameWithoutExtension($path)
        foreach ($notice in [IO.Directory]::EnumerateFiles([IO.Path]::GetDirectoryName($path))) {
            $name = [IO.Path]::GetFileName($notice)
            if ($name -match '^Unreal Engine EULA\.(md|txt)$' -or $name -match '^(license|licence|eula|notice|copying)([._ -]|$)' -or $name -eq "$stem.md" -or $name -like "$stem.license*") {
                [void]$files.Add($notice.Substring($root.Length))
            }
        }
    }
    $relativeDir = [IO.Path]::GetDirectoryName($path.Substring($root.Length))
    $source = [IO.File]::ReadAllText($path) -replace '(?s)/\*.*?\*/', ''
    foreach ($directive in [regex]::Matches($source, '(?m)^[ \t]*#[ \t]*include\s*["<]([^">]+)[">]')) {
        $include = $directive.Groups[1].Value.Replace('/', '\')
        if ($relativeDir -and (Add-ShaderFile "$relativeDir\$include")) { continue }
        [void](Add-ShaderFile $include)
    }
}
$files | Sort-Object
