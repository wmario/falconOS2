<#
.SYNOPSIS
    Push the commits of a git bundle (sent by a Claude Code session) to GitHub.

.DESCRIPTION
    Clones the repository if needed, fetches 'main' from the bundle,
    fast-forwards the local 'main' to it and pushes to origin.
    Stops without changing anything if the histories have diverged.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File sync-from-bundle.ps1
    powershell -ExecutionPolicy Bypass -File sync-from-bundle.ps1 -Bundle D:\falcon-os2.bundle
#>
param(
    [string]$Bundle  = (Join-Path $env:USERPROFILE 'Downloads\falcon-os2.bundle'),
    [string]$RepoDir = (Join-Path $env:USERPROFILE 'FalconOS2'),
    [string]$Remote  = 'https://github.com/wmario/FalconOS2.git'
)

$ErrorActionPreference = 'Stop'

# Native commands do not throw in PowerShell: check the exit code each time.
function Invoke-Git {
    & git @args
    if ($LASTEXITCODE -ne 0) { throw "git $($args -join ' ') failed (exit code $LASTEXITCODE)" }
}

if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
    throw 'Git for Windows is not installed: https://git-scm.com/download/win'
}
if (-not (Test-Path -LiteralPath $Bundle)) {
    throw "Bundle not found: $Bundle (use -Bundle <path>)"
}
$Bundle = (Resolve-Path -LiteralPath $Bundle).Path

if (-not (Test-Path -LiteralPath (Join-Path $RepoDir '.git'))) {
    Write-Host "Cloning $Remote into $RepoDir"
    Invoke-Git clone $Remote $RepoDir
}

Push-Location -LiteralPath $RepoDir
try {
    Invoke-Git checkout -q main
    Invoke-Git pull -q --ff-only origin main
    Invoke-Git bundle verify -q $Bundle
    Invoke-Git fetch -q $Bundle 'main:refs/remotes/bundle/main'

    Write-Host 'Commits to push:'
    Invoke-Git log --oneline 'main..bundle/main'

    # --ff-only refuses to merge if GitHub has commits the bundle does not have.
    Invoke-Git merge -q --ff-only 'bundle/main'
    Invoke-Git push origin main
    Write-Host "Done: $(git rev-parse --short HEAD) pushed to $Remote"
}
finally {
    Pop-Location
}
