# Silently installs, verifies, reinstalls, and uninstalls a
# Switchblade-<version>-windows-x64-setup.exe into an isolated directory with
# /TASKS="" so the user's PATH and Run registry value are not modified.
#
#   scripts/test-windows-installer.ps1 `
#     -InstallerPath dist\Switchblade-0.1.0-windows-x64-setup.exe `
#     -ExpectedVersion 0.1.0 -ExpectedChannel dev [-RequireSigned] [-InstallDir <dir>]
#
# Note: Inno Setup still writes the per-user Apps & Features entry, Start Menu
# shortcut, and HKCU\Software\Classes\switchblade URL protocol key during the
# test, then removes them on uninstall. The script refuses to run if any
# already exists so it never clobbers a real install.
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string]$InstallerPath,
    [Parameter(Mandatory)] [string]$ExpectedVersion,
    [Parameter(Mandatory)] [string]$ExpectedChannel,
    [switch]$RequireSigned,
    [string]$InstallDir
)
$ErrorActionPreference = 'Stop'

if (-not (Test-Path -LiteralPath $InstallerPath -PathType Leaf)) {
    throw "Installer not found: $InstallerPath"
}
$InstallerPath = (Resolve-Path -LiteralPath $InstallerPath).Path

$tempBase = if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { [IO.Path]::GetTempPath() }
if (-not $InstallDir) {
    $InstallDir = Join-Path $tempBase ('switchblade-installer-test-' + [guid]::NewGuid().ToString('N'))
} else {
    $InstallDir = [IO.Path]::GetFullPath($InstallDir)
}
$InstallDir = $InstallDir.TrimEnd('\')

$logs = Join-Path $tempBase 'switchblade-installer-logs'
New-Item -ItemType Directory -Force -Path $logs | Out-Null

$uninstallKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\{ED225D52-2EE4-4894-BD77-660D50F641D0}_is1'
$shortcut = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\Switchblade.lnk'
$runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$protocolKey = 'HKCU:\Software\Classes\switchblade'

if (Test-Path -LiteralPath $InstallDir) {
    throw "InstallDir already exists: $InstallDir"
}
if (Test-Path -LiteralPath $uninstallKey) {
    throw "Switchblade uninstall key already exists ($uninstallKey); refusing to overwrite a real install."
}
if (Test-Path -LiteralPath $shortcut) {
    throw "Start Menu shortcut already exists ($shortcut); refusing to overwrite a real install."
}
if (Test-Path -LiteralPath $protocolKey) {
    throw "switchblade:// protocol key already exists ($protocolKey); refusing to overwrite a real install."
}

function Get-RawUserPath {
    $key = Get-Item -LiteralPath 'HKCU:\Environment' -ErrorAction SilentlyContinue
    if (-not $key) { return $null }
    $key.GetValue('Path', $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
}

function Get-RunValue {
    (Get-ItemProperty -LiteralPath $runKey -Name 'Switchblade' -ErrorAction SilentlyContinue).Switchblade
}

function Check([bool]$Condition, [string]$Message) {
    if (-not $Condition) {
        throw "FAIL: $Message (logs: $logs)"
    }
    Write-Output "ok - $Message"
}

function Run-Setup([string]$Name) {
    $logPath = Join-Path $logs "$Name.log"
    $process = Start-Process -FilePath $InstallerPath -Wait -PassThru -ArgumentList @(
        '/VERYSILENT',
        '/SUPPRESSMSGBOXES',
        '/NORESTART',
        "/DIR=`"$InstallDir`"",
        '/TASKS=""',
        "/LOG=`"$logPath`""
    )
    $process.ExitCode
}

function Assert-Signed([string]$Path, [string]$Label) {
    $sig = Get-AuthenticodeSignature -LiteralPath $Path
    Check ($sig.Status -eq 'Valid') "$Label has a valid Authenticode signature ($($sig.Status))"
    Check ($null -ne $sig.TimeStamperCertificate) "$Label signature has a timestamp certificate"
    Check ($sig.SignerCertificate.Subject -match 'Anomaly Innovations') "$Label is signed by Anomaly Innovations ($($sig.SignerCertificate.Subject))"
}

function Get-InstalledVersion([string]$ComPath) {
    $prev = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $PSNativeCommandUseErrorActionPreference = $false
    try {
        $out = @(& $ComPath --version 2>&1 | ForEach-Object { "$_" }) -join "`n"
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prev
    }
    [pscustomobject]@{ ExitCode = $code; Text = $out.Trim("`r", "`n") }
}

$installedExe = Join-Path $InstallDir 'switchblade.exe'
$installedCom = Join-Path $InstallDir 'switchblade.com'
$installedIcons = Join-Path $InstallDir 'icons'
$installedLicense = Join-Path $InstallDir 'LICENSE'
$installedBwasmLicense = Join-Path $InstallDir 'LICENSE.bwasm'
$uninstaller = Join-Path $InstallDir 'uninstall\unins000.exe'
$expectedBanner = "switchblade $ExpectedVersion ($ExpectedChannel)"

$pathBefore = Get-RawUserPath
$runBefore = Get-RunValue

# 1. Silent install.
$installExit = Run-Setup 'install'
Check ($installExit -eq 0) "silent install exits 0 (got $installExit)"
Check (Test-Path -LiteralPath $installedExe -PathType Leaf) 'switchblade.exe is installed'
Check (Test-Path -LiteralPath $installedCom -PathType Leaf) 'switchblade.com is installed beside switchblade.exe'
Check (Test-Path -LiteralPath $installedIcons -PathType Container) 'icons directory is installed'
$iconFiles = @(Get-ChildItem -LiteralPath $installedIcons -Filter '*.png' -File)
Check ($iconFiles.Count -gt 0) "icons directory contains PNG assets ($($iconFiles.Count))"
Check (Test-Path -LiteralPath $installedLicense -PathType Leaf) 'LICENSE is installed'
Check (Test-Path -LiteralPath $installedBwasmLicense -PathType Leaf) 'LICENSE.bwasm is installed'
Check (Test-Path -LiteralPath $uninstaller -PathType Leaf) 'uninstall\unins000.exe is installed'

Check (Test-Path -LiteralPath $shortcut -PathType Leaf) 'Start Menu shortcut is created'
$link = (New-Object -ComObject WScript.Shell).CreateShortcut($shortcut)
Check ($link.TargetPath -eq $installedExe) "Start Menu shortcut targets switchblade.exe ($($link.TargetPath))"

Check (Test-Path -LiteralPath $uninstallKey) 'Apps & Features entry exists'
$entry = Get-ItemProperty -LiteralPath $uninstallKey
Check ($entry.DisplayName -eq 'Switchblade') "Apps & Features DisplayName is Switchblade ($($entry.DisplayName))"
Check ($entry.DisplayVersion -eq $ExpectedVersion) "Apps & Features DisplayVersion is $ExpectedVersion ($($entry.DisplayVersion))"
$recordedUninstaller = ($entry.UninstallString -replace '"', '')
Check ($recordedUninstaller -eq $uninstaller) "UninstallString points to uninstall\unins000.exe ($recordedUninstaller)"

Check (Test-Path -LiteralPath $protocolKey) 'switchblade:// protocol key is created'
$protoItem = Get-Item -LiteralPath $protocolKey
Check ($protoItem.GetValue('') -ceq 'URL:Switchblade Protocol') "switchblade:// default value is URL:Switchblade Protocol ($($protoItem.GetValue('')))"
Check (($protoItem.GetValueNames() -contains 'URL Protocol') -and ($protoItem.GetValue('URL Protocol') -ceq '')) 'switchblade:// URL Protocol value is empty string'
$protoIcon = (Get-Item -LiteralPath "$protocolKey\DefaultIcon").GetValue('')
Check ($protoIcon -ceq "$installedExe,0") "switchblade:// DefaultIcon targets switchblade.exe,0 ($protoIcon)"
$expectedProtoCmd = "`"$installedExe`" `"%1`""
$protoCmd = (Get-Item -LiteralPath "$protocolKey\shell\open\command").GetValue('')
Check ($protoCmd -ceq $expectedProtoCmd) "switchblade:// shell\open\command matches ($protoCmd)"

Check ((Get-RawUserPath) -ceq $pathBefore) '/TASKS="" leaves user PATH unchanged'
Check ((Get-RunValue) -ceq $runBefore) '/TASKS="" leaves Run\Switchblade unchanged'

# 2. Version banner via the console shim.
$ver = Get-InstalledVersion $installedCom
Check ($ver.ExitCode -eq 0) "switchblade.com --version exits 0 (got $($ver.ExitCode))"
Check ($ver.Text -ceq $expectedBanner) "switchblade.com --version reports '$expectedBanner' (got '$($ver.Text)')"

# 3. Optional Authenticode checks (including the embedded setup engine / uninstaller).
if ($RequireSigned) {
    Assert-Signed $installedExe 'switchblade.exe'
    Assert-Signed $installedCom 'switchblade.com'
    Assert-Signed $uninstaller 'uninstall\unins000.exe'
}

# 4. Silent reinstall / upgrade over the existing install.
$reinstallExit = Run-Setup 'reinstall'
Check ($reinstallExit -eq 0) "silent reinstall exits 0 (got $reinstallExit)"
Check (Test-Path -LiteralPath $installedExe -PathType Leaf) 'switchblade.exe remains after reinstall'
Check (Test-Path -LiteralPath $installedCom -PathType Leaf) 'switchblade.com remains after reinstall'
Check (Test-Path -LiteralPath $uninstaller -PathType Leaf) 'uninstall\unins000.exe remains after reinstall'
Check ((Get-Item -LiteralPath "$protocolKey\shell\open\command").GetValue('') -ceq $expectedProtoCmd) 'switchblade:// protocol command remains after reinstall'
$verAfter = Get-InstalledVersion $installedCom
Check ($verAfter.ExitCode -eq 0 -and $verAfter.Text -ceq $expectedBanner) "switchblade.com --version still reports '$expectedBanner' after reinstall"

# 5. Simulate leftover in-app updater files so [UninstallDelete] is exercised.
foreach ($leftover in @('switchblade.exe.old', 'switchblade.exe.new', 'switchblade.com.old', 'switchblade.com.new', '.switchblade-update-1-1.exe')) {
    Set-Content -LiteralPath (Join-Path $InstallDir $leftover) -Value '' -NoNewline
}

# 6. Silent uninstall.
$uninstallLog = Join-Path $logs 'uninstall.log'
$uninstProc = Start-Process -FilePath $uninstaller -Wait -PassThru -ArgumentList @(
    '/VERYSILENT',
    '/SUPPRESSMSGBOXES',
    '/NORESTART',
    "/LOG=`"$uninstallLog`""
)
Check ($uninstProc.ExitCode -eq 0) "silent uninstall exits 0 (got $($uninstProc.ExitCode))"

# Inno Setup's uninstaller completes from a temporary copy of itself, so wait
# briefly for the registry key and install directory to disappear.
$deadline = (Get-Date).AddSeconds(60)
while (((Test-Path -LiteralPath $uninstallKey) -or (Test-Path -LiteralPath $protocolKey) -or (Test-Path -LiteralPath $InstallDir)) -and (Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 250
}
Check (-not (Test-Path -LiteralPath $uninstallKey)) 'Apps & Features entry is removed'
Check (-not (Test-Path -LiteralPath $protocolKey)) 'switchblade:// protocol key is removed'
Check (-not (Test-Path -LiteralPath $shortcut)) 'Start Menu shortcut is removed'
Check (-not (Test-Path -LiteralPath $InstallDir)) "install directory is removed ($InstallDir)"
Check ((Get-RawUserPath) -ceq $pathBefore) 'uninstall leaves user PATH unchanged'

$global:LASTEXITCODE = 0
Write-Output "Installer $([IO.Path]::GetFileName($InstallerPath)) passed."
