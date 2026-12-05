@echo off
rem DSH-Proxy entry point. Double-click to launch.
rem All arguments are forwarded to src\launcher.ps1 (-DryRun / -Config / -Port ...).
setlocal
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0src\launcher.ps1" %*
set RC=%ERRORLEVEL%
if not "%RC%"=="0" (
  echo.
  echo [exit %RC%] press any key to close...
  pause >nul
)
exit /b %RC%
