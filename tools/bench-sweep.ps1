<#
Bench sweep for one port: steps a solid colour through FPP's Display Testing API,
logs the board's own port reading at each step, and asks for the bench meter reading.

  pwsh tools\bench-sweep.ps1 -Board <address> -Port 12
  pwsh tools\bench-sweep.ps1 -Port 12 -ConfigFile <saved co-bbbStrings.json> -DryRun

It lights the string on that port, and FPP powers every port on the board while a
test runs. It refuses to start unless the board is idle (override with -Force).
Test values go in before FPP's brightness table, so the port's configured brightness
applies: the sweep covers exactly the range the show can reach.
Output: CSV, one row per step, in captures\ in this repository as
sweep-port<n>-<time>.csv, or in -Out. The board address is not written to it.

If the board's web pages ask for a password (FPP Settings, UI, Password), add
  -Credential (Get-Credential admin)
Windows then asks for the password; it is used for this run only and not saved.
#>
param(
    [string]$Board,
    [Parameter(Mandatory)][int]$Port,
    [string]$Out,
    [string[]]$Levels = @('32', '64', '96', '128', '160', '192', '224', '255'),
    [int]$SettleMs = 3000,
    [int]$Samples = 20,
    [int]$SampleMs = 100,
    [string]$ConfigFile,
    [switch]$DryRun,
    [switch]$Force,
    [pscredential]$Credential
)
$ErrorActionPreference = 'Stop'
if (-not $Board -and -not ($DryRun -and $ConfigFile)) { throw "-Board is required (or -DryRun with -ConfigFile)." }
# Lists may arrive as 32,64 or as the one string "32,64" (powershell -File passes it that way).
[int[]]$Levels = @($Levels | ForEach-Object { "$_" -split '[,;\s]+' } | Where-Object { $_ } | ForEach-Object { [int]$_ })
if ($Levels.Count -eq 0 -or @($Levels | Where-Object { $_ -lt 1 -or $_ -gt 255 }).Count) { throw "-Levels takes test values from 1 to 255, like 64,128,255." }
if (-not $Out) {
    $Out = Join-Path (Join-Path (Split-Path -Parent $PSScriptRoot) 'captures') "sweep-port$Port-$(Get-Date -Format 'yyyyMMdd-HHmmss').csv"
}
# A full path: PowerShell and .NET do not always agree on what a relative one starts from.
$Out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out)
if (-not $DryRun -and (Test-Path -LiteralPath $Out)) { throw "$Out is already there. Give another -Out, or move the old file." }
# Numbers in the file always have a decimal point, whatever Windows is set to.
$inv = [Globalization.CultureInfo]::InvariantCulture
function Fmt([double]$x, [string]$f = 'f1') { $x.ToString($f, $inv) }
$base = "http://$Board"
# The board's web password, if it has one, as a header on every request.
$auth = @{}
if ($Credential) {
    $pair = $Credential.UserName + ':' + $Credential.GetNetworkCredential().Password
    $auth = @{ Headers = @{ Authorization = 'Basic ' + [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($pair)) } }
}

# --- the port's strings, from the board's own config -------------------------
$cfg = if ($ConfigFile) { Get-Content $ConfigFile -Raw | ConvertFrom-Json }
       else { Invoke-RestMethod @auth "$base/api/channel/output/co-bbbStrings" }
$portCfg = $cfg.channelOutputs | ForEach-Object { $_.outputs } | Where-Object { $_.portNumber -eq ($Port - 1) } | Select-Object -First 1
if (-not $portCfg) { throw "Port $Port is not in the string config" }
$strings = @($portCfg.virtualStrings | Where-Object { $_.pixelCount -gt 0 })
if ($strings.Count -eq 0) { throw "Port $Port has no pixels configured" }

# One segment per virtual string: first channel (1-based, as the test API counts) and node count.
$segs = foreach ($s in $strings) {
    $g = [int]$s.groupCount
    $nodes = if ($g -gt 1) { [int][math]::Ceiling($s.pixelCount / $g) } else { [int]$s.pixelCount }
    [pscustomobject]@{ First = [int]$s.startChannel + 1; Nodes = $nodes }
}
$totalNodes = ($segs | Measure-Object Nodes -Sum).Sum
$pixels = ($strings | Measure-Object pixelCount -Sum).Sum

# Channel ranges ("a-b;c-d") covering nodes [from, to) of the port, in channel order.
function Get-Ranges([int]$from, [int]$to) {
    $r = @(); $pos = 0
    foreach ($sg in $segs) {
        $a = [math]::Max($from, $pos); $b = [math]::Min($to, $pos + $sg.Nodes)
        if ($b -gt $a) { $r += "{0}-{1}" -f ($sg.First + ($a - $pos) * 3), ($sg.First + ($b - $pos) * 3 - 1) }
        $pos += $sg.Nodes
    }
    $r -join ';'
}
$half = [int][math]::Floor($totalNodes / 2)
$scopes = @{ all = Get-Ranges 0 $totalNodes; first = Get-Ranges 0 $half; second = Get-Ranges $half $totalNodes }

# What FPP's table sends for a test value (PixelString.cpp, BrightnessLUTCache::get).
$bright = [int]$strings[0].brightness; $gamma = [double]$strings[0].gamma
# Single precision, as FPP: in double precision brightness 50 would give 127 where FPP sends 128.
function Get-Wire([int]$v) {
    $f = [single]([single]([single]$bright * [single]2.55) * [single][math]::Pow([single]([single]$v / [single]255), [single]$gamma))
    [int][math]::Min(255, [math]::Max(0, [math]::Round([double]$f, [MidpointRounding]::AwayFromZero)))
}
if (@($strings | Where-Object { $_.brightness -ne $bright -or [double]$_.gamma -ne $gamma }).Count) {
    Write-Warning "Strings on port $Port have different brightness/gamma; wire_* columns use the first string's ($bright, $gamma)."
}
if (@($strings | Where-Object { $_.reverse -eq 1 }).Count) {
    Write-Warning "A string on port $Port is reversed: 'first'/'second' are halves in channel order, not wire order."
}

# --- the steps ---------------------------------------------------------------
$top = ($Levels | Measure-Object -Maximum).Maximum
$mid = [int][math]::Round($top / 2)
$steps = @([pscustomobject]@{ Label = 'dark'; R = 0; G = 0; B = 0; Scope = 'all' })
foreach ($c in 'R', 'G', 'B', 'W') {
    foreach ($l in $Levels) {
        $steps += [pscustomobject]@{ Label = "$c$l"; Scope = 'all'
            R = $(if ($c -in 'R', 'W') { $l } else { 0 }); G = $(if ($c -in 'G', 'W') { $l } else { 0 }); B = $(if ($c -in 'B', 'W') { $l } else { 0 }) }
    }
}
# Two colours together: is current additive across colours?
$steps += [pscustomobject]@{ Label = "RG$top"; R = $top; G = $top; B = 0; Scope = 'all' }
$steps += [pscustomobject]@{ Label = "RB$top"; R = $top; G = 0; B = $top; Scope = 'all' }
$steps += [pscustomobject]@{ Label = "GB$top"; R = 0; G = $top; B = $top; Scope = 'all' }
# Same total, different spread: all pixels at half level against half the pixels at full level.
# Equal currents mean any curve depends on the string's total load; different means it is per pixel.
$steps += [pscustomobject]@{ Label = "W$mid-all"; R = $mid; G = $mid; B = $mid; Scope = 'all' }
$steps += [pscustomobject]@{ Label = "W$top-first-half"; R = $top; G = $top; B = $top; Scope = 'first' }
$steps += [pscustomobject]@{ Label = "W$top-second-half"; R = $top; G = $top; B = $top; Scope = 'second' }
$steps += [pscustomobject]@{ Label = 'dark-end'; R = 0; G = 0; B = 0; Scope = 'all' }

"Port $Port`: $pixels pixels in $($strings.Count) string(s), brightness $bright, gamma $gamma, $($steps.Count) steps"
if ($DryRun) {
    "all    = $($scopes.all)"; "first  = $($scopes.first)"; "second = $($scopes.second)"
    $steps | ForEach-Object { "{0,-20} test {1,3},{2,3},{3,3}  wire {4,3},{5,3},{6,3}  {7}" -f $_.Label, $_.R, $_.G, $_.B, (Get-Wire $_.R), (Get-Wire $_.G), (Get-Wire $_.B), $_.Scope }
    return
}

# --- run ---------------------------------------------------------------------
$status = (Invoke-RestMethod @auth "$base/api/fppd/status").status_name
if ($status -notin 'idle', 'testing' -and -not $Force) { throw "Board is '$status', not idle. Run this outside the show, or pass -Force." }

function Set-Test($body) { Invoke-RestMethod @auth -Method Post -Uri "$base/api/testmode" -ContentType 'application/json' -Body ($body | ConvertTo-Json -Compress) | Out-Null }
function Read-BoardMa {
    $v = for ($i = 0; $i -lt $Samples; $i++) {
        # In parentheses, so the JSON array is taken apart into its entries whichever PowerShell runs this.
        $p = (Invoke-RestMethod @auth "$base/api/fppd/ports") | Where-Object { $_.name -eq "Port $Port" } | Select-Object -First 1
        if ($null -ne $p.ma) { [double]$p.ma }
        Start-Sleep -Milliseconds $SampleMs
    }
    $v | Measure-Object -Average -Minimum -Maximum
}

New-Item -ItemType Directory -Force (Split-Path -Parent $Out) | Out-Null
'step,label,scope,test_r,test_g,test_b,wire_r,wire_g,wire_b,pixels,board_ma_mean,board_ma_min,board_ma_max,board_n,meter_ma' | Set-Content -LiteralPath $Out
try {
    $n = 0
    foreach ($s in $steps) {
        $n++
        # Blank the whole port first so a half-string step leaves the other half dark.
        Set-Test @{ mode = 'RGBFill'; enabled = 1; cycleMS = 1000; channelSet = $scopes.all; channelSetType = 'channelRange'; channelsPerNode = 3; color1 = 0; color2 = 0; color3 = 0 }
        if ($s.Scope -ne 'all') { Start-Sleep -Milliseconds 300 }
        Set-Test @{ mode = 'RGBFill'; enabled = 1; cycleMS = 1000; channelSet = $scopes[$s.Scope]; channelSetType = 'channelRange'; channelsPerNode = 3; color1 = $s.R; color2 = $s.G; color3 = $s.B }
        Start-Sleep -Milliseconds $SettleMs
        $m = Read-BoardMa
        # The meter reading: a number (1.5 or 1,5), Enter to skip the step's reading, q to stop.
        $quit = $false; $meter = ''
        while ($true) {
            $typed = (Read-Host ("[{0}/{1}] {2,-18} board {3,7:n0} mA   meter mA (Enter = skip, q = quit)" -f $n, $steps.Count, $s.Label, $m.Average)).Trim()
            if ($typed -eq 'q') { $quit = $true; break }
            if ($typed -eq '') { break }
            $val = 0.0
            if ([double]::TryParse(($typed -replace ',', '.'), [Globalization.NumberStyles]::Float, $inv, [ref]$val)) { $meter = Fmt $val 'g'; break }
            Write-Host "  '$typed' is not a number. Type the reading in mA, or Enter to skip."
        }
        if ($quit) { break }
        $ma = if ($m.Count) { @((Fmt $m.Average), (Fmt $m.Minimum 'g'), (Fmt $m.Maximum 'g')) } else { @('', '', '') }
        (@($n, $s.Label, $s.Scope, $s.R, $s.G, $s.B, (Get-Wire $s.R), (Get-Wire $s.G), (Get-Wire $s.B), $pixels, $ma[0], $ma[1], $ma[2], $m.Count, $meter) -join ',') | Add-Content -LiteralPath $Out
    }
}
finally {
    Set-Test @{ enabled = 0 }
    "Test stopped. Rows are in $Out"
}
