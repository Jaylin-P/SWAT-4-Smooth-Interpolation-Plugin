# Build script for Swat4Smooth (32-bit x86 Windows ddraw.dll prediction error smoothing plugin)
# Requires Zig (`zig c++`) or Python ziglang (`python -m ziglang c++`)
param(
    [string]$PythonExe = "",
    [string]$ZigCmd = "zig",
    [string]$OutDll = ""
)
$ErrorActionPreference = "Stop"
$srcDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$outDir = Split-Path -Parent $srcDir
$dllOut = if ($OutDll) { $OutDll } else { Join-Path $outDir "ddraw.dll" }

$argsList = @(
    "c++", "-target", "x86-windows.win7-gnu", "-mstackrealign", "-masm=intel",
    "-std=c++17", "-O2", "-fno-exceptions", "-fno-rtti",
    "-ffunction-sections", "-fdata-sections",
    "-Wall", "-Wextra", "-shared", "-s", "-Wl,--gc-sections",
    (Join-Path $srcDir "ddraw.def"),
    (Join-Path $srcDir "config.cpp"),
    (Join-Path $srcDir "smooth_hook.cpp"),
    (Join-Path $srcDir "ddraw_proxy.cpp"),
    "-o", $dllOut,
    "-luser32"
)

if ($PythonExe) {
    & $PythonExe -B -m ziglang @argsList
} else {
    & $ZigCmd @argsList
}
if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE" }
$dllFolder = Split-Path -Parent $dllOut
Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $dllFolder "*.lib"), (Join-Path $dllFolder "*.pdb"), (Join-Path $dllFolder "*.exp")
Write-Host "Built $dllOut successfully ($( (Get-Item $dllOut).Length ) bytes)"
