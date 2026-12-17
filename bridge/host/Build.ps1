param([ValidatePattern('^[A-Za-z0-9-]+\.exe$')][string]$OutputName='MusicBridge.exe')
$ErrorActionPreference='Stop'
$csc=Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
$sources=@('MusicBridge.cs','PlaybackClock.cs','LyricsTracker.cs','LyricsTests.cs','LocalTrackCatalog.cs') | ForEach-Object {Join-Path $PSScriptRoot $_}
$binary=Join-Path $PSScriptRoot $OutputName
& $csc /nologo /optimize+ /platform:x64 /target:exe "/out:$binary" /reference:System.Web.Extensions.dll /reference:System.Security.dll $sources
if($LASTEXITCODE -ne 0){throw 'Host build failed'}
& $binary --self-test
if($LASTEXITCODE -ne 0){throw 'Host self-test failed'}
