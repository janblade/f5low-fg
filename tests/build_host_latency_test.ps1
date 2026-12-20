# Builds tests\host_latency_test.exe into build\ (host-only: the input latency number of src\host_latency.h) and runs it; throws if it fails.
param([string]$VsPath = 'D:\DEV\VS2022')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$out = Join-Path $root 'build'
New-Item -ItemType Directory -Force $out | Out-Null
$vcvars = Join-Path $VsPath 'VC\Auxiliary\Build\vcvars64.bat'
$cmd = @"
@echo off
cd /d "$out"
set "PATH=C:\Program Files (x86)\Microsoft Visual Studio\Installer;%PATH%"
call "$vcvars" >nul
cl /nologo /std:c++20 /EHsc /W4 /O2 /MT /Fe:host_latency_test.exe "$root\tests\host_latency_test.cpp" > _build_hl.log 2>&1
"@
Set-Content -Path (Join-Path $out '_build_hl.bat') -Value $cmd -Encoding ascii
Remove-Item (Join-Path $out 'host_latency_test.exe') -ErrorAction SilentlyContinue
cmd /c (Join-Path $out '_build_hl.bat')
Get-Content (Join-Path $out '_build_hl.log') | Select-String -Pattern 'error|warning' | ForEach-Object { $_.Line }
Remove-Item (Join-Path $out '_build_hl.bat'), (Join-Path $out '_build_hl.log'), (Join-Path $out 'host_latency_test.obj') -ErrorAction SilentlyContinue
if (-not (Test-Path (Join-Path $out 'host_latency_test.exe'))) { throw 'host_latency_test build failed' }
& (Join-Path $out 'host_latency_test.exe')
if ($LASTEXITCODE -ne 0) { throw 'host_latency_test failed' }
