# Configures and builds EP1ReTraced from a plain PowerShell (no Developer Prompt needed).
# Usage: .\build.ps1 [-Config Debug|Release] [-Run]
param(
    [ValidateSet('Debug', 'Release', 'RelWithDebInfo')] [string]$Config = 'Release',
    [switch]$Run
)
$ErrorActionPreference = 'Stop'

if (-not $env:VULKAN_SDK) { $env:VULKAN_SDK = [Environment]::GetEnvironmentVariable('VULKAN_SDK', 'Machine') }
if (-not $env:VULKAN_SDK) { throw 'Vulkan SDK not found (VULKAN_SDK is not set).' }

. "$PSScriptRoot\tools\vs_env.ps1" x64

$buildDir = Join-Path $PSScriptRoot "build/$($Config.ToLower())"
cmake -S $PSScriptRoot -B $buildDir -G Ninja "-DCMAKE_BUILD_TYPE=$Config"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
cmake --build $buildDir
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

if ($Run) { & (Join-Path $buildDir 'EP1ReTraced.exe') }
