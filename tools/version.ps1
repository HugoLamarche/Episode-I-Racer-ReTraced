# Writes a C header with the version of the code being built: the last commit's date and hash
# (YYYY.MM.DD-hash, "-dirty" after it when tracked files have uncommitted changes), the same as the
# installer's. The header is rewritten only when the version changes (no needless rebuilds).
# Used by CMakeLists.txt (EP1ReTraced) and ddraw\build.ps1 (the DLL).
param([Parameter(Mandatory)][string]$Out)
$ErrorActionPreference = 'Stop'
$repo = [IO.Path]::GetFullPath("$PSScriptRoot\..")
$version = 'unknown'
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
        $version = $v.Trim()
        $dirty = @(& $git -C $repo status --porcelain --untracked-files=no 2>$null)
        if ($dirty.Count -gt 0) { $version += '-dirty' }
        $d = $version.Split('-')[0].Split('.')
        $numbers = "$([int]$d[0]),$([int]$d[1]),$([int]$d[2]),0"
    }
} catch { Write-Host "version: $_" }
if ($version -eq 'unknown') { Write-Host "version: unknown (git: '$git', exit code $LASTEXITCODE)" }
$text = "// Made by tools\version.ps1 at build time: do not edit.`r`n" +
        "#define EP1RETRACED_VERSION `"$version`"`r`n" +
        "#define EP1RETRACED_VERSION_NUMBERS $numbers`r`n"
$old = if (Test-Path $Out) { [IO.File]::ReadAllText($Out) } else { '' }
if ($old -ne $text) {
    New-Item -ItemType Directory -Force (Split-Path $Out) | Out-Null
    [IO.File]::WriteAllText($Out, $text)
}
