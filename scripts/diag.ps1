# Runs rhyoblox through the self-updating launcher with full host logging.
# The host writes the log itself (unbuffered) when WEBLOX_LOG_FILE is set, so
# the capture survives a freeze/force-kill and is not truncated by the console.
$ErrorActionPreference = "SilentlyContinue"
$root = Join-Path $env:USERPROFILE "rhyoblox"
$env:WEBLOX_LOG_FILE = Join-Path $root "full.log"
Write-Host "Logging to $env:WEBLOX_LOG_FILE"
Write-Host "Play until it freezes / crashes, then close the window."
& (Join-Path $root "rhyoblox.ps1")
