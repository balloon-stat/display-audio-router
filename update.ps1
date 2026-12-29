$ErrorActionPreference = 'Stop'

$sourceDirectory = Split-Path -Parent $MyInvocation.MyCommand.Path
$sourceExe = Join-Path $sourceDirectory 'display-audio-router.exe'
$sourceExtension = Join-Path $sourceDirectory 'extension'
$manifestPath = Join-Path $env:LOCALAPPDATA 'display-audio-router\native-host-manifest.json'

if (-not (Test-Path -LiteralPath $sourceExe)) {
    throw '新しい display-audio-router.exe が見つかりません。ZIPを展開したフォルダから実行してください。'
}
if (-not (Test-Path -LiteralPath $manifestPath)) {
    throw '現在のインストール先が分かりません。display-audio-routerを一度起動してから実行してください。'
}

$manifest = Get-Content -LiteralPath $manifestPath -Raw -Encoding UTF8 | ConvertFrom-Json
$installedExe = [string]$manifest.path
if ([string]::IsNullOrWhiteSpace($installedExe)) {
    throw '現在のインストール先が分かりません。'
}
$installedDirectory = Split-Path -Parent $installedExe
$installedExtension = Join-Path $installedDirectory 'extension'

if ([IO.Path]::GetFullPath($sourceDirectory) -eq [IO.Path]::GetFullPath($installedDirectory)) {
    throw '現在のフォルダへ上書き展開せず、新しい版を別のフォルダへ展開してから実行してください。'
}

Write-Host "更新先: $installedDirectory"

$backupExe = $null
if (Test-Path -LiteralPath $installedExe) {
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
    $backupExe = "$installedExe.old-$stamp"
    # A running executable can be renamed even though it cannot be
    # overwritten. The old resident app and native host keep running
    # from the renamed file until they are stopped below.
    Rename-Item -LiteralPath $installedExe -NewName (Split-Path -Leaf $backupExe)
}

try {
    Copy-Item -LiteralPath $sourceExe -Destination $installedExe
    if (Test-Path -LiteralPath $sourceExtension) {
        New-Item -ItemType Directory -Force -Path $installedExtension | Out-Null
        Copy-Item -Path (Join-Path $sourceExtension '*') -Destination $installedExtension -Recurse -Force
    }
} catch {
    if ($backupExe -and (Test-Path -LiteralPath $backupExe)) {
        Remove-Item -LiteralPath $installedExe -Force -ErrorAction SilentlyContinue
        Rename-Item -LiteralPath $backupExe -NewName (Split-Path -Leaf $installedExe)
    }
    throw
}

# Stop the old resident app and native host. If the Edge extension
# reconnects after this, it starts the new executable.
Get-Process -Name 'display-audio-router' -ErrorAction SilentlyContinue |
    Where-Object { $_.Path -eq $backupExe -or $_.Path -eq $installedExe } |
    Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 500

if ($backupExe -and (Test-Path -LiteralPath $backupExe)) {
    Remove-Item -LiteralPath $backupExe -Force -ErrorAction SilentlyContinue
    if (Test-Path -LiteralPath $backupExe) {
        Write-Host "古い実行ファイルが残っています。Windows再起動後に削除できます: $backupExe"
    }
}

Start-Process -FilePath $installedExe -WorkingDirectory $installedDirectory
Write-Host '更新しました。Edgeの edge://extensions で拡張機能の再読み込みボタンを押してください。'
Write-Host 'このウィンドウが閉じたら、コピー元フォルダは削除できます。'
