@echo off
setlocal
set "MOKZ_CFG_SCRIPT=%~dp0configure.ps1"
if not exist "%MOKZ_CFG_SCRIPT%" (
    echo [ERROR] "%MOKZ_CFG_SCRIPT%" was not found.
    pause
    exit /b 1
)
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%MOKZ_CFG_SCRIPT%"
exit /b %errorlevel%
