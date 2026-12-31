# Puts Visual Studio's C++ tools on this PowerShell's PATH (any edition with them; dot-source it): vs_env.ps1 x86|x64
param([Parameter(Mandatory)][ValidateSet('x86', 'x64')][string]$Arch)
if ($env:VSCMD_ARG_TGT_ARCH -ne $Arch -or -not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    if ($env:VSCMD_ARG_TGT_ARCH) { throw "This prompt is set up for $env:VSCMD_ARG_TGT_ARCH: run it from a plain PowerShell." }
    $installerDir = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer"
    # Stray quotes in PATH entries break vcvars' batch parsing; VsDevCmd also needs vswhere on PATH.
    $env:Path = (($env:Path -split ';' | ForEach-Object { $_.Trim('"') } | Where-Object { $_ }) + $installerDir) -join ';'
    $vswhere = "$installerDir\vswhere.exe"
    if (-not (Test-Path $vswhere)) { throw 'Visual Studio (or its Build Tools) with the C++ tools is needed.' }
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vsPath) { throw 'No Visual Studio with the C++ tools found.' }
    Import-Module "$vsPath\Common7\Tools\Microsoft.VisualStudio.DevShell.dll"
    Enter-VsDevShell -VsInstallPath $vsPath -SkipAutomaticLocation -DevCmdArguments "-arch=$Arch -host_arch=x64" | Out-Null
}
