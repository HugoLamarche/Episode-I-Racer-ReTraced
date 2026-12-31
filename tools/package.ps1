# Makes the EP1ReTraced release: a folder (and a zip of it) to copy into the game's folder.
#   ddraw.dll                       the replacement DirectDraw the game loads (starts EP1ReTraced)
#   ep1-retraced\app\EP1ReTraced.exe         the path tracer, its DLLs (Streamline, DLSS) and shaders
#   ep1-retraced\app\data\*.txt, *.json the look settings (tracks' looks, the textures' materials)
# No game data: EP1ReTraced reads the game's own files where it is installed.
# Then the installer, EP1ReTraced-Setup-<version>.exe (installer\ep1retraced.iss, Inno Setup 6), when
# Inno Setup is installed (winget install JRSoftware.InnoSetup).
#   -Build: builds EP1ReTraced (release) and the DLL first.
#   -Out:   where to make it (default: dist, not in git).
#   -AllowDirty: make it with uncommitted changes anyway (a test build; its version says so).
param([switch]$Build, [string]$Out = "$PSScriptRoot\..\dist", [switch]$AllowDirty)
$ErrorActionPreference = 'Stop'

$tracer = [IO.Path]::GetFullPath("$PSScriptRoot\..")
# What ships is what is committed: the version names a commit, the data comes from the working tree.
$dirty = @(& git -C $tracer status --porcelain --untracked-files=no)
if ($dirty.Count -gt 0 -and -not $AllowDirty) {
    throw "uncommitted changes (commit them, or -AllowDirty for a test build):`n$($dirty -join "`n")"
}
$ddraw = "$PSScriptRoot\..\ddraw"
if ($Build) {
    if (Get-Process EP1ReTraced -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "$tracer\build\release\*" }) {
        throw 'The release EP1ReTraced is running (inside the game?): it cannot be rebuilt now.'
    }
    & powershell -NoProfile -ExecutionPolicy Bypass -File "$tracer\build.ps1"
    if ($LASTEXITCODE -ne 0) { throw 'EP1ReTraced did not build' }
    & powershell -NoProfile -ExecutionPolicy Bypass -File "$ddraw\build.ps1"
    if ($LASTEXITCODE -ne 0) { throw 'ddraw.dll did not build' }
}

$release = "$tracer\build\release"
foreach ($f in "$release\EP1ReTraced.exe", "$ddraw\build\ddraw.dll") {
    if (-not (Test-Path $f)) { throw "missing $f (build first, or -Build)" }
}

$root = Join-Path ([IO.Path]::GetFullPath($Out)) 'EP1ReTraced'
if (Test-Path $root) { Remove-Item $root -Recurse -Force }
$app = "$root\ep1-retraced\app"
New-Item -ItemType Directory -Force "$app\shaders", "$app\data" | Out-Null

Copy-Item "$ddraw\build\ddraw.dll" $root
# The game's controls for the EP1ReTraced Gamepad (separate triggers): a configuration of its own in its list.
$preset = "$root\data\config\EP1RETRACED PAD"
New-Item -ItemType Directory -Force $preset | Out-Null
Copy-Item "$PSScriptRoot\..\installer\config\EP1RETRACED PAD\*" $preset
Copy-Item "$release\EP1ReTraced.exe" $app
# Only the DLLs EP1ReTraced loads (CMakeLists' STREAMLINE_RUNTIME), not whatever else is in the build.
$cmake = [IO.File]::ReadAllText("$tracer\CMakeLists.txt")
if ($cmake -notmatch 'set\(STREAMLINE_RUNTIME([^)]*)\)') { throw 'no STREAMLINE_RUNTIME in CMakeLists.txt' }
foreach ($dll in $Matches[1] -split '\s+' | Where-Object { $_ }) { Copy-Item "$release\$dll" $app }
# Only the shaders CMakeLists builds (SHADER_ENTRIES, and the ray tracing pipeline's pathtraceSer), not
# others left in the build folder by older versions.
if ($cmake -notmatch 'set\(SHADER_ENTRIES([^)]*)\)') { throw 'no SHADER_ENTRIES in CMakeLists.txt' }
$shaders = @($Matches[1] -split '\s+' | Where-Object { $_ } | ForEach-Object { ($_ -split ':')[0] }) + 'pathtraceSer'
foreach ($name in $shaders) { Copy-Item "$release\shaders\$name.spv" "$app\shaders" }
Copy-Item "$tracer\data\*.txt", "$tracer\data\*.json" "$app\data"

# The licences of what EP1ReTraced is built with and ships, from each one's own licence file, in one text beside it.
$deps = "$release\_deps"
$streamline = "$tracer\external\streamline"
$notices = @(
    @('SDL3 (zlib)', "$deps\sdl3-src\LICENSE.txt"),
    @('Dear ImGui (MIT)', "$deps\imgui-src\LICENSE.txt"),
    @('Vulkan Memory Allocator (MIT)', "$deps\vulkanmemoryallocator-src\LICENSE.txt"),
    @('vk-bootstrap (MIT)', "$deps\vk_bootstrap-src\LICENSE.txt"),
    @('volk (MIT)', "$deps\volk-src\LICENSE.md"),
    @('NVIDIA Streamline (MIT)', "$streamline\license.txt"),
    @('NVIDIA Streamline: its third-party components', "$streamline\3rd-party-licenses.md"),
    @('NVIDIA DLSS (nvngx_dlss*.dll)', "$streamline\bin\x64\nvngx_dlss.license.txt"),
    @('NVIDIA Reflex (NvLowLatencyVk.dll)', "$streamline\bin\x64\reflex.license.txt"))
$text = [Text.StringBuilder]::new()
[void]$text.AppendLine('EP1ReTraced: the licences of the software EP1ReTraced is built with and ships with it.')
[void]$text.AppendLine('NVIDIA, the NVIDIA logo, DLSS, GeForce RTX and NVIDIA Reflex are trademarks and/or registered')
[void]$text.AppendLine('trademarks of NVIDIA Corporation in the U.S. and other countries.')
foreach ($n in $notices) {
    if (-not (Test-Path $n[1])) { throw "missing the licence of $($n[0]): $($n[1]) (build first)" }
    [void]$text.AppendLine("`r`n`r`n==== $($n[0]) ====`r`n")
    [void]$text.AppendLine([IO.File]::ReadAllText($n[1]).Trim())
}
[IO.File]::WriteAllText("$app\THIRD-PARTY-NOTICES.txt", $text.ToString())

# The README installed: README.md's introduction and its sections for players, its Markdown made plain text.
$want = @('Requirements', 'In the game', 'Controllers', 'If it runs slowly', 'If something is wrong', 'EP1ReTraced on its own', 'Legal')
$readme = [Collections.Generic.List[string]]::new()
$keep = $true # (the introduction, up to the first heading after the title)
$first = $true
foreach ($line in [IO.File]::ReadAllLines("$tracer\README.md")) {
    if ($line -match '^(#+)\s+(.*)$') {
        $title = $Matches[2]
        if ($first) { $first = $false; $readme.Add($title); $readme.Add('=' * $title.Length); continue }
        $keep = $want -contains $title
        if ($keep) { $readme.Add(''); $readme.Add($title); $readme.Add('-' * $title.Length) }
        continue
    }
    if (-not $keep) { continue }
    if ($line -match '^\[?!\[') { continue } # (a picture)
    if ($line -match '^\|[\s:-]+\|') { continue } # (a table's separator row)
    if ($line -match '^\|(.*)\|\s*$') {
        $cells = $Matches[1] -split '\|' | ForEach-Object { $_.Trim() }
        $line = '  ' + $cells[0] + ': ' + (($cells | Select-Object -Skip 1) -join ' | ')
    }
    $line = $line -replace '`', '' -replace '\*\*', '' -replace '(?<![\w*])\*(?!\s)([^*]+)\*', '$1' -replace '\[([^\]]+)\]\([^)]+\)', '$1'
    $readme.Add($line)
}
# (in ep1-retraced, under their own names: the game has a README.TXT and a License.txt in its folder)
[IO.File]::WriteAllLines("$root\ep1-retraced\EP1ReTraced README.txt", [string[]]$readme, [Text.UTF8Encoding]::new($true))
Copy-Item "$tracer\LICENSE" "$root\ep1-retraced\EP1ReTraced LICENSE.txt" # (EP1ReTraced's own: MIT)

$version = & "$PSScriptRoot\version.ps1" -Installer
$zip = "$([IO.Path]::GetFullPath($Out))\EP1ReTraced-$version.zip"
Get-ChildItem "$([IO.Path]::GetFullPath($Out))\EP1ReTraced*.zip" -ErrorAction SilentlyContinue | Remove-Item -Force
Compress-Archive -Path "$root\*" -DestinationPath $zip
$size = (Get-ChildItem $root -Recurse -File | Measure-Object Length -Sum).Sum / 1MB
"Made $root ($([math]::Round($size, 1)) MB) and $zip"

# The installer. Its look settings lines: a file the user edited is kept (the new one beside it
# as .new), else replaced (ep1retraced.iss's DataEdited / DataReplace).
$iscc = @((Get-Command iscc.exe -ErrorAction SilentlyContinue).Source,
          "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe",
          "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe") | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
if (-not $iscc) { 'No Inno Setup (winget install JRSoftware.InnoSetup): no installer made'; return }
$dist = [IO.Path]::GetFullPath($Out)
$lines = foreach ($f in Get-ChildItem "$app\data" -File) {
    $src = "Source: `"{#Dist}\EP1ReTraced\ep1-retraced\app\data\$($f.Name)`"; DestDir: `"{app}\ep1-retraced\app\data`""
    "$src; DestName: `"$($f.Name).new`"; Flags: ignoreversion uninsneveruninstall; Check: DataEdited('$($f.Name)')"
    "$src; Flags: ignoreversion uninsneveruninstall; Check: DataReplace('$($f.Name)')"
}
[IO.File]::WriteAllLines("$dist\data_files.iss", [string[]]$lines)
Get-ChildItem "$dist\EP1ReTraced-Setup-*.exe" -ErrorAction SilentlyContinue | Remove-Item -Force
& $iscc /Q "/DDist=$dist" "/DAppVersion=$version" "$PSScriptRoot\..\installer\ep1retraced.iss"
if ($LASTEXITCODE -ne 0) { throw 'the installer did not build' }
$setup = Get-Item "$dist\EP1ReTraced-Setup-$version.exe"
"Made $($setup.FullName) ($([math]::Round($setup.Length / 1MB, 1)) MB)"

# The files' SHA-256 (they are not signed: published with the release, to check a download against).
$sums = foreach ($f in @($setup.FullName, $zip, "$root\ddraw.dll", "$app\EP1ReTraced.exe")) {
    "$((Get-FileHash -Algorithm SHA256 $f).Hash.ToLower())  $([IO.Path]::GetFileName($f))"
}
[IO.File]::WriteAllLines("$dist\SHA256SUMS.txt", [string[]]$sums)
"Made $dist\SHA256SUMS.txt"
