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

param(
  [string]$PlaceId = "72858262610964",
  [string]$Cookie,
  [switch]$NoUpdate
)

$ErrorActionPreference = "Stop"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$Repo       = "PollutedHub/rhyoblox"
$Root       = Join-Path $env:USERPROFILE "rhyoblox"
$AppDir     = Join-Path $Root "app"
$ExeDir     = Join-Path $AppDir "rhyoblox-windows-x64"
$Exe        = Join-Path $ExeDir "rhyoblox.exe"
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

if ($NoUpdate -and (Test-Path $Exe)) {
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
  $zip = Join-Path $env:TEMP $ZipName
  Write-Host "Downloading $url" -ForegroundColor Gray
  Invoke-WebRequest $url -OutFile $zip
  if (Test-Path $AppDir) { Remove-Item $AppDir -Recurse -Force }
  New-Item -ItemType Directory -Force -Path $AppDir | Out-Null
  Expand-Archive $zip -DestinationPath $AppDir -Force
  Remove-Item $zip -Force
  if ($remoteVer) { Set-Content -Path $VerFile -Value $remoteVer }
  Write-Host "Updated." -ForegroundColor Green
}

if (-not (Test-Path $Exe)) { throw "rhyoblox.exe not found at $Exe" }

# --- launch ----------------------------------------------------------------
# The host writes its own log (unbuffered) so a crash never loses the tail the
# way the console scrollback did. Set WEBLOX_LOG_FILE yourself to move it.
if (-not $env:WEBLOX_LOG_FILE) { $env:WEBLOX_LOG_FILE = Join-Path $Root "last-run.log" }
Write-Host "Launching rhyoblox - place $PlaceId" -ForegroundColor Cyan
Write-Host "Log: $env:WEBLOX_LOG_FILE" -ForegroundColor Gray
$started = Get-Date
& $Exe --place-id $PlaceId --roblosecurity $Cookie
$rawExit = $LASTEXITCODE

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
  Write-Host "Send the exit code, last-run.log and any crash-* files." -ForegroundColor Yellow
}
