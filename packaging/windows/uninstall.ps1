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

function Test-MokzIsAdministrator {
    $identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-MokzRegisteredInstallDir {
    try {
        $regVal = Get-ItemProperty -LiteralPath "HKLM:\SOFTWARE\Mokz" -Name "ServerPath" -ErrorAction SilentlyContinue
        if ($null -ne $regVal -and $regVal.ServerPath) {
            $serverFull = [System.IO.Path]::GetFullPath([string]$regVal.ServerPath)
            $serverDir  = [System.IO.Path]::GetDirectoryName($serverFull)
            if ($serverDir) {
                return $serverDir.TrimEnd('\')
            }
        }
    } catch {
    }
    return ""
}

function Assert-MokzSafeInstallDir {
    param(
        [string]$InstallDir = ""
    )

    if ([string]::IsNullOrWhiteSpace($InstallDir)) {
        throw "インストール先パスが空です。"
    }
    if ($InstallDir -match '[\x00-\x1F\x7F]') {
        throw "インストール先パスに制御文字が含まれています。"
    }
    if (-not [System.IO.Path]::IsPathRooted($InstallDir) -or $InstallDir -match '^[A-Za-z]:(?![\\/])') {
        throw "インストール先パスは絶対パスで指定してください: $InstallDir"
    }

    $normalized = ""
    try {
        $normalized = [System.IO.Path]::GetFullPath($InstallDir).TrimEnd('\')
    } catch {
        throw "インストール先パスを正規化できません: $InstallDir ($($_.Exception.Message))"
    }

    if ([string]::IsNullOrEmpty($normalized) -or $normalized -match '^[A-Za-z]:$') {
        throw "ドライブルートはアンインストール対象に指定できません: $InstallDir"
    }

    $protectedDirs = @(
        $env:ProgramFiles,
        ${env:ProgramFiles(x86)},
        $env:SystemRoot,
        $env:LOCALAPPDATA,
        $env:APPDATA,
        $env:USERPROFILE,
        $env:ProgramData
    )
    foreach ($rawProtected in $protectedDirs) {
        if ([string]::IsNullOrWhiteSpace($rawProtected)) {
            continue
        }
        $protected = [System.IO.Path]::GetFullPath($rawProtected).TrimEnd('\')
        if ($normalized -ieq $protected) {
            throw "システムまたはユーザー保護ディレクトリはアンインストール対象に指定できません: $normalized"
        }
        if ($protected.StartsWith($normalized + '\', [System.StringComparison]::OrdinalIgnoreCase)) {
            throw "保護ディレクトリの親ディレクトリはアンインストール対象に指定できません: $normalized"
        }
    }

    if (-not [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
        $userDataDir = [System.IO.Path]::GetFullPath((Join-Path $env:LOCALAPPDATA "Mokz")).TrimEnd('\')
        if (($normalized -ieq $userDataDir) -or
            $normalized.StartsWith($userDataDir + '\', [System.StringComparison]::OrdinalIgnoreCase)) {
            throw "ユーザーデータディレクトリ (%LOCALAPPDATA%\Mokz) はアンインストール対象に指定できません: $normalized"
        }
    }

    $leaf = [System.IO.Path]::GetFileName($normalized)
    if ($leaf -ine "Mokz") {
        throw "インストール先の末尾ディレクトリ名が 'Mokz' ではないため中止しました: $normalized"
    }

    $regDir = Get-MokzRegisteredInstallDir
    $matchesRegistry = ($regDir -and ($normalized -ieq $regDir))
    $defaultInstallDir = ""
    if (-not [string]::IsNullOrWhiteSpace($env:ProgramFiles)) {
        $defaultInstallDir = [System.IO.Path]::GetFullPath((Join-Path $env:ProgramFiles "Mokz")).TrimEnd('\')
    }

    if ([System.IO.Directory]::Exists($normalized) -or [System.IO.File]::Exists($normalized)) {
        $rootInfo = Get-Item -LiteralPath $normalized -Force -ErrorAction Stop
        if (($rootInfo.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "インストール先自体がリパースポイント（シンボリックリンク／ジャンクション）のため中止しました: $normalized"
        }
        if (-not $rootInfo.PSIsContainer) {
            throw "インストール先がディレクトリではないため中止しました: $normalized"
        }

        $markers = @(
            "mokz_server.exe",
            "mokz_tsf_x64.dll",
            "mokz_tsf_x86.dll",
            "mokz_settings.exe",
            "mokz_ipc_cli.exe",
            "mokz.exe",
            "uninstall.ps1",
            "mokz_deploy_helpers.ps1"
        )
        $hasMarker = $false
        foreach ($m in $markers) {
            $mp = Join-Path $normalized $m
            if (Test-Path -LiteralPath $mp -PathType Leaf) {
                $hasMarker = $true
                break
            }
        }
        if (-not $matchesRegistry -and -not $hasMarker) {
            throw "指定パスは既知の Mokz インストール先（レジストリまたは構成ファイル）と一致しないため中止しました: $normalized"
        }
    } elseif (-not $matchesRegistry -and (-not $defaultInstallDir -or $normalized -ine $defaultInstallDir)) {
        throw "指定パスが存在せず、レジストリ登録とも一致しないため中止しました: $normalized"
    }

    return $normalized
}

function Assert-MokzNoReparsePoints {
    param(
        [Parameter(Mandatory = $true)]
        [string]$RootPath
    )

    if (-not [System.IO.Directory]::Exists($RootPath)) {
        return
    }

    $rootInfo = New-Object System.IO.DirectoryInfo($RootPath)
    if (($rootInfo.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw "リパースポイント（シンボリックリンク／ジャンクション）を検出したため削除を中止しました: $($rootInfo.FullName)"
    }

    $stack = New-Object 'System.Collections.Generic.Stack[string]'
    $stack.Push($rootInfo.FullName)

    while ($stack.Count -gt 0) {
        $currentDir = $stack.Pop()
        $dirInfo = New-Object System.IO.DirectoryInfo($currentDir)
        $entries = $dirInfo.EnumerateFileSystemInfos()
        foreach ($entry in $entries) {
            if (($entry.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                throw "リパースポイント（シンボリックリンク／ジャンクション）を検出したため削除を中止しました: $($entry.FullName)"
            }
            if ($entry -is [System.IO.DirectoryInfo]) {
                $stack.Push($entry.FullName)
            }
        }
    }
}

$exitCode = 0
try {
    # 3-5: パス検証やヘルパー読込の前に管理者権限チェックを最優先実行する
    if (-not (Test-MokzIsAdministrator)) {
        throw "管理者権限が必要です（対象: $InstallDir）。uninstall.bat を実行するか、管理者として起動した PowerShell から実行してください。"
    }

    $InstallDir = Assert-MokzSafeInstallDir -InstallDir $InstallDir
    Assert-MokzNoReparsePoints -RootPath $InstallDir

    # 管理者保護下のインストール先ヘルパーを優先読込し、旧版未配置時のみ同梱版へフォールバック
    $installedHelper = Join-Path $InstallDir "mokz_deploy_helpers.ps1"
    $bundledHelper   = Join-Path $PSScriptRoot "mokz_deploy_helpers.ps1"
    $helperPath = ""
    if (Test-Path -LiteralPath $installedHelper -PathType Leaf) {
        $helperPath = $installedHelper
    } elseif (Test-Path -LiteralPath $bundledHelper -PathType Leaf) {
        $bundledItem = Get-Item -LiteralPath $bundledHelper -Force -ErrorAction Stop
        if (($bundledItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "同梱ヘルパースクリプトがリパースポイントのため読み込みを中止しました: $bundledHelper"
        }
        Write-Host "  [警告] インストール先に mokz_deploy_helpers.ps1 がないため同梱版を使用します（旧版互換）。" -ForegroundColor Yellow
        $helperPath = $bundledHelper
    } else {
        throw "必須ヘルパースクリプトが見つかりません: mokz_deploy_helpers.ps1"
    }
    . $helperPath

    if (Get-Command Assert-MokzNoAncestorReparsePoints -ErrorAction SilentlyContinue) {
        Assert-MokzNoAncestorReparsePoints -Path $InstallDir
    }

    Write-Host "=== Mokz Japanese IME for Windows アンインストール ===" -ForegroundColor Cyan

    Write-Host "[1/4] 稼働中の変換サーバーを停止しています..."
    $stopResult = Stop-MokzServerSafely `
        -CliCandidates @(
            (Join-Path $InstallDir "mokz_ipc_cli.exe")
        ) `
        -InstallDir $InstallDir
    if (-not $stopResult.Success) {
        Write-Host "  [警告] 一部の mokz_server.exe (PID: $($stopResult.RemainingPids -join ', ')) が残留しています。削除は再起動後予約へフォールバックします。" -ForegroundColor Yellow
    }

    Write-Host "[2/4] TSF TIP DLL (x64 / x86) の登録を解除しています..."
    $regsvr64 = Join-Path $env:SystemRoot "System32\regsvr32.exe"
    $dll64 = Join-Path $InstallDir "mokz_tsf_x64.dll"
    if (Test-Path -LiteralPath $dll64 -PathType Leaf) {
        Start-Process -FilePath $regsvr64 -ArgumentList @("/u", "/s", "`"$dll64`"") -Wait | Out-Null
    }

    $regsvr32 = Join-Path $env:SystemRoot "SysWOW64\regsvr32.exe"
    $dll32 = Join-Path $InstallDir "mokz_tsf_x86.dll"
    if ((Test-Path -LiteralPath $regsvr32 -PathType Leaf) -and (Test-Path -LiteralPath $dll32 -PathType Leaf)) {
        Start-Process -FilePath $regsvr32 -ArgumentList @("/u", "/s", "`"$dll32`"") -Wait | Out-Null
    }

    Write-Host "[3/4] レジストリ設定および自動起動を削除しています..."
    if (Get-Command Unregister-MokzServerLogonTask -ErrorAction SilentlyContinue) {
        [void](Unregister-MokzServerLogonTask)
    } else {
        try {
            $legacyTask = Get-ScheduledTask -TaskName "MokzServer" -TaskPath "\" -ErrorAction SilentlyContinue
            if ($null -ne $legacyTask) {
                Unregister-ScheduledTask -TaskName "MokzServer" -TaskPath "\" -Confirm:$false -ErrorAction Stop
            }
        } catch {
            Write-Host "  [警告] タスクスケジューラ削除に失敗しました: $($_.Exception.Message)" -ForegroundColor Yellow
        }
    }
    if (Get-Command Remove-MokzLegacyRunKey -ErrorAction SilentlyContinue) {
        [void](Remove-MokzLegacyRunKey)
    } else {
        $runKey = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run"
        if (Test-Path $runKey) {
            Remove-ItemProperty -Path $runKey -Name "MokzServer" -ErrorAction SilentlyContinue
        }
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
        Assert-MokzNoReparsePoints -RootPath $InstallDir
        try {
            Remove-Item -LiteralPath $InstallDir -Recurse -Force -Confirm:$false -ErrorAction Stop
        } catch {
            # 3-5: 一部の DLL が起動中アプリにロックされている場合は再起動後削除を予約する。
            # TOCTOU によるリパースポイント差し替えを防ぐため、再帰走査・削除直前・再起動後削除予約直前の
            # 各タイミングで ReparsePoint 属性を再検証する。
            $fallbackPaths = New-Object 'System.Collections.Generic.List[string]'
            $walkStack = New-Object 'System.Collections.Generic.Stack[string]'
            $rootLive = Get-Item -LiteralPath $InstallDir -Force -ErrorAction SilentlyContinue
            if ($null -ne $rootLive -and (($rootLive.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -eq 0)) {
                $walkStack.Push($rootLive.FullName)
            }
            while ($walkStack.Count -gt 0) {
                $curDir = $walkStack.Pop()
                try {
                    $dirInfo = New-Object System.IO.DirectoryInfo($curDir)
                    foreach ($entry in $dirInfo.EnumerateFileSystemInfos()) {
                        if (($entry.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                            Write-Host "  [警告] リパースポイントを検出したため削除および再起動時削除予約をスキップしました: $($entry.FullName)" -ForegroundColor Yellow
                            continue
                        }
                        $fallbackPaths.Add($entry.FullName)
                        if ($entry -is [System.IO.DirectoryInfo]) {
                            $walkStack.Push($entry.FullName)
                        }
                    }
                } catch {
                }
            }

            $fallbackPaths |
                Sort-Object { $_.Length } -Descending |
                ForEach-Object {
                    $targetPath = [string]$_
                    $liveItem = Get-Item -LiteralPath $targetPath -Force -ErrorAction SilentlyContinue
                    if ($null -eq $liveItem) {
                        return
                    }
                    if (($liveItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                        Write-Host "  [警告] リパースポイントを検出したため削除および再起動時削除予約をスキップしました: $targetPath" -ForegroundColor Yellow
                        return
                    }
                    try {
                        Remove-Item -LiteralPath $targetPath -Force -Confirm:$false -ErrorAction Stop
                    } catch {
                        $postItem = Get-Item -LiteralPath $targetPath -Force -ErrorAction SilentlyContinue
                        if ($null -eq $postItem) {
                            return
                        }
                        if (($postItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                            Write-Host "  [警告] リパースポイントへの差し替えを検出したため再起動時削除予約をスキップしました: $targetPath" -ForegroundColor Yellow
                            return
                        }
                        [void](Register-MokzDeleteOnReboot -Path $targetPath)
                        $needsReboot = $true
                    }
                }
            if (Test-Path -LiteralPath $InstallDir) {
                $dirLive = Get-Item -LiteralPath $InstallDir -Force -ErrorAction SilentlyContinue
                if ($null -ne $dirLive -and (($dirLive.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0)) {
                    Write-Host "  [警告] インストール先がリパースポイントに差し替えられたため削除および再起動時削除予約をスキップしました: $InstallDir" -ForegroundColor Yellow
                } elseif ($null -ne $dirLive) {
                    try {
                        Remove-Item -LiteralPath $InstallDir -Force -Confirm:$false -ErrorAction Stop
                    } catch {
                        $dirPost = Get-Item -LiteralPath $InstallDir -Force -ErrorAction SilentlyContinue
                        if ($null -ne $dirPost -and (($dirPost.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -eq 0)) {
                            [void](Register-MokzDeleteOnReboot -Path $InstallDir)
                            $needsReboot = $true
                        } elseif ($null -ne $dirPost) {
                            Write-Host "  [警告] インストール先がリパースポイントに差し替えられたため再起動時削除予約をスキップしました: $InstallDir" -ForegroundColor Yellow
                        }
                    }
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
