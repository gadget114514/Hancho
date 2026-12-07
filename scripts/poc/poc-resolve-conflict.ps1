param(
    [Parameter(Mandatory = $true)][string]$WorktreeDir,
    [Parameter(Mandatory = $true)][string]$Feature
)

$ErrorActionPreference = "Continue"

Write-Host "[poc-resolve] Fetching origin/main in $WorktreeDir (outside lock)..."
& git -C $WorktreeDir fetch origin main 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) { exit 1 }

Write-Host "[poc-resolve] Starting rebase onto origin/main..."
& git -C $WorktreeDir rebase origin/main 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -eq 0) {
    Write-Host "[poc-resolve] Clean rebase, no conflict."
    exit 0
}

# 両側の変更意図を保持して統合（--ours/--theirs で丸ごと上書きしない）
$regPath = Join-Path $WorktreeDir "registry.txt"
$raw = Get-Content -Path $regPath -Raw
Write-Host "[poc-resolve] Conflict content:`n$raw"

$items = New-Object System.Collections.Generic.List[string]
foreach ($line in ($raw -split "`r?`n")) {
    if ($line -match "^items=(.*)$") {
        foreach ($tok in ($Matches[1] -split ",")) {
            $t = $tok.Trim()
            if ($t -and -not $items.Contains($t)) {
                $items.Add($t)
            }
        }
    }
}
if (-not $items.Contains($Feature)) {
    $items.Add($Feature)
}

@"
# Hancho Phase 0 PoC Registry
version=1
items=$($items -join ",")
"@ | Set-Content -Path $regPath -Encoding UTF8

& git -C $WorktreeDir add registry.txt
& git -C $WorktreeDir -c core.editor=true rebase --continue 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) {
    Write-Error "[poc-resolve] rebase --continue failed ($LASTEXITCODE)"
    exit 1
}

Write-Host "[poc-resolve] Resolved preserving both sides: items=$($items -join ',')"
exit 0
