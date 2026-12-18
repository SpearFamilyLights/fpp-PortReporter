<#
Bench curve sweep: lights one port at a time, one colour at a time, in brightness
steps, and records that port's current as fast as the board answers.

Run it on the Windows PC, in PowerShell, against a BENCH board. It takes over the
board's outputs through FPP's Display Testing, so never against a show box
during the show.

  pwsh tools\curve-sweep.ps1 -Board <address>

For each port that has pixels in the board's string config, in this order:

  dark                      idle current
  5 %:   red, green, blue   one colour at a time, every pixel of the port
  10 %:  red, green, blue
  ...
  100 %: red, green, blue
  mixed: R100+G50, R100+G100   two colours at once, at unequal and at equal levels
  dark                      idle again, to show any drift

Every step lasts -Seconds (default 5). The board is asked for its port currents
in a tight loop the whole time, and every answer is kept. The first -SettleMs of
a step (default 500) is kept in the raw file but left out of the step's mean.

Other options:
  -Seconds 10              longer steps
  -Ports 1,2,7             only these ports
  -Colors R,G,B,W          add white (all three together): checks that colours add up
  -StepPct 10              coarser steps
  -Mixes R100+G50,G100+B25 other mixed steps (colour and level, joined by +); -Mixes none for none
  -MaxMa 4000              stop raising a colour on a port once its mean passes this
  -MaxHz 20                ask the board at most this many times a second (default: as fast as it answers)
  -OutDir <folder>         where the two files go (default: captures\ in this repository)
  -ConfigFile <file>       with -DryRun: plan from a saved co-bbbStrings.json, no board needed
  -Force                   run even if the board is not idle
  -Types @{1='...';2='...'} the pixel type on each port, for the tables
  -DryRun                  print the plan, change nothing
  -Yes                     do not wait for Enter before starting
  -Credential (Get-Credential admin)   if the board's web pages ask for a password

Set each bench port to brightness 100 and gamma 1.0 in FPP, so that 100 % here is
full on the wire. The script says so if a port is set otherwise, and the files
carry the value that really went on the wire.

If a port's eFuse trips, the script records it, leaves that port dark and goes on
to the next port.

The mixed steps tell the two kinds of pixel apart: one that draws by its
brightest channel reads the same at R100+G50 and R100+G100 as at R100 alone; one
whose colours add up reads R100 plus the green. For only that check, on all
ports in a few minutes:  -Colors R,G -StepPct 50

Output, in captures\ beside this repository's tools folder (no address is written):
  curve-<time>-raw.csv       one row per reading
  curve-<time>-summary.csv   one row per step: mean, spread, mA per pixel
Both carry r, g, b and mx for the step: the sums the Port Reporter plugin sends
for that port with that fill (pixels x the red, green and blue value on the
wire, and pixels x the largest of the three), so a model can be fitted straight
from the file.
#>
param(
    [string]$Board,
    [string[]]$Ports,
    [string[]]$Colors = @('R', 'G', 'B'),
    [ValidateRange(1, 100)][int]$StepPct = 5,
    [string[]]$Mixes = @('R100+G50', 'R100+G100'),
    [ValidateRange(0.2, 600)][double]$Seconds = 5,
    [ValidateRange(0, 60000)][int]$SettleMs = 500,
    [double]$MaxMa = 0,
    [double]$MaxHz = 0,
    [hashtable]$Types = @{ 1 = 'RayWu 12mm'; 2 = 'RayWu 12mm'; 3 = 'RayWu 12mm'; 4 = 'Alto 12mm'; 5 = 'Alto 12mm'; 6 = 'Alto 12mm'; 7 = 'RayWu Seeds' },
    [string]$OutDir,
    [string]$ConfigFile,
    [switch]$DryRun,
    [switch]$Force,
    [switch]$Yes,
    [pscredential]$Credential
)
$ErrorActionPreference = 'Stop'
if (-not $Board -and -not ($DryRun -and $ConfigFile)) { throw "-Board is required (or -DryRun with -ConfigFile)." }
if ($SettleMs -ge $Seconds * 1000) { throw "-SettleMs ($SettleMs) must be shorter than the step (-Seconds $Seconds)." }
# Lists may arrive as 1,2,7 or as the one string "1,2,7" (powershell -File passes it that way).
$Colors = @($Colors | ForEach-Object { "$_" -split '[,;\s]+' } | Where-Object { $_ } | ForEach-Object { $_.ToUpperInvariant() } | Select-Object -Unique)
$badColor = @($Colors | Where-Object { $_ -notin 'R', 'G', 'B', 'W' })
if ($badColor.Count -or $Colors.Count -eq 0) { throw "-Colors takes R, G, B and W (white: all three together). Not: $($badColor -join ', ')" }
$mixList = @($Mixes | ForEach-Object { "$_" -split '[,;\s]+' } | Where-Object { $_ } | ForEach-Object { $_.ToUpperInvariant() } | Select-Object -Unique)
if ($mixList.Count -eq 1 -and $mixList[0] -in 'NONE', 'OFF', '0') { $mixList = @() }
$mixSteps = @(foreach ($m in $mixList) {
    $part = @{ R = 0; G = 0; B = 0 }
    $bits = @($m -split '\+')
    $good = $bits.Count -ge 2
    foreach ($bit in $bits) {
        if ($bit -match '^([RGB])(\d{1,3})$' -and [int]$Matches[2] -ge 1 -and [int]$Matches[2] -le 100 -and $part[$Matches[1]] -eq 0) { $part[$Matches[1]] = [int]$Matches[2] }
        else { $good = $false }
    }
    if (-not $good) { throw "-Mixes takes two or three colours with their levels, joined by +, like R100+G50 (R, G or B, each once, 1 to 100). Not: $m. For no mixed steps: -Mixes none" }
    [pscustomobject]@{ Label = $m; Color = 'mix'; Pct = [int]($part.Values | Measure-Object -Maximum).Maximum; R = $part.R; G = $part.G; B = $part.B }
})
$portList = @($Ports | ForEach-Object { "$_" -split '[,;\s]+' } | Where-Object { $_ })
$badPort = @($portList | Where-Object { $_ -notmatch '^\d+$' })
if ($badPort.Count) { throw "-Ports takes port numbers, like 1,2,7. Not: $($badPort -join ', ')" }
[int[]]$Ports = @($portList | ForEach-Object { [int]$_ } | Select-Object -Unique)
$inv = [Globalization.CultureInfo]::InvariantCulture
function Fmt([double]$x, [string]$f = 'f1') { $x.ToString($f, $inv) }

# --- talking to the board: one kept-alive connection ------------------------
Add-Type -AssemblyName System.Net.Http -ErrorAction SilentlyContinue
$base = "http://$Board"
$http = [System.Net.Http.HttpClient]::new()
$http.Timeout = [TimeSpan]::FromSeconds(5)
if ($Credential) {
    $pair = $Credential.UserName + ':' + $Credential.GetNetworkCredential().Password
    $http.DefaultRequestHeaders.Authorization = [System.Net.Http.Headers.AuthenticationHeaderValue]::new(
        'Basic', [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($pair)))
}
function Get-Text([string]$path) {
    try { $http.GetStringAsync($base + $path).GetAwaiter().GetResult() }
    catch {
        if ("$_" -match '401') { throw "The board asked for its web password. Run again with:  -Credential (Get-Credential admin)" }
        $why = $_.Exception; while ($why.InnerException) { $why = $why.InnerException }
        throw "Could not read $path from the board at $Board. Is the address right and the board on? ($($why.Message))"
    }
}
function Get-Json([string]$path) { ConvertFrom-Json -InputObject (Get-Text $path) }
function Send-Test($body) {
    $content = [System.Net.Http.StringContent]::new(($body | ConvertTo-Json -Compress), [Text.Encoding]::UTF8, 'application/json')
    $r = $http.PostAsync($base + '/api/testmode', $content).GetAwaiter().GetResult()
    if (-not $r.IsSuccessStatusCode) { throw "The board refused the test command (HTTP $([int]$r.StatusCode))." }
    $r.Dispose()
}
function Set-Fill([string]$ranges, [int]$r, [int]$g, [int]$b) {
    Send-Test @{ mode = 'RGBFill'; enabled = 1; cycleMS = 1000; channelSet = $ranges; channelSetType = 'channelRange'; channelsPerNode = 3; color1 = $r; color2 = $g; color3 = $b }
}

# --- the ports, from the board's own string config --------------------------
$cfg = if ($ConfigFile) { Get-Content $ConfigFile -Raw | ConvertFrom-Json } else { Get-Json '/api/channel/output/co-bbbStrings' }
$infos = @()
foreach ($o in @($cfg.channelOutputs | ForEach-Object { $_.outputs })) {
    $strings = @($o.virtualStrings | Where-Object { $_.pixelCount -gt 0 })
    if ($strings.Count -eq 0) { continue }
    $p = [int]$o.portNumber + 1
    # Channel ranges as the test API counts them: 1-based, inclusive, 3 channels a node.
    $ranges = foreach ($s in $strings) {
        $grp = [int]$s.groupCount
        $nodes = if ($grp -gt 1) { [int][math]::Ceiling($s.pixelCount / $grp) } else { [int]$s.pixelCount }
        '{0}-{1}' -f ([int]$s.startChannel + 1), ([int]$s.startChannel + $nodes * 3)
    }
    $type = ''
    if ($Types) { foreach ($k in $Types.Keys) { if ("$k" -eq "$p") { $type = [string]$Types[$k] } } }
    if (-not $type -and $strings[0].description) { $type = [string]$strings[0].description }
    $mixed = @($strings | Where-Object { [int]$_.brightness -ne [int]$strings[0].brightness -or [double]$_.gamma -ne [double]$strings[0].gamma }).Count -gt 0
    $infos += [pscustomobject]@{
        Port = $p; Name = "Port $p"; Type = $type
        Pixels = [int]($strings | Measure-Object pixelCount -Sum).Sum
        Nulls = [int](($strings | ForEach-Object { [int]$_.nullNodes + [int]$_.endNulls }) | Measure-Object -Sum).Sum
        Ranges = ($ranges -join ';'); Spans = @($ranges | ForEach-Object { , @([int]($_ -split '-')[0], [int]($_ -split '-')[1]) })
        Bright = [int]$strings[0].brightness; Gamma = [double]$strings[0].gamma
        Order = [string]$strings[0].colorOrder; Mixed = $mixed
    }
}
$infos = @($infos | Sort-Object Port)
$allInfos = $infos
if ($Ports) {
    $missing = @($Ports | Where-Object { $_ -notin $infos.Port })
    if ($missing.Count) { throw "No pixels are configured on port(s) $($missing -join ', ') in FPP's string config." }
    $infos = @($infos | Where-Object { $_.Port -in $Ports })
}
if ($infos.Count -eq 0) { throw "FPP's string config has no port with pixels. Set the outputs up in FPP first." }
$allRanges = ($infos.Ranges -join ';')

# Two ports on the same channels light together, so "one port at a time" would not be true.
$shared = @{}
foreach ($a in $infos) {
    foreach ($b in $allInfos) {
        if ($a.Port -eq $b.Port) { continue }
        foreach ($x in $a.Spans) { foreach ($y in $b.Spans) { if ($x[0] -le $y[1] -and $y[0] -le $x[1]) { $shared[$a.Port] = $true; $shared[$b.Port] = $true } } }
    }
}
$sharedPorts = @($shared.Keys | Sort-Object)

# What FPP's brightness table puts on the wire for a test value (PixelString.cpp,
# BrightnessLUTCache::get). FPP works in single precision, and so does this: in
# double precision brightness 50 would come out as 127 where FPP sends 128.
function Get-Wire($info, [int]$v) {
    $maxB = [single]([single]$info.Bright * [single]2.55)
    $share = [single][math]::Pow([single]([single]$v / [single]255), [single]$info.Gamma)
    $f = [single]($maxB * $share)
    [int][math]::Min(255, [math]::Max(0, [math]::Round([double]$f, [MidpointRounding]::AwayFromZero)))
}

# --- the steps for one port --------------------------------------------------
$levels = @(); for ($l = $StepPct; $l -lt 100; $l += $StepPct) { $levels += $l }; $levels += 100
# Every step carries its level for each channel, in percent (R, G, B).
$steps = @([pscustomobject]@{ Label = 'dark'; Color = '-'; Pct = 0; R = 0; G = 0; B = 0 })
foreach ($l in $levels) {
    foreach ($c in $Colors) {
        $steps += [pscustomobject]@{ Label = "$c$l"; Color = $c; Pct = $l
            R = $(if ($c -in 'R', 'W') { $l } else { 0 }); G = $(if ($c -in 'G', 'W') { $l } else { 0 }); B = $(if ($c -in 'B', 'W') { $l } else { 0 }) }
    }
}
$steps += $mixSteps
$steps += [pscustomobject]@{ Label = 'dark-end'; Color = '-'; Pct = 0; R = 0; G = 0; B = 0 }
$totalSteps = $steps.Count * $infos.Count
$totalMin = $totalSteps * $Seconds / 60

''
'Port  Pixels  Type            Brightness  Gamma  Order  Channels'
foreach ($i in $infos) {
    '{0,-5} {1,-7} {2,-15} {3,-11} {4,-6} {5,-6} {6}' -f $i.Port, $i.Pixels, $i.Type, $i.Bright, (Fmt $i.Gamma 'g'), $i.Order, $i.Ranges
}
''
"{0} ports x {1} steps x {2} s = about {3} minutes. Colours: {4}. Levels: {5} % steps. Mixed: {6}." -f $infos.Count, $steps.Count, (Fmt $Seconds 'g'), (Fmt $totalMin $(if ($totalMin -lt 10) { 'f1' } else { 'f0' })), ($Colors -join ', '), $StepPct, $(if ($mixSteps.Count) { $mixSteps.Label -join ', ' } else { 'none' })
foreach ($i in $infos) {
    if ($i.Bright -ne 100 -or $i.Gamma -ne 1.0) {
        Write-Warning ("Port {0} is set to brightness {1}, gamma {2}: 100 % here puts {3} of 255 on the wire. For the full curve set brightness 100 and gamma 1.0 on the bench board." -f $i.Port, $i.Bright, (Fmt $i.Gamma 'g'), (Get-Wire $i 255))
    }
    if ($i.Mixed) { Write-Warning "Port $($i.Port) has strings with different brightness or gamma; the wire column uses the first string's." }
    if ($i.Nulls) { Write-Warning "Port $($i.Port) has $($i.Nulls) null pixel(s): they stay dark and are counted for idle current only." }
}
$sharedText = ''
if ($sharedPorts.Count) {
    $next = 1
    $layout = foreach ($i in $allInfos) { $n = 0; foreach ($sp in $i.Spans) { $n += $sp[1] - $sp[0] + 1 }; "port $($i.Port): $next"; $next += $n }
    $sharedText = "Ports $($sharedPorts -join ', ') use the same channels in FPP, so lighting one lights the others. Give each port its own start channel (FPP: Input/Output Setup, Channel Outputs, Pixel Strings). With the pixel counts FPP has now, these do not overlap: $($layout -join ', ')."
    Write-Warning $sharedText
}
if ($DryRun) {
    ''
    'Steps on each port: ' + (($steps | ForEach-Object { $_.Label }) -join ' ')
    $http.Dispose()
    return
}
if ($sharedPorts.Count) { $http.Dispose(); throw "Not started. $sharedText" }

# --- checks before anything lights up ----------------------------------------
$status = (Get-Json '/api/fppd/status').status_name
if ($status -notin 'idle', 'testing' -and -not $Force) { throw "The board is '$status', not idle. This is for a bench board with nothing playing (or pass -Force)." }
$first = Get-Json '/api/fppd/ports'
# Only ports that give a current: a K8-Max also lists ports 9 to 24, which have no sensor.
$sensorNames = @(foreach ($e in $first) { if ("$($e.name)" -match '^Port \d+$' -and $null -ne $e.ma) { [string]$e.name } })
if ($sensorNames.Count -eq 0) { throw "The board's /api/fppd/ports lists no ports. Is this a board with current sensors?" }
$noSensor = @($infos | Where-Object { $_.Name -notin $sensorNames })
if ($noSensor.Count) { throw "No current sensor is listed for port(s) $($noSensor.Port -join ', '). Sensor ports on this board: $($sensorNames -join ', ')." }
$nameIdx = @{}; for ($k = 0; $k -lt $sensorNames.Count; $k++) { $nameIdx[$sensorNames[$k]] = $k }

if (-not $Yes) {
    ''
    $answer = Read-Host 'The strings on these ports will light, up to full brightness. Press Enter to start, or type q to quit'
    if ($answer -eq 'q') { $http.Dispose(); return }
}

if (-not $OutDir) { $OutDir = Join-Path (Split-Path -Parent $PSScriptRoot) 'captures' }
# A full path: PowerShell and .NET do not always agree on what a relative one starts from.
$OutDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutDir)
New-Item -ItemType Directory -Force $OutDir | Out-Null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$rawFile = Join-Path $OutDir "curve-$stamp-raw.csv"
$sumFile = Join-Path $OutDir "curve-$stamp-summary.csv"
$enc = [Text.UTF8Encoding]::new($false)
[IO.File]::WriteAllText($rawFile, 't_ms,port,step,color,pct,test,wire,r,g,b,mx,step_ms,req_ms,settled,ma,on,ok,' + (($sensorNames | ForEach-Object { 'ma_p' + ($_ -replace '\D', '') }) -join ',') + "`r`n", $enc)
[IO.File]::WriteAllText($sumFile, "port,type,pixels,step,color,pct,test,wire,r,g,b,mx,n,per_s,mean_ma,sd_ma,min_ma,max_ma,zero_share,above_idle_ma,ma_per_pixel,above_idle_per_pixel,note`r`n", $enc)

$sw = [Diagnostics.Stopwatch]::StartNew()
$rows = [System.Collections.Generic.List[string]]::new()
$cur = New-Object 'object[]' $sensorNames.Count
$results = @()      # one object per finished step, for the tables at the end

# One step: set the colour, then read the ports until the step's time is up.
function Invoke-Step($info, $step, [int]$r, [int]$g, [int]$b, [int]$test, [int]$wire, [string]$sums) {
    Set-Fill $info.Ranges $r $g $b
    $t0 = $sw.Elapsed.TotalMilliseconds
    $stepMs = $Seconds * 1000
    $vals = [System.Collections.Generic.List[double]]::new()
    $zeros = 0; $fails = 0; $note = ''
    $rows.Clear()
    while ($true) {
        $q0 = $sw.Elapsed.TotalMilliseconds
        $el = $q0 - $t0
        if ($el -ge $stepMs) { break }
        try { $json = $http.GetStringAsync($base + '/api/fppd/ports').GetAwaiter().GetResult(); $fails = 0 }
        catch {
            $fails++
            if ($fails -ge 20) { throw "The board stopped answering (20 failed readings in a row)." }
            Start-Sleep -Milliseconds 50
            continue
        }
        $req = $sw.Elapsed.TotalMilliseconds - $q0
        $me = $null
        for ($k = 0; $k -lt $cur.Length; $k++) { $cur[$k] = '' }
        foreach ($e in (ConvertFrom-Json -InputObject $json)) {
            $ix = $nameIdx[[string]$e.name]
            if ($null -ne $ix) { $cur[$ix] = $e.ma; if ($e.name -eq $info.Name) { $me = $e } }
        }
        if ($null -eq $me) { continue }
        $settled = $el -ge $SettleMs
        $ma = [double]$me.ma
        $on = [int][bool]$me.enabled; $ok = [int][bool]$me.status
        $rows.Add(((Fmt $q0), $info.Port, $step.Label, $step.Color, $step.Pct, $test, $wire, $sums, (Fmt $el), (Fmt $req), [int]$settled, (Fmt $ma 'g'), $on, $ok, ($cur -join ',')) -join ',')
        if ($settled) {
            if (-not $ok) { $note = 'eFuse tripped'; break }
            if (-not $on) { $note = 'port is off'; break }
            $vals.Add($ma)
            if ($ma -eq 0) { $zeros++ }
        }
        if ($MaxHz -gt 0) {
            $wait = 1000.0 / $MaxHz - ($sw.Elapsed.TotalMilliseconds - $q0)
            if ($wait -ge 1) { Start-Sleep -Milliseconds ([int]$wait) }
        }
    }
    [IO.File]::AppendAllLines($rawFile, $rows, $enc)
    $n = $vals.Count
    $mean = 0.0; $sd = 0.0; $min = 0.0; $max = 0.0
    if ($n -gt 0) {
        $sum = 0.0; $min = $vals[0]; $max = $vals[0]
        foreach ($v in $vals) { $sum += $v; if ($v -lt $min) { $min = $v }; if ($v -gt $max) { $max = $v } }
        $mean = $sum / $n
        if ($n -gt 1) { $ss = 0.0; foreach ($v in $vals) { $ss += ($v - $mean) * ($v - $mean) }; $sd = [math]::Sqrt($ss / ($n - 1)) }
    }
    $zeroShare = 0.0; if ($n -gt 0) { $zeroShare = $zeros / $n }
    [pscustomobject]@{
        Port = $info.Port; Label = $step.Label; Color = $step.Color; Pct = $step.Pct; Test = $test; Wire = $wire
        N = $n; PerS = $n / [math]::Max(0.001, ($Seconds - $SettleMs / 1000.0)); Mean = $mean; Sd = $sd; Min = $min; Max = $max
        ZeroShare = $zeroShare; Note = $note
    }
}

$done = 0
$stoppedEarly = $false
try {
    # Every swept port dark first: a test value stays in FPP's buffer until it is overwritten.
    Set-Fill $allRanges 0 0 0
    # FPP powers the ports when a test starts. Wait until they report on, 5 s at most.
    $waitEnd = $sw.Elapsed.TotalMilliseconds + 5000
    do {
        Start-Sleep -Milliseconds 400
        $offNow = @(foreach ($e in (Get-Json '/api/fppd/ports')) { if ($e.name -in $infos.Name -and -not $e.enabled) { [string]$e.name } })
    } while ($offNow.Count -and $sw.Elapsed.TotalMilliseconds -lt $waitEnd)
    if ($offNow.Count) { Write-Warning "$($offNow -join ', ') did not switch on when the test started. Check the port is enabled in FPP and its eFuse is not tripped; its sweep will be skipped." }
    Start-Sleep -Milliseconds 400
    foreach ($info in $infos) {
        ''
        "Port $($info.Port): $($info.Pixels) pixels, $($info.Type)"
        $idle = $null
        $capped = @{}       # colour -> the level it was stopped at (-MaxMa)
        $abandon = ''
        foreach ($step in $steps) {
            $done++
            if ($abandon) { continue }
            if ($capped.ContainsKey($step.Color)) { continue }
            if ($step.Color -eq 'mix' -and $capped.Count) { continue }     # -MaxMa already stopped a colour on this port
            # The test value for each channel, what FPP puts on the wire for it, and the sums the plugin would send.
            $r = [int][math]::Round($step.R * 255 / 100.0, [MidpointRounding]::AwayFromZero)
            $g = [int][math]::Round($step.G * 255 / 100.0, [MidpointRounding]::AwayFromZero)
            $b = [int][math]::Round($step.B * 255 / 100.0, [MidpointRounding]::AwayFromZero)
            $test = [math]::Max($r, [math]::Max($g, $b))
            $wr = Get-Wire $info $r; $wg = Get-Wire $info $g; $wb = Get-Wire $info $b
            $wire = [math]::Max($wr, [math]::Max($wg, $wb))
            $sums = ($info.Pixels * $wr), ($info.Pixels * $wg), ($info.Pixels * $wb), ($info.Pixels * $wire) -join ','
            $res = Invoke-Step $info $step $r $g $b $test $wire $sums
            if ($step.Label -eq 'dark') { $idle = $res.Mean }
            $above = $res.Mean - [double]$idle
            $perPx = $res.Mean / $info.Pixels
            $abovePx = $above / $info.Pixels
            $note = $res.Note
            if (-not $note -and $res.N -eq 0) { $note = 'no reading' }
            if (-not $note -and $res.ZeroShare -gt 0 -and $res.Pct -gt 0) { $note = 'some readings were 0: under the sensor floor' }
            if ($MaxMa -gt 0 -and $res.Mean -gt $MaxMa -and $step.Color -eq 'mix') {
                $note = (($note, 'over -MaxMa') | Where-Object { $_ }) -join '; '
            }
            elseif ($MaxMa -gt 0 -and $res.Mean -gt $MaxMa -and $step.Color -ne '-') {
                $capped[$step.Color] = $step.Pct
                $note = (($note, "over -MaxMa: higher $($step.Color) levels and the mixed steps skipped") | Where-Object { $_ }) -join '; '
            }
            # A step with no reading keeps its row, with the figures left empty.
            $figures = if ($res.N -gt 0) {
                (Fmt $res.Mean 'f2'), (Fmt $res.Sd 'f2'), (Fmt $res.Min 'g'), (Fmt $res.Max 'g'), (Fmt $res.ZeroShare 'f3'), (Fmt $above 'f2'), (Fmt $perPx 'f4'), (Fmt $abovePx 'f4')
            } else { '', '', '', '', '', '', '', '' }
            [IO.File]::AppendAllText($sumFile, ((@(
                $info.Port, ('"' + ($info.Type -replace '"', "'") + '"'), $info.Pixels, $step.Label, $step.Color, $step.Pct, $test, $wire, $sums, $res.N, (Fmt $res.PerS)) +
                $figures + @('"' + $note + '"')) -join ',') + "`r`n", $enc)
            $results += [pscustomobject]@{ Info = $info; Step = $step; Res = $res; Idle = [double]$idle; Wire = $wire; Note = $note }
            '  [{0,3}/{1}] {2,-10} {3,9} mA  sd {4,6}  {5,4} readings ({6}/s){7}' -f $done, $totalSteps, $step.Label, (Fmt $res.Mean), (Fmt $res.Sd), $res.N, (Fmt $res.PerS 'f0'), $(if ($note) { "   $note" } else { '' })
            if ($res.Note) {
                # Tripped or off: leave this port dark and go on to the next one.
                $abandon = $res.Note
                Set-Fill $info.Ranges 0 0 0
                Write-Warning "Port $($info.Port): $($res.Note) at $($step.Label). Leaving it dark and going on to the next port."
            }
        }
        Set-Fill $info.Ranges 0 0 0     # dark before the next port's channels take over
        Start-Sleep -Milliseconds 300
    }
}
catch {
    $stoppedEarly = $true
    Write-Warning "Stopped early: $_"
}
finally {
    try { Send-Test @{ enabled = 0 } ; 'Test stopped: the board is back to normal.' }
    catch { Write-Warning "Could not switch the test off ($_). Stop it in FPP: Status/Control, Display Testing, Stop." }
    $http.Dispose()
}

# --- what one pixel draws: the figures a per-pixel current model starts from ---
# idle: dark. red/green/blue: that colour alone at the top level, idle included.
function Get-Rating($info) {
    $mine = @($results | Where-Object { $_.Info.Port -eq $info.Port })
    $dark = $mine | Where-Object { $_.Step.Label -eq 'dark' } | Select-Object -First 1
    if (-not $dark -or $dark.Res.N -eq 0) { return $null }
    $out = [ordered]@{ Port = $info.Port; Type = $info.Type; Pixels = $info.Pixels; IdleMa = $dark.Res.Mean; Idle = $dark.Res.Mean / ($info.Pixels + $info.Nulls) }
    foreach ($c in 'R', 'G', 'B', 'W') {
        $top = $mine | Where-Object { $_.Step.Color -eq $c -and $_.Res.N -gt 0 -and -not $_.Res.Note } | Sort-Object { $_.Step.Pct } | Select-Object -Last 1
        if ($top) {
            $half = $mine | Where-Object { $_.Step.Color -eq $c -and $_.Step.Pct -eq 50 -and $_.Res.N -gt 0 } | Select-Object -First 1
            $span = $top.Res.Mean - $dark.Res.Mean
            $out[$c] = $out.Idle + $span / $info.Pixels
            $out["${c}Ma"] = $top.Res.Mean
            $out["${c}Pct"] = $top.Step.Pct
            $out["${c}Wire"] = $top.Wire
            $out["${c}Half"] = $(if ($half -and $span -gt 0 -and $top.Step.Pct -eq 100) { ($half.Res.Mean - $dark.Res.Mean) / $span } else { $null })
        }
    }
    [pscustomobject]$out
}
$ratings = @($infos | ForEach-Object { Get-Rating $_ } | Where-Object { $_ })
function Show-Cell($rating, [string]$c) {
    if ($null -eq $rating.$c) { return '-' }
    $s = Fmt $rating.$c 'f2'
    if ($rating."${c}Pct" -ne 100) { $s += " (at $($rating."${c}Pct") %)" }
    elseif ($rating."${c}Wire" -ne 255) { $s += " (wire $($rating."${c}Wire"))" }
    $s
}
if ($ratings.Count) {
    $shown = @('R', 'G', 'B', 'W' | Where-Object { $_ -in $Colors })
    ''
    'One pixel, mA (a colour alone at 100 %, idle included):'
    ('{0,-5} {1,-15} {2,-7} {3,-8}' -f 'Port', 'Type', 'Pixels', 'Idle') + (($shown | ForEach-Object { ' {0,-18}' -f @{ R = 'Red'; G = 'Green'; B = 'Blue'; W = 'White' }[$_] }) -join '')
    foreach ($x in $ratings) {
        ('{0,-5} {1,-15} {2,-7} {3,-8}' -f $x.Port, $x.Type, $x.Pixels, (Fmt $x.Idle 'f2')) + (($shown | ForEach-Object { ' {0,-18}' -f (Show-Cell $x $_) }) -join '')
    }
    ''
    'The same by pixel type (all its ports together):'
    foreach ($grp in ($ratings | Group-Object Type)) {
        $px = ($grp.Group | Measure-Object Pixels -Sum).Sum
        $line = '{0,-21} {1,-7} {2,-8}' -f $grp.Name, $px, (Fmt (($grp.Group | ForEach-Object { $_.Idle * $_.Pixels } | Measure-Object -Sum).Sum / $px) 'f2')
        foreach ($c in $shown) {
            $have = @($grp.Group | Where-Object { $null -ne $_.$c -and $_."${c}Pct" -eq 100 })
            $line += ' {0,-18}' -f $(if ($have.Count) { Fmt (($have | ForEach-Object { $_.$c * $_.Pixels } | Measure-Object -Sum).Sum / ($have | Measure-Object Pixels -Sum).Sum) 'f2' } else { '-' })
        }
        $line
    }
    ''
    'Shape of the curve: what 50 % draws, as a share of what 100 % draws (above idle). 50 % means a straight line.'
    foreach ($x in $ratings) {
        $parts = foreach ($c in $shown) { if ($null -ne $x."${c}Half") { '{0} {1} %' -f $c, (Fmt (100 * $x."${c}Half") 'f0') } }
        if ($parts) { '  Port {0,-3} {1}' -f $x.Port, ($parts -join '   ') }
    }
    if (@('R', 'G', 'B', 'W' | Where-Object { $_ -in $Colors }).Count -eq 4) {
        ''
        'Do the colours add up? White, as a share of red + green + blue measured one at a time (all above idle). 100 % means they add up exactly.'
        $showLevels = @($levels | Where-Object { $_ % 25 -eq 0 }); if ($showLevels.Count -lt 2) { $showLevels = $levels }
        foreach ($info in $infos) {
            $mine = @($results | Where-Object { $_.Info.Port -eq $info.Port -and $_.Res.N -gt 0 -and -not $_.Res.Note })
            $parts = foreach ($l in $showLevels) {
                $w = $mine | Where-Object { $_.Step.Color -eq 'W' -and $_.Step.Pct -eq $l } | Select-Object -First 1
                $rgb = @($mine | Where-Object { $_.Step.Color -in 'R', 'G', 'B' -and $_.Step.Pct -eq $l })
                if ($w -and $rgb.Count -eq 3) {
                    $sum = 0.0; foreach ($x in $rgb) { $sum += $x.Res.Mean - $x.Idle }
                    if ($sum -gt 0) { 'at {0} %: {1} %' -f $l, (Fmt (100 * ($w.Res.Mean - $w.Idle) / $sum) 'f0') }
                }
            }
            if ($parts) { '  Port {0,-3} {1}' -f $info.Port, ($parts -join '    ') }
        }
    }
    if ($mixSteps.Count) {
        $lines = foreach ($info in $infos) {
            $mine = @($results | Where-Object { $_.Info.Port -eq $info.Port -and $_.Res.N -gt 0 -and -not $_.Res.Note })
            foreach ($ms in $mixSteps) {
                $m = $mine | Where-Object { $_.Step.Label -eq $ms.Label } | Select-Object -First 1
                if (-not $m) { continue }
                $meas = $m.Res.Mean - $m.Idle
                $alone = @(); $lacking = @()
                foreach ($c in 'R', 'G', 'B') {
                    if ($ms.$c -le 0) { continue }
                    $one = $mine | Where-Object { $_.Step.Color -eq $c -and $_.Step.Pct -eq $ms.$c } | Select-Object -First 1
                    if ($one) { $alone += ($one.Res.Mean - $one.Idle) } else { $lacking += "$c$($ms.$c)" }
                }
                if ($lacking.Count) {
                    '  Port {0,-3} {1,-12} measured {2,8}   (no {3} step in this run to compare with)' -f $info.Port, $ms.Label, (Fmt $meas), ($lacking -join ', ')
                    continue
                }
                $top = ($alone | Measure-Object -Maximum).Maximum
                $sum = ($alone | Measure-Object -Sum).Sum
                $where = if ($sum - $top -gt 0) { '{0,4} %' -f [int][math]::Round(100 * ($meas - $top) / ($sum - $top)) } else { '   -' }
                '  Port {0,-3} {1,-12} measured {2,8}   brightest alone {3,8}   added up {4,8}   {5}' -f $info.Port, $ms.Label, (Fmt $meas), (Fmt $top), (Fmt $sum), $where
            }
        }
        if ($lines) {
            ''
            'Mixed colours, mA above idle, against the same colours measured one at a time on that port.'
            'Last column: 0 % means the pixel draws what its brightest channel draws alone, 100 % means its colours add up.'
            $lines
        }
    }
    $floor = @($ratings | Where-Object { $_.IdleMa -eq 0 })
    if ($floor.Count) {
        ''
        Write-Warning "Idle read 0 mA on port(s) $($floor.Port -join ', '): the string's idle current is under what the sensor can see, so its idle figure is not real. More pixels on one port would lift it into range."
    }
}
''
"Readings: $rawFile"
"Steps:    $sumFile"
if ($stoppedEarly) { 'The run stopped early; the files hold what was measured up to then.' }
