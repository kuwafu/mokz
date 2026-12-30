@echo off
setlocal
set "MOKZ_SCRIPT=%~dp0bin\install.ps1"
if not exist "%MOKZ_SCRIPT%" (
    echo [ERROR] "%MOKZ_SCRIPT%" was not found.
    echo Please extract the entire ZIP archive before running install.bat.
    pause
    exit /b 1
)
"%SystemRoot%\System32\net.exe" session >nul 2>&1
if %errorlevel% neq 0 (
    "%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -Command "$s = $env:MOKZ_SCRIPT; $psExe = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'; $p = Start-Process -FilePath $psExe -ArgumentList ('-NoProfile -ExecutionPolicy Bypass -File \"' + $s + '\" -PauseOnExit') -Verb RunAs -Wait -PassThru; if ($null -eq $p -or $null -eq $p.ExitCode) { exit 1 }; if ($p.ExitCode -eq 0) { try { if (Get-Command Set-WinDefaultInputMethodOverride -ErrorAction SilentlyContinue) { Set-WinDefaultInputMethodOverride -InputTip '0411:{7E4A6F10-3C8B-4D2E-9A51-8F2C4D7E1001}{7E4A6F10-3C8B-4D2E-9A51-8F2C4D7E1002}' -ErrorAction Stop } } catch { Write-Warning ('Failed to set default input method override: ' + $_.Exception.Message) } }; exit ([int]$p.ExitCode)"
    exit /b
)
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%MOKZ_SCRIPT%" -PauseOnExit
exit /b %errorlevel%
