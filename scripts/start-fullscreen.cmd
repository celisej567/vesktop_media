@echo off
setlocal
title Vesktop - Fullscreen capture test
echo Requirements: Windows 10 2004+ or Windows 11 x64, Direct3D 9 and 11, Windows PowerShell 5.1.
echo Extract the entire ZIP first. Node.js and the test app are included.
echo The local test captures your screen and a test window. No upload.
echo Screen resolution will change temporarily. Keep focus for about one minute. Do not Alt+Tab.
echo.
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\test-fullscreen.ps1" -Module "%~dp0bin\vesktop_media.node" -Electron "%~dp0bin\node.exe" -Application "%~dp0bin\fullscreen.exe"
set "result=%errorlevel%"
if "%result%"=="0" (echo PASS - all available checks completed.) else (echo ERROR - exit code %result%. See details above.)
pause
exit /b %result%
