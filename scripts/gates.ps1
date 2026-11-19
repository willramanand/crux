<#
Compact gate runner (dev tooling, never ships). One summary line per gate on stdout, full output in log files.

  pwsh -NoProfile -File scripts/gates.ps1 [-Gates G1,G8,G2,G7] [-Worktree <path>] [-BuildDir <dir>]
                                           [-LogDir <dir>] [-SnapshotRef <dir>] [-TimeoutMin <n>]
                                           [-GateEnv G5:CRUX_INTERNAL_SINK_CHECK=1,NAME=VALUE]

Needs PowerShell 7+ (`pwsh`); Windows PowerShell 5 exits 2 with a message.
-GateEnv: environment for the gate processes only (never this shell). `G<n>:NAME=VALUE` applies to that gate,
`NAME=VALUE` to every gate; comma-separated under -File (so values cannot hold commas). The names are also
appended to WSLENV, so the WSL gates (G4, G10) see them inside Linux too. Example: the G5 snapshot with the
sink + count check: -Gates G5 -GateEnv G5:CRUX_INTERNAL_SINK_CHECK=1.

Gates (commands as in docs/architecture/fast-builds-p1b-plan.md "Gates" and .githooks/pre-push):
  G1 build             scripts/build.ps1 -SkipTests (Win Debug configure + build)
  G2 fast-ctest        ctest -C Fast -L fast -j 4 --no-tests=error
  G3 full-ctest        ctest (everything, Win Debug tip)
  G4 linux             wsl bash scripts/build-linux.sh (Linux Debug build + ctest)
  G5 ir-snapshot       ir_snapshot.py snapshot <BuildDir>\cruxc.exe <SnapshotRef's sibling "corpus"> + diff vs -SnapshotRef
  G6 lowering-escapes  scripts/check_lowering_escapes.py
  G7 perf-gate         ctest -C Fast -L ^perf-gate$ --no-tests=error
  G8 check-cpp         scripts/check-cpp.ps1 -RequireCommitted (format + tidy)
  G10 tsan             wsl bash scripts/build-linux.sh --tsan (Linux TSan build + whole ctest suite)
Default = exit gate: G1 G8 G2 G7. G3 G4 G5 G6 G10 only when asked. Gates run in the fixed order G1 G8 G2 G7 G3 G6 G4 G10 G5;
a failed G1 skips the rest. Each command runs in its own process (killed on -TimeoutMin, only the process started
here); no prompts. Exit code 0 only if every requested gate passed.
#>
param(
    [string[]]$Gates = @('G1', 'G8', 'G2', 'G7'),
    [string]$Worktree,
    [string]$BuildDir,
    [string]$LogDir,
    [string]$SnapshotRef,
    [int]$TimeoutMin = 60,
    [string[]]$GateEnv = @()
)
$ErrorActionPreference = 'Stop'
# Invoke-Step needs .NET Core (ProcessStartInfo.ArgumentList, Process.Kill(bool)); under Windows PowerShell 5
# those fail mid-gate with an unrelated-looking error, so refuse up front.
if ($PSVersionTable.PSVersion.Major -lt 7) {
    [Console]::Error.WriteLine("gates: needs PowerShell 7+ (pwsh), this is $($PSVersionTable.PSEdition) $($PSVersionTable.PSVersion); run: pwsh -NoProfile -File scripts/gates.ps1 ...")
    exit 2
}

# `-File gates.ps1 -Gates G1,G2` passes one string "G1,G2"; split every element.
$requested = @($Gates | ForEach-Object { $_ -split '[,\s]+' } | Where-Object { $_ } | ForEach-Object { $_.ToUpperInvariant() })
$order = @('G1', 'G8', 'G2', 'G7', 'G3', 'G6', 'G4', 'G10', 'G5')
$names = @{ G1 = 'build'; G2 = 'fast-ctest'; G3 = 'full-ctest'; G4 = 'linux'; G5 = 'ir-snapshot'; G6 = 'lowering-escapes'; G7 = 'perf-gate'; G8 = 'check-cpp'; G10 = 'tsan' }
foreach ($gate in $requested) {
    if ($order -notcontains $gate) { [Console]::Error.WriteLine("gates: unknown gate '$gate' (known: G1..G8, G10)"); exit 2 }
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

# Runs one command in its own process (stdin closed, stdout + stderr captured), appends the output to $Log.
# Returns @{ Rc; Text; TimedOut }. On timeout kills the process it started (and its children), never anything else.
function Invoke-Step([string]$Exe, [string[]]$ArgList, [string]$Log, [string]$WorkDir) {
    $start = [Diagnostics.ProcessStartInfo]::new($Exe)
    foreach ($argument in $ArgList) { $start.ArgumentList.Add($argument) }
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
    $outTask = $process.StandardOutput.ReadToEndAsync()
    $errTask = $process.StandardError.ReadToEndAsync()
    $timedOut = $false
    if (!$process.WaitForExit($TimeoutMin * 60000)) {
        $timedOut = $true
        try { $process.Kill($true) } catch { }
    }
    $process.WaitForExit()
    $text = $outTask.Result
    if ($errTask.Result) { $text += "`n--- stderr ---`n" + $errTask.Result }
    if ($timedOut) { $text += "`n--- killed after $TimeoutMin min ---`n" }
    [IO.File]::AppendAllText($Log, "`$ $Exe $($ArgList -join ' ')`n$text`n--- rc $($process.ExitCode) ---`n", [Text.UTF8Encoding]::new($false))
    return @{ Rc = $process.ExitCode; Text = $text; TimedOut = $timedOut }
}

# ctest summary -> counts string; failing test names (max 5) on failure.
function Get-CtestCounts($Step) {
    $text = $Step.Text
    if ($Step.TimedOut) { return "timeout after $TimeoutMin min" }
    if ($text -match '(\d+)% tests passed, (\d+) tests? failed out of (\d+)') {
        $failed = [int]$Matches[2]; $total = [int]$Matches[3]
        if ($failed -eq 0) { return "$total/$total tests" }
        $failedNames = @([regex]::Matches($text, '(?m)^\s*\d+\s+-\s+(\S+)\s+\(') | ForEach-Object { $_.Groups[1].Value })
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

# Each gate: returns @{ Ok; Counts } and appends its output to $log.
function Invoke-Gate([string]$Gate, [string]$log) {
    $ctest = { Get-ToolPath 'ctest' }
    switch ($Gate) {
        'G1' {
            $arguments = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $scripts 'build.ps1'), '-SkipTests')
            if ($BuildDir -ne [IO.Path]::GetFullPath($defaultBuild)) { $arguments += @('-BuildDirectory', $BuildDir) }
            $step = Invoke-Step (Get-ToolPath 'powershell') $arguments $log $Worktree
            $counts = ''
            if ($step.TimedOut) { $counts = "timeout after $TimeoutMin min" }
            elseif ($step.Rc -ne 0) { $counts = "rc=$($step.Rc) $(Get-LastLine $step.Text)" }
            else {
                $steps = [regex]::Matches($step.Text, '\[(\d+)/(\d+)\]')
                if ($steps.Count) { $counts = "$($steps[$steps.Count - 1].Groups[2].Value) steps" }
                elseif ($step.Text -match 'no work to do') { $counts = 'no-op' }
            }
            return @{ Ok = ($step.Rc -eq 0); Counts = $counts }
        }
        'G8' {
            $arguments = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $scripts 'check-cpp.ps1'), '-RequireCommitted', '-BuildDirectory', $BuildDir)
            $step = Invoke-Step (Get-ToolPath 'powershell') $arguments $log $Worktree
            if ($step.Rc -eq 0) { return @{ Ok = $true; Counts = "$([regex]::Matches($step.Text, '(?m)^Checking ').Count) files" } }
            $why = if ($step.TimedOut) { "timeout after $TimeoutMin min" } else { "rc=$($step.Rc) $(Get-LastLine $step.Text)" }
            return @{ Ok = $false; Counts = $why }
        }
        'G2' {
            $step = Invoke-Step (& $ctest) @('--test-dir', $BuildDir, '-C', 'Fast', '-L', 'fast', '-j', '4', '--no-tests=error', '--output-on-failure') $log $Worktree
            return @{ Ok = ($step.Rc -eq 0); Counts = (Get-CtestCounts $step) }
        }
        'G7' {
            $step = Invoke-Step (& $ctest) @('--test-dir', $BuildDir, '-C', 'Fast', '-L', '^perf-gate$', '--no-tests=error', '--output-on-failure') $log $Worktree
            return @{ Ok = ($step.Rc -eq 0); Counts = (Get-CtestCounts $step) }
        }
        'G3' {
            $step = Invoke-Step (& $ctest) @('--test-dir', $BuildDir, '--output-on-failure') $log $Worktree
            return @{ Ok = ($step.Rc -eq 0); Counts = (Get-CtestCounts $step) }
        }
        'G4' {
            $step = Invoke-Step (Get-ToolPath 'wsl') @('-e', 'bash', ((Get-WslPath $scripts) + '/build-linux.sh')) $log $Worktree
            return @{ Ok = ($step.Rc -eq 0); Counts = (Get-CtestCounts $step) }
        }
        'G10' {
            $step = Invoke-Step (Get-ToolPath 'wsl') @('-e', 'bash', ((Get-WslPath $scripts) + '/build-linux.sh'), '--tsan') $log $Worktree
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

$failed = @()
$skipped = @()
foreach ($gate in $selected) {
    $label = "$gate $($names[$gate])"
    if ($failed -contains 'G1') {
        $skipped += $gate
        Write-Output "${label}: SKIP (G1 failed) (0s) log=-"
        continue
    }
    $log = Join-Path $LogDir "$gate-$($names[$gate]).log"
    if (Test-Path -LiteralPath $log) { Remove-Item -LiteralPath $log -Force }
    $script:stepEnvironment = [ordered]@{}
    foreach ($scope in @('*', $gate)) {
        if ($gateEnvironment.ContainsKey($scope)) { foreach ($name in $gateEnvironment[$scope].Keys) { $script:stepEnvironment[$name] = $gateEnvironment[$scope][$name] } }
    }
    if ($script:stepEnvironment.Count) {
        $shown = ($script:stepEnvironment.Keys | ForEach-Object { "$_=$($script:stepEnvironment[$_])" }) -join ' '
        [IO.File]::AppendAllText($log, "env: $shown`n", [Text.UTF8Encoding]::new($false))
    }
    $watch = [Diagnostics.Stopwatch]::StartNew()
    try { $result = Invoke-Gate $gate $log }
    catch {
        $result = @{ Ok = $false; Counts = "error: $($_.Exception.Message)" }
        [IO.File]::AppendAllText($log, "error: $($_.Exception.Message)`n", [Text.UTF8Encoding]::new($false))
    }
    $seconds = [int][Math]::Round($watch.Elapsed.TotalSeconds)
    $verdict = if ($result.Ok) { 'PASS' } else { 'FAIL' }
    if (!$result.Ok) { $failed += $gate }
    Write-Output ("${label}: $verdict $($result.Counts) (${seconds}s) log=$log").Replace('  ', ' ')
}
if ($failed) {
    $tail = if ($skipped) { " (skipped $($skipped -join ','))" } else { '' }
    Write-Output "FAIL: $($failed -join ',')$tail"
    exit 1
}
Write-Output 'ALL PASS'
exit 0
