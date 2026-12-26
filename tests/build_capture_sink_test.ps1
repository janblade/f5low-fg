# Builds tests\capture_sink_test.cpp into build\ and runs its host part (the sink's capture mode on a WARP device with a fake library:
# no GPU, no vendor file); throws if it fails. -NoRun only builds (for the --gpu part, see the top of the .cpp).
# Headers as build.ps1: -XessInc / F5LOW_XESS_INC / ..\OptiScaler-NR, and -StreamlineInc / F5LOW_STREAMLINE_INC likewise.
param([string]$XessInc = '', [string]$StreamlineInc = '', [string]$VsPath = 'D:\DEV\VS2022', [switch]$NoRun)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$out = Join-Path $root 'build'
New-Item -ItemType Directory -Force $out | Out-Null
$inc = @($XessInc, $env:F5LOW_XESS_INC, (Join-Path $root '..\OptiScaler-NR\external\xess\inc\xess_fg')) |
    Where-Object { $_ -and (Test-Path (Join-Path $_ 'xefg_swapchain.h')) } | Select-Object -First 1
if (-not $inc) { throw 'XeSS-FG SDK headers not found (-XessInc, F5LOW_XESS_INC or ..\OptiScaler-NR)' }
$inc = Resolve-Path $inc
$slInc = @($StreamlineInc, $env:F5LOW_STREAMLINE_INC, (Join-Path $root '..\OptiScaler-NR\external\streamline')) |
    Where-Object { $_ -and (Test-Path (Join-Path $_ 'sl.h')) } | Select-Object -First 1
if (-not $slInc) { throw 'Streamline SDK headers not found (-StreamlineInc, F5LOW_STREAMLINE_INC or ..\OptiScaler-NR\external\streamline)' }
$slInc = Resolve-Path $slInc
$vcvars = Join-Path $VsPath 'VC\Auxiliary\Build\vcvars64.bat'
$cmd = @"
@echo off
cd /d "$out"
set "PATH=C:\Program Files (x86)\Microsoft Visual Studio\Installer;%PATH%"
call "$vcvars" >nul
cl /nologo /std:c++20 /EHsc /W4 /O2 /MT /DNDEBUG /DF5LOW_FRAMES_EXPORTS /I"$inc" /I"$slInc" /Fe:capture_sink_test.exe "$root\tests\capture_sink_test.cpp" /link d3d12.lib dxgi.lib user32.lib > _build_cs.log 2>&1
"@
Set-Content -Path (Join-Path $out '_build_cs.bat') -Value $cmd -Encoding ascii
Remove-Item (Join-Path $out 'capture_sink_test.exe') -ErrorAction SilentlyContinue
cmd /c (Join-Path $out '_build_cs.bat')
Get-Content (Join-Path $out '_build_cs.log') | Select-String -Pattern 'error|warning' | ForEach-Object { $_.Line }
Remove-Item (Join-Path $out '_build_cs.bat'), (Join-Path $out '_build_cs.log'), (Join-Path $out 'capture_sink_test.obj') -ErrorAction SilentlyContinue
if (-not (Test-Path (Join-Path $out 'capture_sink_test.exe'))) { throw 'capture_sink_test build failed' }
if ($NoRun) { return }
& (Join-Path $out 'capture_sink_test.exe')
if ($LASTEXITCODE -ne 0) { throw 'capture_sink_test failed' }
