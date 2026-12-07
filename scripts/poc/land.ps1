param(
    [Parameter(Mandatory = $true)][string]$WorktreeDir,
    [Parameter(Mandatory = $true)][string]$Branch,
    [string]$TargetBranch = "main",
    [string]$SmokeScript = ""
)

$ErrorActionPreference = "Continue"
$sw = [System.Diagnostics.Stopwatch]::StartNew()

if (-not (Test-Path $WorktreeDir)) {
    Write-Error "[land] WorktreeDir not found: $WorktreeDir"
    exit 1
}

Write-Host "[land] Fetching origin in $WorktreeDir..."
& git -C $WorktreeDir fetch origin $TargetBranch 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) {
    Write-Error "[land] git fetch failed ($LASTEXITCODE)"
    exit 1
}

Write-Host "[land] Rebasing $Branch onto origin/$TargetBranch..."
& git -C $WorktreeDir rebase "origin/$TargetBranch" 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) {
    Write-Host "[land] Rebase conflict detected (exit $LASTEXITCODE). Running git rebase --abort..."
    & git -C $WorktreeDir rebase --abort 2>&1 | ForEach-Object { Write-Host $_ }
    $sw.Stop()
    Write-Host "[land] Lock released after $($sw.ElapsedMilliseconds)ms (exit 4: conflict)"
    exit 4
}

if (-not [string]::IsNullOrWhiteSpace($SmokeScript)) {
    Write-Host "[land] Running fast smoke check: $SmokeScript"
    Push-Location $WorktreeDir
    try {
        & powershell -NoProfile -ExecutionPolicy Bypass -File $SmokeScript
        $smokeExit = $LASTEXITCODE
    } finally {
        Pop-Location
    }
    if ($smokeExit -ne 0) {
        $sw.Stop()
        Write-Host "[land] Smoke check failed with exit $smokeExit after $($sw.ElapsedMilliseconds)ms (exit 1)"
        exit 1
    }
}

Write-Host "[land] Pushing HEAD:$TargetBranch to origin..."
& git -C $WorktreeDir push origin "HEAD:$TargetBranch" 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) {
    $sw.Stop()
    Write-Error "[land] git push failed ($LASTEXITCODE) after $($sw.ElapsedMilliseconds)ms"
    exit 1
}

$sw.Stop()
Write-Host "[land] Landed $Branch -> $TargetBranch in $($sw.ElapsedMilliseconds)ms (exit 0)"
exit 0
