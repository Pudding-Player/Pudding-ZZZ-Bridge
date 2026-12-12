[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][ValidateRange(1, 2147483647)][int]$TargetProcessId
)

$ErrorActionPreference = 'Stop'
$manifestPath = Join-Path $PSScriptRoot '.pudding-plugin/manifest.json'
$entry = (Get-Content -LiteralPath $manifestPath -Raw -Encoding UTF8 | ConvertFrom-Json).entry
$endpoint = [Uri]$entry.run
if ($endpoint.Scheme -ne 'http' -or $endpoint.Host -ne '127.0.0.1' -or $endpoint.AbsolutePath -ne '/mcp') {
    throw 'Expected a local HTTP MCP endpoint in entry.run.'
}
if ($entry.headers.'X-Pudding-Token' -cnotmatch '^\$\{ENV:([A-Za-z_][A-Za-z0-9_]*)\}$') {
    throw 'Expected an environment variable reference for X-Pudding-Token.'
}
$tokenVariable = $Matches[1]
if (-not [Environment]::GetEnvironmentVariable($tokenVariable)) {
    throw "Missing process environment: $tokenVariable"
}
$bridge = Join-Path $PSScriptRoot 'bridge\zzz_injector.exe'
if (-not (Test-Path -LiteralPath $bridge -PathType Leaf)) {
    throw "Bridge payload is missing: $bridge"
}
& $bridge --pid $TargetProcessId --token-env $tokenVariable --port $endpoint.Port
exit $LASTEXITCODE
