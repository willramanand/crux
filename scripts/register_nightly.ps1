<#
Registers the Crux nightly run (scripts/nightly.ps1; docs/architecture/gate-speed-t1.md `### Nightly`) as the Windows
Task Scheduler task "CruxNightly": daily at 02:00 local, current user (runs only while logged on, no stored password),
also on battery, catches up a missed start, 6 h scheduler limit (nightly.ps1 caps itself at 5 h).
Idempotent: an existing task is updated in place. -Unregister removes it (no error if absent).

  pwsh -NoProfile -File scripts/register_nightly.ps1 [-Repo <dir>] [-At 02:00] [-TaskName CruxNightly] [-Unregister]

-Repo: the checkout whose scripts/nightly.ps1 the task runs (default: the main tree of this script's repo, so a
worktree copy of this script still registers the main tree's runner).
#>
param(
    [string]$Repo,
    [string]$At = '02:00',
    [string]$TaskName = 'CruxNightly',
    [switch]$Unregister
)
$ErrorActionPreference = 'Stop'

$existing = Get-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
if ($Unregister) {
    if ($existing) {
        Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false
        Write-Output "register_nightly: removed task $TaskName"
    }
    else { Write-Output "register_nightly: no task $TaskName" }
    exit 0
}

if (!$Repo) {
    $commonDir = "$(& git -C $PSScriptRoot rev-parse --path-format=absolute --git-common-dir 2>$null)".Trim()
    if ($LASTEXITCODE -ne 0 -or !$commonDir) { throw "$PSScriptRoot is not in a git checkout; pass -Repo" }
    $Repo = Split-Path -Parent $commonDir
}
$Repo = [IO.Path]::GetFullPath($Repo).TrimEnd('\', '/')
$runner = Join-Path $Repo 'scripts\nightly.ps1'
if (!(Test-Path -LiteralPath $runner)) { throw "no $runner (merge the nightly runner into that checkout first)" }
$pwsh = (Get-Command 'pwsh' -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source

$action = New-ScheduledTaskAction -Execute $pwsh -Argument "-NoProfile -ExecutionPolicy Bypass -File `"$runner`"" -WorkingDirectory $Repo
$trigger = New-ScheduledTaskTrigger -Daily -At ([DateTime]::ParseExact($At, 'HH:mm', [Globalization.CultureInfo]::InvariantCulture))
$user = [Security.Principal.WindowsIdentity]::GetCurrent().Name
$principal = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Limited
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable `
    -ExecutionTimeLimit (New-TimeSpan -Hours 6) -MultipleInstances IgnoreNew
$description = "Crux nightly full run (report only): $runner; summary in C:\repos\tmp\nightly\latest.md"

if ($existing) {
    [void](Set-ScheduledTask -TaskName $TaskName -Action $action -Trigger $trigger -Principal $principal -Settings $settings)
    $task = Get-ScheduledTask -TaskName $TaskName
    $task.Description = $description
    [void]($task | Set-ScheduledTask)
    Write-Output "register_nightly: updated task $TaskName (daily $At, $user): $pwsh -File $runner"
}
else {
    [void](Register-ScheduledTask -TaskName $TaskName -Action $action -Trigger $trigger -Principal $principal -Settings $settings -Description $description)
    Write-Output "register_nightly: registered task $TaskName (daily $At, $user): $pwsh -File $runner"
}
exit 0
