# Run in an x64 Visual Studio developer shell with the Windows SDK.
$ErrorActionPreference = 'Stop'
if (!(Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    throw 'Open x64 Native Tools Command Prompt for VS 2022 and run pwsh -File bridge/Build.ps1'
}
function Invoke-BridgeCompiler([string]$Directory, [string[]]$Options) {
    Push-Location (Join-Path $PSScriptRoot $Directory)
    try {
        & cl.exe /nologo /std:c++17 /utf-8 /EHsc /O2 /W4 /MT @Options
        if ($LASTEXITCODE -ne 0) { throw "Failed to compile $Directory" }
    } finally { Pop-Location }
}
Invoke-BridgeCompiler 'media' @('media.cpp','/Fe:media.exe','/link','windowsapp.lib','winhttp.lib','crypt32.lib','shell32.lib')
Invoke-BridgeCompiler 'audio' @('/WX','/DUNICODE','/D_UNICODE','/D_WIN32_WINNT=0x0A00','/DNTDDI_VERSION=0x0A00000B',
    'Capture.cpp','/Fe:MusicCapture.exe','/link','mmdevapi.lib','ole32.lib','runtimeobject.lib')
& (Join-Path $PSScriptRoot 'audio/MusicCapture.exe') --self-test
if ($LASTEXITCODE -ne 0) { throw 'Audio capture self-test failed' }
& (Join-Path $PSScriptRoot 'host/Build.ps1')
