@echo off
setlocal
cd /d "%~dp0"

REM Check admin rights; if not elevated, relaunch as administrator
net session >nul 2>&1
if %errorlevel% neq 0 (
    echo Requesting administrator privileges...
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)

echo ============================================================
echo    FrameDropTracer - Frame Drop Troubleshooting Tool
echo ------------------------------------------------------------
echo    Press F8  to mark a stutter moment
echo    Press F12 to stop and show the summary
echo ============================================================
echo.

FrameDropTracer.exe --output "%~dp0logs"

echo.
echo [Done] Data saved to: %~dp0logs
echo If Python is available, run:  python analyze.py "%~dp0logs\<timestamp folder>"
echo.
pause
