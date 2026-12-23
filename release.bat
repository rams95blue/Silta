@echo off
rem Double-click to release. Options pass through, e.g.:  release.bat -DryRun
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0release.ps1" %*
echo.
pause
