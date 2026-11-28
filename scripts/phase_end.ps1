<#
Phase-end runner (dev tooling, never ships; docs/architecture/gate-speed-t1.md `### 4`). Runs the whole P1c phase-end set
and prints one line per part with its wall time, then the total and a verdict.

  pwsh -NoProfile -File scripts/phase_end.ps1 -Baseline <version> [-Plan] [-Label <name>] [-Worktree <path>]
                                               [-LogDir <dir>] [-OutDir <dir>] [-TimeoutMin <n>] [-Only A2,T1,...]

-Only: run just those stages (first word of the stage name below); the verdict line then says "[only ...]" (never a
phase-end verdict). Use: the timed stages alone (-Only B0,T1,T2,T3: B0 re-syncs the mirror; a stage with a Linux part
exits 2 without B0), or one stage again.
-Baseline: the reference crux release of the G9 cache (benchmarks/performance/baselines.json, e.g. 0.3.13).
-Plan: print the stages and the exact command of every part, run nothing, create nothing.

Stages (D89: at most 3 heavy suites at once; D132: G10 alone; D96: fuzz by run count; D88: 1M at O0 only):
  A1 build            G1 Win Debug build
  A2 G3 + G4          Win Debug ctest | Linux Debug build + ctest (ext4 mirror), concurrent
  A3 G10              Linux TSan build + ctest, alone (wall-time-bound tests)
  B0 build + mirror   Win Release build | worktree -> WSL ext4 mirror, concurrent
  B1 libFuzzer build  build-linux.sh --fuzz in the mirror, alone (its parallel build must not overlap the suites of B)
  B  Release + fuzz   Win Release ctest | Linux Release build + ctest | incremental fuzz 500, concurrent
  B2 libFuzzer        -runs=N in total over one worker per core, alone (D196)
  T1 perf-gate-timed  Win, then Linux: exact CPU time, paired A/A + seeded 10% slowdown; Win no lease (D194), Linux
                      under the host lease (D198: its CPU verdict is not stable under load)
  T2 G9 CPU rows      Win, then Linux: noop,one-body,public at 10k,100k,1M, crux vs the live -Baseline binary + c + cpp,
                      --clock cpu --max-cpu-ratio 1.10; Win no lease (D195), Linux --wait-idle 25 --lease (D198)
  T3 G9 wall rows     Win, then Linux: every budget scenario (noop,link-only,one-body,public,cold; D198), --wait-idle 25
                      --lease, cache + near-budget rerun + budgets (D93-D95)
  T4 perf-target      Win, then Linux Release: ctest -L perf-target (known-red perf goals such as frontend-scaling,
                      out of G3 / G4 because their CPU ratio is not a correctness verdict; T2 D-T2.6). Report only:
                      a red target prints FAIL and a "perf targets red" line but is not in the PHASE END verdict.
A failed build skips everything after it; a failed correctness part skips the timed stages (T1-T4) - timings of a
broken tree are not a verdict. Logs: <LogDir>\<part>.log (+ .err.log), gates.ps1's own logs in <LogDir>\gates-<part>\,
summary in <LogDir>\summary.txt (default C:\repos\tmp\phase-<label>). G9 result JSONs go to <OutDir>
(default <worktree>\benchmarks\performance\<date>\{windows,linux}-builds-<label>[-cpu].json). Exit 0 only if every part passed.
The exit gate (check-cpp, fast ctest, perf-gate) is not part of this runner: run scripts/gates.ps1 for it.
#>
param(
    [Parameter(Mandatory)][string]$Baseline,
    [switch]$Plan,
    [string]$Label,
    [string]$Worktree,
    [string]$LogDir,
    [string]$OutDir,
    [int]$TimeoutMin = 300,
    [string[]]$Only = @()
)
$ErrorActionPreference = 'Stop'
if ($PSVersionTable.PSVersion.Major -lt 7) {
    [Console]::Error.WriteLine("phase_end: needs PowerShell 7+ (pwsh), this is $($PSVersionTable.PSEdition) $($PSVersionTable.PSVersion); run: pwsh -NoProfile -File scripts/phase_end.ps1 ...")
    exit 2
}
if ($Baseline -notmatch '^[0-9]+\.[0-9]+\.[0-9]+$') { [Console]::Error.WriteLine("phase_end: -Baseline must be a version like 0.3.13, got '$Baseline'"); exit 2 }

# Fixed by the plan, not parameters: a phase end that quietly runs less would be a weaker verdict.
$FuzzRuns = 28200000        # D96: the P1c libFuzzer count (10 min then), by count so load cannot cut it
$FuzzSequences = 500        # D96: the P1c differential fuzz size
$G9WallScenarios = 'noop,link-only,one-body,public,cold'   # D198: every budget row is a wall claim: all five, leased
$G9CpuScenarios = 'noop,one-body,public'     # D195: CPU-time verdict (Win: no lease; Linux: leased, D198)
$G9MaxCpuRatio = '1.10'                      # D195: vs the previous release (legit growth allowed; noise 0.05, D194)
$WinLease = 'C:\repos\tmp\host-lease.json'
$WslLease = '/mnt/c/repos/tmp/host-lease.json'

if (!$Worktree) { $Worktree = Split-Path -Parent $PSScriptRoot }
$Worktree = [IO.Path]::GetFullPath($Worktree).TrimEnd('\', '/')
if (!$Label) {
    $Label = (& git -C $Worktree rev-parse --abbrev-ref HEAD 2>$null)
    if ($LASTEXITCODE -ne 0 -or !$Label -or $Label -eq 'HEAD') { $Label = Split-Path -Leaf $Worktree }
}
$Label = ($Label -replace '[^A-Za-z0-9._-]', '-')
if (!$LogDir) { $LogDir = "C:\repos\tmp\phase-$Label" }
$LogDir = [IO.Path]::GetFullPath($LogDir)
if (!$OutDir) { $OutDir = Join-Path $Worktree ('benchmarks\performance\' + (Get-Date -Format 'yyyy-MM-dd')) }
$OutDir = [IO.Path]::GetFullPath($OutDir)
$scripts = Join-Path $Worktree 'scripts'
$buildRelease = Join-Path $Worktree 'build-release'

function Get-WslPath([string]$WindowsPath) {
    $full = [IO.Path]::GetFullPath($WindowsPath)
    return '/mnt/' + $full.Substring(0, 1).ToLowerInvariant() + ($full.Substring(2) -replace '\\', '/')
}

# A part = one process. Exe is a symbol (pwsh | python | wsl | ctest), resolved when it starts. Tokens in ArgList,
# expanded when the part starts: {MIRROR} (the WSL ext4 mirror, set by the mirror part), {HOME} (the WSL home),
# {GITDIR} (the main repo's git dir as a WSL path), {TOOLCHAIN} (clang / SDK flags of the Win Release build).
function New-Part([string]$Name, [string]$Exe, [string[]]$ArgList, [hashtable]$Env = @{}, [string]$Capture = '') {
    return @{ Name = $Name; Exe = $Exe; ArgList = $ArgList; Env = $Env; Capture = $Capture }
}
function Get-GatesPart([string]$Name, [string[]]$GateArgs) {
    $arguments = @('-NoProfile', '-File', (Join-Path $scripts 'gates.ps1'), '-Worktree', $Worktree, '-LogDir', (Join-Path $LogDir "gates-$Name")) + $GateArgs
    return New-Part $Name 'pwsh' $arguments
}

# G9 wall rows (T3), both hosts: every scenario with a budget (D198: the budgets and the sign-off claim are wall claims;
# cold + link-only are wall by nature, D195). D88 1M O0 only = no --opts-1m; D93 cache + near-budget rerun + budgets;
# D94 tools; D95 / D99 load; lease.
function Get-G9Args([string]$OutJson, [string]$Work, [string]$LeaseFile) {
    return @('--baseline-cache', '--baseline-version', $Baseline, '--budgets', '--sizes', '10k,100k,1M', '--scenarios', $G9WallScenarios,
        '--tools', 'crux,c,cpp', '--wait-idle', '25', '--max-wait', '600', '--timeout', '1800', '--lease', $LeaseFile, '--label', "phase-$Label",
        '--work', $Work, '--out', $OutJson, '--check')
}
# G9 CPU rows (T2), both hosts (D194 / D195): the incremental scenarios, crux paired with the live -Baseline binary in the
# same window (built once from the index commit), ratio verdict; C / C++ twins measured alongside. Windows: no lease, no
# idle wait. Linux ($LeaseFile): lease + --wait-idle 25 (D198: the Linux CPU verdict is not stable under load, T1.6 `### 6`).
function Get-G9CpuArgs([string]$OutJson, [string]$Work, [string]$LeaseFile = '') {
    $leaseArgs = if ($LeaseFile) { @('--wait-idle', '25', '--max-wait', '600', '--lease', $LeaseFile) } else { @() }
    return $leaseArgs + @('--clock', 'cpu', '--baseline-version', $Baseline, '--sizes', '10k,100k,1M', '--scenarios', $G9CpuScenarios,
        '--tools', 'crux,c,cpp', '--samples', '9', '--samples-1m', '5', '--max-cpu-ratio', "$G9MaxCpuRatio", '--timeout', '1800',
        '--label', "phase-$Label-cpu", '--work', $Work, '--out', $OutJson, '--check')
}

$winG9Out = Join-Path $OutDir "windows-builds-$Label.json"
$linuxG9Out = Join-Path $OutDir "linux-builds-$Label.json"
$winG9CpuOut = Join-Path $OutDir "windows-builds-$Label-cpu.json"
$linuxG9CpuOut = Join-Path $OutDir "linux-builds-$Label-cpu.json"
$stages = @(
    @{ Name = 'A1 build (Win Debug)'; Mode = 'serial'; Kind = 'build'; Parts = @(
        (Get-GatesPart 'a1-g1' @('-Gates', 'G1')))
    },
    @{ Name = 'A2 G3 + G4 (Debug)'; Mode = 'concurrent'; Kind = 'correctness'; Parts = @(
        (Get-GatesPart 'a2-g3' @('-Gates', 'G3')),
        (Get-GatesPart 'a2-g4' @('-Gates', 'G4')))
    },
    @{ Name = 'A3 G10 (TSan, alone)'; Mode = 'serial'; Kind = 'correctness'; Parts = @(
        (Get-GatesPart 'a3-g10' @('-Gates', 'G10')))
    },
    @{ Name = 'B0 Win Release build + mirror'; Mode = 'concurrent'; Kind = 'build'; Parts = @(
        (New-Part 'b0-build-release' 'pwsh' @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $scripts 'build.ps1'), '-Configuration', 'Release', '-SkipTests')),
        (New-Part 'b0-mirror' 'pwsh' @('-NoProfile', '-File', (Join-Path $scripts 'gates.ps1'), '-MirrorOnly', '-Worktree', $Worktree, '-LogDir', (Join-Path $LogDir 'gates-b0-mirror')) @{} 'mirror'))
    },
    # The libFuzzer harness is built here, alone (D89): inside Group B its parallel build overlapped the Linux Release build +
    # suite and the Win Release suite (T1.4 review). b2-libfuzzer below then finds it built (a no-op ninja run).
    @{ Name = 'B1 libFuzzer build (alone)'; Mode = 'serial'; Kind = 'build'; Parts = @(
        (New-Part 'b1-libfuzzer-build' 'wsl' @('-e', 'bash', '{MIRROR}/scripts/build-linux.sh', '--fuzz')))
    },
    @{ Name = 'B Release suites + fuzz'; Mode = 'concurrent'; Kind = 'correctness'; Parts = @(
        (Get-GatesPart 'b-g3-release' @('-Gates', 'G3', '-BuildDir', $buildRelease)),
        (New-Part 'b-linux-release' 'wsl' @('-e', 'bash', '{MIRROR}/scripts/build-linux.sh', 'Release')),
        (New-Part 'b-fuzz-incremental' 'python' @('-I', (Join-Path $scripts 'incremental_fuzz.py'), '--crux', (Join-Path $buildRelease 'crux.exe'),
            '--work', (Join-Path $LogDir 'fuzz-incremental-work'), '--seed', '1', '--sequences', "$FuzzSequences", '--max-ops', '6', '--size', '10k',
            '--log', (Join-Path $LogDir 'fuzz-incremental-sequences.log'), '--regressions', (Join-Path $LogDir 'fuzz-incremental-regressions.json'))))
    },
    # D196: the same total run count, split over one libFuzzer worker per core, alone (a core-wide fuzz load inside B
    # would hit B's wall-time-bound suites). T1.5: one process took 10311 s of the 11959 s phase end.
    @{ Name = 'B2 libFuzzer (alone, workers = cores)'; Mode = 'serial'; Kind = 'correctness'; Parts = @(
        (New-Part 'b2-libfuzzer' 'wsl' @('-e', 'bash', '{MIRROR}/scripts/run-libfuzzer.sh', "$FuzzRuns")))
    },
    @{ Name = 'T1 perf-gate-timed (CPU, Linux leased)'; Mode = 'serial'; Kind = 'timed'; Parts = @(
        (New-Part 't1-perf-timed-win' 'ctest' @('--test-dir', $buildRelease, '-R', '^perf-gate-timed$', '--no-tests=error', '--output-on-failure') @{ CRUX_TIMED_TESTS = '1' }),
        (New-Part 't1-perf-timed-linux' 'wsl' @('-e', 'env', 'CRUX_TIMED_TESTS=1', "CRUX_HOST_LEASE=$WslLease", 'ctest', '--test-dir', '{MIRROR}/build-linux-release', '-R', '^perf-gate-timed$', '--no-tests=error', '--output-on-failure')))
    },
    @{ Name = 'T2 G9 build benchmark (CPU, Linux leased)'; Mode = 'serial'; Kind = 'timed'; Parts = @(
        (New-Part 't2-g9-win-cpu' 'python' (@('-I', (Join-Path $scripts 'benchmark_builds.py'), '--crux', (Join-Path $buildRelease 'crux.exe')) +
            (Get-G9CpuArgs $winG9CpuOut (Join-Path $LogDir 'g9-win-cpu-work')) + @('{TOOLCHAIN}'))),
        (New-Part 't2-g9-linux-cpu' 'wsl' (@('-e', 'env', 'CRUX_BASELINE_GITDIR={GITDIR}', 'python3', '-I', '{MIRROR}/scripts/benchmark_builds.py', '--crux', '{MIRROR}/build-linux-release/crux', '--clang', '/usr/bin/clang-23') +
            (Get-G9CpuArgs (Get-WslPath $linuxG9CpuOut) "{HOME}/tmp/phase-$Label/g9-cpu-work" $WslLease))))
    },
    @{ Name = 'T3 G9 wall rows, all budget scenarios (lease)'; Mode = 'serial'; Kind = 'timed'; Parts = @(
        (New-Part 't3-g9-win-wall' 'python' (@('-I', (Join-Path $scripts 'benchmark_builds.py'), '--crux', (Join-Path $buildRelease 'crux.exe')) +
            (Get-G9Args $winG9Out (Join-Path $LogDir 'g9-win-work') $WinLease) + @('{TOOLCHAIN}'))),
        (New-Part 't3-g9-linux-wall' 'wsl' (@('-e', 'env', 'CRUX_BASELINE_GITDIR={GITDIR}', 'python3', '-I', '{MIRROR}/scripts/benchmark_builds.py', '--crux', '{MIRROR}/build-linux-release/crux', '--clang', '/usr/bin/clang-23') +
            (Get-G9Args (Get-WslPath $linuxG9Out) "{HOME}/tmp/phase-$Label/g9-work" $WslLease))))
    },
    # T2 D-T2.6: the perf-target label (frontend-scaling: one-body CPU 100k -> 1M) runs here, Release, report only.
    @{ Name = 'T4 perf-target (Release, report only)'; Mode = 'serial'; Kind = 'target'; Parts = @(
        (New-Part 't4-perf-target-win' 'ctest' @('--test-dir', $buildRelease, '-L', 'perf-target', '--no-tests=error', '--output-on-failure')),
        (New-Part 't4-perf-target-linux' 'wsl' @('-e', 'ctest', '--test-dir', '{MIRROR}/build-linux-release', '-L', 'perf-target', '--no-tests=error', '--output-on-failure')))
    }
)

# -Only B0,T1,T2: run just those stages (the first word of a stage name) - e.g. the timed stages alone in a quiet window
# while a known-red correctness part (which skips T1 / T2 in a full run) is being fixed. The verdict line says "[only ...]":
# a partial run is never a phase-end verdict.
$onlyIds = @($Only | ForEach-Object { $_ -split '[,\s]+' } | Where-Object { $_ } | ForEach-Object { $_.ToUpperInvariant() })
if ($onlyIds) {
    $known = @($stages | ForEach-Object { $_.Name.Split(' ')[0].ToUpperInvariant() })
    foreach ($id in $onlyIds) {
        if ($known -notcontains $id) { [Console]::Error.WriteLine("phase_end: unknown stage '$id' in -Only (known: $($known -join ','))"); exit 2 }
    }
    $stages = @($stages | Where-Object { $onlyIds -contains $_.Name.Split(' ')[0].ToUpperInvariant() })
    # {MIRROR} is set only by B0's mirror part: without it such a stage would fail every Linux part mid-run.
    if ($onlyIds -notcontains 'B0') {
        $needy = @($stages | Where-Object { @($_.Parts | Where-Object { ($_.ArgList -join ' ') -match '\{MIRROR\}' }).Count } |
            ForEach-Object { $_.Name.Split(' ')[0].ToUpperInvariant() })
        if ($needy) { [Console]::Error.WriteLine("phase_end: stage $($needy -join ', ') needs B0 (mirror); add B0 to -Only"); exit 2 }
    }
}
$partialTag = if ($onlyIds) { " [only $($onlyIds -join ',')]" } else { '' }

if ($Plan) {
    Write-Output "phase_end plan: baseline $Baseline, label $Label, worktree $Worktree, logs $LogDir, results $OutDir"
    $number = 0
    foreach ($stage in $stages) {
        $number++
        Write-Output "stage $number $($stage.Name) [$($stage.Mode)] [$($stage.Kind)]"
        foreach ($part in $stage.Parts) {
            $shown = ($part.ArgList | ForEach-Object { $_ -replace '\{MIRROR\}', '<mirror>' -replace '\{HOME\}', '~' -replace '\{GITDIR\}', '<git-dir>' -replace '\{TOOLCHAIN\}', '<toolchain flags from build-release/CMakeCache.txt>' }) -join ' '
            $environment = if ($part.Env.Count) { ' env ' + (($part.Env.Keys | Sort-Object | ForEach-Object { "$_=$($part.Env[$_])" }) -join ' ') + ';' } else { '' }
            Write-Output "  part $($part.Name):$environment $($part.Exe) $shown"
        }
    }
    Write-Output "wsl parts run as: wsl -e setsid -w bash scripts/wsl-pg.sh <pidfile> <command above>; a timeout or Ctrl+C kills that Linux process group"
    Write-Output "plan: $($stages.Count) stages, $(@($stages | ForEach-Object { $_.Parts }).Count) parts, nothing run"
    exit 0
}

# ---------------------------------------------------------------------------------------------------------------
# Run.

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
function Resolve-Exe([string]$Symbol) {
    if ($Symbol -eq 'python') { return Get-PythonPath }
    return Get-ToolPath $Symbol
}

$script:tokens = @{}
# Arguments of a part with its tokens expanded ({TOOLCHAIN} may become several arguments or none).
function Expand-Arguments([string[]]$ArgList) {
    $expanded = @()
    foreach ($argument in $ArgList) {
        if ($argument -eq '{TOOLCHAIN}') { $expanded += @(Get-ToolchainArgs); continue }
        if ($argument -match '\{MIRROR\}' -and !$script:tokens.ContainsKey('MIRROR')) { throw 'no WSL mirror (the mirror part failed)' }
        if ($argument -match '\{HOME\}' -and !$script:tokens.ContainsKey('HOME')) {
            $home1 = @(& (Get-ToolPath 'wsl') -e printenv HOME) | Select-Object -First 1
            if ($LASTEXITCODE -ne 0 -or !$home1 -or "$home1".Trim() -notmatch '^/') { throw 'cannot read the WSL home directory' }
            $script:tokens['HOME'] = "$home1".Trim()
        }
        if ($argument -match '\{GITDIR\}' -and !$script:tokens.ContainsKey('GITDIR')) {
            $common = (& git -C $Worktree rev-parse --path-format=absolute --git-common-dir) | Select-Object -First 1
            if ($LASTEXITCODE -ne 0 -or !$common) { throw 'cannot find the git dir' }
            $script:tokens['GITDIR'] = Get-WslPath $common
        }
        foreach ($name in $script:tokens.Keys) { $argument = $argument.Replace("{$name}", $script:tokens[$name]) }
        $expanded += $argument
    }
    return $expanded
}
# clang + the Windows SDK paths the C / C++ twins need, as the Win Release build was configured with them
# (CMakeCache.txt of build-release; ';' lists become the harness's '|').
function Get-ToolchainArgs {
    $cache = Join-Path $buildRelease 'CMakeCache.txt'
    if (!(Test-Path -LiteralPath $cache)) { return @() }
    $values = @{}
    foreach ($line in (Get-Content -LiteralPath $cache)) {
        if ($line -match '^(CRUX_CLANG|CRUX_HOST_INCLUDE|CRUX_HOST_LIB):[A-Z]+=(.*)$') { $values[$Matches[1]] = $Matches[2] }
    }
    $found = @()
    if ($values['CRUX_CLANG']) { $found += @('--clang', $values['CRUX_CLANG']) }
    if ($values['CRUX_HOST_INCLUDE']) { $found += "--include=$($values['CRUX_HOST_INCLUDE'] -replace ';', '|')" }
    if ($values['CRUX_HOST_LIB']) { $found += "--lib=$($values['CRUX_HOST_LIB'] -replace ';', '|')" }
    return $found
}

function Get-LastLine([string]$Text) {
    $line = ($Text -split "`r?`n" | Where-Object { $_.Trim() } | Select-Object -Last 1)
    if (!$line) { return '' }
    $line = $line.Trim()
    if ($line.Length -gt 140) { $line = $line.Substring(0, 140) + '...' }
    return $line
}
function Read-Tail([string]$Path) {
    if (!(Test-Path -LiteralPath $Path)) { return '' }
    $lines = @(Get-Content -LiteralPath $Path -Tail 40 -ErrorAction SilentlyContinue)
    return ($lines -join "`n")
}

$running = [Collections.Generic.List[object]]::new()

# Starts a part: its own process (stdin closed), stdout / stderr streamed to <LogDir>\<name>.log / .err.log while it runs.
function Start-Part($Part) {
    $exe = Resolve-Exe $Part.Exe
    $arguments = Expand-Arguments $Part.ArgList
    $log = Join-Path $LogDir "$($Part.Name).log"
    $errLog = Join-Path $LogDir "$($Part.Name).err.log"
    # A wsl part runs under setsid + scripts/wsl-pg.sh, which records the part's Linux process group id in <name>.pgid
    # (a timeout kills the group by that id; killing wsl.exe alone leaves the Linux processes running).
    $pidFile = $null
    if ($Part.Exe -eq 'wsl' -and $arguments.Count -gt 1 -and $arguments[0] -eq '-e') {
        $pidFile = Join-Path $LogDir "$($Part.Name).pgid"
        if (Test-Path -LiteralPath $pidFile) { Remove-Item -LiteralPath $pidFile -Force }
        $arguments = @('-e', 'setsid', '-w', 'bash', ((Get-WslPath $PSScriptRoot) + '/wsl-pg.sh'), (Get-WslPath $pidFile)) + @($arguments | Select-Object -Skip 1)
    }
    if ($Part.Exe -eq 'pwsh') {
        # Id files of an earlier run (LogDir is reused): never let a stale pgid be signalled by this run's Stop-Part.
        $ownFile = Join-Path $LogDir "$($Part.Name).pgid"
        if (Test-Path -LiteralPath $ownFile) { Remove-Item -LiteralPath $ownFile -Force -ErrorAction SilentlyContinue }
        $gatesDir = Join-Path $LogDir "gates-$($Part.Name)"
        if (Test-Path -LiteralPath $gatesDir) {
            Get-ChildItem -LiteralPath $gatesDir -Filter '*.pgid' -File -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
        }
    }
    $start = [Diagnostics.ProcessStartInfo]::new($exe)
    foreach ($argument in $arguments) { $start.ArgumentList.Add($argument) }
    $start.WorkingDirectory = $Worktree
    foreach ($name in $Part.Env.Keys) { $start.Environment[$name] = $Part.Env[$name] }
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardInput = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $process = [Diagnostics.Process]::Start($start)
    $process.StandardInput.Close()
    $out = [IO.FileStream]::new($log, 'Create', 'Write', 'Read', 1)
    $err = [IO.FileStream]::new($errLog, 'Create', 'Write', 'Read', 1)
    $handle = [pscustomobject]@{
        Part = $Part; Process = $process; Log = $log; Out = $out; Err = $err; TimedOut = $false; PidFile = $pidFile
        OutTask = $process.StandardOutput.BaseStream.CopyToAsync($out); ErrTask = $process.StandardError.BaseStream.CopyToAsync($err)
        Deadline = [DateTime]::UtcNow.AddMinutes($TimeoutMin); Watch = [Diagnostics.Stopwatch]::StartNew()
    }
    $running.Add($handle)
    return $handle
}
# Kills the Linux process group of a wsl part, by the id wsl-pg.sh recorded for it (nothing else: no name matching).
function Stop-LinuxGroupFile([string]$PidFile) {
    if (!$PidFile -or !(Test-Path -LiteralPath $PidFile)) { return }
    $text = "$(@(Get-Content -LiteralPath $PidFile -ErrorAction SilentlyContinue) | Select-Object -First 1)".Trim()
    # The id file goes once read: a stale id left in the reused LogDir could name a recycled Linux group on a later run.
    Remove-Item -LiteralPath $PidFile -Force -ErrorAction SilentlyContinue
    if ($text -notmatch '^[0-9]{2,9}$') { return }   # a pgid of 0 / 1 or garbage: never signal it
    try { & (Get-ToolPath 'wsl') -e bash -c "kill -TERM -- -$text 2>/dev/null; for i in `$(seq 30); do kill -0 -- -$text 2>/dev/null || exit 0; sleep 0.1; done; kill -KILL -- -$text 2>/dev/null; true" | Out-Null } catch { }
}
# Stops one running part: its Linux process group first (wsl parts), then the Windows process tree. Only things started here.
# A gates.ps1 part (a2-g4, a3-g10) starts wsl itself under the same wrapper and records <step log>.pgid in its own
# -LogDir (gates-<name>); it kills them on its own timeout / Ctrl+C, but killing the pwsh tree here skips its finally,
# so the ids it left (it deletes each when the step ends) are killed here too.
function Stop-Part($Handle) {
    Stop-LinuxGroupFile $Handle.PidFile
    if ($Handle.Part.Exe -eq 'pwsh') {
        $gatesDir = Join-Path $LogDir "gates-$($Handle.Part.Name)"
        if (Test-Path -LiteralPath $gatesDir) {
            foreach ($file in @(Get-ChildItem -LiteralPath $gatesDir -Filter '*.pgid' -File -ErrorAction SilentlyContinue)) { Stop-LinuxGroupFile $file.FullName }
        }
    }
    try { $Handle.Process.Kill($true) } catch { }
}
# Kills every running part past its deadline.
function Stop-ExpiredParts {
    foreach ($handle in @($running)) {
        if (!$handle.TimedOut -and !$handle.Process.HasExited -and [DateTime]::UtcNow -ge $handle.Deadline) {
            $handle.TimedOut = $true
            Stop-Part $handle
        }
    }
}
function Wait-Part($Handle) {
    $process = $Handle.Process
    while (!$process.WaitForExit(500)) { Stop-ExpiredParts }
    $process.WaitForExit()
    [void]$Handle.OutTask.Wait(30000)
    [void]$Handle.ErrTask.Wait(30000)
    $Handle.Out.Dispose(); $Handle.Err.Dispose()
    [void]$running.Remove($Handle)
    try { $seconds = ($process.ExitTime - $process.StartTime).TotalSeconds } catch { $seconds = $Handle.Watch.Elapsed.TotalSeconds }
    return @{ Part = $Handle.Part; Rc = $process.ExitCode; TimedOut = $Handle.TimedOut; Seconds = $seconds; Log = $Handle.Log }
}

# One summary line (without its name and seconds) for a finished part.
function Get-PartDetail($Result) {
    $text = if (Test-Path -LiteralPath $Result.Log) { Get-Content -Raw -LiteralPath $Result.Log } else { '' }
    if ($Result.TimedOut) { return "timeout after $TimeoutMin min" }
    if ($Result.Part.Exe -eq 'pwsh' -and $text -match '(?m)^G\d+ ') {   # gates.ps1: its gate lines, without log paths
        $gates = @([regex]::Matches($text, '(?m)^(G\d+ \S+: (?:PASS|FAIL|SKIP).*?\(\d+s\))') | ForEach-Object { $_.Groups[1].Value })
        return ($gates -join '; ')
    }
    $last = Get-LastLine $text
    if ($Result.Rc -ne 0 -and !$last) { $last = Get-LastLine (Read-Tail ($Result.Log -replace '\.log$', '.err.log')) }
    return "rc=$($Result.Rc) $last".Trim()
}

New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
$summaryLines = [Collections.Generic.List[string]]::new()
function Write-Line([string]$Line) { Write-Output $Line; $summaryLines.Add($Line) }

$total = [Diagnostics.Stopwatch]::StartNew()
$failedParts = @()
$redTargets = @()
$buildFailed = $false
$correctnessFailed = $false
$stageWalls = @()
try {
    foreach ($stage in $stages) {
        if ($buildFailed -or ($correctnessFailed -and $stage.Kind -in @('timed', 'target'))) {
            $why = if ($buildFailed) { 'a build failed' } else { 'a correctness part failed' }
            foreach ($part in $stage.Parts) { Write-Line "$($part.Name): SKIP ($why) (0s)" }
            $stageWalls += "$($stage.Name) skipped"
            continue
        }
        $watch = [Diagnostics.Stopwatch]::StartNew()
        $results = @()
        if ($stage.Mode -eq 'concurrent') {
            $handles = @()
            foreach ($part in $stage.Parts) {
                try { $handles += Start-Part $part }
                catch { $results += @{ Part = $part; Rc = 1; TimedOut = $false; Seconds = 0; Log = (Join-Path $LogDir "$($part.Name).log"); StartError = $_.Exception.Message } }
            }
            foreach ($handle in $handles) { $results += Wait-Part $handle }
        }
        else {
            foreach ($part in $stage.Parts) {
                try { $results += Wait-Part (Start-Part $part) }
                catch { $results += @{ Part = $part; Rc = 1; TimedOut = $false; Seconds = 0; Log = (Join-Path $LogDir "$($part.Name).log"); StartError = $_.Exception.Message } }
            }
        }
        foreach ($result in $results) {
            $part = $result.Part
            $ok = ($result.Rc -eq 0 -and !$result.TimedOut)
            if ($ok -and $part.Capture -eq 'mirror') {
                $text = if (Test-Path -LiteralPath $result.Log) { Get-Content -Raw -LiteralPath $result.Log } else { '' }
                $dst = Get-LastLine $text
                if ($dst -match '^/.*/tmp/crux-gates/[A-Za-z0-9._-]+/src$') { $script:tokens['MIRROR'] = $dst }
                else { $ok = $false; $result.StartError = "unexpected mirror path '$dst'" }
            }
            $detail = if ($result.StartError) { "error: $($result.StartError)" } else { Get-PartDetail $result }
            $verdict = if ($ok) { 'PASS' } elseif ($stage.Kind -eq 'target') { 'FAIL (perf target, report only)' } else { 'FAIL' }
            if (!$ok -and $stage.Kind -eq 'target') { $redTargets += $part.Name }
            elseif (!$ok) {
                $failedParts += $part.Name
                if ($stage.Kind -eq 'build') { $buildFailed = $true } else { $correctnessFailed = $true }
            }
            $seconds = [int][Math]::Round($result.Seconds)
            Write-Line ("$($part.Name): $verdict $detail (${seconds}s) log=$($result.Log)").Replace('  ', ' ')
        }
        $stageWalls += "$($stage.Name) $([int][Math]::Round($watch.Elapsed.TotalSeconds))s"
    }
}
finally {
    # Interrupted (Ctrl+C) or an error: stop the processes this run started, nothing else.
    foreach ($handle in @($running)) { if (!$handle.Process.HasExited) { Stop-Part $handle } }
}
Write-Line "stages: $($stageWalls -join ' | ')"
if ($redTargets) { Write-Line "perf targets red (not in the verdict, D-T2.6): $($redTargets -join ',')" }
$totalSeconds = [int][Math]::Round($total.Elapsed.TotalSeconds)
$verdictLine = if ($failedParts) { "PHASE END$partialTag FAIL: $($failedParts -join ',') (total ${totalSeconds}s)" } else { "PHASE END$partialTag ALL PASS (total ${totalSeconds}s)" }
Write-Line $verdictLine
[IO.File]::WriteAllText((Join-Path $LogDir 'summary.txt'), ($summaryLines -join "`n") + "`n", [Text.UTF8Encoding]::new($false))
exit $(if ($failedParts) { 1 } else { 0 })
