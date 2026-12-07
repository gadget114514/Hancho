param(
    [Parameter(Mandatory = $true)][string]$BaseDir
)

$ErrorActionPreference = "Continue"

if (Test-Path $BaseDir) {
    Remove-Item -Path $BaseDir -Recurse -Force
}
New-Item -ItemType Directory -Path $BaseDir -Force | Out-Null

$remoteDir = Join-Path $BaseDir "remote.git"
$repoDir = Join-Path $BaseDir "repo"
$wtBase = Join-Path $BaseDir "worktrees"
New-Item -ItemType Directory -Path $wtBase -Force | Out-Null

& git init --bare --initial-branch=main $remoteDir 2>&1 | Out-Null
& git clone $remoteDir $repoDir 2>&1 | Out-Null
& git -C $repoDir config user.email "poc@hancho.local"
& git -C $repoDir config user.name "Hancho PoC"
& git -C $repoDir checkout -B main 2>&1 | Out-Null

@"
# Hancho Phase 0 PoC Registry
version=1
items=core
"@ | Set-Content -Path (Join-Path $repoDir "registry.txt") -Encoding UTF8

@"
param()
`$content = Get-Content -Path "registry.txt" -Raw
if (`$content -notmatch "version=1") {
    Write-Error "Missing version=1 header"
    exit 1
}
if (`$content -match "<<<<<<<|=======|>>>>>>>") {
    Write-Error "Unresolved conflict markers found!"
    exit 1
}
Write-Host "[smoke] OK"
exit 0
"@ | Set-Content -Path (Join-Path $repoDir "smoke.ps1") -Encoding UTF8

@"
param([string[]]`$Expected = @("feature_a", "feature_b"))
`$content = Get-Content -Path "registry.txt" -Raw
if (`$content -match "<<<<<<<|=======|>>>>>>>") {
    Write-Error "Conflict markers present"
    exit 1
}
foreach (`$item in `$Expected) {
    if (`$content -notmatch [regex]::Escape(`$item)) {
        Write-Error "Missing expected item: `$item"
        exit 1
    }
}
Write-Host "[verify-full] All expected items present: `$(`$Expected -join ', ')"
exit 0
"@ | Set-Content -Path (Join-Path $repoDir "verify-full.ps1") -Encoding UTF8

& git -C $repoDir add -A
& git -C $repoDir commit -m "chore: initial PoC repo" 2>&1 | Out-Null
& git -C $repoDir push -u origin main 2>&1 | Out-Null

Write-Host "[init-poc-repo] Initialized at $BaseDir"
Write-Host "  remote: $remoteDir"
Write-Host "  repo:   $repoDir"
exit 0
