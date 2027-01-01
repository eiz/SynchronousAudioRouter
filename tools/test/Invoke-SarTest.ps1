<#
.SYNOPSIS
    Runs the SynchronousAudioRouter test harness on this machine.

.DESCRIPTION
    Installs the driver package, the software clock and the SarAsio test
    configuration, then exercises endpoint creation and audio loopback across
    a matrix of endpoint counts, plus a scenario where the ASIO host is killed
    while WASAPI clients are streaming. Writes one JSON and one log per
    scenario to -ResultsDir, a summary.json, and copies the SarAsio logs.

    Intended for a disposable VM with test signing enabled (see README.md).
    Must run elevated. Exit code 0 when every scenario passed, 1 otherwise,
    2 when a scenario hung (SarTest.exe did not exit in time - usually a
    kernel-side hang; look at the scenario log's last line).

.EXAMPLE
    .\Invoke-SarTest.ps1 -PackageDir C:\sar\driver -ToolsDir C:\sar\tools -CertPath C:\sar\test.cer
#>
[CmdletBinding()]
param(
    # Directory with SynchronousAudioRouter.sys/.inf/.cat (the CI driver package).
    [Parameter(Mandatory)] [string]$PackageDir,
    # Directory with SarTest.exe, SarTestClock.dll and SarAsio.dll (the CI usermode package).
    [Parameter(Mandatory)] [string]$ToolsDir,
    # Certificate (.cer) the package was test-signed with; imported into Root and TrustedPublisher.
    [string]$CertPath,
    [string]$ResultsDir = (Join-Path (Get-Location) 'sartest-results'),
    [int[]]$EndpointCounts = @(1, 4, 8, 16),
    [int]$Channels = 2,
    [int]$Iterations = 3,
    [double]$Duration = 5,
    # Per-scenario wall clock limit before it is declared hung.
    [int]$TimeoutSeconds = 600,
    [switch]$SkipInstall,
    [switch]$SkipKillTest,
    # Any of issues, conformance, matrix, race, kill, formats, periods, delay,
    # contention, fuzz, unload, device, browser, and bursts, stalls, soak and
    # video, which are not in the default list. Installation always runs.
    [string[]]$Scenarios = @('issues', 'conformance', 'matrix', 'race', 'kill', 'formats', 'periods', 'delay', 'contention', 'fuzz', 'unload', 'device', 'browser'),
    # Run every scenario with this extra delay, in milliseconds, set on the
    # playback endpoints. They then report their delay to Windows, which moves
    # audio in packets instead of following the position register, so this is
    # the whole suite on the driver's other path. 0: they report none.
    [int]$ReportDelay = 0,
    # How long each of the two soak scenarios streams.
    [int]$SoakSeconds = 600,
    [int]$RaceCycles = 10,
    # Extra idle time between the race and the kill scenario, on top of
    # waiting for the endpoint builder to go idle (diagnostics).
    [int]$PostRaceDelaySeconds = 0,
    # For runs under fault injection (Driver Verifier's low resources
    # simulation fails the driver's allocations at random): a scenario that
    # fails is recorded as "tolerated" and does not fail the run. A hang still
    # does, and a bugcheck ends the run whatever this says.
    [switch]$SurviveOnly,
    # Wait after installation until the machine has been up this long before
    # the first scenario. Fault injection starts a set number of minutes
    # after boot, so that the driver can be installed without it.
    [int]$StartAfterUptimeMinutes = 0,
    # The driver under test is the C++ driver of releases up to 0.13: where
    # the current driver deliberately differs (section 13 of the driver
    # specification), expect the old behaviour.
    [switch]$LegacyDriver,
    # How long the fuzz scenario sends malformed requests, and its seed (a
    # new one each run when 0; the scenario's log and results name it).
    [int]$FuzzSeconds = 60,
    [long]$FuzzSeed = 0,
    # The contention scenario fails if opening or closing one host's filter
    # took longer than this while another host was being created or closed.
    # 0 records the times without judging them.
    [int]$ContentionLimitMs = 0,
    # A directory with another build of SarTest.exe, SarAsio.dll and
    # SarTestClock.dll to run every scenario with, once the ones in -ToolsDir
    # have installed the driver: the 32-bit builds, to put a 32-bit host and
    # 32-bit clients on the 64-bit driver. (Only a 64-bit program can install
    # a driver on 64-bit Windows.)
    [string]$ScenarioToolsDir
)

$ErrorActionPreference = 'Stop'

# Any terminating error ends up in the log with its location, and the
# script exits non-zero instead of letting the exception escape the caller's
# output redirection.
# Windows' own sounds (a device connecting, a notification) play on the
# default playback endpoint, which is a SAR endpoint whenever one exists. The
# loopback check then hears them as frames that are not the test signal:
# always the same run lengths, and only bits 8 and up of each sample
# disturbed, since the sounds are 16-bit. The user's sound scheme is emptied
# for the run and put back afterwards.
$script:soundEvents = @()
# Waits until a WASAPI client started by this script is streaming, and then
# long enough for its streams to have started and carried the signal. What
# is done to the host next has to land while they run, and how long the
# client takes to get that far varies (finding the endpoints, letting them
# settle, opening every stream).
function Wait-SarStreaming([System.Diagnostics.Process]$Process, [string]$Log) {
    $by = (Get-Date).AddSeconds(30)
    while ((Get-Date) -lt $by -and -not $Process.HasExited -and
           -not (Select-String -Path $Log -Pattern 'Streaming on' -Quiet -ErrorAction SilentlyContinue)) {
        Start-Sleep -Milliseconds 250
    }
    Start-Sleep -Seconds 3
}

function Disable-SystemSounds {
    $apps = Get-Item 'HKCU:\AppEvents\Schemes\Apps' -ErrorAction SilentlyContinue
    if (-not $apps) { return }
    foreach ($appName in $apps.GetSubKeyNames()) {
        $app = $apps.OpenSubKey($appName)
        foreach ($eventName in $app.GetSubKeyNames()) {
            $current = $app.OpenSubKey("$eventName\.Current", $true)
            if (-not $current) { continue }
            $value = $current.GetValue('', $null, 'DoNotExpandEnvironmentNames')
            if ($value) {
                $script:soundEvents += [pscustomobject]@{
                    key = "$appName\$eventName\.Current"; value = $value; kind = $current.GetValueKind('')
                }
                $current.SetValue('', '', 'String')
            }
            $current.Close()
        }
        $app.Close()
    }
    Write-Host "==> Silenced $($script:soundEvents.Count) Windows sound events for the run"
}

function Restore-SystemSounds {
    $apps = Get-Item 'HKCU:\AppEvents\Schemes\Apps' -ErrorAction SilentlyContinue
    foreach ($event in $script:soundEvents) {
        $current = if ($apps) { $apps.OpenSubKey($event.key, $true) }
        if ($current) {
            $current.SetValue('', $event.value, $event.kind)
            $current.Close()
        }
    }
    $script:soundEvents = @()
}

trap {
    Write-Host "FATAL: $_"
    Write-Host $_.ScriptStackTrace
    Restore-SystemSounds
    exit 1
}

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal $identity
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Invoke-SarTest.ps1 must run elevated.'
}

# A misspelled group would otherwise be skipped without a word, and the run
# would pass having tested nothing. Accept "a,b" as one argument too, which
# is how the list arrives through powershell -File.
$knownScenarios = 'issues', 'conformance', 'matrix', 'race', 'kill', 'formats', 'periods', 'bursts', 'stalls', 'soak', 'delay', 'contention', 'fuzz', 'unload', 'device', 'browser', 'video'
$Scenarios = @($Scenarios | ForEach-Object { $_ -split ',' } |
    ForEach-Object { $_.Trim() } | Where-Object { $_ })
$unknownScenarios = @($Scenarios | Where-Object { $knownScenarios -notcontains $_ })
if ($unknownScenarios) {
    throw "Unknown scenario group(s): $($unknownScenarios -join ', '). Known: $($knownScenarios -join ', ')."
}

$sarTest = Join-Path $ToolsDir 'SarTest.exe'
$sarAsio = Join-Path $ToolsDir 'SarAsio.dll'
$clock = Join-Path $ToolsDir 'SarTestClock.dll'
$inf = Join-Path $PackageDir 'SynchronousAudioRouter.inf'
foreach ($required in $sarTest, $sarAsio, $clock) {
    if (-not (Test-Path $required)) { throw "Missing: $required" }
}
if (-not $SkipInstall -and -not (Test-Path $inf)) { throw "Missing: $inf" }

New-Item -ItemType Directory -Force -Path $ResultsDir | Out-Null
$ResultsDir = (Resolve-Path $ResultsDir).Path
# A run that dies before the end must not leave an earlier run's verdict.
Remove-Item (Join-Path $ResultsDir 'summary.json') -ErrorAction SilentlyContinue
$summary = [ordered]@{
    started = (Get-Date).ToString('o')
    machine = $env:COMPUTERNAME
    os = (Get-CimInstance Win32_OperatingSystem).Version
    scenarios = @()
}

# Runs one SarTest scenario, capturing stdout and the results JSON.
function Invoke-Scenario {
    param([string]$Name, [string[]]$Arguments, [int]$Timeout = $TimeoutSeconds)

    $log = Join-Path $ResultsDir "$Name.log"
    $json = Join-Path $ResultsDir "$Name.json"
    $argList = @($Arguments) + @('--results', "`"$json`"")
    if ($ReportDelay -and $argList -notcontains '--delay') { $argList += @('--delay', $ReportDelay) }
    Write-Host "==> $Name : SarTest $($argList -join ' ')"
    # So that a SarTest that dies without writing results isn't given the
    # results of an earlier run.
    Remove-Item $json -ErrorAction SilentlyContinue

    $proc = Start-Process -FilePath $sarTest -ArgumentList $argList -NoNewWindow -PassThru `
        -RedirectStandardOutput $log
    # Without touching Handle first, ExitCode reads as null after WaitForExit.
    $null = $proc.Handle
    $exited = $proc.WaitForExit($Timeout * 1000)
    $record = [ordered]@{ name = $Name; arguments = ($argList -join ' '); log = $log; results = $json }

    if (-not $exited) {
        Write-Warning "$Name did not exit within $Timeout s - treating as hung"
        try { $proc.Kill() } catch { }
        $record.outcome = 'hung'
        $record.exitCode = $null
        if (Test-Path $log) { $record.lastLine = (Get-Content $log -Tail 1) }
    } else {
        $record.exitCode = $proc.ExitCode
        $record.outcome = if ($proc.ExitCode -eq 0) { 'passed' } else { 'failed' }
    }

    if (Test-Path $json) {
        try { $record.summary = (Get-Content $json -Raw | ConvertFrom-Json) } catch { }
    }

    Write-Host "    -> $($record.outcome)"
    return $record
}

# Registers or unregisters SarAsio's COM classes. The driver's application
# routing only redirects to SarAsio when they are registered.
function Set-SarAsioRegistered {
    param([bool]$Registered)

    $regArgs = @('/s') + $(if ($Registered) { @() } else { @('/u') }) + @("`"$sarAsio`"")
    $proc = Start-Process regsvr32.exe -ArgumentList $regArgs -Wait -PassThru
    if ($proc.ExitCode -ne 0) {
        $message = "regsvr32 $($regArgs -join ' ') exited with $($proc.ExitCode)"
        # Without the classes registered, application routing redirects
        # nothing, and a scenario that relies on it would test nothing.
        if ($Registered) { throw $message }
        Write-Warning $message
    }
}

# Runs a host with application routing on and a WASAPI client in a process of
# its own. Passes when the loopback verifies and the client loaded
# SarAsio.dll. The client has no other reason to load it: it only does when
# the driver's registry filter redirected its device enumerator. A loopback
# alone also passes with routing off.
function Invoke-AppRoutingScenario {
    $name = 'app-routing'
    $record = [ordered]@{ name = $name }

    try { Set-SarAsioRegistered $true } catch {
        $record.outcome = 'error'
        $record.error = "$_"
        Write-Host "==> $name : $($record.error)"
        return $record
    }

    $hostLog = Join-Path $ResultsDir "$name-host.log"
    $hostJson = Join-Path $ResultsDir "$name-host.json"
    Write-Host "==> $name : host with application routing, client in its own process"
    $hostProc = Start-Process -FilePath $sarTest -NoNewWindow -PassThru -RedirectStandardOutput $hostLog `
        -ArgumentList (@('host', '--endpoints', 1, '--duration', 120, '--app-routing',
            '--results', "`"$hostJson`"") + $common)
    $null = $hostProc.Handle
    Start-Sleep -Seconds 5

    $log = Join-Path $ResultsDir "$name.log"
    $json = Join-Path $ResultsDir "$name.json"
    Remove-Item $json -ErrorAction SilentlyContinue
    $client = Start-Process -FilePath $sarTest -NoNewWindow -PassThru -RedirectStandardOutput $log `
        -ArgumentList @('wasapi', '--endpoints', 1, '--channels', $Channels, '--duration', $Duration,
            '--results', "`"$json`"")
    $null = $client.Handle

    # Look while the client runs; its module list is gone once it exits.
    $record.sarAsioLoaded = $false
    $powershell32 = "$env:SystemRoot\SysWOW64\WindowsPowerShell\v1.0\powershell.exe"
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while (-not $client.HasExited -and (Get-Date) -lt $deadline) {
        if (-not $record.sarAsioLoaded) {
            try {
                $record.sarAsioLoaded = [bool]((Get-Process -Id $client.Id).Modules |
                    Where-Object ModuleName -eq 'SarAsio.dll')
            } catch { }
        }
        if (-not $record.sarAsioLoaded -and (Test-Path $powershell32)) {
            # A 64-bit process is shown only the 64-bit modules of a 32-bit
            # one (the client, when the scenarios run with the 32-bit tools):
            # ask a 32-bit PowerShell as well.
            try {
                $answer = & $powershell32 -NoProfile -Command (
                    "[bool]((Get-Process -Id $($client.Id) -ErrorAction SilentlyContinue).Modules | " +
                    "Where-Object ModuleName -eq 'SarAsio.dll')")
                $record.sarAsioLoaded = "$answer".Trim() -eq 'True'
            } catch { }
        }
        Start-Sleep -Milliseconds 500
    }

    $exited = $client.HasExited
    if (-not $exited) { try { $client.Kill() } catch { } }
    $record.hostRunning = -not $hostProc.HasExited
    try { Stop-Process -Id $hostProc.Id -Force } catch { }
    $null = $hostProc.WaitForExit(60000)
    Set-SarAsioRegistered $false

    $record.exitCode = if ($exited) { $client.ExitCode } else { $null }
    $record.log = $log
    $record.results = $json
    $record.hostLog = $hostLog
    if (Test-Path $json) {
        try { $record.summary = (Get-Content $json -Raw | ConvertFrom-Json) } catch { }
    }

    if (-not $exited) {
        $record.outcome = 'hung'
    } elseif ($client.ExitCode -ne 0) {
        $record.outcome = 'failed'
    } elseif (-not $record.hostRunning) {
        $record.outcome = 'failed'
        $record.error = 'the host exited before the client finished'
    } elseif (-not $record.sarAsioLoaded) {
        $record.outcome = 'failed'
        $record.error = 'the client never loaded SarAsio.dll, so application routing was not in effect'
    } else {
        $record.outcome = 'passed'
    }

    Write-Host "    -> $($record.outcome)$(if ($record.error) { ': ' + $record.error })"
    return $record
}

# Plays tools\test\tone.html in Edge with application routing on and Edge's
# audio sandbox on or off, and checks that Edge's audio session is heard.
# Also records what the sandboxed audio service is allowed to load.
function Invoke-BrowserScenario {
    param([string]$Name, [bool]$Sandbox)

    $record = [ordered]@{ name = $Name; sandbox = $Sandbox }
    $edge = @("${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe",
              "$env:ProgramFiles\Microsoft\Edge\Application\msedge.exe") |
            Where-Object { Test-Path $_ } | Select-Object -First 1

    if (-not $edge) {
        Write-Host "==> $Name : skipped, Edge is not installed"
        $record.outcome = 'skipped'
        return $record
    }

    $policy = 'HKLM:\SOFTWARE\Policies\Microsoft\Edge'
    New-Item -Path $policy -Force | Out-Null
    Set-ItemProperty $policy HideFirstRunExperience 1 -Type DWord
    Set-ItemProperty $policy AutoplayAllowed 1 -Type DWord
    Set-ItemProperty $policy AudioSandboxEnabled ([int]$Sandbox) -Type DWord
    Get-Process msedge -ErrorAction SilentlyContinue | Stop-Process -Force

    # An Edge started while its installer replaces it exits without playing
    # (seen in long runs before Edge updates were turned off at the start).
    # Wait for an Edge installer still running.
    $updateWait = Get-Date
    $installers = @()
    while (((Get-Date) - $updateWait).TotalMinutes -lt 2) {
        $installers = @(Get-Process setup -ErrorAction SilentlyContinue |
            Where-Object { $_.Path -like '*\Microsoft\Edge\Application\*' })
        if (-not $installers) { break }
        Start-Sleep -Seconds 2
    }
    $record.edgeInstallerWaitSeconds = [math]::Round(((Get-Date) - $updateWait).TotalSeconds, 1)
    if ($installers) { $record.edgeInstallers = @($installers | ForEach-Object { $_.Path }) }
    $started = Get-Date

    try { Set-SarAsioRegistered $true } catch {
        $record.outcome = 'error'
        $record.error = "$_"
        return $record
    }

    $hostLog = Join-Path $ResultsDir "$Name-host.log"
    $hostJson = Join-Path $ResultsDir "$Name-host.json"
    Write-Host "==> $Name : host with application routing, Edge audio sandbox $(if ($Sandbox) { 'on' } else { 'off' })"
    $hostProc = Start-Process -FilePath $sarTest -NoNewWindow -PassThru -RedirectStandardOutput $hostLog `
        -ArgumentList (@('host', '--endpoints', 1, '--duration', 120, '--app-routing',
            '--results', "`"$hostJson`"") + $common)
    $null = $hostProc.Handle
    Start-Sleep -Seconds 8

    # Edge as the logged-on user without elevation, like a user starts it.
    $page = 'file:///' + ((Join-Path $PSScriptRoot 'tone.html') -replace '\\', '/')
    $userData = Join-Path $env:TEMP "sartest-edge-$Name"
    $edgeArgs = "--user-data-dir=`"$userData`" --no-first-run --no-default-browser-check " +
        "--autoplay-policy=no-user-gesture-required --enable-logging --v=0 `"$page`""
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().Name
    Register-ScheduledTask -TaskName 'SarTestEdge' -Force `
        -Action (New-ScheduledTaskAction -Execute $edge -Argument $edgeArgs) `
        -Principal (New-ScheduledTaskPrincipal -UserId $me -LogonType Interactive -RunLevel Limited) `
        -Settings (New-ScheduledTaskSettingsSet -MultipleInstances Parallel) | Out-Null

    # Wait for Edge's audio service to start (the page plays right away).
    # Edge once didn't come up at all, so a launch that produced no audio
    # service is retried once and then reported as such, not as silence.
    $record.edgeStarted = $false
    foreach ($attempt in 1..2) {
        Start-ScheduledTask -TaskName 'SarTestEdge'
        $deadline = (Get-Date).AddSeconds(20)
        while (-not $record.edgeStarted -and (Get-Date) -lt $deadline) {
            Start-Sleep -Milliseconds 500
            $record.edgeStarted = [bool](Get-CimInstance Win32_Process -Filter "Name='msedge.exe'" |
                Where-Object { $_.CommandLine -match 'audio\.mojom\.AudioService' })
        }
        if ($record.edgeStarted) { break }
        $taskResult = (Get-ScheduledTaskInfo -TaskName 'SarTestEdge').LastTaskResult
        Write-Warning "$Name : Edge's audio service didn't start (attempt $attempt, task result $taskResult)"
        Stop-ScheduledTask -TaskName 'SarTestEdge' -ErrorAction SilentlyContinue
        Get-Process msedge -ErrorAction SilentlyContinue | Stop-Process -Force
        Start-Sleep -Seconds 2
    }

    if (-not $record.edgeStarted) {
        $record.outcome = 'error'
        $record.error = "Edge's audio service never started"
        # What Edge was doing instead, for working out why.
        $record.edgeProcesses = @(Get-CimInstance Win32_Process |
            Where-Object { $_.Name -match '^(msedge|MicrosoftEdgeUpdate|setup|elevation_service)' } |
            ForEach-Object { "$($_.ProcessId) $($_.Name) $($_.CommandLine)" })
        $record.edgeVersion = (Get-Item $edge).VersionInfo.ProductVersion
        $debugLog = Join-Path $userData 'chrome_debug.log'
        if (Test-Path $debugLog) { Copy-Item $debugLog (Join-Path $ResultsDir "$Name-chrome_debug.log") }
        $record.edgeProcesses | ForEach-Object { Write-Host "    $_" }
        Unregister-ScheduledTask -TaskName 'SarTestEdge' -Confirm:$false -ErrorAction SilentlyContinue
        try { Stop-Process -Id $hostProc.Id -Force } catch { }
        $null = $hostProc.WaitForExit(60000)
        Set-SarAsioRegistered $false
        return $record
    }

    $meter = Invoke-Scenario $Name @('meter', '--duration', 20, '--process', 'msedge.exe') -Timeout 120
    foreach ($key in $meter.Keys) { if (-not $record.Contains($key)) { $record[$key] = $meter[$key] } }

    # Facts about Edge's audio service: its sandbox, its mitigation policies,
    # whether SarAsio.dll got loaded, and any Code Integrity block events.
    $record.audioProcesses = @(Get-CimInstance Win32_Process -Filter "Name='msedge.exe'" |
        Where-Object { $_.CommandLine -match 'audio\.mojom\.AudioService' } | ForEach-Object {
            $info = [ordered]@{
                pid = $_.ProcessId
                sandboxType = if ($_.CommandLine -match '--service-sandbox-type=(\S+)') { $Matches[1] } else { $null }
            }
            try {
                $m = Get-ProcessMitigation -Id $_.ProcessId
                $info.microsoftSignedOnly = "$($m.BinarySignature.MicrosoftSignedOnly)"
                $info.blockLowLabelImageLoads = "$($m.ImageLoad.BlockLowLabelImageLoads)"
                $info.blockRemoteImageLoads = "$($m.ImageLoad.BlockRemoteImageLoads)"
                $info.blockDynamicCode = "$($m.DynamicCode.BlockDynamicCode)"
            } catch { $info.mitigationError = "$_" }
            try {
                $info.sarAsioLoaded = [bool]((Get-Process -Id $_.ProcessId).Modules |
                    Where-Object ModuleName -eq 'SarAsio.dll')
            } catch { $info.modulesError = "$_" }
            [pscustomobject]$info
        })
    $record.sarAsioLoadedIn = @(Get-Process msedge -ErrorAction SilentlyContinue | Where-Object {
        try { $_.Modules | Where-Object ModuleName -eq 'SarAsio.dll' } catch { $false }
    } | ForEach-Object { $_.Id })
    $record.codeIntegrityEvents = @(Get-WinEvent -ErrorAction SilentlyContinue -FilterHashtable @{
            LogName = 'Microsoft-Windows-CodeIntegrity/Operational'; StartTime = $started } |
        Where-Object { $_.Message -match 'SarAsio' } | Select-Object -First 5 |
        ForEach-Object { "$($_.Id): $($_.Message)" })
    $record.audioProcesses | ForEach-Object { Write-Host "    audio service: $($_ | ConvertTo-Json -Compress)" }
    Write-Host "    SarAsio.dll loaded in msedge pids: $($record.sarAsioLoadedIn -join ', ')"
    $record.codeIntegrityEvents | ForEach-Object { Write-Host "    CI: $_" }

    # The meter only says that Edge was heard, and Edge is heard just as
    # well when application routing never came on. So also require signs
    # that it was on: the host still running, and, where Edge's audio
    # service is allowed to load it, SarAsio.dll inside Edge.
    $record.hostRunning = -not $hostProc.HasExited
    if ($record.outcome -eq 'passed') {
        if (-not $record.hostRunning) {
            $record.outcome = 'failed'
            $record.error = 'the host with application routing exited before the check finished'
        } elseif (-not $Sandbox -and -not $record.sarAsioLoadedIn) {
            $record.outcome = 'failed'
            $record.error = 'SarAsio.dll was not loaded in Edge, so application routing was not in effect'
        }
    }

    Stop-ScheduledTask -TaskName 'SarTestEdge' -ErrorAction SilentlyContinue
    Unregister-ScheduledTask -TaskName 'SarTestEdge' -Confirm:$false -ErrorAction SilentlyContinue
    Get-Process msedge -ErrorAction SilentlyContinue | Stop-Process -Force
    try { Stop-Process -Id $hostProc.Id -Force } catch { }
    $null = $hostProc.WaitForExit(60000)
    Set-SarAsioRegistered $false
    Start-Sleep -Seconds 5
    return $record
}

# Edge updates itself some minutes after boot, and an Edge started while it
# does exits without playing. Turn its updates off before they start.
# Plays avsync.html in Edge, a clip that flashes white and beeps at the same
# time, first on an endpoint that reports no delay and then on one that
# reports 150 ms more than the hardware's. Edge has to show the picture that
# much later against the sound the host gets. The flash is read off the
# screen, which on a VM without a GPU takes up to two frames, so the two are
# compared with each other and generously.
function Invoke-VideoScenario {
    $record = [ordered]@{ name = 'video-sync' }
    $edge = @("${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe",
              "$env:ProgramFiles\Microsoft\Edge\Application\msedge.exe") |
            Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $edge) {
        Write-Host '==> video-sync : skipped, Edge is not installed'
        $record.outcome = 'skipped'
        return $record
    }

    $policy = 'HKLM:\SOFTWARE\Policies\Microsoft\Edge'
    New-Item -Path $policy -Force | Out-Null
    Set-ItemProperty $policy HideFirstRunExperience 1 -Type DWord

    if (-not ('SarTestWindows' -as [type])) {
        Add-Type @"
using System; using System.Diagnostics; using System.Runtime.InteropServices;
public static class SarTestWindows {
    delegate bool EnumProc(IntPtr window, IntPtr parameter);
    struct RECT { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc callback, IntPtr parameter);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr window, out uint process);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr window, out RECT rect);
    [DllImport("user32.dll")] static extern bool SetWindowPos(IntPtr window, IntPtr after, int x, int y, int w, int h, uint flags);
    [DllImport("user32.dll")] static extern int GetSystemMetrics(int index);
    // Puts the windows of a program over everything else, over the whole screen.
    public static void Raise(string name) {
        EnumWindows((window, parameter) => {
            uint id; RECT rect;
            GetWindowThreadProcessId(window, out id);
            try { if (Process.GetProcessById((int)id).ProcessName != name) return true; } catch { return true; }
            if (IsWindowVisible(window) && GetWindowRect(window, out rect) && rect.Right - rect.Left >= 300 && rect.Bottom - rect.Top >= 200)
                SetWindowPos(window, new IntPtr(-1), 0, 0, GetSystemMetrics(0), GetSystemMetrics(1), 0x40);
            return true;
        }, IntPtr.Zero);
    }
}
"@
    }

    $page = 'file:///' + ((Join-Path $PSScriptRoot 'avsync.html') -replace '\\', '/')
    $edgeArgs = "--user-data-dir=`"$(Join-Path $env:TEMP 'sartest-edge-video')`" --no-first-run " +
        "--no-default-browser-check --autoplay-policy=no-user-gesture-required " +
        "--kiosk `"$page`" --edge-kiosk-type=fullscreen"
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().Name
    $lag = @{}

    foreach ($case in @(@{ name = 'off'; delay = 0 }, @{ name = '150'; delay = 150 })) {
        $log = Join-Path $ResultsDir "video-sync-$($case.name).log"
        $json = Join-Path $ResultsDir "video-sync-$($case.name).json"
        Remove-Item $json -ErrorAction SilentlyContinue
        Write-Host "==> video-sync : delay $($case.name)"
        $proc = Start-Process -FilePath $sarTest -NoNewWindow -PassThru -RedirectStandardOutput $log -ArgumentList @(
            'avsync', '--endpoints', 1, '--duration', 40, '--delay', $case.delay,
            '--sarasio', "`"$sarAsio`"", '--results', "`"$json`"")
        $null = $proc.Handle
        $by = (Get-Date).AddSeconds(20)
        while ((Get-Date) -lt $by -and -not (Select-String -Path $log -Pattern 'Host up' -Quiet -ErrorAction SilentlyContinue)) {
            Start-Sleep -Milliseconds 200
        }
        Start-Sleep -Seconds 3
        Register-ScheduledTask -TaskName 'SarTestVideo' -Force `
            -Action (New-ScheduledTaskAction -Execute $edge -Argument $edgeArgs) `
            -Principal (New-ScheduledTaskPrincipal -UserId $me -LogonType Interactive -RunLevel Limited) | Out-Null
        Start-ScheduledTask -TaskName 'SarTestVideo'
        foreach ($i in 1..5) {
            Start-Sleep -Seconds 2
            # An evaluation copy's reminder that it expires covers the screen.
            Get-Process LicensingUI -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
            [SarTestWindows]::Raise('msedge')
        }
        if (-not $proc.WaitForExit(90000)) { try { $proc.Kill() } catch { } }
        Get-Process msedge -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
        Unregister-ScheduledTask -TaskName 'SarTestVideo' -Confirm:$false -ErrorAction SilentlyContinue
        Start-Sleep -Seconds 2

        $result = if (Test-Path $json) { Get-Content $json -Raw | ConvertFrom-Json }
        if (-not $result -or $result.settledPairs -lt 5) {
            $record.outcome = 'failed'
            $record.error = "delay $($case.name): $([int]$result.beeps) beeps and $([int]$result.flashes) flashes, too few to compare"
            return $record
        }
        $lag[$case.name] = $result.pictureAfterSoundMs
    }

    # The delay reported is the period, the hardware's 10 ms and the 150 added;
    # without one Windows leaves out the first two as well.
    $record.withoutMs = [math]::Round($lag['off'], 1)
    $record.withMs = [math]::Round($lag['150'], 1)
    $record.shiftMs = [math]::Round($lag['150'] - $lag['off'], 1)
    $record.expectedShiftMs = 170
    $record.outcome = if ([math]::Abs($record.shiftMs - $record.expectedShiftMs) -le 40) { 'passed' } else { 'failed' }
    Write-Host "    the picture moved by $($record.shiftMs) ms, expected $($record.expectedShiftMs) -> $($record.outcome)"
    return $record
}

if ($Scenarios -contains 'browser') {
    $updatePolicy = 'HKLM:\SOFTWARE\Policies\Microsoft\EdgeUpdate'
    New-Item -Path $updatePolicy -Force | Out-Null
    Set-ItemProperty $updatePolicy UpdateDefault 0 -Type DWord
}

# Waits until Windows' audio endpoint builder has worked off the endpoint
# changes earlier scenarios caused, and returns the seconds waited. A burst
# of host restarts (the race) leaves it busy for a while, tearing down and
# rebuilding SAR endpoints one at a time; streams opened meanwhile stall in
# Activate/Initialize or fail. Idle: under 100 ms of its CPU per second for
# three seconds in a row.
function Wait-EndpointBuilderIdle {
    param([int]$TimeoutSeconds = 120)

    $svc = Get-CimInstance Win32_Service -Filter "Name='AudioEndpointBuilder'"
    $proc = if ($svc) { Get-Process -Id $svc.ProcessId -ErrorAction SilentlyContinue }
    $started = Get-Date

    if (-not $proc) { return 0 }

    $last = $proc.TotalProcessorTime.TotalMilliseconds
    $quiet = 0

    while (((Get-Date) - $started).TotalSeconds -lt $TimeoutSeconds -and $quiet -lt 3) {
        Start-Sleep -Seconds 1
        $proc.Refresh()
        $now = $proc.TotalProcessorTime.TotalMilliseconds
        if ($now - $last -lt 100) { $quiet++ } else { $quiet = 0 }
        $last = $now
    }

    return [math]::Round(((Get-Date) - $started).TotalSeconds, 1)
}

Disable-SystemSounds

# Windows Server images ship with the audio stack disabled.
foreach ($service in 'AudioEndpointBuilder', 'Audiosrv') {
    try {
        Set-Service -Name $service -StartupType Automatic
        Start-Service -Name $service
    } catch {
        Write-Warning "Couldn't start $service : $_"
    }
}

if (-not $SkipInstall) {
    if ($CertPath) {
        Write-Host "==> Trusting $CertPath"
        foreach ($store in 'Root', 'TrustedPublisher') {
            $out = & certutil.exe -addstore -f $store $CertPath 2>&1
            if ($LASTEXITCODE -ne 0) { throw "certutil -addstore $store failed: $($out -join ' ')" }
        }
    }

    $install = Invoke-Scenario 'install' @('install', '--inf', "`"$inf`"", '--clock', "`"$clock`"",
        '--endpoints', $EndpointCounts[0], '--channels', $Channels)
    $summary.scenarios += $install

    if ($install.outcome -ne 'passed') {
        $summary.finished = (Get-Date).ToString('o')
        $summary | ConvertTo-Json -Depth 8 | Set-Content (Join-Path $ResultsDir 'summary.json')
        throw 'Installation failed; see install.log'
    }
} else {
    # Still make sure the clock is registered and the configuration is ours.
    $summary.scenarios += Invoke-Scenario 'install' @('install', '--clock', "`"$clock`"",
        '--endpoints', $EndpointCounts[0], '--channels', $Channels)
}

if ($ScenarioToolsDir) {
    $sarTest = Join-Path $ScenarioToolsDir 'SarTest.exe'
    $sarAsio = Join-Path $ScenarioToolsDir 'SarAsio.dll'
    $clock = Join-Path $ScenarioToolsDir 'SarTestClock.dll'
    foreach ($required in $sarTest, $sarAsio, $clock) {
        if (-not (Test-Path $required)) { throw "Missing: $required" }
    }
    $summary.scenarioTools = $ScenarioToolsDir
    # Register this build's clock (a 32-bit build registers in the 32-bit
    # view of the registry) and write the configuration again.
    $summary.scenarios += Invoke-Scenario 'install-scenario-tools' @('install', '--clock', "`"$clock`"",
        '--endpoints', $EndpointCounts[0], '--channels', $Channels)
}

if ($StartAfterUptimeMinutes -gt 0) {
    $boot = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime
    $wait = [math]::Ceiling(($boot.AddMinutes($StartAfterUptimeMinutes) - (Get-Date)).TotalSeconds)
    if ($wait -gt 0) {
        Write-Host "==> Waiting $wait s for the machine to have been up $StartAfterUptimeMinutes minutes"
        Start-Sleep -Seconds $wait
    }
    $summary.startedScenariosAtUptimeMinutes = [math]::Round(((Get-Date) - $boot).TotalMinutes, 1)
}

$common = @('--sarasio', "`"$sarAsio`"", '--channels', $Channels)
if ($ReportDelay) {
    $common += @('--delay', $ReportDelay)
    $summary.reportDelay = $ReportDelay
}

if ($Scenarios -contains 'issues') {
    # Regression checks, one short host each, most for a GitHub issue.
    $summary.scenarios += Invoke-Scenario 'issue-133-control-panel' (
        @('control-panel', '--endpoints', 1) + $common) -Timeout 120
    $summary.scenarios += Invoke-Scenario 'issue-54-no-interface' (
        @('no-interface') + $common) -Timeout 120
    $summary.scenarios += Invoke-Scenario 'issue-15-endpoint-names' (
        @('endpoint-names') + $common) -Timeout 300
    # An endpoint name longer than the driver's 63 characters used to abort
    # the host process in SarAsio.
    $summary.scenarios += Invoke-Scenario 'long-endpoint-name' (
        @('host', '--endpoints', 1, '--duration', 2, '--id-prefix', 'SarTest-long',
          '--prefix', ('SarTestLongEndpointName' * 4)) + $common) -Timeout 120
    # Issue #2: after the host's sample rate or channel count changes, the
    # audio engine kept the endpoint's old format. The driver encodes the
    # format in each endpoint's interface name, so the same endpoint IDs in a
    # new format are new endpoints to Windows. Same IDs at 48 kHz, 96 kHz,
    # 48 kHz again, then mono; each must stream with the engine format
    # matching. (Mono, because Windows gives SAR endpoints with more than two
    # channels a stereo shared-mode format, so four channels can't be told
    # apart from a stale two.)
    $fmt = @('run', '--endpoints', 2, '--iterations', 1, '--duration', 3, '--prefix', 'SarTestFormat',
        '--expect-format', '--sarasio', "`"$sarAsio`"")
    $summary.scenarios += Invoke-Scenario 'format-48k' ($fmt + @('--rate', 48000, '--channels', 2))
    $summary.scenarios += Invoke-Scenario 'format-96k' ($fmt + @('--rate', 96000, '--channels', 2))
    $summary.scenarios += Invoke-Scenario 'format-48k-again' ($fmt + @('--rate', 48000, '--channels', 2))
    $summary.scenarios += Invoke-Scenario 'format-mono' ($fmt + @('--rate', 48000, '--channels', 1))
    # Application routing on: from then on the driver's registry filter sees
    # every registry value query on the machine. With SarAsio's COM classes
    # registered, the harness's own WASAPI client also goes through SarAsio's
    # device enumerator wrapper.
    $summary.scenarios += Invoke-AppRoutingScenario
}

if ($Scenarios -contains 'conformance') {
    # Every request of the control interface, the failing ones included, sent
    # to the driver directly; then a stream on a section whose audio area is
    # not a multiple of 64 KiB, which SarAsio never asks for.
    $conformance = @('conformance', '--registry-filter')
    if ($LegacyDriver) { $conformance += '--legacy-quirks' }
    $summary.scenarios += Invoke-Scenario 'conformance' $conformance -Timeout 300
}

if ($Scenarios -contains 'matrix') {
    foreach ($count in $EndpointCounts) {
        $summary.scenarios += Invoke-Scenario "run-${count}x${Channels}" (
            @('run', '--endpoints', $count, '--iterations', $Iterations, '--duration', $Duration) + $common)
    }
}

# Timeline of SAR interface and endpoint state changes across the race, kill
# and recovery scenarios, for lining up with what their clients saw.
$watchProc = $null
if ($Scenarios -contains 'race' -or $Scenarios -contains 'kill') {
    $watchStop = Join-Path $ResultsDir 'watch.stop'
    $watchJson = Join-Path $ResultsDir 'watch.json'
    Remove-Item $watchStop -ErrorAction SilentlyContinue
    $watchProc = Start-Process -FilePath $sarTest -NoNewWindow -PassThru `
        -RedirectStandardOutput (Join-Path $ResultsDir 'watch.log') `
        -ArgumentList @('watch', '--duration', 3600, '--stop-file', "`"$watchStop`"",
            '--results', "`"$watchJson`"")
    $null = $watchProc.Handle
}

if ($Scenarios -contains 'race') {
    # Start and stop the host over and over while other threads keep opening
    # streams on its endpoints: the start-up race reported against
    # many-endpoint setups.
    $count = $EndpointCounts[-1]
    $summary.scenarios += Invoke-Scenario "race-${count}x${Channels}" (
        @('race', '--endpoints', $count, '--cycles', $RaceCycles, '--up', 3, '--down', 200,
          '--openers', 4) + $common)
}

if ($Scenarios -contains 'race') {
    # Let the endpoint builder catch up with the race before the kill
    # scenario, so recovery-after-kill measures recovery from a killed host
    # rather than the race's aftermath. How long that takes is the race's
    # cost to Windows; a builder still busy after two minutes fails.
    $settleTimeout = 120
    $waited = Wait-EndpointBuilderIdle -TimeoutSeconds $settleTimeout
    Write-Host "==> settle-after-race : endpoint builder idle after $waited s"
    $summary.scenarios += [ordered]@{
        name = 'settle-after-race'
        outcome = if ($waited -lt $settleTimeout) { 'passed' } else { 'failed' }
        seconds = $waited
    }

    if ($PostRaceDelaySeconds -gt 0) {
        Write-Host "==> idling another $PostRaceDelaySeconds s"
        Start-Sleep -Seconds $PostRaceDelaySeconds
    }
}

if (-not $SkipKillTest -and $Scenarios -contains 'kill') {
    # Kill the ASIO host while WASAPI clients are streaming, then check that a
    # fresh host can still create endpoints afterwards.
    $count = $EndpointCounts[-1]
    $hostLog = Join-Path $ResultsDir 'kill-host.log'
    $hostJson = Join-Path $ResultsDir 'kill-host.json'
    Write-Host "==> kill-host : starting a host with $count endpoint pairs"
    $hostProc = Start-Process -FilePath $sarTest -NoNewWindow -PassThru -RedirectStandardOutput $hostLog `
        -ArgumentList (@('host', '--endpoints', $count, '--duration', 120, '--results', "`"$hostJson`"") + $common)
    $null = $hostProc.Handle
    Start-Sleep -Seconds 5

    $wasapiLog = Join-Path $ResultsDir 'kill-host-wasapi.log'
    $wasapiJson = Join-Path $ResultsDir 'kill-host-wasapi.json'
    Remove-Item $wasapiJson -ErrorAction SilentlyContinue
    $wasapiProc = Start-Process -FilePath $sarTest -NoNewWindow -PassThru -RedirectStandardOutput $wasapiLog `
        -ArgumentList @('wasapi', '--endpoints', $count, '--channels', $Channels, '--duration', 15,
            '--expect-invalidation', '--results', "`"$wasapiJson`"")
    $null = $wasapiProc.Handle
    Wait-SarStreaming $wasapiProc $wasapiLog

    # A host that already died on its own isn't killed mid-stream.
    $hostAliveAtKill = -not $hostProc.HasExited
    Write-Host "==> kill-host : killing the host mid-stream"
    try { Stop-Process -Id $hostProc.Id -Force } catch { }
    $hostExited = $hostProc.WaitForExit(60000)
    $wasapiExited = $wasapiProc.WaitForExit(60000)
    if (-not $wasapiExited) { try { $wasapiProc.Kill() } catch { } }

    # Both processes exiting only shows that nothing hung. The scenario is
    # about streams that were running when the host went away, so also
    # require that: every stream started, every recording stream got the
    # signal first, and every stream noticed the host going.
    $killStreams = @()
    if (Test-Path $wasapiJson) {
        try { $killStreams = @((Get-Content $wasapiJson -Raw | ConvertFrom-Json).wasapi.streams) } catch { }
    }
    $kill = [ordered]@{
        name = 'kill-host'
        hostAliveAtKill = $hostAliveAtKill
        hostExited = $hostExited
        wasapiExited = $wasapiExited
        wasapiExitCode = if ($wasapiExited) { $wasapiProc.ExitCode } else { $null }
        streams = $killStreams.Count
        streamsStarted = @($killStreams | Where-Object started).Count
        # A stream noticed if its device was invalidated at least once.
        # (Its deviceInvalidated flag is only set once it has given up
        # reopening, which the last streams to be told may not have had
        # the time to do when the client ends.)
        streamsInvalidated = @($killStreams | Where-Object { $_.invalidations -gt 0 }).Count
        capturesWithSignal = @($killStreams |
            Where-Object { $_.direction -eq 'capture' -and $_.validFrames -gt 0 }).Count
        log = $hostLog
        wasapiLog = $wasapiLog
    }

    if (-not ($hostExited -and $wasapiExited)) {
        $kill.outcome = 'hung'
    } elseif (-not $hostAliveAtKill) {
        $kill.outcome = 'failed'
        $kill.error = 'the host had already exited when it was to be killed'
    } elseif ($wasapiProc.ExitCode -ne 0) {
        $kill.outcome = 'failed'
        $kill.error = "the WASAPI client exited with $($wasapiProc.ExitCode)"
    } elseif ($kill.streamsStarted -ne 2 * $count -or $kill.capturesWithSignal -ne $count) {
        $kill.outcome = 'failed'
        $kill.error = 'not every stream was running when the host was killed'
    } elseif ($kill.streamsInvalidated -ne 2 * $count) {
        $kill.outcome = 'failed'
        $kill.error = 'not every stream noticed the host going away'
    } else {
        $kill.outcome = 'passed'
    }

    Write-Host "    -> $($kill.outcome)$(if ($kill.error) { ': ' + $kill.error })"
    $summary.scenarios += $kill

    # Let the endpoint builder catch up with the kill before the next host
    # starts. It takes a killed host's endpoints down one at a time and is
    # still at it after both processes have gone; a host started meanwhile
    # gets its endpoints and then has some of them taken away again. How
    # long the builder needs is the kill's cost to Windows; one that is
    # still busy after two minutes fails.
    $settleTimeout = 120
    $waited = Wait-EndpointBuilderIdle -TimeoutSeconds $settleTimeout
    Write-Host "==> settle-after-kill : endpoint builder idle after $waited s"
    $summary.scenarios += [ordered]@{
        name = 'settle-after-kill'
        outcome = if ($waited -lt $settleTimeout) { 'passed' } else { 'failed' }
        seconds = $waited
    }

    $summary.scenarios += Invoke-Scenario 'recovery-after-kill' (
        @('run', '--endpoints', $count, '--iterations', 1, '--duration', $Duration) + $common)
}

if ($watchProc) {
    New-Item -ItemType File -Path $watchStop -Force | Out-Null
    if (-not $watchProc.WaitForExit(30000)) { try { $watchProc.Kill() } catch { } }
}

if ($Scenarios -contains 'formats') {
    # The formats and sizes the other scenarios never use. Each one changes
    # the layout the host asks the driver for, and with it the driver's
    # buffer arithmetic: sample rates other than 48 and 96 kHz, ASIO periods
    # shorter than 480 frames, endpoints wider than stereo up to the limit of
    # 32 channels, and twice as many endpoints as the matrix goes to.
    $fmt = @('run', '--endpoints', 1, '--iterations', 1, '--duration', 3, '--prefix', 'SarTestFormats',
        '--sarasio', "`"$sarAsio`"")
    try {
        foreach ($rate in 44100, 88200, 176400, 192000) {
            # 10 ms, the audio engine's own period, at every rate.
            $env:SAR_TEST_CLOCK_FRAMES = "$([int]($rate / 100))"
            $summary.scenarios += Invoke-Scenario "rate-$rate" (
                $fmt + @('--rate', $rate, '--channels', 2, '--expect-format'))
        }
        foreach ($frames in 64, 128, 256) {
            $env:SAR_TEST_CLOCK_FRAMES = "$frames"
            $summary.scenarios += Invoke-Scenario "period-$frames" ($fmt + @('--rate', 48000, '--channels', 2))
        }
    } finally {
        Remove-Item Env:SAR_TEST_CLOCK_FRAMES -ErrorAction SilentlyContinue
    }
    foreach ($wide in 4, 8, 32) {
        $summary.scenarios += Invoke-Scenario "channels-$wide" ($fmt + @('--rate', 48000, '--channels', $wide))
    }
    # The hardware interface's sample type, which SarAsio gives its own
    # channels too. With a 32-bit float interface it converts every sample
    # on the way between the host and the endpoints, which stay integer; with
    # a 24-bit one the endpoints' samples are three bytes.
    try {
        foreach ($samples in 'float32', 'int24') {
            $env:SAR_TEST_CLOCK_SAMPLES = $samples
            $summary.scenarios += Invoke-Scenario "samples-$samples" ($fmt + @('--rate', 48000, '--channels', 2))
        }
    } finally {
        Remove-Item Env:SAR_TEST_CLOCK_SAMPLES -ErrorAction SilentlyContinue
    }
    $summary.scenarios += Invoke-Scenario 'endpoints-32x2' (
        @('run', '--endpoints', 32, '--iterations', 1, '--duration', $Duration) + $common)
    $null = Wait-EndpointBuilderIdle -TimeoutSeconds 180
}

if ($Scenarios -contains 'periods') {
    # The host's ASIO buffer size decides which periods Windows' audio engine
    # may use: at least two buffers, or one if they are as long as the
    # engine's own 10 ms. Windows keeps what it finds when it first sees an
    # endpoint, so these run the same one through several sizes. Two buffers
    # of 256 or 384 frames don't fit in 10 ms, and every stream gets a longer
    # period; with the small ones only a stream that asks gets a shorter one.
    # From 512 frames on one buffer alone is longer than 10 ms (issues #40 and
    # #140). The engine can't do more than 100 ms, so of the clock's sizes, up
    # to 8192 frames, SAR has to offer those up to 4096.
    #
    # To change what Windows has kept, SarAsio has it look at the endpoint
    # again, which invalidates the streams that are open. The second run with
    # 384 has nothing to change, so SarAsio must leave the endpoint alone.
    $periods = @('run', '--endpoints', 1, '--iterations', 1, '--duration', 5, '--prefix', 'SarTestPeriods',
        '--rate', 48000, '--channels', 2, '--sarasio', "`"$sarAsio`"")
    # A virtual machine that stands still for 20 ms costs a few jumps in the
    # signal. With 384 frames and a period of 10 ms there were 33 and more on
    # Windows 11, in every run.
    $clean = @('--max-discontinuities', 10)
    try {
        foreach ($case in @(
            @{ name = '96'; frames = 96; expect = 480 }
            @{ name = '384'; frames = 384; expect = 768; more = $clean }
            @{ name = '384-again'; frames = 384; expect = 768; unchanged = $true }
            @{ name = '480'; frames = 480; expect = 480 }
            @{ name = '512'; frames = 512; expect = 512; more = @('--max-discontinuities', 0) }
            @{ name = '1024'; frames = 1024; expect = 1024; more = @('--max-discontinuities', 0) }
            @{ name = '4096'; frames = 4096; expect = 4096; more = @('--max-discontinuities', 0) }
            @{ name = '256'; frames = 256; expect = 512 }
            @{ name = '96-shortest'; frames = 96; expect = 192; more = @('--engine-period', 'min') }
            @{ name = '32-shortest'; frames = 32; expect = 96; more = @('--engine-period', 'min') })) {
            $env:SAR_TEST_CLOCK_FRAMES = "$($case.frames)"
            $env:SAR_TEST_CLOCK_MAX = '8192'
            $started = Get-Date
            $record = Invoke-Scenario "engine-period-$($case.name)" (
                $periods + @('--expect-max-buffer', 4096, '--expect-period', $case.expect) + @($case.more | Where-Object { $null -ne $_ }))
            $record.refreshes = @(Get-ChildItem "$env:APPDATA\SynchronousAudioRouter\logs" -File -Recurse -ErrorAction SilentlyContinue |
                Where-Object { $_.LastWriteTime -ge $started -and $_.Name -match '\.INFO\.' } |
                Select-String -Pattern 'refreshing it' -SimpleMatch).Count
            Write-Host "    SarAsio had Windows look again $($record.refreshes) times"
            if ($case.unchanged -and $record.refreshes) {
                $record.outcome = 'failed'
                $record.error = 'SarAsio refreshed an endpoint whose period had not changed'
                Write-Host "    -> failed: $($record.error)"
            }
            $summary.scenarios += $record
        }
    } finally {
        Remove-Item Env:SAR_TEST_CLOCK_FRAMES, Env:SAR_TEST_CLOCK_MAX -ErrorAction SilentlyContinue
    }
}

if ($Scenarios -contains 'bursts') {
    # A hardware interface that makes its callbacks in bursts: a driver that
    # polls its device every 10 ms hands the host those 10 ms as several
    # callbacks back to back, and carries over what does not fill one. The
    # endpoints' position then moves in jumps instead of evenly.
    #
    # With a callback size that divides 10 ms (240 and 120 frames at 48 kHz)
    # every burst is exactly the half buffer Windows refills at a time, and
    # the streams are clean. With one that does not (256, 128, 64) Windows
    # loses track and the streams have discontinuities; how many depends on
    # where in the pattern a stream happens to start, which is why each case
    # starts its streams four times. That is how SAR has always behaved, with
    # either driver, and these cases are here to measure it: the group is not
    # part of the default run.
    $burst = @('run', '--endpoints', 1, '--iterations', 4, '--duration', 3, '--prefix', 'SarTestBursts',
        '--sarasio', "`"$sarAsio`"", '--rate', 48000, '--channels', 2)
    try {
        $env:SAR_TEST_CLOCK_BURST = '480'
        foreach ($frames in 240, 120, 256, 128, 64) {
            $env:SAR_TEST_CLOCK_FRAMES = "$frames"
            $summary.scenarios += Invoke-Scenario "burst-$frames" $burst
        }
    } finally {
        Remove-Item Env:SAR_TEST_CLOCK_BURST, Env:SAR_TEST_CLOCK_FRAMES -ErrorAction SilentlyContinue
    }
}

if ($Scenarios -contains 'delay') {
    # Endpoints that tell Windows how late they are heard. Each case checks
    # that a stream's clock is behind by exactly that, for the same endpoints
    # with and without it in turn, and for many streams started one after
    # another. The ASIO periods are ones that do not fill a packet (10 ms)
    # evenly, where the host's position is in the middle of one most of the
    # time.
    $delay = @('delay', '--endpoints', 1, '--prefix', 'SarTestDelay', '--sarasio', "`"$sarAsio`"")
    $summary.scenarios += Invoke-Scenario 'delay' ($delay + @('--delays', '0,1,50,150,0,500', '--starts', 4))
    try {
        $env:SAR_TEST_CLOCK_LATENCY = '1200'
        $summary.scenarios += Invoke-Scenario 'delay-hardware' ($delay + @('--delays', '1,20', '--shared-only'))
        Remove-Item Env:SAR_TEST_CLOCK_LATENCY
        foreach ($frames in 64, 128, 256) {
            $env:SAR_TEST_CLOCK_FRAMES = "$frames"
            $summary.scenarios += Invoke-Scenario "delay-period-$frames" (
                $delay + @('--delays', '0,100', '--starts', 6))
        }
        $env:SAR_TEST_CLOCK_FRAMES = '441'
        $summary.scenarios += Invoke-Scenario 'delay-rate-44100' ($delay + @('--delays', '0,100', '--rate', 44100, '--starts', 4))
        # Buffers of at least three periods, which the driver has to ignore
        # for packets: Windows does not take them longer than its own period.
        # (Without packets shared-mode streams do not open with this.)
        $summary.scenarios += Invoke-Scenario 'delay-buffer-3-periods' (
            $delay + @('--delays', '100', '--rate', 44100, '--wavert-min-frames', 3))
    } finally {
        Remove-Item Env:SAR_TEST_CLOCK_FRAMES, Env:SAR_TEST_CLOCK_LATENCY -ErrorAction SilentlyContinue
    }
}

if ($Scenarios -contains 'stalls') {
    # A host that misses its deadline: the clock stands still once a second,
    # and then catches up with callbacks back to back, or, after the longest
    # stall, leaves them out. In the "late" cases it is Windows that misses
    # its deadline, because every processor is kept from its audio thread for
    # a while. Either is heard, so glitches are reported and not judged. What
    # matters is that the streams go on, and that a clock that is told a delay
    # is still right at the end: Windows loses audio each time, and does not
    # allow for it in the clock itself. Without a delay the clock is up to two
    # periods out after the first few, and stays there.
    $stall = @('delay', '--endpoints', 1, '--prefix', 'SarTestStall', '--sarasio', "`"$sarAsio`"", '--clicks', 32)
    try {
        foreach ($frames in 480, 128) {
            $env:SAR_TEST_CLOCK_FRAMES = "$frames"
            foreach ($ms in 15, 40, 200) {
                $env:SAR_TEST_CLOCK_STALL = "$ms"
                $summary.scenarios += Invoke-Scenario "stall-$ms-period-$frames" ($stall + @('--delays', 100))
            }
            Remove-Item Env:SAR_TEST_CLOCK_STALL
            foreach ($ms in 25, 45, 90) {
                $summary.scenarios += Invoke-Scenario "late-$ms-period-$frames" ($stall + @('--delays', 100, '--hog', $ms))
            }
        }
        Remove-Item Env:SAR_TEST_CLOCK_FRAMES
        $env:SAR_TEST_CLOCK_STALL = '40'
        $summary.scenarios += Invoke-Scenario 'stall-40-no-delay' ($stall + @('--delays', 0, '--tolerance', 25))
    } finally {
        Remove-Item Env:SAR_TEST_CLOCK_STALL, Env:SAR_TEST_CLOCK_FRAMES -ErrorAction SilentlyContinue
    }
}

if ($Scenarios -contains 'soak') {
    # Long enough for a count to drift or wrap a buffer many times over: the
    # loopback on four endpoint pairs, and then a stream whose clock is
    # checked four times a second for as long.
    $summary.scenarios += Invoke-Scenario 'soak-run' (
        @('run', '--endpoints', 4, '--iterations', 1, '--duration', $SoakSeconds) + $common) `
        -Timeout ($SoakSeconds + 300)
    $summary.scenarios += Invoke-Scenario 'soak-delay' (
        @('delay', '--endpoints', 1, '--prefix', 'SarTestSoak', '--sarasio', "`"$sarAsio`"", '--shared-only',
          '--delays', $ReportDelay, '--clicks', (4 * $SoakSeconds))) `
        -Timeout ($SoakSeconds + 300)
}

if ($Scenarios -contains 'contention') {
    # One host stays up while another with 64 endpoints is created and closed
    # five times, and every open and close of the first host's playback
    # filter is timed. Kernel streaming serializes filter opens across the
    # whole device, so this is what one host's start and stop cost the
    # clients of every other.
    $contention = @('contention', '--endpoints', 32, '--rounds', 5)
    if ($ContentionLimitMs -gt 0) { $contention += @('--max-wait-ms', $ContentionLimitMs) }
    $summary.scenarios += Invoke-Scenario 'contention' $contention
    $null = Wait-EndpointBuilderIdle -TimeoutSeconds 180
}

if ($Scenarios -contains 'fuzz') {
    # Malformed control and kernel streaming requests from several threads,
    # sent as a user without administrator rights, while endpoints come and
    # go. It passes if no request is left hanging; a bugcheck ends the run.
    # It runs before the unload scenario, so that memory its requests leaked
    # in the driver shows there.
    $fuzz = @('fuzz', '--seconds', $FuzzSeconds, '--restricted')
    if ($FuzzSeed -ne 0) { $fuzz += @('--seed', $FuzzSeed) }
    $summary.scenarios += Invoke-Scenario 'fuzz' $fuzz -Timeout ($FuzzSeconds + 300)
    # It leaves Windows' endpoint builder with a few hundred endpoints to
    # forget; the driver has to work once that has settled.
    $null = Wait-EndpointBuilderIdle -TimeoutSeconds 180
    $summary.scenarios += Invoke-Scenario 'run-after-fuzz' (
        @('run', '--endpoints', $EndpointCounts[0], '--iterations', 1, '--duration', $Duration) + $common)
}

# Stops the driver after the scenarios before it have used it: disables the
# SAR device, waits for the driver to unload, enables the device again and
# waits for the driver to come back. Driver Verifier checks a driver's pool
# allocations when it unloads and bugchecks on any that are left, so with
# Verifier on this is where memory leaked by the earlier scenarios shows.
# Without it, this still catches a driver that cannot be stopped or does not
# come back.
function Invoke-UnloadScenario {
    param([string]$Name)

    $record = [ordered]@{ name = $Name }
    $hardwareId = 'SW\{0BCFFA5C-E754-48CF-A783-A64C0DC0BB2C}'
    $driverState = {
        $driver = Get-CimInstance Win32_SystemDriver -Filter "Name='SynchronousAudioRouter'" `
            -ErrorAction SilentlyContinue
        if ($driver) { $driver.State } else { 'absent' }
    }
    $waitForState = {
        param([string]$State, [int]$Seconds)
        $start = Get-Date
        while (((Get-Date) - $start).TotalSeconds -lt $Seconds -and (& $driverState) -ne $State) {
            Start-Sleep -Milliseconds 500
        }
        [math]::Round(((Get-Date) - $start).TotalSeconds, 1)
    }

    Write-Host "==> $Name : disabling the SAR device and waiting for the driver to unload"
    $device = Get-PnpDevice -Class MEDIA -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object { $_.HardwareID -contains $hardwareId } | Select-Object -First 1
    $record.stateBefore = & $driverState

    if (-not $device) {
        $record.error = 'no SAR device is present'
    } elseif ($record.stateBefore -ne 'Running') {
        $record.error = "the driver was not running to begin with ($($record.stateBefore))"
    } else {
        $record.instanceId = $device.InstanceId
        try {
            Disable-PnpDevice -InstanceId $device.InstanceId -Confirm:$false -ErrorAction Stop
            $record.unloadSeconds = & $waitForState 'Stopped' 30
        } catch {
            $record.error = "the device could not be disabled: $_"
        }
        $record.stateDisabled = & $driverState
        if (-not $record.error -and $record.stateDisabled -ne 'Stopped') {
            $record.error = "the driver did not unload within 30 s of its device being disabled ($($record.stateDisabled))"
        }

        # Enable it again whatever happened, so later scenarios have a device.
        try {
            Enable-PnpDevice -InstanceId $device.InstanceId -Confirm:$false -ErrorAction Stop
            $record.reloadSeconds = & $waitForState 'Running' 30
        } catch {
            if (-not $record.error) { $record.error = "the device could not be enabled again: $_" }
        }
        $record.stateAfter = & $driverState
        $after = Get-PnpDevice -InstanceId $device.InstanceId -ErrorAction SilentlyContinue
        $record.deviceStatus = "$($after.Status)"
        $record.deviceProblem = "$($after.Problem)"
        if (-not $record.error -and ($record.stateAfter -ne 'Running' -or $record.deviceStatus -ne 'OK')) {
            $record.error = "the driver did not come back (driver $($record.stateAfter), device $($record.deviceStatus))"
        }
    }

    $record.outcome = if ($record.error) { 'failed' } else { 'passed' }
    Write-Host "    -> $($record.outcome)$(if ($record.error) { ': ' + $record.error })"
    return $record
}

if ($Scenarios -contains 'unload') {
    $summary.scenarios += Invoke-UnloadScenario 'unload-after-use'
    # The reloaded driver has to work, not only load.
    $summary.scenarios += Invoke-Scenario 'run-after-reload' (
        @('run', '--endpoints', $EndpointCounts[0], '--iterations', 1, '--duration', $Duration) + $common)
}

# Asks Plug and Play to disable the SAR device while a host has endpoints and
# clients are streaming through them, which takes the driver through the
# query-remove path with everything open. Windows will not remove a device
# that has a handle open on it, so the expected course is: the audio engine
# lets go of its streams, the host's control handle vetoes the removal, and
# the device stays. Whichever way it goes is recorded; what is required is
# that nothing crashes or hangs and that, once everything is closed and the
# device enabled again, the driver works (the scenario that follows).
function Invoke-DeviceDisableScenario {
    param([string]$Name)

    $record = [ordered]@{ name = $Name }
    $pairs = 2
    $hardwareId = 'SW\{0BCFFA5C-E754-48CF-A783-A64C0DC0BB2C}'
    $driverState = {
        $driver = Get-CimInstance Win32_SystemDriver -Filter "Name='SynchronousAudioRouter'" `
            -ErrorAction SilentlyContinue
        if ($driver) { $driver.State } else { 'absent' }
    }
    $deviceState = {
        $d = Get-PnpDevice -Class MEDIA -ErrorAction SilentlyContinue |
            Where-Object { $_.HardwareID -contains $hardwareId } | Select-Object -First 1
        if ($d) { "$($d.Status)/$($d.Problem)" } else { 'absent' }
    }

    $hostLog = Join-Path $ResultsDir "$Name-host.log"
    $hostJson = Join-Path $ResultsDir "$Name-host.json"
    Write-Host "==> $Name : starting a host with $pairs endpoint pairs and streaming through them"
    $hostProc = Start-Process -FilePath $sarTest -NoNewWindow -PassThru -RedirectStandardOutput $hostLog `
        -ArgumentList (@('host', '--endpoints', $pairs, '--duration', 120, '--results', "`"$hostJson`"") + $common)
    $null = $hostProc.Handle
    Start-Sleep -Seconds 5

    $wasapiLog = Join-Path $ResultsDir "$Name-wasapi.log"
    $wasapiJson = Join-Path $ResultsDir "$Name-wasapi.json"
    Remove-Item $wasapiJson -ErrorAction SilentlyContinue
    $wasapiProc = Start-Process -FilePath $sarTest -NoNewWindow -PassThru -RedirectStandardOutput $wasapiLog `
        -ArgumentList @('wasapi', '--endpoints', $pairs, '--channels', $Channels, '--duration', 20,
            '--expect-invalidation', '--results', "`"$wasapiJson`"")
    $null = $wasapiProc.Handle
    Wait-SarStreaming $wasapiProc $wasapiLog

    $device = Get-PnpDevice -Class MEDIA -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object { $_.HardwareID -contains $hardwareId } | Select-Object -First 1
    $record.hostAliveBefore = -not $hostProc.HasExited
    $record.clientAliveBefore = -not $wasapiProc.HasExited
    $record.driverBefore = & $driverState

    if (-not $device) {
        $record.error = 'no SAR device is present'
    } else {
        Write-Host "==> $Name : disabling the SAR device with the host and its clients running"
        $started = Get-Date
        try {
            Disable-PnpDevice -InstanceId $device.InstanceId -Confirm:$false -ErrorAction Stop
            $record.disable = 'returned'
        } catch {
            $record.disable = "failed: $_"
        }
        $record.disableSeconds = [math]::Round(((Get-Date) - $started).TotalSeconds, 1)
        Start-Sleep -Seconds 5
        $record.deviceAfterDisable = & $deviceState
        $record.driverAfterDisable = & $driverState
        $record.hostAliveAfterDisable = -not $hostProc.HasExited
        $record.clientAliveAfterDisable = -not $wasapiProc.HasExited
    }

    # Close everything: the clients first, then the host.
    $clientExited = $wasapiProc.WaitForExit(60000)
    if (-not $clientExited) { try { $wasapiProc.Kill() } catch { } }
    $record.clientExitedByItself = $clientExited
    if ($clientExited) { $record.clientExitCode = $wasapiProc.ExitCode }
    if (-not $hostProc.HasExited) { try { Stop-Process -Id $hostProc.Id -Force } catch { } }
    $hostExited = $hostProc.WaitForExit(60000)
    Start-Sleep -Seconds 3
    $record.deviceAfterClose = & $deviceState
    $record.driverAfterClose = & $driverState
    if (Test-Path $wasapiJson) {
        try {
            $streams = @((Get-Content $wasapiJson -Raw | ConvertFrom-Json).wasapi.streams)
            $record.streams = $streams.Count
            $record.streamsStarted = @($streams | Where-Object started).Count
            $record.streamsInvalidated = @($streams | Where-Object deviceInvalidated).Count
        } catch { }
    }

    if ($device) {
        try {
            Enable-PnpDevice -InstanceId $device.InstanceId -Confirm:$false -ErrorAction Stop
        } catch {
            $record.enableError = "$_"
        }
        $deadline = (Get-Date).AddSeconds(30)
        while ((Get-Date) -lt $deadline -and (& $driverState) -ne 'Running') { Start-Sleep -Milliseconds 500 }
        $record.deviceFinal = & $deviceState
        $record.driverFinal = & $driverState
        if (-not $hostExited) {
            $record.error = 'the host process did not exit within 60 s of being killed'
        } elseif ($record.driverFinal -ne 'Running' -or $record.deviceFinal -notlike 'OK/*') {
            $record.error = "the device did not come back (driver $($record.driverFinal), device $($record.deviceFinal))"
        }
    }

    $record.outcome = if ($record.error) { 'failed' } else { 'passed' }
    Write-Host "    -> $($record.outcome)$(if ($record.error) { ': ' + $record.error })"
    return $record
}

if ($Scenarios -contains 'device') {
    $summary.scenarios += Invoke-DeviceDisableScenario 'device-disable-in-use'
    $summary.scenarios += Invoke-Scenario 'run-after-device-disable' (
        @('run', '--endpoints', $EndpointCounts[0], '--iterations', 1, '--duration', $Duration) + $common)
}

if ($Scenarios -contains 'video') {
    $summary.scenarios += Invoke-VideoScenario
}

if ($Scenarios -contains 'browser') {
    # With application routing on, the driver points the audio device
    # enumerator's COM registration at SarAsio.dll for every process of the
    # user, Chromium's sandboxed audio service included, which then played
    # nothing (#80, #102, #121, #127). Runs last, since Edge is slow and the
    # rest of the run doesn't need it.
    $summary.scenarios += Invoke-BrowserScenario 'browser-audio-unsandboxed' $false
    $summary.scenarios += Invoke-BrowserScenario 'browser-audio-sandboxed' $true
}

$sarLogs = Join-Path $env:APPDATA 'SynchronousAudioRouter\logs'
if (Test-Path $sarLogs) {
    $dest = Join-Path $ResultsDir 'sarasio-logs'
    New-Item -ItemType Directory -Force -Path $dest | Out-Null
    Copy-Item (Join-Path $sarLogs '*') $dest -Force -ErrorAction SilentlyContinue
}

Restore-SystemSounds

$summary.finished = (Get-Date).ToString('o')
if ($SurviveOnly) {
    $summary.surviveOnly = $true
    foreach ($scenario in $summary.scenarios) {
        if ($scenario.outcome -eq 'failed') {
            $scenario.strictOutcome = 'failed'
            $scenario.outcome = 'tolerated'
        }
    }
}
$outcomes = $summary.scenarios | ForEach-Object { $_.outcome }
$summary.passed = -not ($outcomes | Where-Object { 'passed', 'skipped', 'tolerated' -notcontains $_ })
$summary | ConvertTo-Json -Depth 8 | Set-Content (Join-Path $ResultsDir 'summary.json')

Write-Host ''
Write-Host 'Scenario summary:'
$summary.scenarios | ForEach-Object { Write-Host ("  {0,-24} {1}" -f $_.name, $_.outcome) }

if ($outcomes -contains 'hung') { exit 2 }
if ($summary.passed) { exit 0 } else { exit 1 }
