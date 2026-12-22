@echo off
setlocal
set "MOKZ_SCRIPT=%~dp0bin\uninstall.ps1"
if not exist "%MOKZ_SCRIPT%" (
    echo [ERROR] "%MOKZ_SCRIPT%" was not found.
    echo Please extract the entire ZIP archive before running uninstall.bat.
    pause
    exit /b 1
)
"%SystemRoot%\System32\net.exe" session >nul 2>&1
if %errorlevel% neq 0 (
    "%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -Command "$s = $env:MOKZ_SCRIPT; $psExe = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'; $p = Start-Process -FilePath $psExe -ArgumentList ('-NoProfile -ExecutionPolicy Bypass -File \"' + $s + '\" -PauseOnExit') -Verb RunAs -Wait -PassThru; if ($null -eq $p) { exit 1 }; exit ([int]$p.ExitCode)"
    exit /b %errorlevel%
)
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%MOKZ_SCRIPT%" -PauseOnExit
exit /b %errorlevel%
