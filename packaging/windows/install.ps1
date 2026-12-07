param(
    [string]$InstallDir = (Join-Path $env:ProgramFiles "Mokz"),
    [switch]$PauseOnExit
)

$ErrorActionPreference = "Stop"

function Wait-ExitPause {
    if ($PauseOnExit) {
        Write-Host ""
        Read-Host "Enter キーを押すとウィンドウを閉じます" | Out-Null
    }
}

function Test-IsAdministrator {
    $identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Stop-MokzServer {
    param([string[]]$CliCandidates)

    foreach ($cli in $CliCandidates) {
        if ($cli -and (Test-Path -LiteralPath $cli)) {
            try {
                & $cli --shutdown --no-autostart 2>$null | Out-Null
            } catch {
            }
            break
        }
    }

    $deadline = (Get-Date).AddSeconds(5)
    while ((Get-Date) -lt $deadline) {
        $procs = Get-Process -Name "mokz_server" -ErrorAction SilentlyContinue
        if (-not $procs) { break }
        Start-Sleep -Milliseconds 250
    }

    $remaining = Get-Process -Name "mokz_server" -ErrorAction SilentlyContinue
    if ($remaining) {
        $remaining | Stop-Process -Force -ErrorAction SilentlyContinue
        Start-Sleep -Milliseconds 500
    }
}

function Copy-FileHandlingLock {
    param(
        [string]$Source,
        [string]$Destination,
        [ref]$HadLockedReplace
    )

    if (-not (Test-Path -LiteralPath $Source)) {
        throw "必須ファイルが見つかりません: $Source"
    }

    try {
        Copy-Item -LiteralPath $Source -Destination $Destination -Force -ErrorAction Stop
    } catch {
        if (Test-Path -LiteralPath $Destination) {
            $ts = Get-Date -Format "yyyyMMddHHmmss"
            $backup = "$Destination.old.$ts"
            Move-Item -LiteralPath $Destination -Destination $backup -Force -ErrorAction Stop
            Copy-Item -LiteralPath $Source -Destination $Destination -Force -ErrorAction Stop
            $HadLockedReplace.Value = $true
            Write-Host "  [補足] 使用中の旧ファイルを退避して差し替えました: $(Split-Path -Leaf $Destination)" -ForegroundColor Yellow
        } else {
            throw
        }
    }
}

$exitCode = 0
try {
    if (-not (Test-IsAdministrator)) {
        throw "管理者権限が必要です。install.bat を実行するか、管理者 PowerShell から実行してください。"
    }

    $srcBinDir = $PSScriptRoot
    $srcDataDir = Join-Path $srcBinDir "data"
    if (-not (Test-Path -LiteralPath $srcDataDir)) {
        $srcDataDir = $srcBinDir
    }

    # 配布 ZIP 展開時に引き継がれた Mark of the Web (Zone.Identifier) を解除し、
    # 実行ファイルや DLL に対するセキュリティ警告ダイアログを抑止する
    Get-ChildItem -LiteralPath $srcBinDir -Recurse -File -ErrorAction SilentlyContinue |
        Unblock-File -ErrorAction SilentlyContinue

    Write-Host "=== Mokz Japanese IME for Windows インストール ===" -ForegroundColor Cyan
    Write-Host "インストール先: $InstallDir"

    Write-Host "[1/6] 稼働中の変換サーバーを停止しています..."
    Stop-MokzServer -CliCandidates @(
        (Join-Path $InstallDir "mokz_ipc_cli.exe"),
        (Join-Path $srcBinDir "mokz_ipc_cli.exe")
    )

    Write-Host "[2/6] 実行ファイルおよび TSF DLL を配置しています..."
    $destDataDir = Join-Path $InstallDir "data"
    New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
    New-Item -ItemType Directory -Path $destDataDir -Force | Out-Null

    # 過去の差し替えで残った使用終了済み .old.* ファイルを掃除
    Get-ChildItem -LiteralPath $InstallDir -Filter "*.old.*" -ErrorAction SilentlyContinue | ForEach-Object {
        Remove-Item -LiteralPath $_.FullName -Force -ErrorAction SilentlyContinue
    }

    $hadLocked = $false
    foreach ($file in @("mokz_server.exe", "mokz_tsf_x64.dll", "mokz_tsf_x86.dll", "mokz_ipc_cli.exe")) {
        Copy-FileHandlingLock `
            -Source (Join-Path $srcBinDir $file) `
            -Destination (Join-Path $InstallDir $file) `
            -HadLockedReplace ([ref]$hadLocked)
    }
    foreach ($optFile in @("uninstall.ps1", "LICENSE", "THIRD_PARTY_LICENSES.md")) {
        $optSrc = Join-Path $srcBinDir $optFile
        if (Test-Path -LiteralPath $optSrc) {
            Copy-Item -LiteralPath $optSrc -Destination (Join-Path $InstallDir $optFile) -Force
        }
    }

    Write-Host "[3/6] 辞書・言語モデルデータを配置しています..."
    foreach ($model in @("dict.bin", "kenlm.binary", "reranker.bin")) {
        $modelSrc = Join-Path $srcDataDir $model
        if (-not (Test-Path -LiteralPath $modelSrc)) {
            throw "必須データファイルが見つかりません: $modelSrc"
        }
        Copy-Item -LiteralPath $modelSrc -Destination (Join-Path $destDataDir $model) -Force
    }
    foreach ($optModel in @("connection.bin", "en_dict.bin", "bio_tagger.bin", "reranker_v2.bin")) {
        $optModelSrc = Join-Path $srcDataDir $optModel
        if (Test-Path -LiteralPath $optModelSrc) {
            Copy-Item -LiteralPath $optModelSrc -Destination (Join-Path $destDataDir $optModel) -Force
        }
    }

    # コピー先に引き継がれた Zone.Identifier (Mark of the Web) を念のため再解除する
    Get-ChildItem -LiteralPath $InstallDir -Recurse -File -ErrorAction SilentlyContinue |
        Unblock-File -ErrorAction SilentlyContinue

    # AppContainer (UWP / 新メモ帳 / Edge 等) から DLL を読み込めるよう RX 権限を付与
    & icacls.exe $InstallDir /grant "*S-1-15-2-1:(OI)(CI)(RX)" /T /C /Q 2>$null | Out-Null
    & icacls.exe $InstallDir /grant "*S-1-15-2-2:(OI)(CI)(RX)" /T /C /Q 2>$null | Out-Null

    Write-Host "[4/6] レジストリ設定および自動起動を登録しています..."
    $serverExe = Join-Path $InstallDir "mokz_server.exe"
    New-Item -Path "HKLM:\SOFTWARE\Mokz" -Force | Out-Null
    Set-ItemProperty -Path "HKLM:\SOFTWARE\Mokz" -Name "ServerPath" -Value $serverExe -Type String

    $runKey = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run"
    if (-not (Test-Path $runKey)) {
        New-Item -Path $runKey -Force | Out-Null
    }
    Set-ItemProperty -Path $runKey -Name "MokzServer" -Value "`"$serverExe`"" -Type String

    Write-Host "[5/6] TSF TIP DLL (x64 / x86) を登録しています..."
    $regsvr64 = Join-Path $env:SystemRoot "System32\regsvr32.exe"
    $dll64 = Join-Path $InstallDir "mokz_tsf_x64.dll"
    $p64 = Start-Process -FilePath $regsvr64 -ArgumentList @("/s", "`"$dll64`"") -Wait -PassThru
    if ($p64.ExitCode -ne 0) {
        throw "64bit TSF DLL の登録に失敗しました (regsvr32 終了コード: $($p64.ExitCode))"
    }

    $regsvr32 = Join-Path $env:SystemRoot "SysWOW64\regsvr32.exe"
    $dll32 = Join-Path $InstallDir "mokz_tsf_x86.dll"
    if ((Test-Path -LiteralPath $regsvr32) -and (Test-Path -LiteralPath $dll32)) {
        $p32 = Start-Process -FilePath $regsvr32 -ArgumentList @("/s", "`"$dll32`"") -Wait -PassThru
        if ($p32.ExitCode -ne 0) {
            throw "32bit TSF DLL の登録に失敗しました (regsvr32 終了コード: $($p32.ExitCode))"
        }
    }

    Write-Host "[6/6] 変換サーバーを起動しています..."
    $cliExe = Join-Path $InstallDir "mokz_ipc_cli.exe"
    $started = $false
    try {
        # explorer.exe 経由でユーザーの通常権限 (Medium IL) セッションとして起動を試行
        Start-Process -FilePath "explorer.exe" -ArgumentList "`"$serverExe`"" | Out-Null
        for ($i = 0; $i -lt 12; $i++) {
            Start-Sleep -Milliseconds 250
            & $cliExe --ping --no-autostart 2>$null | Out-Null
            if ($LASTEXITCODE -eq 0) {
                $started = $true
                break
            }
        }
    } catch {
    }

    if (-not $started) {
        Start-Process -FilePath $serverExe | Out-Null
        for ($i = 0; $i -lt 12; $i++) {
            Start-Sleep -Milliseconds 250
            & $cliExe --ping --no-autostart 2>$null | Out-Null
            if ($LASTEXITCODE -eq 0) {
                $started = $true
                break
            }
        }
    }

    Write-Host ""
    Write-Host "インストールが完了しました！" -ForegroundColor Green
    if ($started) {
        Write-Host "  変換サーバー起動確認: OK" -ForegroundColor Green
    } else {
        Write-Host "  変換サーバーは初回入力時または次回サインイン時に自動起動します。" -ForegroundColor Yellow
    }
    Write-Host "  タスクバーの言語切替または Win + Space で「Mokz Japanese IME」を選択してください。"
    if ($hadLocked) {
        Write-Host "  ※ インストール前から起動していたアプリに最新 DLL を反映するには、該当アプリを再起動してください。" -ForegroundColor Yellow
    }
} catch {
    $exitCode = 1
    Write-Host ""
    Write-Host "[エラー] インストールに失敗しました: $($_.Exception.Message)" -ForegroundColor Red
}

Wait-ExitPause
exit $exitCode
