<#
Checks the installed Game Monitor with a fake game that stutters on purpose.

  .\run-test.ps1             run the test (about 1 minute, uses the whole screen, Esc cancels)
  .\run-test.ps1 -CheckOnly  compare the results of the last run again

The result is also written to logs\test-result.log.
#>
param([switch]$CheckOnly, [string]$InstallDir = (Join-Path $env:LOCALAPPDATA 'Programs\GameMonitor'))

$ErrorActionPreference = 'Stop'
$monitor = Join-Path $InstallDir 'GameMonitor.exe'
$testGame = Join-Path $PSScriptRoot 'build\Release\StutterTest.exe'
foreach ($file in $monitor, $testGame) {
    if (-not (Test-Path $file)) { Write-Host "Missing $file. Run .\build-installer.ps1 -Install first." -ForegroundColor Red; exit 1 }
}
$logs = (Get-Content (Join-Path $InstallDir 'config.ini') | Where-Object { $_ -like 'LogDir=*' }) -replace '^LogDir=', ''
if (-not $logs) { $logs = Join-Path $env:LOCALAPPDATA 'GameMonitor\logs' }
$truthFile = Join-Path $logs 'stutter-test.tsv'
$resultFile = Join-Path $logs 'test-result.log'
$report = New-Object System.Collections.Generic.List[string]

function Write-Result($text, $color = 'Gray') {
    Write-Host $text -ForegroundColor $color
    $report.Add($text)
}

function Test-Running {
    $handle = $null
    $running = [Threading.EventWaitHandle]::TryOpenExisting('Local\GameMonitor.Stop', [ref]$handle)
    if ($handle) { $handle.Dispose() }
    $running
}

function Read-Table($path) {
    if (Test-Path $path) { Import-Csv $path -Delimiter "`t" -Encoding UTF8 }
}

$startedHere = $false
if (-not $CheckOnly) {
    if (-not (Test-Running)) {
        Write-Host 'Starting the monitor. Please accept the Windows prompt.'
        Start-Process $monitor -Verb RunAs
        $startedHere = $true
        for ($i = 0; $i -lt 30 -and -not (Test-Running); $i++) { Start-Sleep 1 }
        if (-not (Test-Running)) { Write-Host 'The monitor did not start. See monitor.log.' -ForegroundColor Red; exit 1 }
        Start-Sleep 2
    }
    if (Test-Path $truthFile) { Remove-Item $truthFile }
    Write-Host 'The fake game will fill the screen for about 30 seconds. Please do not touch the PC. Esc cancels.'
    $game = Start-Process $testGame "`"$logs`"" -Wait -PassThru
    if ($game.ExitCode -ne 0) {
        Write-Host "The fake game ended early (code $($game.ExitCode)). See stutter-test.log." -ForegroundColor Red
        exit 1
    }
    Start-Sleep 4  # the monitor reports the last stutter and closes the session
    if ($startedHere) { Start-Process $monitor '--stop' -Wait }
}

$truth = @(Read-Table $truthFile)
if (-not $truth) { Write-Host "No test run found in $logs" -ForegroundColor Red; exit 1 }
$first = [datetime]$truth[0].time
$found = @(Read-Table (Join-Path $logs 'stutters.tsv') | Where-Object {
    $_.game -like '*StutterTest.exe*' -and [datetime]$_.time -ge $first.AddSeconds(-15) -and [datetime]$_.time -le $first.AddSeconds(60)
})

Write-Result "Test run of $($truth[0].time)"
$passed = 0
$matched = @()
foreach ($step in $truth) {
    $from = ([datetime]$step.time).AddSeconds(-0.5)
    $to = ([datetime]$step.time).AddMilliseconds([int]$step.ms + 2000)
    $near = @($found | Where-Object { [datetime]$_.time -ge $from -and [datetime]$_.time -le $to })
    $matched += $near
    $right = @($near | Where-Object { "$($_.cause) $($_.culprit)" -match $step.expected })
    $what = "{0} {1} ms at {2}" -f $step.action, $step.ms, $step.time.Substring(11, 8)
    if ($right) {
        $passed++
        $r = $right[0]
        Write-Result ("PASS  {0,-28} -> {1} {2} ms, {3} {4} ({5})" -f $what, $r.kind, $r.frame_ms, $r.cause, $r.culprit, $r.confidence) Green
    } elseif ($near) {
        $r = $near[0]
        Write-Result ("FAIL  {0,-28} -> expected '{1}' but got {2} {3} ({4})" -f $what, $step.expected, $r.cause, $r.culprit, $r.confidence) Red
    } else {
        Write-Result ("FAIL  {0,-28} -> not detected" -f $what) Red
    }
}
$extra = @($found | Where-Object { $matched -notcontains $_ })
Write-Result "$passed of $($truth.Count) steps passed, $($extra.Count) extra stutters outside the planned ones"
foreach ($r in $extra) { Write-Result ("      extra: {0} {1} {2} ms, {3} {4}" -f $r.time, $r.kind, $r.frame_ms, $r.cause, $r.culprit) Yellow }
$monitorLog = Join-Path $logs 'monitor.log'
$health = if (Test-Path $monitorLog) { Select-String -Path $monitorLog -Pattern 'StutterTest\.exe.* self: (.*)$' }
$health = $health | Select-Object -Last 1
if ($health) { Write-Result "The monitor itself used: $($health.Matches[0].Groups[1].Value)" }

$report | Set-Content $resultFile -Encoding UTF8
Write-Host "`nSaved in $resultFile"
if ($passed -ne $truth.Count) { exit 1 }
