# Builds build\pack_ui_test.exe (the UI composition inputs of the i0 pack: the ui / backbuffer roles, the ui_mode
# patch and the blend dispatch's slot rebinding; host only) and runs it; throws if it fails. With a libxess_fg.dll
# and build\f5low.dll it also checks the FULL pack: build\pack_ui_test.exe <root> <libxess_fg.dll> <f5low.dll>.
# Visual Studio as build.ps1: -VsPath.
param([string]$VsPath = 'D:\DEV\VS2022')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$out = Join-Path $root 'build'
New-Item -ItemType Directory -Force $out | Out-Null
$vcvars = Join-Path $VsPath 'VC\Auxiliary\Build\vcvars64.bat'
$zstd = Join-Path $root 'third_party\zstd'
$src = Join-Path $root 'src'
$cmd = @"
@echo off
cd /d "$out"
set "PATH=C:\Program Files (x86)\Microsoft Visual Studio\Installer;%PATH%"
call "$vcvars" >nul
cl /nologo /c /TC /w /O2 /MT /DNDEBUG /Fo_zstd_put.obj "$zstd\zstddeclib.c" > _build_put.log 2>&1
cl /nologo /std:c++20 /EHsc /W4 /O2 /MT /DNDEBUG /I"$zstd" /c "$root\tests\pack_ui_test.cpp" /Fo:pack_ui_test.obj >> _build_put.log 2>&1
cl /nologo /std:c++20 /EHsc /W4 /O2 /MT /DNDEBUG /I"$zstd" /c "$src\pack_build.cpp" /Fo:pack_build.obj >> _build_put.log 2>&1
cl /nologo /std:c++20 /EHsc /W4 /O2 /MT /DNDEBUG /I"$zstd" /c "$src\intel_file_source.cpp" /Fo:intel_file_source.obj >> _build_put.log 2>&1
cl /nologo /std:c++20 /EHsc /W4 /O2 /MT /DNDEBUG /I"$zstd" /c "$src\intel_modules.cpp" /Fo:intel_modules.obj >> _build_put.log 2>&1
cl /nologo /std:c++20 pack_ui_test.obj pack_build.obj intel_file_source.obj intel_modules.obj _zstd_put.obj /link /OUT:pack_ui_test.exe >> _build_put.log 2>&1
"@
Set-Content -Path (Join-Path $out '_build_put.bat') -Value $cmd -Encoding ascii
Remove-Item (Join-Path $out 'pack_ui_test.exe') -ErrorAction SilentlyContinue
cmd /c (Join-Path $out '_build_put.bat')
Get-Content (Join-Path $out '_build_put.log') | Select-String -Pattern 'error|warning' | ForEach-Object { $_.Line }
if (-not (Test-Path (Join-Path $out 'pack_ui_test.exe'))) { Write-Host "pack_ui_test build log kept: $(Join-Path $out '_build_put.log')"; throw 'pack_ui_test build failed' }
Remove-Item (Join-Path $out '_build_put.bat'), (Join-Path $out '_build_put.log'), (Join-Path $out '_zstd_put.obj'), (Join-Path $out 'pack_ui_test.obj'), (Join-Path $out 'pack_build.obj'), (Join-Path $out 'intel_file_source.obj'), (Join-Path $out 'intel_modules.obj') -ErrorAction SilentlyContinue
if (-not (Test-Path (Join-Path $out 'pack_ui_test.exe'))) { throw 'pack_ui_test build failed' }
& (Join-Path $out 'pack_ui_test.exe') $root
if ($LASTEXITCODE -ne 0) { throw 'pack_ui_test failed' }