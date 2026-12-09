# rhyoblox — C host

A clean, portable C11 host for the wasm2c-generated Roblox WebClient engine.
No browser, no C++, no Rust, no generated-source edits.

`main` is the default branch and the C host. `isolated-web-app` holds the older
Isolated Web App build under an unrelated history (root `7a9000c`, no merge
base with this one); it is not built and CI does not target it.

## Build

Requires CMake 3.20+, `zstd`, Python 3 and a C11 compiler. WebTransport is
ngtcp2 + nghttp3 + OpenSSL on every platform; OpenSSL development files are
optional for the host (without them the transport stays on its logging no-op
path) and CI installs them on Windows.

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Android (arm64-v8a phones), cross-compiled with the NDK; this is what
`.github/workflows/release-android.yml` runs:

```sh
ssl=$(tools/android/build-openssl.sh "$NDK" /tmp/openssl | tail -1)
cmake -G Ninja -S . -B build-android -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 \
  -DWEBLOX_USE_SYSTEM_DEPS=OFF -DWEBLOX_REQUIRE_WEBTRANSPORT=ON \
  -DOPENSSL_USE_STATIC_LIBS=ON -DOPENSSL_INCLUDE_DIR="$ssl/include" \
  -DOPENSSL_CRYPTO_LIBRARY="$ssl/lib/libcrypto.a" -DOPENSSL_SSL_LIBRARY="$ssl/lib/libssl.a"
cmake --build build-android --target rhyoblox   # librhyoblox.so
```

CMake reads `deps/pins.env`, downloads the pinned engine bundle and `WC.h` from
the Release named by `WASM_VERSION`, verifies SHA-256, and generates the import
stubs from `WC.h`.  All three `host-smoke` legs use the default O3; the macOS
O3 archive was published on 2026-12-05 and pinned, so no platform falls back
to O0.  See [`docs/CI.md`](docs/CI.md#host-smokeyml). It also downloads the pinned `native-dawn` v0.1.6 prebuilt,
verifies its SHA-256, and links it; `-DWEBLOX_DAWN_PREBUILT=OFF` is only for
bisecting a build without WebGPU. A passing smoke test prints `SMOKE_OK`.

### Windows: self-updating launcher

`scripts/rhyoblox.ps1` (with `scripts/rhyoblox.bat` as a double-click wrapper) is
a self-updating launcher for the Windows `latest` release. It checks the release
asset's `updated_at` against a local marker, downloads and extracts the bundle
only when it changed, then launches `rhyoblox.exe`. Install it once:

```powershell
ni "$env:USERPROFILE\rhyoblox" -ItemType Directory -Force | Out-Null
iwr https://raw.githubusercontent.com/PollutedHub/rhyoblox/main/scripts/rhyoblox.ps1 -OutFile "$env:USERPROFILE\rhyoblox\rhyoblox.ps1"
iwr https://raw.githubusercontent.com/PollutedHub/rhyoblox/main/scripts/rhyoblox.bat -OutFile "$env:USERPROFILE\rhyoblox\rhyoblox.bat"
```

Put the `.ROBLOSECURITY` value (one line) in `%USERPROFILE%\rhyoblox\cookie.txt`,
then double-click `rhyoblox.bat`. `rhyoblox.bat 189707` joins another place;
`rhyoblox.ps1 -NoUpdate` skips the update check. The launcher ships inside the
Windows zip too.

### Run a downloaded bundle

`build-host` publishes one archive per platform, `host-<platform>.tar.zst` (the
SDK) and `rhyoblox-<platform>.tar.zst` (the runnable client). Both are `.tar.zst`
and both are attached to the engine tag the host was built against; there is no
host version and no host tag. Each extracts to a single directory holding the
executable, its shared libraries and `data/meta.json`. Run the executable; the
working directory does not matter.

```sh
tar --zstd -xf rhyoblox-linux-x64.tar.zst
./rhyoblox-linux-x64/rhyoblox --place-id 1818
```

The option names are the ones `~/Boblox` and `~/Rum` use:

| Option | Meaning |
| --- | --- |
| `--place-id N` | place to join (default `189707`) |
| `--roblosecurity V` | a `.ROBLOSECURITY` value, or a `.ROBLOSECURITY=` header; `$ROBLOX_ROBLOSECURITY` also works |
| `--job-id ID` | join that server (game instance id) |
| `--window-size WxH` | initial window size |
| `--fps-cap N` / `--background-fps N` | frame caps (0 = off); background applies while unfocused or minimised |
| `--headless` | hidden window, no audio, low priority, 10 fps unless capped |
| `--mute` | no audio |
| `--title TEXT` | window title (e.g. the account) |
| `--status-file PATH` | JSON status every 2 s for a launcher |
| `--game-tap-file PATH` | JSON snapshot of live game state (self CFrame, players, UIs) at 10 Hz; defaults to `<status>.game.json`. See [`docs/GAME-TAP.md`](docs/GAME-TAP.md) |
| `--exit-on-leave` | close when the game leaves (opt-in) |
| `--self-test` | instantiate the engine, check the asset list, print `SMOKE_OK`, exit |
| `--input-test` | run the DOM keyboard/text-input contract test, print `INPUT_OK`, exit |
| `--version` | build commit, client version and engine pin |
| `--help`, `-h` | the same list |

With no `--self-test` or `--input-test` the client runs until the window closes or Ctrl+C.
`WEBLOX_RUN_MS` and `WEBLOX_RUN_TURNS` bound a run; every `WC_*` variable still
configures it, and a flag is only a spelling for the variable it sets
(`--place-id` → `WC_PLACE`, `--roblosecurity` → `WC_COOKIE`). Exit codes: 0
success, 2 bad option, 3 startup failed, 7 GPU device lost.

`rhyoblox --version` prints the commit the binary was built from, because the
host has no version of its own:

```
rhyoblox (linux-x64)
  commit  4e461be4aa9f (dirty)
  client  0.749.0.7491426
  engine  version-aef21dbbee1e453e-RobloxWebClient static O3
  wc.h    5f58ea91…
```

On Windows extract the tarball and run `rhyoblox.exe`; on macOS extract and run
`rhyoblox-macos-arm64/rhyoblox`. The macOS bundle is ad-hoc signed, **not
notarized** (notarization needs a paid Apple Developer account and a Developer
ID certificate), so Gatekeeper blocks a double-click on a downloaded copy.
Clear the download attribute once:

```sh
xattr -dr com.apple.quarantine rhyoblox-macos-arm64
```

Right-click → Open also works. WebGPU is built in: `data/meta.json`
is found beside the executable and Dawn is loaded through `$ORIGIN` (Linux) or
`@loader_path` (macOS). No installer is needed; a cookie is the only input the
bundle does not carry.

Offline: drop the bundle and header into `.cache/engine/` and point
`WEBLOX_ASSET_DIR` at it — nothing is fetched twice.

`cmake --install` writes the host package: `libwebloxhost.a`, the headers,
`rhyoblox.pc` and `meta.json`. Configure with the prefix it will be installed to,
because `rhyoblox.pc` bakes `CMAKE_INSTALL_PREFIX`. The engine is a separate
package extracted into the same prefix; see
[`docs/RELEASE.md`](docs/RELEASE.md). The package installs the pinned Dawn library next to
`libwebloxhost.a` and adds `-lwebgpu_dawn` to `rhyoblox.pc`, so a consumer gets
the real WebGPU backend; the runnable bundle keeps the same shared library
next to the executable. See [`docs/DAWN.md`](docs/DAWN.md).

## Engine modes

| Mode | Flag | What it does | Use |
| --- | --- | --- | --- |
| `prebuilt` | default | downloads `engine-<platform>-static-<opt>.tar.zst` selected by `WEBLOX_ENGINE_OPT`, links the static archive | all three platforms, shipping and O0 debugging |
| `source` | `-DWEBLOX_ENGINE_MODE=source` | downloads `generated-c.tar.zst`, compiles 688 MiB of C locally | generated-C validation, debugging |

`WEBLOX_ENGINE_OPT=auto` (the default) picks O3 for `prebuilt` and O0 for
`source`; both modes accept an explicit O0/O1/O2/O3. Shipped bundles are built
at O3 by `build-engine.yml`. The 0.749 O3 archives exist for all three
platforms. Linux (97,508,779 B, SHA-256 `79ed5670…`) and Windows (103,399,907 B,
`fbb83613…`) were rebuilt by run `47564885723` on 2026-12-05 and carry the trap
hook; macOS is still 120,740,121 B / `95621875…` from run `47445526632`: its
Apple-clang rebuild was cancelled at GitHub's 6 h job cap, and the leg now uses
Homebrew LLVM 18.1.8 (see Findings). Every extracted `WC.h` hashes to `5f58ea91…`, the same module
as the generated C. The O0 archives remain for the debug loop. The compiler is
not pinned, and two Linux O3 builds from the same clang 18.1.3 differ by 47% in
size, so an archive's size says nothing about its module — see
[`docs/ENGINE.md`](docs/ENGINE.md#the-toolchain-is-not-pinned). A host
built with `build-o3` (`cmake -S . -B build-o3`, default `auto`) boots to
`SMOKE_OK mem=4294967296`, `startup_ms=552`, `join: initialized dm` and exits
0.

Static is the only shipped shape: a `.a`/`.lib` has no export table, so the PE
65,535-symbol ceiling and the old DLL's missing-`wasm_rt_*` problem do not
exist. Whole-archive linking is required — see `docs/ENGINE.md`.

## Layout

| Path | What |
| --- | --- |
| `src/` | host sources; imports are named exactly as in generated `WC.h` |
| `src/host.h`, `src/guest.h` | guest-memory access; every address is a bounds-checked `u32` |
| `deps/wabt/` | WABT 1.0.42 runtime, pinned for ABI compatibility |
| `deps/pins.env` | every download hash, single source of truth |
| `cmake/FetchAsset.cmake` | hash-verified download and unpack |
| `tools/gen_stubs.py` | generates no-op imports from `WC.h` |
| `tools/cdp_join.py` | Chrome DevTools harness: answers the playtest gate, injects the cookie, records the page's wasm imports/exports and every page and worker request, websocket and WebTransport |
| `tools/dm_smoke.py` | local joined-client check: join, schema, DataModel and a non-black frame (needs a session cookie; not a CI leg) |
| `tools/make_overlay.py` | old-bundle atomic redirect + trap tracing; the new bundle needs no redirect |
| `tools/patches/` | pinned wasm2c patches for `1ef` generation |
| `tools/wasm2c/` | FetchContent project that builds the pinned, patched generator |
| `tools/apply_patches.py` | idempotent `tools/patches/*.patch` application |
| `tools/fsindex_to_meta.py` | converts the client index to the list `vfs.c` registers |
| `tools/wasm_imports.py` | audits the wasm import section against `WC.h` |
| `tools/engine_diff.py` | diffs two engine builds' import sets and named exports (wasm or `WC.h`) |
| `data/` | `WebClient.fsindex.txt` and the generated `meta.json` asset list |
| `tests/` | ctest unit tests; `guest_bounds` checks every guest-memory bound |
| `CMakePresets.json` | `default`, `debug` (source O0) and `bundle` (Dawn + GUI SDL3) |
| `LICENSE`, `NOTICE` | MIT for the host sources; third-party and Roblox-engine carve-outs |
| `.clang-format`, `.editorconfig`, `.gitattributes` | formatting and line-ending defaults |
| `.github/workflows/` | `build-engine.yml`, `build-host.yml`, `generate-c.yml`, `host-smoke.yml` |
| `cmake/meta.json.in`, `cmake/rhyoblox.pc.in`, `cmake/build_info.h.in` | the packaged host's engine pairing, full link line and build stamp |
| `.github/actions/verify-toolchain/` | the tool/repo check both host workflows share |
| `.github/actions/engine-release/` | the Release resolver both engine workflows share |

## Documentation

| File | Contents |
| --- | --- |
| [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) | the two blocks, import surface, fibers, threads, memory |
| [`docs/ENGINE.md`](docs/ENGINE.md) | engine pins, how it is built, symbol limits, update procedure |
| [`docs/DAWN.md`](docs/DAWN.md) | why Dawn is a pinned prebuilt, the platform archives, and the measured source-build attempts |
| [`docs/RELEASE.md`](docs/RELEASE.md) | release streams, artifact set, build order |
| [`docs/CI.md`](docs/CI.md) | all workflows in detail, dependency pinning |
| [`docs/IMPORTS.md`](docs/IMPORTS.md) | the import surface: which names are implemented, which are stubs, and how to audit a new header |
| [`docs/WEBTRANSPORT-STACK.md`](docs/WEBTRANSPORT-STACK.md) | libwtf/picoquic comparison and why ngtcp2 + nghttp3 stays |
| [`docs/ENGINE-SOURCE.md`](docs/ENGINE-SOURCE.md) | what is inside the wasm, the JS loader contract, the WebGPU discrepancy |
| [`docs/JOIN.md`](docs/JOIN.md) | gamejoin request, loader handoff, host pre-join, the replication stream |
| [`docs/FETCH.md`](docs/FETCH.md) | asset fetching: blocking vs JSPI imports, connection reuse, the content mirror and the engine-fetch cache |
| [`docs/RENDERING.md`](docs/RENDERING.md) | WebGPU-first decision, GL fallback gate, the visible-frame measurements |
| [`docs/ENGINE-UPDATE.md`](docs/ENGINE-UPDATE.md) | the per-client engine update runbook |
| [`data/README.md`](data/README.md) | the client asset index and how to regenerate it |
| [`docs/INEXPERIENCE.md`](docs/INEXPERIENCE.md) | `InExperience.rbxm` contents, bytecode layout, signatures |
| [`docs/ENGINE-ARTIFACTS.md`](docs/ENGINE-ARTIFACTS.md) | static-only decision, CI matrix, cross-platform gaps |
| [`docs/REFERENCE-BUILDS.md`](docs/REFERENCE-BUILDS.md) | builder history and its non-obvious decisions |
| [`docs/ENGINE-PRIOR-ART.md`](docs/ENGINE-PRIOR-ART.md) | native C-ABI compiler survey and why patched wasm2c wins |
| [`docs/HOST-PARITY.md`](docs/HOST-PARITY.md) | Pluto → Weblox module map and the host package |
| [`docs/ORACLE.md`](docs/ORACLE.md) | Chrome as the only oracle: procedure, outputs, rules of evidence |
| [`docs/IDEAS.md`](docs/IDEAS.md) | open ideas: embedding the asset list, host backlog, deferred engine work, what is reusable from `pluto-roblox` |
| [`AGENTS.md`](AGENTS.md) | rules for AI agents — documentation duty, hard constraints |

**Contributors and agents: update `docs/FINDINGS.md` in the same change that
produces a new finding.** Add a one-liner here if it should be visible from
the README.


## Findings

See [`docs/FINDINGS.md`](docs/FINDINGS.md) for the running log of measured
findings. Newest entries are first. Add new findings there (with a one-liner
here if it needs to be visible from the README).

- iPhone (arm64): `rhyoblox.framework` on the `ios-latest` release
  (`release-ios.yml`, Dawn from `build-dawn-ios.yml`), embedded in the
  Rhyolite iOS app; one game per app, 2 GiB guest without guard reservation,
  reports itself as Safari on an iPhone. See FINDINGS, "iPhone".
- Android (arm64): `librhyoblox.so` + `libSDL3.so` + native-dawn's Android
  Dawn, published as `rhyoblox-android-arm64.zip` on the `android-latest`
  release (`release-android.yml`); reports itself the way Chrome on Android
  does (mobile platform, `AndroidWebClientApp` flags, 1.31 pixel-ratio cap).
  The Rhyolite Android app installs and launches it. See FINDINGS, "Android".
- Main thread now starts with canBlock=0 as Chrome does (suspected cause of
  `RSL - panic: 4472ae0-Event,10`), 1 ms Windows timer tick, and a default
  `[freeze]` line explaining missing frames (2026-12-09).
- Error 260 / actions not reaching the server: QUIC I/O ran only between
  frames, so a long frame starved ACKs and retransmissions; it now runs on its
  own network thread (2026-12-08).
- `[net]` health line names a stalled WebTransport stream (the intermittent
  "actions do nothing" bug); new options `--job-id`, `--window-size`,
  `--fps-cap`, `--background-fps`, `--headless`, `--mute`, `--title`,
  `--status-file`, `--exit-on-leave`; exit code 7 = GPU lost (2026-12-08).
- `emwgpuDelete` never released Dawn objects, so D3D12 ran out of memory and
  the device was lost after a few minutes; deletes now release by type, the
  object table is a hash, plumbing traces need `WEBLOX_TRACE=1`, and a
  `[health]` line logs fps/hitches/GPU/memory/HTTP every 10 s (2026-12-08).
- Fetch completions ran guest `malloc` on main's instance from the HTTP
  worker, corrupting main's guest stack (the "unaligned atomic" freezes);
  guest calls now use the calling thread's instance, host pumps are
  trap-guarded, and the launcher updates safely with rollback (2026-12-08).
- The Windows curl had no zlib, so every gzip response from
  contentdelivery.roblox.com failed with curl error 61 and assets went missing;
  the pinned curl now links a pinned static zlib (2026-12-08).
- Random crashes with no output were native (host) crashes. Added a crash
  reporter (`crash-*.txt`/`.dmp`), fixed a websocket reconnect use-after-free,
  a curl message use-after-free, retry for dropped CDN fetches, and lazy-commit
  fiber stacks on Windows; the launcher now logs to `last-run.log` and decodes
  the exit code (2026-12-08).
- Per-client-version engine assets live only in upstream `kingdudely/Weblox`
  releases; this fork releases the host binary only. `WEBLOX_ASSET_REPO`
  defaults to upstream and must not be repointed at the fork (2026-12-08).
- Windows bundle must ship `libssl-3-x64.dll` and `libcrypto-3-x64.dll` (the
  exe links the slproweb OpenSSL import libs); without them a clean machine
  dies at load with `0xC0000135` before `main`, no output (2026-12-08).
- Windows host builds with the `clang` GNU driver (`CC=clang` via the
  `verify-toolchain` action), never `clang-cl`: only the GNU driver forwards
  `-Wl,/WHOLEARCHIVE:` to the linker, and that flag is what force-loads the
  engine archive (2026-12-08).
- GitHub Actions parses heredoc bodies inside `run:` blocks as YAML, so
  column-0 content silently fails the whole workflow before any job starts
  (empty `jobs` array, 404 logs) (2026-12-08).
- Present drops are zero; `WEBLOX_PRESENT_MODE=immediate` fixes perceived
  input/camera lag. Audio is ported via SDL3 with a lock-free SPSC ring buffer
  (~85 ms latency, matching ScriptProcessorNode quantum) (2026-12-07).
- The published Windows O3 bundle silently lacked WebTransport and died with
  `no available transport` after a successful join; `build-host` now fails the
  configure instead of publishing that binary (2026-12-07).
- Bundled VC++ 14.29 runtime DLLs crashed `MSVCP140.dll` on Windows 11; the
  packaging step now picks the newest VC redist directory (2026-12-07).
- slproweb removed the pinned OpenSSL 3.5.4 installer; 3.5.10 is served with a
  hash that disagrees with its published JSON (2026-12-07).
- wasm2rs 0.7.0 cannot transpile the Roblox WebClient: unsupported
  `I32x4MinS` (and MinU/MaxS/MaxU) SIMD ops. Engine stays on wasm2c; only the
  host is a Rust-port candidate (2026-12-07).
