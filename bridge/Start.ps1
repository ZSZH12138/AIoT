param([ValidatePattern('^COM[1-9][0-9]*$')][string]$Port='COM7',[switch]$Offline)
$ErrorActionPreference='Stop'
try {
    $current=& (Join-Path $PSScriptRoot 'Command.ps1') -Method status
    if(($current | ConvertFrom-Json).ok){Write-Warning 'Bridge already running. Check port and mode before use.';Write-Output $current;return}
}catch{}
$exe=Join-Path $PSScriptRoot 'host/MusicBridge.exe'
foreach($binary in 'host/MusicBridge.exe','audio/MusicCapture.exe','media/media.exe'){
    if(!(Test-Path -LiteralPath (Join-Path $PSScriptRoot $binary) -PathType Leaf)){throw 'Run bridge/Build.ps1 first.'}
}
if(!$Offline -and !(Test-Path -LiteralPath (Join-Path $PSScriptRoot 'local/endpoint.dpapi') -PathType Leaf)){
    throw 'Run bridge/Configure.ps1 first, or use -Offline for USB only.'
}
New-Item -ItemType Directory -Path (Join-Path $PSScriptRoot 'logs') -Force | Out-Null
$stamp=Get-Date -Format 'yyyyMMdd-HHmmss'
$log=Join-Path $PSScriptRoot "logs/bridge-$stamp.log"
$stdout=Join-Path $PSScriptRoot "logs/bridge-$stamp.stdout.log"
$arguments=@('--port',$Port)
if($Offline){$arguments+='--offline'}
$process=Start-Process -FilePath $exe -ArgumentList $arguments -WorkingDirectory $PSScriptRoot -WindowStyle Hidden -PassThru -RedirectStandardOutput $stdout -RedirectStandardError $log
@{pid=$process.Id;log=$log;port=$Port;started=(Get-Date -Format o)} | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $PSScriptRoot 'runtime.json') -Encoding utf8
Start-Sleep -Seconds 5
if($process.HasExited){Get-Content -LiteralPath $log -Tail 10;throw 'Music bridge did not start'}
& (Join-Path $PSScriptRoot 'Command.ps1') -Method status
