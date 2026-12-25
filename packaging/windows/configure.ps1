param(
    [string]$MokzExe = "",
    [switch]$WizardMode
)

$ErrorActionPreference = "Stop"

function Resolve-MokzCliPath {
    param([string]$ExplicitPath)

    if (-not [string]::IsNullOrWhiteSpace($ExplicitPath)) {
        if (Test-Path -LiteralPath $ExplicitPath -PathType Leaf) {
            return $ExplicitPath
        }
        return ""
    }

    $candidates = @(
        (Join-Path $PSScriptRoot "mokz.exe"),
        (Join-Path $env:ProgramFiles "Mokz\mokz.exe")
    )
    foreach ($cand in $candidates) {
        if ($cand -and (Test-Path -LiteralPath $cand -PathType Leaf)) {
            return $cand
        }
    }
    return ""
}

function Invoke-MokzConfigCli {
    param(
        [Parameter(Mandatory = $true)]
        [string]$ExePath,
        [Parameter(Mandatory = $true)]
        [string]$Arguments
    )

    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName               = $ExePath
    $psi.Arguments              = $Arguments
    $psi.UseShellExecute        = $false
    $psi.CreateNoWindow         = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError  = $true
    $psi.StandardOutputEncoding = [System.Text.Encoding]::UTF8
    $psi.StandardErrorEncoding  = [System.Text.Encoding]::UTF8

    $proc = New-Object System.Diagnostics.Process
    $proc.StartInfo = $psi
    try {
        [void]$proc.Start()
        $stdoutTask = $proc.StandardOutput.ReadToEndAsync()
        $stderrTask = $proc.StandardError.ReadToEndAsync()
        $proc.WaitForExit()
        $stdout = $stdoutTask.GetAwaiter().GetResult()
        $stderr = $stderrTask.GetAwaiter().GetResult()
        return [PSCustomObject]@{
            ExitCode = [int]$proc.ExitCode
            StdOut   = $stdout
            StdErr   = $stderr
        }
    } finally {
        $proc.Dispose()
    }
}

function Read-CurrentMokzConfig {
    param([string]$ExePath)

    $cfg = [PSCustomObject]@{
        Profile         = "mozc"
        UserDict        = $true
        UserDictRescore = $true
        Learning        = $true
        LearningRescore = $true
        ConfigPath      = (Join-Path $env:LOCALAPPDATA "Mokz\config.ini")
        Loaded          = $false
    }

    if (-not $ExePath) {
        return $cfg
    }

    try {
        $res = Invoke-MokzConfigCli -ExePath $ExePath -Arguments "config --show"
        if ($res.ExitCode -ne 0) {
            return $cfg
        }
        $lines = $res.StdOut -split "\r?\n"
        foreach ($line in $lines) {
            $eq = $line.IndexOf("=")
            if ($eq -lt 1) {
                continue
            }
            $key = $line.Substring(0, $eq).Trim().ToLowerInvariant()
            $val = $line.Substring($eq + 1).Trim()
            switch ($key) {
                "profile" {
                    $v = $val.ToLowerInvariant()
                    if ($v -eq "mozc" -or $v -eq "msime") {
                        $cfg.Profile = $v
                    }
                }
                "user_dict" {
                    $v = $val.ToLowerInvariant()
                    if ($v -eq "true")  { $cfg.UserDict = $true }
                    if ($v -eq "false") { $cfg.UserDict = $false }
                }
                "user_dict_rescore" {
                    $v = $val.ToLowerInvariant()
                    if ($v -eq "true")  { $cfg.UserDictRescore = $true }
                    if ($v -eq "false") { $cfg.UserDictRescore = $false }
                }
                "learning" {
                    $v = $val.ToLowerInvariant()
                    if ($v -eq "true")  { $cfg.Learning = $true }
                    if ($v -eq "false") { $cfg.Learning = $false }
                }
                "learning_rescore" {
                    $v = $val.ToLowerInvariant()
                    if ($v -eq "true")  { $cfg.LearningRescore = $true }
                    if ($v -eq "false") { $cfg.LearningRescore = $false }
                }
                "config_path" {
                    if ($val) {
                        $cfg.ConfigPath = $val
                    }
                }
            }
        }
        $cfg.Loaded = $true
    } catch {
        # 既定値のまま起動続行
    }
    return $cfg
}

$resolvedCli = Resolve-MokzCliPath -ExplicitPath $MokzExe
if (-not $resolvedCli) {
    if (-not [string]::IsNullOrWhiteSpace($MokzExe)) {
        throw "指定された mokz.exe が見つかりませんでした: $MokzExe"
    }
    throw "mokz.exe が見つかりませんでした。-MokzExe で指定するか、インストールフォルダ内から実行してください。"
}

Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
[System.Windows.Forms.Application]::EnableVisualStyles()

$current = Read-CurrentMokzConfig -ExePath $resolvedCli
$dataFolder = ""
if ($current.ConfigPath) {
    $dataFolder = Split-Path -Parent $current.ConfigPath
}
if (-not $dataFolder) {
    $dataFolder = Join-Path $env:LOCALAPPDATA "Mokz"
}

$form = New-Object System.Windows.Forms.Form
if ($WizardMode) {
    $form.Text = "Mokz 初期設定"
} else {
    $form.Text = "Mokz 設定"
}
$form.ClientSize      = New-Object System.Drawing.Size(390, 306)
$form.FormBorderStyle = [System.Windows.Forms.FormBorderStyle]::FixedDialog
$form.MaximizeBox     = $false
$form.MinimizeBox     = $false
$form.StartPosition   = [System.Windows.Forms.FormStartPosition]::CenterScreen

# 1. キー操作スタイル（2 択ラジオボタン）
$grpProfile = New-Object System.Windows.Forms.GroupBox
$grpProfile.Text     = "キー操作スタイル"
$grpProfile.Location = New-Object System.Drawing.Point(16, 14)
$grpProfile.Size     = New-Object System.Drawing.Size(358, 72)
$form.Controls.Add($grpProfile)

$radMozc = New-Object System.Windows.Forms.RadioButton
$radMozc.Text     = "Mozc 互換"
$radMozc.Location = New-Object System.Drawing.Point(16, 28)
$radMozc.AutoSize = $true
$radMozc.Checked  = ($current.Profile -ne "msime")
$grpProfile.Controls.Add($radMozc)

$radMsIme = New-Object System.Windows.Forms.RadioButton
$radMsIme.Text     = "MS-IME 互換"
$radMsIme.Location = New-Object System.Drawing.Point(160, 28)
$radMsIme.AutoSize = $true
$radMsIme.Checked  = ($current.Profile -eq "msime")
$grpProfile.Controls.Add($radMsIme)

# 2. ユーザー辞書（ON/OFF）＋子トグル
$chkUserDict = New-Object System.Windows.Forms.CheckBox
$chkUserDict.Text     = "ユーザー辞書を有効にする (user_dict)"
$chkUserDict.Location = New-Object System.Drawing.Point(20, 102)
$chkUserDict.AutoSize = $true
$chkUserDict.Checked  = [bool]$current.UserDict
$form.Controls.Add($chkUserDict)

$chkUserDictRescore = New-Object System.Windows.Forms.CheckBox
$chkUserDictRescore.Text     = "スコア再計算に反映する (user_dict_rescore)"
$chkUserDictRescore.Location = New-Object System.Drawing.Point(40, 126)
$chkUserDictRescore.AutoSize = $true
$chkUserDictRescore.Checked  = [bool]$current.UserDictRescore
$form.Controls.Add($chkUserDictRescore)

# 3. 学習機能（ON/OFF）＋子トグル
$chkLearning = New-Object System.Windows.Forms.CheckBox
$chkLearning.Text     = "学習機能を有効にする (learning)"
$chkLearning.Location = New-Object System.Drawing.Point(20, 156)
$chkLearning.AutoSize = $true
$chkLearning.Checked  = [bool]$current.Learning
$form.Controls.Add($chkLearning)

$chkLearningRescore = New-Object System.Windows.Forms.CheckBox
$chkLearningRescore.Text     = "スコア再計算に反映する (learning_rescore)"
$chkLearningRescore.Location = New-Object System.Drawing.Point(40, 180)
$chkLearningRescore.AutoSize = $true
$chkLearningRescore.Checked  = [bool]$current.LearningRescore
$form.Controls.Add($chkLearningRescore)

# 親が OFF のときは非破壊グレーアウト（Checked 値は保持）
$syncRescoreEnabled = {
    $chkUserDictRescore.Enabled = [bool]$chkUserDict.Checked
    $chkLearningRescore.Enabled = [bool]$chkLearning.Checked
}
$chkUserDict.Add_CheckedChanged($syncRescoreEnabled)
$chkLearning.Add_CheckedChanged($syncRescoreEnabled)
& $syncRescoreEnabled

# 4. 設定・辞書フォルダを開くボタン
$btnOpenDir = New-Object System.Windows.Forms.Button
$btnOpenDir.Text     = "設定・辞書フォルダを開く"
$btnOpenDir.Location = New-Object System.Drawing.Point(16, 216)
$btnOpenDir.Size     = New-Object System.Drawing.Size(200, 30)
$btnOpenDir.Add_Click({
    try {
        if (-not (Test-Path -LiteralPath $dataFolder)) {
            New-Item -ItemType Directory -Path $dataFolder -Force | Out-Null
        }
        $explorerExe = Join-Path $env:SystemRoot "explorer.exe"
        Start-Process -FilePath $explorerExe -ArgumentList "`"$dataFolder`"" | Out-Null
    } catch {
        [System.Windows.Forms.MessageBox]::Show(
            "フォルダを開けませんでした:`n$dataFolder`n$($_.Exception.Message)",
            "Mokz 設定",
            [System.Windows.Forms.MessageBoxButtons]::OK,
            [System.Windows.Forms.MessageBoxIcon]::Warning
        ) | Out-Null
    }
})
$form.Controls.Add($btnOpenDir)

# 保存 / キャンセル（ウィザード時はスキップ）
$btnSave = New-Object System.Windows.Forms.Button
$btnSave.Text         = "保存"
$btnSave.Location     = New-Object System.Drawing.Point(198, 260)
$btnSave.Size         = New-Object System.Drawing.Size(84, 30)
$btnSave.DialogResult = [System.Windows.Forms.DialogResult]::OK
$form.AcceptButton    = $btnSave
$form.Controls.Add($btnSave)

$btnCancel = New-Object System.Windows.Forms.Button
if ($WizardMode) {
    $btnCancel.Text = "スキップ"
} else {
    $btnCancel.Text = "キャンセル"
}
$btnCancel.Location     = New-Object System.Drawing.Point(290, 260)
$btnCancel.Size         = New-Object System.Drawing.Size(84, 30)
$btnCancel.DialogResult = [System.Windows.Forms.DialogResult]::Cancel
$form.CancelButton      = $btnCancel
$form.Controls.Add($btnCancel)

$dialogResult = $form.ShowDialog()
if ($dialogResult -ne [System.Windows.Forms.DialogResult]::OK) {
    $form.Dispose()
    exit 0
}

$selectedProfile         = if ($radMsIme.Checked) { "msime" } else { "mozc" }
$selectedUserDict        = if ($chkUserDict.Checked) { "on" } else { "off" }
$selectedUserDictRescore = if ($chkUserDictRescore.Checked) { "on" } else { "off" }
$selectedLearning        = if ($chkLearning.Checked) { "on" } else { "off" }
$selectedLearningRescore = if ($chkLearningRescore.Checked) { "on" } else { "off" }
$form.Dispose()

$saveArgs = "config --profile $selectedProfile --user-dict $selectedUserDict --user-dict-rescore $selectedUserDictRescore --learning $selectedLearning --learning-rescore $selectedLearningRescore"
$saveRes = Invoke-MokzConfigCli -ExePath $resolvedCli -Arguments $saveArgs
if ($saveRes.ExitCode -ne 0) {
    $detail = if ($saveRes.StdErr) { $saveRes.StdErr.Trim() } else { "終了コード: $($saveRes.ExitCode)" }
    [System.Windows.Forms.MessageBox]::Show(
        "設定の保存に失敗しました。`n$detail",
        "Mokz 設定",
        [System.Windows.Forms.MessageBoxButtons]::OK,
        [System.Windows.Forms.MessageBoxIcon]::Error
    ) | Out-Null
    exit 1
}

if (-not $WizardMode) {
    [System.Windows.Forms.MessageBox]::Show(
        "設定を保存しました。再インストール不要で自動的に反映されます。",
        "Mokz 設定",
        [System.Windows.Forms.MessageBoxButtons]::OK,
        [System.Windows.Forms.MessageBoxIcon]::Information
    ) | Out-Null
}
exit 0
