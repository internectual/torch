# Torch

Torch is an in-progress C++20 reimplementation of the Tribes 2 client and
dedicated server. It includes a TorqueScript runtime, simulation and networking,
OpenGL rendering, audio, AI, mission loading, and demo playback. It is not yet a
complete drop-in replacement for the retail game.

Torch uses original Tribes 2 installation data at runtime; it does not bundle
replacement game assets. Asset and gameplay coverage is still under
development, so some original content may not yet work as expected.

## Requirements

- CMake 3.20 or newer
- A C++20 compiler (GCC 11+ or Clang 14+)
- SDL3, OpenGL, GLEW, GLU, OpenAL, libzip, libcurl, zlib, libvorbis, libmpg123,
  libgsm, SQLite3, and pthreads
- pkg-config for dependency discovery

FFmpeg development libraries are optional. When found, Torch enables its
FFmpeg-backed video decoding path.

On Linux, the client currently uses SDL's X11 video backend and needs an X11
session with a GLX-capable OpenGL driver. On Wayland desktops, XWayland must be
available.

### Linux dependencies

On Debian or Ubuntu:

```sh
sudo apt install cmake g++ pkg-config libsdl3-dev libglew-dev libopenal-dev \
                 libglu1-mesa-dev libvorbis-dev libmpg123-dev \
                 libcurl4-openssl-dev libgsm1-dev zlib1g-dev libzip-dev \
                 libsqlite3-dev
```

If you want FFmpeg support, also install `libavformat-dev`, `libavcodec-dev`,
`libavutil-dev`, and `libswscale-dev`.

## Build

### Linux

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

If `CMAKE_BUILD_TYPE` is omitted for a single-configuration generator, CMake
defaults to `Release`. To build and run the test suite:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Tests are enabled by default. For a production-only configuration that omits
test targets, add `-DBUILD_TESTING=OFF` when configuring.
The runtime lifecycle test uses `TORCH_TEST_DATA` (default `~/.torch`) for game
data and recordings. Point it at a usable Tribes 2 data tree; demo snapshot
tests skip when their recordings are not present.

### Packaging

After building, create the TGZ package with:

```sh
cpack --config build/CPackConfig.cmake -G TGZ -B build/packages
```

Packages contain the `torch`, `torch_server`, and `torch_wonemu` executables,
README, `LICENSE`, the optional UPnP worker, and default render-modifier rule
files. Install the runtime dependencies separately; game data is not bundled. To create a Debian package, provide maintainer metadata and install
`dpkg-deb`. Replace the example maintainer address with a real contact:

```sh
cpack --config build/CPackConfig.cmake -G DEB \
  -D CPACK_PACKAGE_CONTACT="Maintainer Name <maintainer@example.org>" \
  -B build/packages
```

### Windows cross-compile from Linux

The provided toolchain selects the MinGW-w64 compilers for a Windows
cross-build. The corresponding Windows versions of Torch's dependencies must
also be available in the MinGW sysroot. The toolchain file does not establish
that the Windows runtime is supported.

```sh
cmake -S . -B build-win \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-mingw64.cmake \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build-win --parallel
```

### macOS status

The current SDL/OpenGL platform layer requests the X11 video backend. macOS
build and runtime support have not been verified; the Linux instructions are
the maintained build path.

## Automatic UDP forwarding (Linux)

To let Torch request a temporary UPnP IGD mapping when you host a multiplayer
game, enable **Forward the hosted UDP port with UPnP** in the dev panel's
**Server hosting** settings, or set this in `torch.cfg`:

```ini
hook.server.upnp = 1
```

This is off by default. It applies to both `torch_server` and in-game listen
servers once they start accepting connections on a bound game port. Browsing,
joining games, single-player, and the separate WON services do not request a
mapping. Enable UPnP IGD on your router and install Python 3.9 or newer to use
this feature. Torch ships the helper (maintained from t2launch's
`runtime/upnp_igd.py`); `TORCH_UPNP_HELPER` optionally selects another copy.
Torch accepts discovery replies and sends mapping requests only to the IPv4
default gateway. It leaves existing mappings alone and requests removal of its
own finite lease when you stop hosting, disable the option, change ports, or
quit. If the router is unreachable during cleanup, the lease expires on its own.

`hook_option("server.public_address")` returns the router-reported WAN IPv4
while the lease is active, unless a manual address is configured via
`hook.server.public_address` (or the existing `wonPublicAddress` /
`TORCH_WON_PUBLIC_ADDRESS` when WON is enabled). This address does not override
what the server browser's master observes. A mapping exposes your game port to the Internet
but cannot bypass CGNAT, an upstream NAT or firewall, or a local firewall.

## Shazbot Vision

Torch can host the Shazbot Vision page (a live top-down tactical map, 3D orbit
view, scoreboard, events and chat) for whatever it is showing: a joined server or
a recording. It is view-only; there are no orders. Turn it on in the dev panel
(Pause key, Vision tab) or in `torch.cfg`:

```
hook.vision.enable = 1
hook.vision.port = 28998        # not a WON port (15104-15108)
hook.vision.bind_all = 0        # 1: reachable from other machines
hook.vision.view = off          # off | web | canvas
hook.vision.web_root =          # blank: assets/vision/web next to the executable or source tree
```

Open `http://127.0.0.1:28998/` in a browser. With `view = web` the game canvas
shows a card with that address and an Open button; with `view = canvas` the
canvas draws Vision itself (top-down Command Circuit with terrain relief, a
100 m grid, orbit camera, scoreboard, events and chat) from the same data the
page gets. The page is vendored under `assets/vision/web` (three.js and its
license included).

### Web player (the game canvas in a browser)

With Vision on, `http://127.0.0.1:28998/play.html` shows torch's own picture in a
browser, mirrored from the running game: the in-game view, the command circuit, the
lobby and menus, loading screens and every GUI, but not the developer panel. Torch keeps
playing in its own window as usual; the page is an extra viewer.

How it works: every OpenGL call that draws the canvas is also written to a compact
binary stream (`src/vision/gl_proto.h`) that the page replays on WebGL2 (`play.js`).
Native GL still executes everything, so nothing the game reads back from the driver
needs the browser. A page that joins late is brought up to date from the driver's own
objects (textures, buffers, shaders, vertex arrays, framebuffers): about 115 MB at
one mission's start. Shaders are rewritten from GLSL 3.30 to ES 3.00 on the way.

```
hook.vision.play = view      # off | view (watch only, default) | control (keyboard + mouse from the browser)
hook.vision.token =          # blank: made at start when bind_all is on; printed in the /play URL
```

**Controls and security.** `control` lets whoever is on the page type and click in your
game. On this machine only (the default) the socket accepts only pages served by torch
itself (the Origin must match), so another website cannot drive it. With `bind_all = 1`
the page needs the access token, and the link carries your keystrokes and screen over
plain HTTP: use it only on a network you trust.

**Differences from the native window** (the stream is not a video, it is the same
draw calls on another GL implementation): ReShade effects are switched off while a
page is connected (they need compute shaders); `glPolygonMode` wireframe and
`CLAMP_TO_BORDER` have no WebGL2 form (drawn filled / clamped to the edge); wide
lines draw one pixel wide; the page cannot resize torch's canvas, it scales the
picture to fit; and colour/filtering differ slightly between GL implementations.

## Render modifiers

The default rule files are `config/render-modifiers.datablocks.cfg` and
`config/render-modifiers.objects.cfg`. The first enables the example grid sky;
comment out its rules to keep each mission's own sky. The example requires
`zGridSkyBox.vl2`: include it in the game data's `base/` directory, or place it
in `<output>/base/` when using a ZIP game-data source. If the configured game
data does not contain it, Torch also looks for an existing copy in
`$T2LAUNCH_DIR/zGridSkyBox.vl2` or `~/t2launch/zGridSkyBox.vl2`. The sky's environment
map also uses the stock `lush.vl2`. The settings panel shows both rule paths
and the sky-rotation control together under Render modifiers.

## Post-processing (ReShade effects)

Torch runs ReShade FX shaders and ReShade preset files itself. ReShade the
program is Windows-only and cannot be loaded into a native OpenGL game, so
this is a compatible runtime built on ReShade's own effect compiler
(`third_party/reshadefx`, BSD-3). It needs an OpenGL 4.3 context; torch asks
for 4.5, then 4.3, and runs without effects on 3.3.

Put a checkout of the ReShade shader repositories under
`<output>/reshade-shaders/` (`Shaders/`, `Textures/`, `Presets/`) and set the
preset in `torch.cfg`:

    hook.postfx.preset = MyPreset.ini

Effects run after the 3D scene and before the HUD. Console commands:
`postfx_preset [name]`, `postfx_reload`, `postfx_list`, `postfx_toggle <technique>`,
`postfx_enable [0|1]`, `screenshot <path> raw` (a shot without effects), and `postfx_check` (compiles every effect in the shaders
folder and lists failures). The dev panel's Effects tab (Pause) loads, saves and
reloads presets, has a one-click "Cel-shade look" checkbox (copies the bundled `TorchCel.fx` and `Torch-Cel.ini` into the folders on first use, off by default, remembered in `torch.cfg`), adds any effect file from the shaders folder, switches techniques, and edits
each effect's settings with sliders. `hook.postfx.shader_path` may list several folders separated by `;` (packs such as
SweetFX and qUINT expect the shared `ReShade.fxh` headers from another pack's
folder). The folder options are `hook.postfx.shader_path`,
`hook.postfx.texture_path` and `hook.postfx.preset_path`.

sRGB sampling and writing (`SRGBTexture`, `SRGBWriteEnable`) work on RGBA8
targets, which SMAA needs. Old effect files that use `tex2Doffset`,
`tex2Dlodoffset` and `tex2Dgather` are mapped to the current intrinsics.

Stencil state (`StencilEnable` and friends) uses one stencil buffer shared by
all effects, as in ReShade.

Compute shader passes (`ComputeShader`, `DispatchSizeX/Y/Z`, `storage` textures,
`groupshared`, `barrier()`) run as GL compute programs.

Not supported: ReShade add-ons (`.addon` DLLs use ReShade's Windows host API). Depth is re-encoded for ReShade's linearisation, which
assumes the default `RESHADE_DEPTH_LINEARIZATION_FAR_PLANE` of 1000.

## Spectator tools and performance options

These are client-local. They change only what your own Torch draws or where
your own camera sits, so they never affect the network protocol, the
simulation, datablocks or other players, and retail 25034 and 24834 peers see
no difference.

| Command or option | Purpose |
|-------------------|---------|
| `camtour`, `quickcam`, `setFreeCamera` limits | All three refuse to run while connected to a game, spectating included. |
| `camtour [flags\|generators\|stations\|turrets ...]` | Fly the free camera in a slow orbit around mission objectives, grouped by kind and ordered to avoid zig-zagging. Ends with `camtour_stop` or F1. Uses the loaded mission, or in demo playback the objectives the recording has in scope when the command runs. |
| `quickcam_save <0-9>`, `quickcam <0-9>` | Save and recall camera positions. |
| `quickcam_show <0-9>`, `quickcam x y z tx ty tz` | Print a saved camera as text, or jump to a position pasted from chat. |
| `hook.render.view_screens = 1` | Dev-panel option (Rendering): draws every visible player's first-person view into the world as a screen held `hook.render.view_screen_distance` metres (default 4) in front of their eye, with edge lines back to the eye and a red reticle dot at the exact centre of the aim ray. It stays visible from third person, free camera and observer views, and is hidden when your camera is inside that player's view. The player you control or spectate shows their real PlayGui and NavHud (drawn to a texture each frame, so it appears one frame late). Other players show a crosshair and compass tape only, because their HUD state is not networked. With `hook.render.view_screen_picture` (default on, only matters when `view_screens` is on) that screen also shows the world from their eye, drawn by a second scene render each frame at up to 540 lines tall, so it costs frame time; their own body is left out of it. When the followed player's screen is not in front of the camera (for example you look through it in first person) the nearest other player's screen within 60 m gets the picture instead. Off by default. |
| `hook.render.object_cull = 1` | Experimental: skip static shapes outside the view frustum. Off by default; interiors, labelled, spinning, pickup, force-field and translucent objects are never skipped. |

`config/reshade-presets/Torch-Modern.ini` is a ready-made post-processing
preset (SMAA plus mild contrast-adaptive sharpening); see its header for setup.

`config/reshade-presets/Torch-Cel.ini` (with `config/reshade-shaders/Shaders/TorchCel.fx`) is a
cartoon look: depth-based ink outlines plus colour posterizing. It is screen-space only, so no game
file changes (safe on crctextures servers), client-only, and it adds no visibility advantage. Its
header lists the setup; `postfx_enable 0` turns it off.

## Game data and configuration

Torch needs an existing Tribes 2 installation. Without an override it looks
for a `data` directory beside the executable. Point `dataDir` in `torch.cfg`
to an extracted installation, or pass `-data` on the command line. ZIP data
directories are read without extracting them; use `#` to identify the root
prefix inside the archive. Nested VL2 archives are mounted from ZIP data.

For example:

```sh
./build/torch -data "$HOME/Downloads/t2-linux.zip#t2-linux/"
```

`torch.cfg` is read from the current directory, falling back to the executable's
directory. It uses simple `key = value` entries. Update its `dataDir` value if
the configured path does not match your Tribes 2 installation. Common settings
include:

| Setting | Purpose |
|---------|---------|
| `dataDir` | Extracted game directory or `archive.zip#prefix/` |
| `outputDir` | Writable runtime data, compiled scripts, and logs |
| `modPath` | Active mod data path |
| `initScript` | Startup TorqueScript file |
| `wonMode` | WON mode: `local`, `remote`, or `off` |
| `wonMasterSources` | Comma-separated master sources, such as `tribesnext,lan` |
| `t2Build` | Target build metadata, such as `25034` or `24834` |
| `t2DemoTag` / `t2DsoMarker` | Override release-specific demo and DSO markers |
| `demoMasterServer` | Optional master URL used only by `-demo-mode` |
| `demoAllowConnect` / `demoAllowWatch` | Player/observer connection policy in `-demo-mode` |
| `memPatch` | Memory patch policy: `off`, `warn`, or `write` |

Additional WON settings include `wonEndpoint`, `wonVerifier`, `wonBind`,
`wonAdvertise`, `wonBasePort`, `wonCdKeyPolicy`, `wonAutoEnroll`,
`wonRefreshTribesnext`, `wonAccountCreation`, `wonCdKeyProduct`,
`wonMotdEditors`, `wonStoreDirs`, `wonPublicAddress`,
`wonTribesNextMasterUrl`, `wonTribesNext`, and `wonServerTribesNextAuth`.
Rendering settings include `terrainLightmapResolution`, `enableDynamicShadows`,
`detailTextureCount`, `previewImg`, `canvasBg`, and `preload`; `netTrace` enables
network diagnostics. Matching `TORCH_WON_*` and `TORCH_T2_*` environment
variables can override WON and release settings; command-line options take
precedence over both.

For an extracted installation, a minimal configuration can look like:

```ini
dataDir = /path/to/tribes2
outputDir = ~/.torch
modPath = base
initScript = console_start.cs
wonMode = local
```

Command-line values override configuration values. The default output directory
is `~/.torch`; the default active mod path is `base`. The client writes
`console.log` in the output directory.

## Running

### Client

```sh
./build/torch
```

Run `./build/torch -help` for the full option list. Frequently used options:

| Option | Purpose |
|--------|---------|
| `-data <dir>` | Game data directory or ZIP root |
| `-output <dir>` | Runtime output and log directory |
| `-mod <path>` | Active mod path |
| `-width <pixels>`, `-height <pixels>` | Set the window dimensions |
| `-online` | Set the retail online startup flag |
| `-nologin` | Skip login/bootstrap transitions |
| `-demo <file.rec>` | Play a recording (`--demo` and `-playdemo` are aliases) |
| `-demo-mode` | Run stock scripts in Demo mode; does not play a recording |
| `-demo-master-server <url>` | Override the Demo-mode master URL; empty means LAN discovery |
| `-won <mode>` | Select `off`, `local`, or `remote` WON mode |
| `-won-server <host:port>` | Select a remote WON directory (implies `-won remote`) |
| `-won-master-sources <list>` | Select master sources, e.g. `tribesnext,lan` |
| `-won-verifier <file>` | Verify a remote server's root key |
| `-won-base-port <n>` | Set the first port used by the local WON emulator |
| `-won-bind <address>` | Set the local emulator's listen/advertise address |
| `-t2-build <n>` | Set target build metadata, e.g. `25034` or `24834` |
| `-preview <map>` | Load a map and take a screenshot |
| `-mapper <map>` | Load a mission for free-fly inspection |
| `-mapper-camera <n>` | Select an authored Observer camera |
| `-campos x y z`, `-camtarget x y z` | Set preview camera position and target |
| `-testshape <path>` | Load a native DTS shape |
| `-shapeviewer`, `-sv` | Open the stock shape browser |
| `-testdif <path>` | Load a DIF interior and report statistics |
| `-exec <file>` / `-e <file>` | Execute a TorqueScript file at startup |
| `-init <file>` / `-i <file>` | Set and persist the startup script |
| `-compile <file>` / `-c <file>` | Compile a TorqueScript file to DSO and exit |
| `-preload <files>` / `-p <files>` | Preload comma-separated scripts or GUIs |
| `-quit-after-frames <n>` | Exit after a bounded number of rendered frames |
| `-frametiming` | Write frame/network timing data to `frametimes.csv` |
| `-watermark <path>` / `-w <path>` / `-previewImg <path>` | Show a PNG watermark in previews |
| `-canvasBg <path>` | Set the GUI canvas background image |
| `-debug` | Enable debug logging |
| `-version`, `-v`, `--version` | Print the client version |
| `-help`, `--help`, `-h` | Show all options |

The client writes `TORCH-RUN-START` to stderr when its main loop begins.


### Offscreen rendering tests on Linux

To render a replay without opening a window, use SDL's offscreen EGL driver.
Put the replay under `base/recordings` in the isolated output directory first:

```sh
SDL_VIDEODRIVER=offscreen EGL_PLATFORM=surfaceless TORCH_TMPDIR=/path/to/test-output \
  ./build/torch -won off -nologin -data /path/to/tribes2 \
  -output /path/to/test-output -width 960 -height 540 \
  -demo recordings/example.rec -frametiming -quit-after-frames 2500
```

The renderer line in the log identifies the hardware or software driver that
actually ran. Compare the same replay timestamps in `frametimes.csv`, rather
than startup or menu frames. A no-window run is not a desktop presentation
benchmark.

### Dedicated server

```sh
./build/torch_server -mission TWL_Minotaur CTF
```

The dedicated server runs the stock server scripts without opening a client
window. It takes TorqueScript commands from stdin; `quit();` shuts it down. The
listening port is set by `$Host::Port` in server preferences.

Useful server options are `-mission <name> <type>`, `-serverprefs <file>`,
`-data <dir>`, `-mod <dir>`, and `-output <dir>`. Run
`./build/torch_server --help` or `./build/torch_server -h` for the full list.

### WON emulator

The client runs a local WON emulator by default; use `-won off` to disable it or
`-won remote` / `-won-server <host:port>` to use a remote directory. The
standalone `torch_wonemu` utility can run, ensure, or stop the local service and
manage local account setup; it is also included in packaged installs. For
example:

```sh
./build/torch_wonemu --ensure
./build/torch_wonemu --reserve-local-account playername
./build/torch_wonemu --generate-cd-key
./build/torch_wonemu --stop
```

### Remembered password

The login dialog's REMEMBER PASSWORD box works: after a successful login with it ticked, Torch stores the
password for that account, and the next launch fills in the account name and password. Nothing goes on the
command line, and nothing is written into game scripts, `ClientPrefs.cs` or logs.

- **Where it is kept:** the desktop keyring (Secret Service, through `secret-tool` from libsecret) when a
  session bus and `secret-tool` are available. Otherwise `~/.torch/credentials`, mode `0600`. That file is
  **not encrypted**: its only protection is the file mode, so anyone who can read your home directory or
  backups can read it. If you keep that file and want a keyring, install `secret-tool`; the next save moves
  the password there and removes the file entry.
- **Unticking the box** and logging in successfully forgets the saved password. A failed login leaves it alone.
- **Environment:** `TORCH_CREDENTIALS_DIR` moves the fallback file; `TORCH_CREDENTIAL_KEYRING=0` never uses the
  keyring. Account names are not case-sensitive.
- **Console:** `WONSavedPassword(name)` and `WONForgetSavedPassword(name)`.

Run `./build/torch_wonemu --help` for service, backend, and account options.

### Useful console commands

| Command | Purpose |
|---------|---------|
| `connect("host:port")` | Join a server |
| `watchServer <host:port>` | Connect as an anonymous observer |
| `loadMission <name>` | Load a local mission |
| `playdemo <path>` | Play a local `.rec` recording |
| `seekDemoBlock <index>` | Seek the active recording |
| `testshape <path>` | Load a native DTS shape |
| `quit` | Exit |

Observer connections send only recognized setup, scoreboard and replay
navigation requests. On a Shazbot replay, use the chat commands `!players`,
`!follow <ghost-id>` and `!free` to select a recorded player or return to the
free camera. Torch uses the server's orbit target and checks terrain clearance,
including when a followed player boards or leaves a vehicle. Scoped riders
use the vehicle model's seat node and the recorded action pose when those
updates are present. This is an external spectator camera, not the pilot's
cockpit. Local demo playback does not require a relay or WebSocket service.

The Recordings screen and `-demo` read both full retail formats (25034 and
24834) directly. Keep the usual Tribes 2 assets installed and put the `.rec`
in `base/recordings`. Torch chooses the playback format from the file header;
you do not need `-t2-build 24834` or a 25034 recording of the same map.
24834 uses the recording's original millisecond timing for playback and seeking.
This is playback support, not 24834 network hosting or recording support.

The experimental offline 25034 observer export finalizer is
`tools/finish_observer_rec.py`. It takes the capture prototype's assembled
opening snapshot and neutral-tick packet track, not a retail recording or a
raw network capture. It acknowledges the input ticks that replay creates, and
adds acknowledgement-only updates across silent stretches so stock playback
does not stop when its move queue fills. The stock client still needs the
recording's map and assets. This tool is not needed for a successful in-game capture.

In a compatible live Torch session, the stock **F3** / **F4** bindings
start and stop native 25034 recording once the mission is ready. Files go to
the selected output profile's `base/recordings`. Watch-only sessions capture
the observer camera. Active-player sessions record gameplay inputs and the
server's world updates, including when playing on a local listen server.
Recording requires a complete startup snapshot and is unavailable if
rebuilding that snapshot would carry pre-record chat or voice into the file.
A mission change needs a new snapshot. The playback client needs matching game
assets, including any custom skybox or map assets active during capture. Turn
off render/datablock overrides when hosting a recording meant for a stock
installation. Live recording does not change local demo-playback shortcuts
and does not write 24834 files. A 24834 target, or a custom recording tag,
rejects `startRecord` rather than producing a mislabeled file or silently
falling back to 25034. This does not restrict playback of either retail format.

In either format, **F3** opens the recorded roster. Players can be followed
while the recording supplies their position. A player without a current
position remains in the list as **Out of scope**; recorded observers are
listed separately. Scores appear when captured, including in recordings
that start mid-match. Seeking restores the roster at the selected time.
The Command Circuit uses the recorder’s team and target data. Its asset and
teammate lists reflect the recording; map positions are limited to targets
the recorder received. The viewer does not reconstruct unrecorded enemy
contacts or the opening enemy-visibility baseline.

`-demo-mode` and recording playback are separate states: `isDemo()` reports the
explicit Demo-mode client, while `isDemoPlaying()` is true only during `.rec`
playback. Selecting another build with `-t2-build` updates the build identifier,
demo tag, and DSO marker; it does not by itself add support for that build's
network packet or script-bytecode formats.

### Compiling TorqueScript

Torch can load native scripts for both 25034 and 24834, including when the
source is not installed. The console `compile("scripts/example.cs")` and
command-line `-compile scripts/example.cs` use Node.js to emit native bytecode
for the selected build. For example, add `-t2-build 24834` to produce a 24834 DSO
under `<outputDir>/<mod>/scripts/`. Without an override, the target is 25034.
Torch ignores its old, function-body-only `0x54534f02` cache files; they do not
replace TorqueScript source or a native DSO.

## Controls

| Key | Action |
|-----|--------|
| WASD + mouse | Move or control the free camera |
| Left click | Fire weapon |
| Right click | Alt-fire; cycle observer target in observer/demo mode |
| Space | Jump or jet |
| F1 | Toggle free camera |
| F2 | Orbit camera in demo mode |
| R | Cycle observer target |
| F3 | Open or close the target finder in local demo playback |
| F4 | Toggle first-person camera in local demo playback |
| P / `.` | Pause / advance one demo frame |
| Tab | Scoreboard |
| `~` | Console |
| Pause | Developer panel |
| Alt+Enter | Toggle fullscreen |
| Print Screen | Save the composed window under `screenshots/` and copy its path |
| F12 | Save a camera/mission snapshot as `snapshot.png` and copy its path |
| 1-3 | Select authored camera in mapper mode |
| 1-0 | Select weapon |
| Esc | Pause or quit |

In the observer target finder, type to search, use Up/Down to select, press
Enter to follow a target, and press Esc (or F3 during local demo playback) to
close it. The playback shortcuts do not override live gameplay bindings.
In mapper mode, Shift
speeds up the camera, Ctrl slows it down, and Space/Ctrl move vertically.
Torch reads the first connected joystick; buttons, axes, and the first POV hat
can be assigned through the stock control-binding screen.

## Source layout

- `src/core` — lifecycle, platform services, timing, and console
- `src/fs` — game data, archives, and path policy
- `src/script` — TorqueScript execution, native commands, and DSO support
- `src/sim` — client/server simulation, objects, physics, and networking
- `src/ai` — navigation graphs, path search, and bot behavior
- `src/render` — DTS/DIF/terrain loading, OpenGL rendering, GUI, and shadows
- `src/audio` — OpenAL effects and audio codecs
- `src/net` — Tribes 2 protocol, datablocks, ghosts, and queries
- `src/game` — player, weapons, missions, HUD, and demo playback
- `src/won` — local WON-compatible services and account backends

## License

MIT; see [LICENSE](LICENSE).
