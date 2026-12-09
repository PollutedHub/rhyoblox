# Game-state tap

Rhyolite's WebClient inspector panel needs live game state from a running
rhyoblox: the local player's CFrame, every player and their position, the
visible on-screen UIs. The engine never exposes any of that through its
wasm imports, so rhyoblox publishes it through a sidecar JSON file written
atomically at 10 Hz, and a tap library fills the values in.

This file is the contract between three pieces:

1. the rhyoblox host, which owns the sidecar file and the setters;
2. a tap library (`rhyoblox_tap.dll` / `.so` / `.dylib`), loaded next to
   the host executable, which reads the engine's state and calls the
   setters;
3. the Rhyolite inspector, which reads the sidecar and paints the panel.

## Sidecar file

Enabled by any of, in order:

1. `--game-tap-file PATH` on the command line
2. `WEBLOX_GAME_TAP_FILE` environment variable
3. derived default: `<status-file>.game.json` when `--status-file` is set

Writes are atomic (`PATH.tmp` + rename), cadence 10 Hz, schema v1:

```json
{
  "ts": 1733752800.123,
  "pid": 12345,
  "state": "in-game",
  "tap":    { "loaded": true, "source": "rhyoblox_tap.dll", "error": "" },
  "self":   { "name": "WebClient", "user_id": 1234, "health": 100.0,
              "cframe": [16 doubles row-major, or null], "stale": false },
  "players":[ { "name": "...", "user_id": 123, "team": "#ffffff",
                "cframe": [16 doubles], "health": 100, "distance": 42.1 } ],
  "uis":    [ { "name": "PlayerList", "class": "Frame", "visible": true,
                "abs_x": 10, "abs_y": 10, "abs_w": 200, "abs_h": 400,
                "text": "" } ]
}
```

- `cframe` is row-major, world-from-local. The translation lives in indices
  3, 7, 11; the 3x3 rotation in 0,1,2 / 4,5,6 / 8,9,10.
- `players` and `uis` are opaque to the host — the tap library writes
  pre-serialized JSON arrays which the host inlines verbatim. Arrays over
  256 KiB (players) or 128 KiB (UIs) are truncated by the host silently.
- `self.stale` is `true` when a setter for self has not been called in
  2 s; players/UIs that have gone stale appear as empty arrays.

## Tap library ABI

See `tap/rhyoblox_tap_api.h`. Entry points:

```c
int  rhyoblox_tap_init(const struct rhyoblox_tap_host_api* api);   /* 0 = ok */
void rhyoblox_tap_shutdown(void);                                   /* optional */
```

The library is loaded, in this order:

1. `WEBLOX_GAME_TAP_LIB` env var (absolute path), when set
2. next to the host executable
3. the process working directory

All host setters in `rhyoblox_tap_host_api` are safe to call from any
thread; each copies its argument immediately.

## Reference implementation

`tap/rhyoblox_tap.c` is a working skeleton: it fills `self.name` and a
drifting identity `cframe`, so the inspector shows a live signal before
real decoders land. Build with:

```
cmake -S . -B build -DWEBLOX_BUILD_TAP_DLL=ON
cmake --build build --target rhyoblox_tap
```

Drop the resulting `rhyoblox_tap.dll` (Windows) or `librhyoblox_tap.so`
(Linux) next to `rhyoblox(.exe)`.

## What a real tap should hook

- **self.cframe**: the view matrix uploaded through `glUniformMatrix4fv`
  or `wgpuQueueWriteBuffer` on the per-frame uniform block. Inverting
  that matrix yields the camera's world position and orientation, which
  for the common first/third-person Roblox camera tracks the local
  character.
- **players[]**: the RNA replication stream carried by `webtransport.c`.
  DataModel streams 0x08-0x0F replicate player and character property
  changes; the binary format is not documented upstream and must be
  re-derived per client version.
- **uis[]**: the 2D orthographic draw batches that the engine emits for
  `ScreenGui` content. The engine uses one shader program for text, one
  for solid rects, one for images. Buffer uploads carry the vertex
  rectangles, from which absolute positions and sizes reconstruct.

None of these are stable across engine versions. Any real tap must
re-check its offsets every time `deps/pins.env` moves and must fail
gracefully (set `error` and return) rather than crash the host.

## Reader (Rhyolite)

Rhyolite polls `<status>.game.json` next to the status file it already
reads, at the same 500 ms cadence, and draws the inspector panel from
it. A missing file means "tap disabled" — not an error.
