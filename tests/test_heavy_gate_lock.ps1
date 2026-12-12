# scripts/heavy_gate_lock.ps1 (T2 D-T2.5): two concurrent holders serialize with 1 slot, overlap with 2,
# a bounded wait ends CONTENDED, and a killed holder frees its slot. Pester-free; separate pwsh processes.
# Usage: pwsh -NoProfile -File tests/test_heavy_gate_lock.ps1 <work dir>
param([Parameter(Mandatory)][string]$Work)
$ErrorActionPreference = 'Stop'
$lockScript = Join-Path (Split-Path -Parent $PSScriptRoot) 'scripts/heavy_gate_lock.ps1'
$pwsh = (Get-Process -Id $PID).Path
if (Test-Path -LiteralPath $Work) { Remove-Item -LiteralPath $Work -Recurse -Force }
[void](New-Item -ItemType Directory -Force -Path $Work)
$failures = 0
function Assert-True([bool]$ok, [string]$what) {
    if ($ok) { Write-Host "ok   $what" } else { Write-Host "FAIL $what"; $script:failures++ }
}

# One holder process: take a slot, log enter / leave times (ms since epoch), hold for $HoldMs.
$holder = @'
param($LockScript, $Log, $HoldMs, $Slots, $WaitMin)
$ErrorActionPreference = 'Stop'
. $LockScript
$lock = Enter-HeavyGateLock -Gate 'GT' -Label 'test' -Slots $Slots -WaitMin $WaitMin -Say { param($t) Add-Content -LiteralPath "$Log.say" $t }
$t0 = [DateTimeOffset]::Now.ToUnixTimeMilliseconds()
Start-Sleep -Milliseconds $HoldMs
$t1 = [DateTimeOffset]::Now.ToUnixTimeMilliseconds()
Set-Content -LiteralPath $Log "$t0 $t1 $($lock.Contended)"
Exit-HeavyGateLock $lock
'@
$holderFile = Join-Path $Work 'holder.ps1'
Set-Content -LiteralPath $holderFile $holder

function Start-Holder([string]$Name, [string]$Dir, [int]$HoldMs, [int]$Slots, [double]$WaitMin) {
    $env:CRUX_GATE_LOCK_DIR = $Dir
    $log = Join-Path $Work "$Name.log"
    $arguments = @('-NoProfile', '-File', $holderFile, $lockScript, $log, "$HoldMs", "$Slots", ([string]$WaitMin))
    $options = @{}
    if ($IsWindows) { $options.WindowStyle = 'Hidden' }
    $process = Start-Process -FilePath $pwsh -ArgumentList $arguments -PassThru @options
    return @{ Process = $process; Log = $log }
}
function Read-Holder($Holder) {
    if (!$Holder.Process.WaitForExit(120000)) { $Holder.Process.Kill(); throw "holder $($Holder.Log) hung" }
    $parts = (Get-Content -LiteralPath $Holder.Log -Raw).Trim() -split ' '
    return @{ Enter = [long]$parts[0]; Leave = [long]$parts[1]; Contended = ($parts[2] -eq 'True'); Say = (Test-Path -LiteralPath "$($Holder.Log).say") }
}
function Test-Overlap($a, $b) { return ($a.Enter -lt $b.Leave) -and ($b.Enter -lt $a.Leave) }

# 1 slot: serialized, the second one says it waits (once).
$dir1 = Join-Path $Work 'locks1'
$a = Start-Holder 'one-a' $dir1 3000 1 5
$b = Start-Holder 'one-b' $dir1 3000 1 5
$ra = Read-Holder $a; $rb = Read-Holder $b
Assert-True (!(Test-Overlap $ra $rb)) '1 slot: two holders do not overlap'
Assert-True (!$ra.Contended -and !$rb.Contended) '1 slot: both got the slot'
Assert-True ($ra.Say -xor $rb.Say) '1 slot: exactly one waited and said so'
if ($ra.Say) { Assert-True (@(Get-Content -LiteralPath "$($a.Log).say").Count -eq 1) '1 slot: waiting printed once' }
if ($rb.Say) { Assert-True (@(Get-Content -LiteralPath "$($b.Log).say").Count -eq 1) '1 slot: waiting printed once' }

# 2 slots: both run at once.
$dir2 = Join-Path $Work 'locks2'
$a = Start-Holder 'two-a' $dir2 4000 2 5
$b = Start-Holder 'two-b' $dir2 4000 2 5
$ra = Read-Holder $a; $rb = Read-Holder $b
Assert-True (Test-Overlap $ra $rb) '2 slots: two holders overlap'

# Bounded wait: a 0.05 min (3 s) wait behind a 12 s holder ends CONTENDED and runs anyway.
$dir3 = Join-Path $Work 'locks3'
$a = Start-Holder 'wait-a' $dir3 12000 1 5
Start-Sleep -Milliseconds 2500
$b = Start-Holder 'wait-b' $dir3 100 1 0.05
$rb = Read-Holder $b; $ra = Read-Holder $a
Assert-True $rb.Contended 'timeout: waiter runs CONTENDED'
Assert-True ($rb.Enter -lt $ra.Leave) 'timeout: waiter did not wait for the holder'
$owner = if ($IsWindows) { 'pid=\d+ gate=GT label=test' } else { '\?' }
Assert-True ((Get-Content -Raw -LiteralPath "$($b.Log).say") -match "held: $owner") 'timeout: owner or unavailable marker'

# Stale lock: a killed holder (lock file left behind) frees its slot.
$dir4 = Join-Path $Work 'locks4'
$a = Start-Holder 'stale-a' $dir4 60000 1 5
$deadline = [DateTime]::UtcNow.AddSeconds(30)
while (!(Test-Path -LiteralPath (Join-Path $dir4 'heavy-0.lock')) -and [DateTime]::UtcNow -lt $deadline) { Start-Sleep -Milliseconds 200 }
Start-Sleep -Milliseconds 1500
$a.Process.Kill(); [void]$a.Process.WaitForExit(30000)
Assert-True (Test-Path -LiteralPath (Join-Path $dir4 'heavy-0.lock')) 'stale: lock file left by the killed holder'
$b = Start-Holder 'stale-b' $dir4 100 1 0.2
$rb = Read-Holder $b
Assert-True (!$rb.Contended -and !$rb.Say) 'stale: next holder gets the slot at once'

Remove-Item -LiteralPath $Work -Recurse -Force -ErrorAction SilentlyContinue
if ($failures) { Write-Host "$failures failure(s)"; exit 1 }
Write-Host 'heavy-gate lock: all ok'
exit 0
