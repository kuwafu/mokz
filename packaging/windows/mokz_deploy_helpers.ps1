# Mokz Windows インストール・更新・アンインストール共通ヘルパー (PowerShell 5.1 互換)
# 注意: このファイルは UTF-8 (BOM 付き) で保存すること。

$script:MokzServerProcessName          = "mokz_server"
$script:MokzServerExeFileName          = "mokz_server.exe"
$script:MokzServerTaskName             = "MokzServer"
$script:MokzServerTaskPath             = "\"
$script:MokzLegacyRunKeyPath           = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run"
$script:MokzLegacyRunValueName         = "MokzServer"
$script:MokzGracefulCliTimeoutMs       = 2000
$script:MokzGracefulStopTimeoutSec     = 3
$script:MokzForceStopTimeoutSec        = 5
$script:MokzPollIntervalMs             = 200
$script:MokzMutexReleaseSettleMs       = 250
$script:MokzServerStartPingRetries     = 12
$script:MokzServerStartPingIntervalMs  = 250
$script:MokzBackupFilePattern          = "*.old.*"
$script:MokzSessionManagerSubKey       = "SYSTEM\CurrentControlSet\Control\Session Manager"
$script:MokzPendingFileRenameValueName = "PendingFileRenameOperations"

function Test-MokzIsAdministrator {
    $identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Test-MokzIsSameInteractiveUser {
    param(
        [string]$CurrentUserSid = "",
        [int]$SessionId = -1,
        [scriptblock]$ExplorerOwnerSidProvider = $null
    )

    try {
        if (-not $CurrentUserSid) {
            $CurrentUserSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
        }
        if ($SessionId -lt 0) {
            $SessionId = [System.Diagnostics.Process]::GetCurrentProcess().SessionId
        }
        if (-not $CurrentUserSid) {
            return $false
        }

        $ownerSids = @()
        if ($null -ne $ExplorerOwnerSidProvider) {
            $ownerSids = @(& $ExplorerOwnerSidProvider $SessionId)
        } else {
            $shells = @(Get-CimInstance -ClassName Win32_Process -Filter "Name='explorer.exe' AND SessionId=$SessionId" -ErrorAction Stop)
            foreach ($proc in $shells) {
                $sidRes = Invoke-CimMethod -InputObject $proc -MethodName GetOwnerSid -ErrorAction Stop
                if ($null -ne $sidRes -and $sidRes.ReturnValue -eq 0 -and -not [string]::IsNullOrWhiteSpace([string]$sidRes.Sid)) {
                    $ownerSids += [string]$sidRes.Sid
                } else {
                    return $false
                }
            }
        }

        if ($ownerSids.Count -eq 0) {
            return $false
        }
        foreach ($sid in $ownerSids) {
            if ([string]::IsNullOrWhiteSpace($sid) -or ($sid -ine $CurrentUserSid)) {
                return $false
            }
        }
        return $true
    } catch {
        return $false
    }
}

function ConvertTo-MokzNtPath {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    if ([string]::IsNullOrWhiteSpace($Path) -or ($Path -match '[\x00-\x1F\x7F]')) {
        return ""
    }

    if ($Path.StartsWith('\??\', [System.StringComparison]::Ordinal)) {
        return $Path
    }
    if ($Path.StartsWith('\\?\UNC\', [System.StringComparison]::OrdinalIgnoreCase)) {
        return '\??\UNC\' + $Path.Substring(8)
    }
    if ($Path.StartsWith('\\?\', [System.StringComparison]::Ordinal)) {
        return '\??\' + $Path.Substring(4)
    }

    $fullPath = [System.IO.Path]::GetFullPath($Path)
    if ($fullPath.StartsWith('\\', [System.StringComparison]::Ordinal)) {
        return '\??\UNC\' + $fullPath.Substring(2)
    }
    return '\??\' + $fullPath
}

function Merge-MokzPendingFileRenameOperations {
    param(
        [AllowNull()]
        [object]$ExistingValues,
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    $ntPath = ConvertTo-MokzNtPath -Path $Path
    if (-not $ntPath) {
        throw "PendingFileRenameOperations へ登録できない不正なパスです: $Path"
    }

    $list = New-Object 'System.Collections.Generic.List[string]'
    if ($null -ne $ExistingValues) {
        if ($ExistingValues -is [string]) {
            $list.Add($ExistingValues)
        } else {
            foreach ($item in $ExistingValues) {
                if ($null -eq $item) {
                    $list.Add("")
                } else {
                    $list.Add([string]$item)
                }
            }
        }
    }

    # REG_MULTI_SZ の異常な末尾単独空要素（偶数インデックスの空 src）は以降の項目を遮断するため除去する
    if (($list.Count % 2) -eq 1 -and $list[$list.Count - 1] -eq "") {
        $list.RemoveAt($list.Count - 1)
    }

    for ($i = 0; ($i + 1) -lt $list.Count; $i += 2) {
        if (($list[$i] -ieq $ntPath) -and ($list[$i + 1] -eq "")) {
            return [PSCustomObject]@{
                NtPath  = $ntPath
                Changed = $false
                Values  = [string[]]$list.ToArray()
            }
        }
    }

    $list.Add($ntPath)
    $list.Add("")
    return [PSCustomObject]@{
        NtPath  = $ntPath
        Changed = $true
        Values  = [string[]]$list.ToArray()
    }
}

function Register-MokzDeleteOnReboot {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [scriptblock]$ExistingValuesProvider = $null,
        [scriptblock]$ValuesWriter = $null
    )

    if ([string]::IsNullOrWhiteSpace($Path)) {
        return $false
    }

    $regKey = $null
    try {
        if (($null -ne $ExistingValuesProvider) -or ($null -ne $ValuesWriter)) {
            $existing = $null
            if ($null -ne $ExistingValuesProvider) {
                $existing = & $ExistingValuesProvider
            }
            $merged = Merge-MokzPendingFileRenameOperations -ExistingValues $existing -Path $Path
            if ($merged.Changed -and ($null -ne $ValuesWriter)) {
                & $ValuesWriter $merged.Values
            }
            return $true
        }

        $regKey = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($script:MokzSessionManagerSubKey, $true)
        if ($null -eq $regKey) {
            return $false
        }
        $existing = $regKey.GetValue(
            $script:MokzPendingFileRenameValueName,
            $null,
            [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames
        )
        $merged = Merge-MokzPendingFileRenameOperations -ExistingValues $existing -Path $Path
        if ($merged.Changed) {
            $regKey.SetValue(
                $script:MokzPendingFileRenameValueName,
                $merged.Values,
                [Microsoft.Win32.RegistryValueKind]::MultiString
            )
        }
        return $true
    } catch {
        return $false
    } finally {
        if ($null -ne $regKey) {
            $regKey.Dispose()
        }
    }
}

function Invoke-MokzCliWithTimeout {
    param(
        [Parameter(Mandatory = $true)]
        [string]$CliPath,
        [string]$Arguments = "--shutdown --no-autostart",
        [int]$TimeoutMs = $script:MokzGracefulCliTimeoutMs
    )

    if (-not $CliPath -or -not (Test-Path -LiteralPath $CliPath)) {
        return -1
    }

    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName               = $CliPath
    $psi.Arguments              = $Arguments
    $psi.UseShellExecute        = $false
    $psi.CreateNoWindow         = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError  = $true

    $proc = New-Object System.Diagnostics.Process
    $proc.StartInfo = $psi
    try {
        if (-not $proc.Start()) {
            return -1
        }
        # パイプバッファ詰まりによるデッドロックを防ぐため stdout/stderr を非同期排出する
        $stdoutTask = $proc.StandardOutput.ReadToEndAsync()
        $stderrTask = $proc.StandardError.ReadToEndAsync()
        if (-not $proc.WaitForExit($TimeoutMs)) {
            try { $proc.Kill() } catch {}
            return -2
        }
        try { [void]$stdoutTask.Wait(500) } catch {}
        try { [void]$stderrTask.Wait(500) } catch {}
        return [int]$proc.ExitCode
    } catch {
        return -1
    } finally {
        $proc.Dispose()
    }
}

function Get-MokzTargetServerProcesses {
    param(
        [string]$InstallDir = "",
        [string]$ProcessName = $script:MokzServerProcessName
    )

    $expectedExePath = ""
    if ($InstallDir) {
        $expectedExePath = Join-Path $InstallDir ($ProcessName + ".exe")
    }
    $expectedLeaf = $ProcessName + ".exe"

    $rawProcs = @(Get-Process -Name $ProcessName -ErrorAction SilentlyContinue)
    $preferred = @()
    $others    = @()

    foreach ($p in $rawProcs) {
        if ($p.ProcessName -ine $ProcessName) {
            continue
        }
        $procPath = ""
        try {
            $procPath = [string]$p.Path
        } catch {
            $procPath = ""
        }
        if ($procPath) {
            $leaf = Split-Path -Leaf $procPath
            if ($leaf -ine $expectedLeaf) {
                continue
            }
            if ($expectedExePath) {
                if ($procPath -ieq $expectedExePath) {
                    $preferred += $p
                }
                continue
            }
        }
        $others += $p
    }

    return @($preferred + $others)
}

function Stop-MokzServerSafely {
    param(
        [string[]]$CliCandidates = @(),
        [string]$InstallDir = "",
        [string]$ProcessName = $script:MokzServerProcessName,
        [int]$GracefulTimeoutSec = $script:MokzGracefulStopTimeoutSec,
        [int]$ForceTimeoutSec = $script:MokzForceStopTimeoutSec,
        [int]$PollIntervalMs = $script:MokzPollIntervalMs,
        [int]$MutexSettleMs = $script:MokzMutexReleaseSettleMs,
        [scriptblock]$ProcessProvider = $null,
        [scriptblock]$GracefulInvoker = $null,
        [scriptblock]$ForceStopInvoker = $null
    )

    $getProcs = {
        if ($null -ne $ProcessProvider) {
            return @(& $ProcessProvider)
        }
        return @(Get-MokzTargetServerProcesses -InstallDir $InstallDir -ProcessName $ProcessName)
    }

    $initialProcs = @(& $getProcs)
    if ($initialProcs.Count -eq 0) {
        return [PSCustomObject]@{
            InitialCount      = 0
            GracefulAttempted = $false
            StoppedGracefully = $false
            UsedForceKill     = $false
            RemainingPids     = @()
            RemainingCount    = 0
            Success           = $true
        }
    }

    # 第 1 段階: IPC ShutdownServer によるグレースフル終了
    # 旧 v1 サーバーとの HeaderError::VersionMismatch / 接続拒否 / タイムアウト時は
    # エラー停止せず第 2 段階の強制終了フォールバックへ進む。
    $gracefulAttempted = $false
    $gracefulAccepted  = $false

    if ($null -ne $GracefulInvoker) {
        $gracefulAttempted = $true
        try {
            $invRes = & $GracefulInvoker
            if ($invRes -eq $true -or $invRes -eq 0) {
                $gracefulAccepted = $true
            }
        } catch {
            $gracefulAccepted = $false
        }
    } else {
        $seenCli = @{}
        foreach ($cli in $CliCandidates) {
            if (-not $cli) { continue }
            $norm = $cli.ToLowerInvariant()
            if ($seenCli.ContainsKey($norm)) { continue }
            $seenCli[$norm] = $true
            if (Test-Path -LiteralPath $cli) {
                $gracefulAttempted = $true
                $rc = Invoke-MokzCliWithTimeout -CliPath $cli -Arguments "--shutdown --no-autostart" -TimeoutMs $script:MokzGracefulCliTimeoutMs
                if ($rc -eq 0) {
                    $gracefulAccepted = $true
                    break
                }
            }
        }
    }

    if ($gracefulAttempted) {
        $graceDeadline = (Get-Date).AddSeconds($GracefulTimeoutSec)
        while ((Get-Date) -lt $graceDeadline) {
            $alive = @(& $getProcs)
            if ($alive.Count -eq 0) {
                if ($MutexSettleMs -gt 0) {
                    Start-Sleep -Milliseconds $MutexSettleMs
                }
                return [PSCustomObject]@{
                    InitialCount      = $initialProcs.Count
                    GracefulAttempted = $true
                    StoppedGracefully = $true
                    UsedForceKill     = $false
                    RemainingPids     = @()
                    RemainingCount    = 0
                    Success           = $true
                }
            }
            if (-not $gracefulAccepted) {
                # CLI が即座に失敗（VersionMismatch / 接続拒否等）した場合は不要に長く待たず第 2 段階へ
                break
            }
            Start-Sleep -Milliseconds $PollIntervalMs
        }
    }

    # 第 2 段階: 強制終了フォールバック（プロセス完全終了と Mutex 解放をポーリング確認）
    $remaining = @(& $getProcs)
    $usedForce = $false
    if ($remaining.Count -gt 0) {
        $usedForce = $true
        if ($null -ne $ForceStopInvoker) {
            foreach ($p in $remaining) {
                try {
                    & $ForceStopInvoker $p | Out-Null
                } catch {
                }
            }
        } else {
            foreach ($p in $remaining) {
                try {
                    Stop-Process -Id $p.Id -Force -ErrorAction Stop
                } catch {
                    try {
                        $taskkillExe = Join-Path $env:SystemRoot "System32\taskkill.exe"
                        & $taskkillExe /F /PID $p.Id 2>$null | Out-Null
                    } catch {
                    }
                }
            }
        }

        $forceDeadline = (Get-Date).AddSeconds($ForceTimeoutSec)
        while ((Get-Date) -lt $forceDeadline) {
            $remaining = @(& $getProcs)
            if ($remaining.Count -eq 0) {
                break
            }
            if ($null -eq $ForceStopInvoker) {
                foreach ($p in $remaining) {
                    try {
                        $taskkillExe = Join-Path $env:SystemRoot "System32\taskkill.exe"
                        & $taskkillExe /F /PID $p.Id 2>$null | Out-Null
                    } catch {
                    }
                }
            }
            Start-Sleep -Milliseconds $PollIntervalMs
        }

        $remaining = @(& $getProcs)
        if ($remaining.Count -eq 0 -and $MutexSettleMs -gt 0) {
            Start-Sleep -Milliseconds $MutexSettleMs
        }
    }

    $remainingPids = @()
    foreach ($p in $remaining) {
        if ($null -ne $p -and $null -ne $p.Id) {
            $remainingPids += $p.Id
        }
    }

    return [PSCustomObject]@{
        InitialCount      = $initialProcs.Count
        GracefulAttempted = $gracefulAttempted
        StoppedGracefully = ($remaining.Count -eq 0 -and -not $usedForce)
        UsedForceKill     = $usedForce
        RemainingPids     = $remainingPids
        RemainingCount    = $remaining.Count
        Success           = ($remaining.Count -eq 0)
    }
}

function Remove-StaleMokzBackups {
    param(
        [Parameter(Mandatory = $true)]
        [string]$TargetDir
    )

    $removed     = 0
    $stillLocked = 0
    if (-not (Test-Path -LiteralPath $TargetDir)) {
        return [PSCustomObject]@{
            Removed     = 0
            StillLocked = 0
        }
    }

    $staleFiles = @(Get-ChildItem -LiteralPath $TargetDir -Filter $script:MokzBackupFilePattern -File -ErrorAction SilentlyContinue)
    foreach ($item in $staleFiles) {
        try {
            Remove-Item -LiteralPath $item.FullName -Force -ErrorAction Stop
            $removed++
        } catch {
            # 別プロセスが掴んでいる旧退避ファイルは警告なしでスキップする
            $stillLocked++
        }
    }

    return [PSCustomObject]@{
        Removed     = $removed
        StillLocked = $stillLocked
    }
}

function Get-MokzUniqueBackupPath {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Destination,
        [Parameter(Mandatory = $true)]
        [string]$Timestamp
    )

    $candidate = "$Destination.old.$Timestamp"
    if (-not (Test-Path -LiteralPath $candidate)) {
        return $candidate
    }

    $seq = 1
    while ($true) {
        $seqCandidate = "$Destination.old.$Timestamp.$seq"
        if (-not (Test-Path -LiteralPath $seqCandidate)) {
            return $seqCandidate
        }
        $seq++
    }
}

function Invoke-MokzAtomicBinarySwap {
    param(
        [Parameter(Mandatory = $true)]
        [hashtable[]]$FilePairs,
        [Parameter(Mandatory = $true)]
        [string]$TargetDir,
        [switch]$ScheduleDeleteOnRebootForLocked,
        [scriptblock]$CopyAction = $null
    )

    # 事前検証: 必須ソースが 1 つでも欠けていれば配置先へ一切触れずに中断する
    foreach ($pair in $FilePairs) {
        $isRequired = $true
        if ($pair.ContainsKey("Required")) {
            $isRequired = [bool]$pair["Required"]
        }
        if ($isRequired -and (-not $pair["Source"] -or -not (Test-Path -LiteralPath $pair["Source"]))) {
            throw "必須バイナリが見つかりません: $($pair['Source'])"
        }
    }

    if (-not (Test-Path -LiteralPath $TargetDir)) {
        New-Item -ItemType Directory -Path $TargetDir -Force | Out-Null
    }

    # 1. 前回更新時に残った未使用の退避ファイル (*.old.*) を掃除
    $staleResult = Remove-StaleMokzBackups -TargetDir $TargetDir

    # 2. セット全体をトランザクション風に差し替え（途中失敗時は逆順ロールバック）
    $journal   = New-Object System.Collections.ArrayList
    $timestamp = Get-Date -Format "yyyyMMddHHmmss"

    try {
        foreach ($pair in $FilePairs) {
            $src  = [string]$pair["Source"]
            $dest = [string]$pair["Destination"]
            $isRequired = $true
            if ($pair.ContainsKey("Required")) {
                $isRequired = [bool]$pair["Required"]
            }

            if (-not $src -or -not (Test-Path -LiteralPath $src)) {
                if ($isRequired) {
                    throw "必須バイナリが見つかりません: $src"
                }
                continue
            }

            $backupPath = ""
            if (Test-Path -LiteralPath $dest) {
                $backupPath = Get-MokzUniqueBackupPath -Destination $dest -Timestamp $timestamp
                Move-Item -LiteralPath $dest -Destination $backupPath -Force -ErrorAction Stop
            }

            $entry = [PSCustomObject]@{
                Destination   = $dest
                BackupPath    = $backupPath
                AttemptedCopy = $false
                PlacedNew     = $false
            }
            [void]$journal.Add($entry)

            $entry.AttemptedCopy = $true
            if ($null -ne $CopyAction) {
                & $CopyAction $src $dest
            } else {
                Copy-Item -LiteralPath $src -Destination $dest -Force -ErrorAction Stop
            }
            $entry.PlacedNew = $true
        }
    } catch {
        $origErr = $_.Exception.Message
        $rollbackErrors = @()
        for ($i = $journal.Count - 1; $i -ge 0; $i--) {
            $e = $journal[$i]
            if (($e.PlacedNew -or $e.AttemptedCopy) -and (Test-Path -LiteralPath $e.Destination)) {
                try {
                    Remove-Item -LiteralPath $e.Destination -Force -Confirm:$false -ErrorAction Stop
                } catch {
                    $rollbackErrors += "新規配置ファイルの削除失敗 ($($e.Destination)): $($_.Exception.Message)"
                }
            }
            if ($e.BackupPath -and (Test-Path -LiteralPath $e.BackupPath)) {
                try {
                    Move-Item -LiteralPath $e.BackupPath -Destination $e.Destination -Force -ErrorAction Stop
                } catch {
                    $rollbackErrors += "旧ファイルの復元失敗 ($($e.BackupPath) -> $($e.Destination)): $($_.Exception.Message)"
                }
            }
        }

        if ($rollbackErrors.Count -gt 0) {
            throw "バイナリ差し替え中にエラーが発生し、ロールバックにも一部失敗しました。原因: $origErr / ロールバック詳細: $($rollbackErrors -join '; ')"
        }
        throw "バイナリ差し替え中にエラーが発生したため、旧ファイルへロールバックしました。原因: $origErr"
    }

    # 3. セット全体の配置完了後に退避ファイルを掃除（別プロセスがロック中の DLL 退避ファイルは保持）
    $lockedBackups = @()
    foreach ($entry in $journal) {
        if ($entry.BackupPath -and (Test-Path -LiteralPath $entry.BackupPath)) {
            try {
                Remove-Item -LiteralPath $entry.BackupPath -Force -ErrorAction Stop
            } catch {
                $lockedBackups += $entry.BackupPath
                if ($ScheduleDeleteOnRebootForLocked) {
                    [void](Register-MokzDeleteOnReboot -Path $entry.BackupPath)
                }
            }
        }
    }

    return [PSCustomObject]@{
        Success          = $true
        HadLockedReplace = ($lockedBackups.Count -gt 0)
        LockedBackups    = $lockedBackups
        ReplacedCount    = $journal.Count
        StaleRemoved     = $staleResult.Removed
        StaleStillLocked = $staleResult.StillLocked
    }
}

function Remove-MokzLegacyRunKey {
    if (Test-Path $script:MokzLegacyRunKeyPath) {
        $existing = Get-ItemProperty -LiteralPath $script:MokzLegacyRunKeyPath -Name $script:MokzLegacyRunValueName -ErrorAction SilentlyContinue
        if ($null -ne $existing) {
            Remove-ItemProperty -LiteralPath $script:MokzLegacyRunKeyPath -Name $script:MokzLegacyRunValueName -ErrorAction SilentlyContinue
            return $true
        }
    }
    return $false
}

function Register-MokzServerLogonTask {
    param(
        [Parameter(Mandatory = $true)]
        [string]$ServerExePath
    )

    try {
        $workDir = Split-Path -Parent $ServerExePath
        $usersGroup = "BUILTIN\Users"
        try {
            $sid = New-Object System.Security.Principal.SecurityIdentifier("S-1-5-32-545")
            $usersGroup = $sid.Translate([System.Security.Principal.NTAccount]).Value
        } catch {
            $usersGroup = "BUILTIN\Users"
        }

        $action = New-ScheduledTaskAction -Execute $ServerExePath -WorkingDirectory $workDir
        $trigger = New-ScheduledTaskTrigger -AtLogOn
        $trigger.Delay = "PT0S"

        # 全対話ユーザーのログオン時に各自の通常権限 (Medium IL / Limited) で起動する
        $principal = New-ScheduledTaskPrincipal -GroupId $usersGroup -RunLevel Limited

        $settings = New-ScheduledTaskSettingsSet `
            -AllowStartIfOnBatteries `
            -DontStopIfGoingOnBatteries `
            -ExecutionTimeLimit ([TimeSpan]::Zero) `
            -MultipleInstances IgnoreNew `
            -RestartCount 3 `
            -RestartInterval (New-TimeSpan -Minutes 1)
        $settings.Priority = 4

        Register-ScheduledTask `
            -TaskName $script:MokzServerTaskName `
            -TaskPath $script:MokzServerTaskPath `
            -Action $action `
            -Trigger $trigger `
            -Principal $principal `
            -Settings $settings `
            -Description "Mokz Japanese IME Conversion Server" `
            -Force | Out-Null
        return $true
    } catch {
        Write-Host "  [警告] タスクスケジューラ登録に失敗しました: $($_.Exception.Message)" -ForegroundColor Yellow
        return $false
    }
}

function Unregister-MokzServerLogonTask {
    try {
        $existing = Get-ScheduledTask -TaskName $script:MokzServerTaskName -TaskPath $script:MokzServerTaskPath -ErrorAction SilentlyContinue
        if ($null -ne $existing) {
            Unregister-ScheduledTask -TaskName $script:MokzServerTaskName -TaskPath $script:MokzServerTaskPath -Confirm:$false -ErrorAction Stop
        }
        return $true
    } catch {
        Write-Host "  [警告] タスクスケジューラ削除に失敗しました: $($_.Exception.Message)" -ForegroundColor Yellow
        return $false
    }
}
