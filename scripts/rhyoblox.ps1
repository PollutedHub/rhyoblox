# rhyoblox self-updating launcher
#
# Checks the rolling "latest" GitHub release, downloads the Windows bundle only
# when it has changed since the last run, then launches rhyoblox into your place.
#
# First run: it will tell you to drop your .ROBLOSECURITY cookie into
#   %USERPROFILE%\rhyoblox\cookie.txt   (one line, nothing else)
# After that, just run this script (or rhyoblox.bat) and it keeps itself current.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File rhyoblox.ps1
#   powershell -ExecutionPolicy Bypass -File rhyoblox.ps1 -PlaceId 189707
#   powershell -ExecutionPolicy Bypass -File rhyoblox.ps1 -NoUpdate       # skip the update check
#   powershell -ExecutionPolicy Bypass -File rhyoblox.ps1 -Cookie "_|WARNING..."
#   powershell -ExecutionPolicy Bypass -File rhyoblox.ps1 -Rollback       # run the previous build
#   powershell -ExecutionPolicy Bypass -File rhyoblox.ps1 -NoReport       # do not build report.zip
#
# Updates are downloaded beside the working copy and only swapped in once they
# unpack cleanly; the build they replace is kept in app-prev for -Rollback.
# The launcher updates itself from each new build. Logs of the last 10 runs are
# kept in logs\ (last-run.log is always the newest).

param(
  [string]$PlaceId = "72858262610964",
  [string]$Cookie,
  [switch]$NoUpdate,
  [switch]$Rollback,
  [switch]$NoReport
)

$ErrorActionPreference = "Stop"
# Windows PowerShell 5.1 redraws its progress bar for every chunk, which makes
# a 150 MB Invoke-WebRequest take many minutes. curl.exe does the download.
$ProgressPreference = "SilentlyContinue"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$Repo       = "PollutedHub/rhyoblox"
$Root       = Join-Path $env:USERPROFILE "rhyoblox"
$AppDir     = Join-Path $Root "app"
$ExeDir     = Join-Path $AppDir "rhyoblox-windows-x64"
$Exe        = Join-Path $ExeDir "rhyoblox.exe"
$PrevDir    = Join-Path $Root "app-prev"
$NewDir     = Join-Path $Root "app-new"
$LogDir     = Join-Path $Root "logs"
$VerFile    = Join-Path $Root ".release-version"
$CookieFile = Join-Path $Root "cookie.txt"
$ZipName    = "rhyoblox-windows-x64.zip"

New-Item -ItemType Directory -Force -Path $Root | Out-Null

# --- cookie: -Cookie wins, else cookie.txt ---------------------------------
if (-not $Cookie -and (Test-Path $CookieFile)) {
  $Cookie = (Get-Content $CookieFile -Raw).Trim()
}
if (-not $Cookie) {
  Write-Host ""
  Write-Host "No .ROBLOSECURITY cookie found." -ForegroundColor Yellow
  Write-Host "Paste your cookie (one line) into this file, then run again:" -ForegroundColor Yellow
  Write-Host "  $CookieFile" -ForegroundColor White
  Write-Host ""
  Write-Host "Get it from Chrome: F12 -> Application -> Cookies -> roblox.com -> .ROBLOSECURITY" -ForegroundColor Gray
  if (-not (Test-Path $CookieFile)) { "" | Set-Content -Path $CookieFile }
  return
}

# --- update check ----------------------------------------------------------
# GET the tiny build-id.txt asset (its contents are the build's commit SHA) and
# compare to the local marker. No GitHub API (avoids the 60/hr 403) and a plain
# GET, because a HEAD on the signed asset URL returns 401.
$url    = "https://github.com/$Repo/releases/download/latest/$ZipName"
$verUrl = "https://github.com/$Repo/releases/download/latest/build-id.txt"
$remoteVer = $null
$needUpdate = $true

if ($Rollback) {
  $prevExe = Join-Path $PrevDir "rhyoblox-windows-x64\rhyoblox.exe"
  if (-not (Test-Path $prevExe)) { throw "No previous build to roll back to ($prevExe)" }
  Write-Host "Running the previous build (rollback)." -ForegroundColor Yellow
  $Exe = $prevExe
  $needUpdate = $false
} elseif ($NoUpdate -and (Test-Path $Exe)) {
  $needUpdate = $false
} else {
  try {
    $resp = Invoke-WebRequest -Uri $verUrl -MaximumRedirection 5 -UseBasicParsing `
      -Headers @{ "User-Agent" = "rhyoblox-launcher" }
    $raw = $resp.Content
    if ($raw -is [byte[]]) {
      $remoteVer = ([System.Text.Encoding]::UTF8.GetString($raw)).Trim()
    } else {
      $remoteVer = ("$raw").Trim()
    }
  } catch {
    $remoteVer = $null
  }

  $localVer = if (Test-Path $VerFile) { (Get-Content $VerFile -Raw).Trim() } else { "" }

  if ($remoteVer) {
    if (($remoteVer -eq $localVer) -and (Test-Path $Exe)) {
      $needUpdate = $false
      Write-Host "rhyoblox is up to date." -ForegroundColor Green
    } else {
      Write-Host "New build available - updating..." -ForegroundColor Cyan
    }
  } elseif (Test-Path $Exe) {
    Write-Host "Update check unavailable - launching the version you have." -ForegroundColor Yellow
    $needUpdate = $false
  } else {
    Write-Host "Update check unavailable - downloading fresh..." -ForegroundColor Yellow
    $needUpdate = $true
  }
}

# --- download + extract ----------------------------------------------------
if ($needUpdate) {
  # Download to .part, then rename: Expand-Archive only accepts a .zip name.
  $part = Join-Path $Root "$ZipName.part"
  $zip = Join-Path $Root $ZipName
  foreach ($f in @($part, $zip)) { if (Test-Path $f) { Remove-Item $f -Force } }
  Write-Host "Downloading the new build..." -ForegroundColor Gray
  $curl = Get-Command curl.exe -ErrorAction SilentlyContinue
  $ok = $false
  try {
    if ($curl) {
      & $curl.Source -L --fail --retry 3 --progress-bar -o $part $url
      $ok = ($LASTEXITCODE -eq 0)
    } else {
      Invoke-WebRequest $url -OutFile $part -UseBasicParsing
      $ok = $true
    }
    if ($ok) { Move-Item $part $zip -Force }
  } catch { $ok = $false }

  # Unpack next to the working copy; only a complete bundle replaces it.
  $swapped = $false
  if ($ok -and (Test-Path $zip)) {
    try {
      if (Test-Path $NewDir) { Remove-Item $NewDir -Recurse -Force }
      New-Item -ItemType Directory -Force -Path $NewDir | Out-Null
      Expand-Archive $zip -DestinationPath $NewDir -Force
      if (Test-Path (Join-Path $NewDir "rhyoblox-windows-x64\rhyoblox.exe")) {
        if (Test-Path $PrevDir) { Remove-Item $PrevDir -Recurse -Force }
        if (Test-Path $AppDir) { Move-Item $AppDir $PrevDir }
        Move-Item $NewDir $AppDir
        $swapped = $true
      }
    } catch {
      Write-Host "Unpacking failed: $($_.Exception.Message)" -ForegroundColor Yellow
      # Put the working build back if the swap got half way.
      if (-not (Test-Path $AppDir) -and (Test-Path $PrevDir)) {
        Move-Item $PrevDir $AppDir -ErrorAction SilentlyContinue
      }
    }
  }
  foreach ($f in @($part, $zip)) {
    if (Test-Path $f) { Remove-Item $f -Force -ErrorAction SilentlyContinue }
  }
  if (Test-Path $NewDir) { Remove-Item $NewDir -Recurse -Force -ErrorAction SilentlyContinue }

  if ($swapped) {
    if ($remoteVer) { Set-Content -Path $VerFile -Value $remoteVer }
    $short = if ($remoteVer) { $remoteVer.Substring(0, [Math]::Min(7, $remoteVer.Length)) } else { "?" }
    Write-Host "Updated to build $short. (Previous build kept: run with -Rollback.)" -ForegroundColor Green
    # Keep the launcher itself current: the bundle carries the newest copy.
    # PowerShell has already read this script, so replacing it is safe and
    # takes effect next launch.
    foreach ($f in @("rhyoblox.ps1", "rhyoblox.bat")) {
      $src = Join-Path $ExeDir $f
      $dst = Join-Path $Root $f
      if ((Test-Path $src) -and ((-not (Test-Path $dst)) -or
          ((Get-FileHash $src).Hash -ne (Get-FileHash $dst).Hash))) {
        Copy-Item $src $dst -Force
        Write-Host "Launcher updated ($f)." -ForegroundColor Green
      }
    }
  } elseif (Test-Path $Exe) {
    Write-Host "Update failed - launching the build you already have." -ForegroundColor Yellow
  } else {
    throw "Download failed and no build is installed yet. Check your connection and run again."
  }
}

if (-not (Test-Path $Exe)) { throw "rhyoblox.exe not found at $Exe" }

# --- launch ----------------------------------------------------------------
# The host writes its own log (unbuffered) so a crash never loses the tail the
# way the console scrollback did. Set WEBLOX_LOG_FILE yourself to move it.
if (-not $env:WEBLOX_LOG_FILE) {
  # Keep a log per run (the newest 10) so a crash is never overwritten by
  # the next launch; last-run.log is always the newest one.
  New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
  $last = Join-Path $Root "last-run.log"
  if (Test-Path $last) {
    $stamp = (Get-Item $last).LastWriteTime.ToString("yyyyMMdd-HHmmss")
    Move-Item $last (Join-Path $LogDir "run-$stamp.log") -Force -ErrorAction SilentlyContinue
  }
  Get-ChildItem $LogDir -Filter "run-*.log" -ErrorAction SilentlyContinue |
    Sort-Object LastWriteTime -Descending | Select-Object -Skip 10 |
    Remove-Item -Force -ErrorAction SilentlyContinue
  $env:WEBLOX_LOG_FILE = $last
}
Write-Host "Launching rhyoblox - place $PlaceId" -ForegroundColor Cyan
Write-Host "Log: $env:WEBLOX_LOG_FILE" -ForegroundColor Gray
$started = Get-Date
& $Exe --place-id $PlaceId --roblosecurity $Cookie
$rawExit = $LASTEXITCODE
$exitHex = "0x{0:X8}" -f [BitConverter]::ToUInt32([BitConverter]::GetBytes([int]$(if ($null -ne $rawExit) { $rawExit } else { 0 })), 0)

# --- exit report -----------------------------------------------------------
# A native crash ends the process with an NTSTATUS code and no message of its
# own; decoding it here is the difference between "it just closed" and a lead.
if ($null -ne $rawExit -and $rawExit -ne 0) {
  $code = [BitConverter]::ToUInt32([BitConverter]::GetBytes([int]$rawExit), 0)
  $hex = "0x{0:X8}" -f $code
  $known = @{
    "0x00000002" = "bad command-line option";
    "0x00000003" = "startup failed (see the log)";
    "0xC0000005" = "ACCESS_VIOLATION - host code touched bad memory";
    "0xC00000FD" = "STACK_OVERFLOW";
    "0xC0000374" = "HEAP_CORRUPTION - memory was freed twice or written past its end";
    "0xC0000409" = "STACK_BUFFER_OVERRUN / fail-fast (often heap corruption or an invalid CRT call)";
    "0xC0000017" = "NO_MEMORY - Windows ran out of commit (RAM + page file)";
    "0xC000012D" = "COMMITMENT_LIMIT - Windows ran out of commit (RAM + page file)";
    "0xC0000135" = "DLL_NOT_FOUND - a DLL is missing from the bundle";
    "0xC000001D" = "ILLEGAL_INSTRUCTION";
    "0x40010004" = "killed (window closed / Task Manager)";
    "0xC000013A" = "Ctrl+C";
  }
  # String keys: PowerShell reads 0xC0000005 as a negative Int32.
  $what = if ($known.ContainsKey($hex)) { $known[$hex] } else { "unknown" }
  Write-Host ""
  Write-Host "rhyoblox exited with $hex ($what) after $([int]((Get-Date) - $started).TotalSeconds) s" -ForegroundColor Red
  if (Test-Path $env:WEBLOX_LOG_FILE) {
    Write-Host "--- last 40 log lines ($env:WEBLOX_LOG_FILE) ---" -ForegroundColor Gray
    Get-Content $env:WEBLOX_LOG_FILE -Tail 40
  }
  $logDir = Split-Path -Parent $env:WEBLOX_LOG_FILE
  $reports = Get-ChildItem -Path $logDir -Filter "crash-*" -ErrorAction SilentlyContinue |
    Where-Object { $_.LastWriteTime -ge $started }
  if ($reports) {
    Write-Host "Crash report files:" -ForegroundColor Yellow
    $reports | ForEach-Object { Write-Host "  $($_.FullName)" }
  }
}

# --- report.zip --------------------------------------------------------------
# One file to drag into a chat: this run's log, any crash files it produced,
# and a summary (build, exit code, Windows version, GPU).
if (-not $NoReport -and (Test-Path $env:WEBLOX_LOG_FILE)) {
  try {
    $logDir = Split-Path -Parent $env:WEBLOX_LOG_FILE
    $stage = Join-Path $Root "report-staging"
    $reportZip = Join-Path $Root "report.zip"
    if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $stage | Out-Null
    Copy-Item $env:WEBLOX_LOG_FILE (Join-Path $stage "last-run.log")
    Get-ChildItem -Path $logDir -Filter "crash-*" -ErrorAction SilentlyContinue |
      Where-Object { $_.LastWriteTime -ge $started } |
      ForEach-Object { Copy-Item $_.FullName $stage }
    $build = if (Test-Path $VerFile) { (Get-Content $VerFile -Raw).Trim() } else { "unknown" }
    $os = (Get-CimInstance Win32_OperatingSystem -ErrorAction SilentlyContinue)
    $gpu = (Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue |
      Select-Object -ExpandProperty Name) -join ", "
    $ramGb = if ($os) { [math]::Round($os.TotalVisibleMemorySize / 1MB, 1) } else { "?" }
    @(
      "build:      $build",
      "rollback:   $Rollback",
      "place:      $PlaceId",
      "started:    $started",
      "ran for:    $([int]((Get-Date) - $started).TotalSeconds) s",
      "exit code:  $exitHex",
      "windows:    $(if ($os) { $os.Caption + ' ' + $os.Version } else { '?' })",
      "ram:        $ramGb GB",
      "gpu:        $gpu"
    ) | Set-Content (Join-Path $stage "summary.txt")
    if (Test-Path $reportZip) { Remove-Item $reportZip -Force }
    Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $reportZip -Force
    Remove-Item $stage -Recurse -Force
    Write-Host ""
    Write-Host "Report ready: $reportZip  (drag this one file into the chat)" -ForegroundColor Cyan
    Start-Process explorer.exe "/select,`"$reportZip`""
  } catch {
    Write-Host "Could not build report.zip: $($_.Exception.Message)" -ForegroundColor Yellow
  }
}
