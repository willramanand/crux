<#
Self-test for scripts/gates.ps1 (no compiler needed): stub worktrees + tiny ctest projects under
C:\repos\tmp\gt-selftest, removed at the end. Run: pwsh -NoProfile -File scripts/test_gates.ps1
#>
$ErrorActionPreference = 'Stop'
$gates = Join-Path $PSScriptRoot 'gates.ps1'
$root = 'C:\repos\tmp\gt-selftest'
if (Test-Path -LiteralPath $root) { Remove-Item -LiteralPath $root -Recurse -Force }
[void](New-Item -ItemType Directory -Force -Path $root)
$checks = 0
$problems = @()
function Assert-That([bool]$Condition, [string]$What) {
    $script:checks++
    if (!$Condition) { $script:problems += $What }
}
function Invoke-Gates([string[]]$GateArgs) {
    $lines = & pwsh -NoProfile -File $gates @GateArgs 2>&1 | ForEach-Object { "$_" }
    return @{ Rc = $LASTEXITCODE; Out = ($lines -join "`n") }
}
function New-CtestProject([string]$Dir, [string]$Body) {
    [void](New-Item -ItemType Directory -Force -Path $Dir)
    Set-Content -LiteralPath (Join-Path $Dir 'CMakeLists.txt') -Value "cmake_minimum_required(VERSION 3.20)`nproject(t NONE)`nenable_testing()`n$Body"
    & cmake -S $Dir -B (Join-Path $Dir 'build') -G Ninja *> $null
    if ($LASTEXITCODE -ne 0) { throw "cmake failed for $Dir" }
}
$pass = @'
add_test(NAME a1 COMMAND ${CMAKE_COMMAND} -E true)
add_test(NAME a2 COMMAND ${CMAKE_COMMAND} -E true)
add_test(NAME perf-gate COMMAND ${CMAKE_COMMAND} -E true)
set_tests_properties(a1 a2 PROPERTIES LABELS fast)
set_tests_properties(perf-gate PROPERTIES LABELS perf-gate)
'@
$fail = @'
foreach(n f1 f2 f3 f4 f5 f6 f7)
  add_test(NAME ${n} COMMAND ${CMAKE_COMMAND} -E false)
  set_tests_properties(${n} PROPERTIES LABELS fast)
endforeach()
add_test(NAME ok COMMAND ${CMAKE_COMMAND} -E true)
add_test(NAME skipme COMMAND ${CMAKE_COMMAND} -E true)
set_tests_properties(skipme PROPERTIES LABELS fast DISABLED TRUE)
'@
$unlabelled = "add_test(NAME u COMMAND `${CMAKE_COMMAND} -E true)`n"
$projPass = Join-Path $root 'pass'; New-CtestProject $projPass $pass
$projFail = Join-Path $root 'fail'; New-CtestProject $projFail $fail
$projNone = Join-Path $root 'none'; New-CtestProject $projNone $unlabelled

# 1. passing fast + perf + full: summary lines, ALL PASS, rc 0 (also checks `-Gates G2,G7,G3` comma split under -File)
$r = Invoke-Gates @('-Gates', 'G2,G7,G3', '-Worktree', $root, '-BuildDir', (Join-Path $projPass 'build'), '-LogDir', (Join-Path $root 'logs-pass'))
Assert-That ($r.Rc -eq 0) "pass: rc 0 (got $($r.Rc)): $($r.Out)"
Assert-That ($r.Out -match 'G2 fast-ctest: PASS 2/2 tests \(\d+s\) log=') "pass: G2 line: $($r.Out)"
Assert-That ($r.Out -match 'G7 perf-gate: PASS 1/1 tests') "pass: G7 line: $($r.Out)"
Assert-That ($r.Out -match 'G3 full-ctest: PASS 3/3 tests') "pass: G3 line: $($r.Out)"
Assert-That ($r.Out -match '(?m)^ALL PASS$') "pass: last line ALL PASS"
Assert-That (Test-Path -LiteralPath (Join-Path $root 'logs-pass\G2-fast-ctest.log')) 'pass: log file written'

# 2. failing tests: FAIL, names capped at 5 (+2 more), rc != 0
$r = Invoke-Gates @('-Gates', 'G2', '-Worktree', $root, '-BuildDir', (Join-Path $projFail 'build'), '-LogDir', (Join-Path $root 'logs-fail'))
Assert-That ($r.Rc -ne 0) "fail: rc nonzero (got $($r.Rc))"
Assert-That ($r.Out -match 'G2 fast-ctest: FAIL 0/7 passed, failed: \S+(, \S+){4} \(\+2 more\)') "fail: names capped: $($r.Out)"
Assert-That ($r.Out -match '(?m)^FAIL: G2$') "fail: last line FAIL: G2"
Assert-That ($r.Out -notmatch 'skipme') "fail: a disabled (not run) test is not named as failed: $($r.Out)"

# 3. no matching tests (bogus label) fails through --no-tests=error
$r = Invoke-Gates @('-Gates', 'G2,G7', '-Worktree', $root, '-BuildDir', (Join-Path $projNone 'build'), '-LogDir', (Join-Path $root 'logs-none'))
Assert-That ($r.Rc -ne 0) 'none: rc nonzero'
Assert-That ($r.Out -match 'G2 fast-ctest: FAIL rc=') "none: G2 FAIL: $($r.Out)"
Assert-That ($r.Out -match '(?m)^FAIL: G7,G2$|(?m)^FAIL: G2,G7$') "none: both listed: $($r.Out)"

# 4. build failure stops later gates (stub worktree whose build.ps1 fails)
$stub = Join-Path $root 'stub'
[void](New-Item -ItemType Directory -Force -Path (Join-Path $stub 'scripts'))
Set-Content -LiteralPath (Join-Path $stub 'scripts\build.ps1') -Value "param([switch]`$SkipTests, [string]`$BuildDirectory)`nWrite-Output 'stub compile error'`nexit 3"
Set-Content -LiteralPath (Join-Path $stub 'scripts\check-cpp.ps1') -Value "param([switch]`$RequireCommitted, [string]`$BuildDirectory)`nexit 0"
$r = Invoke-Gates @('-Worktree', $stub, '-BuildDir', (Join-Path $projPass 'build'), '-LogDir', (Join-Path $root 'logs-stub'))
Assert-That ($r.Rc -ne 0) 'stub: rc nonzero'
Assert-That ($r.Out -match 'G1 build: FAIL rc=3 stub compile error') "stub: G1 FAIL: $($r.Out)"
Assert-That (([regex]::Matches($r.Out, 'SKIP \(G1 failed\)')).Count -eq 3) "stub: 3 skipped: $($r.Out)"
Assert-That ($r.Out -match '(?m)^FAIL: G1 \(skipped G8,G2,G7\)$') "stub: last line: $($r.Out)"
# the same stub passes G8 alone (stub check-cpp exits 0)
$r = Invoke-Gates @('-Gates', 'G8', '-Worktree', $stub, '-BuildDir', (Join-Path $projPass 'build'), '-LogDir', (Join-Path $root 'logs-stub'))
Assert-That ($r.Rc -eq 0 -and $r.Out -match 'G8 check-cpp: PASS') "stub: G8 passes: $($r.Out)"

# 5. unknown gate -> rc 2; G5 without -SnapshotRef -> FAIL
$r = Invoke-Gates @('-Gates', 'G9', '-Worktree', $root)
Assert-That ($r.Rc -eq 2) "unknown gate: rc 2 (got $($r.Rc))"
$r = Invoke-Gates @('-Gates', 'G5', '-Worktree', $root, '-BuildDir', (Join-Path $projPass 'build'), '-LogDir', (Join-Path $root 'logs-g5'))
Assert-That ($r.Rc -ne 0 -and $r.Out -match 'G5 ir-snapshot: FAIL needs -SnapshotRef') "G5 needs ref: $($r.Out)"

# 6. -GateEnv reaches only the named gate's processes; unscoped reaches all; malformed / unknown gate -> rc 2
$projEnv = Join-Path $root 'envp'
[void](New-Item -ItemType Directory -Force -Path $projEnv)
Set-Content -LiteralPath (Join-Path $projEnv 'probe.cmake') -Value 'if(NOT "$ENV{GT_PROBE}" STREQUAL "yes=1")
  message(FATAL_ERROR "GT_PROBE=[$ENV{GT_PROBE}]")
endif()
# Named in WSLENV too, so the WSL gates (G4, G10) would see it inside Linux.
if(NOT "$ENV{WSLENV}" MATCHES "(^|:)GT_PROBE(/[a-zA-Z]*)?(:|$)")
  message(FATAL_ERROR "WSLENV=[$ENV{WSLENV}] lacks GT_PROBE")
endif()'
New-CtestProject $projEnv @'
add_test(NAME e COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/probe.cmake)
set_tests_properties(e PROPERTIES LABELS "fast;perf-gate")
'@
$envBuild = Join-Path $projEnv 'build'
$r = Invoke-Gates @('-Gates', 'G2,G7', '-Worktree', $root, '-BuildDir', $envBuild, '-LogDir', (Join-Path $root 'logs-env1'), '-GateEnv', 'G2:GT_PROBE=yes=1')
Assert-That ($r.Out -match 'G2 fast-ctest: PASS 1/1' -and $r.Out -match 'G7 perf-gate: FAIL' -and $r.Rc -ne 0) "env scoped to G2: $($r.Out)"
Assert-That ((Get-Content -Raw -LiteralPath (Join-Path $root 'logs-env1\G2-fast-ctest.log')) -match '(?m)^env: GT_PROBE=yes=1$') 'env: logged in the gate log'
$r = Invoke-Gates @('-Gates', 'G2,G7', '-Worktree', $root, '-BuildDir', $envBuild, '-LogDir', (Join-Path $root 'logs-env2'), '-GateEnv', 'GT_PROBE=yes=1')
Assert-That ($r.Rc -eq 0 -and $r.Out -match '(?m)^ALL PASS$') "env unscoped: $($r.Out)"
Assert-That ([string]::IsNullOrEmpty($env:GT_PROBE)) 'env: caller shell untouched'
$r = Invoke-Gates @('-Gates', 'G2', '-Worktree', $root, '-BuildDir', $envBuild, '-LogDir', (Join-Path $root 'logs-env3'), '-GateEnv', 'bogus')
Assert-That ($r.Rc -eq 2 -and $r.Out -match "bad -GateEnv entry 'bogus'") "env malformed: $($r.Out)"
$r = Invoke-Gates @('-Gates', 'G2', '-Worktree', $root, '-BuildDir', $envBuild, '-LogDir', (Join-Path $root 'logs-env3'), '-GateEnv', 'G12:A=1')
Assert-That ($r.Rc -eq 2 -and $r.Out -match "unknown gate 'G12'") "env unknown gate: $($r.Out)"

# 7. Windows PowerShell 5 -> rc 2 with a pwsh hint (not a mid-gate .NET error)
$legacy = Get-Command powershell -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
if ($legacy) {
    $lines = & $legacy.Source -NoProfile -ExecutionPolicy Bypass -File $gates -Gates G2 -Worktree $root -BuildDir (Join-Path $projPass 'build') -LogDir (Join-Path $root 'logs-ps5') 2>&1 | ForEach-Object { "$_" }
    Assert-That ($LASTEXITCODE -eq 2 -and ($lines -join "`n") -match 'needs PowerShell 7\+ \(pwsh\)') "ps5: rc $LASTEXITCODE $($lines -join ' ')"
}

# 8. G3 + G4 run concurrently, G10 alone after them (stubs that each sleep 8 s; D89, D132): wall >= 16 s and at least
#    5 s under -Serial (>= 24 s); G10's stub starts after G4's ended (one WSL clock); the Linux gates run from the
#    ext4 mirror under ~/tmp/crux-gates/, not /mnt/ (D90). Skipped without a working WSL.
$wsl = Get-Command wsl -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
$wslOk = $false
if ($wsl) { & $wsl.Source -e true *> $null; $wslOk = ($LASTEXITCODE -eq 0) }
if (!$wslOk) { Write-Output 'test_gates: case 8 skipped (no working wsl)' }
else {
    function Read-Log([string]$Path) { if (Test-Path -LiteralPath $Path) { return Get-Content -Raw -LiteralPath $Path } return '' }
    $conc = Join-Path $root 'conc'
    [void](New-Item -ItemType Directory -Force -Path (Join-Path $conc 'scripts'))
    & git -C $conc init -q
    # LF endings: bash reads this inside WSL.
    [IO.File]::WriteAllText((Join-Path $conc 'scripts\build-linux.sh'), "#!/usr/bin/env bash`nrepo_dir=`"`$(cd -- `"`$(dirname -- `"`${BASH_SOURCE[0]}`")/..`" && pwd)`"`necho `"stub repo=`$repo_dir args=`$*`"`necho `"stub start=`$(date +%s.%N)`"`nsleep 8`necho `"stub end=`$(date +%s.%N)`"`necho 'stub linux done'`n")
    $projSlow = Join-Path $root 'slow'; New-CtestProject $projSlow "add_test(NAME slow COMMAND `${CMAKE_COMMAND} -E sleep 8)`n"
    $concArgs = @('-Gates', 'G3,G4,G10', '-Worktree', $conc, '-BuildDir', (Join-Path $projSlow 'build'))
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $r = Invoke-Gates ($concArgs + @('-LogDir', (Join-Path $root 'logs-conc')))
    $concurrentSeconds = $watch.Elapsed.TotalSeconds
    Assert-That ($r.Rc -eq 0 -and $r.Out -match '(?m)^ALL PASS$') "conc: rc 0 + ALL PASS: $($r.Out)"
    Assert-That ($concurrentSeconds -ge 16) "conc: wall $([int]$concurrentSeconds)s, want >= 16 s (G10 alone after G3 + G4)"
    Assert-That ($r.Out -match '(?s)G3 full-ctest: PASS 1/1 tests \((\d+)s\).*G4 linux: PASS .*G10 tsan: PASS ') "conc: fixed order: $($r.Out)"
    Assert-That ([regex]::Matches($r.Out, ': PASS [^\n]*\(([89]|1\d)s\)').Count -eq 3) "conc: each gate reports its own ~8 s: $($r.Out)"
    $g4Log = Read-Log (Join-Path $root 'logs-conc\G4-linux.log')
    $g10Log = Read-Log (Join-Path $root 'logs-conc\G10-tsan.log')
    $mirrorDst = if ($g4Log -match '-e bash (/\S+/tmp/crux-gates/conc-[0-9a-f]{8}/src)/scripts/build-linux\.sh') { $Matches[1] } else { '' }
    Assert-That ([bool]$mirrorDst) "conc: G4 runs from ~/tmp/crux-gates/conc-<hash>/src: $g4Log"
    Assert-That ($mirrorDst -and $g4Log.Contains("stub repo=$mirrorDst args=") -and $g4Log -notmatch '-e bash /mnt/') "conc: G4 repo is the mirror, not /mnt/: $g4Log"
    Assert-That ($mirrorDst -and $g10Log.Contains("stub repo=$mirrorDst args=--tsan")) "conc: G10 uses the same mirror with --tsan: $g10Log"
    $g4End = if ($g4Log -match 'stub end=([0-9.]+)') { [double]$Matches[1] } else { 0 }
    $g10Start = if ($g10Log -match 'stub start=([0-9.]+)') { [double]$Matches[1] } else { 0 }
    Assert-That ($g4End -gt 0 -and $g10Start -ge $g4End) "conc: G10 starts after G4 ended (D132): G4 end $g4End, G10 start $g10Start"
    Assert-That ((Read-Log (Join-Path $root 'logs-conc\mirror.log')) -match '1 files: 1 written') 'conc: mirror.log summary'
    if ($mirrorDst) {   # untracked file with a shebang: executable in the mirror (the exec bit is not drvfs's 0777)
        & $wsl.Source -e test -x "$mirrorDst/scripts/build-linux.sh"
        Assert-That ($LASTEXITCODE -eq 0) 'conc: mirrored shebang script is executable'
    }
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $r = Invoke-Gates ($concArgs + @('-LogDir', (Join-Path $root 'logs-serial'), '-Serial'))
    $serialSeconds = $watch.Elapsed.TotalSeconds
    Assert-That ($r.Rc -eq 0 -and $r.Out -match '(?m)^ALL PASS$') "serial: rc 0 + ALL PASS: $($r.Out)"
    Assert-That ($serialSeconds -ge 24) "serial: wall $([int]$serialSeconds)s, want >= 24 s"
    Assert-That ($concurrentSeconds -le $serialSeconds - 5) "conc: G3 + G4 overlap: wall $([int]$concurrentSeconds)s vs serial $([int]$serialSeconds)s, want >= 5 s less"
    Assert-That ((Read-Log (Join-Path $root 'logs-serial\mirror.log')) -match '1 files: 0 written, 1 unchanged') 'serial: mirror kept between runs (unchanged)'
    # 9. -MirrorOnly (scripts/phase_end.ps1, T1.4): prints the mirror path (same as the gates used), runs no gate.
    $r = Invoke-Gates @('-MirrorOnly', '-Worktree', $conc, '-LogDir', (Join-Path $root 'logs-mironly'))
    $lastLine = @($r.Out -split "`n" | Where-Object { $_.Trim() }) | Select-Object -Last 1
    Assert-That ($r.Rc -eq 0 -and $lastLine -eq $mirrorDst) "mirror-only: rc 0 + the mirror path ($mirrorDst): $($r.Out)"
    Assert-That (!(Test-Path -LiteralPath (Join-Path $root 'logs-mironly\G1-build.log')) -and $r.Out -notmatch 'ALL PASS|PASS ') 'mirror-only: no gate ran'
    Assert-That ((Read-Log (Join-Path $root 'logs-mironly\mirror.log')) -match '1 files: 0 written, 1 unchanged') 'mirror-only: mirror.log, unchanged tree'
    # Remove this stub's mirror (path shape checked first: only ~/tmp/crux-gates/conc-<hash>).
    if ($mirrorDst -match '^(/\S+/tmp/crux-gates/conc-[0-9a-f]{8})/src$') { & $wsl.Source -e rm -rf -- $Matches[1] }

    # 10. A timed-out Linux gate leaves no Linux process behind (D190): the stub G4 suite starts a child sleeping 3219 s
    #     that ignores SIGHUP (nohup: Process.Kill on wsl.exe alone only hangs up the session, so a plain child dies anyway
    #     while a real ninja / ctest worker that ignores it keeps running);
    #     -TimeoutMin 1 kills the gate; the child (in the setsid group wsl-pg.sh recorded) must be gone, and the id file
    #     removed. Killing wsl.exe alone would leave the sleep running into the next gate.
    $killTree = Join-Path $root 'killg4'
    [void](New-Item -ItemType Directory -Force -Path (Join-Path $killTree 'scripts'))
    & git -C $killTree init -q
    $childPidFile = Join-Path $root 'g4child.pid'
    $childWsl = '/mnt/' + $childPidFile.Substring(0, 1).ToLowerInvariant() + ($childPidFile.Substring(2) -replace '\\', '/')
    [IO.File]::WriteAllText((Join-Path $killTree 'scripts\build-linux.sh'), "#!/usr/bin/env bash`nnohup sleep 3219 >/dev/null 2>&1 &`necho `$! > '$childWsl'`nwait`n")
    $r = Invoke-Gates @('-Gates', 'G4', '-Worktree', $killTree, '-LogDir', (Join-Path $root 'logs-killg4'), '-TimeoutMin', '1')
    Assert-That ($r.Rc -ne 0 -and $r.Out -match 'G4 linux: FAIL timeout after 1 min') "timeout: G4 reported as timed out: $($r.Out)"
    $childPid = "$(@(Get-Content -LiteralPath $childPidFile -ErrorAction SilentlyContinue) | Select-Object -First 1)".Trim()
    Assert-That ($childPid -match '^[0-9]+$') "timeout: the stub G4 suite started its child (pid file '$childPid')"
    if ($childPid -match '^[0-9]+$') {
        & $wsl.Source -e bash -c "kill -0 $childPid 2>/dev/null"
        $alive = ($LASTEXITCODE -eq 0)
        if ($alive) { & $wsl.Source -e bash -c "kill -KILL $childPid" }   # the test's own child: clean up before failing
        Assert-That (!$alive) "timeout: the Linux child (pid $childPid) of the timed-out G4 is gone"
    }
    Assert-That (@(Get-ChildItem -LiteralPath (Join-Path $root 'logs-killg4') -Filter '*.pgid' -ErrorAction SilentlyContinue).Count -eq 0) 'timeout: no group id file left behind'
    $killLog = Read-Log (Join-Path $root 'logs-killg4\G4-linux.log')
    $killDst = if ($killLog -match '(/\S+/tmp/crux-gates/killg4-[0-9a-f]{8})/src') { $Matches[1] } else { '' }
    if ($killDst) { & $wsl.Source -e rm -rf -- $killDst }
}

Remove-Item -LiteralPath $root -Recurse -Force
if ($problems) {
    $problems | ForEach-Object { Write-Output "FAIL: $_" }
    Write-Output "test_gates: $($problems.Count) of $checks checks failed"
    exit 1
}
Write-Output "test_gates: $checks checks passed"
exit 0
