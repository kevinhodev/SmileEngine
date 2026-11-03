param(
    [ValidateSet('sun', 'local', 'main')][string]$Pass = 'local',
    [switch]$Scale1M
)

# A scoped execution requirement, not a change to the user's power plan.
if (-not ('SmilePhase7Power' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class SmilePhase7Power {
    [DllImport("kernel32.dll", SetLastError=true)]
    public static extern uint SetThreadExecutionState(uint flags);
}
'@
}
$previousState = [SmilePhase7Power]::SetThreadExecutionState([uint32]2147483649)
if ($previousState -eq 0) { throw 'Windows refused the temporary system-availability request.' }
try {
    $validationScript = Join-Path $PSScriptRoot "gpu-driven-phase7-$Pass-validation.mjs"
    $validationArguments = @()
    if ($Scale1M) { $validationArguments += '--1m' }
    & node $validationScript @validationArguments
    $validationExitCode = $LASTEXITCODE
} finally {
    [void][SmilePhase7Power]::SetThreadExecutionState($previousState)
}
exit $validationExitCode
