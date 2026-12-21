@echo off
setlocal
set "MOKZ_CFG_SCRIPT=%~dp0configure.ps1"
if not exist "%MOKZ_CFG_SCRIPT%" (
    echo [ERROR] "%MOKZ_CFG_SCRIPT%" was not found.
    pause
    exit /b 1
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%MOKZ_CFG_SCRIPT%"
exit /b %errorlevel%
