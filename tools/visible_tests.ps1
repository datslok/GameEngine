# Builds tests.exe, then runs it, each a row in the progress window (docs/architecture/progress-window.md), prints what
# they wrote and exits with the code of the one that failed, or 0.
# Side by side (tools/cpp_tests.py), unless tests.exe is given arguments of its own.
#   powershell -File tools/visible_tests.ps1 [-Build release|debug] [-Lanes N] [-Arguments --times]
param(
    [ValidateSet("release", "debug")] [string]$Build = "release",
    [int]$Lanes = 0,
    [string]$Arguments = ""
)

$env:PATH = "C:\msys64\ucrt64\bin;C:\msys64\usr\bin;" + $env:PATH
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root
$folder = if ($Build -eq "release") { "build/release" } else { "build" }

python -I tools/run.py --name "Build tests ($Build)" -- make "BUILD=$Build" tests
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

$program = Join-Path $root "$folder/tests.exe"
$testArguments = @($Arguments -split " " | Where-Object { $_ -ne "" })
if ($testArguments.Count -gt 0) {
    python -I tools/run.py --name "Tests ($Build, one by one)" -- $program @testArguments
} else {
    $laneArguments = if ($Lanes -gt 0) { @("--lanes", $Lanes) } else { @() }
    python -I tools/run.py --name "Tests ($Build)" -- python -I -B tools/cpp_tests.py $program @laneArguments
}
exit $LASTEXITCODE
