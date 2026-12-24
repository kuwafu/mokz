param(
    [string]$Version = "",
    [string]$X64BuildDir = "build\win-x64",
    [string]$X86BuildDir = "build\win-x86",
    [string]$DataDir = "",
    [string]$OutputDir = "dist"
)

$ErrorActionPreference = "Stop"

function Assert-MokzValidPackageVersion {
    param([string]$Value)

    if ([string]::IsNullOrWhiteSpace($Value)) {
        throw "バージョン文字列が空です。"
    }
    if ($Value.Contains("..") -or
        $Value.Contains("/") -or
        $Value.Contains("\") -or
        $Value.EndsWith(".") -or
        ($Value -notmatch '\A[0-9A-Za-z][0-9A-Za-z._-]*\z')) {
        throw "不正なバージョン文字列です（英数字・'.'・'_'・'-' のみ許可、パス区切り・'..'・末尾 '.' は不可）: $Value"
    }
}

$scriptDir = $PSScriptRoot
$repoRoot  = (Resolve-Path (Join-Path $scriptDir "..\..")).Path

if ([string]::IsNullOrWhiteSpace($Version)) {
    $cmakePath = Join-Path $repoRoot "CMakeLists.txt"
    $cmakeText = [System.IO.File]::ReadAllText($cmakePath, [System.Text.Encoding]::UTF8)
    $m = [regex]::Match($cmakeText, '(?m)^project\([^)]*\bVERSION\s+([0-9]+\.[0-9]+\.[0-9]+)')
    if (-not $m.Success) {
        throw "CMakeLists.txt から VERSION を取得できませんでした: $cmakePath"
    }
    $Version = $m.Groups[1].Value
}

Assert-MokzValidPackageVersion -Value $Version

function Resolve-RepoPath {
    param([string]$PathValue)
    if ([System.IO.Path]::IsPathRooted($PathValue)) {
        return $PathValue
    }
    return (Join-Path $repoRoot $PathValue)
}

$x64Dir = Resolve-RepoPath $X64BuildDir
$x86Dir = Resolve-RepoPath $X86BuildDir
$outDir = Resolve-RepoPath $OutputDir

$serverExe   = Join-Path $x64Dir "frontends\windows\server\Release\mokz_server.exe"
$settingsExe = Join-Path $x64Dir "frontends\windows\settings\Release\mokz_settings.exe"
$tsfX64Dll   = Join-Path $x64Dir "frontends\windows\tsf\Release\mokz_tsf_x64.dll"
$tsfX86Dll   = Join-Path $x86Dir "frontends\windows\tsf\Release\mokz_tsf_x86.dll"
$cliExe      = Join-Path $x64Dir "frontends\windows\cli\Release\mokz_ipc_cli.exe"
$mokzCfgExe  = Join-Path $x64Dir "cli\Release\mokz.exe"

foreach ($bin in @($serverExe, $settingsExe, $tsfX64Dll, $tsfX86Dll, $cliExe, $mokzCfgExe)) {
    if (-not (Test-Path -LiteralPath $bin)) {
        throw "必須バイナリが見つかりません: $bin"
    }
}

# 辞書・言語モデルデータ探索
$dataCandidates = @()
if ($DataDir) {
    $dataCandidates += [PSCustomObject]@{ Path = (Resolve-RepoPath $DataDir); Source = "explicit" }
} else {
    $dataCandidates += [PSCustomObject]@{ Path = (Join-Path $x64Dir "frontends\windows\server\Release\data"); Source = "build" }
    if (-not [string]::IsNullOrWhiteSpace($env:ProgramData)) {
        $dataCandidates += [PSCustomObject]@{ Path = (Join-Path $env:ProgramData "Mokz\data"); Source = "programdata" }
    }
    $dataCandidates += [PSCustomObject]@{ Path = (Join-Path $repoRoot "data"); Source = "repo" }
}

$resolvedDataDir = ""
$resolvedDataSource = ""
foreach ($cand in $dataCandidates) {
    if ($cand.Path -and
        (Test-Path -LiteralPath (Join-Path $cand.Path "dict.bin")) -and
        (Test-Path -LiteralPath (Join-Path $cand.Path "kenlm.binary")) -and
        (Test-Path -LiteralPath (Join-Path $cand.Path "reranker.bin"))) {
        $resolvedDataDir = $cand.Path
        $resolvedDataSource = $cand.Source
        break
    }
}
if (-not $resolvedDataDir) {
    throw "辞書・言語モデルデータ (dict.bin, kenlm.binary, reranker.bin) が見つかりません。-DataDir で指定してください。"
}
if ($resolvedDataSource -eq "programdata") {
    Write-Warning "-DataDir 未指定かつビルド出力にモデルがないため、ProgramData ($resolvedDataDir) へフォールバックします。配布用ビルドでは -DataDir の明示指定を推奨します。"
}

Write-Host "=== Mokz Windows x64 配布 ZIP パッケージング (v$Version) ===" -ForegroundColor Cyan
Write-Host "  x64 Build : $x64Dir"
Write-Host "  x86 Build : $x86Dir"
Write-Host "  Data Dir  : $resolvedDataDir"

$zipName  = "mokz-v$Version-windows-x64.zip"
$zipPath  = Join-Path $outDir $zipName
$stageDir = Join-Path ([System.IO.Path]::GetTempPath()) ("mokz-win-pkg-" + [System.Guid]::NewGuid().ToString("N"))

try {
    $stageBinDir  = Join-Path $stageDir "bin"
    $stageDataDir = Join-Path $stageBinDir "data"
    New-Item -ItemType Directory -Path $stageDataDir -Force | Out-Null

    # ZIP ルートにはユーザー操作用の 3 ファイルのみ配置
    Copy-Item -LiteralPath (Join-Path $scriptDir "install.bat")   -Destination (Join-Path $stageDir "install.bat")   -Force
    Copy-Item -LiteralPath (Join-Path $scriptDir "uninstall.bat") -Destination (Join-Path $stageDir "uninstall.bat") -Force

    $readmeRaw = [System.IO.File]::ReadAllText((Join-Path $scriptDir "README.txt"), [System.Text.Encoding]::UTF8)
    $readmeRendered = $readmeRaw.Replace("{{VERSION}}", $Version).Replace("`r`n", "`n").Replace("`n", "`r`n")
    [System.IO.File]::WriteAllText(
        (Join-Path $stageDir "README.txt"),
        $readmeRendered,
        (New-Object System.Text.UTF8Encoding($false))
    )

    # bin/ サブフォルダにバイナリ・本体スクリプト・ライセンス・辞書データを格納
    Copy-Item -LiteralPath $serverExe   -Destination (Join-Path $stageBinDir "mokz_server.exe")   -Force
    Copy-Item -LiteralPath $settingsExe -Destination (Join-Path $stageBinDir "mokz_settings.exe") -Force
    Copy-Item -LiteralPath $tsfX64Dll   -Destination (Join-Path $stageBinDir "mokz_tsf_x64.dll")  -Force
    Copy-Item -LiteralPath $tsfX86Dll  -Destination (Join-Path $stageBinDir "mokz_tsf_x86.dll") -Force
    Copy-Item -LiteralPath $cliExe     -Destination (Join-Path $stageBinDir "mokz_ipc_cli.exe") -Force
    Copy-Item -LiteralPath $mokzCfgExe -Destination (Join-Path $stageBinDir "mokz.exe")         -Force
    Copy-Item -LiteralPath (Join-Path $scriptDir "mokz_deploy_helpers.ps1") -Destination (Join-Path $stageBinDir "mokz_deploy_helpers.ps1") -Force
    Copy-Item -LiteralPath (Join-Path $scriptDir "configure.ps1")           -Destination (Join-Path $stageBinDir "configure.ps1")           -Force
    Copy-Item -LiteralPath (Join-Path $scriptDir "configure.bat")           -Destination (Join-Path $stageBinDir "configure.bat")           -Force
    Copy-Item -LiteralPath (Join-Path $scriptDir "install.ps1")             -Destination (Join-Path $stageBinDir "install.ps1")             -Force
    Copy-Item -LiteralPath (Join-Path $scriptDir "uninstall.ps1")           -Destination (Join-Path $stageBinDir "uninstall.ps1")           -Force

    foreach ($lic in @("LICENSE", "THIRD_PARTY_LICENSES.md")) {
        $licPath = Join-Path $repoRoot $lic
        if (-not (Test-Path -LiteralPath $licPath -PathType Leaf)) {
            throw "必須ライセンスファイルが見つかりません: $licPath"
        }
        Copy-Item -LiteralPath $licPath -Destination (Join-Path $stageBinDir $lic) -Force
    }

    foreach ($model in @("dict.bin", "kenlm.binary", "reranker.bin")) {
        Copy-Item -LiteralPath (Join-Path $resolvedDataDir $model) -Destination (Join-Path $stageDataDir $model) -Force
    }
    $connPath = Join-Path $resolvedDataDir "connection.bin"
    if (Test-Path -LiteralPath $connPath) {
        Copy-Item -LiteralPath $connPath -Destination (Join-Path $stageDataDir "connection.bin") -Force
    }

    # 第2〜6段 新設 v2 アセット (dict_tools/ を正とし、不在時のみ $resolvedDataDir へフォールバック)
    $dictToolsDir = Join-Path $repoRoot "dict_tools"
    foreach ($v2Asset in @("en_dict.bin", "bio_tagger.bin", "reranker_v2.bin")) {
        $srcFromRepo = Join-Path $dictToolsDir $v2Asset
        $srcFromData = Join-Path $resolvedDataDir $v2Asset
        if (Test-Path -LiteralPath $srcFromRepo) {
            Copy-Item -LiteralPath $srcFromRepo -Destination (Join-Path $stageDataDir $v2Asset) -Force
        } elseif (Test-Path -LiteralPath $srcFromData) {
            Copy-Item -LiteralPath $srcFromData -Destination (Join-Path $stageDataDir $v2Asset) -Force
        } else {
            throw "必須 v2 アセットが見つかりません: $v2Asset (dict_tools/ または $resolvedDataDir)"
        }
    }

    # ルート構成の厳格検証（install.bat, uninstall.bat, README.txt の 3 ファイル + bin/ のみ）
    $rootFiles = @(Get-ChildItem -LiteralPath $stageDir -File | Select-Object -ExpandProperty Name | Sort-Object)
    $expectedRootFiles = @("install.bat", "README.txt", "uninstall.bat") | Sort-Object
    if (($rootFiles -join ",") -ne ($expectedRootFiles -join ",")) {
        throw "ZIP ルートのファイル構成が仕様と一致しません: $($rootFiles -join ', ')"
    }
    $rootDirs = @(Get-ChildItem -LiteralPath $stageDir -Directory | Select-Object -ExpandProperty Name)
    if (($rootDirs -join ",") -ne "bin") {
        throw "ZIP ルートのディレクトリ構成が仕様と一致しません: $($rootDirs -join ', ')"
    }

    New-Item -ItemType Directory -Path $outDir -Force | Out-Null
    if (Test-Path -LiteralPath $zipPath) {
        Remove-Item -LiteralPath $zipPath -Force
    }

    Add-Type -AssemblyName System.IO.Compression.FileSystem
    [System.IO.Compression.ZipFile]::CreateFromDirectory(
        $stageDir,
        $zipPath,
        [System.IO.Compression.CompressionLevel]::Optimal,
        $false
    )

    $zipInfo = Get-Item -LiteralPath $zipPath
    Write-Host "生成完了: $($zipInfo.FullName) ($([Math]::Round($zipInfo.Length / 1MB, 2)) MB)" -ForegroundColor Green

    # ZIP エントリ一覧を出力して検証
    $archive = [System.IO.Compression.ZipFile]::OpenRead($zipPath)
    try {
        Write-Host "ZIP エントリ一覧:"
        foreach ($entry in ($archive.Entries | Sort-Object FullName)) {
            Write-Host ("  {0,-42} {1,12:N0} bytes" -f $entry.FullName, $entry.Length)
        }
    } finally {
        $archive.Dispose()
    }
} finally {
    if (Test-Path -LiteralPath $stageDir) {
        Remove-Item -LiteralPath $stageDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}
