rhyoblox - Roblox WebClient host
=================================

USAGE
-----
rhyoblox.exe --place-id <PLACE_ID> --roblosecurity <COOKIE>

  --place-id N        The numeric place ID to join (e.g. 72858262610964)
  --roblosecurity V   Your .ROBLOSECURITY cookie value (from browser DevTools)
  --version           Print build info and exit
  --help              Show all options

TIPS
----
- The window is 1280x720 by default.
- Settings are auto-fetched from Roblox CDN on startup (fixes Error 256).
- To skip the fetch: set environment variable WC_SETTINGS_NO_FETCH=1
  and point WC_SETTINGS at a saved settings JSON file.
- If you get an MSVCP140.dll error, install the Visual C++ Redistributable
  from https://aka.ms/vs/17/release/vc_redist.x64.exe

HOW TO GET YOUR COOKIE
-----------------------
1. Open Roblox in Chrome/Firefox, log in.
2. Open DevTools (F12) > Application > Cookies > .roblox.com
3. Copy the value of ".ROBLOSECURITY"
4. Paste it after --roblosecurity (keep it secret!)

SOURCE
------
https://github.com/PollutedHub/rhyoblox
