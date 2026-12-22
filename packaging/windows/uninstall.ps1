param(
    [string]$InstallDir = (Join-Path $env:ProgramFiles "Mokz"),
    [switch]$PauseOnExit
)

$ErrorActionPreference = "Stop"

$helperPath = Join-Path $PSScriptRoot "mokz_deploy_helpers.ps1"
if (-not (Test-Path -LiteralPath $helperPath)) {
    $helperPath = Join-Path $InstallDir "mokz_deploy_helpers.ps1"
}
if (-not (Test-Path -LiteralPath $helperPath)) {
    throw "必須ヘルパースクリプトが見つかりません: mokz_deploy_helpers.ps1"
}
. $helperPath

function Wait-ExitPause {
    if ($PauseOnExit) {
        Write-Host ""
        Read-Host "Enter キーを押すとウィンドウを閉じます" | Out-Null
    }
}

$exitCode = 0
try {
    if (-not (Test-MokzIsAdministrator)) {
        throw "管理者権限が必要です（対象: $InstallDir）。uninstall.bat を実行するか、管理者として起動した PowerShell から実行してください。"
    }

    $srcBinDir = $PSScriptRoot
    Write-Host "=== Mokz Japanese IME for Windows アンインストール ===" -ForegroundColor Cyan

    Write-Host "[1/4] 稼働中の変換サーバーを停止しています..."
    $stopResult = Stop-MokzServerSafely `
        -CliCandidates @(
            (Join-Path $InstallDir "mokz_ipc_cli.exe"),
            (Join-Path $srcBinDir "mokz_ipc_cli.exe")
        ) `
        -InstallDir $InstallDir
    if (-not $stopResult.Success) {
        Write-Host "  [警告] 一部の mokz_server.exe (PID: $($stopResult.RemainingPids -join ', ')) が残留しています。削除は再起動後予約へフォールバックします。" -ForegroundColor Yellow
    }

    Write-Host "[2/4] TSF TIP DLL (x64 / x86) の登録を解除しています..."
    $regsvr64 = Join-Path $env:SystemRoot "System32\regsvr32.exe"
    $dll64 = Join-Path $InstallDir "mokz_tsf_x64.dll"
    if (-not (Test-Path -LiteralPath $dll64)) {
        $dll64 = Join-Path $srcBinDir "mokz_tsf_x64.dll"
    }
    if (Test-Path -LiteralPath $dll64) {
        Start-Process -FilePath $regsvr64 -ArgumentList @("/u", "/s", "`"$dll64`"") -Wait | Out-Null
    }

    $regsvr32 = Join-Path $env:SystemRoot "SysWOW64\regsvr32.exe"
    $dll32 = Join-Path $InstallDir "mokz_tsf_x86.dll"
    if (-not (Test-Path -LiteralPath $dll32)) {
        $dll32 = Join-Path $srcBinDir "mokz_tsf_x86.dll"
    }
    if ((Test-Path -LiteralPath $regsvr32) -and (Test-Path -LiteralPath $dll32)) {
        Start-Process -FilePath $regsvr32 -ArgumentList @("/u", "/s", "`"$dll32`"") -Wait | Out-Null
    }

    Write-Host "[3/4] レジストリ設定および自動起動を削除しています..."
    $runKey = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run"
    if (Test-Path $runKey) {
        Remove-ItemProperty -Path $runKey -Name "MokzServer" -ErrorAction SilentlyContinue
    }
    if (Test-Path "HKLM:\SOFTWARE\Mokz") {
        Remove-Item -Path "HKLM:\SOFTWARE\Mokz" -Recurse -Force -ErrorAction SilentlyContinue
    }

    $programsDir  = Join-Path $env:ProgramData "Microsoft\Windows\Start Menu\Programs\Mokz"
    $shortcutPath = Join-Path $programsDir "Mokz 設定.lnk"
    if (Test-Path -LiteralPath $shortcutPath) {
        Remove-Item -LiteralPath $shortcutPath -Force -ErrorAction SilentlyContinue
    }
    if (Test-Path -LiteralPath $programsDir) {
        $remainingItems = @(Get-ChildItem -LiteralPath $programsDir -Force -ErrorAction SilentlyContinue)
        if ($remainingItems.Count -eq 0) {
            Remove-Item -LiteralPath $programsDir -Force -ErrorAction SilentlyContinue
        }
    }

    Write-Host "[4/4] インストール済みファイルを削除しています..."
    $needsReboot = $false
    if (Test-Path -LiteralPath $InstallDir) {
        try {
            Remove-Item -LiteralPath $InstallDir -Recurse -Force -ErrorAction Stop
        } catch {
            # 一部の DLL が起動中アプリにロックされている場合は再起動後削除を予約
            Get-ChildItem -LiteralPath $InstallDir -Recurse -Force -ErrorAction SilentlyContinue |
                Sort-Object { $_.FullName.Length } -Descending |
                ForEach-Object {
                    try {
                        Remove-Item -LiteralPath $_.FullName -Force -ErrorAction Stop
                    } catch {
                        [void](Register-MokzDeleteOnReboot -Path $_.FullName)
                        $needsReboot = $true
                    }
                }
            if (Test-Path -LiteralPath $InstallDir) {
                try {
                    Remove-Item -LiteralPath $InstallDir -Force -ErrorAction Stop
                } catch {
                    [void](Register-MokzDeleteOnReboot -Path $InstallDir)
                    $needsReboot = $true
                }
            }
        }
    }

    Write-Host ""
    Write-Host "アンインストールが完了しました。" -ForegroundColor Green
    if ($needsReboot) {
        Write-Host "  ※ 使用中だった一部の DLL は次回 Windows 再起動時に自動削除されます。" -ForegroundColor Yellow
    }
    Write-Host "  ※ ユーザー学習履歴 (%LOCALAPPDATA%\Mokz) は保持されています。不要な場合は手動で削除してください。"
} catch {
    $exitCode = 1
    Write-Host ""
    Write-Host "[エラー] アンインストールに失敗しました: $($_.Exception.Message)" -ForegroundColor Red
}

Wait-ExitPause
exit $exitCode
