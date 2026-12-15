# AnchorBolt on Windows: test plan for install.ps1 and `start` crash handling

Machine: Windows 11 Home 24H2 (26100), Japanese UI, Windows PowerShell 5.1 only,
4 cores / 8 threads, 16 GB RAM. VS Community 2026 (18.x) with the C++ workload
and git 2.53 are installed machine-wide. LongPathsEnabled=1, Smart App Control off.

Inputs:
- `install.ps1` from branch `add/install-windows`:
  `https://raw.githubusercontent.com/tettou771/anchorbolt/add/install-windows/scripts/install.ps1`
  (save it with `curl.exe -fsSLo install.ps1 <that URL>`). The installer itself
  clones anchorbolt `main` unless `ANCHORBOLT_REF` says otherwise.
- Branch `fix/win-error-dialog` for part F.6.

## How to report

For every numbered step record: the exact command, the exit code
(`$LASTEXITCODE` right after a native command, or "threw: <message>" for a
PowerShell error), wall-clock time for long steps, and the last ~20 lines of
output (the whole output when something fails). Copy text, not screenshots,
except for dialogs. Mark each step PASS / FAIL / BLOCKED with one line why.

## What this run does NOT cover

- The toolchain-install branch (winget installing Visual Studio / git, the VS
  "modify" path, adding the OpenSSH capability): VS, git and ssh-keygen are
  already machine-wide, so the script only detects them. This needs a bare
  machine or VM later.
- Long paths (LongPathsEnabled=1 here) and Smart App Control enforcement (off
  here). Only the "Smart App Control: off" line at the end is checked.
- PowerShell 7 (not installed).

## A. Setup: a fresh local user (protects the owner's settings)

The owner's `C:\TrussC`, its `trusscli` and `%USERPROFILE%\.trussc` are real
settings and must not change. Run everything below as a NEW local user, so the
profile, user Path and `.trussc` are fresh. VS and git are shared machine-wide.

1. **Needs a human (UAC, administrator):** announce it, then in an elevated
   PowerShell:
   `net user abtest <password> /add` (standard user, NOT in Administrators).
   Record the command output.
2. Sign in as `abtest` once (Windows sets up the profile; a human may be
   needed at the sign-in screen). From then on work in a normal (non-admin)
   PowerShell 5.1 window as `abtest`. Record `whoami`, `$env:USERPROFILE`.
3. Confirm the isolation before anything else, and record the output:
   - `Get-Command trusscli -ErrorAction SilentlyContinue` -> expected: nothing.
     If a trusscli shows up (the machine Path may contain `C:\TrussC\...`),
     record its path and STOP: report back before going on, the installer would
     use it (step B.6 tests that case on purpose).
   - `Test-Path $env:USERPROFILE\.trussc` -> expected `False`.
   - `[Environment]::GetEnvironmentVariable('Path','User')` and
     `[Environment]::GetEnvironmentVariable('Path','Machine')`.
   - `Get-ExecutionPolicy -List`.
4. Record what the script will detect: `git --version`, `Get-Command ssh-keygen`,
   `& "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -all -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 Microsoft.VisualStudio.Component.VC.CMake.Project -property installationPath`,
   `winget --version`.
5. Download `install.ps1` (see Inputs) to `C:\Users\abtest\install.ps1`. Check it is ASCII:
   `(Get-Content .\install.ps1 -Raw) -match '[^\x00-\x7F]'` -> expected `False`.
6. Static parse check on the real 5.1:
   `$e=$null; [void][System.Management.Automation.Language.Parser]::ParseFile("$PWD\install.ps1",[ref]$null,[ref]$e); $e`
   -> expected: no output. Record any errors verbatim.

## B. Installer

Use `$env:ANCHORBOLT_JOBS = '2'` in every run (memory). It reaches both
builds: `tools\build_win.bat --jobs 2` for trusscli and `trusscli build -j 2`
for anchorbolt. Record the free memory before and the lowest value during
each build. The first run stopped here for lack of memory: at that time
`build_win.bat` had no jobs option and compiled with every core.

1. Help: `powershell -ExecutionPolicy Bypass -File .\install.ps1 -Help` ->
   usage printed, exit 0. Then without `-ExecutionPolicy Bypass`:
   `.\install.ps1 -Help` -> expected: blocked by execution policy (record the
   message; this is the documented reason for `-ExecutionPolicy Bypass`).
2. First run, as a file, interactive (answer the questions by hand):
   `$env:ANCHORBOLT_JOBS='2'; powershell -ExecutionPolicy Bypass -File .\install.ps1; "exit=$LASTEXITCODE"`
   Record: total time; time of the TrussC clone, the trusscli build and the
   anchorbolt build (the `==>` lines mark the steps); every question asked and
   what you answered; the "Visual Studio <version>: <path>" line (expected the
   18.x Community path); the "Add to your user Path" list (expected two
   entries: `...\anchorbolt\TrussC\tools\trusscli\bin` and
   `...\anchorbolt\anchorbolt\bin`); the "Installed:" line; the Smart App
   Control line (expected "off"). Expected: no "Missing on this machine"
   block, no UAC prompt, exit 0.
   Watch for: any red `NativeCommandError` / `RemoteException` around git or
   build output (5.1 turning stderr into errors), build_win.bat stopping at a
   prompt (it must not; stdin is nul), the TrussC Hub window opening (it must
   not; TC_NO_LAUNCH=1), "vcvarsall.bat did not put cl.exe on PATH" or "no
   cmake on PATH".
3. After step 2, in a NEW PowerShell window: `$env:Path -split ';'` (the two
   entries present?), the raw registry value and its type:
   `(Get-Item HKCU:\Environment).GetValue('Path','', 'DoNotExpandEnvironmentNames')`,
   `(Get-Item HKCU:\Environment).GetValueKind('Path')`. Check
   `Get-ItemProperty HKCU:\Environment` has no `ANCHORBOLT_PATH_BROADCAST`
   left. Also open a NEW window from the Start menu (not from the old
   console) and check `Get-Command anchorbolt, trusscli` (broadcast reached
   Explorer?).
4. `anchorbolt --version`, `trusscli --version`, `anchorbolt where` -> record
   output and exit codes. `anchorbolt --version` must print in the console
   (console subsystem) and return 0.
5. Re-run, piped, yes to all, to check that a re-run is safe and the piped
   form works. Serve the local file to `iex` the same way `irm` would:
   `$env:ANCHORBOLT_YES='1'; $env:ANCHORBOLT_JOBS='2'; Get-Content -Raw .\install.ps1 | iex`
   Expected: "Updating TrussC in ..." and "Updating anchorbolt in ..." (no
   re-clone), "trusscli found: ...\anchorbolt\TrussC\tools\trusscli\bin\trusscli.exe"
   (now on Path, so the build_win.bat step is skipped), "Path: already set
   up", exit without error, and the PowerShell window stays open. Afterwards
   check that no helper leaked into the session: `Get-Command Say, Fail,
   Confirm -ErrorAction SilentlyContinue` -> nothing; `$AbYes` -> empty.
   Then `Remove-Item Env:\ANCHORBOLT_YES`.
6. Too-old trusscli case (no change to the owner's files): only if the
   owner's old trusscli exe is readable by `abtest` (on this machine it is
   `C:\TrussC\tools\bin\trusscli.exe`, an older layout; do NOT run upgrade on it):
   `$env:Path = 'C:\TrussC\tools\bin;' + $env:Path; powershell -ExecutionPolicy Bypass -File .\install.ps1`
   (a new process inherits this Path). Expected: stops with "the trusscli on
   PATH (...) is too old ... run 'trusscli upgrade'", non-zero exit, nothing
   written under `C:\TrussC`. `C:\TrussC` is writable by every signed-in user
   on this machine, so permissions do not prove this: compare before and after
   (`git -C C:\TrussC status --short` and the newest file time under it). Record `trusscli build --help` of that exe.
   Close that window afterwards. If it is not readable, mark BLOCKED.
7. Optional (only if time allows, takes a full rebuild): the real one-liner
   against GitHub works only after the branch is merged; skip unless told.
8. Optional: a second install root to check the warnings:
   `$env:ANCHORBOLT_HOME='C:\Users\abtest\AppData\Local\a-rather-long-folder-name-for-testing\anchorbolt'`
   then run with `-Help` is not enough (the warning comes after argument
   parsing): run it and press `n` at the first question, or Ctrl+C after the
   "Install root" lines. Expected: the long-path note. Remove the variable
   afterwards.

## C. A tiny test app, pinned, in a local repository

1. `cd $env:USERPROFILE; trusscli new tinyapp` -> record output.
2. `Set-Content -Encoding Ascii tinyapp\.trussc-version 'v0.9.1'`
   (a released tag; record which TrussC version the trusscli reports and
   whether v0.9.1 is accepted).
3. Make it a git repository:
   `cd tinyapp; git init -b main; git add -A; git -c user.name=t -c user.email=t@example.invalid commit -m init; cd ..`
4. The URL for deploy is `file:///C:/Users/abtest/tinyapp` (forward slashes).

## D. deploy

Work in a scratch folder: `mkdir $env:USERPROFILE\deploytest; cd $env:USERPROFILE\deploytest`.

1. `anchorbolt deploy --no-build file:///C:/Users/abtest/tinyapp` -> expected:
   clones into `.\tinyapp`, no build, exit 0. Record output.
2. Full deploy in a second folder (or after deleting `.\tinyapp`):
   `anchorbolt deploy file:///C:/Users/abtest/tinyapp`. Record time, whether
   TrussC v0.9.1 was downloaded into `%USERPROFILE%\.trussc` (list the folder),
   the final lines, exit code, and that `tinyapp\bin\tinyapp.exe` exists.
   If `trusscli build` honours jobs only via `-j`, note that deploy does not
   pass one (memory use on this machine).
3. Re-run the same command: expected "continues in the existing clone"
   (fetch / fast-forward / build), exit 0.
4. `anchorbolt where` -> record.

## E. SSH deploy key (as far as it goes without a private repository)

1. No terminal on stdin, two ways (PowerShell 5.1 has no `<` redirection):
   a. `$null | anchorbolt deploy git@github.com:tettou771/anchorbolt-no-such-repo.git`
      (stdin is a pipe) -> expected: a key pair is created, the public key is
      printed, the "add it and run the same command again" message, exit code 2.
   b. `cmd /c "anchorbolt deploy git@github.com:tettou771/anchorbolt-no-such-repo.git < nul"`
      (stdin is NUL, which Windows reports as a terminal) -> record what
      happens: expected the "Press Enter" prompt, then exit code 2 at end of
      input. Record both; a difference between a and b is a finding.
   In both cases Record the key file path and
   `icacls <private key file>` (who can read it).
2. `anchorbolt where` -> the deploy key is listed.
3. Same command interactively, press Enter at the prompt -> expected: git's
   own error is shown (repository not found / permission denied) and the same
   question is asked again; it repeats until Ctrl+C (the command waits for the
   key to be accepted and never clones before that). Record: whether ssh asked to confirm the GitHub
   host key (and whether it hung waiting), which `ssh.exe` git used
   (`git config --show-origin core.sshCommand` is not set yet; run
   `where.exe ssh` and check the output lines), and whether
   `%USERPROFILE%\.ssh\known_hosts` now contains github.com.
4. Clean up: delete the key files `anchorbolt where` listed for this repo.

## F. Crash dialog under `anchorbolt start`

Goal: when the supervised app crashes, does an OS error dialog appear, and
does the supervisor restart the app?

1. `cd $env:USERPROFILE; trusscli new crashtest`. In `crashtest\src\tcApp.cpp`
   add `#include <cstdlib>` at the top and put this in `update()`:
   ```cpp
   if (getElapsedTimef() > 3.0f) {
       const char* m = getenv("CRASH_MODE");
       string mode = m ? m : "";
       if (mode == "av") { volatile int* p = nullptr; *p = 1; }   // access violation
       if (mode == "abort") abort();
   }
   ```
   Build: `trusscli build --release --yes -j 4 -p crashtest`.
2. Note the WER setting first (do not change it):
   `Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\Windows Error Reporting' -Name DontShowUI -ErrorAction SilentlyContinue`.
3. Access violation, current anchorbolt (main):
   `$env:CRASH_MODE='av'; anchorbolt start -p .\crashtest\bin\crashtest.exe --no-server`
   Let it run ~60 s, then Ctrl+C. Record: does a dialog appear (screenshot
   + its title/text), does the app window come back after each crash, the
   supervisor lines about "app exited (code ...)" and the exit code shown
   (expected 3221225477 = 0xC0000005), how many restarts in 60 s. If a dialog
   appears, record whether the restart happens only after it is closed.
4. Same with `$env:CRASH_MODE='abort'` (expected code 3 or 0xC0000409).
5. Event Viewer -> Windows Logs -> Application: record the "Application Error"
   (1000) / "Windows Error Reporting" (1001) entries for crashtest.exe.
6. Repeat 3 and 4 with an anchorbolt built from branch `fix/win-error-dialog`
   (adds SetErrorMode in the supervisor; build it from that branch with
   `trusscli build --release --yes -j 4 -p <clone>` in a separate clone under
   the test user). Expected: no dialog for the access violation; `abort()`
   may still reach Windows Error Reporting. Record both, side by side with
   the results of 3 and 4.
7. `Remove-Item Env:\CRASH_MODE`.

## G. Cleanup (as the owner, after reporting)

Sign out `abtest`; **needs a human (UAC):** `net user abtest /delete`, then
delete `C:\Users\abtest`. Nothing was installed machine-wide by these steps.
