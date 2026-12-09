## Findings

Measured against `version-aef21dbbee1e453e` (0.749) unless stated otherwise;

### Game-state tap (2026-12-09)

Added `src/game_tap.{c,h}` and the `--game-tap-file PATH` CLI flag
(`WEBLOX_GAME_TAP_FILE` env; defaults to `<status>.game.json` when
`--status-file` is set). The host now writes a sidecar JSON object at 10 Hz
with `{ts, pid, state, tap{loaded,source,error}, self{name,user_id,health,
cframe[16],stale}, players[...], uis[...]}`. The writer is atomic
(`PATH.tmp` + rename) and owns three buffers behind one mutex; `players`
and `uis` are pre-serialized JSON arrays which the host inlines verbatim
(caps 256 KiB / 128 KiB). The sidecar is Rhyolite's inspector-panel feed.

Values come from an optional `rhyoblox_tap.dll` / `librhyoblox_tap.so` /
`librhyoblox_tap.dylib` loaded next to the host executable (override via
`WEBLOX_GAME_TAP_LIB`). The ABI is one call, `rhyoblox_tap_init(const
struct rhyoblox_tap_host_api* api)`, passing six thread-safe setters; see
`tap/rhyoblox_tap_api.h` and [`docs/GAME-TAP.md`](GAME-TAP.md). The
reference tap in `tap/rhyoblox_tap.c` (opt-in build:
`-DWEBLOX_BUILD_TAP_DLL=ON`) fills `self` with a drifting identity CFrame
so the end-to-end path can be exercised without engine reversing. A real
tap hooks the engine's per-frame view-matrix upload (`glUniformMatrix4fv`
/ `wgpuQueueWriteBuffer`) for `self.cframe` and decodes the WebTransport
RNA replication streams for `players[]`; neither is stable across engine
builds and both must be re-verified on every `deps/pins.env` move.



### iPhone (iOS arm64) build (2026-12-09)

Shape: `rhyoblox.framework` (host + engine + SDL3 static + Dawn static +
OpenSSL/ngtcp2/nghttp3 + curl with Secure Transport) on the `ios-latest`
release, embedded in the Rhyolite iOS app's IPA by its workflow: iOS runs
only signed code shipped inside the app, so unlike Android it cannot be
downloaded later. The app (UIKit, owns UIApplicationMain) `dlopen`s the
framework and calls `rhyoblox_ios_run` on the main thread after setting the
launch environment; `SDL_MAIN_HANDLED` + `SDL_SetMainReady` keep SDL from
taking the app over. One game per app (iOS gives an app one process and the
host's globals are per process), and the app exits when the game ends.

What the page does on an iPhone (pinned `WasmPlayer.js`): `De()` gives
hostOS 3 for `iPhone|iPad|iPod`, the flag set is `iOSWebClientApp`, and
`set_pretend_platform` is `"desktop"` because `Re()` only tests for
`Android`; `isMobileDevice` is true (`/Mobi/` matches Safari's `Mobile/`), so
the 1.31 pixel-ratio cap applies. The iOS build reports exactly that, with a
Safari UA; `WEBLOX_PRETEND_PLATFORM` overrides the platform for testing.
Whether the engine shows touch controls under "desktop" on an iPhone:
unknown until a phone runs it.

native-dawn v0.1.6 has no iOS asset (`ios-arm64`, `ios-arm64-simulator`,
`ios` all 404 on 2026-12-09), so `build-dawn-ios.yml` builds the pinned Dawn
commit with Dawn's CMake (`DAWN_FETCH_DEPENDENCIES`, Metal only,
`DAWN_BUILD_MONOLITHIC_LIBRARY=STATIC`) on `macos-15`. The engine archive is
`build-engine.yml platforms=ios-arm64` (Homebrew clang,
`--target=arm64-apple-ios15.0`, the Xcode iPhoneOS SDK as sysroot, `-fPIC`);
the framework links it with ld64.lld like the macOS executable.

Memory: a sideloaded app has no extended-virtual-addressing entitlement, so
the iOS host does not use WABT's 8 GiB guard reservation. It maps the page's
`FIntWasmMemoryPages` (32768 = 2 GiB, the browser's initial = maximum) and
keeps as much PROT_NONE guard behind it as `mmap` allows (8, 6, 4, 3 GiB
tried in turn). There is no Metal work from the background on iOS: presents
stop on `WILL_ENTER_BACKGROUND` and resume on `DID_ENTER_FOREGROUND` (same
layer). OpenSSL gets the CA list from the app (`SSL_CERT_FILE`, curl.se's
`cacert.pem` packed with the framework). Engine: build-engine run 48287181994 compiled every TU at O3 on the
Apple Silicon `macos-15` runner (3 parallel TUs) in 4 h 50 m;
`engine-ios-arm64-static-o3.tar.zst` is 93,207,020 B. The same day the
Android O3 leg took a 16 GB GitHub runner down twice (out of memory), and an
arm64 macOS backup run (48327603229) was never picked up ("not acquired by
Runner of type hosted"), so the iOS leg now runs on `macos-15-intel`.
Not yet run on a phone.

### Android (arm64 phones) build (2026-12-09)

What the page does on Android, read from the pinned `WasmPlayer.js`
(`mirror/files/`): `Re()` tests `navigator.userAgent` for `Android`; then the
engine gets `set_pretend_platform("mobile")` instead of `"desktop"`, the flag
set is `AndroidWebClientApp` (`Ct[$e()]`, hostOS 4) instead of `WebClientApp`,
host info reports `hostOS` 4 / `mobile` true, and the effective pixel ratio
is `min(devicePixelRatio, 1.31) * renderScale` (`he ? 1.31 : Infinity`). The
Android build (`__ANDROID__`) reports the same: Chrome-on-Android UA, flag
set URL `.../v2/settings/application/AndroidWebClientApp`, `mobile`,
`is_mobile_browser`/`is_touch_mobile`/`is_touch_screen_device` 1,
`has_keyboard`/`has_mouse` 0, and a canvas of CSS size (window pixels /
density) times that ratio, so a 2400x1080 phone at density 2.75 renders about
1143x514 and the compositor scales it. Whether the AndroidWebClientApp
endpoint answers like WebClientApp: unknown until a phone runs it (the host
falls back to the stub settings when the fetch fails).

Shape: `librhyoblox.so` (host + engine, `SDL_main`), `libSDL3.so` (shared:
SDL's Java activity calls it by JNI name, which a static link drops) and
native-dawn's `libwebgpu_dawn.so`. native-dawn v0.1.6 publishes
`native-dawn-v0.1.6-android-arm64.tar.gz` (4,385,867 B, sha256 `71f67b5d...`,
`build.json` target `android-arm64`, the pinned Dawn commit); the library
needs only liblog/libandroid/libdl/libm/libc and has the Vulkan backend and
`WGPUSurfaceSourceAndroidNativeWindow`. There is no GLES context on Android:
an Android window takes one GPU producer and Dawn's Vulkan swapchain is it.
Android destroys the window's surface whenever the app leaves the screen;
`webgpu_surface_lost`/`webgpu_surface_replace` stop presenting and configure
a new surface from the engine's last `SurfaceConfigure` (the engine keeps
its handle to the first one).

Build: NDK clang `--target=aarch64-linux-android29`, engine objects `-fPIC`
(they go into a shared library). The engine archive is this fork's
(`build-engine.yml platforms=android-arm64`), so `WEBLOX_ASSET_REPO`
defaults to `PollutedHub/rhyoblox` for Android. This fork's
`version-aef21dbbee1e453e-RobloxWebClient` Release held only
`generated-c.tar.zst` (70,795,171 B, published by its own `generate-c` run on
2026-12-09) and no `simde-v0.8.2.tar.gz`, so the first android run
(48279873205) failed at "SIMDE download failed"; the workflow now falls back
to upstream's copy, which hashes to `SIMDE_SHA256`. OpenSSL 3.5.4 static for
android-arm64 (`tools/android/build-openssl.sh`) built in 84 s on a 4-core
container. Under the NDK toolchain CMake re-roots `find_path` into the
sysroot, so the downloaded Dawn headers were "not found" until the search
used `NO_CMAKE_FIND_ROOT_PATH`; nested dependency builds (zlib, nghttp3,
ngtcp2) need the toolchain file passed on or they build for the build machine.
The process starts in `/`; `WEBLOX_WORKDIR` moves it to the app's folder,
because `WC_ROOT` and `data/...` are relative. There is no CA bundle file:
`SSL_CERT_DIR` and curl's CA path are `/system/etc/security/cacerts`.
Not yet run on a phone.

### The launcher's loading screen inside the client window (2026-12-09)

Before the engine's first frame the window is black, and the page's own
loading screen (HTML in the browser) does not exist here; the engine then
draws its in-game "Joining server" card. With `WEBLOX_COVER=1` the client
shows the launcher's loading screen instead, in its own window: the launcher
renders frames (BGRA) into the shared section `Local\rhyoblox-cover-<pid>`
and `webgpu_cover_tick` (once per loop turn, ~30 a second) uploads the newest
one and presents it, configuring the surface itself until the engine does.
While the cover is up `webgpu_present` still submits the engine's command
buffer and counts the frame, but does not show it. The client drops the cover
when the page's loading screen would go (`in-game`) and the engine presents 8+
frames inside a second; at once on `join-failed`, `left` or `gpu-lost`; 45 s
after `in-game` or 180 s after start at most; or when the launcher clears the
section's `active` word. It then sets `done` so the launcher stops drawing.
Not yet confirmed by a run.

### Status: "joined" before "in-game" (2026-12-09)

`EXPERIENCE JOINED` used to set the status file's state to `in-game`, about
10 s before the page's own loading screen would go (`loading screen
removed`), and the world kept loading for seconds after that (frames of 2-7 s
in the tester's logs). A launcher covering the window until the game is
playable needs the difference: the state is now `joined` at the join and
`in-game` when the loading screen is removed. Rhyolite shows its loading
screen over the WebClient until `in-game` and frames are flowing again.

### Input pipe: relative mouse movement (2026-12-09)

`mouse rel <dx> <dy>` sends a motion event with `xrel/yrel` (the page's
`movementX/Y`) and moves the pipe's pointer by the same amount; `mouse warp
<fx> <fy>` moves the pipe's pointer without an event. Rhyolite's
`Camera.Rotate` uses them for right-drag camera turns in pieces from the
middle of the window. Not yet confirmed by a run.

### Gamepads use the standard layout; virtual gamepad on the input pipe (2026-12-09)

`fill_gamepad` copied SDL's button and axis order straight into the page's
Gamepad API struct, which the engine reads in the W3C "standard" layout. Only
A/B/X/Y lined up: SDL puts Back/Guide/Start at 4-6 where the standard layout
has LB/RB/LT, and SDL's triggers are axes 4-5 while the standard layout has them
as analog buttons 6-7. Both now go through `fill_std` with the standard order
(17 buttons, 4 axes, triggers as analog buttons).

The input pipe also drives a virtual standard gamepad: `pad button <0-16>
<0..1>`, `pad axis <0-3> <-1..1>`, `pad off`. It is announced to the engine
(`gamepadconnected`) on the first `pad` line, counted after the real pads by
`emscripten_get_num_gamepads`, and read by `emscripten_get_gamepad_status`.
Not yet confirmed by a run.

### Background input pipe (2026-12-09)

`WEBLOX_INPUT_PIPE=1` starts `rbx-input-pipe`, a named-pipe server on
`\\.\pipe\rhyoblox-input-<pid>` (Windows, inbound, local clients only;
only the owner may write). Each line (`key down|up <SDL scancode>`, `mouse
move <fx> <fy>`, `mouse down|up <button> <fx> <fy>`, `wheel <dy>`) becomes an
SDL event pushed onto the window's queue, so it takes the same path as the
real keyboard and mouse (`pump_sdl_events` -> `fill_keyboard`/`fill_mouse` ->
the engine's DOM callbacks). `dispatch` has no focus check, so a window behind
others, minimised or headless receives it. Rhyolite uses it for linked input
and its "Test input" button. Not yet confirmed by a run.

### Memory saver, [mem] breakdown, UTF-8 arguments (2026-12-09)

Runs through Rhyolite on `c90b060`/`588c8f9`: working set 1.48-1.54 GB in
every session, low graphics or not; commit 5.1-5.3 GB (the 4 GiB guest range
is committed up front, `allocate_memory`, so commit is not RAM). Early result
for the canBlock change: the old build hit the Event panic three times in 10
minutes of play (53 s, 2 s, 213 s); three canBlock=0 runs (270 s, 170 s+,
170 s+) had none - the 270 s one ended by a server kick for the same account
joining from another device.

- `[mem]` every 60 s: working set split into guest heap (resident pages of
  the guest range, sampled 1 in 16 with `QueryWorkingSetEx`), program code
  (the image, 1 in 4), per-thread function tables (table size x funcref size
  x instances) and the rest (GPU driver, Dawn, stacks, host).
- `WEBLOX_LOW_MEMORY=1|2` (`prepare.c`): engine settings merged into
  `applicationSettings` - texture quality override 0, skip 2 mips, terrain
  array slice 4, grass off, post FX off, quality level 1, CSG LOD distances 0;
  level 2 adds skip 8 mips, paused voxelizer (no voxel lighting), shadow
  intensity 0. Rendering choices only. `WEBLOX_FFLAGS={...}` adds or
  overrides entries. `host_info.c` also reports 4 cores (2 at level 2), so the
  engine starts 4 job-pool workers instead of one per logical CPU (16 on the
  tester's PC).
- Headless defaults to level 2 and a 640x360 canvas (render targets follow
  the canvas) unless the launcher sets `WEBLOX_LOW_MEMORY` / `WC_WINDOW_SIZE`.
- Windows: `main()` rebuilds argv as UTF-8 from `GetCommandLineW`; the CRT's
  ANSI argv turned the title "WebClient · Name" into "WebClient ? Name".

Whether these flags exist in the WebClient build is not yet measured; the
next `[mem]` lines will show the effect. Not yet confirmed by a run.

### Main thread ran with canBlock=1; Chrome runs it with canBlock=0 (2026-12-09)

Build `c90b060`, 2026-12-09 04:17: after 721 s in game the client died with
`FatalRuntimeError (RSL - panic: 4472ae0-Event,10)` then `abort()`. The
engine's own log line names the thread: `...,721.411804,f362c0,6` and
`0xf362c0` = 15950528 = the main thread's pthread (`[mailbox] main
id=15950528`). Nothing unusual precedes it (input, heartbeats, `Tick` lines).

WebClient.js initialises the main thread with
`function us(e){...var r=!je;try{Atomics.wait(m,0,0,0),r=!0}catch{}
sn(e,!fe,1,r,262144,!1),U.threadInitTLS()}`: `canBlock` is true only if a
synchronous `Atomics.wait` succeeds, and on a page's main thread it throws, so
Chrome always runs main with **canBlock=0**. `src/thread.c` passed **1**. With
canBlock=1 the engine blocks main with a raw `memory.atomic.wait`, and the
host can only keep the page alive there by running other callbacks *nested
inside that wait* (`atomics.c` `wait_for_value`, `service_callbacks`) - a
re-entry Chrome never performs. With canBlock=0 the engine takes the paths it
takes in Chrome: emscripten's busy-wait for pthread locks (guest code only,
no foreign callbacks) and `__asyncjs__rbxFutexWaitMainJspi` (a JSPI wait: the
host parks the fiber, as before). The 2026-12-06 entry already tied this panic
to re-entering the RSL task queue; nested callbacks are the remaining way to do
that, so this is the suspected cause. `WEBLOX_MAIN_CAN_BLOCK=1` restores the
old value; the log states `[thread] main canBlock=0 (as in Chrome)`.

Stutter, same run: no `[spike]` line (no single loop turn over 150 ms) yet
many `freezes>250ms`, so frames went missing across many short turns. Two
changes and one diagnostic:

- the main-thread nested waits above polled their word in 4 ms condition
  waits, and on Windows every timed wait rounds up to the process timer tick
  (15.6 ms by default; since Windows 10 2004 another program raising it no
  longer applies to this one). `main.c` now raises the tick to 1 ms with
  `timeBeginPeriod(1)` (winmm loaded at run time), as a browser does while
  animating; `WEBLOX_TIMER_1MS=0` opts out. Worker waits use the same 4 ms
  polls and benefit too.
- `[freeze] N ms without a frame at t=..s` is printed by default (at most one
  per 2 s) for a present gap over 250 ms: loop turns, the longest turn split
  into engine/host/present, how many turns were skipped because the previous
  one was parked, main-thread blocking waits (count, ms, nested callbacks),
  JSPI parks, and HTTP parks.

Not yet confirmed by a run.

### Error 260 / "actions do nothing": QUIC was only serviced between frames; now on its own thread (2026-12-08)

Build `6cb595b`, 2026-12-08 23:03, place 72858262610964, ended in the
"Disconnected - There was a problem receiving data (Error Code: 260)" dialog.
The new `[net]` lines settle the earlier question: the receive side never
stuck (`rx` == `to_game`, `buffered=0`, no WARNING). Instead the server
nearly stopped sending: stream bytes 18,088 KB at 30 s, 18,165 KB at 60 s
(77 KB in 30 s after ~18 MB in the first 30), datagrams in 76 -> 143 while
datagrams out went 32 -> 408. At 63 s the server sent two
`CLOSE_WEBTRANSPORT_SESSION` capsules and the engine logged "Client has been
disconnected with reason: Error while receiving data". The 30 s mark is where
`[health]` shows `fps=0.7 worst=5041ms`: multi-second frames.

Cause: `wt_pump` - every UDP read, ngtcp2 timer, ACK and retransmission - ran
only on the main thread between engine frames, 16 packets read and one packet
written per pump. A 2-5 s frame meant no reads, no ACKs and no
retransmissions for that long: the 64 KiB Windows UDP buffer overflows, the
server sees loss and no ACKs, its congestion control collapses, and the
session limps until the server gives up. Sessions without a long freeze
worked, hence "sometimes".

Fix (`src/webtransport.c`):

- `wt_service_conn` is the old per-connection pump body. Once a session's
  CONNECT is accepted (and it has an owner) it is marked `net_ready` and a
  dedicated SDL thread (`rbx-network-io`, high priority) services it: select
  on the sockets with a 1 ms timeout, then read up to 128 packets, run expired
  timers, and write every packet ngtcp2 has ready (up to 64, was 1), all
  under `g_wt_lock`. Main's `wt_pump` still drives the handshake and CONNECT,
  so setup is unchanged. `WEBLOX_WT_MAIN_THREAD=1` restores main-only.
- The network thread runs no engine code: `g_wt_net_thread` makes
  `wt_self_tcb()` return 0, so every signal and received byte is queued for
  the owner (the WasmRna worker, whose loop does not depend on main's frame
  rate) - the same queue main used.
- `SO_RCVBUF` 4 MiB on the UDP socket; `wt_flush_raw` writes up to 64
  packets per call (was 8).
- `wt_shutdown` stops the thread and resets connections under the lock.

Confirmed 2026-12-09 (build `c90b060`): `[wt] network thread running`, an 8+
minute session with server traffic steady the whole way (stream bytes rising
~120-230 KB every 10 s, datagrams in rising in step), `capsules=0`, no
disconnect - including through 1.4 s and 0.5 s frames that previously starved
the connection.

### Intermittent "actions do nothing" in game: [net] diagnostics; launcher options; status file (2026-12-08)

User report on `9773ef9` (place 72858262610964): sometimes, often after about
a minute, remote actions stop working (equip pets, open eggs) and a reset
plays the death sound but never respawns; other sessions work. Movement keeps
working. Movement rides datagrams, while replication of server results and
respawns rides reliable WebTransport streams, so the suspicion is a server
stream whose data stops reaching the engine (the receive-ring
`awaiting_release`/paused state machine, see the OPEN entry on stream 15).
Not yet confirmed: the logs had no per-stream data. The same run ended with
the known `FatalRuntimeError (RSL - panic: 4472ae0-Event,10)` on a worker
after 249 s (exit `0xC0000409` via `abort()`), which predates today's changes
(entries of 2026-12-05/06).

Diagnostics added:

- `[net]` every 10 s (after `[health]`): datagrams in/out, per connection the
  stream bytes received from QUIC vs handed to the engine (`to_game`), bytes
  buffered in the host, ring-full refusals, slot releases, drops, capsules.
  `[net] WARNING stream N (quic Q) stuck for T ms: B waiting, paused=..
  awaiting_release=.. accepted=.. fin=..` names a stalled stream and the
  flag holding it. Per-stream counters are plain fields read as gauges; the
  reporter does not walk the chunk list.
- `[spike] N ms: pumps/engine/host/present | gpu compile X ms (S shaders,
  P pipelines)` for any loop turn over 150 ms (at most 1/s).

CONNECT-stream capsules: `wt_h3_recv_data` handed HTTP/3 DATA on the CONNECT
stream (capsules, RFC 9297) to the receive ring as stream 0; the engine logged
"stream data arrived without an active read callback: streamId=0 len=20" and
dropped it (seen twice per session around 30 s). A browser consumes capsules
inside WebTransport; they are now logged as `[wt] capsule type=0x.. (CLOSE /
DRAIN / DATAGRAM / other)` and not delivered. The engine's behaviour is
unchanged (it was dropping them).

Launcher-facing options (each only sets the variable the host reads; defaults
unchanged): `--job-id` (`WC_JOB_ID`, posts `/v1/join-game-instance` with
`gameId`), `--window-size` (`WC_WINDOW_SIZE`), `--fps-cap` / `--background-fps`
(turn interval in `deferred.c`; 0 keeps the page's 1 ms pacing),
`--headless` (hidden window, no audio, below-normal priority, 10 fps unless
capped), `--mute`, `--title`, `--status-file` (JSON every 2 s: pid, state
starting/loading/in-game/left/join-failed/gpu-lost/exiting, fps, frame times,
memory, GPU objects, HTTP, traps, exit code/reason; written to `.tmp` and
renamed), `--exit-on-leave`. State comes from the aef asm hooks (9166367 loading
status incl. FAILURE -> join-failed with message and error, 9166949 joined,
9166183 loading screen removed, 9166117 left). The aef "exit request" hooks
(9165958 ... 9167235, never seen fire in a log) end the client like closing
the tab only with `--exit-on-leave` (opt-in; default unchanged). A lost GPU device (any reason but our
own shutdown) ends the loop with exit code 7. Windows exe icon: the Rhyolite
logo (`assets/rhyoblox.ico`, `src/rhyoblox.rc`, only when CMake finds an RC
compiler).

### WebGPU objects were never released: device lost after ~4 min; per-call linear lookup (2026-12-08)

Windows run on `cc73545`, 22:13:38-22:17:11 (~3.5 min), user report "when I
clicked out of it / moved it around it crashed". No `[crash]`, no `[trap]`:
line 51,310 of 55,665 is

```
[gpu] device lost reason=1: ID3D12Device::CreateDescriptorHeap failed with E_OUTOFMEMORY (0x8007000E)
```

after which nothing renders (it looks like a hang) until the window is closed
(`draws=3101715 presents=7262`).

Cause: `emwgpuDelete` - the only release import this engine has (its `WC.h`
imports no `wgpu*Release`; those dispatcher cases are dead) - removed the
table entry and never released the Dawn object, as its own comment said. Every
texture, view, bind group, command buffer and pass encoder the engine created
stayed alive until D3D12 ran out of descriptor heap memory. Focus changes and
window moves make the engine recreate render targets, which is why it hit
then. **Fix**: each table entry records the Dawn release for its type (picked
from the `emwgpuCreate*` wrapper export it was registered with, or set at the
buffer/texture/shader/surface/queue creation sites); `Delete` calls it, frees
a buffer's guest map copies and forgets a view's diagnostic texture binding.
Host-owned entries (`g_device`, `g_queue`) have no release.

Same table: `gpu_get` was a linear scan over up to 4,096 entries on every
WebGPU call (~3.1 M draws in that run, each with several lookups). It is now
an open-addressing hash (65,536 slots, max 32,768 live, backward-shift
delete).

Logging changes in the same commit (stutter and readability):

- ~240 lines/s of plumbing traces (`[futex] wait`, `[fib] park/resume`,
  `[wait ]`, `[notify]`, `[wt] control stream`, `[wt] datagram`, `[http] GET`,
  successful `[http] ->`, `[http] disk hit`, `[vfs] register`, `[fetch]`,
  `[def] root done`) went to an unbuffered log from the main thread; 50k of
  55k lines in that run. They now need `WEBLOX_TRACE=1`.
- `[health]` every 10 s: fps, average/worst frame gap, hitches > 50 ms,
  freezes > 250 ms, live/freed/unfreed GPU objects, working set, private
  commit, system commit left (warning under 1 GB), HTTP ok/fail/retry/active,
  trap count, live threads.
- `[stall] main loop was blocked for N ms` when one iteration starts > 1 s
  after the last (Windows modal move/resize loop, sleep).
- `[window] focus lost/gained, minimized, restored, moved, ...`.
- Workers: `[thread] #N <role> started: os_tid=... pthread=... start=...`;
  roles from the start index measured on this engine (531 job-pool, 138141
  network-rna, 153932 http-fetch, 153721 engine-service, else worker), and the
  OS thread is named `rbx-<role>-<N>`, which the crash report now prints.
- Launcher: after every run it zips `last-run.log`, this run's `crash-*`
  files and a `summary.txt` (build, exit code, Windows, RAM, GPU) into
  `%USERPROFILE%\rhyoblox\report.zip` and selects it in Explorer
  (`-NoReport` skips it).

### Workers allocated guest memory on main's instance; unguarded pumps longjmped to dead frames (2026-12-08)

Two Windows runs on build `739fe7b` (the zlib fix; downloads now 0 failures):

- **Run A, 21:47:18:** native crash report, `code=0xC0000028`
  (`STATUS_BAD_STACK`) on a worker thread: `RtlUnwindEx` called from the
  CRT `longjmp` (`VCRUNTIME140.dll+0x11d89`), under host frames, under engine
  frames, under `BaseThreadInitThunk` - i.e. a wasm trap on a worker's native
  stack whose `g_wasm_rt_jmp_buf` named a frame that had already returned.
- **Run B, 21:47:45-21:49:17:** `[trap] code=9 Unaligned atomic memory
  access` / `[def] main_loop_iteration trapped`, after which no engine turn
  ran and the window looked frozen until closed. This is the trap
  `docs/ENGINE.md` (2026-12-02) traced to "host pointers copied into a wasm32
  slot": guest memory was being corrupted by host code.

Found by reading, not yet confirmed by a run:

1. **Guest calls on the wrong instance.** Each thread has its own
   `w2c_WebClient` (own `__stack_pointer`, TLS base, allocator thread state).
   `http_finish_jobs()` runs on the thread that filed the fetch - for assets,
   the engine's HTTP worker - yet called `w2c_WebClient_malloc(weblox_instance,
   ...)`, i.e. main's instance (its `inst` parameter was unused; clang warned).
   Every completed fetch therefore ran guest `malloc` on **main's guest stack
   from the worker** while main was using it. Same in
   `weblox_fetch_cache_get()` (every disk-cache hit), `gpu_*mapped_range`,
   `gl_guest_alloc/free`, `opfs` helpers and the
   `_emscripten_run_js_on_main_thread_done` notification in `asm_const.c`.
   New `weblox_current_instance()` (`host.h`; the fiber TLS instance with SDL3,
   `weblox_instance` without) is used at all of them; `webgpu.c` uses it for
   every guest call. On main it is the same instance as before.
2. **Trap buffer left installed.** `websocket.c` `invoke()` did
   `wasm_rt_impl_try()` and returned without restoring the caller's buffer, so
   the next trap on main longjmped into its dead frame. It now
   captures/restores like every other guard.
3. **Unguarded host pumps.** `main.c` called `weblox_window_pump` (input
   callbacks), `webgpu_pump`, `weblox_audio_service`, `weblox_http_pump` and
   `wt_pump` with no trap handler of their own. Each now runs under
   `guarded_pump()`: a trap is logged as `[main] <pump> pump trapped: ...
   (continuing)` and the loop goes on, as a page's event loop does after an
   exception in one task. Worker start-up (`emscripten_thread_init`/
   `tls_init` in `thread.c`) also has a try now.
4. **Detector.** `weblox_wasm_trap_notify` (Windows x64) checks that the
   buffer about to be longjmped to belongs to a live frame
   (`_JUMP_BUFFER.Rsp` between the current frame and the TEB stack base) and
   prints `[trap] WARNING: no live trap handler on this thread ...` if not, so
   any remaining path is named in the log before the crash.

The worker-side path of run A is not identified (no symbols for
`rhyoblox.exe+0x14f556e3`); fix 1 removes the corruption that most plausibly
produced both traps. **Status: open until a run on the new build.**

Launcher (`scripts/rhyoblox.ps1`): downloads with `curl.exe` (PowerShell
5.1's `Invoke-WebRequest` progress bar makes a 150 MB download take minutes;
`$ProgressPreference` is now off for the fallback), unpacks into `app-new`
(downloaded as `.zip.part`, renamed to `.zip` before unpacking: `Expand-Archive` rejects any other extension, measured 2026-12-08 on the first run of this launcher) and swaps only a complete bundle (previous build kept in `app-prev`,
`-Rollback` runs it), restores the old build if a swap fails half way, copies
the bundled `rhyoblox.ps1`/`.bat` over the installed ones so the launcher
updates itself, and keeps the newest 10 run logs in `logs\` (`last-run.log`
is the newest).

### Windows curl was built without zlib: every gzip CDN response failed with curl error 61 (2026-12-08)

Windows x64 bundle built from `d3aae0f` (first build with the curl-error
logging below), user run of 2026-12-08 21:30-21:35, ~285 s in game. No
`[crash]`, no `[trap]`; the engine kept ticking (`Tick 65040 took 13 ms`) and
resizing until the user closed the window. What the user saw as a freeze was
missing content: of 2,588 `emscripten_fetch` completions, **2,099 failed with
`curl error 61: Unrecognized or bad HTTP Content or Transfer-Encoding`, all on
`contentdelivery.roblox.com`** (plus 4 timeouts). The engine reports each as
`HttpError: Unknown` and drops the mesh, image or sound.

Cause: the `release-windows` configure prints `Could NOT find ZLIB`, so the
pinned curl 8.14.1 had no gzip decoder, while the CDN sends asset bodies with
`Content-Encoding: gzip`. Linux uses the system libcurl, which has zlib, so the
smoke legs never showed it. The earlier "102 of 421 failed" run was the same
bug, before the error text was logged.

**Fix**: `cmake/Dependencies.cmake` builds pinned zlib 1.3.1 (`ZLIB_SHA256` in
`deps/pins.env`) as a static archive (`zlibstatic` target only: the DLL target
needs an RC compiler) whenever it builds the pinned curl, passes it to curl's
`find_package(ZLIB)` through `ZLIB_INCLUDE_DIR`/`ZLIB_LIBRARY`, sets
`CURL_ZLIB=ON`, and fails the configure if zlib does not build.
`weblox_build_static_lib` takes an optional target name for this. At startup
the host now prints `[http] libcurl <ver> ssl=... gzip=yes|NO brotli=.. zstd=..`
and a warning when gzip is missing. Checked locally on Linux: the static
`libz.a` is found by FindZLIB (version 1.3.1) and links without `libz.so`.
Not yet confirmed on a Windows build at time of writing.

### Random crash on load / in game: native crash with no output; four host bugs fixed, reporter added (2026-12-08)

Windows x64 O3 bundle, `version-aef21dbbee1e453e`, place 72858262610964, user
log of 2026-12-08 20:41 (4,686 lines, console copy, head cut off). The run
joined, the player moved, then the log just stops mid-stream (`[wt] datagram
in 34 B`): no `[trap]`, no `[ws] recv error`, no abort text. A wasm trap
always prints `[trap]` (`weblox_wasm_trap_notify`), so this was a crash in
host-side native code, which until now printed nothing. Not reproduced here
(no Windows machine, Wine unusable in the build sandbox); the fixes below are
from reading the code against that log. **Status: open until a crash report
from the new reporter comes back.**

What the log does show, just before the end:

- SignalR (`realtime-signalr.roblox.com/userhub`) got
  `{"type":7,"error":"Connection closed with an error.","allowReconnect":true}`,
  then the server's close frame (`invoke cb=153966` is onclose).
- 102 of 421 `emscripten_fetch` completions were `-> 0 0 bytes` in
  ~150-800 ms, in bursts, mostly `contentdelivery.roblox.com`; the engine
  logs each as `HttpError: Unknown` and drops the mesh/sound.
- 20 worker threads, each with a fiber root.

Changes:

1. **`src/crash_report.c` (new).** A vectored handler (installed after
   `wasm_rt_init`, so it runs before WABT's) reports access violations outside
   the 8 GiB guest window, illegal instructions, heap corruption and friends:
   code, faulting address, `module+offset` (symbol names if a `.pdb` is
   beside the exe), a 32-frame unwind, and `crash-<time>.dmp` + `.txt` next to
   `WEBLOX_LOG_FILE` (else `%USERPROFILE%\rhyoblox`). It only reports; the
   exception continues exactly as before. Guest OOB faults are skipped.
   `WEBLOX_NO_CRASH_REPORT=1` disables it. It is first-chance, so a library
   that catches its own access violation can produce a false report; the
   report says `first-chance` vs `unhandled`.
2. **`websocket.c`: callback re-entrancy.** onmessage/onclose/onerror can
   delete the socket and open a new one (SignalR reconnects), and the new
   socket takes the first free slot - the one being torn down. The pump then
   ran `cleanup(w)` on the *new* socket and kept calling `curl_ws_recv` on a
   freed handle after onmessage deleted the socket. Slots now carry a
   generation; nothing touches a slot after a callback unless it is still the
   same socket. `cleanup()` also frees a `WC_WS_FAKE` slot now.
3. **`curl_multi_info_read` message used after free** (`http.c` I/O thread
   and `websocket.c`). `msg` lives inside the easy handle; `http.c` read
   `msg->data.result` *after* `curl_easy_cleanup`, on every finished request.
   Both now copy `easy_handle`/`result` first.
4. **HTTP retries.** GET/HEAD that fail with a connection-level curl error
   (`COULDNT_CONNECT`, `SEND/RECV_ERROR`, `GOT_NOTHING`, `PARTIAL_FILE`,
   `SSL_CONNECT_ERROR`, `HTTP2`, `HTTP2_STREAM`) are retried up to 2 times on a
   fresh connection, as a browser does. Failed fetches now log the curl error
   and the URL (`[http] -> 0 ... (curl error N: ...)`), so the cause of the
   102 failures will be visible next run. `canceled` is now read/written under
   the job lock.
5. **Windows fiber stacks were fully committed.** minicoro picks its asm
   switcher on clang/x64 Windows with `calloc` stacks; Windows `calloc`
   commits every byte, so each guest fiber charged 128 MiB and each thread's
   root 64 MiB to the commit limit (20 roots = 1.25 GiB), on top of the 4 GiB
   guest memory `allocate_memory()` commits up front. When commit runs out
   (other apps open, small page file) any `malloc` can fail and the process
   dies without a trap - consistent with "sometimes crashes while loading".
   `fibers.c` now uses minicoro's Windows-fiber backend with a patched
   `CreateFiberEx(commit=256 KiB, reserve=64/128 MiB)`
   (`deps/minicoro/minicoro.h`, `MCO_FIBER_COMMIT_SIZE`). Build with
   `-DWEBLOX_FIBERS_ASM` to go back. Untested on Windows: if anything around
   fibers regresses, that define is the first A/B.
6. **Launcher.** `scripts/rhyoblox.ps1` now sets `WEBLOX_LOG_FILE` to
   `%USERPROFILE%\rhyoblox\last-run.log` unless already set, and after a
   non-zero exit prints the NTSTATUS in hex with a meaning (`0xC0000005`,
   `0xC0000374`, `0xC0000409`, `0xC000012D`, ...), the last 40 log lines and
   any new `crash-*` files. Heap-corruption and fail-fast exits bypass every
   in-process handler, so the exit code is the only record of those.

Not changed, worth knowing: `allocate_memory()` on Windows reserves only
4 GiB (not 8 GiB) and commits all of it. If the engine archive was built with
guard-page bounds checks, a guest access at `addr + offset >= 4 GiB` lands on
whatever is mapped after the reservation instead of trapping.

### Diagnostic logging: default traces overran the console; gated them and added WEBLOX_LOG_FILE (2026-12-08)

Three traces fired on the hot path and made every capture unusable — within
~57 s they overran the console scrollback, so the join handshake (where the
stream-15 break happens) always scrolled off before a user could copy it, and a
piped capture (`… | Tee-Object`) lost the tail on a force-kill because the exe's
stdout block-buffers at 4 KB when it is a pipe:

- `asm_const.c` `[asm] sync/async key=…` — every asm-const call (audio key
  9185137 alone runs thousands/sec once joined). Now behind `WC_ASM_LOG`.
- `embind.c` `[embind] call … -> ok` — every embind call. Success now behind
  `WEBLOX_EMBIND_VERBOSE`; an unsupported-signature line still always prints.
- `webtransport.c` `[wt] read N B …` — every QUIC datagram. Now behind
  `WC_WT_STREAM_LOG`; the read-error line still always prints.

`main.c` now honors `WEBLOX_LOG_FILE`: it `freopen`s stderr to that path and
sets it unbuffered, so the host writes its own log — immune to console
scrollback limits, pipe buffering and a force-kill of a hung process. With the
three traces gated off by default, that file now spans a whole run and shows the
join sequence. `scripts/diag.ps1` sets `WEBLOX_LOG_FILE` and launches through
the self-updating launcher.

### OPEN: place 72858262610964 stalls on "Joining server" — stream 15 gets no active read callback (2026-12-08)

Windows x64 O3 bundle, `version-aef21dbbee1e453e`, clean machine (`whysosadspc`).
The window opens (title now "rhyoblox"), WebTransport connects (`[wt] read … hs=1`,
datagrams in), no Error 256 and no kick. It freezes on "Joining server". The
host log repeats, roughly every QUIC read:

```
[wt] read 44 B rv=0 hs=1 closing=0 draining=0
[embind] call rbx_wasm_rna_on_receive_ring_slot(5) -> ok
[log] Warning [DFLog::RbxTransportRnaExpConnection] WASM receive ring stream
      data arrived without an active read callback: streamId=15 len=11
```

streamId=15 is a synthetic guest id (WebClient.js numbers incoming WT streams
3,7,11,15,…), i.e. the 4th accepted WT stream, delivered through
`wt_stream_route` → `wt_deliver` → `stream_try_put`, which honors
`in_paused`/`in_outstanding`. So the engine resumed the stream, the host
delivered, then the engine stopped reading while the host kept delivering — a
receive-ring read-callback lifecycle mismatch, not a pause-gate miss.

Not a regression from the 2026-12-08 rename/CI work (that touched only the asset
URL, the release workflow and the window title, never `webtransport.c`). The
same host has joined places 1818, 189707 and Crossroads. Status: **open**, needs
a live capture with `WC_WT_STREAM_LOG=1 WC_STALL_LOG=1` from launch and an A/B
against a known-good place to tell place-specific from general. Do not blind-edit
the `stream_try_put`/`receive_ring_consumed`/`resume_stream_read` state machine
without that capture — it currently joins other places.

### Windows bundle must ship the OpenSSL runtime DLLs or it dies at load (2026-12-08)

The host links against the slproweb OpenSSL **import** libraries
(`<root>/lib/VC/x64/MD/libssl.lib`, `libcrypto.lib`), so `rhyoblox.exe`
dynamically depends on `libssl-3-x64.dll` and `libcrypto-3-x64.dll` at runtime.
Those DLLs live in OpenSSL's `bin`, not in `stage/bin`, so they were not
packaged. On the CI runner they are on `PATH`, so `ctest`/`--self-test` passed;
on a clean machine the loader fails before `main` with exit code
`-1073741515` = `0xC0000135` (`STATUS_DLL_NOT_FOUND`) and a System Error dialog
naming each missing DLL — no stdout/stderr, instant return to the prompt.
Reported on `whysosadspc` (Windows) 2026-12-08 with the pinned
`version-aef21dbbee1e453e` O3 bundle.

**Fix**: `release-windows.yml` Package step now copies `libssl-3-x64.dll` and
`libcrypto-3-x64.dll` from `$OPENSSL_ROOT_DIR/bin` (set by `verify-toolchain`)
into the bundle and fails the build if either is absent.

This gap also affects `build-host.yml`'s Windows runnable bundle, whose
`--self-test` only runs on the runner (OpenSSL on `PATH`). A proper CI guard
would run the packaged exe with a stripped `PATH` so a missing bundled DLL
fails in CI rather than on a user. Alternatively, statically link OpenSSL
(`MT` libs) so there is no runtime DLL dependency at all.

### Windows host must build with the `clang` GNU driver (`CC=clang`), never `clang-cl` (2026-12-08)

The host forces the engine archive in with `-Wl,/WHOLEARCHIVE:` and sets the
stack with `-Wl,/STACK:` at `CMakeLists.txt:538,541`. Only a GNU-style driver
(`clang`) splits the `-Wl,` prefix and forwards the MSVC flag to the linker.
Under `clang-cl`, CMake treats the toolchain as MSVC and drives the link step
by calling `lld-link` directly via `cmake -E vs_link_exe`, so the `-Wl,` flags
reach lld-link verbatim and are dropped:

```
lld-link: warning: ignoring unknown argument '-Wl,/STACK:8388608'
lld-link: warning: ignoring unknown argument '-Wl,/WHOLEARCHIVE:…/webloxengine.lib'
```

With `/WHOLEARCHIVE` gone the engine archive is not force-included and the link
fails on every engine symbol — `wasm_rt_init`, `wasm_rt_strerror`,
`wasm2c_WebClient_instantiate`, `w2c_WebClient_*` — hitting lld's error limit.
This is the same whether `CMAKE_LINKER=lld-link` is set or not; the trigger is
the `clang-cl` frontend, not the linker override.

**Fix**: use the `verify-toolchain` composite action (as `build-host.yml`
does), which exports `CC=clang`, and pass no compiler flags to CMake. The
proven Windows path is the `clang` GNU driver targeting the MSVC ABI, not
`clang-cl`. Do not set `CMAKE_C_COMPILER=clang-cl`, do not set `CMAKE_LINKER`,
and do not rewrite the `-Wl,/WHOLEARCHIVE:` flag to a bare `/WHOLEARCHIVE:` —
the comment at `CMakeLists.txt:539` records why the prefix is required.

The `ilammy/msvc-dev-cmd` MSVC dev shell is unnecessary and counterproductive
here: it biases CMake toward the MSVC toolchain. `verify-toolchain` alone is
enough — it also installs the full OpenSSL dev package and sets
`OPENSSL_ROOT_DIR` so ngtcp2's QUIC crypto backend links.

### Engine assets live upstream only; the fork must not point `WEBLOX_RELEASE_BASE` at itself (2026-12-08)

Measured 2026-12-08 with ranged `GET` on
`…/releases/download/version-aef21dbbee1e453e-RobloxWebClient/engine-windows-x64-static-o3.tar.zst`:

| Repo | Status |
| --- | --- |
| `kingdudely/Weblox` | `206` (asset present) |
| `PollutedHub/rhyoblox` | `404` (asset absent) |

The rename changed `WEBLOX_RELEASE_BASE` to the fork, so `weblox_fetch_asset`
failed at configure time with `file DOWNLOAD cannot compute hash on failed
download / status: [22;"HTTP response code said error"]` from
`cmake/FetchAsset.cmake:70`, called at `CMakeLists.txt:283`.

Per-client-version engine assets (generated C, static engine archives) are
published by upstream and are **not** re-hosted by this fork; only the built
`rhyoblox` host binary is released here. `WEBLOX_RELEASE_BASE` is now derived
from a new `WEBLOX_ASSET_REPO` cache variable defaulting to
`kingdudely/Weblox`; set it only if you mirror the engine assets yourself.
Renaming the fork must not rewrite engine-asset URLs.

### Windows CI picked MinGW GCC over clang-cl, silently killing the ngtcp2 TLS backend (2026-12-08)

On `windows-2022`, `C:\mingw64\bin` precedes the LLVM directories in the runner
`PATH`, so a bare `cmake -G Ninja` resolved `cc` to `C:/mingw64/bin/cc.exe` and
reported `The C compiler identification is GNU 14.2.0`. OpenSSL then failed to
build, ngtcp2 came out with no TLS backend (`ngtcp2 TLS backend unavailable;
connect() reports an error`), and the `WEBLOX_REQUIRE_WEBTRANSPORT=ON` guard at
`cmake/Dependencies.cmake:470` correctly aborted the configure.

**Fix**: `release-windows.yml` runs `ilammy/msvc-dev-cmd@v1` (arch x64) for the
MSVC headers/lib paths, then passes `-DCMAKE_C_COMPILER=clang-cl
-DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_LINKER=lld-link` explicitly. With that,
clang 20.1.8 / LLD 20.1.8 is used and ngtcp2 builds its ossl crypto backend
(`ngtcp2-build/crypto/ossl/ngtcp2_crypto_ossl.lib`). The guard firing is the
intended behavior — it caught a real transport regression, not a false positive.

Runner-provided versions measured 2026-12-08: Ninja 1.13.2 (pre-installed, no
setup action needed), clang-cl 20.1.8, CMake 3.31.6, MSVC 14.44.35207.

### GitHub Actions parses heredoc bodies inside `run:` as YAML (2026-12-08)

`release-windows.yml` failed before any job started — the jobs API returned
`{"total_count":0,"jobs":[]}` and the logs endpoint 404'd, with no step-level
error anywhere. Cause: content inside a `run: |` block still has to parse as a
YAML scalar, so heredoc lines beginning at column 0 are read as YAML. An em
dash plus `===` underline tripped `could not find expected ':'`, and a release
body with `**Download**` tripped `expected alphabetic or numeric character, but
found '*'` (read as an alias).

**Fix**: no column-0 heredocs in `run:`. The bundle quick-start text lives in
the committed `README.txt` and is `cp`'d during packaging; release notes are
built with indented `echo` lines into a tempfile passed via
`gh release create --notes-file`. An empty `jobs` array plus a 404 on logs means
workflow-level parse failure — validate locally with
`python3 -c "import yaml;yaml.safe_load(open(PATH).read())"` rather than
hunting for a failing step.

### Error Code 256 root cause: missing WebTransport in published bundle; fixed by live-settings auto-fetch (2026-12-08)

The prebuilt Windows O3 bundle published before 2026-12-07 shipped without
WebTransport (ngtcp2/nghttp3/OpenSSL not linked). When the engine uses the
minimal settings stub (`WEBLOX_SETTINGS_MIN`), no QUIC/WebTransport FFlags are
set, the engine logs `[wt] QUIC backend not implemented` and
`loading FAILURE … no available transport CreatePlayer`, and the Roblox server
kicks with Error Code 256 on every join. The engine pin (`aef21dbb`, 0.749) is
correct and unchanged — this is NOT a version mismatch.

**Fix**: `prepare.c`:`settings_json()` now auto-fetches the full live blob
from `clientsettingscdn.roblox.com/v2/settings/application/WebClientApp`
(~1.45 MB, 2026-12-07) when `WC_SETTINGS` is unset. The live blob carries all
transport FFlags (WebTransport, QUIC, datagram), giving the engine its full
connection surface. `WC_SETTINGS_NO_FETCH=1` disables the fetch and falls back
to the minimal stub. The workflow fix (`WEBLOX_REQUIRE_WEBTRANSPORT=ON`) ensures
the transport backend is linked so the fetched flags actually take effect.

The WebClientApp version endpoint (`clientsettings.roblox.com/v2/client-version/WebClientApp`)
returns `{"version":"0.749.0.7491426","clientVersionUpload":"version-aef21dbbee1e453e"}` —
the pinned engine is current as of 2026-12-08. `version-70bb79661b974de9` / 0.750 is the
WindowsPlayer (desktop app) version, unrelated to WebClientApp.

### Fork renamed weblox → rhyoblox, published to PollutedHub/rhyoblox (2026-12-08)

All user-visible strings, binary names, artifact names, pkg-config name, install
paths, and GitHub release URL updated to `rhyoblox`/`PollutedHub/rhyoblox`.
Internal CMake target names (`webloxhost`, `weblox_ngtcp2`, etc.) and engine
archive filenames (`libwebloxengine.a`, `webloxhost.lib`) are unchanged — they
are determined by the upstream engine build and the host library ABI.
Build workflow produces `rhyoblox-<platform>.tar.zst` runnable bundles.


findings recorded before 2026-12-03 name `version-1ef59424f70d4932` where they
used it. Newest entries are first: any entry that says the window or frame is
still black predates the 2026-12-05 visible-frame entry and was true for the
build it names. Likewise, entries that say the host has no WebGPU draw, or
that `prepare.c` keeps `FFlagWasmPreferWebGPU=False` because none is measured,
predate that entry. Since 2026-12-06 the default follows the compiled backend:
WebGPU when Dawn is linked, GL otherwise; WebGPU is the path that renders the
joined game.

### Present drops are zero; `immediate` mode fixes perceived input/camera lag (2026-12-07)

With the Clang-built Windows O3 host, full live settings and WebTransport, a
25 s place-1818 run with `WC_PRESENT_DROP_LOG=1` printed
`present drops total: status=0 handle=0 encoder=0 presents=442`: every
`webgpu_present()` call succeeded. The engine simply calls present less often
when the window is unfocused (a separate focused run made 874 presents in 20 s).
On the user's focused window, `WEBLOX_PRESENT_MODE=immediate` removed almost all
perceived input delay and camera judder versus the default `mailbox`; the
remaining spikes are engine turns of 600ΓÇô1000 ms doing asset decode/shader
compilation, not the present path. Recommended launcher sets `immediate`.

### Audio is now ported via SDL3 (2026-12-07)

`src/web_audio.c` implements an SDL3 playback backend for the 0.749 wasm2c
engine. The browser's ScriptProcessor calls `FMOD_JS_MixFunction(frames)` and
the mix routine invokes asm-const 9185137 to copy interleaved Float32 PCM into
Web Audio; here we emulate that handoff with a ring buffer. The host loop calls
the mix export and SDL's audio callback drains the ring. Silence is written on
underrun so a late engine turn never produces a device error. Device: 48 kHz
stereo Float32. See `src/web_audio.h` for the API.

### Audio latency reduced and ring buffer made lock-free (2026-12-07)

The ring buffer was 48000 frames (1 s), causing ~1 s of playback latency because
the host mixed faster than the device drained. Reduced to 4096 frames (~85 ms)
and added a 2-quanta mix threshold so the ring stays at 21-43 ms. The mutex
protecting the ring was replaced with a lock-free SPSC queue using C11 atomics
(acquire/release ordering), removing lock contention from the SDL audio callback
path. This matches Chrome's AudioWorklet data-transfer model for the SPSC
portion. The engine's ScriptProcessor quantum (1024 samples = 21.3 ms) plus the
SDL device buffer (~10 ms) sets the floor; 0 ms is physically impossible for
PCM audio.

### Hot-path env var and fprintf caching (2026-12-07)

`getenv()` was called every frame in `webgpu_present` (WC_STALL_LOG,
WC_PRESENT_DROP_LOG, WEBLOX_PRESENT_CLEAR), `weblox_window_present`
(SDL_GetCurrentVideoDriver), and the deferred pump. These are now cached as
static variables initialized on first use. Unconditionally-logged `[def]`
fprintf calls (async_call, service, root) are now gated behind WC_DEF_LOG.
Measured: no functional change; reduces per-frame overhead.

### The published Windows O3 bundle silently shipped without WebTransport (2026-12-07)

`weblox-windows-x64.tar.zst` (SHA-256 `44a5557501df36efdc2a3208e88dΓÇª`, commit
`7a486c2f17ea`) authenticates and reaches `joinGameSucceeded` for place 1818,
then logs `[wt] QUIC backend (ngtcp2 + nghttp3 + TLS required) not implemented`
and `loading FAILURE ... no available transport CreatePlayer`. `WC_RAKNET=1`
does not help: 0.749's connection transport is RbxTransport; that flag only
disables it in settings. Cause: `cmake/Dependencies.cmake` treats the ngtcp2
TLS backend as optional, so a configure that cannot find OpenSSL publishes a
client with no transport. `WEBLOX_REQUIRE_WEBTRANSPORT=ON` is now passed by
`build-host.yml` so such a configure fails instead of publishing.

A local Windows build with Clang 20.1.8, OpenSSL 3.5.10 headers/libs, and the
same O3 engine archive reported `ngtcp2 TLS backend: ΓÇª/ngtcp2_crypto_ossl.lib`,
`selectedTransport=RbxTransport`, `Connection accepted`, `Replicator created`,
`Assigned peer id = 741` and live `[wt]` datagrams in/out. With the minimal
settings blob it still had no transport: the full live `WebClientApp` blob
(`https://clientsettingscdn.roblox.com/v2/settings/application/WebClientApp`,
1,450,961 B via `WC_SETTINGS`) is required. That run made 806 presents in 25 s,
0 `Error parsing datagram` lines and no `loading FAILURE`.

### The bundled VC++ 14.29 runtime crashed MSVCP140.dll on Windows 11 (2026-12-07)

The published bundle carried `msvcp140.dll` et al. at `14.29.30157.0`, while
the machine's System32 copies were `14.52.37029.0`. A bounded run crashed with
`0xc0000005` in the *bundled* `MSVCP140.dll` (fault offset `0x12f70`) right
after WebGPU init. Moving the four bundled DLLs aside so the system runtime
loaded produced exit 0 and 224 presents in 20 s. `build-host.yml` now selects
the newest VC redist directory (`sort -V | tail -1`) instead of the first one
`find` returns. The `d3dcompiler_47.dll` / `vulkan-1.dll` "Windows Error: 87"
lines from Dawn are harmless on this box: D3D12 still created a device on the
RTX 3060.

### wasm2rs cannot transpile the Roblox WebClient (2026-12-07)

wasm2rs 0.7.0 (installed from crates.io, Rust 1.98) fails on `I32x4MinS`
(`unsupported: operator I32x4MinS` in function 9250). Inspection of the
wasm2rs source (`classify.rs`) shows it supports `I32x4Add`, `I32x4Sub`,
`I32x4Mul`, comparisons and shifts, but has **no** `I32x4MinS`, `I32x4MinU`,
`I32x4MaxS`, or `I32x4MaxU` (or their relaxed variants). The Roblox WebClient
Wasm (100 MB) uses these instructions. Also, wasm2rs is a 0.x crate with a
single maintainer. Conclusion: wasm2rs is not a drop-in replacement for wasm2c
for this module. The engine stays on wasm2c; only the host is a Rust-port
candidate.

### slproweb no longer serves the pinned OpenSSL 3.5.4 installer (2026-12-07)

The Chocolatey `openssl` 3.5.4 nupkg points at
`https://slproweb.com/download/Win64OpenSSL-3_5_4.exe`, which now returns 404.
The live hash JSON lists 3.5.10; that URL served 297,722,332 B with SHA-256
`82b2733923963de7082a91d81500f9554b9eb892d80a31a2d7e5cb82ba5dbbdc`, which
does **not** match the JSON's `c4bcaa789dΓÇª` for 3.5.10. The installer itself
reports OpenSSL 3.5.10 and works. Its libs live under
`lib/VC/x64/MD`; a Clang + Ninja `FindOpenSSL` did not search that path, so a
local build needs flat copies in `<prefix>/lib` (or an explicit cache entry).

### Natural Disaster Survival (place 189707) joins and renders on the same path (2026-12-06)

A 60 s run of place 189707 with `WC_STALL_LOG=1` (O3 host, WebGPU, warm content
cache) logged `EXPERIENCE JOINED`, `Assigned peer id = 861`, 0 datagram parse
errors, 1 `PeerMonotonicClock::now called before initialized` (at 4.08 s during
join), 3 gaps (all before 6 s, worst 1,139 ms, all with max turn under 449 ms),
0 surface-acquire and 0 presentBrowserFrame stalls, 2,057 presents, 222 shaders,
68 pipelines, 0 traps and 0 uncaptured WebGPU errors. A 20 s run had 7 gaps
(all before ~11 s) and 411 presents. The pattern matches Crossroads (place
1818): gaps are load-time asset streaming, not gameplay, and the datagram
prefix fix, peer clock and rendering path behave identically. A window capture
was saved to `/tmp/nds-window.xwd`.

### The datagram logger was behind the TLS guard, so Ubuntu and Windows did not compile (2026-12-06)

`wt_dgram_log` was defined inside `#if defined(WEBLOX_HAVE_NGTCP2_TLS)` but
called from `wt_send_datagram_impl` outside that guard. Local Linux builds
have TLS; the host-smoke Ubuntu leg (where ngtcp2 configure failed) and the
Windows leg (whose compile command has no `WEBLOX_HAVE_NGTCP2`) both failed at
`src/webtransport.c:2229` with `call to undeclared function 'wt_dgram_log'`.
The helper is now unconditional. `weblox --self-test` also runs the prefix
framing check and prints `SELFTEST datagram_prefix=ok`, so a regression is
caught without a live join. That exposed a second CI-only failure: all three
legs then reached `main.c`, which included `<SDL3/SDL.h>` for `SDL_Delay(1)`
although only `webloxhost` carries the SDL include path. Local builds masked
it with system headers. `main.c` now calls `weblox_window_sleep_ms(1)` and
includes no SDL header. Host-smoke run `47688868186` on `ac16da7` passed
linux-x64, windows-x64 and macos-arm64.

### The macOS O3 archive was republished; the old pin was stale (2026-12-06)

The macOS host-smoke leg failed downloading
`engine-macos-arm64-static-o3.tar.zst`: expected `95621875…`, actual
`17f35f31…`. The downloaded 93,171,132 B file is valid zstd and contains
`include/WC.h` with the pinned `WC_H_SHA256` (`5f58ea91…`) and
`lib/libwebloxengine.a`. `deps/pins.env` now pins `17f35f31…`; the old
“120,740,121 B / 95621875…” sentence in `docs/ENGINE.md` was stale.

### O2 is not published; asking for it selects O0 (2026-12-06)

`deps/pins.env` has O0 and O3 engine pins, no O1/O2. Configuring
`-DWEBLOX_ENGINE_OPT=O2` therefore falls back O2 -> O1 -> O0 with a warning;
the resulting 1.1 GiB archive is O0, not O2. Its self-test passes, but a 30 s
live run made **3 presents** (O3 makes about 1,165 in the same window), so it
is not a useful performance build. The host itself at `-O2` against the O3
engine (`build-host-o2`) passed self-test and, on a warm content cache, made
905 presents and 4 gaps in 30 s, versus 1,165 presents and 7 gaps for the O3
host in the same setup. Those are one run each, not a benchmark. A real engine
O2 build needs source mode or a published O2 archive; it was not run here.

### The remaining spikes are engine worker asset streaming (2026-12-06)

A focused 50 s run with 11 gaps sampled `/proc/<pid>/task/*/stat` every 20 ms.
During a 1,407 ms gap the busiest `weblox-worker` used 1.21 s of CPU (1.73 s
across all threads); during a 1,560 ms gap it used 1.34 s (2.99 s total). Most
gaps had a max engine turn under 32 ms with a 0 ms host phase, and every
`[gap]` line reported `parks=0
blocks=0` with only tens of datagrams. No gap occurred after 17.7 s; the last
32 s had none. A 60 s run with 43 gaps was still loading (577 presents, loading
screen removed near the end), so those are load, not gameplay. This is engine
asset decode/stream work on its worker threads, not a host turn stall; no
host-side fix is known. Focusing the window changed the present count but did
not remove the gaps. Details and the GPU comparison are in
[`docs/RENDERING.md`](docs/RENDERING.md#remaining-gaps-are-engine-worker-streaming-2026-12-06).

### Default WebGPU is the Intel GPU; software Vulkan is about 8x slower (2026-12-06)

30 s focused runs on this box: the default WebGPU path made **1,165 presents
with 7 gaps**; forcing `VK_ICD_FILENAMES=…/lvp_icd.json` made **142 presents
with 18 gaps**. The default is the Intel UHD 620, not llvmpipe. GL is a slower
fallback: the hardware GL run made 52,459 `glDraw*` calls and the software GL
run 19,524, and neither increments `webgpu_presents`, so their `[gap]` count
is not comparable.

### Unreliable datagrams were shifted one byte, which froze players and the peer clock (2026-12-06)

RbxTransport sends positions, time sync and most replication as WebTransport
datagrams. Every one the host received began with a byte the browser's
`WebTransport` API hides — the one-byte transport prefix (session /
quarter-stream id, `00` for this CONNECT stream) — and `src/webtransport.c`
passed it straight into the engine's receive ring. The engine rejected the
shifted header:

```
onDatagramReceived. recv 33 bytes
onDatagramReceived. Error parsing datagram (33 bytes) header
```

That pair repeats every 500 ms. In a 15 s run **1057 of 1057** incoming
datagrams started `00`; after the prefix was removed the first bytes are `05`
or `07`, the server's wire channel ids. The 33 B frames are the time-sync
samples; the 1,169–1,182 B frames are replication. Reliable streams still
worked, which is why tools and explosions arrived while characters stayed
frozen, and why `PeerMonotonicClock::now` kept returning 0.

`src/webtransport.c` now strips the prefix on receive and prepends it on send
(a sent datagram without it is parsed by the peer under the wrong channel id).
Measured after the change: **0** `Error parsing datagram` lines; 2,024
datagrams in a 30 s run and 5,601–6,181 in 60 s runs; `PeerMonotonicClock::now
called before initialized` fell from **3,785 in 60 s** (and **2,570 in 90 s**)
to **1**, at 3.5 s during the join. Players move; the 60 s visual captures show
the Crossroads world, HUD, leaderboard, avatar and hotbar, with no black
textures. `WC_WT_DGRAM_LOG=1` dumps the first 32 bytes of each datagram.

### The host loop idles now; remaining gaps are engine-side (2026-12-06)

`weblox_deferred_pump` already returned whether it ran a callback or a turn,
but `main.c` ignored it and spun the whole loop at CPU speed between the 1 ms
`main_loop_iteration` turns (909,335 turns in 60 s). It now sleeps 1 ms when
nothing ran, the way WebClient.js's MessageChannel loop yields to the browser;
60 s runs make 41,308–48,201 turns. That is a CPU/parity change, not
the cause of the remaining spikes.

With `WC_STALL_LOG=1` the loop now prints a `[gap]` line for every present gap
over 250 ms with the longest turn in the gap and that turn's phase split, and
`[slow]` for shader/pipeline creation over 50 ms. In a 60 s run with 8 gaps
(worst 913 ms, 2,384 presents), **all 8 were before 11.4 s** and none in the
next 48.6 s; seven had a max turn under 32 ms, so the host was not blocked, and
no shader or pipeline call exceeded 50 ms. Two other 60 s runs had 11 and 18
gaps (worst 1,449 and 1,155 ms), all with the same short-turn shape. The
remaining stutter is the engine's own load/stream work, not a stall inside a
host turn. A no-idle-sleep run over the same 60 s had 27 gaps (worst 1,865 ms)
and 1,770 presents.

### Fetching no longer blocks a thread, and the 1 s freezes were FIFO (2026-12-06)

`js_fetch_file` and `emscripten_start_fetch` no longer wait in
`curl_easy_perform`. Jobs go to one process-wide `CURLM*` on a single I/O thread
(at most 12 active, 8 completions per pump), and the calling fibre parks until
its job completes; only a call on the native host stack (join prefetch,
`prepare`) waits on a condition. Cold content cache (`WC_CONTENT=/tmp/wc-empty`,
30 s, place 1818): joined, `FETCHSTATS parks=78 blocks=1`, 63 `js_fetch_file`
calls, 0 local hits, 9 `[http] suspending a fibre` lines. Warm 90 s:
`parks=0 blocks=1`, `RUN_TURNS=558486`, `presents=3079`.

The 250 ms+ gaps in that 90 s run were not fetches. They logged
`[stall] surface acquire 957–991 ms status=1` and `[stall] presentBrowserFrame`,
with `pump_ms=0` and no parked fetch: the **FIFO** swap-chain made
`wgpuSurfaceGetCurrentTexture` wait for the compositor. Chrome's
`presentBrowserFrame` is a copy into the canvas texture and never waits for a
display, so the surface now defaults to **Mailbox** (`WEBLOX_PRESENT_MODE=fifo`
restores the old mode). A 60 s Mailbox run logged **0** `surface acquire` and
**0** `presentBrowserFrame` stall lines, 7 gaps over 250 ms (worst 1022 ms)
against 23 (worst 1751 ms) in the 90 s FIFO run, 2624 presents and 0 uncaptured
WebGPU errors.

Three more parity fixes measured in the same runs:

- `GPU_MAX_VBUFS`/`GPU_MAX_ATTRS` were 8 and the engine uses 9 vertex
  attributes, so Dawn rejected pipelines with `Vertex attribute slot 11 … not
  present in the VertexState`. Both caps are now 32; a 60 s run logged 0
  uncaptured errors.
- WebClient.js `schedule_main_loop` is a MessageChannel loop with a 1 ms floor;
  the host now leaves 1 ms between `main_loop_iteration` turns instead of
  running them as fast as the CPU allows.
- The WebTransport stats timer is wired: `rbx_wasm_rna_on_connection_stats` is
  called every `stats_ms` (1000) with the same 16 doubles Chrome's `getStats()`
  packs. A 90 s run logged 82 calls and `[wt] stats rtt=0.1ms min=0.1ms
  sent=168 recv=354`.

Pointer lock now hides the OS cursor and shows it again on unlock, focus loss
or close (`window_sdl.c`); this was not visually verified.

The fetch picture is in [`docs/FETCH.md`](docs/FETCH.md), the transport,
datagram and peer-clock evidence in
[`docs/WEBTRANSPORT-STACK.md`](docs/WEBTRANSPORT-STACK.md), and the present-mode
and gap numbers in [`docs/RENDERING.md`](docs/RENDERING.md).

### Asset fetches paid a handshake each, and both caches were dead (2026-12-06)

`js_fetch_file` and `emscripten_start_fetch` created a fresh `curl_easy_init()`
handle per request, so every asset GET paid a resolve + TCP + TLS handshake
(582 GETs in a 7.5-minute join). One handle per thread, reset between requests,
measured on the same binary over two 60 s joins (`WC_HTTP_FRESH=1` is the old
path): fetch median **607 → 147 ms**, mean 697 → 216, p95 1076 → 674, max
2588 → 1165, and HTTP 200 responses **54 → 244**.

Four more defects in the same path, each measured:

- `weblox_fs_write_file` never created the parent directory, so every mirrored
  asset was dropped silently: **0** `[fetch] cached` lines over 100+
  `js_fetch_file` calls, and no `data/content` after an hour of play. A 40 s
  run now writes **95 files / 75 MB**; the next launch serves **96** files
  locally instead of downloading them.
- The mirror key included the CDN's per-join `?__token__=…`, so a working
  mirror would file each join's copy under a new name; the key is the path.
- Textures and meshes do not go through `js_fetch_file` at all, so nothing
  cached the engine's own GETs: **86** CDN GETs in a 40 s run with the content
  mirror already warm. They now use a disk cache for content-addressed CDN
  paths: **295** `[http] disk hit` responses in a 45 s run.
- Preloading `InExperience.rbxm` from that cache without its 128 B
  `InExperience_checksum` made the engine throw `Unrecognized format` and stop
  at `Error loading core scripts`, with `presents=0` (reproduced twice with the
  cache, never without it). The pair is now all-or-nothing.
- The per-thread completion ring held 64 entries and dropped **64**
  completions in a 45 s join — each a response the guest waits for forever.
  It grows on demand now; 0 drops.

This was not a caching-only gap. The page's async imports are JSPI
(`handleAsync`, `rbx_futex_wait_main_jspi`), so an awaited fetch suspends the
wasm stack. Before the change above, the pinned engine's fetch imports had no
suspension path and each awaited import blocked its caller: one fetch in flight
per worker, and the frame waited for it. The fibre pool replaced that, and the
disk cache still removes most network round trips. Numbers, probes and the
cache layout: [`docs/FETCH.md`](docs/FETCH.md).

### The black window was the WebGL backend, not the join (2026-12-06)

A default launch (minimal settings, `FFlagWasmPreferWebGPU=False`) created a
WebGPU surface, then made **279k `[gl] draw#` calls** and never called
`webgpu_present`; the window was black. The same client with the full live
settings and `FFlagWasmPreferWebGPU=True` logged `[gpu] shader`,
`[gpu] present src=1366x699 surface=1366x699`, and an `xwd` capture showed the
Crossroads world, HUD and leaderboard. `src/prepare.c` now defaults the flag to
`True` when `WEBLOX_HAVE_DAWN` is compiled in, so the visible backend is the
default and a no-Dawn build keeps GL.

The minimal settings are still not enough to join. A 243-byte blob with
`FFlagUseRbxTransportClient3=True` logged `useRbxTransportEnabled=false`; the
full **1,450,045-byte** live settings
(`WC_SETTINGS=/tmp/wcsettings-webgpu.json`) logged
`selectedTransport=RbxTransport`, `CONNECT status=200`, `Replicator created`
and `Assigned peer id = 430`. Why the small blob does not enable the flag is
unknown.

A created WebGPU surface is not proof that WebGPU owns the window: on the GL
run the surface existed with `presents=0`. The host now skips
`SDL_GL_SwapWindow` only after `webgpu_presents() > 0`. That did not fix the
black GL output by itself (its frames are black), but it stops a zero-present
surface from suppressing the only swap.

### The macOS O3 leg exceeded GitHub's 6-hour job cap (2026-12-06)

Run `47564885723` rebuilt O3 with the trap hook. Linux (2 h 38 m) and Windows
(1 h 45 m) published; `macos-arm64` was **cancelled at 6 h 0 m 18 s** (started
2026-12-05T20:38:05Z, killed 2026-12-06T02:38:23Z) with the annotation `The job
has exceeded the maximum execution time of 6h0m0s` — `build-engine.yml` sets
`timeout-minutes: 360`, which is also GitHub's per-job ceiling, so the limit
cannot be raised.

The `timings-macos-arm64` artifact is uploaded `always()`, so the partial file
survived: **17 of 35** translation units, **29,984 s** of per-TU wall time at 3
jobs, and `WC_0.c` at **17,521 s** (4 h 52 m) against 12,832 s in run
`46497731647`. The 18 unfinished units are `WC_3`–`WC_9`, `WC_24`–`WC_31` and
the three `rt-*` objects. This set therefore does not fit in 6 h under Apple
clang, and the earlier 5 h 02 m leg was an optimistic sample, not a baseline.

The leg now compiles with **Homebrew LLVM 18.1.8** instead of Apple clang
21.0.0: the `macos-15-arm64` runner readme (image `20261130.0572.1`) lists it at
`$(brew --prefix llvm@18)/bin/clang`, the same major as the clang 18.1.3 that
built the 97,508,779 B Linux O3 archive. `build-engine.yml` exports that path as
`CC` on macOS and fails if the keg is missing rather than silently falling back
to `/usr/bin/clang`. Each timings artifact now also carries `compiler.txt`
(`clang --version` and the runner), so an archive can be traced to the compiler
that produced it — the evidence the 47% Linux size question below never had.
The Apple-clang archive (120,740,121 B, `95621875…`) stays pinned until the
LLVM 18 leg publishes.

### The engine matrix now covers all six hosted OS/arch legs (2026-12-06)

`build-engine.yml` had three legs; it now also builds `linux-arm64` on
`ubuntu-24.04-arm`, `macos-x64` on `macos-15-intel` and `windows-arm64` on
`windows-11-arm`. The archive is generated C plus the WABT runtime, so these
legs do not need Dawn; `deps/pins.env` already carries the six
`NATIVE_DAWN_*` hashes for host bundles. The Windows arm64 leg passes
`--target=aarch64-pc-windows-msvc` when its clang is the x64 build, and the
archive/package names cover the new targets. No new archive is pinned yet:
the first run was dispatched, not measured. `CMakeLists.txt` now derives
`WEBLOX_PLATFORM` from `CMAKE_SYSTEM_PROCESSOR`, and the Dawn hashes for all
six targets were already in `deps/pins.env`; host bundles still need the new
engine archives and their pins, as
[`docs/ENGINE.md`](docs/ENGINE.md#other-architectures) records.

### One parked turn root, and crash reports that survive the console (2026-12-06)

The RSL panic reproduced on Linux: place 1818 exited after 23 s with
`FatalRuntimeError (RSL - panic: 4472ae0-Event,10)` while still loading. The
browser schedules the next message-channel turn only after the previous
`main_loop_iteration` promise resolves; `weblox_deferred_pump` was starting a
second ROOT_TURN while one was still parked, re-entering the RSL task queue.
It now refuses that turn (callback roots still run) and logs `turn deferred`
under `WC_DEF_LOG`. `report_crash` and every crash attribute also append to
`weblox-crash.log` (`WC_CRASH_LOG` overrides it) with a native backtrace, so a
launcher that discards stderr leaves a record. A 40 s place-1818 run after the
change exited 0 with no panic; the pre-change run crashed at 23 s. That is one
run, not proof the 1.0 blocker is gone. See
[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md#fibers-threads-atomics).

### Input is DOM-shaped now, including text editing and IME (2026-12-06)

Every key event was already forwarded, but the fields were not what a browser
sends: `code` was `W` instead of `KeyW`, `keyCode` was 0 for `/` and all
punctuation, `location` never reported a numpad, and the chat box had no DOM
element to do Backspace/arrows/selection. The engine now gets a physical
`code` (`KeyW`, `ArrowLeft`, `Numpad1`), a layout-aware `key`, the legacy
`keyCode`, and numpad location; the host performs the editing a focused
`<input>` would (caret, selection, Backspace/Delete/Home/End), handles
`SDL_EVENT_TEXT_EDITING` as an IME pre-edit, and enables relative mouse mode for
`emscripten_request_pointerlock`. `--input-test` asserts the table and the
editing cases offline. A live X11 run logged `key=w code=KeyW keyCode=87`,
`ArrowLeft`, and `key=/ code=Slash keyCode=191`; that 30 s run was still
loading assets, so no text box focused and the chat box itself was not
exercised live. Details and remaining gaps are in
[`docs/INPUT.md`](docs/INPUT.md).

### Fetch completions stay on the thread that started them (2026-12-06)

`weblox_http_pump` was called only from the main loop, but the engine fetches
on a worker (`[fib] init ... tid=140381429806784`, main/GL
`140392686708992`). The completion queue and response-header table were
process-global, so a worker fetch would have been delivered on main against
main's instance. Both are now `_Thread_local`, and `weblox_worker_service`
drains the worker's queue. Measured with `WC_HTTP_THREAD_LOG=1` on place 1818:
22 `queued`/`deliver` pairs, all on `140381429806784`, none on the GL thread;
the run exited 0 with no trap.

### Unaligned atomics trap again, and the trap dumps the import ring (2026-12-05)

Chrome rejects an unaligned atomic — V8 throws on `i64.atomic.load align=3
@4` — so the engine never performs one there. The host had ignored
`WASM_RT_TRAP_UNALIGNED` since 2026-12-03 so the generated helper's x86 access
could run; that turned a located fault into a delayed
`FatalRuntimeError (RSL - panic: 4472ae0-Event,10)`. `deps/wabt/wasm-rt-impl.c`
unwinds on every trap again and `wasm_rt_trap` is `WASM_RT_NO_RETURN` again.

The new weak hook `weblox_wasm_trap_notify(code)`, called at the top of
`wasm_rt_trap` and implemented in `src/main.c`, prints the code at the fault
site, before the longjmp discards the stack; a host built with
`-DWEBLOX_IMPORT_TRACE=ON` also dumps the import ring there. A C harness
linked against the vendored runtime traps `UNALIGNED` then `OOB` through
`wasm_rt_impl_try`, sees the hook fire once per trap, and prints
`TRAP_TEST_OK`.

**O0 is done; O3 is half rebuilt.** Run 47564877381 (2026-12-05, 17 min wall
clock: linux 12 m 33 s, macOS 12 m 59 s, Windows 16 m 35 s) republished all
three O0 archives with this runtime. Run 47564885723 then rebuilt O3 for
linux-x64 (97,508,779 B, 2 h 38 m) and windows-x64 (103,399,907 B, 1 h 45 m):
both carry the weak `weblox_wasm_trap_notify` reference and neither contains
the old `unaligned atomic ignored` string, and their `WC.h` hashes to
`WC_H_SHA256`. The macOS O3 leg did not finish: it was cancelled at
**02:38:23Z after 6 h 0 m 18 s**, GitHub's per-job cap, with **17 of 35 TUs**
compiled (`WC_0.c` alone 17,521 s). macOS O3 is therefore still the pre-change
archive, and O3 is what a prebuilt build selects by default: until that leg
lands, a prebuilt macOS run can still ignore an unaligned atomic. The leg now
uses Homebrew LLVM 18.1.8 instead of Apple clang; see the Finding at the top of
this section. `WEBLOX_ENGINE_OPT=O0` selects the rebuilt ones everywhere. A run that
prints `[trap] unaligned atomic ignored` is running an old archive's runtime,
not this host.

### Chrome is the only oracle, and engine updates have a diff tool (2026-12-05)

The Deno extraction is retired: it predates 0.749 and was never a build input.
Chrome runs the same wasm under V8, and [`docs/ORACLE.md`](docs/ORACLE.md)
records how to drive it, what it writes, and what counts as evidence.
`tools/engine_diff.py` compares two builds by import set and named exports
(wasm or `WC.h`), reports byte identity, and counts `f<number>` exports instead
of listing them because every client renumbers them. Measured on the cached
older archive header (`233,354 B`, `112c40e4…`) against 0.749 (`290,078 B`,
`5f58ea91…`): imports 272 → 342 (+70, −0), named exports 50 → 86. That is the
surface change in one command.

### Worker roots are not stack-copied, and the reason is measured (2026-12-05)

Only a main-thread root's live stack is copied out on suspend and back on
resume. A worker root is left alone because the engine writes into its parked
frame: with the copy-back enabled, every worker root had exactly **12 bytes at
frame offset 36** rewritten while it was suspended, with values that pointed
into the running fiber's stack window, and the resumed start routine trapped
`unreachable` in Rust (`f996 -> f1000 -> f153221`). Copying out without copying
back left the same 8 s place-1818 run healthy — join reached, 10 HTTP requests,
zero traps — so the worker's suspended stack is engine-owned, not host scratch
space. A 70 s run with the old copy-back logged eight traps on worker roots,
3 HTTP requests and no join; the default run joined with 51 requests and zero
traps. The diagnostic switch was removed; restoring the guard in
`save_guest_stack()`/`restore_guest_stack()` reproduces it after a rebuild.
The main thread, where `weblox_http_pump` overwrites a parked root's task
boxes, is the one that needs the copy.

### The client has a CLI, and the host has no version (2026-12-05)

`weblox` took no arguments at all: `int main(void)`, the engine was handed
`argc=0`, and the run loop only started when `WEBLOX_RUN_MS` or
`WEBLOX_RUN_TURNS` was set. A downloaded bundle therefore booted, printed
`SMOKE_OK` and exited; every real run needed environment variables.

The flags are now the small set the sibling clients already share (`~/Boblox`,
`~/Rum`): `--place-id`, `--roblosecurity`, `--help`/`-h`, plus `--version`,
`--self-test` and `--input-test`. A flag only sets the variable the host already reads
(`--place-id` → `WC_PLACE`, `--roblosecurity` → `WC_COOKIE`), so every
`WC_*`/`WEBLOX_*` knob keeps working, and `--opt=value` is accepted the way
`~/Boblox/client/src/common/cli.h` accepts it. `--roblosecurity` takes a bare
value or a `.ROBLOSECURITY=` header, rejects embedded whitespace and `;`, and is
zeroed in `argv` after the copy. `$ROBLOX_ROBLOSECURITY` and
`$RBX_ROBLOSECURITY` are honoured only when neither `WC_COOKIE` nor
`WC_COOKIE_FILE` is set. With no `--self-test` or `--input-test` the client runs
until the window closes or Ctrl+C; a 4 s bounded run (place 1818, `build-o3`, Linux x64) reported
`RUN_TURNS=17379` and exited 0.

```
$ ./build-o3/weblox --version
weblox (linux-x64)
  commit  4e461be4aa9f (dirty)
  client  0.749.0.7491426
  engine  version-aef21dbbee1e453e-RobloxWebClient static O3
  wc.h    5f58ea913cfc33bf4177acfa8104ab83c299eb4e539714c418bb6fd5009e2a39
```

There is no host version. `project()` declares none, `meta.json`'s
`host.version` (`0.1.0`, the CMake default, never a decision) is replaced by
`host.commit` plus `host.dirty`, and `weblox.pc` takes its `Version:` from
`CLIENT_VERSION` in `deps/pins.env` (measured 2026-12-03 from
`GET https://clientsettingscdn.roblox.com/v2/client-version/WebClientApp`).
The commit is `git rev-parse --short=12`, resolved at configure time, and
`unknown` without git. Exit codes are 0 success, 2 bad option, 3 startup
failure: a failed `weblox_prepare` is now exit 3 instead of "log and carry on".

`--self-test` instantiates the engine, looks up the asset list in the same order
`vfs.c` searches (`WC_META`, beside the executable, then the install prefix and
the cwd), prints `SMOKE_OK` / `SELFTEST meta=<path>` and exits 0 — no display,
GPU or network. `ctest` and `build-host`'s packaged-bundle leg run it, so a
bundle that lost `data/meta.json` fails in CI. Measured: a copy laid out as
the bundle (`weblox-linux-x64/weblox` plus `data/meta.json`) and run from `/`
prints `SELFTEST meta=/tmp/bundletest/weblox-linux-x64/data/meta.json` and exits
0; ctest `smoke` takes 0.04 s.

The `.zip` bundle is gone, and the host archives are attached to the engine tag
instead of a `weblox-v*` tag; see [`docs/RELEASE.md`](docs/RELEASE.md).

### The downloaded bundle renders with WebGPU (2026-12-05)

`build-host` used to pass `-DWEBLOX_DAWN_PREBUILT=OFF` for the whole build.
The reason was packaging, not rendering: a Dawn-enabled `libwebloxhost.a` has
unresolved `wgpu*` references and `weblox.pc` did not name the library, so the
static host package would not link for a consumer. Turning the backend off for
the package leg also turned it off for the runnable binary, which is why a
released `weblox` had no GPU. The package now installs Dawn
(`lib/libwebgpu_dawn.so`/`.dylib`, `webgpu_dawn.lib` + DLLs on Windows) and
`weblox.pc` adds `-lwebgpu_dawn`; the binary uses `$ORIGIN`/`@loader_path` so
the library beside it is found.

The runnable bundle is one directory with the executable, its shared libraries
and `data/meta.json`. `vfs.c` now checks the executable's directory before the
working directory, so a double-click or a run from `/tmp` still finds the
asset list.

One Windows-only bug came with the line-ending policy:
`tools/fsindex_to_meta.py` used `Path.write_text`, which writes CRLF on
Windows, while `.gitattributes` now checks `data/meta.json` out with LF. The
Windows leg of host-smoke run `47532587605` failed its asset-index comparison
for exactly that reason. The generator now writes bytes and always emits LF.

Measured on Linux x64 (GNU 14.2.0, system SDL3 3.2.10 and curl 8.14.1, pinned
0.749 O3 archive `3de3e78f…`). Extracted to `/tmp/weblox-linux-x64` and run
from `/tmp` with `WC_COOKIE_FILE`, place 1818 and
`WC_SETTINGS=/tmp/wcsettings-webgpu.json` for 20 s: exit 0,
`[vfs] meta=/tmp/weblox-linux-x64/data/meta.json`, `EXPERIENCE JOINED`,
`Assigned peer id = 208`, `[onServiceProvider]`, and
**`[gpu] shaders=129 pipelines=27 command_buffers=20 submits=1 draws=793
presents=19`**. A 40 s run with `WEBLOX_GPU_READBACK=1` reports
`nonblack=954834/954834` on both the engine texture and the acquired surface,
then hits the known RSL panic at 30.7 s (the crash recorded in the
visible-frame finding below).

The shipping configuration is the static one: `WEBLOX_USE_SYSTEM_DEPS=OFF`
builds SDL3 and curl from the pinned sources. Measured locally from that
extracted directory: exit 0 and `[gpu] shaders=114 pipelines=15
command_buffers=11 draws=318 presents=11`.

Run `47535516860` (`f03e0ec`, 2026-12-05) is green on all three legs. Real
artifact sizes:

| Platform | SDK `host-*.tar.zst` | `weblox-*.tar.zst` |
| --- | ---: | ---: |
| linux-x64 | 5,291,852 | 139,285,135 |
| windows-x64 | 9,997,260 | 147,413,472 |
| macos-arm64 | 1,984,405 | 130,173,567 |

The same run also produced `.zip` copies (188,842,229 / 201,682,345 /
180,618,915 B, 34–39% larger); zip is no longer published, because the step
after extracting a client is a terminal command.

The exact Linux tarball from that run, extracted under `/tmp` and run from
`/tmp` for 20 s, exits 0 with `[vfs]
meta=/tmp/ci3-run/weblox-linux-x64/data/meta.json`, `EXPERIENCE JOINED`, and
`[gpu] shaders=84 pipelines=15 command_buffers=15 draws=404 presents=15`.
The extracted bundle is 8 files: `weblox`, `libwebgpu_dawn.so`, `libssl.so.3`,
`libcrypto.so.3`, `libz.so.1`, `libzstd.so.1`, `meta.json` and
`data/meta.json`; `ldd` resolves only Dawn, `libssl` and `libcrypto` from the
bundle. Windows carries `weblox.exe` + `webgpu_dawn.dll` + `dxcompiler.dll` +
`dxil.dll` plus `msvcp140.dll`, `msvcp140_atomic_wait.dll`, `vcruntime140.dll`
and `vcruntime140_1.dll`; macOS carries `weblox` + `libwebgpu_dawn.dylib`. The
Windows SDK (9,997,260 B, versus 338,199 B before the DLLs) carries the same
seven DLLs in `lib/`, so a consumer built with `-lwebgpu_dawn` can run.

### WebGPU renders a visible Crossroads frame (2026-12-05)

The 0.749 O0 host now renders place 1818 on WebGPU: the window shows the
Crossroads scene, its UI, leaderboard and hotbar. An 85 s run reports **166
shader modules, 42 pipelines, 104 command buffers, 12,204 draws and 103
presents**, with 99 and 40 draws in the two 1366x699 passes. Both the engine
texture and the acquired surface texture read back
**`nonblack=954834/954834`** (`WEBLOX_GPU_READBACK=1`), and a capture of the
client window (`xwd -id <client>`) is the full frame.

Three independent bugs produced the black window; each is detailed in
[docs/RENDERING.md](docs/RENDERING.md#webgpu-renders-a-visible-frame-2026-12-05):

1. **A parked fiber's guest stack was overwritten by the host pump.** A gdb
   hardware watchpoint on the parked main-loop root's task box (`0xf78938 + 4`)
   caught an `i64_store_shared` inside `w2c_WebClient_f152292`, called from
   `weblox_http_pump` on the host stack while the root was suspended. It zeroed
   the task-box copies, and the next `call_indirect` read ASCII `.com` as a
   table index. `fibers.c` now copies the live `[sp, base)` bytes out on
   suspend and back on resume (JSPI semantics) for **main-thread roots**, and a
   fiber keeps the `base`/`end` window it was created with instead of
   inheriting whichever window is currently installed. Worker roots are
   excluded: the engine writes into their parked frame (measured: 12 bytes at
   offset 36), so copying the pre-suspend bytes back made every worker start
   routine panic in Rust (`f996 -> f1000 -> f153221`, unreachable).
2. **The GL swap covered the Vulkan image.** `main.c` calls
   `weblox_window_present()` every turn, which called `SDL_GL_SwapWindow` even
   in WebGPU mode. The GL drawable stayed at the initial 1280 width, so it
   covered all but the rightmost 1366-1280 = 86 px of the Vulkan frame — the
   strip that was visible. Clearing the swapchain to a solid colour showed
   exactly that 86 px strip, and starting the window at 1366 px made the strip
   disappear. The swap is now skipped when a WebGPU surface is active.
3. **The cross-thread signal queue dropped replication chunks.** The queue was
   a fixed 64 slots with silent drops when full. A measured join received
   964,420 B on the replication stream but wrote 963,395 B into the engine's
   ring; the missing chunk made zstd report `Expected to decompress 14891
   bytes but got -20` and the client disconnect. The queue now grows and drains
   the whole backlog per mailbox turn; the ring stream is byte-identical to the
   QUIC stream and the connection stays up.

The surface readback needs `CopySrc` in the surface usage; it is added only
when `WEBLOX_GPU_READBACK=1` is set, because a canvas texture is normally
CopyDst|RenderAttachment. A probe of a texture without CopySrc is now skipped
instead of submitting an invalid command buffer. `xwd -id <client>` captures
the window; `xwd -root` still fails with `BadMatch` on this display.

The 0.749 O3 rebuild (run `47445526632`, head `f7c9267`) ended **`failure`** at
2026-12-05T02:05:15Z because its `linux-x64` leg died in **Compile engine
objects** after 1h12m. The job's only annotation is `The hosted runner lost
communication with the server`; its log is empty even with an authenticated
`gh run view --job 145433991524`, so the runner died before uploading and the
compile state at the disconnect is unknown. The matrix did **not** cancel the
other legs (`fail-fast: false`, and Publish is a per-job step): `macos-arm64`
and `windows-x64` finished and published
`engine-macos-arm64-static-o3.tar.zst` (120,740,121 B, 02:05:04Z) and
`engine-windows-x64-static-o3.tar.zst` (136,035,737 B, 00:38:43Z). Both were
downloaded, hashed and pinned; their `WC.h` matches `5f58ea91…`. The
`platforms=linux-x64` rerun `47473647819` finished the set on 2026-12-05:
`engine-linux-x64-static-o3.tar.zst` **126,355,803 B**, SHA-256 `3de3e78f…`,
linux job 03:30:52Z -> 05:37:38Z (2 h 6 m 46 s) with the other two legs skipped
in 5-15 s. **Correction, measured later the same day:** this entry called the
29.6% size difference compiler codegen, because `WC_13.o` reported Ubuntu clang
21.1.8 for the 2026-12-03 archive and 18.1.3 for this one. That is wrong — run
`47564885723` rebuilt Linux with clang 18.1.3 as well, and its
`libwebloxengine.a` is 520,022,864 B, not 763,407,744 B, with the same `WC.h`,
the same 35 members, the same undefined-symbol count and a byte-identical
`build-engine.yml`. The cause of the larger build is unknown; the corrected
section is
[`docs/ENGINE.md`](docs/ENGINE.md#the-toolchain-is-not-pinned).

One open runtime crash: two sessions died with `FatalRuntimeError (RSL -
panic: 4472ae0-Event,10)` after `join: initialized dm` — one at 52 s while the
player was moving, one at 118 s untouched — while other 50–85 s runs survived.
The timing varies, so it is neither a fixed timer nor input alone. Not yet
diagnosed, and no O3 host has been run on it.

### WebGPU decode fixes before the visible frame (2026-12-05, superseded)

Relinked `build-749` against the pinned Linux O0 archive (`9b769095…`,
136,928,796 B) and ran place 1818 with `FFlagWasmPreferWebGPU=True` for 45 s
(`SDL_VIDEODRIVER=x11`, `WC_COOKIE_FILE=$HOME/mizg.txt`). The main
black-screen cause found this round was in the shader-module decode: the WGSL
`StringView` starts at `chain + 8`, but the host used `g_label(chain + 8)`,
which adds another 4 bytes and reads the string **length** as the data
pointer. Dawn compiled garbage and rejected every entry point. With
`g_label_at(chain + 8)` and a full-size guest copy, four sampled modules decode
to **865 / 704 / 5,101 / 7,596 B**, and the `Entry point "main" does not
exist` errors disappear.

Five accompanying fixes are recorded in
[docs/RENDERING.md](docs/RENDERING.md#webgpu-renders-a-visible-frame-2026-12-05):
compute-pass descriptors are decoded instead of passed as wasm32 guest
pointers (the old path walked a 32-bit `nextInChain` as a native pointer and
trapped with `Call stack exhausted`); `WGPU_STRLEN` (`0xFFFFFFFF`) is treated
as a NUL-terminated guest string; `ShaderModuleGetCompilationInfo` completes
the engine's future; the present copy clamps to `min(src, surface)`; and
`emwgpuCreate*` wrapper pointers are the object-table keys, never dense host
indices.

Measured after those fixes: **81 shader modules, 5 pipelines, 4 command
buffers, 177 draws, 4 presents**, and six sampled render passes each had one
colour attachment with a non-null view and clear+store. Their targets were
**4096x7680 and 128x128** (font/glyph atlases), not the 1366x699 scene target;
no scene pass appears before the trap. A host readback of the
presented 1366x699 texture (`WEBLOX_GPU_READBACK=1`, 256-byte rows) returned
**`nonblack=0/954834` on presented frames 2 and 3**. At that point the
presented image was still black; the three causes above were found after this
measurement. The run also still ended with
`[def] main_loop_iteration trapped: Unreachable instruction executed` and then
`Invalid call_indirect or return_call_indirect` in the loader/event loop.
The earlier “table index 0 with a null entry” description did **not**
reproduce; gdb landed in `func_types_eq_slowpath` via
`w2c_WebClient_f4569`, and the frame's reported index decodes to ASCII
`.com`, so that frame read is not a reliable table index. The first entry
above supersedes this one.

### WebGPU is selected; the older pinned archive trapped before the shader pack (2026-12-04, fixed)

The engine's WebGPU branch is reachable now that four host gaps are fixed.
Measured on `build-749`, place 1818, with
`FFlagWasmPreferWebGPU=True` in `WC_SETTINGS`:

- **The browser-device probe answered 0.** `src/asm_const.c` returned 0 for page
  closure `9186433` (`d.preinitializedWebGPUDevice ? 1 : 0` in `WebClient.js`),
  so the engine logged `Mode 4 failed: WebGPU browser device was not
  initialized` and never called `emscripten_webgpu_get_device`. It now returns
  `webgpu_ready()`, and the import is called (`-> 1`).
- **`wgpuDeviceGetLimits` wrote no guest struct.** The guest layout comes from
  `WebClient.js`'s `fillLimitStruct`: `nextInChain` at 0, u32 limits from 4,
  u64 at 64/72/96, `maxImmediateSize` at 148. `src/webgpu.c` fills it from Dawn
  field by field and returns `WGPUStatus_Success` (0). Before this the engine
  stopped immediately after the probe.
- **Device features were never requested.** The device is now created with the
  browser's set (BC, BC-sliced-3D, ETC2, ASTC, tier-1 formats, RG11B10F
  renderable, float32-filterable, timestamp query, depth-clip-control,
  depth32float-stencil8, bgra8unorm-storage, clip-distances), filtered by
  `wgpuAdapterHasFeature`. Without the depth features the engine's feature
  queries read false and it stops.
- **`emwgpuDeviceCreateTexture` ignored its out-handle**, and Dawn callbacks
  were only pumped during init. The texture path now writes the out pointer,
  and `main.c` calls `webgpu_pump()` (`wgpuInstanceProcessEvents`) every turn.

After these, the engine logged `RenderView created[1]`, the `[channel] Caps`
block, and created its 1×1 dummy texture; at that time it stopped with
`[def] main_loop_iteration trapped: Unaligned atomic memory access` in
`i64_atomic_rmw_add_shared_unchecked`. That was the pre-rebuild archive
(`914990cc…`, built 2026-12-02 by run 46934440397), which carries its own
`wasm_rt_trap`; prebuilt static mode deliberately does not link `wc_runtime`,
so the archive is the only carrier of that runtime, and the 2026-12-02 copy
longjmped.

From 2026-12-03 the host instead ignored `WASM_RT_TRAP_UNALIGNED`, and run
47441818668 rebuilt all three O0 archives with that patch (Linux
136,928,796 B `9b769095…`, macOS 139,891,981 B `5e720ecb…`, Windows
159,101,176 B `b5f6ea1e…`). **Reversed 2026-12-05:** Chrome rejects the same
access, so the patch was removed and every trap unwinds again. See the newest
entry above for the prebuilt caveat.

In GL mode the same run loads 1,827 shaders, reaches `SceneManager`, and makes
245 draws, but every captured pixel is zero; the four
`DefaultUnifiedPlasticVS*` variants are still absent. The WebGPU surface/callback
trap is the nearer blocker because the real 0.749 settings prefer WebGPU.

Details in [`docs/RENDERING.md`](docs/RENDERING.md#webgpu-renders-a-visible-frame-2026-12-05).

### The browser's extension list, the task-box trap, and a local DM smoke (2026-12-04)

Four results from `build-749`, place 1818, same machine:

- **`glGetString(GL_EXTENSIONS)` now answers like a browser.** A page sees
  `getSupportedExtensions()`, not the driver's desktop list: measured 30 names
  in Chrome's WebGL2 here vs **164** native Mesa names (including
  `GL_EXT_shader_framebuffer_fetch`, `GL_MESA_*`, `GL_NV_*`). `src/gl.c` keeps
  only the measured 30 through `WEBGL_*` → native aliases; measured
  `[gl] extensions webgl2=8 native=164`, and the engine's own dump changed from
  desktop names to `WEBGL_clip_cull_distance … WEBGL_multi_draw`. The four
  `DefaultUnifiedPlasticVS*` “not available” errors and the black frame did not
  change, so this was not the shader trigger; the parity fix stays.
- **Correction: the trap is not always a null index.** The most frequent trap
  is `f553 → f4597 → f4569` with a **font-load task box**
  (`rbxasset://fonts/BuildersSans-Regular.otf` at box+0x38) whose first capture
  is a string, while the invoker reads `(capture & ~7) + 8` as a funcref index.
  The earlier “index 0 in `f993`” reading came from a stop where frame 2 was
  `f4569`, so it was a different local. Both traps are engine-internal task
  boxes; no implemented import writes them.
- **The replicated world arrives; the frame is still black in the renderer.**
  Corrected 2026-12-04: the transport fixes below now deliver
  `Server RobloxGitHash` (26–31 s), Workspace objects and
  `Terrain TextureAtlas 4096x2048`. The earlier reading that no replicated
  content arrived (5 outbound datagrams, 837 inbound) was the state before
  those fixes. GL makes 245 draws and every captured pixel is zero; WebGPU
  reaches `RenderView` and stops on the pinned archive's unaligned atomic (see
  the entry at the top of Findings).
- **Local gates.** `tools/dm_smoke.py` joins and asserts join, schema, DM and a
  non-black frame; measured `DM_SMOKE_FAIL: nonblack` (join, schema peer=1024,
  DM and draws=25 pass; `nonblack=0 of 954834`). Source mode in `build-o0`
  (`source`/`O0`): `libwebloxhost.a` builds with `WEBLOX_SOURCE_MODE=1`, and one
  generated TU compiled through the project's own rule in 19 s; the full
  96-TU source link was not run.

Details in
[`docs/JOIN.md`](docs/JOIN.md#corrected-2026-12-04-two-traps-and-the-frame-is-black-for-another-reason).

### The join reaches the DataModel; transport callbacks belong to the WasmRna worker

Added 2026-12-04 (`build-749`, place 1818, `WC_WT_STREAM_LOG=1`). Three fixes
moved a joined WebTransport session from “CONNECT 200 and silence” to a live
DataModel:

- **`emscripten_async_call` is per-thread.** The engine's connect kickoff
  (`fn=138142`) is scheduled by the WasmRna worker (`[def] async_call … main=0
  ptr=61749088`), but the host filed every async call in main's ring, so
  `rbx_wasm_rna_connect_js` ran on main. A browser runs `setTimeout` in the
  calling worker; `src/deferred.c` now has a thread-local worker queue that the
  worker's wait loop and harness loop drain.
- **Callbacks belong to the connection's owner thread.** `connect_js` records
  the caller's TCB; `wt_signal_owner()` queues `on_connect_success`,
  `on_stream_accepted`, ring slots, FIN and datagram fate to that owner and
  rings its mailbox. The owner's service loop calls the embind binding with its
  own instance. Main-only delivery had updated the wrong WasmRna object and the
  engine stayed silent.
- **The receive-ring protocol was wrong in two places.** `receiveKind` is 0 for
  stream data and 1 for datagrams (`const qe=0,ln=1` in `WebClient.js`), not
  1/2; and `rbx_wasm_rna_receive_ring_consumed_js`'s third argument is the
  **stream id**, not a count. Writing it to the tail produced `head=5 tail=15`
  and `Invalid WASM receive ring slot` (32 in one run); the engine advances the
  tail itself. `on_receive_ring_slot` also needed the `vpiiiii` (argc=5) embind
  invoker; without it every slot logged `unsupported signature`.

Measured after the fixes: 12 `open_stream_js` calls (sid 2…46; the host logs
only the first five 7-byte writes), one 45 B datagram hello, `CONNECT accepted:
status=200`, 11 `signal stream_accepted` (sid 23…59, step 4), `Time taken to
initialize schema = 114.5 ms`, `Assigned peer id = 75`, and 7–173 GL draws per
35–45 s run. The world is **not yet visible**: right after peer assignment
`main_loop_iteration` traps on `call_indirect` with table index 0 (a null
funcref, expected type `t4`); a frame-500 readback afterwards is `err=0` and
100 % black. **Corrected 2026-12-04:** the trap analysis above is incomplete. The transport
now delivers the world (`Server RobloxGitHash`, Workspace, terrain), so the
missing-content reading no longer applies: the frame is still black in the
renderer (GL: 245 draws, all pixels zero; WebGPU: `RenderView` then the pinned
archive's `wasm_rt_trap`). The trap is an engine task box with a foreign
invoker.
Details in
[`docs/JOIN.md`](docs/JOIN.md#datamodel-arrives-the-transport-belongs-to-the-wasmrna-worker-2026-12-04).
**Corrected 2026-12-05:** this table-index-0 trap is the GL-path observation.
On WebGPU the shader-source offset fix now lets Dawn compile 81 modules and
create 5 pipelines, 177 draws and 4 presents; the presented texture readback
is still `nonblack=0/954834`, and the residual trap is
`Unreachable`/`Invalid call_indirect` in the loader (see the top finding).

### A matched 0.749 host boots and renders; the engine never joins

Added 2026-12-02. `build-749`
(`cmake -S . -B build-749 -DWEBLOX_ENGINE_OPT=O0`) pairs the then-pinned 0.749
O0 archive (`914990cc…`) with the `aef` base URL and the `data/meta.json` built
from the `aef` fsindex, and it boots: the InExperience patch loads and its Lua
runs, `join: initialized dm` appears, the GL renderer comes up
(GL ES 3.2, 1,827 shaders loaded, 786 compiled, `SceneManager` resized to
1366x699), and a 200-turn run exits 0 (`RUN_TURNS=200`). **Corrected
2026-12-04:** the engine now does make the join request and does call
`rbx_wasm_rna_connect_js` (worker dispatch and launch params were fixed; see the
join bullet in Findings). At the time of this 2026-12-02 measurement neither
happened. **Corrected
2026-12-04:** the DataModel does now arrive (schema
initializes, a peer id is assigned; see the entry above), and the replicated
world now arrives too (`Server RobloxGitHash`, Workspace, terrain). The window
is still black in the renderer: GL draws 245 times with every pixel zero, and
WebGPU stops after `RenderView` on the then-pinned archive's unaligned atomic. Four
`DefaultUnifiedPlasticVS…` material shaders are missing
from `shaders_glsles3_web.pack` (`draws=3`). `WC_PREJOIN=off` logs the same
`join: initialized dm` with zero `[http]` requests, so the injected join keys
are not what starts the join. The pinned 0.749 player is `43,618 B`
(`9bb9474d…`, not the 38,371 B `1ef` copy the docs described); it calls
`set_launch_params` only for a deep-link URL, and the loader's own
`{"userId":"…","placeId":"1818"}` shape is accepted (`WC_DEEPLINK`) and
still makes no `gamejoin` request. Its `__wasmDevSettings` is the auth object,
not a join payload. The corrections and the archive/asset mismatch that killed
the previous build (the `1ef` engine asked for 15,714,082 B of InExperience
while its CDN serves 15,401,092 B) are in
[`docs/JOIN.md`](docs/JOIN.md#the-matched-0749-host-2026-12-02).

### The engine pin, the page's JS and the oracle are one 0.749 build

Added 2026-12-03. `deps/pins.env` pins `WASM_VERSION=version-aef21dbbee1e453e`
(0.749), and that is still the live client: resolved 2026-12-03,
`GET https://clientsettingscdn.roblox.com/v2/client-version/WebClientApp` returns
`{"version":"0.749.0.7491426","clientVersionUpload":"version-aef21dbbee1e453e"}`,
and `HEAD` on that base's `WebClient.js` is HTTP 200 with
`content-length: 171077`, the size of `.cache/js-749/WebClient.js`. The live
page requests the same base: 62 of the recorded
`setup.rbxcdn.com` URLs in `/tmp` name `version-aef21dbbee1e453e` (`Engine Base
URL is https://setup.rbxcdn.com/webclient/version-aef21dbbee1e453e-RobloxWebClient`)
against 2,020 names of `version-1ef59424f70d4932` from the earlier runs, so the
older logs are not evidence about the current page. The JS read as the oracle
is `.cache/js-749/`: `WebClient.js` **171,077 B**, SHA-256 `c09b2ddb…` (the pin recorded in
`docs/ENGINE.md`) and `WasmPlayer.js` **43,618 B**,
`9bb9474d…`. `.cache/js/` is an older pair (`WebClient.js` 165,774 B /
`b4dc7434…`, `WasmPlayer.js` 38,371 B / `6e4ae863…`) whose client version is
unknown; both copies contain `rbx_wasm_rna_connect_js` once, so that string
does not tell them apart. The host builds use the same generation: `build-o3`
was built against the 2026-12-03 `engine-linux-x64-static-o3.tar.zst` (stamp
`6053487e…`, since replaced by `79ed5670…`) and `build-749` extracts
`engine-linux-x64-static-o0.tar.zst` (`914990cc…`, the 0.749 O0 pin at the
time; Linux is now `9b769095…` after the 2026-12-04 runtime rebuild), and
their executables measure **375,194,368 B** and **984,010,672 B**. A fresh
prebuilt host against the current pin (`79ed5670…`, 2026-12-05, downloaded and
hash-checked by `cmake -S . -B /tmp/build-o3-check`) measures **373,781,896 B**
and passes `--self-test`: `SMOKE_OK mem=4294967296`, `startup_ms=14`, exit 0,
`wc.h 5f58ea91…`. The 296,473,616 B executable in `docs/ENGINE.md` is the
`1ef` O3 one. The macOS leg of run `47145531396` was cancelled before it
started; run `47445526632` published the macOS O3 archive on 2026-12-05
(`95621875…`), so it is now pinned even though that run's Linux leg failed.
See
[`docs/ENGINE.md`](docs/ENGINE.md#where-the-wasm-comes-from).

### The SignalR upgrade needs the cookie, and the engine still sends nothing

Added 2026-12-03. Without the cookie jar and `Origin` on the realtime upgrade,
`src/websocket.c` logged `[ws] error 22` (curl
`CURLE_HTTP_RETURNED_ERROR`) on every attempt. With them the socket opens
(`[ws] open …`, twice on `build-749`), yet the engine sends and receives no
frame, still never calls `rbx_wasm_rna_is_supported_js` or
`rbx_wasm_rna_connect_js`, and still shows `Waiting for an available server`.
The 2026-12-03 Deno runs also failed (`[LIFECYCLE] joinGameFailed state=12`,
"you do not have permission to join the experience") with no `gamejoin` POST in
its XHR log, so that host is not an oracle right now. Measured by hand with
the same cookie, `gamejoin` is HTTP 200 `status=2` with a real `gameFqdn` for
places 1818 and 189707 under `rbx-user-agent: Roblox/Web`. See
[`docs/JOIN.md`](docs/JOIN.md#the-signalr-upgrade-needs-the-cookie-and-the-engine-still-sends-nothing-2026-12-03).

### The web page redirects itself before the client boots

Added 2026-12-03. Measured with `curl` and by reading the page's own chunk:
`GET https://play.roblox.com/games/start?placeId=1818` is **HTTP 200, 4,623 B**
(the shell is still served), `GET https://play.roblox.com/` is **302 →
`https://www.roblox.com/`**, and `GET https://play.roblox.com/games/1818` is
**404, 2,831 B**. The page's chunk `955-af66d1a93044c2b1.js` (HTTP 200,
116,082 B) fetches `https://apis.roblox.com/guac-v2/v1/playtest-access/<placeId>`
(`credentials: "include"`), and when `hasAccess !== true` it calls
`window.location.replace("https://www.roblox.com/games/start?<query>&wasmRedirect=1")`
and returns — the engine is never started. The bounce is client-side and one
`fetch` deep. `tools/cdp_join.py` answers that request with
`Fetch.fulfillRequest`, and the page then boots and joins. The same answer
as an MV3 content script works too: the `keep-play` extension was removed on
2026-12-03 and restored outside the repo on 2026-12-04 (the commit `838324f`
tree at `/home/john/keep-play-extension`), and with it loaded the page joined
place 1818 (see
[below](#the-restored-extension-carries-a-browser-join-2026-12-04)). That gate
belongs to the page, not the host: `src/` has no reference to `guac-v2`,
`playtest-access` or `hasAccess` (measured 2026-12-03), so the host never asks
the question and needs no answer to boot.
See
[`docs/JOIN.md`](docs/JOIN.md#the-web-play-page-redirects-itself-before-the-client-boots-2026-12-03).

A hand-driven Chrome needs nothing installed: `python3 tools/cdp_join.py
--attach --port 9222` answers the gate on the attached page session.
Measured 2026-12-03 on `/tmp/weblox-cdp-profile`, whose `extensions.settings`
locations are `[5,5,6,5,5,10]` with no `4` (unpacked): the gate answered,
the engine loaded the same `version-aef21dbbee1e453e`
(`WebClient.wasm.br`, 23,893,138 B), the page never left
`play.roblox.com/games/start?placeId=1818`, and its title became
"Crossroads" with 660 import keys, 266 called and 85 of 86 exports.
`Extensions.loadUnpacked` is refused on a page session (`-32000 Method not
available`), which is why the harness answers the request instead of loading a
helper.

### The browser client's join is a worker's POST, then WebTransport

Added 2026-12-03. Traced with `tools/cdp_join.py --attach` after the harness
enabled Network on every attached target. The run recorded **529** requests,
**370** from `em-pthread` worker targets and **159** from the page, and the
join is one of the worker's, invisible to the page session:

- `POST https://gamejoin.roblox.com/v1/join-game` → **200, 9,914 B**, worker
  session `D9DAD65A…`, 4.8 s into the run; the page sent only the `OPTIONS`
  preflight.
- `Network.webTransportCreated` in worker session `4E122F36…` for
  `https://653693a244848573c6432c8dde32e7ff-0a220283-c576.80741f22.qdmux.roblox.com:50550/wt?X%2DRbx%2DCapabilities=102dcbc750b3189e&X-Rbx-Close-Reason=utf8-v1`,
  then `webTransportConnectionEstablished` on the same session.
- Engine log: `Transport selection: … selectedTransport=RbxTransport,
  rccPort=50550, DatacenterId=25960`, `UDMUX Address = 128.116.31.34, Port =
  50550`, `Connection accepted from 128.116.31.34|50550`, `Replicator created
  for player 1.0.0.0|38418`, `Assigned peer id = 798`.

That `qdmux` name confirms the formula already in `src/http.c`
(`token-hex - rcc-ip-hex - netstack-port-hex . (udmux last octet + 1) .
qdmux`): `c576` is port 50550 and `80741f22` is `128.116.31.33` plus one.
The page's own `fetch()` count is 66 (`window.__rbxlog.http`), so no join
appears among it.

The harness now dumps every attached realm's own log (`--workerlog`), and the
engine's networking is there: one `em-pthread` realm called
`rbx_wasm_rna_is_supported_js` **1** then `rbx_wasm_rna_connect_js` **1**, at
2,060 ms, and another called `emscripten_start_fetch` **242** times; every
other realm called 28–48 imports and neither name. The page realm reads 0 for
both, so the earlier "never calls `connect_js`" was a page-only measurement,
not an engine fact. The engine's join body is two fields,
`{"placeId":1818,"gameJoinAttemptId":"<uuid>"}`, and the reply is 9,882 B
with `status:2`, `jobId` and `joinScriptUrl`. The same body sent with `curl`
and only `.ROBLOSECURITY` returns HTTP 200 **`status:12`**, 208 B, no
`gameFqdn`, while the host's body (`playSessionId`, `browserTrackerId`,
`isTeleport`, `joinAttemptOrigin`) still returns `status:2` with a real
`gameFqdn` — so the page's cookie jar, not the body, allocates on that
route. The draft is not the gate: qdmux accepted draft-02, draft-07 and no
WebTransport SETTINGS alike (`:status 200`, measured 2026-12-02), and Chrome
158 ships only draft-02, which is what the beta exercises. See
[`docs/JOIN.md`](docs/JOIN.md#the-join-is-a-workers-post-then-webtransport-2026-12-03).

The host now has the same client the import starts: `wt_connect(url)` in
`src/webtransport.c` and `WC_WT_CONNECT=1` via `weblox_http_wt_connect()` in
`src/http.c`, which writes the first flight itself (a new client's
expiry-gated pump never sends it). Measured 2026-12-04 on `build-749` (place
1818, `WC_PREJOIN=1`): the server answers the padded 1,200 B Initial with a
113 B Retry, accepts the token-carrying Initial, completes TLS and h3, and then
never answers the draft-02 CONNECT. The port is proven; the admission is not.
See [below](#the-qdmux-connect-tls-and-h3-complete-qdmux-stays-silent-2026-12-04).

### Does the host need a browser jar?

No, and it can build one anyway. The host's own six-field body allocates
without a jar (`status 2`), so it does not ask for one. The engine's two-field
body does: with `WC_COOKIE_JAR=1` the host seeds a curl cookie share with
`.ROBLOSECURITY`, one `GET https://www.roblox.com/` sets the rest (measured
6 cookies, 2026-12-03), and then the two-field body returns `status 2` in a
14,167 B reply — versus `status 12` in 208 B with only `.ROBLOSECURITY`. That
is the same self-bootstrap a browser page gets, and it is what the host would
need if the engine's own two-field join body were ever used.

The endpoint is not always qdmux: one 2026-12-04 allocation built
`https://<hash>…qdmux.roblox.com:50550/wt?…`, another built
`https://ec2-35-174-5-189.compute-1.amazonaws.com:62090/wt?…` from
`MachineAddress` `35.174.5.189` and `NetStackPort` `62090`. Neither answered
the 1200 B Initial on that day; both blockers were found later the same day —
the missing local address (the exit 134 abort was `ngtcp2_addr_eq` on a NULL
`qpath.local`) and the 1,524-byte ClientHello — and the ec2 endpoint now
completes TLS and h3. Chromium's client is QUICHE, not ngtcp2; its
`net/quic/dedicated_web_transport_http3_client.cc` was read and matches this
request shape (RFCv1, draft-02 only, `:protocol`, `sec-webtransport-http3-draft02`
and an 8-byte DCID).

### O0 vs O3, same probe

Measured 2026-12-04, 200 turns, place 1818: both builds send the 1200 B first
flight and get `gamejoin status=2`, neither reaches `CONNECT`. `build-749` (O0):
`loop_ms=32420`, `engine_us_median=171`, `engine_us_p95=18567`;
`build-o3` (O3): `loop_ms=21684`, `engine_us_median=1447`,
`engine_us_p95=28892`. The O3 binary is the older engine build (`joinScript`
4,639 B vs 4,654 B), so these are not a like-for-like timing comparison —
only the join behaviour is comparable, and it matches.

### The web page needs WebGPU, and Chrome needs Vulkan for it

Added 2026-12-03. The page's `WasmPlayer.js` chooses the renderer and has no
GL fallback: `W = k.renderer !== void 0 ? k.renderer === "webgpu" : Ut()`
(`Ut` is `WasmPreferWebGPU`), and it creates a device only on that branch,
`let A = W ? await st() : void 0`. `st()` throws and nothing catches it, so a
missing adapter means the engine is never instantiated. Measured on this box
(Chrome 158.0.8127.88, Mesa 25.0.7, Intel UHD 620 plus llvmpipe): without
Vulkan switches the page logged `[WasmPlayer] Selected WebGPU` and then
`[WasmPlayer] startup failed: Error: The browser did not provide a WebGPU
adapter.` — after `WebClient.wasm.br` (HTTP 200, 23,893,138 B) and 25,085
preloaded flags — and showed "Unable to start Roblox. Check the console and
reload."; Chrome's own log warned
`'--ozone-platform=wayland' is not compatible with Vulkan`. With
`--enable-unsafe-webgpu --enable-features=Vulkan --disable-vulkan-surface` the
adapter reported `texture-compression-bc`, `-etc2`, `-astc`,
`texture-formats-tier1`, `rg11b10ufloat-renderable`, `float32-filterable` and
`timestamp-query` all true, Chrome's stderr logged
`Selected adapter: Intel(R) UHD Graphics 620 (KBL GT2), arch=gen-9,
vendor=intel, backend=Vulkan, adapterType=Integrated GPU`, the device
initialized, the page logged
`[WasmPlayer] Engine channel set to "production"` and opened
`wss://realtime-signalr.roblox.com/userhub/?id=`, and place 1818 rendered in
the window. `tools/cdp_join.py` passes the three switches. Re-checked
2026-12-03 18:39 after reopening Chrome with the same switches on
`/tmp/weblox-cdp-profile`: on an https page `requestAdapter({powerPreference:
'high-performance'})` returned `{"vendor":"intel","architecture":"gen-9"}` and
`requestDevice()` succeeded, so the switches are what WebGPU needs, not the
session. The page also accepts `?renderer=webgl` (read in the bundle, not run). See
[`docs/RENDERING.md`](docs/RENDERING.md#the-page-picks-webgpu-and-throws-without-an-adapter).

### One QUIC stack on every platform

Added 2026-12-03. WebTransport is ngtcp2 + nghttp3 + OpenSSL on Linux, macOS
and Windows, with no OS-specific TLS path: ngtcp2 has no Schannel backend,
and macOS Network.framework would cover only QUIC+TLS while leaving HTTP/3 to
nghttp3. `cmake/Dependencies.cmake` no longer gates `WEBLOX_HAVE_NGTCP2_TLS`
on `NOT WIN32`; `find_package(OpenSSL)` is the same call on every platform,
and the nested ngtcp2 configure is given `OPENSSL_ROOT_DIR` derived from the
found include directory (a nested configure does not inherit `-D` cache
entries). Hosted Windows images have carried only the light OpenSSL runtime
(no headers; `actions/runner-images#371`, `#7283`), so
`.github/actions/verify-toolchain` installs the full Chocolatey `openssl`
package, pinned as
`OPENSSL_WINDOWS_CHOCO_VERSION=3.5.4` in `deps/pins.env`, only when
`include/openssl/ssl.h` is missing, and exports `OPENSSL_ROOT_DIR`.
`FindOpenSSL` reads that environment variable (CMake 3.31.6,
`Modules/FindOpenSSL.cmake` line 238). Not measured on Windows yet: no run
has linked `libngtcp2_crypto_ossl` there. See
[`docs/WEBTRANSPORT-STACK.md`](docs/WEBTRANSPORT-STACK.md).

### Runner images are pinned

Added 2026-12-03. Every workflow job now names `ubuntu-24.04`, `macos-15`
(arm64) or `windows-2022` instead of `-latest`. The labels moved during
2026: `ubuntu-latest` is 26.04 (migration 2026-10-19...2026-11-19),
`macos-latest` is macOS 26 arm64, and `windows-latest` is Windows Server
2025 with VS 2026. A pin turns the next move into a deliberate change with a
measured run. The last green runs used the floating labels, so the first run
on the pinned images is their measurement; no duration or compiler version
here has been re-measured on them.

### A 1,500-turn run draws 8,497 black frames; the loading GUI is DOM

Added 2026-12-03. On the `build-749` host, a 1,500-turn run makes 8,497
`glDraw*` and 4,391 `glClear*` calls. Every logged draw runs on the thread
that owns the GL context (`ctx=1`), and the last draw targets the default
framebuffer (`draw_fbo=0`), so the path is not a missing-context no-op.
Capturing the default framebuffer at turns 250, 500, 750, 1000 and 1250
(1366x699) returns `(0,0,0)` for all 954,834 pixels each time: the engine
renders black. The loading overlay seen on roblox.com is the `loading-overlay`
DOM built by `WasmPlayer.js`, so the SDL window cannot show it; this was
suspected before and is now measured. Capture switches:
`WEBLOX_CAPTURE_PPM=<prefix>` and `WEBLOX_CAPTURE_EVERY=<turns>`. The
oracle's join path (page XHR with `Roblox/Darwin`, retry on an empty
`NetStackTokenValue`, `qdmux` fqdn derivation) and the host's matching fqdn
are in [`docs/JOIN.md`](docs/JOIN.md#the-oracles-join-is-page-xhr-the-host-already-derives-its-fqdn-2026-12-03).

### One User-Agent policy for every host request

Added 2026-12-02. `src/ua.c` is now the only place a User-Agent string is
chosen: a Chrome-shaped desktop UA (`WC_USER_AGENT` overrides it) for libcurl
fetches, the WebSocket upgrade and the WebTransport `CONNECT`, plus
`Roblox/Web` (`WC_RBX_USER_AGENT`) as `rbx-user-agent` on the join. This matches
the browser split: the browser supplies the UA for page `fetch()` calls, and
the page's `GameLaunch` bundle is what adds `rbx-user-agent`; the loader itself
contains no `User-Agent` literal.

Guest-supplied `User-Agent` headers are ignored in `src/http.c` for the same
reason `fetch()` forbids a script from setting one. The join keeps two
explicit headers: gamejoin returns a real `gameFqdn` only with
`rbx-user-agent: Roblox/Web` (measured on places 1818, 189707 and 920587237;
`Roblox/Darwin`, `Roblox/WinInet` and `Roblox/WebBrowser` returned
`status=2` with `gameFqdn=null`). A 2026-12-02 12 s run logged
`[http] join UA=Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537. … rbx=Roblox/Web`
and `fqdn=eef78ed6…80740d23.qdmux.roblox.com`, so the global UA and the server
fqdn path are live, not just the old test. `patch_join` preserves the server's
fqdn; the derivation in `docs/JOIN.md` is now only a fallback. See
[`docs/WEBTRANSPORT-STACK.md`](docs/WEBTRANSPORT-STACK.md) for the transport
library decision.

### The recovered live trap is an unaligned 64-bit atomic

Measured 2026-12-02 under gdb on the 0.749 O0 archive: `wasm_rt_trap` was hit
with `WASM_RT_TRAP_UNALIGNED` from
`i64_atomic_load_shared_unchecked` ← `i64_atomic_load_shared` ←
`w2c_WebClient_f146299` ← `f146298` ← `f4569` (wrapped) ← `f4597` (wrapped) ←
`f553` ← `main_loop_iteration`. The guest address is **`0xf78906`**, which is
`6 mod 8`; the 8-byte read at that address is therefore an unaligned atomic.

The bytes around it show the shape, not just the fault: a 2-byte prefix at
`0xf78906`, then three **host** pointers (PIE `0x5555…`) starting at `+6`,
`+14` and `+22` — `0x55559053cc20`, `0x55558fcfadb0`, `0x55559053cbb8`. That is
a native 64-bit-pointer object written into a wasm32 slot, not a guest object.
In that run the trap was caught by `weblox_deferred_service` and the run
continued; on 2026-12-03 the same path trapped in the turn root and a
1,500-turn run made no further engine turn (11 draws), so whether it is fatal
varies between runs. It is **not** what keeps the frame black (see
[below](#the-turn-root-dies-on-an-unaligned-atomic-2026-12-03)). The code that
writes the host object into guest memory is still unidentified, no generated C
or `WC-impl.h` was changed, and the alignment check itself is WABT's.

### `joinTicket` is an object, and the host was dropping it

Measured 2026-12-02 against the live `gamejoin` reply (HTTP 200, 14,139 B): the
top-level `joinTicket` is a **JSON object**, `{SerializedClientFields,
EncryptedServerFields}`, 7,690–7,710 B in four fresh replies. Earlier notes
called it a 0–2 B string because `src/http.c` read it with `yyjson_get_str`,
which returns NULL for an object; the host then injected `JoinTicket: ""`.
`src/http.c` now serialises the object, and `src/prepare.c` embeds it (the
4.6 KB `joinScript` is still a JSON string, matching `JSON.stringify`).
`WC_JOIN_TICKET=string` embeds the same JSON as a quoted string instead.

That larger ticket exposed a **pre-existing heap overflow** in `inject_join`:
the capacity counted `u` (`joinScriptUrl`) once although the block names it
twice and is written twice. The 2.9 KB overrun landed on an unmapped page and
aborted every run at the second `APPEND` (SIGABRT/`SIGSEGV` inside
`weblox_prepare`); found under gdb. The capacity now counts both copies.

After the fix the join still reaches `join: initialized dm` and now injects
7,702 B of ticket (`bindings=35`, `failures=0`), but
`rbx_wasm_rna_connect_js` is **still never called** and no `NetworkClient`
line appears. See [`docs/JOIN.md`](docs/JOIN.md).

### The 0.749 settings blob is served by the settings CDN

`GET https://clientsettingscdn.roblox.com/v2/settings/application/WebClientApp`
returned **HTTP 200, 1,440,303 B** on 2026-12-02 (v1 is 404). Its 24,931
`applicationSettings` keys include 72 that the 1,498,844 B 1ef capture does not
have; the real values are `FIntWasmMemoryPages=32767` and
`FFlagWasmPreferWebGPU=True`. The test blob `/tmp/wc-settings-749.json` is that
response with the page's two overrides (`32768`, `False`) applied. It did not
change the transport result: still no connect. A 2026-12-03 run with the saved
`/tmp/wc-settings-webgpu.json` (`FFlagWasmPreferWebGPU=True`,
`FIntWasmMemoryPages=32768`) also did not change it: one `[http]` line (the
auth `GET`), 48 `[fetch]` lines, no `[wt] connect`, and `Waiting for an
available server`; exit 0.

### nghttp3 is RFC 9114, not a WebTransport draft

`nghttp3` implements HTTP/3 (RFC 9114), QPACK, extended CONNECT (RFC 9220) and
HTTP/3 datagrams (RFC 9297). It has **no WebTransport layer and no draft
version**: draft-02's `SETTINGS_ENABLE_WEBTRANSPORT`, the CONNECT headers and
the stream framing are ours, in `src/webtransport.c`. The CONNECT probe measured
`:status 200` for draft-02 SETTINGS, draft-07 SETTINGS and none, so qdmux does not enforce a draft; the host sends Chrome's draft-02 shape. nghttp3 1.19
has no API for a custom SETTINGS frame, so the host owns the client control
stream, writes the draft-02 SETTINGS list itself (stream type `0x00` first),
and leaves only QPACK to nghttp3. The 2026-12-02 probe reported 200 with and
without that setting, but that did not reproduce on 2026-12-04 (see below).
See [`docs/JOIN.md`](docs/JOIN.md).

### WebGPU object table: keys are engine wrapper pointers, not host indices

The 0.749 loader inlines the emdawnwebgpu glue. It stores every object in
`Internals.jsObjects`, but the key is the **pointer returned by the engine's
`emwgpuCreate*` export**, not a dense host index. `emwgpuDeviceCreateBuffer`,
`-Texture` and `-ShaderModule` receive that pointer as their third argument
and must register the Dawn object under it; `wgpuDeviceCreate*` returns a
host-allocated key, which the host also obtains from `emwgpuCreate*`.
Treating a host index as a `WGPUTexture`/`WGPURenderPassEncoder` makes the
engine call through an integer address — the original all-black screen.
`src/webgpu.c` keys its object table by those pointers, decodes the wasm32
guest structs field by field, and forwards the import set. Guest
struct offsets (`BufferDescriptor`: usage at 16, size at 24; the 88-byte
bind-group-layout entry; the 56-byte colour attachment; …) come from the loader
glue, not from a guess.

Render and compute pipeline descriptors and buffer mapping are now translated.
The guest layouts come from the loader's `makeRenderPipelineDesc`,
`makeComputePipelineDesc`, `xc` (`emwgpuBufferMapAsync`) and `yc`
(`emwgpuBufferGetConstMappedRange`): the 96-byte render descriptor, 24-byte
vertex layout/attribute/colour-target entries, 68-byte depth-stencil state,
40-byte compute descriptor, and the map callback's `(futureId, status,
message)` contract. `emwgpuBufferGetConstMappedRange` copies the mapped range
into a guest allocation and `BufferUnmap` frees it, mirroring the loader's
`bufferOnUnmaps`. `ShaderModuleGetCompilationInfo(module, futureId, resultPtr)`
must also fill `resultPtr` (`count` at +4, array at +8) and call
`emwgpuOnCompilationInfoCompleted(futureId, 1, resultPtr)`; returning without
signalling leaves the render job waiting on that future.

Measured on Linux x64 with the `native-dawn` v0.1.6 prebuilt (Dawn commit
`1e975e28f98a0285e44150a7f64b3bb89f27c719`, Vulkan + X11): `webgpu_init()` and
`webgpu_create_surface()` both succeed, the process exits 0, and the earlier
wgpu-native GLES panic is gone, and the SDL3 window is 1280x720. The engine
reaches `launchUGCGame` and `initialize` returns 0, but it still draws nothing:
`[gl] draws=0 clears=0 last_fbo=0 draw_fbo=0` and `first_frame_ms=0`. The
`emscripten_webgpu_get_device` import was never called, so the pipelines were
not exercised by the engine. `webgpu_device_handle()` now returns the host's
device-table handle when the engine does reach that import. The renderer
preference therefore stays `False` until a live WebGPU frame is measured.
Correction 2026-12-05: `webgpu_device_handle()` returns the **engine wrapper
pointer** created by `emwgpuCreateDevice`, not a host table handle; Dawn's
native device is stored under that pointer in `g_objs`.
Dawn itself is now a pinned prebuilt; see the finding below.

### Dawn is a pinned prebuilt, not a CI build

`native-dawn` v0.1.6 is the prebuilt for Dawn commit `1e975e28…`. It was
published before the six source-build attempts, and it is what `webgpu_init()`
and `webgpu_create_surface()` were verified against on Linux x64. CMake now
downloads the platform archive, verifies its SHA-256, checks the archive's
`build.json` against `DAWN_VERSION`, and links it. The from-source
`build-dawn.yml` was deleted. Those six attempts took 13m43s–25m14s each
(**2h05m34s** of measured job time), and the only linkable artifact they
produced was built from the older `2dc7e645…` pin, whose ABI crashed against
the new headers. The prebuilt removes the Chromium checkout and the 1,403-target
build from every host run. See [`docs/DAWN.md`](docs/DAWN.md).

### The 0.749 engine now has all three O0 static archives

`build-engine` run `46934440397` (2026-12-02, `opt=O0`, `publish=true`,
`platforms=all`) built and published the first 0.749 native archives:

| Platform | Asset | Size | SHA-256 |
| --- | --- | --- | --- |
| linux-x64 | `engine-linux-x64-static-o0.tar.zst` | 136,928,796 B | `9b769095…` |
| macos-arm64 | `engine-macos-arm64-static-o0.tar.zst` | 139,891,981 B | `5e720ecb…` |
| windows-x64 | `engine-windows-x64-static-o0.tar.zst` | 159,101,176 B | `b5f6ea1e…` |

All three were rebuilt by run `47441818668` on 2026-12-04 so the WABT runtime
returns from unaligned atomics. All three carry `include/WC.h` at **290,078 B**,
SHA-256
`5f58ea913cfc33bf4177acfa8104ab83c299eb4e539714c418bb6fd5009e2a39`, which is
the 0.749 `WC_H_SHA256` pin. They are the same module as
`generated-c.tar.zst` and are pinned in `deps/pins.env`; `prebuilt` with
`-DWEBLOX_ENGINE_OPT=O0` selects them. The O0/O3 pair is now complete on all
three platforms: macOS O3 was published on 2026-12-05 (`95621875…`) and is
pinned, so `WEBLOX_ENGINE_OPT=O3` is the default shipping choice everywhere.

The 0.749 header leaves **0 generated stubs** (see the import audit below).
0.749 also changed `rbx_opfs_install_helpers` from two `u32` arguments to
three; the host's no-op implementation was updated to the new signature (the
first compile of the O0 host failed on exactly that mismatch). Every
count, size and timing below belongs to that build: a client update can change
imports, asset sizes and runtimes. Re-measure with `docs/ENGINE-UPDATE.md`
instead of carrying a number forward.

### 0.749 import audit: 348 imports, 0 generated stubs

Measured 2026-12-02 against the 0.749 `WC.h` (290,078 B, `5f58ea91…`): **342
`env` imports plus 6 WASI imports, 348 total**, and `tools/gen_stubs.py` now
emits **0** of them. This client added five imports that were stubs before:
`__asyncjs__rbx_opfs_category_list`, `__asyncjs__rbx_opfs_delete_old_cache`,
`clear_crash_attribute`, `emscripten_get_visibility_status` and
`emscripten_set_visibilitychange_callback_on_thread`. The implementations
follow the 0.749 `WebClient.js` bodies, not a guess: category listings are
newline-joined `category/file` names with a `u64` total and a `u32` count,
`list_sized` prefixes each line with `<bytes>\t`, empty files are skipped, and
`delete_old_cache` treats a missing `rbx-storage` container as success.
Visibility is the SDL window state (`1` visible, `0` minimized/hidden), and
crash attributes are a bounded in-memory table because the loader's `Ce`
object is in-memory too.

The audit also found a **fake** implementation: `rbx_opfs_list` and
`rbx_opfs_list_sized` were hardcoded to report an empty cache. They now walk
the OPFS root and report real sizes and paths, so a warm cache is actually
seen by the engine. `rbx_opfs_clear` used to delete one marker file; it now
removes the category directories the way the loader does.

"0 stubs" is symbol coverage, not full fidelity. The 57 `wgpu*`/`emwgpu*`
imports now go through the loader's object-handle table and wasm32 struct
decoding in `src/webgpu.c`; render/compute pipeline descriptors and buffer
mapping are translated too (see the WebGPU finding above). A configure without
a Dawn library still prints `Dawn backend unavailable; WebGPU imports remain
no-op stubs`, so that build links the GPU group but cannot exercise it.
At the time of that measurement `prepare.c` pinned
`FFlagWasmPreferWebGPU=False`; since 2026-12-06 it follows the compiled
backend (WebGPU when Dawn is linked, GL otherwise). The finding above records
the later visible WebGPU frame. See [`docs/IMPORTS.md`](docs/IMPORTS.md).

A 30 s 0.749 run after the change still boots normally: `join: initialized dm`,
`No DM yet` and `Bind workspace now` once each, `RUN_TURNS=112`, 44 draws / 42
clears, `draw_fbo=0`, and no new `[err ]` or trap. The remaining blocker is
still that `rbx_wasm_rna_connect_js` is never called.

### The 0.749 import implementations are one JS object

Added 2026-12-03. The 0.749 `WebClient.js`
(`https://setup.rbxcdn.com/webclient/version-aef21dbbee1e453e-RobloxWebClient/WebClient.js`)
is **HTTP 200, 171,077 B**, SHA-256 `c09b2ddb…` — the same file the live-beta
row recorded on 2026-12-02. `WasmPlayer.js` loads it with a `<script>` tag and
passes one object as both namespaces: `var e={env:We,
wasi_snapshot_preview1:We}`. Measured: `We` has **350 entries**, the 0.749
`WC.h` declares **343** `w2c_env_*` functions and **all 343 are keys** (0
header-only); the 7 extra are the 6 WASI names plus `emscripten_has_asyncify`,
which is JS glue. Every value is the name of a function in the same file, so
"the JS implementation of import X" is a mechanical lookup. The `1ef` file
measures the same way: 343 entries, 336/336 header names, the same 7 extras.
The file decomposes exactly: **342 `env` functions + 6 WASI functions +
`memory` + `emscripten_has_asyncify`**. The 343rd declared `w2c_env_*` function
is the `w2c_env_memory` accessor, not a function import; `w2c_env_instance` is a
struct field. **106** of the 350 values are `var alias = realFunction` chains,
so a lookup that only searches `function <name>(` misses them. On the C side,
**327** imports have a hand-written body, **21** callback setters come from
three macros (`WIN_REGISTER`, `WIN_REGISTER_GAMEPAD`, `WS_SETTER`), `memory` is
the accessor, and `emscripten_has_asyncify` is JS glue: 0 stubs. The audit still
only proves symbol coverage, not behaviour; see
[`docs/IMPORTS.md`](docs/IMPORTS.md#the-0749-import-implementations-live-in-webclientjs).

### `is_mouse_sourced_event` always returned 0

Added 2026-12-03. `WebClient.js` starts `lastPointerType = "mouse"` and its
`is_mouse_sourced_event` returns true for mouse input; the C import returned `0`
for every call, and `install_pointer_source_tracking` was an empty body. On a
desktop the engine therefore saw no mouse-sourced events. `src/window_sdl.c` now
records mouse, finger and pen events, `src/host_info.c` keeps the JS state
(`lastPointerType`, `penContactActive`, `penFiresTouchEvents`), and
`is_touch_screen_device` now uses `SDL_GetTouchDevices` instead of `0`. The host
build passes. A 200-turn smoke with the WebGPU settings reached `join:
initialized dm` but drew 0 (that settings file selects the WebGPU path); a
1500-turn run with the 0.749 settings exited 0 with `draws=6298 clears=3081` at
viewport `0,0,1366,699`. Rendering is exercised; no live mouse/pen measurement
exists yet. See
[`docs/IMPORTS.md`](docs/IMPORTS.md#pointer-source-tracking-one-real-divergence).

### O3 dispatch had to name the 0.749 branch (resolved 2026-12-05)

Added 2026-12-03. The live client is `0.749.0.7491426` /
`version-aef21dbbee1e453e` (the version endpoint returned this on 2026-12-03),
and that is what the local `engine/aef21dbb` branch pins and what `build-749`
links (`WC.h` 290,078 B / `5f58ea91…`). At the time, the default branch still
pinned the older `version-1ef59424f70d4932`, so a `workflow_dispatch` without
`--ref` checked it out and targeted the **1ef** Release: run `47144121872`
(2026-12-03T15:54:05Z) logged `TAG: version-1ef59424f70d4932` and skipped both
platform jobs in 16 s with `engine-linux-x64-static-o3.tar.zst is already
published`. The 0.749 Release then had five assets — O0 for linux/macos/windows,
`generated-c.tar.zst`, `simde-v0.8.2.tar.gz` — and no O3 asset. The correct
command is
`gh workflow run build-engine.yml --ref engine/aef21dbb -f opt=O3 -f publish=true -f force=true -f platforms=all`;
run `47145531396` started on that ref at 2026-12-03T16:01:07Z. Its macOS leg
was cancelled before starting (`The job was not acquired by Runner of type
hosted even after multiple attempts`, a capacity incident). The default branch
was fast-forwarded to this work and renamed `main` on 2026-12-05, so `--ref`
is no longer required.

### The host's engine never makes an HTTP request of its own

The browser's engine does: its join is an `em-pthread` worker's `POST` to
`https://gamejoin.roblox.com/v1/join-game` (see the join trace above). The
host's own run makes no such call. On 2026-12-03 a 300-turn trace with
`WEBLOX_IMPORT_COVERAGE=1` and the prejoin join data recorded **52** engine
imports. The engine calls
`emscripten_websocket_new` for
`wss://realtime-signalr.roblox.com/userhub/?id=` (error 22: the `id` is empty)
and the UI/audio/GPU/keyboard groups, but never `rbx_wasm_rna_connect_js`,
`js_web_client_start_webtransport_probe`,
`js_web_client_take_webtransport_probe_result`,
`js_web_client_ms_since_navigation`, `js_fetch_file`,
`emscripten_start_fetch`, `emscripten_fetch` or any other `…_fetch_*`. The
only `[http]` line in the run is the host's own `gamejoin` POST. So the engine
does not fetch `/v1/join-game`, does not run the WebTransport probe, and never
reaches `GameJoinV2` / `NetworkClient:Create`. See `docs/IMPORTS.md` for the
full list and `docs/JOIN.md` for what is still missing.

### A joined browser client calls 135 imports, and not `connect_js`

Added 2026-12-03. The live page's engine on a successful join (place 1818,
Chrome 158, WebGPU device, `Engine channel set to "production"`, title
"Crossroads") recorded **330 unique import names, 135 called**; the loader
passes one object as both `env` and `wasi_snapshot_preview1`, so the harness
counts each twice (660 entries). Tops: `clock_time_get` 2,201,536,
`emscripten_get_now` 1,956,688, `wgpuRenderPassEncoderSetBindGroup`
1,157,748, `emscripten_sample_gamepad_data` 1,084,932,
`wgpuRenderPassEncoderDrawIndexed` 565,984, `wgpuRenderPassEncoderDraw`
51,434, and 46,490 each for `wgpuCommandEncoderBeginRenderPass` and
`wgpuRenderPassEncoderEnd`; the page fetched `shaders/shaders_webgpu.pack`.
`rbx_wasm_rna_connect_js`, `js_web_client_start_webtransport_probe`,
`js_web_client_take_webtransport_probe_result` and `emscripten_start_fetch`
are each called **0** times, while `emscripten_websocket_new` is called 4
times and the page realm opened two
`wss://realtime-signalr.roblox.com/userhub/?id=` sockets **with an empty
`id`** and no `WebTransport` (in that realm: WebTransport is a worker's, see
the join trace). So the empty id is not fatal, and the import
this host treats as the join starter is not the one a real client uses. The
engine's own HTTP is issued from an `em-pthread` worker realm, so it is not
among the page's `fetch()` calls (47 in this run, 66 in the traced one; the
join is a worker's `POST`, see the join trace above); export counts
are unmeasured because all 85 exports are non-configurable. See
[`docs/IMPORTS.md`](docs/IMPORTS.md#a-joined-browser-client-135-of-330-imports-no-connect_js).

### The engine is given the page's launch parameters and still does not join

Measured 2026-12-03 with the 0.749 settings blob and place 1818. The host makes
the page's calls in the page's order: `set_place_id`, then
`set_launch_params({"userId":"2477467842","placeId":"1818"})`, then
`set_authenticated_user_id`, then the browser tracker id from the `browserid`
cookie when one exists. The run prints
`[prep] launch params {"userId":"2477467842","placeId":"1818"}` and
`[prep] browser tracker id absent` (this cookie jar has no
`RBXEventTrackerV2` cookie), and injects the Join.ashx strings under both key
spellings, but still never logs `GameJoinV2` or `NetworkClient:Create`; the
loading screen still sits on `Waiting for an available server`. The engine asks
`read_host_info_*` for 18 startup keys (`osName`, `browserVersion`,
`gpuRenderer`, `screenWidthPx`, …) and none for join data, so the missing
input is not a settings key — the join task is never started. See
`docs/JOIN.md`.

### 0.749 O0 live run: DM initializes, transport still absent

Measured 2026-12-02 on Linux x64 with the then-pinned 0.749 O0 archive
(`914990cc…`), live settings, place 1818. `gamejoin` returned HTTP 200 with a
4,639 B `joinScript` and a 1,490 B `joinScriptUrl`; the host injects the join
keys (both spellings) and `JoinScriptUrl`/`joinScriptUrl`, and passes the
page's launch parameters and browser tracker id, but the engine makes **no HTTP
request** of its own for that URL (the only `[http]` line is the host's
gamejoin POST).
The run reaches `join: initialized dm`, `replaceDataModel (window = 0x0)`,
`start dataModel`, `setStage: UGCGame` and `submitStartGameTask: scrips are
loaded`. `No DM yet` and `scheduleRender: No data model. Bind workspace now...`
are each logged **once**; the render job then runs (191 draws, 124 clears,
118 turns in 60 s) and the frame is still black. `rbx_wasm_rna_connect_js` is
never called; `[wt]` prints only the startup ALPN line. A 2026-12-03 run with
the 0.749 settings blob (`/tmp/wc-settings-749.json`, 1,440,304 B) reached the
same state in **1500 turns**: `draws=6298 clears=3081`, viewport
`0,0,1366,699`, exit 0. PPM captures at turns 500 and 1000 were 1366x699 and
**100% zero** (one unique byte value), byte-identical to each other. See
`docs/JOIN.md` and `docs/RENDERING.md`.

`set_authenticated_user_id(<joinScript UserId>)` is accepted (`-> ok`) but does
not change the transport. `set_launch_params` is **not** a join channel:
`WasmPlayer.js` only passes it for a deep-link `launchJson` (`userId`,
`launchData`, `gameInstanceId`, …). Supplying the join payload there opened
`wss://realtime-signalr.roblox.com/userhub/?id=` with an empty id, then curl
reported `[ws] error 22` and SignalR timed out; the same empty-id attempt also
happens without that call, so the host does not use it for normal joins. No
SignalR `negotiate` request appears in `[http]`.

### First all-platform 0.749 O0 host package

`build-host` run `46943940266` (2026-12-02, `engine_mode=prebuilt`,
`engine_opt=O0`, commit `48cf51c`) passed all three package jobs: linux 6m 00s,
windows 6m 07s, macOS 5m 55s. Artifacts: `host-linux-x64` 139,678,989 B,
`host-macos-arm64` 153,011,804 B, `host-windows-x64` 161,903,443 B. Each job
completed `Configure`, `Build`, `Test`, `Install`, `Package` and `Check the
installed package`; this is the first successful all-platform host package on
0.749.

### Friend fork comparison (`~/WEBBLOX`)

The local `~/WEBBLOX` tree is a read-only prior-art fork, not part of this
repository. Its `docs/WINDOWS.md` records that its host stops at
`replaceDataModel (stage:0, window = 0x0)` with `WebPlayGameLaunch
joinScriptUrl is empty`, and its source/disassembly walk found no solved DM or
transport connect. This host now reaches `join: initialized dm` and a running
render job on 0.749, so it is ahead of that fork's documented state. Do not
edit `~/WEBBLOX` as part of this repo.

### Asset base is generated from the pin

The prebuilt host used to hardcode the `1ef` asset base, so 0.749 asked the CDN
for `version-1ef…` fonts and shaders. `CMakeLists.txt` now passes
`PIN_WASM_VERSION` as `WEBLOX_ASSET_VERSION`, and `src/vfs.c` builds
`https://setup.rbxcdn.com/webclient/<pin>/` from it. The 0.749 run loads its
fonts and `shaders_glsles3_web.pack` from the `aef21dbbee1e453e` base.

### Live client builds (2026-12-02)

The public Web Play beta rolled a new build. It is **not** the pin yet:

| Field | `1ef` (pin) | `aef21dbbee1e453e` (live beta) |
| --- | --- | --- |
| client version | 0.748.0.7481526 | 0.749.0.7491426 |
| `WebClient.wasm` | 102,268,042 B, SHA-256 `be370a44…` | **104,059,139 B**, SHA-256 `89741c54a…` |
| `WebClient.js` | 165,774 B | **171,077 B**, SHA-256 `c09b2ddb0…` |
| fetched | — | 2026-12-02, HTTP 200 from `setup.rbxcdn.com/webclient/` |

The beta `WebClient.js` constructs the browser's native
`new WebTransport(url, {allowPooling:false, …})`; it contains no
`sec-webtransport` or `draft0x` literal. The draft is therefore chosen by
Chrome's QUICHE, which still offers only `kDraft02` in
`net/quic/dedicated_web_transport_http3_client.cc` (draft-07 is behind
`kEnableWebTransportDraft07`). The beta wasm still contains
`SurfaceController::RenderJob::stepDataModelJob: No DM yet. Continue...` and
`updateWindowHandle(%p) unimplemented`, plus the new
`WASM WebTransport requires ConnectConfiguration::gameFqdn`. A 0.749 rebuild
was required to run that engine. Measured on 0.749 O0 (2026-12-02), the render
job does start after one `No DM`/`Bind workspace`; the remaining blocker is the
transport connect, not the render-job handoff. See `docs/ENGINE.md` and
`docs/JOIN.md`.

### Gamejoin user agent and draft negotiation (2026-12-02)

`gamejoin` binds the WebTransport route to the `rbx-user-agent` value. Measured
against `/v1/join-game` with a Chrome UA and a fresh join:

| `rbx-user-agent` | Result |
| --- | --- |
| `Roblox/Web` | `status=2`, real `gameFqdn` for places 1818, 189707 and 920587237 |
| `Roblox/Darwin`, `Roblox/WinInet` | `status=2`, `gameFqdn=null` |
| `Roblox/WebBrowser` | `status=2`, `gameFqdn=null` |
| absent | `status=12`, `Unable to join Game 211` |

The host now sends `Roblox/Web` and preserves the server-allocated fqdn. The
public-beta gate is separate: `guac-v2/v1/playtest-access/1818` and `/189707`
both returned **HTTP 200 `{"hasAccess":false}`** for this account, so the "Play
in browser" button is account/server-gated, not just UA-gated.

Draft is **not enforced by qdmux at CONNECT**. With a fresh join and
`:protocol webtransport`, `origin: https://<fqdn>` and the old probe
`user-agent: Roblox/WinInet` on `/wt?X-Rbx-Capabilities=<caps>` (the host now
sends its global browser UA):

| Client SETTINGS | Request draft header | Response |
| --- | --- | --- |
| draft-02 `0x2b603742=1` | `sec-webtransport-http3-draft02: 1` | `:status 200` |
| draft-07 `0xc671706a=1` | none | `:status 200` |
| no WebTransport SETTINGS | `sec-webtransport-http3-draft02: 1` | `:status 200` |

`/wt?cap=<caps>` is **400**, so the path is parsed; the draft is not. Chrome
still offers only `kDraft02`, so the beta's native `WebTransport` and this host
use draft-02. The IETF latest (draft-17) is not shipped in Chrome, so it is not
what the beta exercises. Details and the pluto cross-check:
[`docs/JOIN.md`](docs/JOIN.md).

### Build cost (O3, GitHub-hosted runners)

| Leg | Runner | Duration |
| --- | --- | --- |
| macos-arm64 | `macos-latest` (3 vCPU M1) | 78 m 39 s |
| linux-x64 | `ubuntu-latest` (4 vCPU) | 91 m 31 s |
| windows-x64 | `windows-latest` (4 vCPU) | 118 m 40 s |
| total wall clock | 3 runners in parallel | 118 m 53 s |

Those are the **serial** numbers (one clang at a time), kept as the baseline.
The compile loop is now parallel: the first parallel O3 run (`46337305984`, old
`f807` bundle) measured **53 m 16 s** on linux-x64, **53 m 03 s** on
macos-arm64 and **1 h 05 m 54 s** on windows-x64 — total wall clock
**65 m 54 s**. The parallel O0 run took **21 m 06 s**.

The `1ef` O3 run (`46357319020`) is far slower for the same 32 TUs:

| Leg | `f807` (46337305984) | `1ef` (46357319020) | Ratio |
| --- | --- | --- | --- |
| macos-arm64 | 53 m 03 s | **4 h 11 m 02 s** | 4.7x |
| linux-x64 | 53 m 16 s | **2 h 25 m 08 s** | 2.7x |
| windows-x64 | 1 h 05 m 54 s | **1 h 17 m 20 s** | 1.2x |
| total wall clock | 65 m 54 s | **4 h 11 m 13 s** | 3.8x |

The follow-up O3 re-measurement (`188dd81`, run `46497731647`, same 32 TUs)
recorded per-TU time: **1 h 38 m 13 s** on linux-x64, **1 h 27 m 24 s** on
windows-x64 and **5 h 02 m 41 s** on macos-arm64, which also queued **10 m 03 s**
for a runner. Summed per-TU compile time over the 35 objects is **27,789 s** on
macOS against **10,393 s** on Linux and **9,109 s** on Windows — 2.7x/3.1x for
identical sources, spread across most units (1.2x-3.7x; `WC_0.c` alone is 3.1x
Linux). Those are summed wall times under concurrency, not CPU time, but the
occupancy matches (27,789 s over a 5 h 03 m leg at 3 jobs is 51%; Linux's
10,393 s over 1 h 38 m at 4 jobs is 44%), so macOS is not merely descheduled.
The gap is in the macOS toolchain or runner, not the input. `WC_0.c` is
3.56 M lines, but the suspect is one function: `__wasm_call_ctors` is 1,217,150
lines and runs once at instantiation; `init_globals` is 17 lines, and the 745k
lines earlier attributed to it are data-segment byte arrays. That TU's O3/O0
ratio is 23.5x against 4.7x for the whole build — but the one function is not
where most of it goes: taking `__wasm_call_ctors` out of the optimiser removed
only 22.6% of `WC_0.c`'s O3 compile time (measured, see
[below](#opt-level-on-wc_0c-226-from-the-surgical-fix-25x-from-the-whole-tu)).
The other ~154k functions and 94,443 `wrap_*` thunks in that TU are the bulk.
The macOS job used Apple clang 21.0.0
while Linux and Windows used upstream clang 21.1.8 and 20.1.8 and compiled
`WC_0` in 4,084 s and 3,651 s against 12,832 s. Build speed is active again.
The 20-minute `WC_30` screen on one Mac was preempted by the 6 h cancellation:
the leg now runs the full build with Homebrew LLVM 18.1.8, which separates
compiler from runner on the real workload. See
[`docs/ENGINE.md`](docs/ENGINE.md#build-cost).

The **O0** run for `1ef` (46494254684, commit `7d7dc20`) now records per-TU
time and size. A rerun skips the compile entirely when the target asset is
already published, and `publish=false` measures without replacing a pin. Linux measured **17 m 05 s** and Windows **16 m 55 s**;
`WC_0.c` was the slowest unit at **174 s** (Linux) and **158 s** (Windows), and
four-job Linux spent 2,231 CPU-seconds on 35 objects. With four jobs the floor
is `max(174, 2231/4 ≈ 558)`, so **O0 is balanced, not one-TU-bound**. macOS was
cancelled at 15 m 01 s before any step — the runner-acquisition failure already
documented below, not a compile result. The O3 run keeps the same artifact
(`timings-<platform>`, `<seconds> <bytes> <file>`), which is the measurement the
4 h 11 m anomaly needs.

For contrast, the **host** gate is fast. On the commit that added the pinned
generator and the fsindex (run 46494254551 for Linux/Windows, 46494254674 for
macOS), the jobs measured **1 m 17 s** on `ubuntu-latest`, **3 m 21 s** on
`windows-latest` and **1 m 29 s** on `macos-latest`. Only the engine build is
slow.

`wamrc` (WAMR's AOT compiler) would skip the 2.3 GB C compile, but it is not a
drop-in: its object output needs the WAMR runtime and native import
registration, and its documented SIMD support is x86-64-only, so it cannot
replace the macOS ARM64 leg. Codegen time on this module is unmeasured. See
[`docs/ENGINE-PRIOR-ART.md`](docs/ENGINE-PRIOR-ART.md).

### Engine startup and frame time are measured

`src/main.c` prints `BENCH` lines: `startup_ms`, `preinit_ms` and
`instantiate_ms` on every run, so `ctest` records the engine-dependent part on
all three `host-smoke` legs; `ctors_ms`, `prepare_ms`, `first_frame_ms`,
`loop_ms`, `frame_us` and `turns` are added by a run of the main loop.

**`WEBLOX_RUN_MS` alone cannot compare two engine builds**, for two measured
reasons. `frame_us` is `loop_ns / turns` and the loop contains
`SDL_GL_SwapWindow`; `window_sdl.c` requests vsync with
`SDL_GL_SetSwapInterval(1)` at window creation, so a turn can be paced by the
display instead of the engine — two runs of the same host and engine recorded
`frame_us` 84,461 and 29,820. The duration is also only a lower bound, because
the deadline is tested between frames: a 3,000 ms budget lasted 5,912 ms.

Use `WEBLOX_RUN_TURNS` instead. A fixed turn count is the same workload on both
sides, and `WEBLOX_WARMUP_TURNS` discards the first turns so shader compilation
and allocator warmup stay out of the sample. A timed run then reports the loop
by phase:

| Field | Interval |
| --- | --- |
| `engine_us_median`, `engine_us_p95` | `weblox_deferred_pump`: the rAF turn and deferred callbacks |
| `host_us_median` | SDL event pump, HTTP pump, WebTransport pump |
| `present_us_median` | `SDL_GL_SwapWindow` |
| `samples` | turns recorded after warmup (capped at 200,000) |

`frame_us` is kept for continuity, but `engine_us_median` is the number to
compare: it excludes the swap and the event pump.

Measured on the same box, 600 turns with 60 warm-up, three interleaved runs:
`present_us_median=50,2xx`, `engine_us_median=70-78`, `host_us_median=34-38`.
A turn is 55 ms because the swap waits on the display; the engine phase is 0.1%
of it. That is the whole reason `frame_us` could not compare two engines.

### Opt level on `WC_0.c`: 22.6% from the surgical fix, 25x from the whole TU

The question was whether the one giant function can be demoted on its own.
Measured on this 8-core box, same clang 19.1.7, same session, same `-O3`:

| `WC_0.c` build | Wall | vs all-O3 |
| --- | --- | --- |
| generated, O3 | 5,855 s | — |
| `#pragma clang optimize off` around `__wasm_call_ctors` | 4,531 s | 1.29x, 22.6% less |
| whole TU at O0 | 231 s | 25.3x |

The pragma was verified in the emitted IR (`noinline nounwind optnone` on the
wrapped function, O3 on its neighbours) and the overlay was confirmed in the
running process, so this is not a missed redirect. The giant function is
therefore only ~23% of `WC_0.c`'s O3 bill; the other ~154k functions and 94,443
`wrap_*` thunks are the rest, and only a whole TU at O0 collects it.

These times are swap-affected (7.8 GB of RAM, 19 GB of swap, 4.85 GB resident
for the O3 compile) and are not comparable to the runner table above. That the
local build is the same code is checkable: the pinned archive's `WC_0.o` is
66,612,528 B and the local O3 object is 66,661,552 B, 0.07% apart on a
different clang version.

On the runners the same demotion is a **2.2x-2.9x** build win, not 25x: with
`WC_0.c` at O0 and the other 31 units at O3, linux-x64 took **43 m 59 s**
(1 h 38 m 13 s at all-O3) and windows-x64 **29 m 56 s** (1 h 27 m 24 s). Run
`46713292685`, `build-engine` with `opt=O3 wc0_opt=O0 publish=false`; macOS was
not dispatched. `WC_0.c` itself was 206 s and 193 s, and the slowest remaining
unit is `WC_18.c` at 405 s, so the leg is no longer one-unit-bound. Details in
[`docs/ENGINE.md`](docs/ENGINE.md#an-opt-level-escape-for-the-one-giant-function).

**Runtime does not object to O0.** Three interleaved 600-turn runs per build,
the pinned archive with only `WC_0.o` swapped, so every other object is
byte-identical:

| `WC_0.c` | `engine_us_median` | `engine_us_p95` | `ctors_ms` |
| --- | --- | --- | --- |
| O3 | 70, 72, 71 | 173, 187, 173 | 51-70 |
| pragma | 78, 75, 73 | 255, 208, 232 | 54-68 |
| O0 | 76, 75, 70 | 185, 199, 154 | 58-70 |

`ctors_ms` is higher here than the 45 ms above because these hybrid binaries
are 369-416 MB against the pinned executable's 296 MB; the extra is page faults
on first touch, which is also why 180-260 ms outliers appear on every build.

O0 costs about **4 us per engine turn** (+5.6% on a 71 us median) and does not
slow start-up: `ctors_ms` stays 51-70 ms on all three, with 180-260 ms outliers
that are cold page-cache faults and appear on every build. But this workload is
0.1% engine — the swap is 50.2 ms of a 55 ms turn — so the harness can neither
show nor exclude a player-visible difference: it is not a rendered scene.
Settling that needs a visible window with a real frame, and the archives for it
are cheap to produce once a build-machine run is authorized.

First sample, 8-core x86-64 dev box, pinned `engine-linux-x64-static-o3.tar.zst`
(`WC.h` = `d44188d6…`), SDL3 3.2.10: `startup_ms=223` (210 host, 12 engine),
`ctors_ms=45`, `first_frame_ms=3`.

That makes an opt-level escape on `__wasm_call_ctors` measurable from both
sides: it runs once and costs 45 ms at O3, and the build-side method (O0/O1/O2
on that one function against all-O3) is in
[`docs/ENGINE.md`](docs/ENGINE.md#an-opt-level-escape-for-the-one-giant-function).

**The 0.749 O0 archives are now a valid half of that comparison; the 1ef ones
are not.** The 1ef `-o0` assets carry `include/WC.h` 233,354 B / 4,366 lines /
`112c40e4…` — the retired `f807` module — while 1ef's pinned header is
288,369 B / `d44188d6…`. The 0.749 O0 set was published on 2026-12-02 (run
`46934440397`; all rebuilt 2026-12-04, run `47441818668`) and its header is
290,078 B / `5f58ea91…`, exactly
`WC_H_SHA256`, so it is the same module as the pinned generated C. An O0-vs-O3
timing on 0.749 uses the published O3 archive on any of the three platforms.
macOS's O3 archive appeared on 2026-12-05, but no A/B has been measured there;
the only measured fair comparison is still `prebuilt -DWEBLOX_ENGINE_OPT=O0`
against `source -DWEBLOX_ENGINE_OPT=O0` on the same host objects.

### The host is now a package

`cmake --install` produces the host half of `docs/RELEASE.md`: everything
except `main.c` is `libwebloxhost.a`, with the generated import stubs and
yyjson compiled in, plus headers, `weblox.pc` and `meta.json`. The engine stays
a separate package in the same prefix.

Measured on this Linux x86-64 box (GNU 14.2.0, CMake 3.31.6, Release, pinned
0.749 O3 archive): `libwebloxhost.a` is **995,822 B**, and the install tree is
**27 files** — `bin/weblox`, `include/wasm-rt*.h` (2), `include/weblox/*.h`
(19), `lib/libwebloxhost.a`, `lib/libwebgpu_dawn.so`,
`lib/pkgconfig/weblox.pc`, and `share/weblox/{meta.json,data/meta.json}`. The
engine archive and `WC.h` are not in it. The packaged SDK tarball is
5,291,852 B with `zstd -19` in CI run `47535516860` (`5,305,247 B` locally).

`weblox.pc` is exercised, not printed. A consumer that includes
`<weblox/prepare.h>` and links with only the installed headers, the `.pc` and
the two archives builds and runs: **366,897,576 B**, no dynamic dependency on
the engine. `pkg-config --modversion weblox` reports `0.1.0`.

Three link-order facts came out of making that work, and each one was a
failing link first:

- **The host archive must be scanned after the force-loaded engine archive.**
  The engine's unresolved `w2c_env_*` imports are what pull the host's import
  implementations and stubs out of `libwebloxhost.a`. With the host first they
  stay undefined (opfs, http and every stub).
- **`-lm` must follow the engine archive.** With `--as-needed` a libm seen
  earlier is dropped before `WC_0.o`'s `floorf` is reached.
- **`weblox_instance` had to move from `main.c` to `src/mem.c`.** The archive
  references it; a consumer must not have to define a global the library owns.
  The first consumer link failed on exactly that symbol.

The `.pc` names only the backends that configure actually linked — the first
version advertised ngtcp2 without OpenSSL and failed on `SSL_CTX_free`, then
`ngtcp2_crypto_ossl_free`.

`.github/workflows/build-host.yml` packages the SDK as
`host-<platform>.tar.zst` and the runnable host as
`weblox-<platform>.tar.zst` (no zip). A `workflow_dispatch` with
`publish=true` attaches both per platform to the engine tag; a dispatch without
it only uploads workflow artifacts. Run `46741730868` (`027341d`) recorded the pre-Dawn
package: host tarballs **236,507 B** (linux), **249,707 B** (windows) and
**225,832 B** (macOS); binary tarballs 98.9 MB, 100.5 MB and 131.8 MB. The
Dawn/GUI bundle is larger; run `47535516860` measured it at 139,285,135 B
(linux), 147,413,472 B (windows) and 130,173,567 B (macOS) on `tar.zst`.

Getting three legs green caught three packaging bugs: tarring the whole install
prefix packed the 369 MB binary into the host tarball (99 MB instead of 236 KB);
curl's own `install()` rules drop `libcurl.so` into the prefix when curl is
built from source, and it was tarred with it; and Windows names the archive
`webloxhost.lib`, so `libwebloxhost.*` matched nothing. The workflow now copies
named paths. Details and the open items are in
[`docs/HOST-PARITY.md`](docs/HOST-PARITY.md#the-host-package).

The Dawn bundle added three more packaging bugs. FetchContent's curl inherited
`BUILD_SHARED_LIBS=ON` and left a `libcurl.so.4` the bundle did not ship (now
forced `OFF`). `ldd` printed Dawn's absolute path while the bundle path was
relative, so the same-file guard missed and `cp` aborted the Linux leg. And
`install_name_tool` invalidated the arm64 signature, so macOS packaging now
re-signs and verifies the binary and dylib. The Windows SDK also silently
omitted the three Dawn runtime DLLs, which install to `bin/` while the import
library is in `lib/`, and the exe plus Dawn need four VC++ runtime DLLs; both
sets are now in the bundle (`338,199 B` SDK before, `9,997,260 B` after).

### macOS links 370 MB of arm64 text through a thunk budget

`__TEXT` is `0x16ab0000` (380,043,264 B) and `__text` is `0x16147848`
(370,444,360 B), past arm64's ±128 MB `b`/`bl` reach. Apple's ld-prime fails
outright (`fixup error (kind=arm64_b26)` at `_main`+0x34, displacement
370,445,196 — run 46439081510) and refuses to insert thunks. `ld64.lld` does
insert them, but 100 and 32768 both failed with `createThunk: FIXME: thunk
range overrun` (runs 46448289779, 46474528579).

The reserve is the lever, and it must be sized from the input, not from LLD's
default of 256. In LLVM 23.1.6 `--slop_scale` is not padding: it is only the
reserve compared with the next input section's end in
`TextOutputSection::finalize`, while `createThunk` appends to the section end
and aborts once that end is 128 MB past the call site. The largest input
section in the pinned archive is **27,242,984 B**, so 32768 × 12 B = 393 KB
could never cover that step. **4,000,000 × 12 B = 48 MB** links and the smoke
test passes: `1/1 smoke` in 2.84 s, job 3 m 42 s (run 46476201055).

A macOS link attempt is minutes, not the 4 h engine build: that leg downloads
the pinned archive and only links.

**The queue is the expensive part, not the link.** Run 46448289779 was created
at 15:15:54 and its macOS job did not start until 15:41:33 — **25 m 39 s of
`macos-latest` queueing** for a 2 m 19 s link. Optimising the link is not where
the time goes. Details and the open measurement in
[`docs/ENGINE.md`](docs/ENGINE.md#linking-on-macos).

**A macOS job that never gets a runner is cancelled at 15 m 00 s and drags the
run down with it — but that was an outage, not the matrix.** In run 46462624951
the macOS job (`142002685353`) was queued at 16:30:16, never acquired a runner
(`runner_name` empty, zero steps) and was cancelled at 16:45:16; the run
concluded `failure` even though Linux (1 m 41 s) and Windows (3 m 57 s) had
passed. That is the scheduler's 15-minute assignment timeout under a capacity
incident (2026-11-02…05; `actions/runner#4833`, community #211885), and it hit
arm64 and Intel labels alike. Splitting the leg into `host-smoke-macos.yml` did
not prevent the red run, only relocated it, so the split was removed: a
three-leg probe on 2026-11-30 23:09Z (run `46533923261`) acquired ubuntu,
windows and macos runners within a second and passed. The merged matrix then ran
on the push of `a373789` itself (run `46539471592`): ubuntu **1 m 16 s**, macOS
**1 m 47 s**, windows **3 m 45 s**, all green, 3 m 49 s wall clock; in that run
macOS finished before Windows. See
[`docs/CI.md`](docs/CI.md#macos-runner-acquisition).

### `1ef` changed one import signature

`rbx_wasm_rna_connect_js` gained a 14th argument at the end; `f807` passed 13.
`WebClient.js` (`ja`) shows the order is `id, url, certHashes[], count,
receiveDataPtr, receiveHeadPtr, receiveTailPtr, receiveSlotSize,
receiveSlotCount`, then four flags (stream-error reporting, `fixConnOwnership`,
a datagram writable-compat mode, handshake reporting), then the new argument,
which the JS passes to `setInterval(statsPoll, ms)` as a stats poll period. The
host uses the first nine and ignores the flags and the interval, since its
transport is native.

A mechanical arity comparison of all **336** `w2c_env_*` declarations in the
shipped `WC.h` against the **209** the host defines reports this as the only
mismatch. It failed all three legs of `host-smoke` 46436190888 with
`conflicting types for 'w2c_env_rbx_wasm_rna_connect_js'`; the host signature
now matches, and `docs/ENGINE-UPDATE.md` has the check as a checklist item.

### Engine generation is measured

WABT 1.0.42 plus `tools/patches/0001..0003` generated the published `1ef`
bundle in **93 s** on the build machine: 32 `WC_*.c`, ~2.3 GB; `WC.h` 288,369 B; `WC-impl.h` 8,596,155 B. It
has **342 imports, 336 declared, 0 missing**, and `WC_16.c` (52 MB) compiles
with clang in **18 s, 0 errors**. The pinned O3 archives are now the `1ef`
bundle: linux 96,054,944 B, macos 146,919,770 B, windows 101,579,008 B, and the
linux archive's `include/WC.h` hashes to the pinned `d44188d6…`. That header
check is what proves an archive is the `1ef` build and not a stale upload. See
`docs/ENGINE-PRIOR-ART.md`.

### The asset list is `WebClient.fsindex.txt`, not `data/meta.json`

The `1ef` deployment serves **no** `data/meta.json` (403 at the CDN root and
under `data/`). The page loads this instead:

```
https://setup.rbxcdn.com/webclient/version-1ef59424f70d4932-RobloxWebClient/WebClient.fsindex.txt
```

HTTP **200**, **56,239 B**, SHA-256
`8c3b185cddafd21d556105829aac1b04eef1d68ca09172bf5c599293fe14ab93`, header
`rbxfsindex 1`; `WasmPlayer.js` hands it to `rbx_fs_load_index`.

It is a prefix-compressed list, so the host converts it to the flat
`[{"path","size"}]` array `vfs.c` registers
(`tools/fsindex_to_meta.py`). Measured: **2,913 assets, 129,098,078 B total**,
against 2,869 entries in the stale `v3-wasm2c/data/meta.json`. Only **6 sizes
changed**, but one was fatal:
`/ExtraContent/models/InExperience/InExperience.rbxm` was **14,812,602** and
`1ef` serves **15,401,092** — exactly the `want=14812602` in
`No verified patch could be loaded`. The stale duplicate `/models/...` paths
are gone from the index, and `vfs.c` now preloads the `/ExtraContent/...`
paths.

With the regenerated list the host boots: `[vfs] meta=data/meta.json`,
`[vfs] registered 2913 asset paths`, `bootstrap ok`, `[prep] failures=0`, and a
4,000 ms run reaches `stage:UGCGame` and `LIFECYCLE ugcGameLuaWillStart`
(49,959 turns).

### The generator is built from the pinned WABT tarball

`tools/wasm2c/` is a separate CMake project. FetchContent downloads the
**WABT 1.0.42 release tarball** (`wabt-1.0.42.tar.xz`, 7,568,944 B, SHA-256
`a76cda3c…` — already the `deps/wabt/` pin; GitHub's codeload tag archive is a
different file and hash), applies `tools/patches/*.patch` through
`PATCH_COMMAND`, and builds only the `wasm2c` target.

Measured on this Linux x86-64 machine: generator build **39 s**, translation
**47 s**, 32 TUs, ~2.3 GB, and the generated `WC.h` hashes to
`d44188d60b9ecf829fbf96209e7b40f47fd48de449ea5c75e97f3d04210b9f80` —
**byte-identical to the pinned header**. That equality is the proof that the
FetchContent path and the published bundle come from the same generator
invocation.

`generate-c.yml` repeats it in CI when `generated-c.tar.zst` is missing. It
runs the same `tools/gen_engine.sh`, then fails unless `WC.h` matches
`WC_H_SHA256` **and** the compressed bundle matches `GENERATED_C_SHA256`.
`build-engine.yml` calls it as a `needs:` job; the unpinned
`ci-local-wasm2c-generated` fallback is gone. The per-TU compile timings are
uploaded as `timings-<platform>` so the next client bump can answer "which TU
is the floor" without a second 4 h run.

### Upstream

Two draft PRs carry the generated-C fixes to WABT `main`:

- [WebAssembly/wabt#2925](https://github.com/WebAssembly/wabt/pull/2925) —
  `memory.atomic.wait32/wait64/notify`, the shared-memory `_default32` suffix
  fix, and the embedder contract in `wasm2c/README.md`. Verified on the port:
  the same module translates with 2 `wasm_rt_atomic_wait32` and 3
  `wasm_rt_atomic_notify` call sites, and the generated `WC.h` is still
  `d44188d6…`.
- [WebAssembly/wabt#2926](https://github.com/WebAssembly/wabt/pull/2926) —
  SIMD loads/stores on shared memories. Lane, splat and zero emitters now go
  through `GetMemoryAPIString`, and the SIMD template defines `*_shared`
  helpers (plain copies; wasm SIMD accesses are not atomic). Verified with a
  `(memory 1 1 shared)` module: the six `v128` access forms compile with **0
  undefined `v128_*` symbols** and return the expected lanes. Unshared SIMD
  codegen is unchanged.

`main` still cannot translate `1ef`: it aborts in the shared `UNIMPLEMENTED`
case for `AtomicWait` / `AtomicNotify` / `CallRef` / `ReturnCallRef`
(`src/c-writer.cc:4429` at `2cefeba`, measured 2026-11-30). #2925 covers
wait/notify, so it is necessary but may not be sufficient. Until those land,
the pinned WABT 1.0.42 plus `tools/patches/0001..0003` is the only generator
that produces `1ef`, which is why the FetchContent generator, not a fork, is
the build input.

### Engine size and symbol surface

- generated C: 32 files, ~2.3 GB on disk, 154,550 functions
- `engine-linux-x64.so`: 312,664,848 bytes, 169,886 `w2c_WebClient_f*`,
  31 `wasm_rt_*`, 7 `wasm2c_WebClient_*` exports
- linux-x64 O3 static executable: **296,473,616 bytes** on the `1ef` archive
  (O0 was 962 MB), no engine dependency, smoke passes; on the 0.749 archives
  the same host measures **375,194,368 B** (O3, `build-o3`) and
  **984,010,672 B** (O0, `build-749`)
- **Windows cannot export all of them.** PE caps exports at 65,535 and
  `lld-link` enforces it (`too many exported symbols`). Windows needs a curated
  list — `WC.h` API + `wasm_rt_*` + the hooks the host actually calls.

### The old bundle omitted WebGPU; the new generation does not

Measured on the retired `f807` build:

- `WebClient.wasm`: 342 import entries — 336 from `env` (335 functions +
  memory) and 6 from `wasi_snapshot_preview1`. Of the env functions, **59 are
  GPU-named** (`wgpu*`, `emwgpu*`, `emscripten_webgpu_get_device`,
  `getWebGpuTimestampInterval`) and **103 are `gl*`**.
- `WebClient.js`: the `env` object has 343 keys — 335 env functions + `memory`
  + 7 WASI functions — with the same **59 GPU** and **103 GL** names. The JS
  therefore matches the wasm exactly; a grep over the whole file reports more
  because it also counts wasm exports and helpers.
- The old pinned `WC.h`: **0** GPU names and 273 unique `w2c_env_*` function
  names (`memory` excluded; one name, `instance`, is not a wasm import). Of the
  wasm's 335 env functions, 272 match after undoing wasm2c's `0x5F` mangling.
  **63 are missing**: the 61-import WebGPU surface (59 GPU-named imports plus
  `presentBrowserFrame` and `applyPendingBrowserCanvasResize`) and two newer
  web-client hooks, `js_web_client_ms_since_navigation` and
  `js_web_client_wasm_cache_state`.

So the client is built with both renderers and selects at runtime
(`preinitializedWebGPUDevice`). The retired `f807` bundle had the whole WebGPU
surface stripped and predated two client hooks; the pinned `1ef` bundle does
not. **The host now implements that surface.** All 110 imports that used to be
generated stubs have definitions: 57 `wgpu*`/`emwgpu*` names route through
`webgpu_dispatch()` (the two scalar GPU hooks are in the misc file), plus 12
text-input, 9 WebSocket (libcurl), 4 time/zone and 28 assorted names. The pinned header regenerates **0** stubs. Dawn handle
translation is still partial: without a JS object-handle table only the calls
the facade recognises do real work; the rest log once and return 0. See
`docs/IMPORTS.md`.
Measurement: `python3 tools/gen_stubs.py build-static/engine/include/WC.h
build-static/implemented-host2.txt` (header hash `d44188d6…`).

### Import surface is fully implemented

For the pinned `1ef` header the host now defines every one of those 110
imports and regenerates **0** stubs. The groups, the loader contracts they
follow, and the remaining WebGPU handle-table caveat are in
[`docs/IMPORTS.md`](docs/IMPORTS.md).

The new `1ef` generation does not have that gap. WABT 1.0.42 plus
`tools/patches/0001..0003` produced a `WC.h` with **336 declared imports and 0
missing**; generation took 93 s and `WC_16.c` (52 MB) compiles in 18 s with 0
errors. See `docs/ENGINE-PRIOR-ART.md`. The pinned O3 archives are the `1ef`
build: the linux archive's `include/WC.h` hashes to `d44188d6…`, the same
header the host compiles against, so the shipped engine has the full
336-import surface. Do not say "the engine imports no WebGPU": that was true
only of the retired `f807` shared bundle.

### The renderer is chosen by `FFlagWasmPreferWebGPU`

`WasmPlayer.js` (38,371 B, SHA-256 `6e4ae863…`) picks the backend before the
wasm starts. It reads `?renderer=webgpu|webgl` (behind the
`WebClientRenderQueryParams` flag) and, when the parameter is present, writes
`applicationSettings.FFlagWasmPreferWebGPU = "True"` or `"False"`. Without
the parameter it uses its own `ut()` default; for this pin the host's default
settings took the GL path.

Measured on this box with the prebuilt: `"True"` reaches `launchUGCGame`,
`initialize` returns 0, and `first_frame_ms=3`, but still `draws=0`; `"False"`
reaches the GL path. The prebuilt removed the old `Mode 4 failed` result, but
neither setting has produced a live frame. `prepare.c` keeps `"False"` until a
WebGPU draw is measured.

### WebGPU is the primary renderer; GL is a fallback, added later

Decided 2026-12-02. The live 0.749 settings blob carries
`FFlagWasmPreferWebGPU=True`, so WebGPU is the path the client actually uses;
the GL branch here is a host-side choice. The measured GL path executes real
calls and still shows nothing: 787 `glDraw*` / 487 `glClear*` in 20 s,
`draw_fbo=0`, viewport `0,0,1280,699`, and a black window. GL is also
thread-bound — `window_sdl.c:605-610` makes the context current once on the
main thread, while the engine renders on minicoro fibres, and a GL query from a
fibre already crashed Mesa's stack probe — so a correct fallback needs all 103
imports marshalled onto the owning thread, which WebGPU/Dawn does internally.

So WebGPU gets the first visible frame, and the fallback is gated on two
measurements: a 600-turn visible WebGPU frame, and a target platform with no
usable WebGPU adapter. Until both exist, a GL fallback is unverifiable work.
The Deno client (`build/deno-old`) is retired as of 2026-12-05: it predates
0.749, is neither built nor consulted, and its `page/gl.ts` is shape-only, so
it is no evidence for GL. Chrome is the oracle — see
[`docs/ORACLE.md`](docs/ORACLE.md).

### GL `glGen*` wrote through guest addresses

The five `glGenBuffers`, `glGenFramebuffers`, `glGenRenderbuffers`,
`glGenTextures` and `glGenVertexArrays` wrappers passed the raw `u32` guest
address to Mesa. Native GL writes through that number, so
`glGenVertexArrays(1, …)` segfaulted inside `libgallium`; wasm2c's SIGSEGV
handler then reported it as `main_loop_iteration trapped: Call stack
exhausted`, which is why the trap looked like a stack-depth bug. All five now
resolve with `guest_ptr(a2, n * 4)`.

`glGetIntegerv`/`glGetString` are answered from a cache taken in `gl_init` on
the main thread (Mesa's stack probe crashes when those run on a minicoro
fibre): `GL_MAX_TEXTURE_SIZE` is 16,384 instead of the old 32,
`GL_EXTENSIONS` is the `glGetStringi` list, and `GL_VERSION` is the native
`OpenGL ES 3.2 …` string. The old `"WebGL 2.0 …"` prefix failed the engine's
ES3 check.

`host_info.c` also reported a hardcoded `llvmpipe`; it now returns the live
strings, measured here as `Intel` / `Mesa Intel(R) UHD Graphics 620 (KBL GT2)`.
With the live strings a 20-second run makes **787** `glDraw*` and **487**
`glClear*` calls, `draw_fbo=0`, viewport `0,0,1280,699`, and 0 missing GL
entry points. The earlier hardcoded-`llvmpipe` run measured 1,906 draws and
1,106 clears in 15 s; the count is render-state dependent, but both execute
GL.

### The window is black until a game joins

The loading screen is `WasmPlayer.js` (HTML/CSS); the host does not render it.
Measured 2026-12-03: five framebuffer captures from a 1,500-turn run are 100%
black even though 8,497 draws reach `FBO 0` on the context thread, so the black
is the engine's output, not a missing swap or a wrong GL thread.
After `launchUGCGame` the engine logs
`[asm] loading status … "Waiting for an available server"` and
`RenderJob::stepDataModelJob: No DM yet` until a join succeeds. With no cookie
there is no data model, so the native window stays black even though GL calls
run.

`WC_COOKIE` or `WC_COOKIE_FILE` supplies `.ROBLOSECURITY`; `WC_PLACE` selects
the place (default `189707`). The cookie file stays outside the repo.

### The turn root dies on an unaligned atomic (2026-12-03)

Place 1818 is **Crossroads** (universe 13058, creator Roblox, measured from
`games.roblox.com/v1/games?universeIds=13058`), so the black frame is not an
empty place. Measured 2026-12-03 on the `aef` 0.749 O0 host: the engine's turn
root logged `[def] main_loop_iteration trapped: Unaligned atomic memory access`
at ~19.5 s (turn ~300, just after `submitStartGameTask: scrips are loaded`),
and the 1,500-turn run ended with `draws=11 clears=27` — the engine made no
further turn. gdb pinned two sites, `i32_atomic_rmw_add_shared_unchecked`
(a spinlock try-lock) and `i64_atomic_load_shared_unchecked` (a tagged-pointer
read), both under `w2c_WebClient_f146298`, at guest addresses whose low bits
were 2. wasm2c traps a naturally-unaligned atomic there and V8 (Node 20) rejects
the same accesses, so the access is real. The host now makes only that trap
non-fatal in `deps/wabt/wasm-rt-impl.c`; after the change there is no `[trap]`
line and `draws=207 clears=144`, but the frame at turn 400 is still **100%
black** (1366x699, 954,834 px), so the trap was not what kept the frame black.
Recipe and the address table:
[`docs/JOIN.md`](docs/JOIN.md#the-turn-root-dies-on-an-unaligned-atomic-2026-12-03),
which also records that a changed `libwc_runtime.a` alone does **not** relink
`build-749/weblox`.

### The futex import reported "timed out" instead of waiting (2026-12-03)

`w2c_env_0x5F_asyncjs_0x5FrbxFutexWaitMainJspi` is the engine's
`Atomics.waitAsync` bridge, and the pinned `WebClient.js` (`na.sig="iiid"`)
maps "ok" to 0, "not-equal" to 1 and "timed-out" to 2, with
`timeout === 1/0` becoming `undefined`. The host returned **2** for an
infinite wait on the main thread reached from a host-stack callback, and the
engine retries that: a 400-turn run logged `[futex] wait addr=15955912
want=2147483658 timeout=infms main=1` **11 times in a row** with no engine
turn and no mailbox drain between them. `src/atomics.c` now blocks in
`wait_for_value(…, service_callbacks=1)` there, pumping SDL events and the
deferred queue (which calls `_emscripten_check_mailbox`) while the wait is
outstanding. After the change: 74 `[futex]` and 80 `[wait ]` lines per
400-turn run, `[DFLog::RbxTransportWasmRna] Initialized WasmRna`, 244 draws /
165 clears, exit 0 — and still **no** `rbx_wasm_rna_connect_js`, no
`NetworkClient`, no `[wt] connect`, frame black. Details:
[`docs/JOIN.md`](docs/JOIN.md#the-main-thread-futex-import-reported-timed-out-instead-of-waiting-2026-12-03).

### Version resolution

`WASM_VERSION` in `deps/pins.env` is `version-<clientVersionUpload>-RobloxWebClient`.
That value comes from:

```
https://clientsettings.roblox.com/v2/client-version/WebClientApp
```

**Not** `WindowsPlayer` — it reports a different hash (`version-2c6fd5e09aaf4cfa`
at the same client version) and every `webclient/` asset on that hash returns
403. Do not scrape `play.roblox.com` either: the public-beta
`/games/start?placeId=1818` page is a 4,623 B Next.js shell ("Roblox Web
Experience") whose `__NEXT_DATA__` has empty `pageProps`; the join happens in
its client-side chunks. The version still comes from `clientsettings`.

### SDL3 is the portability layer

The host does not carry its own `#ifdef` shims where SDL3 already solves the
problem. Monotonic time is `SDL_GetTicksNS`, directory creation is
`SDL_CreateDirectory`, randomness is `SDL_rand_bits`. That removed every
`windows.h` include from `asm_const.c`, `imports.c` and `opfs.c`, and with them
the `clock_gettime` / `QueryPerformanceCounter` and `mkdir` / `_mkdir` pairs —
the exact code that broke the Windows gate twice.

Remaining platform `#ifdef`s are only where no linked library covers the case:
raw UDP sockets in `webtransport.c` (ngtcp2 takes I/O callbacks, not sockets).

### Decisions: WebTransport, and both renderers

- **The wire protocol is WebTransport draft-02.** Chrome's QUICHE client, which
the beta `WebClient.js` uses through native `WebTransport`, still offers only
`kDraft02`, so the client contract is draft-02: `:protocol: webtransport` and
`sec-webtransport-http3-draft02: 1`, with the server answering
`sec-webtransport-http3-draft: draft02`. qdmux itself does **not** enforce a
draft at CONNECT: measured 2026-12-02, draft-02-only, draft-07-only and no
WebTransport SETTINGS each returned `:status 200`, while `/wt?cap=` returned
400. `nghttp3` implements no WebTransport draft at all — it supplies RFC
9114/9220 extended CONNECT and RFC 9297 datagrams — so the session layer is
ours. See `docs/JOIN.md`.
- **Transport is WebTransport, not RakNet.** RakNet needs the same
  `rbx-user-agent` join identity **and** a patched wasm module; the module's
  scripts are signed, so every client update becomes a re-port. WebTransport
  needs host work only: preserve the server's `gameFqdn`, send the browser UA
  plus `rbx-user-agent: Roblox/Web` on the join, and implement the
  `rbx_wasm_rna_*` WebTransport imports. No ready-made C library drops into
  ngtcp2/nghttp3; `libwtf` and `picoquic` replace the whole QUIC/H3 stack. See
  [`docs/WEBTRANSPORT-STACK.md`](docs/WEBTRANSPORT-STACK.md). QUIC is therefore
  a required dependency, and `ngtcp2` + `nghttp3` is curl's only
  non-experimental HTTP/3 stack.
- **The wasm supports GL and WebGPU; the generated C does too.** The wasm
  imports 59 GPU symbols and the loader provides them. The `1ef` `WC.h` declares
  all of them; the retired `f807` bundle was the one that omitted the GPU
  surface. `webgpu.c` is the Dawn facade for those imports. See the finding
  below and `docs/ENGINE-SOURCE.md`. SDL3 is required, Dawn is optional
  (`-DWEBLOX_DAWN_LIBRARY`).
- Chromium does **not** use Cloudflare's `quiche` (Rust); it uses Google's
  **QUICHE**. QUICHE is C++ with Bazel, Abseil, BoringSSL and Protobuf, and its
  own README says "QUICHE is only supported on little-endian platforms", so it
  is not a drop-in for a C11/CMake host. There is no canonical HTTP/3
  implementation — RFC 9114 defines the protocol. For curl the only
  alternative backend is Cloudflare's Rust `quiche`, which curl marks
  EXPERIMENTAL ("Only the ngtcp2 backend is not experimental",
  <https://curl.se/docs/http3.html>); `ngtcp2` + `nghttp3` is the
  non-experimental C stack.

### Assets at the CDN root

`WebClient.js` (165,774 B), `WasmPlayer.js` (38,371 B) and
`audio-processor-fast.js` are served next to `WebClient.wasm`. Those names are
current, not stable: `WasmPlayer.js` is the bootstrap that names the loader and
wasm, so read it each update instead of hardcoding `WebClient.js`. The loader
builds the `importObject`, so it is the authoritative description of what each
`w2c_env_*` hook must do. `WasmLoader.js` and `worker-prelude.js` do not exist
there (403).

### The asm-const keys are build-specific

`WebClient.js` also contains the `Gr` closure table that
`emscripten_asm_const_*` indexes. Measured for `1ef`: **55** keys,
**9,098,847–9,120,436**. The host's `f807` table had **52** keys
(`8666895`–`8687386`), and **none of the 52 exists in `1ef`**, so every
asm-const call returned 0 until `src/asm_const.c` was re-keyed.

The **live engine is `aef21dbbee1e453e`**, not `1ef`, and its table is
**59** keys, **9,165,958–9,187,167** (extracted 2026-12-03 from the working
Deno mirror's `WebClient.js`, 171,077 B). The 1ef table does not fire on it:
`performance.now()` is **9,166,919** (the 1ef performance key is 9,099,687),
and the engine loading-status hook is **9,166,367**. The host returned 0 for
both until the aef table was added; it then starts the game Lua and logs
`[asm] loading status source=gui-service msg="Waiting for an available
server"`, but still no `NetworkClient:Create`. Re-extract the
table on every client update; the recipe is in
[`docs/ENGINE-SOURCE.md`](docs/ENGINE-SOURCE.md#the-asm-const-keys-are-the-gr-closure-table).

### The default branch is `main`

Changed 2026-12-05, from `host-c`; `host-c` itself succeeded the old `main` on
2026-11-30. The C host and the older Isolated Web App host share no history:
the IWA root is `7a9000c` ("Engine boots as a RakNet client…"), the C host's
is `60ec3da` ("host-c: clean C11 host skeleton with hash-verified engine
fetch"). At the 2026-11-30 switch `host-c` was 89 commits ahead of the IWA
`main` and 28 behind it, and that `main` carried no `.github` directory at all.

That last fact is why the switch mattered: `workflow_dispatch` only appears for
a workflow that Actions has indexed, which means one that exists on the default
branch. While `main` was the default, **none** of the four workflows that
existed then could be dispatched manually — including `generate-c.yml`. After the flip all four
are listed by `gh api repos/kingdudely/Weblox/actions/workflows`, and a
standalone `generate-c.yml` dispatch on `3978cc3` (run `46509506298`) finished
in **11 s** with `generated-c.tar.zst is already published; nothing to do`.
The older Isolated Web App host now lives on `isolated-web-app`; it is not
built and nothing targets it.

One push-trigger behaviour, measured on the same push. A docs-only commit
created **no runs at all**: every `push:` trigger also has a `paths:` filter,
and none of them match `README.md` or `docs/**`.

The `build-engine` push trigger was removed on 2026-11-30; it is dispatch-only
now (see below).

The name was not changed then because `main` held the older IWA host. On
2026-12-05 that branch was renamed `isolated-web-app`, `host-c` was
fast-forwarded to the 0.749 host work, and `host-c` was renamed `main`. Only
`host-smoke.yml` triggers on pushes to the branch, so the rename was one
workflow-file edit plus the server-side default-branch move.

### `build-engine` is dispatch-only

Removed 2026-11-30. A push run carries no `workflow_dispatch` inputs, so it
defaults to `opt=O0` and `publish=true`: with `generated-c.tar.zst` absent it
would have published `engine-<platform>-static-o0` for all three platforms — a
development bundle, not the pinned O3 asset. It also never got to run. Two
push runs (`46497703508`, `46498086963`) concluded `cancelled` with **zero
jobs**, superseded while queued in the `build-engine` concurrency group, and
the third (`46509507247`) was still `pending`. Nothing was lost: the
already-published check that motivated the trigger still runs on every
dispatch.

`generate-c.yml` stays a reusable callee (`workflow_call`) so it can be
dispatched alone, and its unused `generated` output is gone. `debug` now
applies only to `linux-x64`, which is what the input description and
`docs/CI.md` always said; before this change a `debug=true` dispatch would have
published `-debug` bundles for macOS and Windows too.

### `data/meta.json` is checked against the fsindex in CI

`host-smoke.yml` regenerates `meta.json` from `data/WebClient.fsindex.txt` and
`cmp`s the result before configuring. The committed pair reproduces
byte-identically (measured: `2,913 assets, 129,098,078 B`). A stale size used to
surface only at boot as `No verified patch could be loaded`; now it fails the
change that made it stale.

### Game join: the host pre-join, and the black frame (2026-12-02)

The live `WebClientApp` settings response measured **HTTP 200, 1,432,291 B,
24,867 flags**. `src/prepare.c` now caps the settings file at 4 MiB; at the old
1 MiB cap the blob was truncated and `RbxStorage` failed with `ENOSYS`.

The `1ef` engine does not call `gamejoin`; the page's `GameLaunch` bundle does.
Measured against `https://gamejoin.roblox.com/v1/join-game` with the desktop
body, a Chrome UA and `rbx-user-agent: Roblox/Web`: **HTTP 200, 8,804–8,814 B,
status=2, joinScript 4,625–4,629 B, jobId present, joinTicket 0–2 B,
authenticationTicket absent**. The reply now carries a real `gameFqdn`
(places 1818, 189707 and 920587237 measured); `Roblox/Darwin` and
`Roblox/WinInet` return `status=2` with `gameFqdn=null`, and no
`rbx-user-agent` returns `status=12`. `/v1/join` is **404**. The whole response
as `JoinScript` is ignored; the `joinScript` object (with the preserved
`gameFqdn`)
plus `JobId` reaches `UgcExperienceController: join: initialized dm`. The host
now performs this pre-join in `weblox_prepare` (`[http] gamejoin status=2`,
`[prep] gamejoin injected`). The reply's `joinScriptUrl` now 404s via
`assetgame.roblox.com/Game/Join.ashx`, and no `authenticationUrl` is present.

The frame is **still black**. The engine logs
`SurfaceController ... replaceDataModel: (stage:0, window = 0x0)`, then
`RenderView created[1]` and `SurfaceController::start dataModel(0x…)`, so the
null window does not stop the render view from being created; the render job
still reports `No DM yet`. **Corrected 2026-12-04:** a `[wt]` connect now does
occur — h3 `CONNECT` returns 200 and the engine receives
`on_connect_success` — but no DataModel stream follows (see
[JOIN.md](docs/JOIN.md#webtransport-connects-but-no-datamodel-measured-2026-12-04)).
Draws were 315–14,294 across runs
(14,294 draws / 7,302 clears / 3,274 turns in the best manual run), with
`draw_fbo=0`, so the GL path is live but the data model is not attached. The
31 embind bindings load with 0 failures and the pinned header generates 0
stubs, so this is not an import gap. All **55** `1ef` and **59** `aef`
asm-const keys also have a host case; the page-only ones are webview-tab and
WebGPU-device closures, not a window path. The wasm itself contains `updateWindowHandle(%p) unimplemented`,
so a null window handle is not unique to this host. Details:
[`docs/JOIN.md`](docs/JOIN.md).

### The qdmux CONNECT: TLS and h3 complete, qdmux stays silent (2026-12-04)

Measured on `build-749` (place 1818, `WC_PREJOIN=1 WC_WT_CONNECT=1`, 120–150
turns) against the direct allocation
`ec2-35-174-5-189.compute-1.amazonaws.com:62090` from `NetStackConfig`:

- The Initial's SIGSEGV was `ngtcp2_addr_eq` on a NULL local address. The host
  now records `getsockname()` into the connection and fills
  `ngtcp2_path.local`.
- The 1,524-byte ClientHello (OpenSSL 3.5 offers `X25519MLKEM768`) got a Retry
  that was never completed; `SSL_set1_groups_list("X25519:P-256:P-384")` makes
  it 294 B in one packet and the server answers.
- `ngtcp2_conn_get_expiry` never reported the Retry, so the host now writes
  `ngtcp2_conn_write_pkt` on every pump.
- nghttp3 asserts `conn->tx.qenc`; QPACK must be bound before the request.
- The control stream must start with the stream type `0x00`; without it the
  server reads the SETTINGS frame type as the stream type. SETTINGS must carry
  `0x2b603742`/`0x2b603743` (draft-02), and each multi-byte id in its 4- or
  8-byte varint form.
- The token is per join: `joinScript.NetStackConfig` is URL-encoded JSON with
  `caps`, `port`, `pubKey` and `certHashes` (`caps=1a2ddbc750f3189e` on
  2026-12-04). The hardcoded `102dcbc750b3189e` was a stale capture's token.
- Still **no `:status`**: the server sends one 596 B 1-RTT packet (562 B of
  1-RTT CRYPTO — a `NewSessionTicket`) and then only 42–46 B packets. A
  deliberately wrong path (`/wt?cap=…`) also gets no reply, so the CONNECT
  never reaches qdmux — this is not a token, draft or path rule. That
  contradicts the 2026-12-02 probe's 400 for `/wt?cap=<caps>`; both are kept
  side by side, and what differs between them is unknown.
- `WC_WT_PCAP=<path>` records the datagrams, `WC_WT_KEYLOG=<path>` the TLS
  secrets, and `WC_WT_CAPS`, `WC_WT_ORIGIN`, `WC_WT_UA`, `WC_WT_PATH`,
  `WC_WT_ENC` switch the request shape for A/B probes.

### Without the extension, Chrome's join fails on the direct allocation (2026-12-04)

Captured with `dumpcap -i any -P -f udp -w /tmp/chrome-join.pcap` while
`tools/cdp_join.py --place-id 1818` drove Chrome 158.0.8127.88 through the
gate: `[LIFECYCLE] joinGameSucceeded` at 12.8 s, then
`Network.webTransportCreated https://ec2-…:62090/wt?X%2DRbx%2DCapabilities=…`,
then `17.0s [WASM-RNA] JS WebTransport closed … WebTransportError: Opening
handshake failed` — the page's error 279.

The capture's 35.174.5.189:62090 5-tuple has **15 packets**:

| # | direction | packet |
| --- | --- | --- |
| 0–1 | client → server | 1,250 B Initials (CRYPTO from offset 40, SCID length 0, DCID `0124dff9627ab55f`) |
| 2–3 | server → client | **two 105 B Retries** (20 B SCIDs `2ec3…`/`7e1e…`, 78 B tokens) |
| 4–5 | client → server | 1,250 B Initials with the Retry token (DCID `2ec3…`) |
| 6 | server → client | **57 B Initial, ACK only** (`ACK(largest=3)`, no CRYPTO, no ServerHello) |
| 7–13 | client → server | 1,250 B Initials retransmitting CRYPTO at offsets 67/70/143/145/248 |
| 14 | client → server | `CONNECTION_CLOSE`: `"25: No recent network activity after 4000522us. Timeout:4s num_undecryptable_packets: 0 {}"` |

So Chrome **never gets a ServerHello** on that allocation and times out after
4 s; the host's own client gets further (ServerHello + 631 B Handshake) and
only the h3 CONNECT stays unanswered. That run had no extension loaded, and a
Chrome with the extension joined on 2026-12-04 (the section above), so this
capture is not the endpoint's universal state.

`SSLKEYLOGFILE` held 50 TLS-over-TCP sessions (all 32-byte CIDs) and no QUIC
secrets, so the 1-RTT frames were not decryptable; the frames above are the
Initials, decrypted with the Initial keys from the capture's own DCID.

Details: [`docs/JOIN.md`](docs/JOIN.md).

### The restored extension carries a browser join (2026-12-04)

Measured 2026-12-04 on Chrome 158.0.8127.88 / Mesa 25.0.7 (this box, Intel
UHD 620 plus llvmpipe), twice: once in a fresh profile and once after a
browser restart, because the first reload of a joined engine ran out of
browser memory (below). The window was launched as

```
google-chrome --remote-debugging-port=9222 --remote-allow-origins='*' \
  --user-data-dir=/tmp/weblox-ext-profile --no-first-run \
  --no-default-browser-check --window-size=1280,960 \
  --disable-features=Translate,MediaRouter,OptimizationHints,ChromeWhatsNewUI \
  --autoplay-policy=no-user-gesture-required --enable-unsafe-webgpu \
  --enable-features=Vulkan --disable-vulkan-surface about:blank
```

with `/home/john/keep-play-extension` loaded unpacked and `.ROBLOSECURITY` set
with `Network.setCookie` (`{"success":true}`, value 1,136 B). The observer
enabled `Page`, `Runtime` and `Network`, but **not** `Fetch`, so no CDP client
could answer the gate:

- The console logged `[keep-play] answered …/guac-v2/v1/playtest-access/1818
  hasAccess=true` at 0.1–0.8 s, and **0 of 100–101** page requests name
  `playtest-access`: the extension answers at `window.fetch`, before the
  network.
- The frame stayed on `https://play.roblox.com/games/start?placeId=1818`, title
  `Crossroads`; the engine loaded the same `version-aef21dbbee1e453e` client
  (`WasmPlayer.js`, `WebClient.wasm.br`), logged `[WasmPlayer] Selected
  WebGPU`, and its adapter reported `texture-compression-bc`, `-etc2`, `-astc`,
  `texture-formats-tier1`, `rg11b10ufloat-renderable`, `float32-filterable`
  and `timestamp-query` all true, then `[WebGPU] Device initialized …` and
  `[WasmPlayer] Engine channel set to "production"`.
- `SceneManager: resizing main targets to 1366x593` and `[MAIN] heartbeat`
  every 500 ms followed, and the screenshot shows the experience itself: the
  spawn plate, the avatar, the backpack bar, the health bar and the leaderboard
  carrying the account (`MissGurl_2343`) with other players.
- `gamejoin` is not among those 101 requests because the join is a worker's
  POST (the 2026-12-03 finding above); that run attached no worker target, so
  it proves the browser join, not its wire detail.

Reload caveat: reloading while that engine was joined failed at 1.7 s with
`[WasmPlayer] startup failed: RangeError: WebAssembly.Memory(): could not
allocate memory`, with `free` showing 764 MiB available of 7.6 GiB; after
Chrome was restarted (2.1 GiB available) the same profile joined again. Treat
that failure as memory pressure in the browser, not a transport or gate result.

That measurement does not reproduce the no-extension capture above: which of
the gate answer path, the profile or the endpoint's state separates the two is
unmeasured.

### The engine never starts its client network (2026-12-04)

Added 2026-12-04 with the Chrome UA and the prejoin join data. gdb
breakpoints on `emscripten_start_fetch`, `emscripten_websocket_new`,
`rbx_wasm_rna_is_supported_js` and `rbx_wasm_rna_connect_js` are **never
hit** in a 20 s run (four breakpoints set, no stop): the engine still ends
at `submitStartGameTask: scrips are loaded` and
`Waiting for an available server`, so its client network never starts. A live
`gamejoin` that day returned a real allocation (HTTP 200, 14,064 B, `status
2`, 36-character `jobId`, 32-character `NetStackTokenValue`, server
`gameFqdn`), and the host's CONNECT probe against that `gameFqdn` is still
answered with `:status 200` and `x-rbx-capabilities`, so the join inputs and
the route are not what is missing. Details:
[`docs/JOIN.md`](docs/JOIN.md#the-engine-never-starts-its-client-network-2026-12-04).

A joined page's HTTP is a worker realm's: there it calls
`emscripten_runtime_keepalive_push` once at 117 ms and then
`emscripten_start_fetch` **309×** at 121 ms, and its `join-game` POST (two
fields, HTTP 200, 9,921 B) comes from that realm at 7,382 ms. The page's
13 `em-pthread` realms are not 13 engine threads: `PThread.initMainThread`
pre-creates **8 spare JS workers** (`for (var e=8; e--;)
allocateUnusedWorker()`) and loads the wasm module into each, so those 8
realms are spares. Our run creates **10** engine threads (10 roots, 0
failed), and the engine's HTTP entry `w2c_WebClient_f152990` (wasm2c table
index 166,492) is never spawned — the thread-count difference was never
the gap. Our workers do reach `keepalive_push` from a worker thread
(`main=0`), so the worker glue now matches the page's `cmd:2` handler
(`_embind_initialize_bindings` before the start routine, an *armed* non-blocking
`_emscripten_thread_mailbox_await`, and a mailbox box created on the first
signal). The worker `_emscripten_thread_init` also passed `isRuntime=1` where
the page passes `0`, so every worker claimed to be the main runtime thread;
that is fixed too. Details:
[`docs/JOIN.md`](docs/JOIN.md#the-joins-http-is-a-worker-realms-and-that-worker-is-never-spawned-2026-12-04).

### The Deno host joins, so the host side is the measurement (2026-12-04)

`build/deno-old` (the out-of-tree Deno client, same `aef21dbbee1e453e`
engine) joined place 1818 on 2026-12-04: `setStage(UGCGame)` 4.44 s →
`joinGameSucceeded` 4.49 s → `NetworkClient:Create` 4.64 s → `! Joining
game` 4.68 s → `[draft02] CONNECT` 200 5.49 s →
`Time taken to initialize schema = 58.966270 ms` → `Assigned peer id = 522`.
The engine's HTTP is a worker's there too (thread tag `12` on the prewarm
POST's `HttpTraceError`), and `page/xhr.ts` does the join POST for the
engine. Our C host reaches `setStage(UGCGame)` and then only
`Waiting for an available server`: no `joinGameSucceeded`, no
`NetworkClient:Create`, no `emscripten_start_fetch`. Wrapping an engine
import without its JSPI `sig` property stalls the engine before
`setStage(Native)` (3 runs, 0 lifecycle lines), so any host that wraps
those imports must preserve it. Details:
[`docs/JOIN.md`](docs/JOIN.md#the-deno-client-joins-ours-stops-one-step-earlier-2026-12-04).

### The WasmRna gate is one settings-driven byte (2026-12-04)

The 0.749 host never created the WasmRna thread (`start=138141`) and never
logged `Initialized WasmRna`; the Deno client does both ~1.5 s in. The gate is
a single guest byte at **8798260** (`WC_0.c:2710599`, its only reader): the
engine sets it itself while `LoadFlags` parses the fetched `WebClientApp`
settings. The host's built-in 206-byte stub leaves it 0. With the **live** blob
(`clientsettingscdn.roblox.com/v2/settings/application/WebClientApp`,
1,450,045 B, 25,098 flags, `LoadFlags` 438.7 ms) the engine sets the byte, the
host creates `start=138141` and logs `[DFLog::RbxTransportWasmRna] Initialized
WasmRna`. `WC_FORCE_RNA_FLAG=1` (`src/thread.c`, diagnostic only) reproduces
the thread without the blob.

The same blob sets `FFlagWasmPreferWebGPU=True`, and the host has no browser
WebGPU device: the engine logs `Mode 4 failed: WebGPU browser device was not
initialized`, `RenderView is NULL`, `[gl] draws=0 clears=0`. Overriding the
flag to `False` (what WasmPlayer does from a `renderer=webgl` URL) restores
WebGL: `draws=464 clears=305` in a 30 s run.

Even with WasmRna up and WebGL drawing, the host still makes **zero** engine
HTTP requests: `[http]` shows only the host's own `users.roblox.com` GET. The
Deno client's own wasm issues `POST https://gamejoin.roblox.com/v1/join-game`
before `submitStartGameTask`, so the engine performs the join, not a page
bundle. Details:
[`docs/JOIN.md`](docs/JOIN.md#the-wasmrna-gate-and-the-missing-first-fetch-2026-12-04).

### A main-thread futex wait dropped guest word changes (fixed, 2026-12-04)

`Atomics.waitAsync` returns a promise; `src/atomics.c` blocked the main thread
and woke only on `weblox_atomic_notify`, never re-reading the guest word. A
mailbox post (`want=0x8000000a`, address `15955912`) changes the word and wakes
no host waiter, so the main thread sat until an unrelated timeout: the patch
deserialize → Lua-script gap was 10.8 s against the oracle's 2.1 s. The
blocking path now returns 0 when the guest word differs from `want`, the rule
the parked-fibre pump already used. Measured in a 30 s run: 145 `[futex]`
waits, 120 parks and 120 pump wakes, `join: initialized dm` at **15.3 s**
(18.8 s before the fix; oracle 6.8 s), `draws=1026 clears=618`.

The realtime socket is not the gate either: the oracle's `userhub` WebSocket
errors out immediately and the engine still joins, while the host's completes
the upgrade and the engine then waits 16 s for a SignalR handshake that never
arrives. `WC_WS_FAIL=1` (`src/websocket.c`, diagnostic) reproduces the
oracle's failure mode without changing the join.

- **A parked worker's instance must stay alive (fixed).** When a worker's start
  routine raises `emscripten_exit_with_live_runtime`, `src/thread.c` logged
  `start root parked` and then freed the instance, the wasm thread and the
  host thread. The WasmRna worker (`start=138141`) does exactly this at ~1.6 s,
  so it was destroyed right after `Initialized WasmRna` and no later mailbox
  task could ever reach it. Parked roots now keep the instance and service the
  worker mailbox (`weblox_worker_pump_mailbox`) until the root is done;
  measured in a 30 s run, `start root parked … servicing mail` is followed by
  the worker staying alive to process exit. This was the worker-dispatch
  blocker: with parked roots alive, the engine issues its own join requests
  (see the join bullet below) without any main→worker replay.
- **A silent WebSocket still joins in the oracle (control).** With
  `WC_FAKE_WS=1 WC_FAKE_WS_SILENT=1` (the fake socket creates and registers
  callbacks but never fires open, error, message or close), the oracle still
  issues `matchmaking-api/v1/client-status` at **3.8 s**, `gamejoin/v1/join-game`
  and logs `join: initialized dm` at **5.0 s**, `joinGameSucceeded` shortly
  after. The WebSocket is therefore not on the join path; earlier attempts to
  wake the host by replaying the oracle's socket events cannot work.
- **Join works: `/v1/join-game` then `joinGameSucceeded` (measured 2026-12-04).**
  A default run (`WC_PLACE=1818`, no launch JSON) posts
  `https://gamejoin.roblox.com/v1/join-game` at ~14 s, logs
  `[LIFECYCLE] joinGameSucceeded`, `placeid:1818`, and exits 0 — 3/3
  consecutive runs. Two separate blockers were fixed:
  (a) `src/thread.c` freed a worker's instance at root park, so the HTTP worker
  (`start=153932`) was created and then never serviced; parked roots now keep
  the instance and pump that worker's mailbox (`start root done … servicing
  mail`); (b) `set_launch_params({"userId","placeId"})` put the engine on
  `POST gamejoin.roblox.com/v1/play-with-user`, returned **403**; the synthetic
  launch params were removed, so the default path is `/v1/join-game`. See
  [docs/JOIN.md](docs/JOIN.md#join-succeeds-measured-2026-12-04).
- **The `experience-signals-ingest` abort is normal.** The oracle logs the same
  `HttpResponse(#1 …) time:1000.2ms (net:0.0ms) error:9 HttpError: Aborted` for
  `apis.roblox.com/experience-signals-ingest/public/v1/events/single`, so the
  host's 1 s abort is not a symptom of a missing network path.

- **The import map is reproducible now (2026-12-04).** `tools/import_map.py`
  resolves every `We` entry through its alias chain and joins it to a C
  definition: **342/342** `env` functions, 0 unresolved JS values, 0 missing C
  bodies, 67 JS bodies at least 250 B. The full table is
  [docs/IMPORT-MAP.md](docs/IMPORT-MAP.md); the reading notes and reductions are
  in [docs/IMPORTS.md](docs/IMPORTS.md#functional-comparison-2026-12-04).
  Reading it found a wrong value: `emscripten_get_now` and `clock_time_get`
  clocks 1-3 returned host-relative elapsed time, while `WebClient.js` uses
  `performance.timeOrigin + performance.now()` (epoch ms). Both now return the
  epoch instant; a 30 s run still turns 1,086 frames.
- **A `target == self` mailbox post is a turn for the posting thread.**
  `WebClient.js`'s `_s` runs `setTimeout(nr)` for `target == self`, but
  `src/mailbox.c` filed every self-post on main's deferred ring. A worker's
  self-post therefore ran `check_mailbox` against main's instance. Worker
  self-posts are now marked on that worker and drained at its next safe point
  (`weblox_deferred_mailbox_local`). The mailbox `self` argument matches the
  caller's `pthread_self()` on every measured post (`WC_TLS_LOG=1`).
- **Worker TLS was not the join bug; the worker was being freed (corrected
  2026-12-04).** The `main=1` on the `[futex]` line is the main thread's own
  parked-root wait; every worker's guest `pthread_self()` equals its TCB and its
  mailbox `self` matches. The dispatch gap had a different cause: `src/thread.c`
  destroyed a worker when its root parked. The WasmRna/HTTP workers park right
  after their start routine, so the HTTP worker existed for one instant and
  never serviced the mailbox the engine posted to. Parked roots now stay alive
  and drain their own mailbox; the first engine HTTP requests follow within
  ~1 s of the first park. See
  [docs/JOIN.md](docs/JOIN.md#worker-dispatch-the-parked-root-was-freed-corrected-2026-12-04).
- **The WebTransport certificate pin is base64, not hex (2026-12-04).**
  `WebClient.js` decodes each pin with `atob`, while the host compared only the
  hex digest. `wt_pin_matches()` now compares both encodings; the certificate
  pin mismatch disappeared and QUIC/TLS plus an HTTP/3 `CONNECT` complete with
  `:status: 200`. See
  [docs/JOIN.md](docs/JOIN.md#webtransport-connects-but-no-datamodel-2026-12-04).
- **`rbx_wasm_rna_on_connect_success` takes `(id, maxDatagramSize)` and is
  delivered through embind (2026-12-04).** The host signalled one argument, and
  `wt_set_signal` was never wired, so every `[wt] signal` was a log line and the
  engine never learned that the transport connected. The signal path now calls
  the engine's embind binding with both arguments on the connecting worker's
  instance; the run logs
  `[embind] call rbx_wasm_rna_on_connect_success(2) -> ok` at ~15 s.
- **`Content-Encoding: gzip` is requested again (2026-12-04).** libcurl used to
  send no `Accept-Encoding`, but CDN assets came back gzip anyway; the host then
  failed to decode them. `CURLOPT_ACCEPT_ENCODING ""` is set on
  `weblox_http_get` and the generic request path, and the image decode errors
  are gone.
- **Texture uploads from a PBO are byte offsets (2026-12-04).** With
  `GL_PIXEL_UNPACK_BUFFER` bound, `glTexImage2D`/`glTexSubImage2D` take an
  offset into the buffer, not a client pointer. `tex_upload_data()` translates
  the guest pointer to that offset; eight texture entry points use it.
- **The frame is black after the DataModel arrives (measured 2026-12-04).**
  Join, WebTransport and replication now work: 12 engine streams, one 45 B
  hello datagram, 11 server streams, `Time taken to initialize schema` and an
  assigned peer id (see the entry at the top of Findings). On the GL path the
  frame is still 100 % `(0,0,0)` because `main_loop_iteration` traps on a null
  `call_indirect` (table index 0) right after peer assignment; the readback
  itself is sound
  (`err=0`, and 100 % red under `WC_CLEAR_RED=1`). Diagnostic captures:
  `WC_SCREENSHOT=<path.ppm> WC_SCREENSHOT_FRAME=<n>`. The corrected transport
  details are in
  [docs/JOIN.md](docs/JOIN.md#datamodel-arrives-the-transport-belongs-to-the-wasmrna-worker-2026-12-04).

### Two Linux O3 archives differ 47% under the same compiler

Added 2026-12-05, replacing an entry that blamed the compiler. Three
`engine-linux-x64-static-o3.tar.zst` builds now exist for one `WC.h`
(`5f58ea91…`): 97,517,327 B on 2026-12-03 (clang 21.1.8), 126,355,803 B on
2026-12-05 (`3de3e78f…`, clang 18.1.3), and 97,508,779 B later that day
(`79ed5670…`, clang 18.1.3). The earlier entry explained the 29.6% step as
codegen across compiler versions; the third build has the same compiler as the
second and the size of the first, so that explanation does not hold.

The two 18.1.3 archives were compared member by member: same 35 members, same
`WC.h`, and `WC_0.o` has the same 99,771 undefined symbols and the same section
names — but 92,791,848 B vs 73,017,040 B, with `.text` 35,880,679 B vs
26,886,592 B and `.rela.text` 20,671,072 B vs 9,945,744 B. The larger object
leaves roughly twice as many calls across translation-unit boundaries, which
looks like a lower effective optimisation level, but the run's log is gone,
`build-engine.yml` is byte-identical at both commits, and the generated
`WC_*.c` byte counts match (`timings-linux-x64` artifacts from both runs), so
the flag text and the input were the same. **The cause is unknown.** That
archive has since been replaced on the Release, so the question can only be
settled by keeping the next archive together with the full `clang --version`
and `clang -###` output.

What is not in doubt: `verify-toolchain` only checks that `clang` exists, so
the engine's codegen follows the runner image, and archive size is not a usable
proxy for either the module or the toolchain. Details:
[`docs/ENGINE.md`](docs/ENGINE.md#the-toolchain-is-not-pinned).

### Dawn's dynamic-load warnings on Windows are not failures

Added 2026-12-05 from a reported run on a clean Windows machine: the host
printed `DynamicLib.Open: d3dcompiler_47.dll Windows Error: 87` and
`Couldn't load Vulkan: ... vulkan-1.dll Windows Error: 87`, then still brought
up a D3D12 device, created the surface and passed the smoke test at
`startup_ms=2027`. Both are libraries Dawn loads by name from the OS or the GPU
driver, so they are outside anything this package ships or could bundle. The
build also reports no QUIC backend on Windows. Environment details are unknown;
see
[`docs/HOST-PARITY.md`](docs/HOST-PARITY.md#reported-windows-run-2026-12-05).

## Known constraints

- **Two Windows portability bugs, both caught by the gate.**
  `src/imports.c` called `clock_gettime(CLOCK_REALTIME)` (run 46325740516) — now
  C11 `timespec_get(&ts, TIME_UTC)`. `src/opfs.c` used `_mkdir` without
  `<direct.h>` (run 46328475841) — include added. Both are the same class:
  POSIX-only names reached through an unguarded path.
- **WebGPU is frame-proven on Linux, not inspected on macOS or Windows.** All
  59 GPU-named imports have definitions (57 route through `webgpu_dispatch()`,
  two scalar hooks answer directly); pipeline descriptors and buffer mapping
  are translated, and unrecognised calls log once and return 0. Without Dawn
  the whole GPU surface is inert by design; with Dawn, Linux renders a visible
  frame (the 2026-12-05 finding at the top). Both other platforms create a
  device and surface, but no frame has been inspected there. Text input is a native state machine, not a DOM
  overlay; WebSocket needs libcurl >= 7.86 (`curl_ws_*`).
  `tools/gen_stubs.py` remains the source of truth for any new header: the
  0.749 header generates **0** stubs; the 1ef header generated **0** too.
- **No CI leg runs the packaged bundle.** `build-host` installs and packages;
  `host-smoke` runs the build tree. The extracted Linux tarball was run by hand
  on 2026-12-05 (exit 0, `EXPERIENCE JOINED`); the Windows and macOS bundles
  have no recorded run.
- **Generator provenance is pinned.** `deps/wabt/` is 1.0.42, and the generator
  is built from the same release tarball (`WABT_VERSION` +
  `WABT_SOURCE_SHA256`) with `tools/patches/0001..0003`; 1ef measured 342
  imports, 336 declared, 0 missing, and 0.749 measures 348 imports (342 `env`
  + 6 WASI) with 0 stubs. The pinned O3 archives are 0.749 output: their
  `include/WC.h` hashes to `WC_H_SHA256` (`5f58ea91…`), the same as the 0.749
  O0 archives and generated C; the `1ef` archives' `d44188d6…` header is
  retired. Only the retired `f807` shared bundle's generator is unknown.
- **Windows engine-constant lookup was broken by the static switch (fixed).**
  `dll_constant()` in `src/main.c` called `GetModuleHandleA(
  "engine-windows-x64.dll")`, but a static build has no DLL, so every Windows
  smoke run aborted with `missing DLL constant
  wasm2c_WebClient_max_env_memory` (runs 46337298052, 46339935804,
  46340068104). It is now compiled only for the legacy shared path; static and
  source builds link the symbols. The failure was hidden by `continue-on-error`
  on non-Linux legs, which `host-smoke.yml` no longer sets.
- **Windows prebuilt is no longer incomplete.** The static archive carries the
  `wasm_rt_*` runtime; the old DLL limitation applied only to the shared
  bundle.
- **Cloudflare WARP is required** for Roblox reachability from this network.
- **One engine instance per process** — the module reserves 2 GiB of shared
  memory before any of its own logic runs.
