# ww-enqueue.ps1 - run task cards one after another as one Hancho behavior tree.
# Usage:  Tools\ww\ww-enqueue.cmd 012 013                  (register the tree in queue "cards")
#         Tools\ww\ww-enqueue.cmd 012 013 -DryRun          (write the tree, register nothing)
#         Tools\ww\ww-enqueue.cmd 012 -Engine claude       (prefer an engine; the others follow)
#         Tools\ww\ww-enqueue.cmd 012 013 -HanchoTask task_7
# Cards that may run side by side belong to 'ww-run.cmd -Jobs' instead.
param(
    [Parameter(Position = 0, ValueFromRemainingArguments = $true)][string[]]$Card,
    [ValidateSet("", "agy", "opencode", "claude", "codex")][string]$Engine = "",
    [string]$Model = "",
    [switch]$NoMain,
    [string]$Queue = "cards",
    [string]$HanchoTask = "",
    [int]$AnswerWaitMin = 60,
    [string]$Root = $env:WW_ROOT,
    [string]$HanchoDataDir = $env:HANCHO_LOG_DIR,
    [switch]$DryRun,
    [switch]$Help
)

$ErrorActionPreference = "Stop"

if ($Help -or -not $Card) {
    @"
ww-enqueue - run task cards (ww-data\tasks\<id>-*.md) one after another as a Hancho behavior tree.

USAGE
  ww-enqueue.cmd <id> [<id> ...] [-Engine <name>] [-Model <name>] [-NoMain] [-Queue <name>]
                 [-HanchoTask <taskId>] [-AnswerWaitMin <min>] [-Root <checkout>]
                 [-HanchoDataDir <dir>] [-DryRun]

WHAT IT BUILDS
  Each card runs 'ww-run.cmd <id>' and must end with a report that starts with 'Status: DONE' and
  ends with the completion marker. On a hang, a usage limit or a login error the next approved engine
  is tried. When every engine failed, or the report is not DONE, the tree waits for the supervisor:
    continue   run the next card (only when the card's work is done)
    stop       end the tree; later cards do not run
    takeover   you finish this card yourself; the tree ends, so enqueue the later cards again

FROM THE CARD
  'Estimate N min'        time limit of one attempt (required)
  '## Authorised edits'   files the card writes; without it the card locks the whole checkout
  '## Read-only'          files the card reads
  '## Done when'          reports/<name>.md names the report (default <id>.md)
  '- Mode: <word>'        compared with editorLock.modes; 'static', 'tools' and 'none' never lock
  'Depends on: <id>'      must come earlier in the list

OPTIONS
  -Engine, -Model  tried first; the other approved engines follow
  -NoMain          no -Main and no editor lock, for cards that do not use the editor
  -Queue           task queue (default cards)
  -HanchoTask      task the tree belongs to; without it a task is created
  -AnswerWaitMin   time added per card for the supervisor's answer (default 60)
  -DryRun          write ww-data\bt\<id>.json and register nothing

PROJECT SETTINGS  (ww-data\config.json, optional)
  "editorLock": { "name": "@unity-editor", "modes": ["unity"], "paths": ["Assets"], "main": true }
  A tool that exists once. A card takes the lock when its Mode is in modes or an Authorised edit is
  under paths. main: true also runs that card with -Main (exclusive; it may build and test).

The tree must pass 'bt validate --strict' with no warnings, or nothing is registered.
"@ | Write-Output
    exit 0
}

. (Join-Path $PSScriptRoot "ww-run.lib.ps1")

function Stop-Enqueue([string]$Message) {
    Write-Host "[ww-enqueue] $Message" -ForegroundColor Red
    exit 1
}

# Runs hancho-cli on the wanted data directory and reads its UTF-8 output.
function Invoke-Hancho([string[]]$Arguments) {
    $dataArgs = @()
    if ($HanchoDataDir) { $dataArgs = @('--data-dir', $HanchoDataDir) }
    $previousEncoding = [Console]::OutputEncoding
    $previousPreference = $ErrorActionPreference
    $ErrorActionPreference = "Continue"      # stderr of a native command is not an exception
    try {
        [Console]::OutputEncoding = [System.Text.Encoding]::UTF8
        $text = (& $hanchoCli @dataArgs @Arguments 2>&1 | ForEach-Object { [string]$_ }) -join "`n"
        return [pscustomobject]@{ ExitCode = $LASTEXITCODE; Text = $text }
    } finally {
        [Console]::OutputEncoding = $previousEncoding
        $ErrorActionPreference = $previousPreference
    }
}

# Approved engine/model pairs in rank order: from hancho-cli, else from llms.json. The wanted pair
# comes first. bt validate refuses a pair that is not approved.
function Get-TreeEngines {
    $rows = @()
    if ($hanchoCli) {
        $reply = Invoke-Hancho @('llm', 'list', '--list', 'agent', '--json')
        try { $doc = $reply.Text | ConvertFrom-Json } catch { $doc = $null }
        $list = if ($doc.agent) { $doc.agent } elseif ($doc.worker) { $doc.worker } else { @() }
        $rows = @(@($list) | Where-Object { $_.engine -and $_.model -and $_.usable } | Sort-Object { [int]$_.rank } |
            ForEach-Object { [pscustomobject]@{ engine = [string]$_.engine; model = [string]$_.model } })
    }
    if ($rows.Count -eq 0) {
        $rows = @(Get-ApprovedWorkerCandidates -DataDir $data -Root $rootDir | Where-Object { $_.Engine -and $_.Model } |
            ForEach-Object { [pscustomobject]@{ engine = $_.Engine; model = $_.Model } })
    }
    if ($Engine -or $Model) {
        $first = @($rows | Where-Object { (-not $Engine -or $_.engine -eq $Engine) -and (-not $Model -or $_.model -eq $Model) })
        if ($first.Count -eq 0) {
            if (-not ($Engine -and $Model)) {
                Stop-Enqueue "no approved agent matches -Engine '$Engine' -Model '$Model'; see 'hancho-cli llm list --list agent'"
            }
            $first = @([pscustomobject]@{ engine = $Engine; model = $Model })
        }
        $rows = @($first) + @($rows | Where-Object { $first -notcontains $_ })
    }
    if ($rows.Count -eq 0) {
        Stop-Enqueue "no approved agent engine. Propose one with 'hancho-cli llm add --list agent --engine <e> --model <m> --reason ...' and approve it, or pass both -Engine and -Model"
    }
    return $rows
}

# What the queue still has to do before this tree starts, in seconds. maxWallSec counts from the
# registration, so a tree behind a long card would otherwise end before its first card runs.
function Get-QueueBacklogSec {
    if (-not $hanchoCli) { return 0 }
    $reply = Invoke-Hancho @('taskqueue', 'list', $Queue, '--all', '--json')
    try { $doc = $reply.Text | ConvertFrom-Json } catch { return 0 }
    $sum = 0
    foreach ($j in @($doc.jobs | Where-Object { $_ })) {
        if (@('pending', 'running', 'planned', 'blocked') -notcontains [string]$j.state) { continue }
        $sum += if ([int]$j.timeout_sec -gt 0) { [int]$j.timeout_sec } else { [int]$j.estimate_sec }
    }
    return $sum
}

# One card: fallback[ run, sequence[ escalate, var == continue ] ]. Only "continue" goes on.
function New-CardNode([string]$Id, $Engines) {
    $file = Get-ChildItem (Join-Path $data "tasks") -Filter "$Id-*.md" -ErrorAction SilentlyContinue | Sort-Object Name | Select-Object -First 1
    if (-not $file) { Stop-Enqueue "task card $Id-*.md not found in $(Join-Path $data 'tasks')" }
    $estimate = Get-EstimateMinutes -CardPath $file.FullName
    if (-not $estimate) { Stop-Enqueue "$($file.Name) has no 'Estimate N min' line (it sets the time limit)" }
    $edits = @(Get-AuthorisedEditPaths -CardPath $file.FullName)
    $reads = @(Get-CardReadPaths -CardPath $file.FullName)
    $report = (Join-Path (Join-Path $data "reports") (Get-CardReportName -CardPath $file.FullName -Task $Id)) -replace '\\', '/'

    # The editor lock and -Main go together with -NoMain: a card that does not use the editor must
    # not wait for one that does.
    $lock = $paths.EditorLock
    $useLock = $false
    if ($lock -and -not $NoMain) {
        $mode = Get-CardMode -CardPath $file.FullName
        if (@('static', 'tools', 'none') -notcontains $mode) {
            $useLock = [bool](($lock.Modes -contains $mode) -or
                ($edits.Count -gt 0 -and $lock.Paths.Count -gt 0 -and (Find-PathConflict -Edits $edits -Reads @() -OtherEdits @($lock.Paths | ForEach-Object { "$_/" }) -OtherReads @())))
        }
    }
    $main = ($edits.Count -eq 0) -or ($useLock -and $lock.Main)
    # Same locks as ww-run takes itself: an exclusive run writes the whole checkout.
    $write = @(if ($main) { '**' } else { $edits | ForEach-Object { ConvertTo-WwPattern $_ } })
    $read = @(if (-not $main) { $reads | ForEach-Object { ConvertTo-WwPattern $_ } })
    if ($useLock) { $write = @($lock.Name) + $write }

    $safe = $Id -replace '[^A-Za-z0-9_]', '_'
    $title = [System.IO.Path]::GetFileNameWithoutExtension($file.Name)
    $run = [ordered]@{
        type        = "exec"
        id          = "c$safe"
        summary     = "ww card $title (est $estimate min$(if ($main) { ', exclusive' }))"
        # The model is quoted: approved names can contain spaces. The tree switches engines, so
        # ww-run does not switch by itself.
        command     = "$(Format-CmdArg (Join-Path $PSScriptRoot 'ww-run.cmd')) $Id $(if ($main) { '-Main' } else { '-Shared' }) -Engine {engine} -Model `"{model}`" -NoEngineSwitch -Root $(Format-CmdArg $rootDir) -JsonStdout"
        timeoutSec  = $estimate * 60
        estimateSec = $estimate * 60
        success     = (New-CardSuccess -ReportFile $report)
        resources   = [ordered]@{ write = $write; read = $read }
        idle        = [ordered]@{ firstEventSec = 180; outputSec = 600 }
        engines     = @($Engines)
    }
    if (@($Engines).Count -ge 2) {
        $run.switchEngineOn = @("startup_hang", "idle_stall", "rate_limited", "auth_error", "probe_failed")
    }
    $ask = [ordered]@{
        type     = "escalate"
        id       = "esc$safe"
        question = "Card ${Id} did not finish as DONE (class `${bt.failedClass}, exit `${bt.failedExitCode}). Read $report and the log of c$safe. Continue with the next card, stop, or take over?"
        guidance = "Answer continue only when the card's work is really done. Otherwise stop and write a resume card. takeover ends this tree too: finish the card yourself, then enqueue the later cards again."
        expect   = @("continue", "stop", "takeover")
        include  = [ordered]@{ logs = @("c$safe"); logLines = 60 }
    }
    $go = [ordered]@{ type = "var"; name = "esc$safe.answer"; eq = "continue" }
    return [pscustomobject]@{
        Node      = [ordered]@{
            type     = "fallback"
            id       = "gate$safe"
            children = @($run, [ordered]@{ type = "sequence"; id = "decide$safe"; children = @($ask, $go) })
        }
        Minutes   = $estimate
        DependsOn = @(Get-CardDependsOn -CardPath $file.FullName)
        Name      = $file.Name
    }
}

try { $paths = Resolve-WwPaths -Root $Root } catch { Stop-Enqueue $_.Exception.Message }
$rootDir = $paths.Root
$data = $paths.DataDir
$hanchoCli = if ($env:HANCHO_CLI) { $env:HANCHO_CLI } else { (Get-Command hancho-cli.exe -ErrorAction SilentlyContinue | Select-Object -First 1).Source }
if (-not $hanchoCli) {
    $installed = Join-Path $env:LOCALAPPDATA "Programs\Hancho\hancho-cli.exe"
    if (Test-Path -LiteralPath $installed) { $hanchoCli = $installed }
}
if (-not $hanchoCli -and -not $DryRun) { Stop-Enqueue "hancho-cli.exe not found (set HANCHO_CLI or add it to PATH)" }

$ids = @($Card | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
$bad = @($ids | Where-Object { $_ -notmatch '^[A-Za-z0-9][A-Za-z0-9._-]*$' })
if ($bad.Count -gt 0) { Stop-Enqueue "invalid card id: $($bad -join ', ')" }
if (@($ids | Group-Object | Where-Object { $_.Count -gt 1 }).Count -gt 0) { Stop-Enqueue "a card is listed twice" }

$engines = @(Get-TreeEngines)
$nodes = @()
$minutes = 0
for ($i = 0; $i -lt $ids.Count; $i++) {
    $c = New-CardNode -Id $ids[$i] -Engines $engines
    foreach ($d in $c.DependsOn) {
        $at = [Array]::IndexOf($ids, $d)
        if ($at -gt $i) { Stop-Enqueue "$($c.Name) depends on card $d, which comes later; put $d first" }
        if ($at -lt 0) { Write-Host "[ww-enqueue] note: $($c.Name) depends on card $d, which is not in this list; it must be done already" -ForegroundColor Yellow }
    }
    $nodes += $c.Node
    $minutes += $c.Minutes
}

$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$name = if ($ids.Count -gt 1) { "$($ids[0])-$($ids[-1])" } else { $ids[0] }
$btId = "cards-$name-$stamp" -replace '[^A-Za-z0-9_-]', '_'
$tree = [ordered]@{
    id         = $btId
    summary    = "ww cards $($ids -join ', ')"
    intent     = "Run the ww cards $($ids -join ', ') in order; switch the engine on a hang or a limit; the supervisor decides about every other failure."
    taskqueue  = $Queue
    cwd        = ($rootDir -replace '\\', '/')
    limits     = [ordered]@{
        maxNodeRuns = [Math]::Max(20, $ids.Count * ($engines.Count + 6))
        # Twice the estimates, plus the jobs already in the queue, plus time for an answer per card.
        maxWallSec  = $minutes * 60 * 2 + (Get-QueueBacklogSec) + $ids.Count * $AnswerWaitMin * 60
    }
    root       = [ordered]@{ type = "sequence"; id = "cards"; children = @($nodes) }
}
$btDir = Join-Path $data "bt"
New-Item -ItemType Directory -Force $btDir | Out-Null
$btPath = Join-Path $btDir "$btId.json"
[System.IO.File]::WriteAllText($btPath, (ConvertTo-Json -InputObject $tree -Depth 12), (New-Object System.Text.UTF8Encoding($false)))
Write-Host "[ww-enqueue] tree: $btPath"
Write-Host "[ww-enqueue] engines: $(($engines | ForEach-Object { "$($_.engine)/$($_.model)" }) -join ' -> ')"

if (-not $hanchoCli) {
    Write-Host "[ww-enqueue] DRYRUN: hancho-cli.exe not found, the tree was not validated" -ForegroundColor Yellow
    exit 0
}
# --strict: a supervisor LLM reads "valid: true" and misses the warnings.
$check = Invoke-Hancho @('bt', 'validate', '--file', $btPath, '--strict', '--json')
if ($check.ExitCode -ne 0) {
    Write-Host $check.Text
    Stop-Enqueue "bt validate --strict refused the tree; nothing was registered"
}
if ($DryRun) {
    Write-Host "[ww-enqueue] DRYRUN: valid with no warnings, not registered" -ForegroundColor Yellow
    exit 0
}

if (-not $HanchoTask) {
    $reply = Invoke-Hancho @('task', 'create', '--title', $tree.summary, '--intent', "$($tree.summary) in $rootDir", '--json')
    if ($reply.ExitCode -eq 0) { $HanchoTask = Get-CreatedTaskId $reply.Text }
    if (-not $HanchoTask) { Stop-Enqueue "could not create a Hancho task; nothing was registered. Reply: $($reply.Text)" }
    Write-Host "[ww-enqueue] created $HanchoTask for the cards"
}
$start = Invoke-Hancho @('bt', 'start', '--file', $btPath, '--task', $HanchoTask, '--json')
if ($start.ExitCode -ne 0) {
    Write-Host $start.Text
    Stop-Enqueue "bt start failed (task $HanchoTask)"
}
Write-Host "[ww-enqueue] registered '$btId' in queue '$Queue' under $HanchoTask" -ForegroundColor Green
Write-Host "  wait:   hancho-cli.exe bt wait --id $btId --since-version 0"
Write-Host "  answer: hancho-cli.exe bt resume --id $btId --node esc<card> --answer continue|stop|takeover --rationale `"...`""
Write-Host "  close:  hancho-cli.exe task close $HanchoTask --result succeeded|failed --reason `"...`""
exit 0
