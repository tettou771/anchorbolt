# =============================================================================
# AnchorBolt installer (Windows 10 / 11)
#
#   irm https://raw.githubusercontent.com/tettou771/anchorbolt/main/scripts/install.ps1 | iex
#
# From a downloaded copy (a normally opened PowerShell does not run .ps1 files
# under the default execution policy, so pass it for this one run):
#
#   powershell -ExecutionPolicy Bypass -File install.ps1 [-Yes]
#
# Builds everything from source under your user profile:
#   1. checks for git, a Visual Studio C++ toolchain and ssh-keygen, and offers
#      to install what is missing (winget / Windows optional feature)
#   2. clones TrussC and builds trusscli            (skipped if trusscli is on PATH)
#   3. clones anchorbolt and builds its venue project (venue\) with trusscli;
#      the fleet server (server\, anchorbolt-server) is not built
#   4. adds both bin folders to your user Path
#
# Administrator rights are used only to install the toolchain in step 1; each
# of those installs shows its own UAC prompt. Everything else runs as you.
# Pass -Yes (or set ANCHORBOLT_YES=1) to answer yes to every question.
#
# Environment:
#   ANCHORBOLT_HOME   where the sources live  (default %USERPROFILE%\anchorbolt)
#   ANCHORBOLT_REPO   anchorbolt repository   (default https://github.com/tettou771/anchorbolt)
#   ANCHORBOLT_REF    branch / tag to build   (default main)
#   TRUSSC_REPO       TrussC repository       (default https://github.com/TrussC-org/TrussC)
#   TRUSSC_REF        branch / tag to build   (default main)
#   ANCHORBOLT_YES    1 = answer yes to every question
#   ANCHORBOLT_JOBS   at most N compile jobs, for both builds
#                     ("tools\build_win.bat --jobs N" and "trusscli build -j N").
#                     Default: each picks a number from the free memory
#                     (about 1.5 GiB per job). A TrussC too old to have
#                     these options ignores the value, with a note.
#
# With irm | iex, set the variables first, e.g.
#   $env:ANCHORBOLT_YES = '1'; irm <url> | iex
#
# Works on Windows PowerShell 5.1 and PowerShell 7. Keep this file ASCII-only:
# 5.1 reads a file without a BOM in the ANSI code page.
# =============================================================================

# The whole installer is one script block, run on the last line: a download
# cut short does not parse (the closing brace is missing), so nothing runs,
# instead of the first half of the steps. The block also keeps the helper
# functions and variables out of the caller's session under iex. Errors are
# thrown, never 'exit': under iex, exit would close the PowerShell window.
& {

function Install-AnchorBolt {
    param([string[]]$Arguments)

    $ErrorActionPreference = 'Stop'

    # --- settings ---------------------------------------------------------------
    # Visual Studio package that step 1 installs when no C++ toolchain is found.
    #
    # Build Tools (compiler, SDK, CMake; no IDE) is the smaller install. TrussC's
    # tools\build_win.bat looks Visual Studio up with
    # 'vswhere -latest -property installationPath', without '-products *', so it
    # does not see a Build Tools-only install. This script therefore loads the
    # Visual Studio environment (vcvarsall.bat of the instance it detected)
    # BEFORE calling build_win.bat: cl, cmake and ninja are then already on PATH,
    # whichever edition is installed. That also covers machines that already
    # have only Build Tools, which installing Community would not.
    # Once build_win.bat finds Build Tools itself, $LoadVcvarsForBuildWin can be
    # set to $false. To install the full IDE instead, use
    #   $VsWingetId = 'Microsoft.VisualStudio.2022.Community'
    #   $VsWorkload = 'Microsoft.VisualStudio.Workload.NativeDesktop'
    $VsWingetId = 'Microsoft.VisualStudio.2022.BuildTools'
    $VsWorkload = 'Microsoft.VisualStudio.Workload.VCTools'
    $LoadVcvarsForBuildWin = $true

    # Components the C++ build needs, checked with vswhere -requires. The
    # Windows SDK is checked separately (its component id carries a version).
    $VcToolsComponent = 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64'
    $CMakeComponent   = 'Microsoft.VisualStudio.Component.VC.CMake.Project'

    # Default install root: %USERPROFILE%\anchorbolt.
    # - C:\anchorbolt is shorter, but a folder made at the root of C: inherits
    #   an ACL that gives every signed-in user write access to it, and the
    #   binaries on Path would live there.
    # - %LOCALAPPDATA%\anchorbolt is longer and is hidden from Explorer.
    # - The user profile is private to this user, needs no admin, and matches
    #   the Linux installer (home directory). A non-ASCII user name affects it,
    #   but it affects TrussC's own cache (%USERPROFILE%\.trussc) just the same,
    #   so a different default would not avoid it. The script warns in that case
    #   and ANCHORBOLT_HOME picks another folder.
    $HomeDir = EnvOr 'ANCHORBOLT_HOME' (Join-Path $env:USERPROFILE 'anchorbolt')
    $AbRepo  = EnvOr 'ANCHORBOLT_REPO' 'https://github.com/tettou771/anchorbolt'
    $AbRef   = EnvOr 'ANCHORBOLT_REF'  'main'
    $TcRepo  = EnvOr 'TRUSSC_REPO'     'https://github.com/TrussC-org/TrussC'
    $TcRef   = EnvOr 'TRUSSC_REF'      'main'
    $Jobs    = EnvOr 'ANCHORBOLT_JOBS' ''
    # Read by Confirm (PowerShell scopes are dynamic: callees see this).
    $AbYes = ((EnvOr 'ANCHORBOLT_YES' '0') -eq '1')

    foreach ($a in $Arguments) {
        switch -Regex ($a) {
            '^(-y|-yes|--yes|/y)$'          { $AbYes = $true }
            '^(-h|-help|--help|/\?)$'       { Show-Usage; return }
            default                         { Fail "unknown option '$a' (known: -Yes, -Help)" }
        }
    }
    if ($Jobs -and ($Jobs -notmatch '^[1-9][0-9]*$')) { Fail "ANCHORBOLT_JOBS must be a positive integer, got '$Jobs'" }

    if ($env:OS -ne 'Windows_NT') { Fail 'this installer is for Windows; on Linux use scripts/install.sh' }
    if (-not [Environment]::Is64BitOperatingSystem) { Fail 'a 64-bit Windows is required' }

    $HomeDir = [IO.Path]::GetFullPath($HomeDir)
    Say "Install root: $HomeDir"
    if ($HomeDir -match '[^\x20-\x7E]') {
        Note "This path contains non-ASCII characters. Some build tools handle such paths badly."
        Note "To use another folder:  `$env:ANCHORBOLT_HOME = 'C:\ab'  and run the installer again."
        Note "TrussC's download cache ($env:USERPROFILE\.trussc) is under the user profile either way."
    }
    if ($HomeDir.Length -gt 40) {
        Note "This path is $($HomeDir.Length) characters long. Build folders nest deeply and Windows"
        Note "tools can fail past 260 characters. A short root such as C:\ab avoids that (ANCHORBOLT_HOME)."
    }
    if (Test-Admin) {
        Note "This PowerShell runs as administrator. Clones, builds and the user Path change"
        Note "all go to this account ($env:USERNAME). A normal (non-admin) PowerShell is enough."
    }

    # --- 1. toolchain -----------------------------------------------------------
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $plan = @()   # each: @{ What; Show; Run; Done }

    if (-not (Test-Command 'git')) {
        $plan += @{
            What = 'Git for Windows'
            Show = 'winget install --id Git.Git -e --source winget --accept-package-agreements --accept-source-agreements'
            Run  = { Invoke-Winget @('install', '--id', 'Git.Git', '-e', '--source', 'winget',
                                     '--accept-package-agreements', '--accept-source-agreements') }
            Done = { Test-Command 'git' }
        }
    }

    $vs = Find-VsToolchain $vswhere $VcToolsComponent $CMakeComponent
    if (-not $vs.Ready) {
        if ($vs.Partial) {
            # A Visual Studio 2022+ instance is there but lacks the C++ parts:
            # add them to it rather than installing a second product.
            $inst = $vs.Partial
            $setup = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\setup.exe'
            if ($inst.productId -eq 'Microsoft.VisualStudio.Product.BuildTools') {
                $wl = 'Microsoft.VisualStudio.Workload.VCTools'
            } else {
                $wl = 'Microsoft.VisualStudio.Workload.NativeDesktop'
            }
            $modArgs = @('modify', '--installPath', $inst.installationPath,
                         '--add', $wl, '--add', $CMakeComponent, '--includeRecommended',
                         '--passive', '--norestart')
            $plan += @{
                What = "C++ workload for Visual Studio $($inst.installationVersion) ($($inst.installationPath))"
                Show = "`"$setup`" modify --installPath `"$($inst.installationPath)`" --add $wl --add $CMakeComponent --includeRecommended --passive --norestart   (elevated)"
                Run  = { Invoke-Elevated $setup $modArgs }
                Done = { (Find-VsToolchain $vswhere $VcToolsComponent $CMakeComponent).Ready }
            }
        } else {
            # --passive shows the installer's progress window without asking
            # anything (a multi-GB download; --quiet would show nothing for a
            # long time). --wait makes the bootstrapper wait for the real
            # installer, so winget returns only when it is done.
            $override = "--passive --wait --norestart --add $VsWorkload --add $CMakeComponent --includeRecommended"
            $plan += @{
                What = "Visual Studio C++ toolchain ($VsWingetId, several GB)"
                Show = "winget install --id $VsWingetId -e --source winget --accept-package-agreements --accept-source-agreements --override `"$override`""
                Run  = { Invoke-Winget @('install', '--id', $VsWingetId, '-e', '--source', 'winget',
                                         '--accept-package-agreements', '--accept-source-agreements',
                                         '--override', $override) }
                Done = { (Find-VsToolchain $vswhere $VcToolsComponent $CMakeComponent).Ready }
            }
        }
    }

    if (-not (Test-Command 'ssh-keygen')) {
        # Windows 10 1809+ and 11 ship the OpenSSH client as an optional
        # feature, normally already on. Adding it needs an elevated session,
        # so only this one command runs elevated.
        $capArgs = @('-NoProfile', '-Command',
                     'Add-WindowsCapability -Online -Name OpenSSH.Client~~~~0.0.1.0 | Out-Null')
        $plan += @{
            What = 'OpenSSH client (ssh-keygen, used by anchorbolt deploy for deploy keys)'
            Show = 'Add-WindowsCapability -Online -Name OpenSSH.Client~~~~0.0.1.0   (elevated)'
            Run  = { Invoke-Elevated 'powershell.exe' $capArgs }
            Done = { Test-Command 'ssh-keygen' }
        }
    }

    if ($plan.Count -gt 0) {
        Say 'Missing on this machine:'
        foreach ($p in $plan) {
            Write-Host "  - $($p.What)"
            Write-Host "      $($p.Show)"
        }
        $needsWinget = @($plan | Where-Object { $_.Show -like 'winget *' }).Count -gt 0
        if ($needsWinget -and -not (Test-Command 'winget')) {
            Fail ("winget (App Installer) is not available. Install 'App Installer' from the Microsoft Store and run " +
                  "this again, or install the items above by hand: Git for Windows (https://git-scm.com/download/win) " +
                  "and Visual Studio 2022 or 2026 (Community or Build Tools) with 'Desktop development with C++' " +
                  "including 'C++ CMake tools for Windows' and a Windows SDK.")
        }
        Note 'These installs need administrator rights: each one shows a UAC prompt, so stay at the screen.'
        Note 'Nothing else in this script runs elevated.'
        if (-not (Confirm 'Install them now?')) { Fail 'cannot continue without the items above' }
        foreach ($p in $plan) {
            Say "Installing: $($p.What)"
            Note 'A UAC prompt appears now.'
            $code = & $p.Run
            Update-SessionPath
            if (-not (& $p.Done)) {
                Fail ("$($p.What) is still missing after the install (exit code $code). " +
                      'If the installer asked for a restart, restart Windows and run this again.')
            }
            if ($code -ne 0) {
                Note (("The installer returned {0} (0x{0:X8}) but the result is in place; continuing. " -f $code) +
                      'A restart may be needed later.')
            }
        }
        $vs = Find-VsToolchain $vswhere $VcToolsComponent $CMakeComponent
        if (-not $vs.Ready) { Fail 'no usable Visual Studio C++ toolchain was found after the install' }
    }
    Say "Visual Studio $($vs.Ready.installationVersion): $($vs.Ready.installationPath)"

    New-Item -ItemType Directory -Force -Path $HomeDir | Out-Null
    $pathEntries = @()

    # --- 2. TrussC + trusscli ---------------------------------------------------
    # An existing trusscli is used only if it is new enough for the build flags
    # anchorbolt uses (deploy and remote update run "trusscli build --release --yes").
    $existing = Get-Command 'trusscli' -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($existing) {
        $help = Get-NativeOutput $existing.Path @('build', '--help')
        if ($help -notmatch '--yes') {
            Fail ("the trusscli on PATH ($($existing.Path)) is too old (its 'build' has no --yes); " +
                  "run 'trusscli upgrade' and start again, or take it off PATH for this session so this script builds its own")
        }
        $TrussCli = $existing.Path
        Say "trusscli found: $TrussCli"
    } else {
        $TcDir = Join-Path $HomeDir 'TrussC'
        Sync-Clone $TcDir $TcRepo $TcRef 'TrussC'

        Say 'Building trusscli with tools\build_win.bat (this takes a few minutes the first time)'
        $vcvars = Join-Path $vs.Ready.installationPath 'VC\Auxiliary\Build\vcvarsall.bat'
        $bat = Join-Path $TcDir 'tools\build_win.bat'
        # build_win.bat has no unattended flag: TC_NO_LAUNCH=1 skips opening the
        # Hub GUI, and stdin from nul answers its "add to PATH? [y/N]" with N
        # (this script asks about Path itself) and lets its 'pause' on failure
        # return at once. Paths reach cmd through environment variables, so
        # the .cmd text stays ASCII whatever the install root is.
        $cmdFile = Join-Path $HomeDir 'build-trusscli.cmd'
        # vcvarsall.bat calls vswhere through PATH, so its folder goes first.
        # Its exit status is not reliable; checking for cl and cmake is.
        $lines = @('@echo off')
        if ($LoadVcvarsForBuildWin) {
            $lines += 'set "PATH=%AB_VSWHERE_DIR%;%PATH%"'
            $lines += 'call "%AB_VCVARS%" x64'
            $lines += 'where cl >nul 2>nul || (echo vcvarsall.bat did not put cl.exe on PATH & exit /b 1)'
            $lines += 'where cmake >nul 2>nul || (echo no cmake on PATH: add "C++ CMake tools for Windows" in the Visual Studio Installer & exit /b 1)'
        }
        # $Jobs is digits only (checked above), so it can go into the .cmd text.
        $batJobs = ''
        if ($Jobs) {
            if (Select-String -LiteralPath $bat -SimpleMatch -Quiet -Pattern '--jobs') {
                $batJobs = " --jobs $Jobs"
            } else {
                Note "this TrussC's build_win.bat has no --jobs option; ANCHORBOLT_JOBS=$Jobs is ignored for the trusscli build"
            }
        }
        $lines += ('call "%AB_BUILD_WIN%"' + $batJobs + ' < nul')
        $lines += 'exit /b %ERRORLEVEL%'
        [IO.File]::WriteAllText($cmdFile, (($lines -join "`r`n") + "`r`n"), [Text.Encoding]::ASCII)
        $env:AB_VCVARS = $vcvars
        $env:AB_VSWHERE_DIR = Split-Path $vswhere
        $env:AB_BUILD_WIN = $bat
        $env:TC_NO_LAUNCH = '1'
        try {
            Invoke-Checked 'tools\build_win.bat' { & cmd.exe /d /c $cmdFile }
        } finally {
            Remove-Item Env:\AB_VCVARS, Env:\AB_VSWHERE_DIR, Env:\AB_BUILD_WIN, Env:\TC_NO_LAUNCH -ErrorAction SilentlyContinue
            Remove-Item $cmdFile -ErrorAction SilentlyContinue
        }

        $TrussCli = Join-Path $TcDir 'tools\trusscli\bin\trusscli.exe'
        if (-not (Test-Path $TrussCli)) { Fail "trusscli was not built (expected $TrussCli)" }
        $pathEntries += (Split-Path $TrussCli)
    }

    # --- 3. anchorbolt ----------------------------------------------------------
    $AbDir = Join-Path $HomeDir 'anchorbolt'
    Sync-Clone $AbDir $AbRepo $AbRef 'anchorbolt'

    Say 'Building anchorbolt'
    $buildArgs = @('build', '--release', '--yes')    # same flags as remote update
    if ($Jobs) {
        if ((Get-NativeOutput $TrussCli @('build', '--help')) -match '--jobs') {
            $buildArgs += @('-j', $Jobs)
        } else {
            Note "this trusscli has no -j option; ANCHORBOLT_JOBS=$Jobs is ignored"
        }
    }
    # The venue project only (venue\); the fleet server (server\) is a separate
    # project and is not built here.
    $VenueDir = Join-Path $AbDir 'venue'
    Invoke-Checked 'trusscli update' { & $TrussCli update -p $VenueDir }
    Invoke-Checked 'trusscli build' { & $TrussCli @buildArgs -p $VenueDir }

    $AbExe = Join-Path $VenueDir 'bin\anchorbolt.exe'
    if (-not (Test-Path $AbExe)) { Fail "anchorbolt was not built (expected $AbExe)" }
    $pathEntries += (Split-Path $AbExe)

    # Before the split into venue\ and server\, the binary was <clone>\bin\anchorbolt.exe
    # with that folder on the user Path. The checkout leaves the old binary
    # (it is gitignored), so 'anchorbolt' would keep running it.
    Remove-OldLayout $AbDir

    # --- 4. user Path -----------------------------------------------------------
    Add-UserPath $pathEntries

    # --- 5. done ----------------------------------------------------------------
    $ver = Get-NativeOutput $AbExe @('--version')
    Say "Installed: $(($ver -split "`n")[0].Trim())"
    Write-Host ''
    Write-Host 'Next:'
    Write-Host '  anchorbolt deploy <repo-url>            clone + build your app here'
    Write-Host '  cd <app>; anchorbolt start --server <url> --pair <code>'
    Write-Host ''
    Write-Host "Sources are in $HomeDir. 'anchorbolt where' lists what anchorbolt keeps on this machine."
    Show-SmartAppControl
}

# --- helpers ------------------------------------------------------------------

function EnvOr([string]$Name, [string]$Default) {
    $v = [Environment]::GetEnvironmentVariable($Name)
    if ([string]::IsNullOrEmpty($v)) { return $Default }
    return $v
}

function Say([string]$Msg) { Write-Host ''; Write-Host "==> $Msg" -ForegroundColor Cyan }
function Note([string]$Msg) { Write-Host "    $Msg" -ForegroundColor Yellow }
function Fail([string]$Msg) { throw "install.ps1: $Msg" }

function Show-Usage {
    Write-Host 'AnchorBolt installer (Windows). Usage:'
    Write-Host '  irm https://raw.githubusercontent.com/tettou771/anchorbolt/main/scripts/install.ps1 | iex'
    Write-Host '  powershell -ExecutionPolicy Bypass -File install.ps1 [-Yes]'
    Write-Host 'Environment: ANCHORBOLT_HOME ANCHORBOLT_REPO ANCHORBOLT_REF TRUSSC_REPO TRUSSC_REF ANCHORBOLT_YES ANCHORBOLT_JOBS'
    Write-Host 'See the comment at the top of the script for details.'
}

function Confirm([string]$Question) {
    if ($AbYes) { return $true }
    try {
        $answer = Read-Host "$Question [Y/n]"
    } catch {
        Fail "$Question -- no console to ask on; run again with -Yes or ANCHORBOLT_YES=1"
    }
    return ($answer -match '^\s*(y|yes)?\s*$')
}

function Test-Command([string]$Name) {
    return [bool](Get-Command $Name -CommandType Application -ErrorAction SilentlyContinue)
}

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return ([Security.Principal.WindowsPrincipal]$id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

# Runs a native command and stops the installer when it exits non-zero.
function Invoke-Checked([string]$What, [scriptblock]$Block) {
    $global:LASTEXITCODE = 0
    & $Block
    if ($LASTEXITCODE -ne 0) { Fail "$What failed (exit code $LASTEXITCODE)" }
}

# Output (stdout + stderr) of a native command as one string; the exit code is
# not checked. Windows PowerShell 5.1 turns redirected stderr lines into
# errors, which 'Stop' would throw on, hence the local 'Continue'.
function Get-NativeOutput([string]$Exe, [string[]]$ArgList) {
    $ErrorActionPreference = 'Continue'
    $out = & $Exe @ArgList 2>&1 | ForEach-Object { "$_" }
    return ($out -join "`n")
}

# winget elevates the installers itself (one UAC prompt each). Returns the
# exit code; the caller checks the result by detecting the tool again, since
# winget reports "installed, restart required" as a non-zero code.
function Invoke-Winget([string[]]$ArgList) {
    $global:LASTEXITCODE = 0
    & winget @ArgList | Out-Host
    return $LASTEXITCODE
}

# Runs one command elevated (UAC prompt) and returns its exit code. Only the
# install commands go through here; the rest of the script stays unelevated,
# so clones, builds and the user Path belong to the signed-in user even when
# the UAC prompt is answered with another (administrator) account.
function Invoke-Elevated([string]$Exe, [string[]]$ArgList) {
    # Start-Process joins ArgumentList with spaces and adds no quotes.
    $quoted = @($ArgList | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } })
    try {
        $p = Start-Process -FilePath $Exe -ArgumentList ($quoted -join ' ') -Verb RunAs -Wait -PassThru
    } catch {
        Fail "could not start '$Exe' elevated (UAC prompt declined?): $($_.Exception.Message)"
    }
    return $p.ExitCode
}

# Adds Machine and User Path entries the current session does not have yet
# (a fresh install of git, for example), keeping the session's own entries.
function Update-SessionPath {
    $have = @($env:Path -split ';' | Where-Object { $_ })
    $add = @()
    foreach ($scope in @('Machine', 'User')) {
        $p = [Environment]::GetEnvironmentVariable('Path', $scope)
        if (-not $p) { continue }
        foreach ($e in ($p -split ';')) {
            if ($e -and ($have -notcontains $e) -and ($add -notcontains $e)) { $add += $e }
        }
    }
    if ($add.Count -gt 0) { $env:Path = (@($have + $add) -join ';') }
}

# Visual Studio instances, via vswhere. Any version that has the VC tools and
# CMake components counts (2022 = 17.x, 2026 = 18.x, later ones too);
# '-products *' includes Build Tools. Returns @{ Ready; Partial }:
# Ready = newest usable instance, Partial = newest 2022+ instance without the
# C++ parts (or without a Windows SDK), else $null.
function Find-VsToolchain([string]$Vswhere, [string]$VcTools, [string]$CMake) {
    $r = @{ Ready = $null; Partial = $null }
    if (-not (Test-Path $Vswhere)) { return $r }
    $sdk = Test-Path (Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Include\*\um\windows.h')
    $all = @(Get-VsInstances $Vswhere @())
    $ok  = @(Get-VsInstances $Vswhere @('-requires', $VcTools, $CMake))
    if ($sdk -and $ok.Count -gt 0) { $r.Ready = $ok[0]; return $r }
    $newer = @($all | Where-Object { [int](($_.installationVersion -split '\.')[0]) -ge 17 })
    if ($newer.Count -gt 0) { $r.Partial = $newer[0] }
    return $r
}

function Get-VsInstances([string]$Vswhere, [string[]]$Extra) {
    $ArgList = @('-all', '-products', '*', '-format', 'json') + $Extra
    $global:LASTEXITCODE = 0
    $text = (& $Vswhere @ArgList) -join "`n"
    if ($LASTEXITCODE -ne 0) { Fail "vswhere failed (exit code $LASTEXITCODE)" }
    if (-not $text.Trim()) { return @() }
    # Two steps on purpose: 5.1's ConvertFrom-Json emits a JSON array as ONE
    # pipeline object, which @(...) around the cmdlet would wrap again.
    $parsed = $text | ConvertFrom-Json
    $list = @($parsed)
    return @($list | Sort-Object { [version]$_.installationVersion } -Descending)
}

# Shallow clone, or update an existing clone to the ref (re-running is safe).
function Sync-Clone([string]$Dir, [string]$Repo, [string]$Ref, [string]$Name) {
    if (Test-Path (Join-Path $Dir '.git')) {
        Say "Updating $Name in $Dir"
        Invoke-Checked "git fetch ($Name)" { & git -C $Dir fetch --depth 1 origin $Ref }
        Invoke-Checked "git checkout ($Name)" { & git -C $Dir checkout -q FETCH_HEAD }
    } else {
        Say "Cloning $Name ($Ref) into $Dir"
        # core.longpaths: lets git write paths past 260 characters.
        # core.autocrlf=false: files stay LF, so a file trusscli rewrites with
        # LF (addons.make) does not turn "modified" and block the next update.
        Invoke-Checked "git clone ($Name)" { & git clone -c core.longpaths=true -c core.autocrlf=false --depth 1 --branch $Ref $Repo $Dir }
    }
}

# Adds folders to the USER Path (HKCU\Environment), after showing them.
# The value is read and written unexpanded, keeping its registry type, so
# entries such as %USERPROFILE%\... stay as they are ([Environment]::Set-
# EnvironmentVariable would write every entry back expanded). Setting and
# removing a throwaway user variable through .NET afterwards sends the
# "Environment changed" broadcast, so new terminals see the new Path.
# The layout before venue\ and server\: <clone>\bin\anchorbolt.exe, its folder
# on the user Path. Removes both. A binary that is running cannot be deleted:
# then say what holds it and leave the rest of the install as it is.
function Remove-OldLayout([string]$AbDir) {
    $oldBin = Join-Path $AbDir 'bin'
    $oldExe = Join-Path $oldBin 'anchorbolt.exe'
    if (Test-Path -LiteralPath $oldExe) {
        try {
            Remove-Item -LiteralPath $oldExe -Force -ErrorAction Stop
            Say "Removed the old binary $oldExe (now $AbDir\venue\bin\anchorbolt.exe)"
        } catch {
            Say "Could not remove the old binary $oldExe"
            Note 'It is in use: an anchorbolt from the old install is still running (an'
            Note "'anchorbolt start' in a console window, or one started by a task)."
            Note 'Stop it (close that console, or end anchorbolt.exe in Task Manager), then'
            Note "delete $oldExe by hand, or run this installer again."
        }
    }

    # The old folder on the user Path (the registry value and this session).
    $want = $oldBin.TrimEnd('\')
    $key = Get-Item 'HKCU:\Environment'
    if ($key.GetValueNames() -contains 'Path') {
        $raw = $key.GetValue('Path', '', 'DoNotExpandEnvironmentNames')
        $kind = $key.GetValueKind('Path')
        $entries = @($raw -split ';' | Where-Object { $_ })
        $keep = @($entries | Where-Object {
            [Environment]::ExpandEnvironmentVariables($_).TrimEnd('\') -ne $want })
        if ($keep.Count -ne $entries.Count) {
            New-ItemProperty -Path 'HKCU:\Environment' -Name 'Path' -Value ($keep -join ';') `
                -PropertyType $kind -Force | Out-Null
            [Environment]::SetEnvironmentVariable('ANCHORBOLT_PATH_BROADCAST', '1', 'User')
            [Environment]::SetEnvironmentVariable('ANCHORBOLT_PATH_BROADCAST', $null, 'User')
            Say "Removed the old folder from your user Path: $oldBin"
        }
    }
    $env:Path = (@($env:Path -split ';' | Where-Object { $_ -and $_.TrimEnd('\') -ne $want }) -join ';')
}

function Add-UserPath([string[]]$Dirs) {
    $key = Get-Item 'HKCU:\Environment'
    $raw = $key.GetValue('Path', '', 'DoNotExpandEnvironmentNames')
    $kind = 'ExpandString'
    if ($key.GetValueNames() -contains 'Path') {
        $k = $key.GetValueKind('Path')
        if ($k -eq [Microsoft.Win32.RegistryValueKind]::String) { $kind = 'String' }
    }
    $current = @($raw -split ';' | Where-Object { $_ } |
                 ForEach-Object { [Environment]::ExpandEnvironmentVariables($_).TrimEnd('\') })
    $new = @($Dirs | Where-Object { $current -notcontains $_.TrimEnd('\') })

    foreach ($d in $Dirs) {
        if (@($env:Path -split ';') -notcontains $d) { $env:Path = "$d;$env:Path" }
    }
    if ($new.Count -eq 0) {
        Say 'Path: already set up'
        return
    }
    Say 'Add to your user Path (HKCU\Environment, no admin):'
    foreach ($d in $new) { Write-Host "  $d" }
    if (-not (Confirm 'Add these entries?')) {
        Note 'Skipped. They are on Path for this PowerShell session only.'
        return
    }
    $value = (@(@($raw -split ';' | Where-Object { $_ }) + $new) -join ';')
    New-ItemProperty -Path 'HKCU:\Environment' -Name 'Path' -Value $value -PropertyType $kind -Force | Out-Null
    [Environment]::SetEnvironmentVariable('ANCHORBOLT_PATH_BROADCAST', '1', 'User')
    [Environment]::SetEnvironmentVariable('ANCHORBOLT_PATH_BROADCAST', $null, 'User')
    Note 'Added. Terminals opened from now on see it; this one already does.'
}

function Show-SmartAppControl {
    try {
        $v = Get-ItemProperty -Path 'HKLM:\SYSTEM\CurrentControlSet\Control\CI\Policy' `
                              -Name 'VerifiedAndReputablePolicyState' -ErrorAction Stop
        $state = $v.VerifiedAndReputablePolicyState
    } catch {
        return   # not readable (older Windows): say nothing
    }
    switch ($state) {
        0 { $text = 'off' }
        1 { $text = 'on' }
        2 { $text = 'evaluation' }
        default { $text = "unknown ($state)" }
    }
    Write-Host ''
    Write-Host "Smart App Control: $text. When it is on, Windows may block freshly built (unsigned) executables such as anchorbolt.exe and your app."
}

Install-AnchorBolt -Arguments $args
} @args
