# The suite: tools/suite.py chooses what to run, says why, and shows each job as a row in the progress window
# (docs/architecture/test-lanes.md). Exits with the code of the first one that failed, or 0.
#   powershell -File tools/visible_tests.ps1 [-Build release|debug] [-Lanes N] [-Arguments --times]
param(
    [ValidateSet("release", "debug")] [string]$Build = "release",
    [int]$Lanes = 0,
    [string]$Arguments = ""
)

python -I -B (Join-Path $PSScriptRoot "suite.py") --build $Build --lanes $Lanes "--arguments=$Arguments"
exit $LASTEXITCODE
