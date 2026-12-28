# Windows session-end smoke test: the supervisor (`anchorbolt start`) treats
# the end of the Windows session as a stop. Each case supervises its own copy
# of ping.exe (a console program: it ignores WM_CLOSE, so it is still running
# when the supervisor's time to close it is up), with no fleet server, and the
# test plays the part of Windows by sending the supervisor's hidden window
# what Windows sends:
#
#   1. shutdown (WM_QUERYENDSESSION, WM_ENDSESSION): WM_ENDSESSION returns
#      within its 4 s bound, the supervisor exits 0 with the stop "system
#      shutdown", and the app is NOT killed: left for Windows to end, it is
#      still running right after the supervisor exits.
#   2. sign-out (ENDSESSION_LOGOFF): the stop says "session ended".
#   3. Restart Manager (ENDSESSION_CLOSEAPP): not a session end; the stop
#      says "asked to close" and the app is closed and then killed as on any
#      other stop.
#   4. taskkill without /f (WM_CLOSE to the hidden window): "asked to close".
#
# In each case the supervisor log says the stop path finished ("stop path
# finished in N ms"): written by the stop path before it lets Windows end
# the process.
#
#   pwsh scripts/dev/windows-session-smoke.ps1 -Binary <path to anchorbolt.exe>
#
# Everything lives in a temp dir, removed at the end. Takes about a minute.
param([Parameter(Mandatory = $true)][string]$Binary)
$ErrorActionPreference = 'Stop'

Add-Type @"
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
public static class AbWin {
    delegate bool EnumProc(IntPtr h, IntPtr lp);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr lp);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    static extern int GetClassNameW(IntPtr h, StringBuilder name, int max);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")]
    static extern IntPtr SendMessageTimeoutW(IntPtr h, uint msg, UIntPtr wp, IntPtr lp,
                                             uint flags, uint ms, out UIntPtr result);
    // The top-level windows of a process: "class" per window.
    public static List<KeyValuePair<IntPtr, string>> Windows(uint procId) {
        var found = new List<KeyValuePair<IntPtr, string>>();
        EnumWindows((h, lp) => {
            uint owner;
            GetWindowThreadProcessId(h, out owner);
            if (owner == procId) {
                var sb = new StringBuilder(256);
                GetClassNameW(h, sb, sb.Capacity);
                found.Add(new KeyValuePair<IntPtr, string>(h, sb.ToString()));
            }
            return true;
        }, IntPtr.Zero);
        return found;
    }
    // SendMessageTimeout; returns the reply, or -1 when the call failed.
    public static long Send(IntPtr h, uint msg, ulong wp, long lp, uint ms) {
        UIntPtr r;
        if (SendMessageTimeoutW(h, msg, new UIntPtr(wp), new IntPtr(lp), 2 /* SMTO_ABORTIFHUNG */, ms, out r)
            == IntPtr.Zero) return -1;
        return (long)r.ToUInt64();
    }
}
"@
$WM_QUERYENDSESSION = 0x11
$WM_ENDSESSION = 0x16
$ENDSESSION_CLOSEAPP = 0x1
$ENDSESSION_LOGOFF = [long]2147483648   # 0x80000000

$work = Join-Path ([IO.Path]::GetTempPath()) ("ab-session-" + [Guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $work | Out-Null
$env:LOCALAPPDATA = Join-Path $work 'localappdata'   # identity, lock and state stay in here
New-Item -ItemType Directory -Path $env:LOCALAPPDATA | Out-Null
$fails = 0
$logFolders = @{}
$started = @()   # processes this test started (supervisors and app copies)
function Check([string]$what, [bool]$ok) {
    if ($ok) { Write-Host "PASS $what" } else { Write-Host "FAIL $what"; $script:fails++ }
}
function Get-SupLog([string]$name) {
    $f = Get-ChildItem -Path $logFolders[$name] -Filter 'anchorbolt-*.log' -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($f) { return Get-Content -Raw $f.FullName } else { return '' }
}
function App-Process([string]$name) {
    if ((Get-SupLog $name) -match 'app launched \(pid (\d+)\)') {
        return Get-Process -Id ([int]$Matches[1]) -ErrorAction SilentlyContinue
    }
    return $null
}
function Alive($proc) { return $proc -and -not $proc.HasExited }

# A supervisor for its own copy of ping.exe, running and with its window.
function Start-Venue([string]$name) {
    $dir = Join-Path $work $name
    New-Item -ItemType Directory -Path $dir | Out-Null
    $app = Join-Path $dir 'app.exe'
    Copy-Item (Join-Path $env:windir 'System32\PING.EXE') $app
    $logDir = Join-Path $dir 'logs'
    $folder = & python -I (Join-Path $PSScriptRoot 'lib\log-folder.py') folder $logDir $app local
    if ($LASTEXITCODE -ne 0 -or -not $folder) { throw 'Cannot compute log folder' }
    $script:logFolders[$name] = $folder
    $p = Start-Process -FilePath $Binary -PassThru -NoNewWindow `
        -RedirectStandardOutput (Join-Path $dir 'out.log') -RedirectStandardError (Join-Path $dir 'err.log') `
        -ArgumentList @('start', '-p', $app, '--no-server', '--no-screenshots',
                        '--log-dir', $logDir, '--', '-n', '600', '127.0.0.1')
    $null = $p.Handle   # keeps the exit code readable after it exits
    $script:started += $p
    for ($i = 0; $i -lt 100 -and -not ((Get-SupLog $name) -match 'app launched'); $i++) { Start-Sleep -Milliseconds 200 }
    $a = App-Process $name
    if ($a) { $script:started += $a }
    $h = [IntPtr]::Zero
    for ($i = 0; $i -lt 50 -and $h -eq [IntPtr]::Zero; $i++) {
        foreach ($w in [AbWin]::Windows([uint32]$p.Id)) { if ($w.Value -eq 'AnchorBoltVenueSession') { $h = $w.Key } }
        if ($h -eq [IntPtr]::Zero) { Start-Sleep -Milliseconds 100 }
    }
    if ($h -eq [IntPtr]::Zero) {
        Write-Host "windows of the supervisor (pid $($p.Id)):"
        foreach ($w in [AbWin]::Windows([uint32]$p.Id)) { Write-Host "  $($w.Key) $($w.Value)" }
    }
    Check "${name}: supervisor running, app launched, hidden session window found" `
        ((Alive $p) -and (Alive $a) -and $h -ne [IntPtr]::Zero)
    return @{ Proc = $p; App = $a; Window = $h }
}

# What Windows sends at the end of a session (or the Restart Manager): the
# query, then the end; returns how long WM_ENDSESSION was held (ms).
function End-Session($v, [long]$flags, [string]$name) {
    $q = [AbWin]::Send($v.Window, $WM_QUERYENDSESSION, 0, $flags, 5000)
    Check "${name}: WM_QUERYENDSESSION agrees ($q)" ($q -eq 1)
    $sw = [Diagnostics.Stopwatch]::StartNew()
    [AbWin]::Send($v.Window, $WM_ENDSESSION, 1, $flags, 15000) | Out-Null
    return $sw.ElapsedMilliseconds
}

try {
    # --- 1. shutdown: the app still running when the time is up is left to Windows ---
    $v = Start-Venue 'shutdown'
    $held = End-Session $v 0 'shutdown'
    Check "shutdown: WM_ENDSESSION held within its bound ($held ms)" ($held -lt 4800)
    $exited = ($v.Proc.WaitForExit(15000))
    Check 'shutdown: the supervisor exits' $exited
    $appAlive = Alive $v.App   # right after the supervisor exited
    if ($exited) { Check "shutdown: exit code 0 ($($v.Proc.ExitCode))" ($v.Proc.ExitCode -eq 0) }
    Check 'shutdown: the app is NOT killed by the supervisor' $appAlive
    $log = Get-SupLog 'shutdown'
    Check 'shutdown: stop, system shutdown' ($log -match 'anchorbolt stopped \(restarts: 0; system shutdown\)')
    Check 'shutdown: the release is logged' ($log -match 'left for Windows to end, not killed')
    Check 'shutdown: the stop path says it finished' ($log -match 'stop path finished in \d+ ms')

    # --- 2. sign-out ---
    $v = Start-Venue 'logoff'
    $held = End-Session $v $ENDSESSION_LOGOFF 'logoff'
    Check "logoff: WM_ENDSESSION held within its bound ($held ms)" ($held -lt 4800)
    Check 'logoff: the supervisor exits' ($v.Proc.WaitForExit(15000))
    $log = Get-SupLog 'logoff'
    Check 'logoff: stop, session ended' ($log -match 'anchorbolt stopped \(restarts: 0; session ended\)')
    Check 'logoff: the stop path says it finished' ($log -match 'stop path finished in \d+ ms')

    # --- 3. Restart Manager: an ordinary stop ---
    $v = Start-Venue 'closeapp'
    $held = End-Session $v $ENDSESSION_CLOSEAPP 'closeapp'
    Check "closeapp: WM_ENDSESSION held within its bound ($held ms)" ($held -lt 4800)
    Check 'closeapp: the supervisor exits' ($v.Proc.WaitForExit(20000))
    $log = Get-SupLog 'closeapp'
    Check 'closeapp: stop, asked to close' ($log -match 'anchorbolt stopped \(restarts: 0; asked to close\)')
    Check 'closeapp: not a shutdown' (-not ($log -match 'system shutdown|session ended|left for Windows'))
    Check 'closeapp: the stop path says it finished' ($log -match 'stop path finished in \d+ ms')
    Start-Sleep -Milliseconds 500
    Check 'closeapp: the app is closed (killed after WM_CLOSE)' (-not (Alive $v.App))

    # --- 4. taskkill without /f ---
    $v = Start-Venue 'taskkill'
    & taskkill.exe /pid $v.Proc.Id | Out-Host
    Check 'taskkill: the supervisor exits' ($v.Proc.WaitForExit(20000))
    $log = Get-SupLog 'taskkill'
    Check 'taskkill: stop, asked to close' ($log -match 'anchorbolt stopped \(restarts: 0; asked to close\)')
    Check 'taskkill: the stop path says it finished' ($log -match 'stop path finished in \d+ ms')
    Start-Sleep -Milliseconds 500
    Check 'taskkill: the app is gone' (-not (Alive $v.App))
}
finally {
    foreach ($p in $started) {
        if (Alive $p) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue }
    }
    foreach ($n in 'shutdown', 'logoff', 'closeapp', 'taskkill') {
        Write-Host "--- $n"
        Write-Host (Get-SupLog $n)
        $out = Join-Path $work "$n\out.log"
        if (Test-Path $out) { Get-Content $out | Select-String -Pattern 'WARNING|ERROR|session window' | Out-Host }
    }
    Start-Sleep -Milliseconds 500
    Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
}
if ($fails -gt 0) { Write-Host "$fails check(s) FAILED"; exit 1 }
Write-Host 'all checks passed'
