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

Remove-Item -LiteralPath $root -Recurse -Force
if ($problems) {
    $problems | ForEach-Object { Write-Output "FAIL: $_" }
    Write-Output "test_gates: $($problems.Count) of $checks checks failed"
    exit 1
}
Write-Output "test_gates: $checks checks passed"
exit 0
