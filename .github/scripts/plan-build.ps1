# Decides which projects each build cell compiles, and splits the big v1 x64 cells over a few runners.
# Also plans Luma 2.0 projects from "Luma2/Luma2.slnx".
# On pull requests we only build the games whose project folder or shaders folder the PR touches. Any other change
# (Core, props, the solution, shared shaders, scripts, CI) builds everything for that generation, like pushes to main do.
# Markdown files are ignored.
# Writes "matrix", "count", "matrix_v2", and "count_v2" to "$GITHUB_OUTPUT".
param(
    [string]$EventName = $env:GITHUB_EVENT_NAME,
    # On pull_request, actions/checkout checks out GitHub's merge commit, so HEAD^1 is the base branch
    [string]$DiffBase = "HEAD^1",
    [string]$DiffHead = "HEAD"
)
$ErrorActionPreference = "Stop"
$x64Shards = 3

$v2Projects = @()
if (Test-Path "Luma2/Luma2.slnx") {
    [xml]$slnx = Get-Content "Luma2/Luma2.slnx" -Raw
    foreach ($node in $slnx.SelectNodes("//Project")) {
        $rel = ($node.GetAttribute("Path") -replace '\\', '/')
        if ($rel -notmatch '^Source/Games/.+\.vcxproj$') { continue }
        $name = [System.IO.Path]::GetFileNameWithoutExtension($rel)
        $repoPath = "Luma2/$rel"
        $dir = $repoPath.Substring(0, $repoPath.LastIndexOf('/'))
        $v2Projects += [pscustomobject]@{
            Name         = $name
            Path         = $repoPath
            Dir          = $dir
            ResourcesDir = "Luma2/Resources/$name"
        }
    }
}

$sln = Get-Content "Luma.sln" -Raw
$solutionFolderType = "2150E333-8FDC-42A3-9474-1A3956D46DE8"
$projects = @{}
foreach ($m in [regex]::Matches($sln, 'Project\("\{([^}]+)\}"\) = "([^"]+)", "([^"]+)", "\{([^}]+)\}"')) {
    $type, $name, $path, $guid = $m.Groups[1].Value, $m.Groups[2].Value, $m.Groups[3].Value, $m.Groups[4].Value
    if ($type -eq $solutionFolderType) { continue }
    $dir = $path -replace '\\', '/' # the solution uses Windows separators, and this also runs on Linux
    $projects[$guid] = [pscustomobject]@{ Name = $name; Path = $path; Dir = $dir.Substring(0, $dir.LastIndexOf('/')); Cells = @() }
}
foreach ($m in [regex]::Matches($sln, '\{([0-9A-Fa-f-]+)\}\.([^|\r\n]+\|[^.\r\n]+)\.Build\.0 = ')) {
    $guid, $cell = $m.Groups[1].Value, $m.Groups[2].Value
    if ($projects.ContainsKey($guid)) { $projects[$guid].Cells += $cell }
}

$selected = $null # $null means all of them
$selectedV2 = $null
if ($EventName -eq "pull_request") {
    # With "--no-renames" a moved file lists both its old and new path, so the game it left gets built too
    $changed = @(git diff --no-renames --name-only $DiffBase $DiffHead)
    if ($LASTEXITCODE -ne 0) {
        Write-Host "Couldn't diff against $DiffBase, building everything"
    }
    else {
        $selected = @{}
        foreach ($file in $changed) {
            if ($file -like "*.md" -or $file.StartsWith("Luma2/")) { continue }
            $owner = $projects.Values | Where-Object {
                $_.Name -ne "Core" -and ($file.StartsWith("$($_.Dir)/") -or $file.StartsWith("Shaders/$($_.Name)/"))
            } | Select-Object -First 1
            if (-not $owner) {
                Write-Host "`"$file`" affects Luma v1 globally, building all Luma v1 projects"
                $selected = $null
                break
            }
            $selected[$owner.Name] = $true
        }

        $selectedV2 = @{}
        foreach ($file in $changed) {
            if ($file -like "*.md") { continue }
            $v2Owner = $v2Projects | Where-Object {
                $file.StartsWith("$($_.Dir)/") -or $file.StartsWith("$($_.ResourcesDir)/")
            } | Select-Object -First 1
            if ($v2Owner) {
                $selectedV2[$v2Owner.Name] = $true
            }
            elseif ($file.StartsWith("Luma2/") -or $file.StartsWith("Source/External/") -or $file.StartsWith("Source/Shared/") -or $file.StartsWith(".github/")) {
                Write-Host "`"$file`" affects Luma v2 globally, building all Luma v2 projects"
                $selectedV2 = $null
                break
            }
        }
    }
}

# A selected project also builds the projects it depends on in the solution (the x64 SR Bridge Helper a game packages), even if the PR doesn't touch them
if ($null -ne $selected) {
    foreach ($m in [regex]::Matches($sln, '"\{([^}]+)\}"\s+ProjectSection\(ProjectDependencies\) = postProject(.*?)EndProjectSection', 'Singleline')) {
        if (-not $projects.ContainsKey($m.Groups[1].Value)) { continue }
        if (-not $selected[$projects[$m.Groups[1].Value].Name]) { continue }
        foreach ($dependency in [regex]::Matches($m.Groups[2].Value, '\{([^}]+)\} =')) {
            if ($projects.ContainsKey($dependency.Groups[1].Value)) {
                $selected[$projects[$dependency.Groups[1].Value].Name] = $true
            }
        }
    }
}

$include = @()
foreach ($config in "Development-Debug", "Development-Release", "Test-Release", "Publishing-Release") {
    foreach ($platform in "x64", "Win32") {
        $list = @($projects.Values | Where-Object { $_.Cells -contains "$config|$platform" -and ($null -eq $selected -or $selected[$_.Name]) } | Sort-Object Name)
        if ($list.Count -eq 0) { continue }
        $shards = if ($platform -eq "x64") { [Math]::Min($x64Shards, $list.Count) } else { 1 }
        for ($shard = 0; $shard -lt $shards; $shard++) {
            $part = @(for ($i = $shard; $i -lt $list.Count; $i += $shards) { $list[$i] })
            $include += [ordered]@{
                config   = $config
                platform = $platform
                shard    = "$($shard + 1)"
                projects = ($part.Name -join ';')
                paths    = ($part.Path -join ';')
            }
        }
    }
}

$includeV2 = @()
foreach ($config in "Development-Debug", "Development-Release", "Test-Release", "Publishing-Release") {
    $list = @($v2Projects | Where-Object { $null -eq $selectedV2 -or $selectedV2[$_.Name] } | Sort-Object Name)
    if ($list.Count -eq 0) { continue }
    $includeV2 += [ordered]@{
        config   = $config
        platform = "x64"
        projects = ($list.Name -join ';')
        paths    = ($list.Path -join ';')
    }
}

$scope = if ($null -eq $selected) { "everything" } elseif ($selected.Count -eq 0) { "none" } else { "only $($selected.Keys -join ', ')" }
Write-Host "Luma v1: building $scope in $($include.Count) cells"
foreach ($cell in $include) { Write-Host "  $($cell.config) $($cell.platform) #$($cell.shard): $($cell.projects)" }

$scopeV2 = if ($null -eq $selectedV2) { "everything" } elseif ($selectedV2.Count -eq 0) { "none" } else { "only $($selectedV2.Keys -join ', ')" }
Write-Host "Luma v2: building $scopeV2 in $($includeV2.Count) cells"
foreach ($cell in $includeV2) { Write-Host "  $($cell.config) $($cell.platform): $($cell.projects)" }

$matrix = ConvertTo-Json -Compress -Depth 3 @{ include = $include }
$matrixV2 = ConvertTo-Json -Compress -Depth 3 @{ include = $includeV2 }
if ($env:GITHUB_OUTPUT) {
    "matrix=$matrix" >> $env:GITHUB_OUTPUT
    "count=$($include.Count)" >> $env:GITHUB_OUTPUT
    "matrix_v2=$matrixV2" >> $env:GITHUB_OUTPUT
    "count_v2=$($includeV2.Count)" >> $env:GITHUB_OUTPUT
}
