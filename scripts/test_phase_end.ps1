<#
Self-test for scripts/phase_end.ps1 (no builds, no compiler): `-Plan` output (group membership, timed parts after both
groups, lease args, run-count fuzz bound, 1M O0 only) and a stub worktree for the skip rules + concurrency. Stub trees
under C:\repos\tmp\pe-selftest, removed at the end. Run: pwsh -NoProfile -File scripts/test_phase_end.ps1
#>
$ErrorActionPreference = 'Stop'
$runner = Join-Path $PSScriptRoot 'phase_end.ps1'
$root = 'C:\repos\tmp\pe-selftest'
if (Test-Path -LiteralPath $root) { Remove-Item -LiteralPath $root -Recurse -Force }
[void](New-Item -ItemType Directory -Force -Path $root)
$checks = 0
$problems = @()
function Assert-That([bool]$Condition, [string]$What) {
    $script:checks++
    if (!$Condition) { $script:problems += $What }
}
function Invoke-Runner([string[]]$RunnerArgs) {
    $lines = & pwsh -NoProfile -File $runner @RunnerArgs 2>&1 | ForEach-Object { "$_" }
    return @{ Rc = $LASTEXITCODE; Out = ($lines -join "`n"); Lines = @($lines) }
}

# ---- -Plan ------------------------------------------------------------------------------------------------------
$planLogs = Join-Path $root 'plan-logs'
$r = Invoke-Runner @('-Baseline', '0.3.13', '-Plan', '-Label', 'selftest', '-LogDir', $planLogs)
Assert-That ($r.Rc -eq 0) "plan: rc 0 (got $($r.Rc)): $($r.Out)"
Assert-That ($r.Out -match 'nothing run' -and !(Test-Path -LiteralPath $planLogs)) 'plan: runs nothing, creates no log dir'
# stage / part model from the text: "stage N <name> [mode] [kind]" then "  part <name>: ..."
$stages = @()
foreach ($line in $r.Lines) {
    if ($line -match '^stage (\d+) (.+) \[(serial|concurrent)\] \[(build|correctness|timed)\]$') {
        $stages += [pscustomobject]@{ N = [int]$Matches[1]; Name = $Matches[2]; Mode = $Matches[3]; Kind = $Matches[4]; Parts = @() }
    }
    elseif ($line -match '^  part (\S+):(.*)$') { $stages[-1].Parts += [pscustomobject]@{ Name = $Matches[1]; Text = $Matches[2] } }
}
function Get-Stage([string]$Prefix) { return @($stages | Where-Object { $_.Name.StartsWith($Prefix) })[0] }
function Get-PartText([string]$Name) { return @($stages | ForEach-Object { $_.Parts } | Where-Object { $_.Name -eq $Name })[0].Text }
$partNames = { param($Stage) @($Stage.Parts | ForEach-Object { $_.Name }) -join ',' }

# Group A: G3 + G4 concurrent (D89), G10 alone after them (D132); Group B concurrent: Release G3, Linux Release,
# incremental fuzz; libFuzzer alone after it (B2, D196).
$a2 = Get-Stage 'A2'; $a3 = Get-Stage 'A3'; $b = Get-Stage 'B Release'
Assert-That ($a2 -and $a2.Mode -eq 'concurrent' -and (& $partNames $a2) -eq 'a2-g3,a2-g4') "plan: A2 = G3 + G4 concurrent: $(& $partNames $a2)"
Assert-That ((Get-PartText 'a2-g3') -match '-Gates G3\b' -and (Get-PartText 'a2-g4') -match '-Gates G4\b') 'plan: A2 parts run gates.ps1 G3 / G4 (Debug build dir)'
Assert-That ($a3 -and $a3.Mode -eq 'serial' -and (& $partNames $a3) -eq 'a3-g10' -and (Get-PartText 'a3-g10') -match '-Gates G10\b') 'plan: G10 alone'
Assert-That ($a2.N -lt $a3.N) 'plan: G10 after the G3 + G4 stage'
Assert-That ($b -and $b.Mode -eq 'concurrent' -and (& $partNames $b) -eq 'b-g3-release,b-linux-release,b-fuzz-incremental') "plan: Group B parts: $(& $partNames $b)"
Assert-That ((Get-PartText 'b-g3-release') -match '-Gates G3 -BuildDir \S*build-release') 'plan: G3 Release uses build-release'
Assert-That ((Get-PartText 'b-linux-release') -match '<mirror>/scripts/build-linux\.sh Release') 'plan: Linux Release suite = build-linux.sh Release in the mirror'
Assert-That ((Get-PartText 'b-fuzz-incremental') -match '--sequences 500\b') 'plan: incremental fuzz 500 sequences'
Assert-That ((Get-Stage 'B0').Mode -eq 'concurrent' -and (Get-Stage 'B0').N -lt $b.N -and (Get-PartText 'b0-mirror') -match '-MirrorOnly') 'plan: Release build + mirror before Group B'
# D89 (T1.4 review): the libFuzzer build runs alone, between the mirror and Group B, never inside it.
$b1 = Get-Stage 'B1'
Assert-That ($b1 -and $b1.Mode -eq 'serial' -and $b1.Kind -eq 'build' -and (& $partNames $b1) -eq 'b1-libfuzzer-build' -and (Get-PartText 'b1-libfuzzer-build') -match '<mirror>/scripts/build-linux\.sh --fuzz$') "plan: libFuzzer build alone in B1: $(& $partNames $b1)"
Assert-That ($b1.N -gt (Get-Stage 'B0').N -and $b1.N -lt $b.N) 'plan: B1 libFuzzer build between the mirror (B0) and Group B'
$b2 = Get-Stage 'B2'
Assert-That ($b2 -and $b2.Mode -eq 'serial' -and $b2.Kind -eq 'correctness' -and (& $partNames $b2) -eq 'b2-libfuzzer' -and $b2.N -gt $b.N) "plan: libFuzzer alone in B2, after Group B: $(& $partNames $b2)"
Assert-That ($r.Out -match 'wsl parts run as: wsl -e setsid -w bash scripts/wsl-pg\.sh') 'plan: wsl parts announce the process-group wrapper'

# Timed parts: alone, after every correctness stage, Win before Linux, perf-gate-timed, then G9 CPU rows, then G9 wall rows.
$timed = @($stages | Where-Object { $_.Kind -eq 'timed' })
$lastCorrectness = (@($stages | Where-Object { $_.Kind -ne 'timed' }) | Measure-Object -Property N -Maximum).Maximum
Assert-That ($timed.Count -eq 3 -and ($timed | Where-Object { $_.N -le $lastCorrectness }).Count -eq 0) 'plan: the timed stages come after every build / correctness stage'
Assert-That (@($timed | Where-Object { $_.Mode -ne 'serial' }).Count -eq 0) 'plan: timed parts never run concurrently'
Assert-That ((@($timed | ForEach-Object { $_.Parts | ForEach-Object { $_.Name } }) -join ',') -eq 't1-perf-timed-win,t1-perf-timed-linux,t2-g9-win-cpu,t2-g9-linux-cpu,t3-g9-win-wall,t3-g9-linux-wall') 'plan: perf-gate-timed Win, Linux, then G9 CPU Win, Linux, then G9 wall Win, Linux'
Assert-That ((Get-PartText 't1-perf-timed-win') -match 'CRUX_TIMED_TESTS=1' -and (Get-PartText 't1-perf-timed-linux') -match 'CRUX_TIMED_TESTS=1 (CRUX_HOST_LEASE=\S+ )?ctest') 'plan: perf-gate-timed opts in (CRUX_TIMED_TESTS=1)'

# D194: the Windows perf-gate-timed and G9 CPU parts never take the host lease or wait for idle.
foreach ($name in 't1-perf-timed-win', 't2-g9-win-cpu') {
    Assert-That ((Get-PartText $name) -notmatch '--lease|--wait-idle|host-lease|CRUX_HOST_LEASE') "plan: $name runs without the host lease"
}
# D198: the Linux CPU verdict is not stable under load (T1.6 `### 6`), so its T1 / T2 parts keep the lease: perf-gate-timed
# through CRUX_HOST_LEASE (test_perf_gate.py -> perf_gate --lease), the G9 CPU rows with --lease + --wait-idle 25.
Assert-That ((Get-PartText 't1-perf-timed-linux') -match 'CRUX_TIMED_TESTS=1 CRUX_HOST_LEASE=/mnt/c/repos/tmp/host-lease\.json ctest') 'plan: t1-perf-timed-linux holds the host lease (CRUX_HOST_LEASE)'
Assert-That ((Get-PartText 't2-g9-linux-cpu').Contains('--lease /mnt/c/repos/tmp/host-lease.json') -and (Get-PartText 't2-g9-linux-cpu') -match '--wait-idle 25\b') 'plan: t2-g9-linux-cpu holds the host lease and waits for idle'
# G9 CPU rows (D195): the incremental scenarios, crux vs the live baseline binary, ratio verdict, no cache / budgets.
foreach ($name in 't2-g9-win-cpu', 't2-g9-linux-cpu') {
    $text = Get-PartText $name
    Assert-That ($text -match '--clock cpu --baseline-version 0\.3\.13\b' -and $text -notmatch '--baseline-cache|--budgets') "plan: $name pairs the live baseline, no cache / budgets"
    Assert-That ($text -match '--scenarios noop,one-body,public\b' -and $text -match '--max-cpu-ratio 1\.10\b' -and $text -match '--check\b') "plan: $name CPU verdict on the incremental scenarios"
    Assert-That ($text -match '--tools crux,c,cpp\b' -and $text -match '--sizes 10k,100k,1M\b' -and $text -notmatch '--opts') "plan: $name tools + sizes, 1M = O0 only"
}
# G9 wall rows: lease + wait-idle, cache + budgets (D93), crux + c + cpp (D94), 10k,100k,1M with 1M at O0 only (D88),
# every scenario that has a budget (D198: the budgets and the sign-off claim are wall claims, so each gets a quiet wall sample
# and the near-budget rerun, not only cold / link-only).
$budgetScenarios = @((Get-Content -Raw -LiteralPath (Join-Path $PSScriptRoot '..\benchmarks\budgets.json') | ConvertFrom-Json).budgets.'100k'.O0.PSObject.Properties.Name | Sort-Object)
Assert-That ($budgetScenarios.Count -ge 5) "plan: budgets.json names its scenarios: $($budgetScenarios -join ',')"
foreach ($name in 't3-g9-win-wall', 't3-g9-linux-wall') {
    $text = Get-PartText $name
    $wallList = if ($text -match '--scenarios (\S+)') { @($Matches[1] -split ',' | Sort-Object) } else { @() }
    Assert-That (($wallList -join ',') -eq ($budgetScenarios -join ',') -and $text -notmatch '--clock') "plan: $name runs every budget scenario: $($wallList -join ',')"
    $lease = if ($name -eq 't3-g9-win-wall') { '--lease C:\repos\tmp\host-lease.json' } else { '--lease /mnt/c/repos/tmp/host-lease.json' }
    Assert-That ($text.Contains($lease) -and $text -match '--wait-idle 25\b') "plan: $name holds the host lease and waits for idle"
    Assert-That ($text -match '--baseline-cache --baseline-version 0\.3\.13 --budgets\b') "plan: $name uses the cache + budgets"
    Assert-That ($text -match '--tools crux,c,cpp\b' -and $text -match '--sizes 10k,100k,1M\b') "plan: $name tools + sizes"
    Assert-That ($text -notmatch '--opts-1m' -and $text -notmatch '--opts ') "plan: $name leaves the opts default (1M = O0 only)"
    Assert-That ($text -match '--check\b') "plan: $name fails on a bad row"
}
foreach ($name in 't2-g9-linux-cpu', 't3-g9-linux-wall') {
    Assert-That ((Get-PartText $name) -match 'CRUX_BASELINE_GITDIR=<git-dir>' -and (Get-PartText $name) -match '<mirror>/scripts/benchmark_builds\.py') "plan: $name runs from the mirror with the git dir for a baseline build"
}

# libFuzzer: a run count, never a time (D96); the total split over one worker per core (D196).
$fuzzScript = Get-Content -Raw -LiteralPath (Join-Path $PSScriptRoot 'run-libfuzzer.sh')
Assert-That ((Get-PartText 'b2-libfuzzer') -match 'run-libfuzzer\.sh 28200000$') 'plan: libFuzzer gets the P1c run count 28200000'
Assert-That ($fuzzScript.Contains('"-runs=$per_job"') -and $fuzzScript.Contains('per_job=$(( (runs + workers - 1) / workers ))') -and $fuzzScript -notmatch 'max_total_time') 'plan: run-libfuzzer.sh passes -runs=ceil(N / workers) per job and no time cap'
Assert-That ($fuzzScript.Contains('workers="${CRUX_FUZZ_WORKERS:-$(nproc)}"') -and $fuzzScript.Contains('"-jobs=$workers" "-workers=$workers"') -and $fuzzScript.Contains('"$done_jobs" -ne "$workers"')) 'plan: one job per core by default, every job must reach its count'

# -Only: a stage subset (the timed stages alone), unknown ids refused.
$r = Invoke-Runner @('-Baseline', '0.3.13', '-Plan', '-Only', 'B0,t1,T2,T3', '-Label', 'selftest', '-LogDir', $planLogs)
$only = @($r.Lines | Where-Object { $_ -match '^stage \d+ ' } | ForEach-Object { ($_ -split ' ')[2] })
Assert-That ($r.Rc -eq 0 -and ($only -join ',') -eq 'B0,T1,T2,T3' -and $r.Out -match 'plan: 4 stages, 8 parts') "plan -Only B0,T1,T2,T3: just those stages: $($only -join ',') / $($r.Out)"
# T1.5 review: a stage with a Linux part ({MIRROR}) without B0 is refused up front, naming the stage.
$r = Invoke-Runner @('-Baseline', '0.3.13', '-Plan', '-Only', 'T1,T2')
Assert-That ($r.Rc -eq 2 -and $r.Out -match 'stage T1, T2 needs B0 \(mirror\)') "plan -Only T1,T2 without B0: refused: $($r.Out)"
$r = Invoke-Runner @('-Baseline', '0.3.13', '-Plan', '-Only', 'A2')
Assert-That ($r.Rc -eq 0) "plan -Only A2 (gates.ps1 mirrors itself): no B0 needed: $($r.Out)"
$r = Invoke-Runner @('-Baseline', '0.3.13', '-Plan', '-Only', 'A2,Z9')
Assert-That ($r.Rc -eq 2 -and $r.Out -match "unknown stage 'Z9'") "plan -Only: unknown stage refused: $($r.Out)"

# argument checks
$r = Invoke-Runner @('-Baseline', 'abc', '-Plan')
Assert-That ($r.Rc -eq 2 -and $r.Out -match 'must be a version') "bad baseline: rc 2: $($r.Out)"

# ---- run: stub worktree (stub gates / build / python scripts, sleeping 5 s per gate) ----------------------------------
$stub = Join-Path $root 'stub'
$stubScripts = Join-Path $stub 'scripts'
[void](New-Item -ItemType Directory -Force -Path $stubScripts)
# A stub mirror on a real WSL path (matches the runner's mirror-path check) whose build + fuzz scripts just succeed.
function ConvertTo-WslPath([string]$WindowsPath) { return '/mnt/' + $WindowsPath.Substring(0, 1).ToLowerInvariant() + ($WindowsPath.Substring(2) -replace '\\', '/') }
$stubMirror = Join-Path $stub 'tmp\crux-gates\stub\src'
[void](New-Item -ItemType Directory -Force -Path (Join-Path $stubMirror 'scripts'))
foreach ($name in 'build-linux.sh', 'run-libfuzzer.sh') { [IO.File]::WriteAllText((Join-Path $stubMirror "scripts\$name"), "#!/usr/bin/env bash`nexit 0`n") }
Set-Content -LiteralPath (Join-Path $stubScripts 'gates.ps1') -Value (@'
param([string[]]$Gates, [string]$Worktree, [string]$BuildDir, [string]$LogDir, [switch]$MirrorOnly, [Parameter(ValueFromRemainingArguments)]$Rest)
if ($MirrorOnly) { Write-Output '__MIRROR__'; exit 0 }
$gate = ($Gates -join ',').ToUpperInvariant()
Start-Sleep -Seconds 5
if (Test-Path -LiteralPath (Join-Path $Worktree "fail-$gate.txt")) { Write-Output "$gate stub: FAIL 0/1 passed, failed: x (5s) log=-"; Write-Output "FAIL: $gate"; exit 1 }
Write-Output "$gate stub: PASS 1/1 tests (5s) log=-"
Write-Output 'ALL PASS'
exit 0
'@).Replace('__MIRROR__', (ConvertTo-WslPath $stubMirror))
Set-Content -LiteralPath (Join-Path $stubScripts 'build.ps1') -Value 'param([string]$Configuration, [switch]$SkipTests, [string]$BuildDirectory); Write-Output "stub build $Configuration"; exit 0'
Set-Content -LiteralPath (Join-Path $stubScripts 'incremental_fuzz.py') -Value 'import sys; print("stub fuzz"); sys.exit(0)'
Set-Content -LiteralPath (Join-Path $stubScripts 'benchmark_builds.py') -Value 'import sys; print("stub g9"); sys.exit(0)'
$stubArgs = @('-Baseline', '0.3.13', '-Worktree', $stub, '-OutDir', (Join-Path $root 'out'))

# A failed build skips everything after it, the timed stages included.
Set-Content -LiteralPath (Join-Path $stub 'fail-G1.txt') -Value 'x'
$r = Invoke-Runner ($stubArgs + @('-LogDir', (Join-Path $root 'logs-build')))
Assert-That ($r.Rc -eq 1 -and $r.Out -match '(?m)^PHASE END FAIL: a1-g1 \(total \d+s\)$') "build fail: rc 1 + verdict: $($r.Out)"
Assert-That ($r.Out -match '(?m)^a1-g1: FAIL G1 stub: FAIL' -and ([regex]::Matches($r.Out, '(?m)^\S+: SKIP \(a build failed\) \(0s\)$').Count -eq 16)) "build fail: every later part skipped (16): $($r.Out)"
Remove-Item -LiteralPath (Join-Path $stub 'fail-G1.txt')

# A failed correctness part: the rest of the correctness stages still run, the timed stages are skipped; G3 + G4
# overlap (2 x 5 s stubs in well under 10 s); G10 starts only after them.
Set-Content -LiteralPath (Join-Path $stub 'fail-G3.txt') -Value 'x'
$r = Invoke-Runner ($stubArgs + @('-LogDir', (Join-Path $root 'logs-corr')))
Assert-That ($r.Rc -eq 1 -and $r.Out -match '(?m)^PHASE END FAIL: a2-g3\b') "corr fail: rc 1, a2-g3 named first: $($r.Out)"
Assert-That ($r.Out -match '(?m)^a2-g3: FAIL ' -and $r.Out -match '(?m)^a2-g4: PASS G4 stub: PASS 1/1 tests \(5s\) \(\d+s\)' -and $r.Out -match '(?m)^a3-g10: PASS ') "corr fail: g4 + g10 still ran and passed: $($r.Out)"
Assert-That ($r.Out -match '(?m)^t1-perf-timed-win: SKIP \(a correctness part failed\)' -and $r.Out -match '(?m)^t2-g9-linux-cpu: SKIP \(a correctness part failed\)' -and $r.Out -match '(?m)^t3-g9-linux-wall: SKIP \(a correctness part failed\)') "corr fail: timed parts skipped: $($r.Out)"
$a2wall = if ($r.Out -match 'A2 G3 \+ G4 \(Debug\) (\d+)s') { [int]$Matches[1] } else { 999 }
$a3wall = if ($r.Out -match 'A3 G10 \(TSan, alone\) (\d+)s') { [int]$Matches[1] } else { 999 }
Assert-That ($a2wall -ge 5 -and $a2wall -lt 10) "corr fail: G3 + G4 ran concurrently (stage wall ${a2wall}s, want 5..9)"
Assert-That ($a3wall -ge 5) "corr fail: G10 ran its own 5 s (${a3wall}s)"
Assert-That ((Test-Path -LiteralPath (Join-Path $root 'logs-corr\summary.txt')) -and (Test-Path -LiteralPath (Join-Path $root 'logs-corr\a2-g3.log'))) 'corr fail: summary.txt + part logs written'
Assert-That ($r.Out -match '(?m)^stages: .*A1 build \(Win Debug\) \d+s .*T2 G9 build benchmark \(CPU, Linux leased\) skipped \| T3 G9 wall rows, all budget scenarios \(lease\) skipped$' -and $r.Out -match '\(total \d+s\)$') 'corr fail: stage walls + total'

# -Only: the selected timed stage runs without the correctness stages before it (a full run with a red part skips it) and
# the verdict is tagged partial.
$r = Invoke-Runner ($stubArgs + @('-LogDir', (Join-Path $root 'logs-only'), '-Only', 'B0,T1'))
Assert-That ($r.Out -notmatch '(?m)^a[123]-' -and $r.Out -notmatch '(?m)^b-') "only: A / B stages not run: $($r.Out)"
# the stub tree has no build-release, so the ctest of T1 fails: what matters is that it was attempted, not skipped
Assert-That ($r.Out -match '(?m)^t1-perf-timed-win: FAIL ' -and $r.Out -notmatch '(?m)^t1-perf-timed-win: SKIP') "only: the timed stage ran despite the red G3 elsewhere: $($r.Out)"
Assert-That ($r.Out -match '(?m)^PHASE END \[only B0,T1\] FAIL: t1-perf-timed-win') "only: verdict tagged partial: $($r.Out)"

# ---- wsl parts: Linux process group recorded + killed on a timeout (live WSL; skipped without wsl) -----------------------
if (Get-Command wsl -CommandType Application -ErrorAction SilentlyContinue) {
    # wsl-pg.sh: the recorded id is the group id of the command (setsid made the wrapper a group leader).
    $pidFile = Join-Path $root 'wrapper.pgid'
    $probe = (& wsl -e setsid -w bash (ConvertTo-WslPath (Join-Path $PSScriptRoot 'wsl-pg.sh')) (ConvertTo-WslPath $pidFile) bash -c 'ps -o pgid= -p $$' | Select-Object -First 1)
    $recorded = "$(@(Get-Content -LiteralPath $pidFile -ErrorAction SilentlyContinue) | Select-Object -First 1)".Trim()
    Assert-That ($recorded -match '^[0-9]+$' -and "$probe".Trim() -eq $recorded) "wsl-pg: records the group id of the command (file '$recorded', ps pgid '$probe')"

    # A stub mirror on a real WSL path (matches the runner's mirror-path check) whose Release "suite" starts a child
    # sleeping 3217 s; TimeoutMin 1 kills the part; the child must be gone afterwards (killing wsl.exe alone leaves it).
    $kill = Join-Path $root 'kill'
    $killMirror = Join-Path $kill 'tmp\crux-gates\k\src'
    $killScripts = Join-Path $kill 'scripts'
    [void](New-Item -ItemType Directory -Force -Path $killScripts, (Join-Path $killMirror 'scripts'))
    $sleepPidFile = Join-Path $root 'child.pid'
    Set-Content -LiteralPath (Join-Path $killScripts 'gates.ps1') -Value @"
param([string[]]`$Gates, [string]`$Worktree, [string]`$BuildDir, [string]`$LogDir, [switch]`$MirrorOnly, [Parameter(ValueFromRemainingArguments)]`$Rest)
if (`$MirrorOnly) { Write-Output '$(ConvertTo-WslPath $killMirror)'; exit 0 }
Write-Output "`$(`$Gates -join ',') stub: PASS 1/1 tests (0s) log=-"; exit 0
"@
    Set-Content -LiteralPath (Join-Path $killScripts 'build.ps1') -Value 'param([string]$Configuration, [switch]$SkipTests, [string]$BuildDirectory); exit 0'
    Set-Content -LiteralPath (Join-Path $killScripts 'incremental_fuzz.py') -Value 'import sys; sys.exit(0)'
    Set-Content -LiteralPath (Join-Path $killScripts 'benchmark_builds.py') -Value 'import sys; sys.exit(0)'
    [IO.File]::WriteAllText((Join-Path $killMirror 'scripts\build-linux.sh'), "#!/usr/bin/env bash`nif [[ `"`$*`" == *Release* ]]; then sleep 3217 & echo `$! > '$(ConvertTo-WslPath $sleepPidFile)'; wait; fi`nexit 0`n")
    [IO.File]::WriteAllText((Join-Path $killMirror 'scripts\run-libfuzzer.sh'), "#!/usr/bin/env bash`nexit 0`n")
    $r = Invoke-Runner @('-Baseline', '0.3.13', '-Worktree', $kill, '-OutDir', (Join-Path $root 'out-kill'), '-LogDir', (Join-Path $root 'logs-kill'), '-TimeoutMin', '1')
    Assert-That ($r.Rc -eq 1 -and $r.Out -match '(?m)^b-linux-release: FAIL timeout after 1 min') "timeout: the wsl part is killed and reported: $($r.Out)"
    $childPid = "$(@(Get-Content -LiteralPath $sleepPidFile -ErrorAction SilentlyContinue) | Select-Object -First 1)".Trim()
    Assert-That ($childPid -match '^[0-9]+$') "timeout: the stub suite started its child (pid file '$childPid')"
    if ($childPid -match '^[0-9]+$') {
        & wsl -e bash -c "kill -0 $childPid 2>/dev/null"
        $alive = ($LASTEXITCODE -eq 0)
        if ($alive) { & wsl -e bash -c "kill -KILL $childPid" }   # the test's own child: clean up before failing
        Assert-That (!$alive) "timeout: the Linux child (pid $childPid) of the killed wsl part is gone"
    }

    # A gates.ps1 part (a2-g4, a3-g10) starts wsl itself: the stub gates.ps1 runs a wsl-pg.sh child like scripts/gates.ps1
    # does (id file <step log>.pgid in its -LogDir). Killing the part's pwsh tree skips its finally, so the runner reads
    # that id file and kills the group: the child must be gone after the timeout.
    $kill2 = Join-Path $root 'kill2'
    $kill2Scripts = Join-Path $kill2 'scripts'
    [void](New-Item -ItemType Directory -Force -Path $kill2Scripts)
    $child2PidFile = Join-Path $root 'child2.pid'
    $child2Sh = Join-Path $root 'child2.sh'
    [IO.File]::WriteAllText($child2Sh, "#!/usr/bin/env bash`nnohup sleep 3218 >/dev/null 2>&1 &`necho `$! > '$(ConvertTo-WslPath $child2PidFile)'`nwait`n")
    $g4Dir = Join-Path $root 'logs-kill2\gates-a2-g4'
    $stubGates = @'
param([string[]]$Gates, [string]$Worktree, [string]$BuildDir, [string]$LogDir, [switch]$MirrorOnly, [Parameter(ValueFromRemainingArguments)]$Rest)
if ($Gates -contains 'G4') {
    [void](New-Item -ItemType Directory -Force -Path $LogDir)
    & wsl -e setsid -w bash '__WRAP__' '__PGID__' bash '__CHILD__'
    exit 0
}
Write-Output "$($Gates -join ',') stub: PASS 1/1 tests (0s) log=-"; exit 0
'@
    Set-Content -LiteralPath (Join-Path $kill2Scripts 'gates.ps1') -Value $stubGates.Replace('__WRAP__', (ConvertTo-WslPath (Join-Path $PSScriptRoot 'wsl-pg.sh'))).Replace('__PGID__', (ConvertTo-WslPath (Join-Path $g4Dir 'G4-linux.log.pgid'))).Replace('__CHILD__', (ConvertTo-WslPath $child2Sh))
    $r = Invoke-Runner @('-Baseline', '0.3.13', '-Worktree', $kill2, '-OutDir', (Join-Path $root 'out-kill2'), '-LogDir', (Join-Path $root 'logs-kill2'), '-TimeoutMin', '1', '-Only', 'A2')
    Assert-That ($r.Out -match '(?m)^a2-g4: FAIL timeout after 1 min') "timeout (gates part): a2-g4 killed and reported: $($r.Out)"
    $child2Pid = "$(@(Get-Content -LiteralPath $child2PidFile -ErrorAction SilentlyContinue) | Select-Object -First 1)".Trim()
    Assert-That ($child2Pid -match '^[0-9]+$') "timeout (gates part): the stub started its Linux child (pid file '$child2Pid')"
    if ($child2Pid -match '^[0-9]+$') {
        & wsl -e bash -c "kill -0 $child2Pid 2>/dev/null"
        $alive2 = ($LASTEXITCODE -eq 0)
        if ($alive2) { & wsl -e bash -c "kill -KILL $child2Pid" }
        Assert-That (!$alive2) "timeout (gates part): the Linux child (pid $child2Pid) of the killed a2-g4 is gone"
    }
    $leftPgid = @(Get-ChildItem -LiteralPath $g4Dir -Filter '*.pgid' -File -ErrorAction SilentlyContinue)
    Assert-That ($leftPgid.Count -eq 0) "timeout (gates part): no .pgid left in gates-a2-g4 after the kill ($($leftPgid.Name -join ','))"
}

Remove-Item -LiteralPath $root -Recurse -Force
if ($problems) {
    $problems | ForEach-Object { Write-Output "FAIL: $_" }
    Write-Output "test_phase_end: $($problems.Count) of $checks checks failed"
    exit 1
}
Write-Output "test_phase_end: $checks checks passed"
exit 0
