param(
    [string]$BuildDirectory,
    [switch]$FixFormat,
    [switch]$RequireCommitted,
    [string]$ChangedSince,
    [int]$Jobs
)
$ErrorActionPreference = 'Stop'
$repoPath = Split-Path -Parent $PSScriptRoot
$pythonPath = Get-ChildItem -Path "$env:USERPROFILE\AppData\Local\Programs\Python\Python*\python.exe","$env:LOCALAPPDATA\Programs\Python\Python*\python.exe" -ErrorAction SilentlyContinue | Sort-Object FullName -Descending | Select-Object -First 1
if (!$pythonPath) { throw 'Python 3 is required for the C++ quality checks.' }
$arguments = @((Join-Path $PSScriptRoot 'check_cpp.py'))
if ($BuildDirectory) { $arguments += @('--build-dir', $BuildDirectory) }
if ($RequireCommitted) { $arguments += '--require-committed' }
if ($FixFormat) { $arguments += '--fix-format' }
if ($ChangedSince) { $arguments += @('--changed-since', $ChangedSince) }
if ($Jobs -gt 0) { $arguments += @('--jobs', "$Jobs") }
& $pythonPath.FullName @arguments
if ($LASTEXITCODE -ne 0) { throw 'C++ quality checks failed.' }
