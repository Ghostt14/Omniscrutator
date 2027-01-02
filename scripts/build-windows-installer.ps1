# Builds Switchblade-<version>-windows-x64-setup.exe, the per-user Windows 11
# x64 Inno Setup installer, from a staged build directory containing
# switchblade.exe, switchblade.com, and LICENSE (plus optional icons\*.png and
# vcruntime140.dll).
#
#   scripts/build-windows-installer.ps1 -SourceDir .build\win -OutDir dist -Version 0.1.0
#
# The setup engine (the copy Setup extracts to %TEMP% at launch and the
# installed uninstall\unins000.exe) is signed in two passes on separate runners
# so compile jobs never hold signing credentials (required for Windows 11 Smart
# App Control):
#
#   -ExtractSignedEngine    compiles with SignedUninstaller=yes and copies the
#                           unsigned uninst-<version>-<hash>.e32 ISCC asks to
#                           have signed into -OutDir. ISCC exits 2; that is the
#                           expected result.
#   -SignedEngineDir <dir>  compiles with that signed uninst-*.e32 in <dir>.
#
# Omitting both performs a plain unsigned single-pass compile.
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string]$SourceDir,
    [Parameter(Mandatory)] [string]$OutDir,
    [Parameter(Mandatory)] [string]$Version,
    [switch]$ExtractSignedEngine,
    [string]$SignedEngineDir,
    [string]$IsccPath
)
$ErrorActionPreference = 'Stop'

# Both setup-engine passes must use the exact same Inno Setup version because
# the emitted uninst-<version>-<hash>.e32 filename encodes the compiler version
# and a hash of the engine bytes.
$InnoVersion = '6.7.1'

if ($ExtractSignedEngine -and $SignedEngineDir) {
    throw 'Pass -ExtractSignedEngine or -SignedEngineDir, not both.'
}
$engineSigning = $ExtractSignedEngine -or [bool]$SignedEngineDir

if ($Version -notmatch '^\d+\.\d+\.\d+(-dev\.\d+)?$') {
    throw "Expected a version matching X.Y.Z or X.Y.Z-dev.N, not '$Version'."
}
$numericVersion = ($Version -replace '-.*$', '') + '.0'

if (-not (Test-Path -LiteralPath $SourceDir -PathType Container)) {
    throw "Source directory does not exist: $SourceDir"
}
$SourceDir = (Resolve-Path -LiteralPath $SourceDir).Path
foreach ($required in @('switchblade.exe', 'switchblade.com', 'LICENSE')) {
    $candidate = Join-Path $SourceDir $required
    if (-not (Test-Path -LiteralPath $candidate -PathType Leaf)) {
        throw "Required file missing from SourceDir: $candidate"
    }
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$OutDir = (Resolve-Path -LiteralPath $OutDir).Path

if ($SignedEngineDir) {
    if (-not (Test-Path -LiteralPath $SignedEngineDir -PathType Container)) {
        throw "No signed setup engine directory at $SignedEngineDir."
    }
    $SignedEngineDir = (Resolve-Path -LiteralPath $SignedEngineDir).Path
    $signedEngines = @(Get-ChildItem -LiteralPath $SignedEngineDir -File | Where-Object { $_.Name -like 'uninst-*.e32' })
    if ($signedEngines.Count -eq 0) {
        throw "No signed uninst-*.e32 in $SignedEngineDir."
    }
}

$repoRoot = Split-Path -Parent $PSScriptRoot
$issFile = Join-Path $repoRoot 'packaging\windows\switchblade.iss'
if (-not (Test-Path -LiteralPath $issFile -PathType Leaf)) {
    throw "Installer script not found: $issFile"
}

function Find-Iscc {
    # Prefer standard install locations before PATH so a shim never silently
    # selects a different compiler between setup-engine passes.
    $candidates = @(
        "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
        "$env:ProgramFiles\Inno Setup 6\ISCC.exe",
        "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe",
        (Get-Command ISCC.exe -ErrorAction SilentlyContinue | ForEach-Object Source)
    )
    $candidates | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Leaf) } | Select-Object -First 1
}

function Install-Iscc([switch]$Repin) {
    if (-not (Get-Command choco.exe -ErrorAction SilentlyContinue)) {
        throw "Inno Setup $InnoVersion (ISCC.exe) is required, and choco.exe is not on PATH. Install Inno Setup $InnoVersion or pass -IsccPath."
    }
    # `choco install --version` treats a preinstalled package as already
    # installed regardless of version, so re-pinning uses `choco upgrade` with
    # `--allow-downgrade`.
    if ($Repin) {
        choco upgrade innosetup --version=$InnoVersion --allow-downgrade --yes --no-progress | Out-Host
        if ($LASTEXITCODE -ne 0) {
            throw "choco could not change Inno Setup to $InnoVersion (exit $LASTEXITCODE)."
        }
    } else {
        choco install innosetup --version=$InnoVersion --yes --no-progress | Out-Host
        if ($LASTEXITCODE -ne 0) {
            throw "choco could not install Inno Setup $InnoVersion (exit $LASTEXITCODE)."
        }
    }
}

if ($IsccPath) {
    if (-not (Test-Path -LiteralPath $IsccPath -PathType Leaf)) {
        throw "ISCC.exe not found at -IsccPath: $IsccPath"
    }
    $iscc = (Resolve-Path -LiteralPath $IsccPath).Path
} else {
    $iscc = Find-Iscc
    if (-not $iscc) {
        Install-Iscc
        $iscc = Find-Iscc
        if (-not $iscc) {
            throw 'Inno Setup could not be installed.'
        }
    }
}

function Invoke-Iscc([string[]]$Arguments, [string[]]$InputLines) {
    # Treat compiler output (including stderr) as data rather than terminating
    # errors in Windows PowerShell or with $PSNativeCommandUseErrorActionPreference.
    $ErrorActionPreference = 'Continue'
    $PSNativeCommandUseErrorActionPreference = $false
    $lines = if ($InputLines) {
        @($InputLines | & $iscc @Arguments 2>&1 | ForEach-Object { "$_" })
    } else {
        @(& $iscc @Arguments 2>&1 | ForEach-Object { "$_" })
    }
    $exitCode = $LASTEXITCODE
    $text = $lines -join "`n"
    if ($text) { Write-Host $text }
    [pscustomobject]@{ ExitCode = $exitCode; Text = $text }
}

function Get-IsccVersion {
    # ISCC.exe's PE version resource is 0.0.0, so probe the compiler banner
    # ("Compiler engine version: Inno Setup 6.7.1") from stdin with /O-.
    $dir = Join-Path ([IO.Path]::GetTempPath()) ('switchblade-inno-version-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    try {
        $lines = @(
            '[Setup]',
            'AppName=Switchblade Inno Setup version probe',
            'AppVersion=0.0.1',
            'DefaultDirName={autopf}\SwitchbladeInnoSetupVersionProbe',
            "OutputDir=$dir",
            'OutputBaseFilename=probe',
            'Uninstallable=no'
        )
        $result = Invoke-Iscc -Arguments @('/O-', '-') -InputLines $lines
    } finally {
        Remove-Item -Recurse -Force -LiteralPath $dir -ErrorAction SilentlyContinue
    }
    $match = [regex]::Match($result.Text, 'Compiler engine version:\s*Inno Setup\s+(\d+(?:\.\d+)+)')
    if (-not $match.Success) {
        throw "Could not read the Inno Setup version from ISCC (exit $($result.ExitCode)):`n$($result.Text)"
    }
    $match.Groups[1].Value
}

if ($engineSigning) {
    $found = Get-IsccVersion
    if ($found -ne $InnoVersion) {
        if ($IsccPath) {
            throw "ISCC at $IsccPath is Inno Setup $found, but setup-engine signing passes require $InnoVersion."
        }
        Write-Host "Inno Setup $found is installed; the setup engine passes need $InnoVersion. Re-pinning it."
        Install-Iscc -Repin
        $iscc = Find-Iscc
        if (-not $iscc) {
            throw 'Inno Setup could not be installed.'
        }
        $found = Get-IsccVersion
        if ($found -ne $InnoVersion) {
            throw "Inno Setup is $found, but both setup engine passes must use $InnoVersion because the engine filename carries that version."
        }
    }
}

$defines = @(
    '/Qp',
    "/DAppVersion=$Version",
    "/DVersionInfoVersion=$numericVersion",
    "/DSourceDir=$SourceDir"
)

if ($ExtractSignedEngine) {
    $temp = Join-Path ([IO.Path]::GetTempPath()) ('switchblade-setup-engine-' + [guid]::NewGuid().ToString('N'))
    $compileOut = Join-Path $temp 'out'
    $engineDir = Join-Path $temp 'engine'
    New-Item -ItemType Directory -Force -Path $compileOut, $engineDir | Out-Null
    try {
        $result = Invoke-Iscc -Arguments ($defines + @("/DOutputDir=$compileOut", "/DSignedEngineDir=$engineDir", $issFile))
        # Without a configured SignTool, ISCC writes the unsigned engine to
        # SignedUninstallerDir and exits 2 asking for that file to be signed.
        $engines = @(Get-ChildItem -LiteralPath $engineDir -File | Where-Object { $_.Name -like 'uninst-*.e32' })
        if ($result.Text -notmatch 'Signed uninstaller mode is enabled') {
            throw "ISCC did not ask for a signed setup engine (exit $($result.ExitCode)):`n$($result.Text)"
        }
        if ($result.ExitCode -ne 2) {
            throw "ISCC asked for a signed setup engine but exited $($result.ExitCode), not 2:`n$($result.Text)"
        }
        if ($engines.Count -ne 1) {
            throw "Expected one unsigned setup engine in $engineDir, found $($engines.Count)."
        }
        $engine = $engines[0]
        $target = Join-Path $OutDir $engine.Name
        if (Test-Path -LiteralPath $target -PathType Leaf) {
            $existingHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $target).Hash
            $newHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $engine.FullName).Hash
            if ($existingHash -ne $newHash) {
                throw "$target differs from the engine this compile built. Delete it and compile again."
            }
        } else {
            Copy-Item -LiteralPath $engine.FullName -Destination $target
        }
    } finally {
        Remove-Item -Recurse -Force -LiteralPath $temp -ErrorAction SilentlyContinue
    }
    # ISCC's exit code 2 is expected here; clear $LASTEXITCODE for callers/CI.
    $global:LASTEXITCODE = 0
    Write-Output $target
    return
}

if ($SignedEngineDir) {
    $defines += "/DSignedEngineDir=$SignedEngineDir"
}
$result = Invoke-Iscc -Arguments ($defines + @("/DOutputDir=$OutDir", $issFile))
if ($result.ExitCode -ne 0) {
    if ($result.Text -match 'Signed uninstaller mode is enabled|differ unexpectedly') {
        throw "ISCC could not use the signed setup engine in $SignedEngineDir. It needs the engine built by Inno Setup $InnoVersion from this same script; compile the engine again with -ExtractSignedEngine.`n$($result.Text)"
    }
    throw "ISCC failed with exit code $($result.ExitCode).`n$($result.Text)"
}

$installer = Join-Path $OutDir "Switchblade-$Version-windows-x64-setup.exe"
if (-not (Test-Path -LiteralPath $installer -PathType Leaf)) {
    throw "ISCC did not produce $installer."
}
$global:LASTEXITCODE = 0
Write-Output $installer
