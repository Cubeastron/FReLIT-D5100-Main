param(
    [string]$OutZip = ""
)

$ErrorActionPreference = "Stop"
$rootDir = Split-Path -Parent $PSScriptRoot
$binDir = Join-Path $PSScriptRoot "bin"
if (-not $OutZip) { $OutZip = Join-Path $binDir "FReLIT-D5100-Main-Windows.zip" }

& (Join-Path $PSScriptRoot "build.ps1")
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$releaseFiles = @(
    (Join-Path $binDir "VirtualCmosAlpaca.exe")
    (Join-Path $binDir "Interop.PortableDeviceApiLib.dll")
    (Join-Path $binDir "Interop.PortableDeviceTypesLib.dll")
    (Join-Path $binDir "vcmos_d5100_main_raw14.bin")
    (Join-Path $PSScriptRoot "QuickStart-Windows.txt")
    (Join-Path $rootDir "LICENSE")
)
Compress-Archive -LiteralPath $releaseFiles -DestinationPath $OutZip -Force
Write-Host "Packaged $OutZip."
