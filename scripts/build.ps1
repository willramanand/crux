param(
    [ValidateSet('Debug','Release')][string]$Configuration = 'Debug',
    [string]$PythonExecutable,
    [string]$BuildDirectory,
    [switch]$SkipTests
)
$ErrorActionPreference = 'Stop'
$repoPath = Split-Path -Parent $PSScriptRoot
$vswherePath = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (!(Test-Path -LiteralPath $vswherePath)) { throw 'Install Visual Studio C++ Build Tools and the Windows SDK.' }
$installationPath = & $vswherePath -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$installationPath) { throw 'Visual Studio C++ x64 tools were not found.' }
$vcvarsPath = Join-Path $installationPath 'VC\Auxiliary\Build\vcvars64.bat'
$environmentLines = & $env:ComSpec /d /c ('"{0}" >nul && set' -f $vcvarsPath)
if ($LASTEXITCODE -ne 0) { throw 'Failed to initialize the Visual Studio toolchain.' }
foreach ($line in $environmentLines) {
    if ($line -match '^([^=]+)=(.*)$') { Set-Item -LiteralPath "Env:$($Matches[1])" -Value $Matches[2] }
}
$clangPath = Join-Path $env:ProgramFiles 'LLVM\bin\clang++.exe'
if (!(Test-Path -LiteralPath $clangPath)) { throw 'Install LLVM 23.1.1 or configure CMake manually with its clang++ path.' }
$pythonOptions = @()
if ($PythonExecutable) { $pythonOptions += "-DPython3_EXECUTABLE=$PythonExecutable" }
else {
    $localPython = Get-ChildItem -Path "$env:USERPROFILE\AppData\Local\Programs\Python\Python*\python.exe","$env:LOCALAPPDATA\Programs\Python\Python*\python.exe" -ErrorAction SilentlyContinue | Sort-Object FullName -Descending | Select-Object -First 1
    if ($localPython) { $pythonOptions += "-DPython3_EXECUTABLE=$($localPython.FullName)" }
}
$buildPath = Join-Path $repoPath ('build' + $(if ($Configuration -eq 'Release') {'-release'} else {''}))
if ($BuildDirectory) { $buildPath = $BuildDirectory }
& cmake -S $repoPath -B $buildPath -G Ninja "-DCMAKE_CXX_COMPILER=$clangPath" "-DCMAKE_BUILD_TYPE=$Configuration" @pythonOptions
if ($LASTEXITCODE -ne 0) { throw 'CMake configuration failed.' }
& cmake --build $buildPath
if ($LASTEXITCODE -ne 0) { throw 'Compiler build failed.' }
if (!$SkipTests) {
    & ctest --test-dir $buildPath --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw 'Conformance tests failed.' }
}
