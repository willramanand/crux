<#
Nightly full run (dev tooling, never ships; docs/architecture/gate-speed-t1.md `### Nightly`). Velocity mode (user
2026-11-28): step gates stay < 5 min, the full suites run here once a night at 02:00 (scripts/register_nightly.ps1),
report only - never blocks a merge.

  pwsh -NoProfile -File scripts/nightly.ps1 [-DryRun] [-Only G1,G3,...] [-Ref origin/main] [-LogRoot <dir>]
                                             [-WallCapMin 300] [-FuzzMin 20] [-KeepDays 7] [-Jobs <n>]

Checkout: its own persistent detached worktree <repo>\.claude\worktrees\__NIGHTLY__ (created if missing), moved to
-Ref after `git fetch origin main` (a failed fetch falls back to local `main`; the summary says so), `git clean -fd`
(ignored build dirs stay warm). The main tree and the other worktrees are never touched.
Steps, in order, each continuing past failures (ids for -Only in brackets):
  [G1]                  gates.ps1 G1: Win Debug build
  [G12,G3,G4]           gates.ps1 G12 G3 G4 concurrent (D89): Linux Release compile | full Win ctest (parallel -j, heavy-
                        gate slot) | Linux Debug build + ctest on the ext4 mirror
  [G8]                  gates.ps1 G8 full (format + whole-tree tidy, heavy-gate slot)
  [G6]                  gates.ps1 G6 lowering escapes
  [G10]                 gates.ps1 G10 Linux TSan build + ctest, alone (D132)
  [G11]                 gates.ps1 G11 external-debugger cases
  [release]             build.ps1 -Configuration Release -BuildDirectory <wt>\build-release -SkipTests
  [fuzz-frontend]       frontend_fuzz.py --stage parse on the Debug cruxc, chunks of -FrontendChunkRuns runs, a new seed
                        per chunk (date-based: replayable), until 40 % of -FuzzMin is spent
  [fuzz-incremental]    incremental_fuzz.py on the Release crux, --time-limit = 30 % of -FuzzMin
  [libfuzzer-build]     build-linux.sh --fuzz in the mirror (not counted in -FuzzMin)
  [libfuzzer]           run-libfuzzer.sh -LibFuzzerRuns for the manifest + parser harnesses, 30 % of -FuzzMin (by count,
                        D96; a run past its share = TIMEOUT)
  [size]                ctest -R ^link-size$ on build-release (pay-for-what-you-use size gate, Release)
  [phase-bench]         phase_bench.py --crux build-release\crux.exe (measure only; the record JSON moves to the log dir)
  [perf-target]         ctest -L perf-target on build-release (report only, T2 D-T2.6)
  [perf-target-linux]   ctest -L perf-target on the mirror's build-linux-release (from G12)
Logs: <LogRoot>\<yyyy-MM-dd>\ (gates.ps1 logs G<n>-<name>.log, the others <step>.log, gates.ps1 stdout runner.log);
summary.md there + <LogRoot>\latest.md, rewritten after every step. Day dirs older than -KeepDays are deleted.
Timeouts: each step has its own, capped by what is left of -WallCapMin (a step with < 1 min left = SKIP wall cap).
gates.ps1 gets -TimeoutMin a few minutes under the outer one, so it kills its own (and Linux) processes first; the outer
kill (Process.Kill tree + the recorded Linux process group for direct WSL steps) stops only processes started here.
-DryRun: prints the checkout and every step's command + timeout; runs, fetches and writes nothing.
Exit code 0 always (report only); verdicts live in summary.md.
#>
param(
    [switch]$DryRun,
    [string[]]$Only = @(),
    [string]$Ref = 'origin/main',
    [string]$LogRoot = 'C:\repos\tmp\nightly',
    [int]$WallCapMin = 300,
    [int]$FuzzMin = 20,
    [int]$KeepDays = 7,
    [int]$Jobs = 0,
    [int]$FrontendChunkRuns = 400,
    [long]$LibFuzzerRuns = 5000000
)
$ErrorActionPreference = 'Stop'
if ($PSVersionTable.PSVersion.Major -lt 7) {
    [Console]::Error.WriteLine('nightly: needs PowerShell 7+ (pwsh)')
    exit 0
}

$wallWatch = [Diagnostics.Stopwatch]::StartNew()
$startedAt = Get-Date
$day = $startedAt.ToString('yyyy-MM-dd')
$only = @($Only | ForEach-Object { $_ -split '[,\s]+' } | Where-Object { $_ })

# The repo = the parent of the shared git dir of this script's checkout (works from the main tree or any worktree).
$commonDir = "$(& git -C $PSScriptRoot rev-parse --path-format=absolute --git-common-dir 2>$null)".Trim()
if ($LASTEXITCODE -ne 0 -or !$commonDir) { [Console]::Error.WriteLine("nightly: $PSScriptRoot is not in a git checkout"); exit 0 }
$repo = [IO.Path]::GetFullPath((Split-Path -Parent $commonDir)).TrimEnd('\', '/')
$wt = Join-Path $repo '.claude\worktrees\__NIGHTLY__'
$dayDir = Join-Path $LogRoot $day
$build = Join-Path $wt 'build'
$buildRelease = Join-Path $wt 'build-release'
$wtScripts = Join-Path $wt 'scripts'
$daySeed = [long]$startedAt.ToString('yyyyMMdd')

function Get-ToolPath([string]$Name) {
    $command = Get-Command $Name -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if (!$command) { throw "$Name not found on PATH" }
    return $command.Source
}
function Get-PythonPath {
    $local = Get-ChildItem -Path "$env:USERPROFILE\AppData\Local\Programs\Python\Python*\python.exe", "$env:LOCALAPPDATA\Programs\Python\Python*\python.exe" -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | Select-Object -First 1
    if ($local) { return $local.FullName }
    return Get-ToolPath 'python'
}
function Get-WslPath([string]$WindowsPath) {
    $full = [IO.Path]::GetFullPath($WindowsPath)
    return '/mnt/' + $full.Substring(0, 1).ToLowerInvariant() + ($full.Substring(2) -replace '\\', '/')
}
function Get-LastLine([string]$Text) {
    $line = ($Text -split "`r?`n" | Where-Object { $_.Trim() } | Select-Object -Last 1)
    if (!$line) { return '' }
    $line = $line.Trim()
    if ($line.Length -gt 160) { $line = $line.Substring(0, 160) + '...' }
    return $line
}
function Write-Utf8([string]$Path, [string]$Text, [switch]$Append) {
    if ($Append) { [IO.File]::AppendAllText($Path, $Text, [Text.UTF8Encoding]::new($false)) }
    else { [IO.File]::WriteAllText($Path, $Text, [Text.UTF8Encoding]::new($false)) }
}

# --- child processes: only ones started here are ever killed --------------------------------------------------------
$script:children = [Collections.Generic.List[object]]::new()
# Exe: a full path or a tool name. A `wsl -e ...` child runs under setsid + scripts/wsl-pg.sh (its Linux process group
# id lands in <log>.pgid) so a timeout kills that group, not just wsl.exe.
function Start-Child([string]$Exe, [string[]]$ArgList, [string]$Log, [double]$TimeoutMin, [hashtable]$Env = @{}) {
    if (![IO.Path]::IsPathRooted($Exe)) { $Exe = if ($Exe -eq 'python') { Get-PythonPath } else { Get-ToolPath $Exe } }
    $start = [Diagnostics.ProcessStartInfo]::new($Exe)
    $pidFile = $null
    $launch = $ArgList
    if ([IO.Path]::GetFileNameWithoutExtension($Exe) -eq 'wsl' -and $ArgList.Count -gt 1 -and $ArgList[0] -eq '-e') {
        $pidFile = "$Log.pgid"
        if (Test-Path -LiteralPath $pidFile) { Remove-Item -LiteralPath $pidFile -Force }
        $launch = @('-e', 'setsid', '-w', 'bash', ((Get-WslPath $wtScripts) + '/wsl-pg.sh'), (Get-WslPath $pidFile)) + @($ArgList | Select-Object -Skip 1)
    }
    foreach ($argument in $launch) { $start.ArgumentList.Add($argument) }
    $start.WorkingDirectory = $(if (Test-Path -LiteralPath $wt) { $wt } else { $repo })
    foreach ($name in $Env.Keys) { $start.Environment[$name] = $Env[$name] }
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardInput = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $start.StandardOutputEncoding = [Text.Encoding]::UTF8
    $start.StandardErrorEncoding = [Text.Encoding]::UTF8
    $process = [Diagnostics.Process]::Start($start)
    $process.StandardInput.Close()
    $handle = [pscustomobject]@{
        Process = $process; Exe = $Exe; ArgList = $ArgList; Log = $Log; TimedOut = $false; PidFile = $pidFile; TimeoutMin = $TimeoutMin
        OutTask = $process.StandardOutput.ReadToEndAsync(); ErrTask = $process.StandardError.ReadToEndAsync()
        Deadline = [DateTime]::UtcNow.AddMinutes($TimeoutMin); Watch = [Diagnostics.Stopwatch]::StartNew()
    }
    $script:children.Add($handle)
    return $handle
}
function Stop-Child($Handle) {
    if ($Handle.PidFile -and (Test-Path -LiteralPath $Handle.PidFile)) {
        $text = "$(@(Get-Content -LiteralPath $Handle.PidFile -ErrorAction SilentlyContinue) | Select-Object -First 1)".Trim()
        if ($text -match '^[0-9]{2,9}$') {   # never signal pgid 0 / 1 or garbage
            try { & (Get-ToolPath 'wsl') -e bash -c "kill -TERM -- -$text 2>/dev/null; for i in `$(seq 30); do kill -0 -- -$text 2>/dev/null || exit 0; sleep 0.1; done; kill -KILL -- -$text 2>/dev/null; true" | Out-Null } catch { }
        }
    }
    try { $Handle.Process.Kill($true) } catch { }
}
# Returns @{ Rc; Text; Out; TimedOut; Seconds }; the output is appended to the child's log.
function Wait-Child($Handle) {
    $process = $Handle.Process
    while (!$process.WaitForExit(1000)) {
        if (!$Handle.TimedOut -and [DateTime]::UtcNow -ge $Handle.Deadline) { $Handle.TimedOut = $true; Stop-Child $Handle }
    }
    $process.WaitForExit()
    [void]$script:children.Remove($Handle)
    if ($Handle.PidFile -and (Test-Path -LiteralPath $Handle.PidFile)) { Remove-Item -LiteralPath $Handle.PidFile -Force -ErrorAction SilentlyContinue }
    $out = $Handle.OutTask.Result
    $text = $out
    if ($Handle.ErrTask.Result) { $text += "`n--- stderr ---`n" + $Handle.ErrTask.Result }
    if ($Handle.TimedOut) { $text += "`n--- killed after $([Math]::Round($Handle.TimeoutMin, 1)) min ---`n" }
    Write-Utf8 $Handle.Log "`$ $($Handle.Exe) $($Handle.ArgList -join ' ')`n$text`n--- rc $($process.ExitCode) ---`n" -Append
    return @{ Rc = $process.ExitCode; Text = $text; Out = $out; TimedOut = $Handle.TimedOut; Seconds = $Handle.Watch.Elapsed.TotalSeconds }
}
function Invoke-Child([string]$Exe, [string[]]$ArgList, [string]$Log, [double]$TimeoutMin, [hashtable]$Env = @{}) {
    return Wait-Child (Start-Child $Exe $ArgList $Log $TimeoutMin $Env)
}

# ctest output -> detail ("n/n tests" or "k/n passed, failed: first 5 names").
function Get-CtestDetail([string]$Text) {
    if ($Text -match '(\d+)% tests passed, (\d+) tests? failed out of (\d+)') {
        $failed = [int]$Matches[2]; $total = [int]$Matches[3]
        if ($failed -eq 0) { return "$total/$total tests" }
        $list = if ($Text -match '(?s)The following tests FAILED:(.*)$') { $Matches[1] } else { '' }
        $names = @([regex]::Matches($list, '(?m)^\s*\d+\s+-\s+(\S+)\s+\(') | ForEach-Object { $_.Groups[1].Value })
        $shown = ($names | Select-Object -First 5) -join ', '
        if ($names.Count -gt 5) { $shown += " (+$($names.Count - 5) more)" }
        return "$($total - $failed)/$total passed, failed: $shown"
    }
    return Get-LastLine $Text
}

# --- summary ----------------------------------------------------------------------------------------------------------
$script:rows = [Collections.Generic.List[object]]::new()
$script:notes = [Collections.Generic.List[string]]::new()
$script:tip = '(unknown)'
$script:refUsed = $Ref
function Add-Row([string]$Name, [string]$Verdict, [double]$Seconds, [string]$Detail, [string]$Log) {
    $script:rows.Add([pscustomobject]@{ Name = $Name; Verdict = $Verdict; Seconds = [int][Math]::Round($Seconds); Detail = $Detail; Log = $Log })
    Write-Output ("{0,-18} {1,-7} {2,6}s  {3}" -f $Name, $Verdict, [int][Math]::Round($Seconds), $Detail)
}
function Write-Summary([switch]$Final) {
    $state = if ($Final) { 'done' } else { 'running' }
    $lines = @("# Crux nightly $day", '',
        "- tip: ``$($script:tip)`` ($($script:refUsed))",
        "- started: $($startedAt.ToString('yyyy-MM-dd HH:mm:ss')), wall: $([int]$wallWatch.Elapsed.TotalMinutes) min ($state, cap $WallCapMin min)",
        "- worktree: $wt")
    foreach ($note in $script:notes) { $lines += "- note: $note" }
    $counts = $script:rows | Group-Object Verdict | ForEach-Object { "$($_.Count) $($_.Name)" }
    $lines += @("- verdicts: $(($counts -join ', '))", '', '| gate | verdict | s | detail | log |', '|---|---|---:|---|---|')
    foreach ($row in $script:rows) {
        $detail = ($row.Detail -replace '\|', '/')
        $lines += "| $($row.Name) | $($row.Verdict) | $($row.Seconds) | $detail | $($row.Log) |"
    }
    $text = ($lines -join "`n") + "`n"
    Write-Utf8 (Join-Path $dayDir 'summary.md') $text
    Write-Utf8 (Join-Path $LogRoot 'latest.md') $text
}

# --- steps ------------------------------------------------------------------------------------------------------------
$share = @{ frontend = 0.4 * $FuzzMin; incremental = 0.3 * $FuzzMin; libfuzzer = 0.3 * $FuzzMin }
$gatesScript = Join-Path $wtScripts 'gates.ps1'
$pwshArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File')
$gatesCommon = @('-Worktree', $wt, '-LogDir', $dayDir, '-HeavyWaitMin', '30') + $(if ($Jobs -gt 0) { @('-Jobs', "$Jobs") } else { @() })
$steps = @(
    @{ Id = 'G1'; Kind = 'gates'; Gates = @('G1'); Timeout = 60 },
    @{ Id = 'G12+G3+G4'; Kind = 'gates'; Gates = @('G12', 'G3', 'G4'); Timeout = 150 },
    @{ Id = 'G8'; Kind = 'gates'; Gates = @('G8'); Timeout = 60 },
    @{ Id = 'G6'; Kind = 'gates'; Gates = @('G6'); Timeout = 10 },
    @{ Id = 'G10'; Kind = 'gates'; Gates = @('G10'); Timeout = 120 },
    @{ Id = 'G11'; Kind = 'gates'; Gates = @('G11'); Timeout = 20 },
    @{ Id = 'release'; Kind = 'cmd'; Timeout = 60; Exe = 'pwsh'
        Args = $pwshArgs + @((Join-Path $wtScripts 'build.ps1'), '-Configuration', 'Release', '-BuildDirectory', $buildRelease, '-SkipTests') },
    @{ Id = 'fuzz-frontend'; Kind = 'chunks'; Timeout = $share.frontend; Needs = 'G1' },
    @{ Id = 'fuzz-incremental'; Kind = 'cmd'; Timeout = $share.incremental + 5; Needs = 'release'; Exe = 'python'
        Args = @('-I', (Join-Path $wtScripts 'incremental_fuzz.py'), '--crux', (Join-Path $buildRelease 'crux.exe'),
            '--work', (Join-Path $dayDir 'fuzz-incremental-work'), '--seed', "$daySeed", '--sequences', '500', '--max-ops', '6', '--size', '10k',
            '--time-limit', "$([int](60 * [Math]::Max(1, $share.incremental - 1)))", '--log', (Join-Path $dayDir 'fuzz-incremental-sequences.log'),
            '--regressions', (Join-Path $dayDir 'fuzz-incremental-regressions.json')); Cleanup = (Join-Path $dayDir 'fuzz-incremental-work') },
    @{ Id = 'libfuzzer-build'; Kind = 'cmd'; Timeout = 40; Mirror = $true; Exe = 'wsl'; Args = @('-e', 'bash', '{MIRROR}/scripts/build-linux.sh', '--fuzz') },
    @{ Id = 'libfuzzer'; Kind = 'multi'; Mirror = $true; Needs = 'libfuzzer-build'; Timeout = $share.libfuzzer; Parts = @(
        @{ Name = 'manifest'; Exe = 'wsl'; Args = @('-e', 'bash', '{MIRROR}/scripts/run-libfuzzer.sh', "$LibFuzzerRuns", 'manifest') },
        @{ Name = 'parser'; Exe = 'wsl'; Args = @('-e', 'bash', '{MIRROR}/scripts/run-libfuzzer.sh', "$LibFuzzerRuns", 'parser') }) },
    @{ Id = 'size'; Kind = 'cmd'; Ctest = $true; Timeout = 10; Needs = 'release'; Exe = 'ctest'
        Args = @('--test-dir', $buildRelease, '-R', '^link-size$', '--no-tests=error', '--output-on-failure') },
    @{ Id = 'phase-bench'; Kind = 'cmd'; Timeout = 30; Needs = 'release'; Exe = 'python'
        Args = @('-I', (Join-Path $wtScripts 'phase_bench.py'), '--crux', (Join-Path $buildRelease 'crux.exe'), '--work', (Join-Path $dayDir 'phase-bench-work')) },
    @{ Id = 'perf-target'; Kind = 'cmd'; Ctest = $true; Timeout = 60; Needs = 'release'; Exe = 'ctest'
        Args = @('--test-dir', $buildRelease, '-L', 'perf-target', '--no-tests=error', '--output-on-failure') },
    @{ Id = 'perf-target-linux'; Kind = 'cmd'; Ctest = $true; Timeout = 60; Mirror = $true; Needs = 'G12'; Exe = 'wsl'
        Args = @('-e', 'ctest', '--test-dir', '{MIRROR}/build-linux-release', '-L', 'perf-target', '--no-tests=error', '--output-on-failure') }
)
# -Only: a step runs if its id or one of its gates is named; a gates step then runs only the named gates.
foreach ($step in $steps) {
    $ids = @($step.Id) + @($step.Gates | Where-Object { $_ })
    $step.Selected = !$only.Count -or @($ids | Where-Object { $only -contains $_ }).Count -gt 0
    if ($step.Kind -eq 'gates' -and $only.Count) { $step.Gates = @($step.Gates | Where-Object { $only -contains $_ -or $only -contains $step.Id }) }
}
$unknown = @($only | Where-Object { $o = $_; !@($steps | Where-Object { $_.Id -eq $o -or @($_.Gates) -contains $o }).Count })
if ($unknown.Count) { [Console]::Error.WriteLine("nightly: unknown -Only id(s): $($unknown -join ', ')"); exit 0 }

function Get-StepCommand($Step, [double]$Timeout) {
    if ($Step.Kind -eq 'gates') {
        $inner = [Math]::Max(1, [int][Math]::Floor($Timeout) - 5)
        return @{ Exe = 'pwsh'; Args = ($pwshArgs + @($gatesScript, '-Gates', ($Step.Gates -join ',')) + $gatesCommon + @('-TimeoutMin', "$inner")) }
    }
    return @{ Exe = $Step.Exe; Args = $Step.Args }
}
function Resolve-Tokens([string[]]$ArgList) {
    return @($ArgList | ForEach-Object { $_.Replace('{MIRROR}', $(if ($script:mirror) { $script:mirror } else { '{MIRROR}' })) })
}

if ($DryRun) {
    $sha = "$(& git -C $repo rev-parse --verify --quiet "$Ref^{commit}" 2>$null)".Trim()
    Write-Output "nightly dry run $day (runs, fetches and writes nothing)"
    Write-Output "repo: $repo"
    Write-Output "worktree: $wt ($(if (Test-Path -LiteralPath (Join-Path $wt '.git')) { 'exists: checkout --detach --force + clean -fd' } else { 'missing: worktree add --detach' }))"
    Write-Output "ref: git fetch origin main, then $Ref (now $(if ($sha) { $sha } else { 'unresolved' })); fallback main"
    Write-Output "logs: $dayDir; summary.md + $(Join-Path $LogRoot 'latest.md'); keep $KeepDays days"
    Write-Output "wall cap: $WallCapMin min; fuzz: $FuzzMin min (frontend $($share.frontend), incremental $($share.incremental), libfuzzer $($share.libfuzzer))"
    $total = 0
    foreach ($step in $steps) {
        if (!$step.Selected) { Write-Output ("  {0,-18} (not selected)" -f $step.Id); continue }
        $total += $step.Timeout
        $needs = if ($step.Needs) { " needs=$($step.Needs)" } else { '' }
        Write-Output ("  {0,-18} timeout {1,5} min{2}" -f $step.Id, [Math]::Round($step.Timeout, 1), $needs)
        if ($step.Kind -eq 'multi') { foreach ($part in $step.Parts) { Write-Output "      $($part.Exe) $($part.Args -join ' ')" } }
        elseif ($step.Kind -eq 'chunks') { Write-Output "      python -I $(Join-Path $wtScripts 'frontend_fuzz.py') $(Join-Path $build 'cruxc.exe') --stage parse --runs $FrontendChunkRuns --seed $($daySeed * 1000)+i --scratch $(Join-Path $dayDir 'fuzz-frontend')\chunk-i (loop)" }
        else { $command = Get-StepCommand $step $step.Timeout; Write-Output "      $($command.Exe) $($command.Args -join ' ')" }
    }
    Write-Output "sum of step timeouts: $([Math]::Round($total)) min (wall cap $WallCapMin min cuts the tail)"
    exit 0
}

# --- run --------------------------------------------------------------------------------------------------------------
[void](New-Item -ItemType Directory -Force -Path $dayDir)
$runnerLog = Join-Path $dayDir 'runner.log'
$script:status = @{}   # step id / gate -> PASS | FAIL | TIMEOUT | SKIP
$script:mirror = $null
$gateNeeds = @{ G3 = 'G1'; G11 = 'G1' }   # Win Debug ctest gates need this night's Win Debug build

function Get-Remaining { return $WallCapMin - $wallWatch.Elapsed.TotalMinutes }

# Moves the nightly worktree to the tip. Returns the sha or throws.
function Sync-Worktree {
    $log = Join-Path $dayDir 'checkout.log'
    $fetch = Invoke-Child 'git' @('-C', $repo, 'fetch', '--quiet', 'origin', 'main') $log 5 @{ GIT_TERMINAL_PROMPT = '0' }
    $target = $Ref
    if ($fetch.Rc -ne 0 -or $fetch.TimedOut) {
        $target = 'main'
        $script:notes.Add("git fetch failed (rc=$($fetch.Rc)$(if ($fetch.TimedOut) { ', timeout' })): ran local main instead of $Ref")
    }
    $sha = "$(& git -C $repo rev-parse --verify --quiet "$target^{commit}" 2>$null)".Trim()
    if (!$sha) { throw "cannot resolve $target" }
    $script:refUsed = $target
    $isOurs = $false
    if (Test-Path -LiteralPath (Join-Path $wt '.git')) {
        $theirs = "$(& git -C $wt rev-parse --path-format=absolute --git-common-dir 2>$null)".Trim()
        $isOurs = $theirs -and ([IO.Path]::GetFullPath($theirs).TrimEnd('\', '/') -eq [IO.Path]::GetFullPath($commonDir).TrimEnd('\', '/'))
    }
    if (!$isOurs) {
        if (Test-Path -LiteralPath $wt) {
            # A broken leftover: set it aside (never delete), then re-create.
            $aside = "$wt.broken-$($startedAt.ToString('yyyyMMdd-HHmmss'))"
            Move-Item -LiteralPath $wt -Destination $aside
            $script:notes.Add("moved a broken $wt to $aside")
        }
        [void](Invoke-Child 'git' @('-C', $repo, 'worktree', 'prune') $log 2)
        $add = Invoke-Child 'git' @('-C', $repo, 'worktree', 'add', '--detach', $wt, $sha) $log 15
        if ($add.Rc -ne 0) { throw "git worktree add rc=$($add.Rc) $(Get-LastLine $add.Text)" }
    }
    else {
        $checkout = Invoke-Child 'git' @('-C', $wt, 'checkout', '--detach', '--force', $sha) $log 15
        if ($checkout.Rc -ne 0) { throw "git checkout rc=$($checkout.Rc) $(Get-LastLine $checkout.Text)" }
        # Untracked leftovers only (-fd, not -x): the ignored build dirs stay warm.
        $clean = Invoke-Child 'git' @('-C', $wt, 'clean', '-fd', '-q') $log 5
        if ($clean.Rc -ne 0) { throw "git clean rc=$($clean.Rc) $(Get-LastLine $clean.Text)" }
    }
    $head = "$(& git -C $wt rev-parse HEAD 2>$null)".Trim()
    if ($head -ne $sha) { throw "worktree HEAD $head != $sha" }
    return $sha
}

function Get-Mirror([double]$Timeout) {
    if ($script:mirror) { return $script:mirror }
    $log = Join-Path $dayDir 'mirror-runner.log'
    $step = Invoke-Child 'pwsh' ($pwshArgs + @($gatesScript, '-MirrorOnly', '-Worktree', $wt, '-LogDir', $dayDir)) $log $Timeout
    $dst = @($step.Out -split "`r?`n" | ForEach-Object { $_.Trim() } | Where-Object { $_ }) | Select-Object -Last 1
    if ($step.Rc -ne 0 -or $dst -notmatch '^/.*/src$') { throw "mirror rc=$($step.Rc) $(Get-LastLine $step.Text)" }
    $script:mirror = $dst
    return $dst
}

function Invoke-GatesStep($Step, [double]$Timeout) {
    $command = Get-StepCommand $Step $Timeout
    $result = Invoke-Child $command.Exe $command.Args $runnerLog $Timeout
    $seen = @{}
    foreach ($line in ($result.Out -split "`r?`n")) {
        if ($line -match '^(G\d+) [\w-]+: (PASS|FAIL|SKIP) ?(.*) \((\d+)s\) log=(.+)$') {
            $verdict = $Matches[2]; $detail = $Matches[3].Trim()
            if ($verdict -eq 'FAIL' -and $detail -match 'timeout after') { $verdict = 'TIMEOUT' }
            $seen[$Matches[1]] = $true
            $script:status[$Matches[1]] = $verdict
            Add-Row $Matches[1] $verdict ([double]$Matches[4]) $detail $Matches[5].Trim()
        }
    }
    foreach ($gate in $Step.Gates) {
        if ($seen.ContainsKey($gate)) { continue }
        $verdict = if ($result.TimedOut) { 'TIMEOUT' } else { 'FAIL' }
        $script:status[$gate] = $verdict
        Add-Row $gate $verdict $result.Seconds "no gate line (gates.ps1 rc=$($result.Rc)) $(Get-LastLine $result.Text)" $runnerLog
    }
}

function Invoke-ChunksStep($Step, [double]$Timeout) {
    $log = Join-Path $dayDir "$($Step.Id).log"
    $scratchRoot = Join-Path $dayDir 'fuzz-frontend'
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $chunks = 0; $verdict = 'PASS'; $detail = ''
    while ($true) {
        $left = $Timeout - $watch.Elapsed.TotalMinutes
        if ($left -lt 0.5) { break }
        $seed = $daySeed * 1000 + $chunks
        $scratch = Join-Path $scratchRoot "chunk-$chunks"
        $run = Invoke-Child 'python' @('-I', (Join-Path $wtScripts 'frontend_fuzz.py'), (Join-Path $build 'cruxc.exe'), '--stage', 'parse',
            '--runs', "$FrontendChunkRuns", '--seed', "$seed", '--scratch', $scratch) $log $left
        if ($run.TimedOut) { break }   # the budget ran out mid-chunk: not a finding
        if ($run.Rc -ne 0) {
            $verdict = 'FAIL'
            $detail = "seed $seed rc=$($run.Rc) (findings kept in $scratch): $(Get-LastLine $run.Out)"
            break
        }
        Remove-Item -LiteralPath $scratch -Recurse -Force -ErrorAction SilentlyContinue
        $chunks++
    }
    if ($verdict -eq 'PASS') {
        $detail = "$chunks chunks x $FrontendChunkRuns runs, seeds $($daySeed * 1000)..$($daySeed * 1000 + [Math]::Max(0, $chunks - 1)), no finding"
        if (!$chunks) { $verdict = 'TIMEOUT'; $detail = 'no chunk finished in the budget' }
        if ((Test-Path -LiteralPath $scratchRoot) -and !(Get-ChildItem -LiteralPath $scratchRoot -Recurse -File -Filter '*.cx' -ErrorAction SilentlyContinue | Where-Object { $_.FullName -match '\\findings\\' })) {
            Remove-Item -LiteralPath $scratchRoot -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
    $script:status[$Step.Id] = $verdict
    Add-Row $Step.Id $verdict $watch.Elapsed.TotalSeconds $detail $log
}

function Invoke-CmdStep($Step, [double]$Timeout) {
    $log = Join-Path $dayDir "$($Step.Id).log"
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $parts = if ($Step.Kind -eq 'multi') { $Step.Parts } else { @(@{ Name = ''; Exe = $Step.Exe; Args = $Step.Args }) }
    $verdict = 'PASS'; $details = @()
    if ($Step.Mirror) { [void](Get-Mirror ([Math]::Min(15, $Timeout))) }
    foreach ($part in $parts) {
        $partTimeout = if ($Step.Kind -eq 'multi') { $Timeout / $parts.Count } else { $Timeout - $watch.Elapsed.TotalMinutes }
        $run = Invoke-Child $part.Exe (Resolve-Tokens $part.Args) $log ([Math]::Max(0.5, $partTimeout))
        $text = if ($Step.Ctest) { Get-CtestDetail $run.Text } else { Get-LastLine $run.Out }
        $partVerdict = if ($run.TimedOut) { 'TIMEOUT' } elseif ($run.Rc -ne 0) { 'FAIL' } else { 'PASS' }
        if ($partVerdict -ne 'PASS' -and $verdict -ne 'FAIL') { $verdict = $partVerdict }
        $prefix = if ($part.Name) { "$($part.Name): " } else { '' }
        $suffix = if ($partVerdict -ne 'PASS') { " [$partVerdict rc=$($run.Rc)]" } else { '' }
        $details += "$prefix$text$suffix"
    }
    if ($Step.Cleanup) { Remove-Item -LiteralPath $Step.Cleanup -Recurse -Force -ErrorAction SilentlyContinue }
    if ($Step.Id -eq 'phase-bench') {
        # phase_bench.py writes its record into the worktree; keep it with the logs, leave the worktree clean.
        foreach ($record in @(Get-ChildItem -Path (Join-Path $wt 'benchmarks\performance') -Recurse -Filter 'windows-phase-record.json' -ErrorAction SilentlyContinue |
                Where-Object { !(& git -C $wt ls-files -- $_.FullName) })) {
            Move-Item -LiteralPath $record.FullName -Destination (Join-Path $dayDir "phase-record-$($record.Directory.Name).json") -Force
            if (!(Get-ChildItem -LiteralPath $record.Directory.FullName -Force)) { Remove-Item -LiteralPath $record.Directory.FullName }
        }
    }
    $script:status[$Step.Id] = $verdict
    Add-Row $Step.Id $verdict $watch.Elapsed.TotalSeconds ($details -join '; ') $log
}

try {
    "nightly $day start $($startedAt.ToString('HH:mm:ss'))" | Write-Output
    # Retention: day dirs older than -KeepDays go (ours only: the yyyy-MM-dd name pattern under LogRoot).
    $cutoff = $startedAt.Date.AddDays(-$KeepDays)
    foreach ($dir in @(Get-ChildItem -LiteralPath $LogRoot -Directory -ErrorAction SilentlyContinue)) {
        $when = [DateTime]::MinValue
        if ($dir.Name -match '^\d{4}-\d{2}-\d{2}$' -and [DateTime]::TryParseExact($dir.Name, 'yyyy-MM-dd', [Globalization.CultureInfo]::InvariantCulture, 'None', [ref]$when) -and $when -lt $cutoff) {
            Remove-Item -LiteralPath $dir.FullName -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
    $checkoutWatch = [Diagnostics.Stopwatch]::StartNew()
    $script:tip = Sync-Worktree
    Add-Row 'checkout' 'PASS' $checkoutWatch.Elapsed.TotalSeconds "$($script:tip) ($($script:refUsed))" (Join-Path $dayDir 'checkout.log')
    Write-Summary
    foreach ($step in $steps) {
        if (!$step.Selected) { continue }
        if ($step.Kind -eq 'gates') {
            # A Win ctest gate on a failed Win build would test stale binaries: skip just that gate (Linux ones still run).
            foreach ($gate in @($step.Gates | Where-Object { $gateNeeds.ContainsKey($_) -and $script:status.ContainsKey($gateNeeds[$_]) -and $script:status[$gateNeeds[$_]] -ne 'PASS' })) {
                $script:status[$gate] = 'SKIP'; Add-Row $gate 'SKIP' 0 "needs $($gateNeeds[$gate]) ($($script:status[$gateNeeds[$gate]]))" '-'
                $step.Gates = @($step.Gates | Where-Object { $_ -ne $gate })
            }
        }
        $names = if ($step.Kind -eq 'gates') { @($step.Gates) } else { @($step.Id) }
        if (!$names.Count) { Write-Summary; continue }
        $needs = $step.Needs
        if ($needs -and $script:status.ContainsKey($needs) -and $script:status[$needs] -ne 'PASS') {
            foreach ($name in $names) { $script:status[$name] = 'SKIP'; Add-Row $name 'SKIP' 0 "needs $needs ($($script:status[$needs]))" '-' }
            Write-Summary
            continue
        }
        $left = Get-Remaining
        if ($left -lt 1) {
            foreach ($name in $names) { $script:status[$name] = 'SKIP'; Add-Row $name 'SKIP' 0 "wall cap $WallCapMin min reached" '-' }
            Write-Summary
            continue
        }
        $timeout = [Math]::Min([double]$step.Timeout, $left)
        try {
            switch ($step.Kind) {
                'gates' { Invoke-GatesStep $step $timeout }
                'chunks' { Invoke-ChunksStep $step $timeout }
                default { Invoke-CmdStep $step $timeout }
            }
        }
        catch {
            foreach ($name in $names) { $script:status[$name] = 'FAIL'; Add-Row $name 'FAIL' 0 "error: $($_.Exception.Message)" $runnerLog }
        }
        Write-Summary
    }
}
catch {
    $script:notes.Add("aborted: $($_.Exception.Message)")
    Add-Row 'checkout' 'FAIL' 0 "error: $($_.Exception.Message)" (Join-Path $dayDir 'checkout.log')
}
finally {
    foreach ($handle in @($script:children)) { if (!$handle.Process.HasExited) { Stop-Child $handle } }
    try { Write-Summary -Final } catch { [Console]::Error.WriteLine("nightly: summary write failed: $($_.Exception.Message)") }
    Write-Output "nightly done: $(Join-Path $dayDir 'summary.md')"
}
exit 0
