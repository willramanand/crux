<#
Compact gate runner (dev tooling, never ships). One summary line per gate on stdout, full output in log files.

  pwsh -NoProfile -File scripts/gates.ps1 [-Gates G1,G8,G2,G7] [-Worktree <path>] [-BuildDir <dir>]
                                           [-LogDir <dir>] [-SnapshotRef <dir>] [-TimeoutMin <n>]
                                           [-GateEnv G5:CRUX_INTERNAL_SINK_CHECK=1,NAME=VALUE] [-Serial] [-MirrorOnly]
                                           [-Jobs <n>] [-HeavySlots <n>] [-HeavyWaitMin <n>]

Needs PowerShell 7+ (`pwsh`); Windows PowerShell 5 exits 2 with a message.
-GateEnv: environment for the gate processes only (never this shell). `G<n>:NAME=VALUE` applies to that gate,
`NAME=VALUE` to every gate; comma-separated under -File (so values cannot hold commas). The names are also
appended to WSLENV, so the WSL gates (G4, G10) see them inside Linux too. Example: the G5 snapshot with the
sink + count check: -Gates G5 -GateEnv G5:CRUX_INTERNAL_SINK_CHECK=1.

Gates (commands as in docs/archive/fast-builds-p1b-plan.md "Gates" and .githooks/pre-push):
  G1 build             scripts/build.ps1 -SkipTests (Win Debug configure + build)
  G2 fast-ctest        ctest -C Fast -L fast -j <Jobs> --no-tests=error
  G3 full-ctest        ctest -j <Jobs> (everything but labels debugger-ext, perf-target; Win Debug tip)
  G4 linux             wsl bash <mirror>/scripts/build-linux.sh (Linux Debug build + ctest)
  G5 ir-snapshot       ir_snapshot.py snapshot <BuildDir>\cruxc.exe <SnapshotRef's sibling "corpus"> + diff vs -SnapshotRef
  G6 lowering-escapes  scripts/check_lowering_escapes.py
  G7 perf-gate         ctest -C Fast -L ^perf-gate$ --no-tests=error
  G8 check-cpp         scripts/check-cpp.ps1 -RequireCommitted (format + tidy); -TidySince <ref> = step mode: tidy only
                       sources changed since the merge base with <ref> + includers of changed headers (pre-push: the pushed range)
  G10 tsan             wsl bash <mirror>/scripts/build-linux.sh --tsan (Linux TSan build + whole ctest suite)
  G11 debugger         ctest -L debugger-ext (gdb / cdb cases, D292; G3 + G4 exclude the label; a missing debugger FAILS)
  G12 linux-compile    wsl bash <mirror>/scripts/build-linux.sh --skip-tests Release (Linux Release compile only, own
                       build dir build-linux-release; push gate: Linux broke unseen on main, fc13a02e). No WSL / no
                       distro -> SKIP line with the reason, not a failure.
Default = exit gate: G1 G8 G2 G7. G3 G4 G5 G6 G10 G11 G12 only when asked. Push gate = G1 G8 G2 G7 G12 G3.
Gates run in the fixed order G1 G8 G2 G7 G12 G3 G6 G4 G10 G5 G11;
a failed G1 skips the rest. Each command runs in its own process (killed on -TimeoutMin, only the process started
here); no prompts. Exit code 0 only if every requested gate passed.
G12, G3 and G4 (heavy suites) start together once the gates before them are done, each with its own timeout and kill;
G10 runs alone after both finished (D132: TSan wall-time-bound tests). Lines still print in the fixed order with
each gate's own seconds (D89). A failure under concurrency is a FAIL (no retry); for a load flake lower that gate's
CRUX_TEST_JOBS (-GateEnv G4:CRUX_TEST_JOBS=4) or -Jobs. -GateEnv CRUX_TEST_JOBS does not reach the conformance-* /
ir-sink-equivalence-* shards: their ctest ENVIRONMENT pins it to 2 (CRUX_SUITE_SHARD_JOBS); lower -Jobs for those.
-Serial runs all three one after another, as before.
-Jobs (T2, gate-speed-t1.md `### T2`): ctest -j for G2 and G3; default $env:CRUX_GATE_JOBS, else a quarter of the
logical CPUs (min 1). Tests that run their own workers carry a CTest PROCESSORS weight (conformance-* and
ir-sink-equivalence-* shards 2 = their worker count, borrow-diff / borrow-model / fmt-cx 4), so -j packs by CPU need,
not process count; ctest starts the longest tests first (CTestCostData.txt history, else the CMake COST hints, D-T2.7).
-Jobs 1 = the old serial G3.
Heavy-gate slots (D-T2.5, scripts/heavy_gate_lock.ps1): G3 and full G8 (no -TidySince) each hold one machine-wide
slot while they run (default 1 slot: lanes take turns; -HeavySlots / CRUX_HEAVY_GATE_SLOTS = 2 lets two overlap).
A gate that waits prints one "heavy-gate: ... waiting" line; after -HeavyWaitMin (CRUX_HEAVY_GATE_WAIT_MIN, default
90) it runs anyway and its line says CONTENDED. A killed holder frees its slot (the lock is an open file handle).
<mirror> (G4, G10): before the first Linux gate the worktree is copied to WSL ext4 by scripts/wsl_mirror.py,
~/tmp/crux-gates/<worktree leaf>-<path hash>/src, kept between runs (incremental Linux builds; D90, D130). The file
list (git ls-files -c -o --exclude-standard, uncommitted files included), the index modes (git ls-files -s: exec bit
of each file) and mirror.log go to the log dir.
-MirrorOnly: copy the worktree to the mirror, print its absolute path (the last stdout line) and exit; no gate runs
(scripts/phase_end.ps1 mirrors once, then runs its Linux parts from that path).
#>
param(
    [string[]]$Gates = @('G1', 'G8', 'G2', 'G7'),
    [string]$Worktree,
    [string]$BuildDir,
    [string]$LogDir,
    [string]$SnapshotRef,
    [int]$TimeoutMin = 60,
    [string[]]$GateEnv = @(),
    [string]$TidySince,
    [switch]$Serial,
    [switch]$MirrorOnly,
    [int]$Jobs = 0,
    [int]$HeavySlots = 0,
    [double]$HeavyWaitMin = 0
)
$ErrorActionPreference = 'Stop'
# G3 runs ~57 min serially on a loaded host (2026-11-25: 3366-3609 s), so the 60 min default killed passing runs.
if (!$PSBoundParameters.ContainsKey('TimeoutMin') -and ($Gates -join ',') -match 'G3') { $TimeoutMin = 120 }
# Invoke-Step needs .NET Core (ProcessStartInfo.ArgumentList, Process.Kill(bool)); under Windows PowerShell 5
# those fail mid-gate with an unrelated-looking error, so refuse up front.
if ($PSVersionTable.PSVersion.Major -lt 7) {
    [Console]::Error.WriteLine("gates: needs PowerShell 7+ (pwsh), this is $($PSVersionTable.PSEdition) $($PSVersionTable.PSVersion); run: pwsh -NoProfile -File scripts/gates.ps1 ...")
    exit 2
}

# `-File gates.ps1 -Gates G1,G2` passes one string "G1,G2"; split every element.
$requested = @($Gates | ForEach-Object { $_ -split '[,\s]+' } | Where-Object { $_ } | ForEach-Object { $_.ToUpperInvariant() })
$order = @('G1', 'G8', 'G2', 'G7', 'G12', 'G3', 'G6', 'G4', 'G10', 'G5', 'G11')
$names = @{ G1 = 'build'; G2 = 'fast-ctest'; G3 = 'full-ctest'; G4 = 'linux'; G5 = 'ir-snapshot'; G6 = 'lowering-escapes'; G7 = 'perf-gate'; G8 = 'check-cpp'; G10 = 'tsan'; G11 = 'debugger'; G12 = 'linux-compile' }
foreach ($gate in $requested) {
    if ($order -notcontains $gate) { [Console]::Error.WriteLine("gates: unknown gate '$gate' (known: G1..G8, G10, G11, G12)"); exit 2 }
}
if (!$requested) { [Console]::Error.WriteLine('gates: no gates requested'); exit 2 }
$selected = @($order | Where-Object { $requested -contains $_ })

# -GateEnv -> @{ '*' or 'G<n>' = ordered @{ NAME = VALUE } }.
$gateEnvironment = @{}
foreach ($entry in @($GateEnv | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })) {
    if ($entry -notmatch '^(?:(G\d+):)?([A-Za-z_][A-Za-z0-9_]*)=(.*)$') {
        [Console]::Error.WriteLine("gates: bad -GateEnv entry '$entry' (want [G<n>:]NAME=VALUE)"); exit 2
    }
    $scope = if ($Matches[1]) { $Matches[1].ToUpperInvariant() } else { '*' }
    if ($scope -ne '*' -and $order -notcontains $scope) { [Console]::Error.WriteLine("gates: -GateEnv names unknown gate '$scope'"); exit 2 }
    if (!$gateEnvironment.ContainsKey($scope)) { $gateEnvironment[$scope] = [ordered]@{} }
    $gateEnvironment[$scope][$Matches[2]] = $Matches[3]
}
$script:stepEnvironment = [ordered]@{}   # set per gate in the main loop, read by Invoke-Step

if (!$Worktree) { $Worktree = Split-Path -Parent $PSScriptRoot }
$Worktree = [IO.Path]::GetFullPath($Worktree).TrimEnd('\', '/')
$defaultBuild = Join-Path $Worktree 'build'
if (!$BuildDir) { $BuildDir = $defaultBuild }
$BuildDir = [IO.Path]::GetFullPath($BuildDir).TrimEnd('\', '/')
if (!$LogDir) {
    $label = (& git -C $Worktree rev-parse --abbrev-ref HEAD 2>$null)
    if ($LASTEXITCODE -ne 0 -or !$label -or $label -eq 'HEAD') { $label = Split-Path -Leaf $Worktree }
    $label = ($label -replace '[^A-Za-z0-9._-]', '-')
    $LogDir = "C:\repos\tmp\gates-$label"
}
$LogDir = [IO.Path]::GetFullPath($LogDir)
[void](New-Item -ItemType Directory -Force -Path $LogDir)
$scripts = Join-Path $Worktree 'scripts'
# ctest -j for G2 / G3 (T2): -Jobs, else CRUX_GATE_JOBS, else a quarter of the logical CPUs.
if ($Jobs -lt 1) { $Jobs = if ($env:CRUX_GATE_JOBS) { [int]$env:CRUX_GATE_JOBS } else { [Math]::Max(1, [int][Math]::Floor([Environment]::ProcessorCount / 4)) } }
if ($Jobs -lt 1) { [Console]::Error.WriteLine("gates: CRUX_GATE_JOBS=$($env:CRUX_GATE_JOBS): want >= 1"); exit 2 }
$ctestJobs = "$Jobs"
# This script's own copy (not the worktree's): the lock must match across lanes on older branches too.
. (Join-Path $PSScriptRoot 'heavy_gate_lock.ps1')

function Get-LastLine([string]$Text) {
    $line = ($Text -split "`r?`n" | Where-Object { $_.Trim() } | Select-Object -Last 1)
    if (!$line) { return '' }
    $line = $line.Trim()
    if ($line.Length -gt 140) { $line = $line.Substring(0, 140) + '...' }
    return $line
}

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

# Steps still running (Start-Step adds, Wait-Step removes): each has its own deadline, checked while any step is
# waited on, so a hung concurrent gate is killed on time even while an earlier one is being waited for.
$script:running = [Collections.Generic.List[object]]::new()

# Starts one command in its own process (stdin closed, stdout + stderr captured). Returns a handle for Wait-Step.
function Start-Step([string]$Exe, [string[]]$ArgList, [string]$Log, [string]$WorkDir) {
    $start = [Diagnostics.ProcessStartInfo]::new($Exe)
    # A wsl step runs under setsid + scripts/wsl-pg.sh, which records the step's Linux process group id in <log>.pgid:
    # a timeout or Ctrl+C kills that group (Process.Kill on wsl.exe alone leaves the Linux ninja / ctest running).
    $pidFile = $null
    $launch = $ArgList
    if ([IO.Path]::GetFileNameWithoutExtension($Exe) -eq 'wsl' -and $ArgList.Count -gt 1 -and $ArgList[0] -eq '-e') {
        $pidFile = "$Log.pgid"
        if (Test-Path -LiteralPath $pidFile) { Remove-Item -LiteralPath $pidFile -Force }
        $launch = @('-e', 'setsid', '-w', 'bash', ((Get-WslPath $PSScriptRoot) + '/wsl-pg.sh'), (Get-WslPath $pidFile)) + @($ArgList | Select-Object -Skip 1)
    }
    foreach ($argument in $launch) { $start.ArgumentList.Add($argument) }
    $start.WorkingDirectory = $WorkDir
    foreach ($name in $script:stepEnvironment.Keys) { $start.Environment[$name] = $script:stepEnvironment[$name] }
    # wsl.exe passes a Windows variable into Linux only when WSLENV names it (G4, G10).
    if ($script:stepEnvironment.Count) {
        $shared = @(@($start.Environment['WSLENV']) + @($script:stepEnvironment.Keys) | Where-Object { $_ })
        $start.Environment['WSLENV'] = $shared -join ':'
    }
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
        Process = $process; Exe = $Exe; ArgList = $ArgList; Log = $Log; TimedOut = $false; PidFile = $pidFile
        OutTask = $process.StandardOutput.ReadToEndAsync(); ErrTask = $process.StandardError.ReadToEndAsync()
        Deadline = [DateTime]::UtcNow.AddMinutes($TimeoutMin); Watch = [Diagnostics.Stopwatch]::StartNew()
    }
    $script:running.Add($handle)
    return $handle
}

# Kills the Linux process group of a wsl step, by the id wsl-pg.sh recorded for it (nothing else: no name matching).
function Stop-LinuxGroup($Handle) {
    if (!$Handle.PidFile -or !(Test-Path -LiteralPath $Handle.PidFile)) { return }
    $text = "$(@(Get-Content -LiteralPath $Handle.PidFile -ErrorAction SilentlyContinue) | Select-Object -First 1)".Trim()
    if ($text -notmatch '^[0-9]{2,9}$') { return }   # a pgid of 0 / 1 or garbage: never signal it
    try { & (Get-ToolPath 'wsl') -e bash -c "kill -TERM -- -$text 2>/dev/null; for i in `$(seq 30); do kill -0 -- -$text 2>/dev/null || exit 0; sleep 0.1; done; kill -KILL -- -$text 2>/dev/null; true" | Out-Null } catch { }
}
# Stops one running step: its Linux process group first (wsl steps), then the Windows process tree.
function Stop-Step($Handle) {
    Stop-LinuxGroup $Handle
    try { $Handle.Process.Kill($true) } catch { }
}

# Kills (with children) every running step past its deadline: only processes started here, never anything else.
function Stop-ExpiredSteps {
    foreach ($handle in @($script:running)) {
        if (!$handle.TimedOut -and !$handle.Process.HasExited -and [DateTime]::UtcNow -ge $handle.Deadline) {
            $handle.TimedOut = $true
            Stop-Step $handle
        }
    }
}

# Waits for a started step, appends its output to its log. Returns @{ Rc; Text; Out; TimedOut; Seconds }
# (Seconds = the step's own wall time, start to exit, even if it finished while another step was waited on).
function Wait-Step($Handle) {
    $process = $Handle.Process
    while (!$process.WaitForExit(200)) { Stop-ExpiredSteps }
    $process.WaitForExit()
    [void]$script:running.Remove($Handle)
    # The group is over: drop its id file so nothing (phase_end's part kill) signals a recycled pgid later.
    if ($Handle.PidFile -and (Test-Path -LiteralPath $Handle.PidFile)) { Remove-Item -LiteralPath $Handle.PidFile -Force -ErrorAction SilentlyContinue }
    try { $seconds = ($process.ExitTime - $process.StartTime).TotalSeconds } catch { $seconds = $Handle.Watch.Elapsed.TotalSeconds }
    $out = $Handle.OutTask.Result
    $text = $out
    if ($Handle.ErrTask.Result) { $text += "`n--- stderr ---`n" + $Handle.ErrTask.Result }
    if ($Handle.TimedOut) { $text += "`n--- killed after $TimeoutMin min ---`n" }
    [IO.File]::AppendAllText($Handle.Log, "`$ $($Handle.Exe) $($Handle.ArgList -join ' ')`n$text`n--- rc $($process.ExitCode) ---`n", [Text.UTF8Encoding]::new($false))
    return @{ Rc = $process.ExitCode; Text = $text; Out = $out; TimedOut = $Handle.TimedOut; Seconds = $seconds }
}

# Runs one command to completion (Start-Step + Wait-Step); killed on -TimeoutMin.
function Invoke-Step([string]$Exe, [string[]]$ArgList, [string]$Log, [string]$WorkDir) {
    return Wait-Step (Start-Step $Exe $ArgList $Log $WorkDir)
}

# Ninja output -> "<n> steps" (last [i/n] progress line), "no-op", or rc + last line on failure (G1, G12).
function Get-BuildCounts($Step) {
    if ($Step.TimedOut) { return "timeout after $TimeoutMin min" }
    if ($Step.Rc -ne 0) { return "rc=$($Step.Rc) $(Get-LastLine $Step.Text)" }
    $steps = [regex]::Matches($Step.Text, '\[(\d+)/(\d+)\]')
    if ($steps.Count) { return "$($steps[$steps.Count - 1].Groups[2].Value) steps" }
    if ($Step.Text -match 'no work to do') { return 'no-op' }
    return ''
}

# Why WSL cannot run a Linux gate ('' = it can): no wsl.exe, or no default distro that starts (G12 skips on this).
function Get-WslMissing {
    $wsl = Get-Command 'wsl' -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if (!$wsl) { return 'wsl.exe not on PATH' }
    $probe = Invoke-Step $wsl.Source @('-e', 'true') (Join-Path $LogDir 'wsl-probe.log') $Worktree
    if ($probe.Rc -ne 0) { return "wsl -e true rc=$($probe.Rc) (no default distro?)" }
    return ''
}

# ctest summary -> counts string; failing test names (max 5) on failure.
function Get-CtestCounts($Step) {
    $text = $Step.Text
    if ($Step.TimedOut) { return "timeout after $TimeoutMin min" }
    if ($text -match '(\d+)% tests passed, (\d+) tests? failed out of (\d+)') {
        $failed = [int]$Matches[2]; $total = [int]$Matches[3]
        if ($failed -eq 0) { return "$total/$total tests" }
        # Names only from the "FAILED" list: the "did not run" list above it (skipped / disabled) has the same shape.
        $failedList = if ($text -match '(?s)The following tests FAILED:(.*)$') { $Matches[1] } else { '' }
        $failedNames = @([regex]::Matches($failedList, '(?m)^\s*\d+\s+-\s+(\S+)\s+\(') | ForEach-Object { $_.Groups[1].Value })
        $shown = ($failedNames | Select-Object -First 5) -join ', '
        if ($failedNames.Count -gt 5) { $shown += " (+$($failedNames.Count - 5) more)" }
        return "$($total - $failed)/$total passed, failed: $shown"
    }
    return "rc=$($Step.Rc) $(Get-LastLine $text)"
}

function Get-WslPath([string]$WindowsPath) {
    $full = [IO.Path]::GetFullPath($WindowsPath)
    return '/mnt/' + $full.Substring(0, 1).ToLowerInvariant() + ($full.Substring(2) -replace '\\', '/')
}

# One mirror per worktree: leaf name + 8 hex of the lower-cased path's SHA-256, so two worktrees with the same leaf
# (or a self-test stub) never share a mirror, and so never delete each other's files (D130).
function Get-MirrorLabel {
    $leaf = (Split-Path -Leaf $Worktree) -replace '[^A-Za-z0-9._-]', '-'
    $hash = [Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($Worktree.ToLowerInvariant()))
    return "$leaf-" + [Convert]::ToHexString($hash).Substring(0, 8).ToLowerInvariant()
}

# `git ls-files <args>` of the worktree, raw bytes into $Path (D90): the mirror's file list (-z -c -o --exclude-standard)
# and its index modes (-s -z, T1.3). Returns '' or why it failed.
function Write-GitList([string]$Path, [string[]]$ListArgs) {
    $start = [Diagnostics.ProcessStartInfo]::new((Get-ToolPath 'git'))
    foreach ($argument in (@('-C', $Worktree, 'ls-files') + $ListArgs)) { $start.ArgumentList.Add($argument) }
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $process = [Diagnostics.Process]::Start($start)
    $errTask = $process.StandardError.ReadToEndAsync()
    $file = [IO.File]::Create($Path)
    try { $process.StandardOutput.BaseStream.CopyTo($file) } finally { $file.Dispose() }
    $process.WaitForExit()
    if ($process.ExitCode -ne 0) { return "git ls-files rc=$($process.ExitCode) $(Get-LastLine $errTask.Result)" }
    return ''
}

# Mirrors the worktree to WSL ext4 (scripts/wsl_mirror.py next to this runner) once per run, before G4 / G10.
# Returns @{ Ok; Dst; Why; Log }. Output in $LogDir\mirror.log; the file list in $LogDir\mirror-files.nul, the index
# modes (exec bit: drvfs shows every file executable) in $LogDir\mirror-modes.nul.
function Invoke-Mirror {
    $log = Join-Path $LogDir 'mirror.log'
    if (Test-Path -LiteralPath $log) { Remove-Item -LiteralPath $log -Force }
    $list = Join-Path $LogDir 'mirror-files.nul'
    $modes = Join-Path $LogDir 'mirror-modes.nul'
    $why = Write-GitList $list @('-z', '-c', '-o', '--exclude-standard')
    if (!$why) { $why = Write-GitList $modes @('-s', '-z') }
    if ($why) { return @{ Ok = $false; Why = "mirror: $why"; Log = $log } }
    # The mirror has no .git: history checks (scripts/check_zed_grammar_pin.py) read this git dir via /mnt/c.
    $gitDir = @(& (Get-ToolPath 'git') -C $Worktree rev-parse --path-format=absolute --git-dir 2>$null) | Select-Object -First 1
    if ($LASTEXITCODE -ne 0 -or !$gitDir) { return @{ Ok = $false; Why = 'mirror: cannot find the git dir'; Log = $log } }
    $saved = $script:stepEnvironment
    $script:stepEnvironment = [ordered]@{}   # the mirror is not a gate: no -GateEnv
    try {
        $arguments = @('-e', 'python3', '-I', (Get-WslPath (Join-Path $PSScriptRoot 'wsl_mirror.py')), '--src', (Get-WslPath $Worktree),
            '--list', (Get-WslPath $list), '--modes', (Get-WslPath $modes), '--git-dir', (Get-WslPath "$gitDir".Trim()), '--dst', "~/tmp/crux-gates/$(Get-MirrorLabel)/src")
        $step = Invoke-Step (Get-ToolPath 'wsl') $arguments $log $Worktree
    }
    finally { $script:stepEnvironment = $saved }
    $dst = @($step.Out -split "`r?`n" | ForEach-Object { $_.Trim() } | Where-Object { $_ }) | Select-Object -Last 1
    if ($step.Rc -ne 0 -or $dst -notmatch '^/.*/tmp/crux-gates/[A-Za-z0-9._-]+/src$') {
        $reason = if ($step.TimedOut) { "timeout after $TimeoutMin min" } else { "rc=$($step.Rc) $(Get-LastLine $step.Text)" }
        return @{ Ok = $false; Why = "mirror $reason"; Log = $log }
    }
    return @{ Ok = $true; Dst = $dst; Log = $log; Seconds = $step.Seconds }
}

# G3 / G4 / G10 (the heavy suites): G3 and G4 start together after the exit-gate block unless -Serial (D89), waited
# for in the fixed order; G10 runs alone after them (D132: TSan wall-time-bound tests fail beside two heavy suites).
# Start returns @{ Handle } or, when it cannot start, @{ Result = @{ Ok; Counts } }.
$heavyGates = @('G12', 'G3', 'G4', 'G10')
$concurrentGates = @('G12', 'G3', 'G4')
function Start-HeavyGate([string]$Gate, [string]$log) {
    if ($Gate -eq 'G3') {
        $lock = Enter-HeavyGateLock -Gate 'G3' -Label $Worktree -Slots $HeavySlots -WaitMin $HeavyWaitMin
        [IO.File]::AppendAllText($log, "heavy-gate slot: $(if ($lock.Contended) { 'none (CONTENDED)' } else { $lock.Slot }) after $([int]$lock.Waited)s; ctest -j $ctestJobs`n",[Text.UTF8Encoding]::new($false))
        try { $handle = Start-Step (Get-ToolPath 'ctest') @('--test-dir', $BuildDir, '-LE', 'debugger-ext|perf-target', '-j', $ctestJobs, '--output-on-failure') $log $Worktree }
        catch { Exit-HeavyGateLock $lock; throw }
        return @{ Gate = $Gate; Handle = $handle; Lock = $lock }
    }
    if ($Gate -eq 'G12') {
        $missing = Get-WslMissing
        if ($missing) {
            [IO.File]::AppendAllText($log, "skip: $missing`n", [Text.UTF8Encoding]::new($false))
            return @{ Result = @{ Ok = $true; Skip = $true; Counts = "no WSL: $missing"; Seconds = 0 } }
        }
    }
    if (!$script:mirror) { $script:mirror = Invoke-Mirror }
    $mirror = $script:mirror
    if (!$mirror.Ok) {
        [IO.File]::AppendAllText($log, "$($mirror.Why) (log=$($mirror.Log))`n", [Text.UTF8Encoding]::new($false))
        return @{ Result = @{ Ok = $false; Counts = $mirror.Why; Seconds = 0 } }
    }
    [IO.File]::AppendAllText($log, "mirror: $($mirror.Dst) ($([int][Math]::Round($mirror.Seconds))s, log=$($mirror.Log))`n", [Text.UTF8Encoding]::new($false))
    $arguments = @('-e', 'bash', "$($mirror.Dst)/scripts/build-linux.sh")
    if ($Gate -eq 'G10') { $arguments += '--tsan' }
    if ($Gate -eq 'G12') { $arguments += @('--skip-tests', 'Release') }
    return @{ Gate = $Gate; Handle = (Start-Step (Get-ToolPath 'wsl') $arguments $log $Worktree) }
}
function Complete-HeavyGate($Started) {
    if ($Started.Result) { return $Started.Result }
    try { $step = Wait-Step $Started.Handle } finally { Exit-HeavyGateLock $Started.Lock }
    $counts = if ($Started.Gate -eq 'G12') { Get-BuildCounts $step } else { Get-CtestCounts $step }
    return @{ Ok = ($step.Rc -eq 0); Counts = "$counts$(Get-HeavyGateNote $Started.Lock)"; Seconds = $step.Seconds }
}
$script:mirror = $null

# Each gate: returns @{ Ok; Counts } and appends its output to $log.
function Invoke-Gate([string]$Gate, [string]$log) {
    $ctest = { Get-ToolPath 'ctest' }
    switch ($Gate) {
        'G1' {
            $arguments = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $scripts 'build.ps1'), '-SkipTests')
            if ($BuildDir -ne [IO.Path]::GetFullPath($defaultBuild)) { $arguments += @('-BuildDirectory', $BuildDir) }
            $step = Invoke-Step (Get-ToolPath 'powershell') $arguments $log $Worktree
            return @{ Ok = ($step.Rc -eq 0); Counts = (Get-BuildCounts $step) }
        }
        'G8' {
            $arguments = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $scripts 'check-cpp.ps1'), '-RequireCommitted', '-BuildDirectory', $BuildDir)
            if ($TidySince) { $arguments += @('-ChangedSince', $TidySince) }
            # Full tidy = a heavy gate (D-T2.5); step mode (-TidySince) checks a few files and takes no slot.
            $lock = if (!$TidySince) { Enter-HeavyGateLock -Gate 'G8' -Label $Worktree -Slots $HeavySlots -WaitMin $HeavyWaitMin } else { $null }
            try { $step = Invoke-Step (Get-ToolPath 'powershell') $arguments $log $Worktree } finally { Exit-HeavyGateLock $lock }
            $note = Get-HeavyGateNote $lock
            if ($step.Rc -eq 0) { return @{ Ok = $true; Counts = "$([regex]::Matches($step.Text, '(?m)^Checking ').Count) files$note" } }
            $why = if ($step.TimedOut) { "timeout after $TimeoutMin min" } else { "rc=$($step.Rc) $(Get-LastLine $step.Text)" }
            return @{ Ok = $false; Counts = "$why$note" }
        }
        'G2' {
            # C batch 13: the fast tier must leave the tree clean (a harness once left `doc_check_findings/` there).
            $untracked = { @(git -C $Worktree ls-files --others --exclude-standard 2>$null) }
            $before = & $untracked
            $step = Invoke-Step (& $ctest) @('--test-dir', $BuildDir, '-C', 'Fast', '-L', 'fast', '-j', $ctestJobs, '--no-tests=error', '--output-on-failure') $log $Worktree
            $left = @(& $untracked | Where-Object { $before -notcontains $_ })
            $counts = Get-CtestCounts $step
            if ($left.Count) {
                [IO.File]::AppendAllText($log, "left untracked in ${Worktree}:`n$($left -join "`n")`n", [Text.UTF8Encoding]::new($false))
                return @{ Ok = $false; Counts = "$counts; left $($left.Count) untracked (first: $($left[0]))" }
            }
            return @{ Ok = ($step.Rc -eq 0); Counts = $counts }
        }
        'G7' {
            $step = Invoke-Step (& $ctest) @('--test-dir', $BuildDir, '-C', 'Fast', '-L', '^perf-gate$', '--no-tests=error', '--output-on-failure') $log $Worktree
            return @{ Ok = ($step.Rc -eq 0); Counts = (Get-CtestCounts $step) }
        }
        'G11' {
            # D292: the external-debugger cases (gdb / cdb, label debugger-ext); a missing debugger fails, never skips.
            $step = Invoke-Step (& $ctest) @('--test-dir', $BuildDir, '-L', 'debugger-ext', '--no-tests=error', '--output-on-failure') $log $Worktree
            return @{ Ok = ($step.Rc -eq 0); Counts = (Get-CtestCounts $step) }
        }
        'G6' {
            $step = Invoke-Step (Get-PythonPath) @((Join-Path $scripts 'check_lowering_escapes.py')) $log $Worktree
            if ($step.Rc -eq 0) { return @{ Ok = $true; Counts = (Get-LastLine $step.Text) } }
            return @{ Ok = $false; Counts = "rc=$($step.Rc) $(Get-LastLine $step.Text)" }
        }
        'G5' {
            if (!$SnapshotRef) { return @{ Ok = $false; Counts = 'needs -SnapshotRef <dir>' } }
            $reference = [IO.Path]::GetFullPath($SnapshotRef)
            $corpus = Join-Path (Split-Path -Parent $reference) 'corpus'
            if (!(Test-Path -LiteralPath (Join-Path $reference 'index.json'))) { return @{ Ok = $false; Counts = "no snapshot at $reference" } }
            if (!(Test-Path -LiteralPath $corpus)) { return @{ Ok = $false; Counts = "no corpus at $corpus (freeze it first)" } }
            $compiler = Join-Path $BuildDir 'cruxc.exe'
            if (!(Test-Path -LiteralPath $compiler)) { return @{ Ok = $false; Counts = "no $compiler (run G1)" } }
            $out = Join-Path $LogDir 'snap'
            if (Test-Path -LiteralPath $out) { Remove-Item -LiteralPath $out -Recurse -Force }   # snapshot refuses an existing dir; ours, under LogDir
            $python = Get-PythonPath
            $tool = Join-Path $scripts 'ir_snapshot.py'
            $take = Invoke-Step $python @($tool, 'snapshot', $compiler, $corpus, $out) $log $Worktree
            if ($take.Rc -ne 0) { return @{ Ok = $false; Counts = "snapshot rc=$($take.Rc) $(Get-LastLine $take.Text)" } }
            $diff = Invoke-Step $python @($tool, 'diff', $reference, $out) $log $Worktree
            $counts = if ($diff.Text -match '(\d+) IR files: (\d+) byte-identical, (\d+) differ raw') { "$($Matches[1]) files, $($Matches[2]) identical, $($Matches[3]) differ" } else { Get-LastLine $diff.Text }
            if ($diff.Rc -ne 0) { $counts = "diff rc=$($diff.Rc) $counts" }
            return @{ Ok = ($diff.Rc -eq 0); Counts = $counts }
        }
    }
}

# Host CPU busy % over ~3 s -> timeout scale 1 (<= 25 % busy) .. 4 (>= 90 %), as a string for the env.
function Get-TimeoutScale {
    $busy = $null
    try { $busy = (Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 3 -ErrorAction Stop).CounterSamples.CookedValue | Measure-Object -Average | ForEach-Object Average }
    catch { try { $busy = (Get-CimInstance Win32_Processor -ErrorAction Stop | Measure-Object LoadPercentage -Average).Average } catch {} }
    return ConvertTo-TimeoutScale $busy
}
# Busy % (or $null = no reading) -> scale string; same formula as tests/host_timing.py scale_for_busy
# (both pinned by tests/test_gates_timeout_scale.ps1). Capped at 4 so a true hang still fails in bound.
function ConvertTo-TimeoutScale($busy) {
    if ($null -eq $busy) { return '1' }
    # [double] literals: Min(1, x) / Max(0, x) bind the int overloads and round x to 0 or 1 (old bug).
    $scale = 1.0 + 3.0 * [Math]::Min([double]1, [Math]::Max([double]0, ([double]$busy - 25.0) / 65.0))
    return ([Math]::Round($scale, 1)).ToString([Globalization.CultureInfo]::InvariantCulture)
}

# Fresh log + this gate's -GateEnv in $script:stepEnvironment (read by Start-Step). Returns the log path.
function Initialize-GateLog([string]$Gate) {
    $log = Join-Path $LogDir "$Gate-$($names[$Gate]).log"
    if (Test-Path -LiteralPath $log) { Remove-Item -LiteralPath $log -Force }
    $script:stepEnvironment = [ordered]@{}
    foreach ($scope in @('*', $Gate)) {
        if ($gateEnvironment.ContainsKey($scope)) { foreach ($name in $gateEnvironment[$scope].Keys) { $script:stepEnvironment[$name] = $gateEnvironment[$scope][$name] } }
    }
    # ctest gates on a shared host: hang guards in the test harnesses scale with the CPU load sampled
    # now (tests/host_timing.py); -GateEnv or the caller's environment wins (gate-speed-t1.md ### G2 load flake).
    if ($Gate -in @('G2', 'G3') -and !$script:stepEnvironment.Contains('CRUX_TEST_TIMEOUT_SCALE') -and !$env:CRUX_TEST_TIMEOUT_SCALE) {
        $scale = Get-TimeoutScale
        # G3 lasts ~1 h and the load sampled at its start says little about the rest (2026-11-25: three
        # ir-sink-equivalence compile-time-limit kills while lanes built, each passing alone): floor 2, cap stays 4.
        if ($Gate -eq 'G3' -and [double]::Parse($scale, [Globalization.CultureInfo]::InvariantCulture) -lt 2) { $scale = '2' }
        $script:stepEnvironment['CRUX_TEST_TIMEOUT_SCALE'] = $scale
    }
    if ($script:stepEnvironment.Count) {
        $shown = ($script:stepEnvironment.Keys | ForEach-Object { "$_=$($script:stepEnvironment[$_])" }) -join ' '
        [IO.File]::AppendAllText($log, "env: $shown`n", [Text.UTF8Encoding]::new($false))
    }
    return $log
}
function Get-ErrorResult($ErrorRecord, [string]$log) {
    [IO.File]::AppendAllText($log, "error: $($ErrorRecord.Exception.Message)`n", [Text.UTF8Encoding]::new($false))
    return @{ Ok = $false; Counts = "error: $($ErrorRecord.Exception.Message)"; Seconds = 0 }
}

if ($MirrorOnly) {
    $mirror = Invoke-Mirror
    if (!$mirror.Ok) { [Console]::Error.WriteLine("gates: $($mirror.Why) (log=$($mirror.Log))"); exit 1 }
    Write-Output $mirror.Dst
    exit 0
}

$failed = @()
$skipped = @()
$started = @{}   # heavy gate -> Start-HeavyGate result (concurrent mode)
try {
    foreach ($gate in $selected) {
        $label = "$gate $($names[$gate])"
        if ($failed -contains 'G1') {
            $skipped += $gate
            Write-Output "${label}: SKIP (G1 failed) (0s) log=-"
            continue
        }
        $isHeavy = $heavyGates -contains $gate
        if ($concurrentGates -contains $gate -and !$Serial -and !$started.Count) {
            # First of G3 / G4 reached: mirror once, then start both (if requested) together. G10 is not in the group.
            # G3 last: it may wait for a heavy-gate slot (D-T2.5), which must not hold back G12 / G4.
            $group = @($selected | Where-Object { $concurrentGates -contains $_ -and $_ -ne 'G3' }) + @($selected | Where-Object { $_ -eq 'G3' })
            if ($group -contains 'G4') { $script:mirror = Invoke-Mirror }
            foreach ($member in $group) {
                $memberLog = Initialize-GateLog $member
                try { $started[$member] = Start-HeavyGate $member $memberLog }
                catch { $started[$member] = @{ Result = (Get-ErrorResult $_ $memberLog) } }
            }
        }
        $log = Join-Path $LogDir "$gate-$($names[$gate]).log"
        $watch = [Diagnostics.Stopwatch]::StartNew()
        if ($started.ContainsKey($gate)) {
            try { $result = Complete-HeavyGate $started[$gate] } catch { $result = Get-ErrorResult $_ $log }
        }
        else {
            $log = Initialize-GateLog $gate
            try { $result = if ($isHeavy) { Complete-HeavyGate (Start-HeavyGate $gate $log) } else { Invoke-Gate $gate $log } }
            catch { $result = Get-ErrorResult $_ $log }
        }
        # Heavy gates report their own process wall time (they may have finished while another gate was waited on).
        $elapsed = if ($isHeavy -and $result.Seconds) { $result.Seconds } else { $watch.Elapsed.TotalSeconds }
        $seconds = [int][Math]::Round($elapsed)
        $verdict = if ($result.Skip) { 'SKIP' } elseif ($result.Ok) { 'PASS' } else { 'FAIL' }
        if (!$result.Ok) { $failed += $gate }
        Write-Output ("${label}: $verdict $($result.Counts) (${seconds}s) log=$log").Replace('  ', ' ')
    }
}
finally {
    # Interrupted (Ctrl+C) or an error: stop the steps this run started, nothing else.
    foreach ($handle in @($script:running)) { if (!$handle.Process.HasExited) { Stop-Step $handle } }
}
if ($failed) {
    $tail = if ($skipped) { " (skipped $($skipped -join ','))" } else { '' }
    Write-Output "FAIL: $($failed -join ',')$tail"
    exit 1
}
Write-Output 'ALL PASS'
exit 0
