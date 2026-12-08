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
# Use a HEAD on the download URL (no GitHub API -> no 60/hr rate limit, no 403).
# The release URL redirects to the asset store; its ETag/Last-Modified changes
# whenever the bundle is rebuilt, so it is our version marker.
$url = "https://github.com/$Repo/releases/download/latest/$ZipName"
$remoteVer = $null
$needUpdate = $true

if ($NoUpdate -and (Test-Path $Exe)) {
  $needUpdate = $false
} else {
  try {
    $head = Invoke-WebRequest -Uri $url -Method Head -MaximumRedirection 5 -UseBasicParsing `
      -Headers @{ "User-Agent" = "rhyoblox-launcher" }
    $remoteVer = $head.Headers["ETag"]
    if (-not $remoteVer) { $remoteVer = $head.Headers["Last-Modified"] }
    if (-not $remoteVer) { $remoteVer = $head.Headers["Content-Length"] }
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
Write-Host "Launching rhyoblox - place $PlaceId" -ForegroundColor Cyan
& $Exe --place-id $PlaceId --roblosecurity $Cookie
