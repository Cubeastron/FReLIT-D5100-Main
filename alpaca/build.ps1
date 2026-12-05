param(
    [string]$OutExe = ""
)
$ErrorActionPreference = "Stop"
$alpacaDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$rootDir   = Split-Path -Parent $alpacaDir
$libDir    = Join-Path $alpacaDir "lib"
$binDir    = Join-Path $alpacaDir "bin"
New-Item -ItemType Directory -Force -Path $binDir | Out-Null

if (-not $OutExe) { $OutExe = Join-Path $binDir "VirtualCmosAlpaca.exe" }
$csc = Join-Path $env:WINDIR "Microsoft.NET\Framework\v4.0.30319\csc.exe"
if (-not (Test-Path $csc)) { throw "Built-in .NET 4.0 x86 csc.exe not found at $csc" }

$apiDll   = Join-Path $libDir "Interop.PortableDeviceApiLib.dll"
$typesDll = Join-Path $libDir "Interop.PortableDeviceTypesLib.dll"
if (-not (Test-Path $apiDll) -or -not (Test-Path $typesDll)) {
    throw "Missing Windows WPD interop DLLs in $libDir"
}

Copy-Item -Force $apiDll   (Join-Path $binDir "Interop.PortableDeviceApiLib.dll")
Copy-Item -Force $typesDll (Join-Path $binDir "Interop.PortableDeviceTypesLib.dll")

$payloadBuilder = Join-Path $rootDir "firmware\build_payload.py"
$payloadPath = Join-Path $binDir "vcmos_d5100_main_raw14.bin"
& python -B $payloadBuilder --main-only --output $payloadPath
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$src = Join-Path $alpacaDir "VirtualCmosAlpaca.cs"
& $csc /nologo /platform:x86 /optimize+ `
    "/out:$OutExe" `
    "/reference:$apiDll" `
    "/reference:$typesDll" `
    /reference:System.Web.Extensions.dll `
    $src
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Write-Host "Built $OutExe successfully."
