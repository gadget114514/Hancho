param(
    [Parameter(Mandatory = $true)][string]$WorktreeDir,
    [Parameter(Mandatory = $true)][string]$Feature,
    [int]$DelaySec = 0
)

$ErrorActionPreference = "Continue"
if ($DelaySec -gt 0) {
    Start-Sleep -Seconds $DelaySec
}

$regPath = Join-Path $WorktreeDir "registry.txt"
$lines = Get-Content -Path $regPath
$newLines = foreach ($line in $lines) {
    if ($line -match "^items=(.*)$") {
        "items=$($Matches[1]),$Feature"
    } else {
        $line
    }
}
$newLines | Set-Content -Path $regPath -Encoding UTF8

& git -C $WorktreeDir config user.email "poc@hancho.local"
& git -C $WorktreeDir config user.name "Hancho PoC"
& git -C $WorktreeDir add registry.txt
& git -C $WorktreeDir commit -m "feat: add $Feature" 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) {
    Write-Error "git commit failed for $Feature"
    exit 1
}

Write-Host "[poc-edit] Committed $Feature in $WorktreeDir"
exit 0
