# Downloads the NVIDIA Streamline SDK (DLSS Super Resolution / Ray Reconstruction /
# Frame Generation, Reflex) into external/streamline. The SDK is licensed under the
# NVIDIA RTX SDKs license (see external/streamline/license.txt after download).
# Only this exact file is taken: its SHA-256 as GitHub publishes it for the release (change both together).
$Version = '2.14.16'
$Sha256 = '32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b'
$ErrorActionPreference = 'Stop'

$root = Split-Path $PSScriptRoot
$dest = Join-Path $root 'external/streamline'
if (Test-Path (Join-Path $dest 'include/sl.h')) { "Streamline already present in $dest"; exit 0 }

$zip = Join-Path $env:TEMP "streamline-sdk-v$Version.zip"
$url = "https://github.com/NVIDIA-RTX/Streamline/releases/download/v$Version/streamline-sdk-v$Version.zip"
if (-not (Test-Path $zip)) {
    "Downloading $url"
    $ProgressPreference = 'SilentlyContinue'
    Invoke-WebRequest $url -OutFile $zip
}
$actual = (Get-FileHash $zip -Algorithm SHA256).Hash
if ($actual -ne $Sha256) { throw "$zip is not the expected file (SHA-256 $actual). Delete it and try again." }
$staging = Join-Path $env:TEMP "streamline-sdk-v$Version"
if (Test-Path $staging) { Remove-Item $staging -Recurse -Force }
Expand-Archive $zip $staging
# The archive may contain a single top-level folder.
$content = Get-ChildItem $staging
$source = if ($content.Count -eq 1 -and $content[0].PSIsContainer) { $content[0].FullName } else { $staging }
New-Item -ItemType Directory -Force (Split-Path $dest) | Out-Null
Move-Item $source $dest
"Streamline $Version extracted to $dest"
