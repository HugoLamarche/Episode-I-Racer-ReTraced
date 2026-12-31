# The version of the code being built. A commit with a version tag (v1.0.0): "1.0.0 (hash)", its installer "1.0.0".
# Any other: the last commit's date and hash (YYYY.MM.DD-hash), the installer's the same. "-dirty" after it when
# tracked files have uncommitted changes.
#   -Out <file>   writes a C header with it, only when it changes (no needless rebuilds): for CMakeLists.txt
#                 (EP1ReTraced) and ddraw\build.ps1 (the DLL)
#   -Installer    gives the installer's: for package.ps1
param([string]$Out, [switch]$Installer)
$ErrorActionPreference = 'Stop'
$repo = [IO.Path]::GetFullPath("$PSScriptRoot\..")
$version = $short = 'unknown'
$numbers = '0,0,0,0'
# git: on PATH, else where Git for Windows puts it (the build scripts narrow PATH; this may run as a
# 32-bit PowerShell, whose ProgramFiles is the x86 one: ProgramW6432 the 64-bit one).
$git = @((Get-Command git.exe -ErrorAction SilentlyContinue).Source,
         "$env:ProgramW6432\Git\cmd\git.exe", "$env:ProgramFiles\Git\cmd\git.exe",
         "$env:LOCALAPPDATA\Programs\Git\cmd\git.exe") | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
$ErrorActionPreference = 'Continue' # (git's warnings on stderr are not failures; PowerShell 5.1 would stop on them)
try {
    $v = & $git -C $repo log -1 --format=%cd-%h --date=format:%Y.%m.%d 2>$null
    if ($LASTEXITCODE -eq 0 -and $v) {
        $version = $short = $v.Trim()
        # (several: the one GitHub is building, else a final version before its previews)
        $tags = @(& $git -C $repo tag --points-at HEAD --sort=-version:refname 2>$null) -match '^v[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.]+)?$'
        $tag = @($tags -eq $env:GITHUB_REF_NAME) + @($tags -notmatch '-') + $tags | Select-Object -First 1
        $dirty = if (@(& $git -C $repo status --porcelain --untracked-files=no 2>$null).Count -gt 0) { '-dirty' } else { '' }
        if ($tag) {
            $short = $tag.Substring(1)
            $version = "$short ($($v.Trim().Split('-')[1])$dirty)"
        } else { $version += $dirty }
        $short += $dirty
        $d = $short.Split('-')[0].Split('.')
        $numbers = "$([int]$d[0]),$([int]$d[1]),$([int]$d[2]),0"
    }
} catch { Write-Host "version: $_" }
if ($version -eq 'unknown') { Write-Host "version: unknown (git: '$git', exit code $LASTEXITCODE)" }
if ($Installer) { return $short }
$text = "// Made by tools\version.ps1 at build time: do not edit.`r`n" +
        "#define EP1RETRACED_VERSION `"$version`"`r`n" +
        "#define EP1RETRACED_VERSION_NUMBERS $numbers`r`n"
$old = if (Test-Path $Out) { [IO.File]::ReadAllText($Out) } else { '' }
if ($old -ne $text) {
    New-Item -ItemType Directory -Force (Split-Path $Out) | Out-Null
    [IO.File]::WriteAllText($Out, $text)
}
