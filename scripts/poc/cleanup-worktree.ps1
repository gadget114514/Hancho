param(
    [Parameter(Mandatory = $true)][string]$RepoDir,
    [Parameter(Mandatory = $true)][string]$WorktreeDir,
    [string]$Branch = "",
    [int]$MaxRetries = 3
)

$ErrorActionPreference = "Continue"
$delays = @(1, 3, 5)
$removed = $false

for ($attempt = 1; $attempt -le $MaxRetries; $attempt++) {
    Write-Host "[cleanup-worktree] Attempt $attempt/$MaxRetries : removing $WorktreeDir..."
    & git -C $RepoDir worktree remove --force $WorktreeDir 2>&1 | ForEach-Object { Write-Host $_ }
    if ($LASTEXITCODE -eq 0 -and -not (Test-Path $WorktreeDir)) {
        $removed = $true
        Write-Host "[cleanup-worktree] Removed via git worktree remove on attempt $attempt."
        break
    }
    if (Test-Path $WorktreeDir) {
        # git worktree remove がロック等で途中失敗すると .git/worktrees 登録だけ消えて
        # 2回目以降 'is not a working tree' (exit 128) になるため、直接削除も試行する
        Remove-Item -Path $WorktreeDir -Recurse -Force -ErrorAction SilentlyContinue
        if (-not (Test-Path $WorktreeDir)) {
            $removed = $true
            Write-Host "[cleanup-worktree] Removed via fallback Remove-Item on attempt $attempt."
            break
        }
    }
    if ($attempt -lt $MaxRetries) {
        $sec = $delays[[Math]::Min($attempt - 1, $delays.Count - 1)]
        Write-Host "[cleanup-worktree] Remove failed (exit $LASTEXITCODE). Sleeping ${sec}s before retry..."
        Start-Sleep -Seconds $sec
    }
}

if (-not $removed) {
    Write-Host "[cleanup-worktree] WARN: Worktree still locked after $MaxRetries attempts: $WorktreeDir"
    exit 2
}

& git -C $RepoDir worktree prune 2>&1 | ForEach-Object { Write-Host $_ }

if (-not [string]::IsNullOrWhiteSpace($Branch)) {
    & git -C $RepoDir branch -D $Branch 2>&1 | ForEach-Object { Write-Host $_ }
}

exit 0
