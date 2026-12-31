# The tests of damaged captures, with the compiler's memory checker, into build\fuzz\: tests\build.ps1 x86, then x64
# (a PowerShell each). Then, there: fuzz32.exe / fuzz64.exe <a capture> <seed> <how many> <a scratch file>
param([Parameter(Mandatory)][ValidateSet('x86', 'x64')][string]$Arch)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\..\tools\vs_env.ps1" $Arch
$root = [IO.Path]::GetFullPath("$PSScriptRoot\..")
$out = "$root\build\fuzz"
New-Item -ItemType Directory -Force "$out\$Arch" | Out-Null
$flags = @('/nologo', '/O2', '/Zi', '/MD', '/EHsc', '/fsanitize=address', '/W0', '/D_CRT_SECURE_NO_WARNINGS', '/DNOMINMAX', '/MP',
           "/I$root\src", "/I$root\ddraw\build", "/Fo$out\$Arch\", "/Fd$out\$Arch\")
if ($Arch -eq 'x86') {
    & "$root\tools\version.ps1" -Out "$root\ddraw\build\ep1retraced_version.h"
    $src = (Get-Item "$root\ddraw\src\*.cpp" | Where-Object Name -ne 'replay.cpp').FullName # (the test includes that one)
    cl @flags /std:c++17 "/Fe$out\fuzz32.exe" "$root\tests\fuzz_replay32.cpp" $src /link /LARGEADDRESSAWARE d3d11.lib dxgi.lib d3dcompiler.lib `
        dxguid.lib user32.lib gdi32.lib cabinet.lib advapi32.lib ole32.lib
} else {
    cl @flags /std:c++20 "/Fe$out\fuzz64.exe" "$root\tests\fuzz_replay64.cpp" "$root\src\swe1r_replay.cpp" /link cabinet.lib
}
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$dll = if ($Arch -eq 'x86') { 'clang_rt.asan_dynamic-i386.dll' } else { 'clang_rt.asan_dynamic-x86_64.dll' }
Copy-Item (Join-Path (Split-Path (Get-Command cl.exe).Source) $dll) $out
"built $out"
