<#
Polls a board's /api/fppd/ports at a fixed rate and logs how long each request took.
Read-only: it never changes the lights.

  .\tools\poll-ports.ps1 -Board <address> -Name k32max

For the noise figure, put a static colour on from Display Testing first (outside the show).
Each request makes fppd read its current sensors twice, so the request time is a direct
measure of what a sensor read costs on that board.
Output: TSV, one line per request: start ms, duration ms, raw JSON. No address is written.
It goes to captures\ in this repository as <name>-ports-<rate>hz-<time>.tsv, or to -Out.

If the board's web pages ask for a password (FPP Settings, UI, Password), add
  -Credential (Get-Credential admin)
Windows then asks for the password; it is used for this run only and not saved.
#>
param(
    [Parameter(Mandatory)][string]$Board,
    [string]$Name = 'board',
    [ValidateRange(0.1, 200)][double]$Hz = 20,
    [ValidateRange(1, 3600)][int]$Seconds = 10,
    [string]$Out,
    [string]$Scheme = 'http',
    [pscredential]$Credential
)
$ErrorActionPreference = 'Stop'
if (-not $Out) {
    $Out = Join-Path (Join-Path (Split-Path -Parent $PSScriptRoot) 'captures') "$Name-ports-$([int]$Hz)hz-$(Get-Date -Format 'yyyyMMdd-HHmmss').tsv"
}
# A full path: PowerShell and .NET do not always agree on what a relative one starts from.
$Out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out)
if (Test-Path -LiteralPath $Out) { throw "$Out is already there. Give another -Out, or move the old file." }
$url = "${Scheme}://$Board/api/fppd/ports"
$period = 1000.0 / $Hz
# Numbers in the file always have a decimal point, whatever Windows is set to.
$inv = [Globalization.CultureInfo]::InvariantCulture
Add-Type -AssemblyName System.Net.Http -ErrorAction SilentlyContinue   # Windows PowerShell 5.1 does not load it by itself

# One kept-alive connection, so the duration is the board's time and not connection setup.
$http = [System.Net.Http.HttpClient]::new()
$http.Timeout = [TimeSpan]::FromSeconds(5)
if ($Credential) {
    $pair = $Credential.UserName + ':' + $Credential.GetNetworkCredential().Password
    $http.DefaultRequestHeaders.Authorization = [System.Net.Http.Headers.AuthenticationHeaderValue]::new(
        'Basic', [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($pair)))
}
try {
    [void]$http.GetStringAsync($url).GetAwaiter().GetResult()   # open the connection; not logged
} catch {
    if ("$_" -match '401') {
        throw "The board asked for its web password. Run again with:  -Credential (Get-Credential admin)"
    }
    throw
}

$rows = [System.Collections.Generic.List[string]]::new()
$durs = [System.Collections.Generic.List[double]]::new()
$failed = 0
$sw = [Diagnostics.Stopwatch]::StartNew()
$next = 0.0
while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
    $t0 = $sw.Elapsed.TotalMilliseconds
    try {
        $json = $http.GetStringAsync($url).GetAwaiter().GetResult() -replace '\s+', ''
        $d = $sw.Elapsed.TotalMilliseconds - $t0
        $durs.Add($d)
        $rows.Add($t0.ToString('f1', $inv) + "`t" + $d.ToString('f1', $inv) + "`t" + $json)
    } catch {
        $failed++
        $rows.Add($t0.ToString('f1', $inv) + "`t-1`tERROR")
    }
    $next += $period
    $wait = $next - $sw.Elapsed.TotalMilliseconds
    if ($wait -gt 0) { Start-Sleep -Milliseconds ([int]$wait) } else { $next = $sw.Elapsed.TotalMilliseconds }
}
$http.Dispose()

New-Item -ItemType Directory -Force (Split-Path -Parent $Out) | Out-Null
$rows | Set-Content -LiteralPath $Out
$sorted = $durs | Sort-Object
if ($sorted.Count) {
    $med = $sorted[[int][math]::Floor($sorted.Count / 2)]
    $p95 = $sorted[[int][math]::Floor($sorted.Count * 0.95)]
    "{0} requests in {1} s ({2:f1}/s), {3} failed. Request time ms: median {4:f1}, p95 {5:f1}, max {6:f1}" -f $sorted.Count, $Seconds, ($sorted.Count / $Seconds), $failed, $med, $p95, $sorted[-1]
} else { "No request succeeded ($failed failed)." }
"Saved $Out"
