param(
    [Parameter(Mandatory = $true)][string]$RepoDir,
    [Parameter(Mandatory = $true)][string]$WorktreeDir,
    [Parameter(Mandatory = $true)][string]$Branch,
    [string]$BaseRef = "origin/main"
)

$ErrorActionPreference = "Continue"

if (-not (Test-Path $RepoDir)) {
    Write-Error "RepoDir not found: $RepoDir"
    exit 1
}

Write-Host "[setup-worktree] Fetching origin in $RepoDir..."
& git -C $RepoDir fetch origin 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) {
    Write-Error "git fetch origin failed with exit code $LASTEXITCODE"
    exit 1
}

if (Test-Path $WorktreeDir) {
    Write-Host "[setup-worktree] Removing stale worktree at $WorktreeDir..."
    & git -C $RepoDir worktree remove --force $WorktreeDir 2>&1 | ForEach-Object { Write-Host $_ }
}

$wtParent = Split-Path -Parent $WorktreeDir
if ($wtParent -and -not (Test-Path $wtParent)) {
    New-Item -ItemType Directory -Path $wtParent -Force | Out-Null
}

Write-Host "[setup-worktree] Creating worktree $WorktreeDir on branch $Branch from $BaseRef..."
& git -C $RepoDir worktree add -B $Branch $WorktreeDir $BaseRef 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) {
    Write-Error "git worktree add failed with exit code $LASTEXITCODE"
    exit 1
}

Write-Host "[setup-worktree] Ready: $WorktreeDir ($Branch)"
exit 0
