# Windows session-end smoke test: the supervisor (`anchorbolt start`) treats
# the end of the Windows session as a stop. It supervises a copy of ping.exe
# (a console program: it ignores WM_CLOSE, so closing it takes the full 5 s
# and the stop path overruns the time WM_ENDSESSION may be held), with no
# fleet server, and the test plays the part of Windows:
#
#   1. WM_QUERYENDSESSION then WM_ENDSESSION (shutdown) to the supervisor's
#      hidden window: WM_ENDSESSION returns within its 4 s bound, the
#      supervisor exits 0, its log ends with the stop "system shutdown", and
#      the app is gone.
#   2. taskkill without /f (WM_CLOSE to the hidden window): stop "asked to
#      close".
#
#   pwsh scripts/dev/windows-session-smoke.ps1 -Binary <path to anchorbolt.exe>
#
# Everything lives in a temp dir. Takes about half a minute.
param([Parameter(Mandatory = $true)][string]$Binary)
$ErrorActionPreference = 'Stop'

Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class AbWin {
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern IntPtr FindWindowExW(IntPtr parent, IntPtr after, string cls, string title);
    [DllImport("user32.dll")]
    public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")]
    public static extern IntPtr SendMessageTimeoutW(IntPtr h, uint msg, UIntPtr wp, IntPtr lp,
                                                   uint flags, uint ms, out UIntPtr result);
}
"@
$WM_QUERYENDSESSION = 0x11
$WM_ENDSESSION = 0x16
$SMTO_ABORTIFHUNG = 0x2

$work = Join-Path ([IO.Path]::GetTempPath()) ("ab-session-" + [Guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $work | Out-Null
$env:LOCALAPPDATA = Join-Path $work 'localappdata'   # identity, lock and state stay in here
New-Item -ItemType Directory -Path $env:LOCALAPPDATA | Out-Null
$fails = 0
function Check([string]$what, [bool]$ok) {
    if ($ok) { Write-Host "PASS $what" } else { Write-Host "FAIL $what"; $script:fails++ }
}

# Start a supervisor for its own copy of ping.exe; returns the process.
function Start-Venue([string]$name) {
    $dir = Join-Path $work $name
    New-Item -ItemType Directory -Path $dir | Out-Null
    $app = Join-Path $dir 'app.exe'
    Copy-Item (Join-Path $env:windir 'System32\PING.EXE') $app
    $p = Start-Process -FilePath $Binary -PassThru -NoNewWindow `
        -RedirectStandardOutput (Join-Path $dir 'out.log') -RedirectStandardError (Join-Path $dir 'err.log') `
        -ArgumentList @('start', '-p', $app, '--no-server', '--no-screenshots',
                        '--log-dir', (Join-Path $dir 'logs'), '--', '-n', '600', '127.0.0.1')
    # Wait for the app to be running.
    for ($i = 0; $i -lt 100; $i++) {
        if ((Get-SupLog $name) -match 'app launched') { return $p }
        Start-Sleep -Milliseconds 200
    }
    throw "the supervisor for $name did not launch its app"
}
function Get-SupLog([string]$name) {
    $f = Get-ChildItem -Path (Join-Path $work "$name\logs") -Filter 'anchorbolt-*.log' -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($f) { return Get-Content -Raw $f.FullName } else { return '' }
}
# The supervisor's hidden session window (a top-level window of that process).
function Find-SessionWindow([int]$procId) {
    for ($i = 0; $i -lt 50; $i++) {
        $h = [IntPtr]::Zero
        while (($h = [AbWin]::FindWindowExW([IntPtr]::Zero, $h, 'AnchorBoltVenueSession', $null)) -ne [IntPtr]::Zero) {
            [uint32]$owner = 0
            [AbWin]::GetWindowThreadProcessId($h, [ref]$owner) | Out-Null
            if ($owner -eq $procId) { return $h }
        }
        Start-Sleep -Milliseconds 100
    }
    return [IntPtr]::Zero
}
function App-Pid([string]$name) {
    if ((Get-SupLog $name) -match 'app launched \(pid (\d+)\)') { return [int]$Matches[1] }
    return 0
}

try {
    # --- 1. the session ends (shutdown) ---
    $p = Start-Venue 'shutdown'
    $appPid = App-Pid 'shutdown'
    $h = Find-SessionWindow $p.Id
    Check 'hidden session window found' ($h -ne [IntPtr]::Zero)
    [UIntPtr]$r = [UIntPtr]::Zero
    [AbWin]::SendMessageTimeoutW($h, $WM_QUERYENDSESSION, [UIntPtr]::Zero, [IntPtr]::Zero,
                                 $SMTO_ABORTIFHUNG, 5000, [ref]$r) | Out-Null
    Check 'WM_QUERYENDSESSION: agrees' ($r.ToUInt64() -eq 1)
    $sw = [Diagnostics.Stopwatch]::StartNew()
    [AbWin]::SendMessageTimeoutW($h, $WM_ENDSESSION, [UIntPtr]::new(1), [IntPtr]::Zero,
                                 $SMTO_ABORTIFHUNG, 15000, [ref]$r) | Out-Null
    $held = $sw.ElapsedMilliseconds
    Write-Host "WM_ENDSESSION held for $held ms"
    Check "WM_ENDSESSION: held within its bound ($held ms)" ($held -lt 4800)
    $exited = $p.WaitForExit(20000)
    Check 'the supervisor exits' $exited
    if ($exited) { Check "exit code 0 ($($p.ExitCode))" ($p.ExitCode -eq 0) }
    $log = Get-SupLog 'shutdown'
    Check 'stop: system shutdown' ($log -match 'anchorbolt stopped \(restarts: 0; system shutdown\)')
    Check 'the stop path overran the bound and says so' ($log -match 'stop path still running after')
    Check 'the app is gone' ($appPid -ne 0 -and -not (Get-Process -Id $appPid -ErrorAction SilentlyContinue))
    if (-not $exited) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue }

    # --- 2. taskkill without /f ---
    $p = Start-Venue 'taskkill'
    $appPid = App-Pid 'taskkill'
    if (-not (Find-SessionWindow $p.Id).Equals([IntPtr]::Zero)) {
        & taskkill.exe /pid $p.Id | Out-Host
    }
    $exited = $p.WaitForExit(20000)
    Check 'taskkill: the supervisor exits' $exited
    $log = Get-SupLog 'taskkill'
    Check 'taskkill: stop, asked to close' ($log -match 'anchorbolt stopped \(restarts: 0; asked to close\)')
    Check 'taskkill: the app is gone' ($appPid -ne 0 -and -not (Get-Process -Id $appPid -ErrorAction SilentlyContinue))
    if (-not $exited) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue }
}
finally {
    foreach ($n in 'shutdown', 'taskkill') {
        Write-Host "--- supervisor log ($n)"
        Write-Host (Get-SupLog $n)
    }
}
if ($fails -gt 0) { Write-Host "$fails check(s) FAILED"; exit 1 }
Write-Host 'all checks passed'
