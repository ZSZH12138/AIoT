# Windows DPAPI binds the endpoint to the current user on this machine.
$ErrorActionPreference = 'Stop'
$folder = Join-Path $PSScriptRoot 'local'
$secret = Read-Host 'Paste your Xiaozhi MCP WebSocket endpoint (hidden)' -AsSecureString
try {
    if ($secret.Length -eq 0 -or $secret.Length -gt 4096) { throw 'Invalid endpoint length' }
    $ptr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($secret)
    try {
        if ([Runtime.InteropServices.Marshal]::PtrToStringBSTR($ptr) -cnotmatch '^wss://api\.xiaozhi\.me/mcp/\?token=[^\s&#]+$') {
            throw 'Expected a Xiaozhi MCP endpoint with a token'
        }
    } finally { [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($ptr) }
    New-Item -ItemType Directory -Force -Path $folder | Out-Null
    $secret | ConvertFrom-SecureString | Set-Content -LiteralPath (Join-Path $folder 'endpoint.dpapi') -Encoding ASCII
    Write-Host 'Endpoint saved for this Windows user.'
} finally { $secret.Dispose() }
