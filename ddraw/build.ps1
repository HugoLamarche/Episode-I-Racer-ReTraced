# Builds the replacement ddraw.dll (32-bit, like the game) into ddraw\build\, from a plain PowerShell.
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\..\tools\vs_env.ps1" x86
$out = "$PSScriptRoot\build"
New-Item -ItemType Directory -Force $out | Out-Null
# The version (the last commit's date and hash) for its Properties and its log.
& "$PSScriptRoot\..\tools\version.ps1" -Out "$out\ep1retraced_version.h"
Push-Location $PSScriptRoot
try {
    rc /nologo "/I$out" "/fo$out\ddraw.res" src\ddraw.rc
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    # (..\src: swe1r_picture.h and the others it shares with the path tracer)
    cl /nologo /std:c++17 /O2 /MT /W3 /EHsc /D_CRT_SECURE_NO_WARNINGS "/I$out" "/I..\src" "/Fo$out\" (Get-Item src\*.cpp).FullName "$out\ddraw.res" `
        /LD "/Fe$out\ddraw.dll" /link /DEF:ddraw.def d3d11.lib dxgi.lib d3dcompiler.lib dxguid.lib user32.lib gdi32.lib cabinet.lib
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} finally { Pop-Location }
"built $out\ddraw.dll"
