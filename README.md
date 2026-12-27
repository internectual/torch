# Torch

Torch is a native C++20 reimplementation of the **Tribes 2** client and dedicated server. It runs the original game’s TorqueScript, simulation, networking, rendering, audio, AI, and demo playback — while adding modern tooling that retail T2 never had.

> **Status:** in active development (v0.1.0). Torch is not yet a full drop-in replacement for retail Tribes 2, but it already runs real gameplay, connects to unmodified servers, and supports a growing slice of original content.

Torch uses your existing Tribes 2 installation data at runtime. It does **not** bundle or replace game assets.

## What makes Torch different

- **Browser game canvas (Vision).** Serve the live game to a browser over HTTP/WebGL2 — watch it, or take the single browser control slot — while Torch keeps the real UDP connection to unmodified T2 servers. No WASM port, no Shazbot process. The browser replays native draw calls (including HUD/menus/Command Circuit), handles late-join snapshots, and degrades gracefully when a viewer falls behind. Torch audio stays native.
- **Modern rendering, opt-in.** A MapGenius-backed “Modern lighting” mode adds sky exposure/cloud-lit skies, moving cloud shadows, rippled water/shallows, weather surfaces (rain/snow/lightning response), ground cover, wind-swayed tree canopies, world post-processing, and tunable terrain/material/lighting controls. **Classic is the default**; switching is a live preference and doesn’t change simulation, fog ranges, or game data.
- **Built-in ReShade FX runtime.** Load ReShade `.fx` shaders and presets directly in Torch’s OpenGL renderer (no Windows injector). Toggle/reload effects, edit uniforms in the Dev Panel, ship with bundled presets (including a cel look), and capture raw screenshots without effects.
- **Spectator & demo tooling.** Free-camera tour around mission objectives (`camtour`), quickcam save/recall/share, third-person HUD monitor, observer target finder, and local playback/seek for retail **25034 and 24834** `.rec` demos (format auto-detected).
- **Live 25034 recording.** Record from a compatible live session (active player or watch-only) with F3/F4 bindings once the mission is ready; playback keeps roster, follow, seeking, and Command Circuit data where the recording captured it.
- **Networking & hosting QoL.** Local/remote/off WON modes, optional UPnP IGD port forwarding for hosted game ports, P2P mesh services (auth/master/community) with mesh identity backup/recovery and a mesh file-sharing panel, remembered passwords (desktop keyring or `0600` fallback), and TribesNext/LAN master sources.
- **Dev & operator tools.** Remote Telnet + TorqueScript debugger (listen or connect; SSH-tunnel friendly), offscreen rendering, render benchmark/smoke tools, render modifiers, object-cull option, and TorqueScript compile for 25034/24834 targets.

## Compatibility & support

| Area | Status |
|---|---|
| Game data | Requires an original Tribes 2 installation (extracted dir or ZIP root). Assets are not included. |
| Server compatibility | Native client/server talks the Tribes 2 UDP game protocol to unmodified servers. |
| Demo playback | Retail `.rec` playback for **25034 and 24834** (auto-detected from header). 24834 playback supported; 24834 network hosting/recording is not. |
| Live recording | Native **25034** recording in compatible live sessions (needs a complete startup snapshot; mission changes need a new snapshot). Target-build selection updates build metadata/DSO marker; it does not add arbitrary packet/script-format emulation. |
| Platform | **Linux (X11 + GLX-capable OpenGL)** is the maintained path. XWayland is needed on Wayland desktops. Windows is a MinGW cross-compile (you must provide Windows deps). macOS is unverified. |
| Graphics | OpenGL 3.3 baseline; ReShade/postfx and some modern paths need GL 4.3+ (Torch falls back gracefully). |

## Quick start (Linux)

```sh
# 1) Fetch the wonemu submodule
git submodule update --init

# 2) Build
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel

# 3) Point Torch at your Tribes 2 install and run
./build/torch -data /path/to/Tribes2
```

`torch.cfg` is read from the current directory (or the executable directory). Set `dataDir` there for a persistent config. The default output directory is `~/.torch` and logs go to `outputDir/console.log`.

### Replaying a live packet fault

On the first game-state, event or ghost parse fault in a live connection, Torch saves a private directory under `outputDir/packet-faults/` and prints its path in `console.log`. Keep both files together. `packet.bin` is the exact incoming datagram. `context.bin` contains earlier incoming game packets from that connection and timing markers for sends and moves. It omits outgoing payloads and movement inputs. **Incoming packets can contain private chat and player information.** Keep dumps local, delete them when finished, or set `TORCH_PACKET_DUMPS=0` before launching to disable capture.

Run the command printed in the log with the Torch executable you want to test. For example, from the source tree run

```sh
./build/torch --replay-packet-fault "$HOME/.torch/packet-faults/<directory-name>"
```

Replace `<directory-name>` with the saved folder name. Replay runs offline without launching the game. Exit status 0 means the same section failed at the saved block, 1 means the result changed, and 2 indicates invalid input.

## Requirements & build

### Dependencies

- CMake 3.20+, C++20 compiler (GCC 11+ / Clang 14+)
- SDL3, OpenGL, GLEW, GLU, OpenAL, libzip, libcurl, zlib, libvorbis, libmpg123, libgsm, SQLite3, pthreads, pkg-config
- Optional: FFmpeg dev libs (`libavformat`, `libavcodec`, `libavutil`, `libswscale`) for FFmpeg-backed video decoding

Debian/Ubuntu:

```sh
sudo apt install cmake g++ pkg-config libsdl3-dev libglew-dev libopenal-dev \
  libglu1-mesa-dev libvorbis-dev libmpg123-dev libcurl4-openssl-dev \
  libgsm1-dev zlib1g-dev libzip-dev libsqlite3-dev
```

### Build & test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Tests are enabled by default; add `-DBUILD_TESTING=OFF` for a production-only build. The full suite also uses Xvfb, Node.js, and Python 3.9+. Some tests need retail fixtures: set `TORCH_TEST_DATA` to an extracted T2 install with `base/` archives (defaults to `~/.torch`). Specific tests also look for recordings such as `base/recordings/treachery.rec`.

### Package

```sh
cpack --config build/CPackConfig.cmake -G TGZ -B build/packages
# Debian (install dpkg-deb; set a real maintainer contact)
cpack --config build/CPackConfig.cmake -G DEB \
  -D CPACK_PACKAGE_CONTACT="Maintainer Name <maintainer@example.org>" \
  -B build/packages
```

Packages include `torch`, `torch_server`, `torch_wonemu`, README/LICENSE, Vision web assets, the TorqueScript compiler, optional UPnP worker, render-modifier rules, and bundled ReShade presets/shaders. Install runtime deps and provide T2 game data separately.

### Windows cross-compile (from Linux)

```sh
cmake -S . -B build-win -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-mingw64.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build-win --parallel
```

The toolchain selects MinGW-w64 compilers; you must also provide Windows builds of Torch’s dependencies in the MinGW sysroot.

## Running

### Client

```sh
./build/torch -data /path/to/Tribes2
./build/torch -help
```

Common options:

| Option | Purpose |
|---|---|
| `-data <dir>` | Game data dir or `archive.zip#prefix/` |
| `-output <dir>` | Runtime output/log directory |
| `-mod <path>` | Active mod path |
| `-width <px>` `-height <px>` | Window size |
| `-online` / `-nologin` | Retail online startup flag / skip login bootstrap |
| `-demo <file.rec>` | Play a recording (`--demo`, `-playdemo` aliases) |
| `-demo-mode` | Run stock scripts in Demo mode (does not play a recording) |
| `-won <off\|local\|remote>` | WON mode |
| `-won-server <host:port>` | Remote WON directory (implies remote) |
| `-won-master-sources <list>` | e.g. `tribesnext,lan` |
| `-t2-build <n>` | Target build metadata (e.g. `25034`, `24834`) |
| `-preview <map>` / `-mapper <map>` | Screenshot a map / free-fly inspection |
| `-testshape <path>` / `-testdif <path>` | Inspect DTS shape / DIF interior |
| `-exec <file>` / `-init <file>` | Exec script at startup / set+persist init script |
| `-compile <file>` | Compile TorqueScript to DSO for selected build and exit |
| `-frametiming` / `-quit-after-frames <n>` | Write `frametimes.csv` / bounded run |
| `-debug` | Debug logging |

To join a server: `connect("host:port")` in the console (or `watchServer <host:port>` to observe).

The client prints `TORCH-RUN-START` to stderr when the main loop begins.

### Dedicated server

```sh
./build/torch_server -mission TWL_Minotaur CTF
```

Runs stock server scripts headlessly. Accepts TorqueScript commands on stdin (`quit();` to stop). Port comes from `$Host::Port`. Useful flags: `-mission <name> <type>`, `-serverprefs <file>`, `-data`, `-mod`, `-output` (`--help` for full list).

### WON emulator (`torch_wonemu`)

The client runs a local WON emulator by default. Use `-won off` to disable or `-won remote` / `-won-server` for a remote directory. The standalone utility manages the local service:

```sh
./build/torch_wonemu --ensure
./build/torch_wonemu --reserve-local-account playername
./build/torch_wonemu --generate-cd-key
./build/torch_wonemu --stop
```

## Configuration

`torch.cfg` uses simple `key = value` entries (CLI overrides config; matching `TORCH_WON_*` / `TORCH_T2_*` env vars can override WON/release settings, with CLI taking precedence).

Key settings:

| Setting | Purpose |
|---|---|
| `dataDir` | Extracted game dir or `archive.zip#prefix/` |
| `outputDir` | Writable runtime data, compiled scripts, logs (default `~/.torch`) |
| `modPath` | Active mod path (default `base`) |
| `initScript` | Startup TorqueScript |
| `wonMode` | `local`, `remote`, or `off` |
| `wonMasterSources` | Comma-separated masters, e.g. `tribesnext,lan` |
| `t2Build` / `t2DemoTag` / `t2DsoMarker` | Target build metadata / release-specific markers |
| `demoMasterServer` / `demoAllowConnect` / `demoAllowWatch` | Demo-mode master and connect policy (`-demo` playback unaffected) |
| `memPatch` | `off`, `warn` (default), or `write` for `memPatch(...)` calls |
| `netTrace` | Network diagnostics |

Minimal example:

```ini
dataDir = /path/to/tribes2
outputDir = ~/.torch
modPath = base
initScript = console_start.cs
wonMode = local
```

Useful runtime defaults (see `torch.cfg`): `hook.render.view_screens`, `hook.render.view_screen_picture`, `hook.postfx.preset/enabled`, render-modifier toggles, `hook.render.object_cull`, `hook.vision.*`.

## Feature guides

### Vision: browser game canvas + dashboard

Vision serves Torch’s own live session — the native game keeps speaking UDP to the real server.

1. Open **Dev Panel (Pause) → Vision** and enable serving.
2. Open the dashboard at `http://<host>:28998/` (default bind is local-only).

| Goal | Torch window | Browser |
|---|---|---|
| Mirror gameplay | **Game canvas** | **Watch game** / **Play game** |
| Play in browser, overview on desktop | **Vision here; game canvas in browser** | **Play game** |
| Play in Torch, overview in browser | **Game canvas** | **Open Vision** |

- `/play.html` is the full game canvas (HUD/lobby/menus/Command Circuit). Read-only by default; `?control=1` takes the single browser controller slot when `hook.vision.play = control`.
- Read-only Vision feed works without a token. When `bind_all` is on, Torch generates a token if none is set; game links from the Dev Panel include it.
- Serve only on trusted networks (plain HTTP). When a browser falls behind, stale draws are skipped but ordered resource updates are preserved; snapshots are chunked/paced and texture uploads are deduped/cached for recovery (not a video stream).
- ReShade is suspended on both canvases while a browser streams the game (effects reapply after). Game audio remains in Torch. Desktop-only effects (wireframe/wide lines) are limited by WebGL2.

```ini
hook.vision.enable = 1
hook.vision.view = off        # off|canvas (show Vision in native window)
hook.vision.play = view       # off|view|control
hook.vision.port = 28998
hook.vision.bind_all = 0      # local-only by default
hook.vision.token =
hook.vision.web_root =        # blank = bundled assets
```

### Modern rendering (MapGenius-backed, opt-in)

Enable in **Dev Panel → MapGenius → Modern lighting**. Classic is the default; Modern is rendering-only (no sim/fog-range/data changes, no commander-map effect). Settings persist via normal client prefs (`$pref::Torch::ModernLighting`).

Highlights: sky exposure + lit clouds, sun/sky/fog/haze controls, moving cloud shadows, rippled water reflections + terrain-aware shallows (normal water only; no water-level/collision changes), shadowed fog, weather surfaces (rain wetness/snow cover/lightning illumination driven by existing events), ground cover, wind-swayed tree canopies, and optional world post-processing (before HUD/menus; works in native GL and Vision WebGL2). Some features require Modern lighting and are limited to offline maps/recordings (not live connections/commander view) as noted in-game.

MapGenius overlay/assets: place generated `MapGenius.vl2` in `dataDir/base/` or `outputDir/base/` (output wins). Build/refresh it with:

```sh
python tools/build_mapgenius_vl2.py /path/to/t2-mapper/docs/base "$HOME/t2-linux/base/MapGenius.vl2"
```

(Requires the MapGenius checkout’s npm deps / `meshoptimizer` for tree GLB unpacking.) Optional texture-encoding overlay generation is supported via `tools/convert_texture_assets.py` then the same builder with `--additional-assets`. See `docs/mapgenius-parity.md` for the pinned reference, verification scope, and known visual differences.

Terrain relief is optional per material: place a tileable 128×128 RGBA PNG named `source.ext.torch-<crc32>.surface.png` next to the source texture in a mounted mod/VL2 (channels: tangent normal X/Y, roughness, height as data). Missing/invalid maps fall back to stock.

### Post-processing (ReShade FX)

Torch runs ReShade FX shaders/presets itself (ReShade’s effect compiler, BSD-3). Needs GL 4.3 context (asks for 4.5/4.3, falls back to no effects on 3.3). Effects run after the 3D scene and before HUD.

```ini
hook.postfx.preset = MyPreset.ini
# hook.postfx.shader_path / texture_path / preset_path (shader_path supports ';' separated packs)
```

Dev Panel **Effects** tab: load/save/reload presets, toggle techniques, edit uniforms, add shaders, enable the bundled `Torch-Cel` look. Console: `postfx_preset`, `postfx_reload`, `postfx_list`, `postfx_toggle <technique>`, `postfx_enable [0|1]`, `postfx_check`, `screenshot <path> raw`.

Bundled presets: `config/reshade-presets/Torch-Modern.ini` (SMAA + mild sharpening) and `Torch-Cel.ini` (+ `TorchCel.fx`). ReShade `.addon` DLLs are not supported.

### Spectator, camera, and HUD

All client-local (no protocol/sim/datablock impact; retail peers see no difference).

| Command / option | Purpose |
|---|---|
| `camtour [flags\|generators\|stations\|turrets ...]` | Orbit mission objectives in free cam (`camtour_stop` or F1 to end) |
| `quickcam_save <0-9>` / `quickcam <0-9>` | Save/recall camera positions |
| `quickcam_show <0-9>` / `quickcam x y z tx ty tz` | Print/share or jump to a position |
| `hook.render.view_screens = 1` | Aim wireframes for visible players |
| `hook.render.object_cull = 1` | Experimental static-shape frustum cull (off by default; interiors/labelled/moving/pickup/force-field/translucent never skipped) |

**Third-person HUD monitor** (Dev Panel → Settings): `hook.render.view_screen_picture` shows the followed player’s first-person view plus available PlayGui/NavHud (second scene render, up to 540px high). Wireframes/frame/aim lines are separate toggles; defaults off.

### Demos, recording, and observer

- **Playback:** `-demo <file.rec>` or the Recordings screen. Supports retail 25034 and 24834 (auto-detected; no `-t2-build 24834` needed). 24834 keeps original millisecond timing. Keep matching T2 assets installed; put `.rec` in `base/recordings`.
- **Observer:** `watchServer <host:port>` (sends only recognized setup/scoreboard/replay-nav requests). On a Shazbot replay: `!players`, `!follow <ghost-id>`, `!free`. Torch uses server orbit targets and terrain clearance (including vehicle mount/seat poses when scoped).
- **Live recording (25034):** in a compatible live session, F3/F4 start/stop native recording once mission-ready. Saves to `<output>/base/recordings`. Watch-only captures observer camera; active-player captures inputs + world updates (including local listen server). Requires a complete startup snapshot; mission change needs a new snapshot; stock playback needs matching assets. 24834/custom tags refuse `startRecord` (no mislabeled fallback). Local demo playback shortcuts are unchanged.
- **Demo UI:** F3 opens recorded roster (follow when position is known; out-of-scope/observers labeled). Scores/seek restore recorded state; Command Circuit reflects recorded team/target data (no reconstruction of unrecorded contacts).
- **Demo mode vs playback:** `-demo-mode` is the stock Demo client state (`isDemo()`); `.rec` playback reports `isDemoPlaying()`.

Offline export finalizer (experimental): `tools/finish_observer_rec.py` (works on capture-prototype packet tracks, not retail recordings/raw captures).

### WON, mesh, UPnP, credentials

**WON modes:** local emulator (default), remote (`-won remote` / `-won-server`), or off. Master sources: `tribesnext,lan` etc.

**P2P mesh (Dev Panel → WON → Local):** independently enable Auth/Master/Community backends, set bootstrap multiaddrs/sidecar, then Apply & save (`wonMeshAuth/Master/Community/GameAuth/Sidecar/Bootstrap` in `torch.cfg`). Auth adds a local sign-in ticket tied to your mesh key (see `mesh-login-PORT.json`; ticket rotates on restart). Master adds signed mesh rows. Community enables mesh IRC/presence (local DB tied to mesh identity; no private-record replication). Optional public player cards are opt-in (see wonemu P2P README). Mesh identity tools:

```sh
torch --mesh-identity --sidecar /path/to/won-mesh   # backup/restore mesh key (PySide6)
torch --mesh-files --sidecar /path/to/won-mesh      # share/download .rec/.ter with reachable peers
```

Mesh file sharing is a separate panel (its own key, interoperates with T2Launch Mesh Files). Downloads are SHA-256/length checked, never overwrite, and go only to a chosen folder. NAT reachability/relay not guaranteed. `TORCH_SERVER_MESH_AUTH=1` enables server-side mesh identity proof on admission (possession check at admission; legacy UDP traffic remains unchanged).

**UPnP (off by default):** forwards the hosted game UDP port via IGD when hosting/listen-serving.

```ini
hook.server.upnp = 1
```

Requires UPnP IGD enabled on the router and Python 3.9+. Torch uses a bundled helper (`TORCH_UPNP_HELPER` to override), talks only to the IPv4 default gateway, requests finite-lease cleanup on stop/disable/port change/quit, and never clobbers existing mappings. `hook_option("server.public_address")` reports the router WAN IPv4 while leased (manual overrides via `hook.server.public_address` / `wonPublicAddress` / `TORCH_WON_PUBLIC_ADDRESS`). UPnP does not bypass CGNAT/upstream NAT/local firewalls.

**Remembered password:** the login “Remember Password” box stores the password per account after successful login. Storage: desktop keyring via `secret-tool` (Secret Service) when available; otherwise `~/.torch/credentials` (mode `0600`, **not encrypted** — protect your home dir/backups). Unticking+successful login forgets it. Env: `TORCH_CREDENTIALS_DIR`, `TORCH_CREDENTIAL_KEYRING=0`. Console: `WONSavedPassword(name)`, `WONForgetSavedPassword(name)`.

### Remote console & TorqueScript debugger

Open **Dev Panel (Pause) → Telnet/Debugger** (connect mode) to a retail T2/Torch listener, or use Listen mode for existing tools. Enable listeners in the target process:

```ts
telnetSetParameters(28010, "console-password", "read-only-password");
dbgSetParameters(28011, "debugger-password");
```

Torch notes: optional read-only telnet password can observe but not execute; port `0` stops a listener; use distinct non-empty passwords; debugger frame 0 is current. Panel listens on loopback by default.

**Secure over SSH (recommended; legacy protocols are plaintext):**

```sh
ssh -N -L 127.0.0.1:28010:127.0.0.1:28010 -L 127.0.0.1:28011:127.0.0.1:28011 user@game-host
```

Then point your tool at local forwarded ports. SSH tunnels the unchanged protocol; Torch does not run an SSH server. For direct trusted-LAN access, Torch script entry points honor an explicit local IPv4 bind via `$Torch::RemoteDebugBind`.

### Render modifiers & asset overlays

- Render-modifier rules: `config/render-modifiers.datablocks.cfg` and `config/render-modifiers.objects.cfg` (Dev Panel shows paths). The example grid sky needs `zGridSkyBox.vl2` (and stock `lush.vl2`); place in game `base/` or output `base/`.
- ZIP data dirs are supported (`-data archive.zip#prefix/`); nested VL2 archives mount from ZIP data. Source ZIPs should remain read-only.
- Standalone `MapGenius.vl2` is mounted from `dataDir/base/` or `outputDir/base/` after stock archives (output copy wins).

## Controls

| Key | Action |
|---|---|
| WASD + mouse | Move / free camera |
| Left / Right click | Fire / alt-fire (alt-fire cycles observer target in observer/demo) |
| Space | Jump / jet |
| F1 | Toggle free camera |
| F2 | Orbit camera in demo mode |
| R | Cycle observer target |
| F3 / F4 | Demo target finder / first-person toggle (local demo playback); also live-record start/stop bindings in compatible live sessions |
| P / `.` | Pause / advance one demo frame |
| Tab | Scoreboard |
| `~` | Console |
| Pause | Developer panel |
| Alt+Enter | Toggle fullscreen |
| Print Screen | Save composed window to `screenshots/` and copy path |
| F12 | Save snapshot (`snapshot.png`) and copy path |
| 1-3 / 1-0 | Mapper camera select / weapon select |
| Esc | Pause / quit |

Observer target finder: type to search, Up/Down select, Enter follow, Esc/F3 close. Mapper: Shift faster, Ctrl slower, Space/Ctrl vertical. Joystick (first connected) can be bound via the stock binding screen.

## Useful console commands

| Command | Purpose |
|---|---|
| `connect("host:port")` | Join a server |
| `watchServer <host:port>` | Join as anonymous observer |
| `loadMission <name>` | Load local mission |
| `playdemo <path>` | Play local `.rec` |
| `seekDemoBlock <index>` | Seek active recording |
| `testshape <path>` | Load native DTS shape |
| `camtour` / `camtour_stop` | Objective orbit tour / stop |
| `compile("scripts/example.cs")` | Compile TorqueScript to native DSO |
| `quit` | Exit |

## Advanced / validation

<details>
<summary>Offscreen rendering, smoke tests, benchmarks, frame comparison</summary>

### Offscreen replay render (Linux)

```sh
SDL_VIDEODRIVER=offscreen EGL_PLATFORM=surfaceless TORCH_TMPDIR=/path/to/test-output \
  ./build/torch -won off -nologin -data /path/to/tribes2 \
  -output /path/to/test-output -width 960 -height 540 \
  -demo recordings/example.rec -frametiming -quit-after-frames 2500
```

Check the renderer line in the log for the actual driver. Compare `frametimes.csv` at matching replay timestamps (not startup/menu frames). No-window runs are not desktop presentation benchmarks.

### Rendering smoke test

```sh
TORCH_PUPPETEER=/path/to/node_modules/puppeteer \
  xvfb-run -a bash tests/modern_rendering_smoke.sh build/torch /path/to/Tribes2/base
```

Requires retail assets, Node.js+Puppeteer, Xvfb, xdotool, curl, Python 3. Exercises Modern stack on RiverDance, Classic bypass, stalled Vision viewer, and resize. Optional env knobs: `TORCH_KEEP_RENDER_SMOKE=1`, replay arg for cloud/water timing, `TORCH_REPLAY_REQUIRE_WATER=1`, snapshot stress/legacy/mixed flags (see script).

### Native rendering benchmark

```sh
TORCH_RENDER_BENCH=1 bash tests/modern_rendering_smoke.sh build/torch /path/to/Tribes2/base
```

Reports median/95th percentile frame intervals at 1920×1080 (swap wait counted separately). Use `TORCH_BENCH_WIDTH/HEIGHT`, `TORCH_BENCH_STOCK=1`, `TORCH_BENCH_ORDER=classic,all,all,classic` for comparisons on the same driver/resolution/fixture.

World-post microbenchmark: `SDL_VIDEODRIVER=offscreen build/torch_world_post_test --benchmark` (or `--fingerprint`).

### Frame comparison

```sh
python3 tools/compare_mapgenius_frames.py REFERENCE.png TORCH.png \
  [--reference-crop X Y W H] [--torch-crop X Y W H] [--max-mae N]
```

Reports RGB MAE (0–255) and blurred MAE; synchronize camera/weather/time before using thresholds.

</details>

## Source layout

- `src/core` — lifecycle, platform, timing, console
- `src/fs` — game data, archives, path policy
- `src/script` — TorqueScript runtime, native commands, DSO support
- `src/sim` — client/server simulation, objects, physics, networking
- `src/ai` — navigation, path search, bot behavior
- `src/render` — DTS/DIF/terrain loading, OpenGL rendering, GUI, shadows
- `src/audio` — OpenAL and codecs
- `src/net` — Tribes 2 protocol, datablocks, ghosts, queries
- `src/game` — player, weapons, missions, HUD, demo playback
- `src/won` — local WON-compatible services/account backends
- `src/vision` + `assets/vision/web` — Vision dashboard and browser game streaming
- `src/postfx` — ReShade effect runtime

## License

MIT. See [LICENSE](LICENSE).
