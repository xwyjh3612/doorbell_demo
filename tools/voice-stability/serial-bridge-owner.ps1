param(
    [ValidateRange(1, 65535)][int]$HttpPort = 18892,
    [ValidatePattern('^COM[1-9][0-9]*$')][string]$SerialPort = 'COM13',
    [int]$ExpectedProcessId,
    [switch]$Release
)
$ErrorActionPreference = 'Stop'

function Get-LoopbackListener {
    Get-NetTCPConnection -LocalAddress '127.0.0.1' -LocalPort $HttpPort -State Listen -ErrorAction SilentlyContinue
}

$listeners = @(Get-LoopbackListener)
if ($listeners.Count -ne 1) { throw "Expected one serial bridge on loopback port $HttpPort." }
$ownerId = $listeners[0].OwningProcess
$owner = Get-CimInstance Win32_Process -Filter "ProcessId = $ownerId"
$pattern = '(?:^|[\s"/\\])tests[/\\]android[/\\]esp32-call-console\.py"?\s+--port ' +
    [regex]::Escape($SerialPort) + '\s+--serial-number ([a-zA-Z0-9_-]+)\s+--http-port ' + $HttpPort + '\s*$'
$match = [regex]::Match([string]$owner.CommandLine, $pattern)
if ($owner.Name -ne 'python.exe' -or !$match.Success) { throw "Port $HttpPort does not belong to the expected $SerialPort bridge." }
if (!$Release) {
    [pscustomobject]@{ ProcessId = $ownerId; SerialNumber = $match.Groups[1].Value }
    return
}
if (!$ExpectedProcessId -or $ExpectedProcessId -ne $ownerId) {
    throw 'Serial bridge changed after preflight. No process was stopped.'
}

# A Windows Python launcher may exit automatically with its worker. Close the
# actual listener only; the launcher neither owns the socket nor the COM port.
$process = Get-Process -Id $ownerId
$null = $process.Handle
if ($process.StartTime -ne $owner.CreationDate) {
    # CIM timestamps can be rounded to microseconds.
    if ([Math]::Abs(($process.StartTime - $owner.CreationDate).TotalMilliseconds) -ge 1) {
        throw 'Serial bridge process was replaced. No process was stopped.'
    }
}
try {
    if (!$process.HasExited) { Stop-Process -InputObject $process }
} catch {
    if (!$process.HasExited) { throw }
}
if (!$process.WaitForExit(8000) -or @(Get-LoopbackListener).Count) {
    throw "The $SerialPort bridge has not released port $HttpPort. Flash was not started."
}
