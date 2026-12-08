@echo off
REM Double-click launcher for rhyoblox. Runs the self-updating PowerShell
REM launcher sitting next to this file. Pass a place id as the first argument:
REM   rhyoblox.bat 189707
setlocal
set "PLACE=%~1"
if "%PLACE%"=="" (
  powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0rhyoblox.ps1"
) else (
  powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0rhyoblox.ps1" -PlaceId "%PLACE%"
)
echo.
pause
