@echo off
setlocal
set "MOKZ_SCRIPT=%~dp0bin\install.ps1"
if not exist "%MOKZ_SCRIPT%" (
    echo [ERROR] "%MOKZ_SCRIPT%" was not found.
    echo Please extract the entire ZIP archive before running install.bat.
    pause
    exit /b 1
)
net session >nul 2>&1
if %errorlevel% neq 0 (
    powershell -NoProfile -ExecutionPolicy Bypass -Command "$s = $env:MOKZ_SCRIPT; $p = Start-Process -FilePath 'powershell.exe' -ArgumentList ('-NoProfile -ExecutionPolicy Bypass -File \"' + $s + '\" -PauseOnExit') -Verb RunAs -Wait -PassThru; if ($p -and $p.ExitCode -eq 0) { try { if (Get-Command Set-WinDefaultInputMethodOverride -ErrorAction SilentlyContinue) { Set-WinDefaultInputMethodOverride -InputTip '0411:{7E4A6F10-3C8B-4D2E-9A51-8F2C4D7E1001}{7E4A6F10-3C8B-4D2E-9A51-8F2C4D7E1002}' -ErrorAction Stop } } catch { Write-Warning ('Failed to set default input method override: ' + $_.Exception.Message) } }; exit ($p.ExitCode)"
    exit /b %errorlevel%
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%MOKZ_SCRIPT%" -PauseOnExit
exit /b %errorlevel%
