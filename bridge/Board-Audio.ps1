# Run with the bridge and other serial monitors closed.
param(
    [Parameter(Mandatory)][ValidatePattern('^COM[1-9][0-9]*$')][string]$Port,
    [ValidateSet('Status','Enable','Mute')][string]$Action = 'Status'
)
$ErrorActionPreference = 'Stop'
$serial = [IO.Ports.SerialPort]::new($Port,115200,'None',8,'One')
$serial.DtrEnable = $false
$serial.RtsEnable = $false
$serial.ReadTimeout = 350
$serial.WriteTimeout = 1000
$command = @{Status='SCREEN_MCP_STATUS'; Enable='SCREEN_AUDIO_RESUME'; Mute='SCREEN_AUDIO_QUIET'}
try {
    $serial.Open()
    $serial.DiscardInBuffer()
    $serial.WriteLine('')
    $serial.WriteLine($command[$Action])
    $clock = [Diagnostics.Stopwatch]::StartNew()
    while ($clock.Elapsed.TotalSeconds -lt 5) {
        try { $line = $serial.ReadLine().Trim() } catch [TimeoutException] { continue }
        if ($line -match '^SCREEN_AUDIO quiet=([01])$') {
            $quiet = $Matches[1] -eq '1'
            if (($Action -eq 'Enable' -and $quiet) -or ($Action -eq 'Mute' -and !$quiet)) {
                throw 'Audio switch did not reach the requested state.'
            }
            [pscustomobject]@{Port=$Port; Muted=$quiet}
            return
        }
    }
    throw 'No audio status received. Check the port and firmware, then retry after startup.'
} finally { $serial.Dispose() }
