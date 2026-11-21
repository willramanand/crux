# Unit test of scripts/gates.ps1 Get-TimeoutScale / ConvertTo-TimeoutScale (Pester-free) and of the
# matching tests/host_timing.py scale_for_busy (gate-speed-t1.md ### G2 load flake, D337).
# Usage: pwsh -NoProfile -File tests/test_gates_timeout_scale.ps1 <python.exe>
param([Parameter(Mandatory)][string]$Python)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$gates = Join-Path $root 'scripts/gates.ps1'

# Load only the two functions (running gates.ps1 would start gates).
$ast = [Management.Automation.Language.Parser]::ParseFile($gates, [ref]$null, [ref]$null)
foreach ($name in 'Get-TimeoutScale', 'ConvertTo-TimeoutScale') {
    $def = $ast.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq $name }, $true)
    if ($def.Count -ne 1) { throw "gates.ps1: expected one function $name, found $($def.Count)" }
    . ([scriptblock]::Create($def[0].Extent.Text))
}

$failures = 0
function Assert-Equal($actual, $expected, [string]$what) {
    if ("$actual" -ne "$expected") { Write-Host "FAIL $what : got '$actual', want '$expected'"; $script:failures++ }
    else { Write-Host "ok   $what = $actual" }
}

# Formula: <= 25 % -> 1, >= 90 % -> 4 (cap: a true hang still fails within 4x the guard), linear between.
$cases = [ordered]@{ '0' = '1'; '25' = '1'; '57.5' = '2.5'; '77' = '3.4'; '90' = '4'; '100' = '4' }
foreach ($busy in $cases.Keys) { Assert-Equal (ConvertTo-TimeoutScale ([double]$busy)) $cases[$busy] "ConvertTo-TimeoutScale $busy" }
Assert-Equal (ConvertTo-TimeoutScale $null) '1' 'ConvertTo-TimeoutScale no reading'

# Sampling: functions shadow the cmdlets inside this script's scope.
function Get-Counter { [pscustomobject]@{ CounterSamples = @(@{ CookedValue = 80 }, @{ CookedValue = 100 }, @{ CookedValue = 90 }) } }
Assert-Equal (Get-TimeoutScale) '4' 'Get-TimeoutScale counter avg 90'
function Get-Counter { throw 'no counter' }
function Get-CimInstance { @([pscustomobject]@{ LoadPercentage = 50 }, [pscustomobject]@{ LoadPercentage = 65 }) }
Assert-Equal (Get-TimeoutScale) '2.5' 'Get-TimeoutScale CIM fallback avg 57.5'
function Get-CimInstance { throw 'no CIM' }
Assert-Equal (Get-TimeoutScale) '1' 'Get-TimeoutScale no reading'

# host_timing.py: same formula; per-process sample never lowers the env scale; bad env refused.
$tests = $PSScriptRoot
$probe = "import sys; sys.path.insert(0, sys.argv[1]); import host_timing as h; print(' '.join(str(h.scale_for_busy(b)) for b in (0, 25, 57.5, 77, 90, 100)), h.SCALE >= 3.5, h.SCALE <= max(3.5, h.MAX_SCALE))"
$env:CRUX_TEST_TIMEOUT_SCALE = '3.5'
$out = & $Python -I -c $probe $tests
Assert-Equal $out '1.0 1.0 2.5 3.4 4.0 4.0 True True' 'host_timing scale_for_busy + SCALE vs env'
$env:CRUX_TEST_TIMEOUT_SCALE = '0.5'
& $Python -I -c $probe $tests 2>$null | Out-Null
Assert-Equal ($LASTEXITCODE -ne 0) 'True' 'host_timing refuses scale < 1'
Remove-Item Env:CRUX_TEST_TIMEOUT_SCALE

if ($failures) { Write-Host "$failures failure(s)"; exit 1 }
Write-Host 'all pass'
