<#
Machine-wide heavy-gate slots (dev tooling, never ships; gate-speed-t1.md `### T2`, D-T2.5). Dot-sourced by
scripts/gates.ps1: G3 (full ctest) and full G8 (clang-tidy over every source) each hold one slot while they run,
so lanes sharing the host take turns instead of running two core-wide suites at once (each then ran ~2x slower and
load-sensitive tests flaked).

A slot is the file <dir>\heavy-<i>.lock opened with no write sharing: the open handle is the lock, so a crashed or
killed holder frees its slot when its process ends (stale-lock recovery by the OS; nothing to clean up). The holder
writes pid / gate / label / start time into the file for the waiting message.
  dir    CRUX_GATE_LOCK_DIR, else C:\repos\tmp\gate-locks
  slots  -Slots, else CRUX_HEAVY_GATE_SLOTS, else 1 (2 lets two heavy gates overlap)
  wait   -WaitMin, else CRUX_HEAVY_GATE_WAIT_MIN, else 90; on timeout the gate runs anyway and its line says
         CONTENDED (a bounded wait: a wedged holder never blocks a lane forever)
#>

function Get-HeavyGateSetting([string]$Name, [double]$Given, [double]$Default) {
    if ($Given -gt 0) { return $Given }
    $value = [Environment]::GetEnvironmentVariable($Name)
    if ($value) {
        $parsed = 0.0
        if (![double]::TryParse($value, [Globalization.NumberStyles]::Float, [Globalization.CultureInfo]::InvariantCulture, [ref]$parsed) -or $parsed -le 0) {
            throw "${Name}=${value}: want a number > 0"
        }
        return $parsed
    }
    return $Default
}

function Get-HeavyGateOwner([string]$Dir, [int]$Slots) {
    $owners = @()
    for ($i = 0; $i -lt $Slots; $i++) {
        try {
            $stream = [IO.File]::Open((Join-Path $Dir "heavy-$i.lock"), 'Open', 'Read', 'ReadWrite')
            try { $owners += ([IO.StreamReader]::new($stream)).ReadToEnd().Trim() } finally { $stream.Dispose() }
        }
        catch { $owners += '?' }
    }
    return ($owners -join '; ')
}

# Returns @{ Stream; Slot; Waited (s); Contended (bool) }. Stream $null = no slot (timed out); Exit-HeavyGateLock
# accepts either. -Say prints the one waiting line (default: this process's stdout).
function Enter-HeavyGateLock {
    param([string]$Gate, [string]$Label, [int]$Slots = 0, [double]$WaitMin = 0, [scriptblock]$Say)
    $dir = if ($env:CRUX_GATE_LOCK_DIR) { $env:CRUX_GATE_LOCK_DIR } else { 'C:\repos\tmp\gate-locks' }
    [void](New-Item -ItemType Directory -Force -Path $dir)
    $count = [int](Get-HeavyGateSetting 'CRUX_HEAVY_GATE_SLOTS' $Slots 1)
    $limit = Get-HeavyGateSetting 'CRUX_HEAVY_GATE_WAIT_MIN' $WaitMin 90
    if (!$Say) { $Say = { param($text) [Console]::Out.WriteLine($text) } }
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $said = $false
    # On Unix .NET maps every non-None share to a shared lock. An exclusive
    # holder also blocks owner reads, so Get-HeavyGateOwner reports '?' there.
    $share = if ([Environment]::OSVersion.Platform -eq [PlatformID]::Win32NT) {
        [IO.FileShare]::Read
    } else {
        [IO.FileShare]::None
    }
    while ($true) {
        for ($i = 0; $i -lt $count; $i++) {
            $stream = $null
            try { $stream = [IO.File]::Open((Join-Path $dir "heavy-$i.lock"), 'OpenOrCreate', 'ReadWrite', $share) }
            catch [IO.IOException] { continue }   # held by another gate
            $stream.SetLength(0)
            $owner = [Text.Encoding]::UTF8.GetBytes("pid=$PID gate=$Gate label=$Label since=$([DateTime]::Now.ToString('s'))")
            $stream.Write($owner, 0, $owner.Length)
            $stream.Flush()
            return @{ Stream = $stream; Slot = $i; Waited = $watch.Elapsed.TotalSeconds; Contended = $false }
        }
        if ($watch.Elapsed.TotalMinutes -ge $limit) {
            & $Say "heavy-gate: $Gate gave up waiting after $limit min, running CONTENDED (held: $(Get-HeavyGateOwner $dir $count))"
            return @{ Stream = $null; Slot = -1; Waited = $watch.Elapsed.TotalSeconds; Contended = $true }
        }
        if (!$said) {
            & $Say "heavy-gate: $Gate waiting for a heavy-gate slot ($count max; held: $(Get-HeavyGateOwner $dir $count))"
            $said = $true
        }
        Start-Sleep -Milliseconds 1000
    }
}

function Exit-HeavyGateLock($Lock) {
    if ($Lock -and $Lock.Stream) { $Lock.Stream.Dispose(); $Lock.Stream = $null }
}

# Text for the gate's summary line: '' when the slot came at once.
function Get-HeavyGateNote($Lock) {
    if (!$Lock) { return '' }
    if ($Lock.Contended) { return "; CONTENDED (no heavy-gate slot after $([int][Math]::Round($Lock.Waited))s)" }
    if ($Lock.Waited -ge 2) { return "; waited $([int][Math]::Round($Lock.Waited))s for a heavy-gate slot" }
    return ''
}
