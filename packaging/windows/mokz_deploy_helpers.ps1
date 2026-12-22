# Mokz Windows インストール・更新・アンインストール共通ヘルパー (PowerShell 5.1 互換)
# 注意: このファイルは UTF-8 (BOM 付き) で保存すること。

$script:MokzServerProcessName          = "mokz_server"
$script:MokzServerExeFileName          = "mokz_server.exe"
$script:MokzGracefulCliTimeoutMs       = 2000
$script:MokzGracefulStopTimeoutSec     = 3
$script:MokzForceStopTimeoutSec        = 5
$script:MokzPollIntervalMs             = 200
$script:MokzMutexReleaseSettleMs       = 250
$script:MokzServerStartPingRetries     = 12
$script:MokzServerStartPingIntervalMs  = 250
$script:MokzBackupFilePattern          = "*.old.*"
$script:MokzMoveFileDelayUntilReboot   = 0x4

function Test-MokzIsAdministrator {
    $identity  = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Register-MokzDeleteOnReboot {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    if (-not $Path) {
        return $false
    }

    try {
        if (-not ("MokzNativeMoveFile" -as [type])) {
            Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class MokzNativeMoveFile {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool MoveFileEx(string lpExistingFileName, string lpNewFileName, int dwFlags);
}
"@
        }
        return [bool][MokzNativeMoveFile]::MoveFileEx($Path, $null, $script:MokzMoveFileDelayUntilReboot)
    } catch {
        return $false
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
        if (-not $proc.WaitForExit($TimeoutMs)) {
            try { $proc.Kill() } catch {}
            return -2
        }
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
            if ($expectedExePath -and ($procPath -ieq $expectedExePath)) {
                $preferred += $p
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
                Destination = $dest
                BackupPath  = $backupPath
                PlacedNew   = $false
            }
            [void]$journal.Add($entry)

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
            if ($e.PlacedNew -and (Test-Path -LiteralPath $e.Destination)) {
                try {
                    Remove-Item -LiteralPath $e.Destination -Force -ErrorAction Stop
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
