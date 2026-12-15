@echo off
setlocal
for %%I in ("%~dp0..\..\..") do set "BRIDGE_ROOT=%%~fI"
set "OUT=%BRIDGE_ROOT%\target\bridge\zzz"
if defined PUDDING_BUILD_OUTPUT set "OUT=%PUDDING_BUILD_OUTPUT%"
set "TEMP=%BRIDGE_ROOT%\target\tmp"
if defined PUDDING_BUILD_TMP set "TEMP=%PUDDING_BUILD_TMP%"
set "TMP=%TEMP%"
set "TMPDIR=%TEMP%"
if not exist "%TEMP%" mkdir "%TEMP%"
if not exist "%OUT%" mkdir "%OUT%"
cargo build --release --locked --manifest-path "%~dp0Cargo.toml" --target-dir "%BRIDGE_ROOT%\target\provider"
if errorlevel 1 exit /b 1
copy /y "%BRIDGE_ROOT%\target\provider\release\pudding-zzz-provider.exe" "%OUT%\pudding-zzz-provider.exe" >nul
if errorlevel 1 exit /b 1
exit /b 0
