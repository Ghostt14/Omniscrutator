# Thin PowerShell 5.1+ wrapper around scripts/build-windows.sh (runs via Git Bash).
param(
    [switch]$Release,
    [switch]$Fast,
    [string]$Out = ""
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$bash = $null
$candidates = @(
    "C:\Program Files\Git\bin\bash.exe",
    "C:\Program Files (x86)\Git\bin\bash.exe"
)
foreach ($c in $candidates) {
    if (Test-Path -LiteralPath $c) { $bash = $c; break }
}
if (-not $bash) {
    $cmd = Get-Command bash.exe -ErrorAction SilentlyContinue
    if ($cmd -and $cmd.Source -notmatch "System32|SysWOW64|WindowsApps") {
        $bash = $cmd.Source
    }
}
if (-not $bash) {
    throw "Git Bash not found. Install Git for Windows and retry."
}

$argsList = @((Join-Path $PSScriptRoot "build-windows.sh"))
if ($Release) { $argsList += "--release" }
if ($Fast) { $argsList += "--fast" }
if ($Out -ne "") {
    $resolvedOut = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out)
    $argsList += @("-o", $resolvedOut)
}

Push-Location $root
try {
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        & $bash @argsList
        $rc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prev
    }
    if ($rc -ne 0) { exit $rc }
} finally {
    Pop-Location
}
