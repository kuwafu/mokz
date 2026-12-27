param(
    [string]$InstallDir = (Join-Path $env:ProgramFiles "Mokz"),
    [switch]$PauseOnExit,
    [switch]$NoWizard
)

$ErrorActionPreference = "Stop"

$helperPath = Join-Path $PSScriptRoot "mokz_deploy_helpers.ps1"
if (-not (Test-Path -LiteralPath $helperPath -PathType Leaf)) {
    throw "必須ヘルパースクリプトが見つかりません: $helperPath"
}
$helperItem = Get-Item -LiteralPath $helperPath -Force -ErrorAction Stop
if (($helperItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
    throw "ヘルパースクリプトがリパースポイントのため読み込みを中止しました: $helperPath"
}
. $helperPath

function Assert-MokzSourceNotReparsePoint {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    $item = Get-Item -LiteralPath $Path -Force -ErrorAction Stop
    if (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw "配布元パスがリパースポイントのためインストールを中止しました: $Path"
    }
}

function New-MokzAdminStagingDirectory {
    $tempRoot = Join-Path $env:SystemRoot "Temp"
    if (-not (Test-Path -LiteralPath $tempRoot -PathType Container)) {
        throw "システム一時ディレクトリが見つかりません: $tempRoot"
    }

    $stagePath = Join-Path $tempRoot ("mokz-install-" + [System.Guid]::NewGuid().ToString("N"))
    $dirSecurity = New-Object System.Security.AccessControl.DirectorySecurity
    $dirSecurity.SetAccessRuleProtection($true, $false)

    $inheritance = [System.Security.AccessControl.InheritanceFlags]::ContainerInherit -bor [System.Security.AccessControl.InheritanceFlags]::ObjectInherit
    $propagation = [System.Security.AccessControl.PropagationFlags]::None
    $allow       = [System.Security.AccessControl.AccessControlType]::Allow
    $fullControl = [System.Security.AccessControl.FileSystemRights]::FullControl

    foreach ($sidValue in @("S-1-5-32-544", "S-1-5-18")) {
        $sid = New-Object System.Security.Principal.SecurityIdentifier($sidValue)
        $rule = New-Object System.Security.AccessControl.FileSystemAccessRule($sid, $fullControl, $inheritance, $propagation, $allow)
        $dirSecurity.AddAccessRule($rule)
    }

    [void][System.IO.Directory]::CreateDirectory($stagePath, $dirSecurity)
    return $stagePath
}

function Wait-ExitPause {
    if ($PauseOnExit) {
        Write-Host ""
        Read-Host "Enter キーを押すとウィンドウを閉じます" | Out-Null
    }
}

function Set-MokzDefaultInputMethod {
    $mokzTip = "0411:{7E4A6F10-3C8B-4D2E-9A51-8F2C4D7E1001}{7E4A6F10-3C8B-4D2E-9A51-8F2C4D7E1002}"

    try {
        if (-not (Get-Command Set-WinDefaultInputMethodOverride -ErrorAction SilentlyContinue)) {
            Write-Host "  [警告] Set-WinDefaultInputMethodOverride が利用できない環境のため、既定の入力方式の自動設定をスキップしました。" -ForegroundColor Yellow
            return $false
        }

        # ユーザーの言語リスト (ja-JP) に Mokz TIP が含まれていない場合は追加を試行
        try {
            if ((Get-Command Get-WinUserLanguageList -ErrorAction SilentlyContinue) -and
                (Get-Command Set-WinUserLanguageList -ErrorAction SilentlyContinue)) {
                $langList = Get-WinUserLanguageList
                $jaLang = $langList | Where-Object { $_.LanguageTag -ieq "ja-JP" -or $_.LanguageTag -ieq "ja" } | Select-Object -First 1
                if ($null -ne $jaLang) {
                    if ($jaLang.InputMethodTips -notcontains $mokzTip) {
                        $jaLang.InputMethodTips.Add($mokzTip)
                        Set-WinUserLanguageList -LanguageList $langList -Force -ErrorAction Stop
                    }
                }
            }
        } catch {
            Write-Host "  [警告] ユーザー言語リストへの Mokz TIP 追加に失敗しました（既定の上書き設定は続行します）: $($_.Exception.Message)" -ForegroundColor Yellow
        }

        Set-WinDefaultInputMethodOverride -InputTip $mokzTip -ErrorAction Stop
        Write-Host "  既定の入力方式を Mokz Japanese IME に設定しました。" -ForegroundColor Green
        return $true
    } catch {
        Write-Host "  [警告] 既定の入力方式の自動設定に失敗しました（インストール自体は正常完了します）: $($_.Exception.Message)" -ForegroundColor Yellow
        Write-Host "  [補足] 再起動後に MS-IME へ戻る場合は、Windows の「設定 > 時刻と言語 > 入力 > 詳細なキーボード設定」から既定の入力方式に Mokz Japanese IME を選択してください。" -ForegroundColor Yellow
        return $false
    }
}

$exitCode = 0
$stageDir = ""
try {
    if (-not (Test-MokzIsAdministrator)) {
        throw "管理者権限が必要です（配置先: $InstallDir）。install.bat を実行するか、管理者として起動した PowerShell から実行してください。"
    }
    if ([string]::IsNullOrWhiteSpace($InstallDir)) {
        throw "インストール先ディレクトリが指定されていません。"
    }
    Assert-MokzNoAncestorReparsePoints -Path $InstallDir

    # AUD-02: 既存のインストール先または親ディレクトリが非管理者書込可能であれば、
    # サーバー停止・ファイル配置・HKLM/TSF COM DLL 登録を行う前に即時中断する。
    $installFullPath = [System.IO.Path]::GetFullPath($InstallDir).TrimEnd('\')
    $installRootPath = [System.IO.Path]::GetPathRoot($installFullPath)
    $existingInstallAncestor = $installFullPath
    while (-not [string]::IsNullOrWhiteSpace($existingInstallAncestor)) {
        if ($installRootPath -and ($existingInstallAncestor.TrimEnd('\') -ieq $installRootPath.TrimEnd('\'))) {
            $existingInstallAncestor = ""
            break
        }
        if (Test-Path -LiteralPath $existingInstallAncestor) {
            break
        }
        $parentDir = [System.IO.Path]::GetDirectoryName($existingInstallAncestor)
        if ([string]::IsNullOrWhiteSpace($parentDir) -or ($parentDir -ieq $existingInstallAncestor)) {
            $existingInstallAncestor = ""
            break
        }
        $existingInstallAncestor = $parentDir
    }
    if ($existingInstallAncestor) {
        $preCheckSafety = Test-MokzSafeAutoStartTarget -Path $existingInstallAncestor
        if (-not $preCheckSafety.Safe) {
            throw "安全でない配置先のためインストールを中止しました（HKLM 登録・自動起動・TSF COM DLL 登録は実行されません）: $($preCheckSafety.Reason) 管理者のみ書込可能なフォルダ（例: C:\Program Files\Mokz）を指定してください。"
        }
    }

    $rawSrcBinDir = $PSScriptRoot
    $rawSrcDataDir = Join-Path $rawSrcBinDir "data"
    if (-not (Test-Path -LiteralPath $rawSrcDataDir -PathType Container)) {
        $rawSrcDataDir = $rawSrcBinDir
    }
    Assert-MokzSourceNotReparsePoint -Path $rawSrcBinDir
    Assert-MokzSourceNotReparsePoint -Path $rawSrcDataDir

    # ユーザー書込可能な展開フォルダからの TOCTOU 差替を防ぐため、管理者専用一時ディレクトリへ退避する
    $requiredBinFiles = @("mokz_server.exe", "mokz_settings.exe", "mokz_tsf_x64.dll", "mokz_tsf_x86.dll", "mokz_ipc_cli.exe", "mokz.exe")
    $optionalScriptFiles = @("mokz_deploy_helpers.ps1", "configure.ps1", "configure.bat", "uninstall.ps1", "LICENSE", "THIRD_PARTY_LICENSES.md")
    $requiredModelFiles = @("dict.bin", "kenlm.binary", "reranker.bin")
    $optionalModelFiles = @("connection.bin", "en_dict.bin", "bio_tagger.bin", "reranker_v2.bin")

    $stageDir = New-MokzAdminStagingDirectory
    $stageDataDir = Join-Path $stageDir "data"
    New-Item -ItemType Directory -Path $stageDataDir -Force | Out-Null
    $stagedFilesToUnblock = New-Object 'System.Collections.Generic.List[string]'

    foreach ($binFile in $requiredBinFiles) {
        $rawSrc = Join-Path $rawSrcBinDir $binFile
        if (-not (Test-Path -LiteralPath $rawSrc -PathType Leaf)) {
            throw "必須バイナリが見つかりません: $rawSrc"
        }
        Assert-MokzSourceNotReparsePoint -Path $rawSrc
        $stagedDest = Join-Path $stageDir $binFile
        Copy-Item -LiteralPath $rawSrc -Destination $stagedDest -Force -ErrorAction Stop
        $stagedFilesToUnblock.Add($stagedDest)
    }
    foreach ($optFile in $optionalScriptFiles) {
        $rawOptSrc = Join-Path $rawSrcBinDir $optFile
        if (Test-Path -LiteralPath $rawOptSrc -PathType Leaf) {
            Assert-MokzSourceNotReparsePoint -Path $rawOptSrc
            $stagedOptDest = Join-Path $stageDir $optFile
            Copy-Item -LiteralPath $rawOptSrc -Destination $stagedOptDest -Force -ErrorAction Stop
            $stagedFilesToUnblock.Add($stagedOptDest)
        }
    }
    foreach ($model in $requiredModelFiles) {
        $rawModelSrc = Join-Path $rawSrcDataDir $model
        if (-not (Test-Path -LiteralPath $rawModelSrc -PathType Leaf)) {
            throw "必須データファイルが見つかりません: $rawModelSrc"
        }
        Assert-MokzSourceNotReparsePoint -Path $rawModelSrc
        $stagedModelDest = Join-Path $stageDataDir $model
        Copy-Item -LiteralPath $rawModelSrc -Destination $stagedModelDest -Force -ErrorAction Stop
        $stagedFilesToUnblock.Add($stagedModelDest)
    }
    foreach ($optModel in $optionalModelFiles) {
        $rawOptModelSrc = Join-Path $rawSrcDataDir $optModel
        if (Test-Path -LiteralPath $rawOptModelSrc -PathType Leaf) {
            Assert-MokzSourceNotReparsePoint -Path $rawOptModelSrc
            $stagedOptModelDest = Join-Path $stageDataDir $optModel
            Copy-Item -LiteralPath $rawOptModelSrc -Destination $stagedOptModelDest -Force -ErrorAction Stop
            $stagedFilesToUnblock.Add($stagedOptModelDest)
        }
    }

    $srcBinDir = $stageDir
    $srcDataDir = $stageDataDir

    # 退避済みの配布ファイルのみ Mark of the Web (Zone.Identifier) を解除する
    foreach ($f in $stagedFilesToUnblock) {
        Unblock-File -LiteralPath $f -ErrorAction SilentlyContinue
    }

    $isUpgrade = (Test-Path -LiteralPath (Join-Path $InstallDir "mokz_server.exe")) -or
                 (Test-Path -LiteralPath (Join-Path $InstallDir "mokz_tsf_x64.dll"))

    if ($isUpgrade) {
        Write-Host "=== Mokz Japanese IME for Windows 更新インストール ===" -ForegroundColor Cyan
    } else {
        Write-Host "=== Mokz Japanese IME for Windows インストール ===" -ForegroundColor Cyan
    }
    Write-Host "インストール先: $InstallDir"

    Write-Host "[1/7] 稼働中の変換サーバーを停止しています..."
    $stopResult = Stop-MokzServerSafely `
        -CliCandidates @(
            (Join-Path $InstallDir "mokz_ipc_cli.exe"),
            (Join-Path $srcBinDir "mokz_ipc_cli.exe")
        ) `
        -InstallDir $InstallDir

    if (-not $stopResult.Success) {
        throw "既存の mokz_server.exe (PID: $($stopResult.RemainingPids -join ', ')) を停止できませんでした。タスク マネージャーで終了してから再実行してください。"
    }
    if ($stopResult.InitialCount -gt 0) {
        if ($stopResult.UsedForceKill) {
            Write-Host "  旧 mokz_server.exe を強制終了フォールバックで停止しました（IPC バージョン差異・応答不能含む）。" -ForegroundColor Yellow
        } else {
            Write-Host "  旧 mokz_server.exe を正常終了（ShutdownServer）しました。" -ForegroundColor Green
        }
    }

    Write-Host "[2/7] 実行ファイルおよび TSF DLL をセットで安全差し替えしています..."
    # 注意: 更新インストール時も %LOCALAPPDATA%\Mokz 配下のユーザーデータ
    #       (user_dict.tsv / history.bin / user_history.dat* / config.ini) には一切触れず保持する。
    $destDataDir = Join-Path $InstallDir "data"
    New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
    New-Item -ItemType Directory -Path $destDataDir -Force | Out-Null

    # mokz_server.exe と TSF DLL (x64/x86) および CLI を同一セットでトランザクション風に更新し、
    # 途中失敗時は旧バイナリへロールバックして IPC v1/v2 混在を防ぐ。
    $binaryPairs = @(
        @{ Source = (Join-Path $srcBinDir "mokz_server.exe");   Destination = (Join-Path $InstallDir "mokz_server.exe");   Required = $true },
        @{ Source = (Join-Path $srcBinDir "mokz_settings.exe"); Destination = (Join-Path $InstallDir "mokz_settings.exe"); Required = $true },
        @{ Source = (Join-Path $srcBinDir "mokz_tsf_x64.dll");  Destination = (Join-Path $InstallDir "mokz_tsf_x64.dll");  Required = $true },
        @{ Source = (Join-Path $srcBinDir "mokz_tsf_x86.dll");  Destination = (Join-Path $InstallDir "mokz_tsf_x86.dll");  Required = $true },
        @{ Source = (Join-Path $srcBinDir "mokz_ipc_cli.exe");  Destination = (Join-Path $InstallDir "mokz_ipc_cli.exe");  Required = $true },
        @{ Source = (Join-Path $srcBinDir "mokz.exe");          Destination = (Join-Path $InstallDir "mokz.exe");          Required = $true }
    )
    $swapResult = Invoke-MokzAtomicBinarySwap `
        -FilePairs $binaryPairs `
        -TargetDir $InstallDir `
        -ScheduleDeleteOnRebootForLocked
    $hadLocked = $swapResult.HadLockedReplace
    if ($hadLocked) {
        foreach ($lockedPath in $swapResult.LockedBackups) {
            Write-Host "  [補足] 使用中の旧ファイルを退避して差し替えました: $(Split-Path -Leaf $lockedPath)" -ForegroundColor Yellow
        }
    }

    $installedFilesToUnblock = New-Object 'System.Collections.Generic.List[string]'
    foreach ($pair in $binaryPairs) {
        $installedFilesToUnblock.Add([string]$pair["Destination"])
    }

    foreach ($optFile in $optionalScriptFiles) {
        $optSrc = Join-Path $srcBinDir $optFile
        if (Test-Path -LiteralPath $optSrc -PathType Leaf) {
            $optDest = Join-Path $InstallDir $optFile
            Copy-Item -LiteralPath $optSrc -Destination $optDest -Force
            $installedFilesToUnblock.Add($optDest)
        }
    }

    Write-Host "[3/7] 辞書・言語モデルデータを配置しています..."
    foreach ($model in $requiredModelFiles) {
        $modelSrc = Join-Path $srcDataDir $model
        if (-not (Test-Path -LiteralPath $modelSrc -PathType Leaf)) {
            throw "必須データファイルが見つかりません: $modelSrc"
        }
        $modelDest = Join-Path $destDataDir $model
        Copy-Item -LiteralPath $modelSrc -Destination $modelDest -Force
        $installedFilesToUnblock.Add($modelDest)
    }
    foreach ($optModel in $optionalModelFiles) {
        $optModelSrc = Join-Path $srcDataDir $optModel
        if (Test-Path -LiteralPath $optModelSrc -PathType Leaf) {
            $optModelDest = Join-Path $destDataDir $optModel
            Copy-Item -LiteralPath $optModelSrc -Destination $optModelDest -Force
            $installedFilesToUnblock.Add($optModelDest)
        }
    }

    # 配置した明示対象ファイルのみ Zone.Identifier (Mark of the Web) を再解除する
    foreach ($f in $installedFilesToUnblock) {
        if (Test-Path -LiteralPath $f -PathType Leaf) {
            Unblock-File -LiteralPath $f -ErrorAction SilentlyContinue
        }
    }

    # AppContainer (UWP / 新メモ帳 / Edge 等) から DLL を読み込めるよう RX 権限を付与（/L でリンク非追従）
    $icaclsExe = Join-Path $env:SystemRoot "System32\icacls.exe"
    foreach ($appContainerSid in @("*S-1-15-2-1", "*S-1-15-2-2")) {
        $icaclsOutput = & $icaclsExe $InstallDir /grant "${appContainerSid}:(OI)(CI)(RX)" /T /C /Q /L 2>&1
        if ($LASTEXITCODE -ne 0) {
            $detail = (($icaclsOutput | Out-String).Trim())
            throw "AppContainer 権限付与 (icacls $appContainerSid) に失敗しました (終了コード: $LASTEXITCODE): $detail"
        }
    }

    Write-Host "[4/7] レジストリ設定および自動起動を登録しています..."
    $serverExe = Join-Path $InstallDir "mokz_server.exe"
    $dll64     = Join-Path $InstallDir "mokz_tsf_x64.dll"
    $dll32     = Join-Path $InstallDir "mokz_tsf_x86.dll"

    # AUD-02: 非管理者書込可能な配置先で自動起動だけスキップして続行すると、直後の HKLM ServerPath /
    # regsvr32.exe によるシステム全体 TSF COM DLL 登録が権限昇格経路となるため、ここで即中断する。
    foreach ($securityTarget in @($InstallDir, $serverExe, $dll64, $dll32)) {
        if (-not (Test-Path -LiteralPath $securityTarget)) {
            continue
        }
        $targetSafety = Test-MokzSafeAutoStartTarget -Path $securityTarget
        if (-not $targetSafety.Safe) {
            throw "安全でない配置先のためインストールを中止しました（HKLM 登録・自動起動・TSF COM DLL 登録は実行されません）: $($targetSafety.Reason) 管理者のみ書込可能なフォルダ（例: C:\Program Files\Mokz）へインストールしてください。"
        }
    }

    New-Item -Path "HKLM:\SOFTWARE\Mokz" -Force | Out-Null
    Set-ItemProperty -Path "HKLM:\SOFTWARE\Mokz" -Name "ServerPath" -Value $serverExe -Type String

    $taskRegistered = Register-MokzServerLogonTask -ServerExePath $serverExe
    if ($taskRegistered) {
        # 旧バージョン (HKLM\...\Run\MokzServer) からのアップグレード時に二重起動を防ぐため削除する
        if (Remove-MokzLegacyRunKey) {
            Write-Host "  旧自動起動レジストリ (Run\MokzServer) を削除し、タスクスケジューラへ移行しました。" -ForegroundColor Green
        }
    } else {
        Write-Host "  [補足] タスクスケジューラ登録に失敗したため Run レジストリへフォールバックします。" -ForegroundColor Yellow
        if (-not (Test-Path $script:MokzLegacyRunKeyPath)) {
            New-Item -Path $script:MokzLegacyRunKeyPath -Force | Out-Null
        }
        Set-ItemProperty -Path $script:MokzLegacyRunKeyPath -Name $script:MokzLegacyRunValueName -Value "`"$serverExe`"" -Type String
    }

    $settingsExe = Join-Path $InstallDir "mokz_settings.exe"
    if (Test-Path -LiteralPath $settingsExe) {
        try {
            $programsDir = Join-Path $env:ProgramData "Microsoft\Windows\Start Menu\Programs\Mokz"
            New-Item -ItemType Directory -Path $programsDir -Force | Out-Null
            $shortcutPath = Join-Path $programsDir "Mokz 設定.lnk"
            $wsh = New-Object -ComObject WScript.Shell
            $shortcut = $wsh.CreateShortcut($shortcutPath)
            $shortcut.TargetPath       = $settingsExe
            $shortcut.WorkingDirectory = $InstallDir
            $shortcut.Description      = "Mokz Japanese IME 設定"
            $shortcut.Save()
            [void][System.Runtime.InteropServices.Marshal]::FinalReleaseComObject($shortcut)
            [void][System.Runtime.InteropServices.Marshal]::FinalReleaseComObject($wsh)
        } catch {
            Write-Host "  [警告] スタートメニュー ショートカットの作成をスキップしました: $($_.Exception.Message)" -ForegroundColor Yellow
        }
    }

    Write-Host "[5/7] TSF TIP DLL (x64 / x86) を登録しています..."
    $regsvr64 = Join-Path $env:SystemRoot "System32\regsvr32.exe"
    $p64 = Start-Process -FilePath $regsvr64 -ArgumentList @("/s", "`"$dll64`"") -Wait -PassThru
    if ($p64.ExitCode -ne 0) {
        throw "64bit TSF DLL の登録に失敗しました (regsvr32 終了コード: $($p64.ExitCode))"
    }

    $regsvr32 = Join-Path $env:SystemRoot "SysWOW64\regsvr32.exe"
    if ((Test-Path -LiteralPath $regsvr32) -and (Test-Path -LiteralPath $dll32)) {
        $p32 = Start-Process -FilePath $regsvr32 -ArgumentList @("/s", "`"$dll32`"") -Wait -PassThru
        if ($p32.ExitCode -ne 0) {
            throw "32bit TSF DLL の登録に失敗しました (regsvr32 終了コード: $($p32.ExitCode))"
        }
    }

    Write-Host "[6/7] 既定の入力方式 (既定の IME) を Mokz Japanese IME に設定しています..."
    $defaultImeSet = Set-MokzDefaultInputMethod

    Write-Host "[7/7] 変換サーバーを起動しています..."
    $cliExe = Join-Path $InstallDir "mokz_ipc_cli.exe"
    $started = $false
    try {
        # explorer.exe 経由でユーザーの通常権限 (Medium IL) セッションとして起動を試行
        $explorerExe = Join-Path $env:SystemRoot "explorer.exe"
        Start-Process -FilePath $explorerExe -ArgumentList "`"$serverExe`"" | Out-Null
        for ($i = 0; $i -lt $script:MokzServerStartPingRetries; $i++) {
            Start-Sleep -Milliseconds $script:MokzServerStartPingIntervalMs
            $pingRc = Invoke-MokzCliWithTimeout -CliPath $cliExe -Arguments "--ping --no-autostart" -TimeoutMs $script:MokzGracefulCliTimeoutMs
            if ($pingRc -eq 0) {
                $started = $true
                break
            }
        }
    } catch {
    }

    if (-not $started) {
        Write-Host "  [補足] 通常権限 (Medium IL) での変換サーバー即時起動を確認できませんでした。High IL でのフォールバック起動は行いません。" -ForegroundColor Yellow
    }

    Write-Host ""
    if ($isUpgrade) {
        Write-Host "更新インストールが完了しました！" -ForegroundColor Green
    } else {
        Write-Host "インストールが完了しました！" -ForegroundColor Green
    }
    if ($started) {
        Write-Host "  新変換サーバー起動確認: OK" -ForegroundColor Green
    } else {
        Write-Host "  Windows から再サインインすると変換サーバーが通常権限で自動起動します（または初回入力時に自動起動します）。" -ForegroundColor Yellow
    }
    if ($defaultImeSet) {
        Write-Host "  既定の入力方式設定: OK (再起動後も Mokz Japanese IME が維持されます)" -ForegroundColor Green
    } else {
        Write-Host "  タスクバーの言語切替または Win + Space で「Mokz Japanese IME」を選択してください。"
    }
    if ($hadLocked -or $isUpgrade) {
        Write-Host "  ※ 更新前から起動していたアプリ（Explorer / ブラウザ / メモ帳等）が旧 DLL をメモリ上に保持している場合があります。" -ForegroundColor Yellow
        Write-Host "     最新 DLL を反映するには、該当アプリを再起動するか Windows から一度サインアウトして再サインインしてください。" -ForegroundColor Yellow
    }

    $configureScript = Join-Path $InstallDir "configure.ps1"
    $mokzConfigExe   = Join-Path $InstallDir "mokz.exe"
    if (-not $NoWizard -and
        [Environment]::UserInteractive -and
        -not [Console]::IsInputRedirected -and
        (Test-Path -LiteralPath $configureScript) -and
        (Test-Path -LiteralPath $mokzConfigExe)) {
        if (Test-MokzIsSameInteractiveUser) {
            try {
                $powershellExe = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
                & $powershellExe -NoProfile -ExecutionPolicy Bypass -File $configureScript -MokzExe $mokzConfigExe -WizardMode | Out-Null
                if ($LASTEXITCODE -ne 0) {
                    Write-Host "  [警告] 初期設定ダイアログが異常終了しました (終了コード: $LASTEXITCODE)。再サインイン後にスタートメニュー「Mokz 設定」から設定してください。" -ForegroundColor Yellow
                }
            } catch {
                Write-Host "  [警告] 初期設定ダイアログをスキップしました: $($_.Exception.Message)" -ForegroundColor Yellow
            }
        } else {
            Write-Host "  [補足] 昇格中の実行ユーザーと対話サインイン中ユーザーが異なる（または判定不能）ため、管理者側プロファイルへの誤書込を防ぐ目的で初期設定ダイアログをスキップしました。" -ForegroundColor Yellow
            Write-Host "         再サインイン後に通常ユーザー権限でスタートメニュー「Mokz 設定」または `"$(Join-Path $InstallDir 'mokz_settings.exe')`" を開いて設定してください。" -ForegroundColor Yellow
        }
    }
    Write-Host "  ※ 設定（Mozc / MS-IME 互換・ユーザー辞書・学習機能）は後からスタートメニュー「Mokz 設定」・通知領域アイコン・`"$(Join-Path $InstallDir 'mokz_settings.exe')`"・`"$(Join-Path $InstallDir 'configure.bat')`" または `"$mokzConfigExe config`" で変更できます。"
} catch {
    $exitCode = 1
    Write-Host ""
    Write-Host "[エラー] インストールに失敗しました: $($_.Exception.Message)" -ForegroundColor Red
} finally {
    if ($stageDir -and (Test-Path -LiteralPath $stageDir)) {
        Remove-Item -LiteralPath $stageDir -Recurse -Force -Confirm:$false -ErrorAction SilentlyContinue
    }
}

Wait-ExitPause
exit $exitCode
