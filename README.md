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
README, `LICENSE`, and default render-modifier rule files. Install the runtime dependencies separately; game data is
not bundled. To create a Debian package, provide maintainer metadata and install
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
reloads presets, adds any effect file from the shaders folder, switches techniques, and edits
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

Observer connections send the observer setup commands only; they do not send
player movement or arbitrary remote commands. Demo playback is local and does
not require a relay or WebSocket service.

`-demo-mode` and recording playback are separate states: `isDemo()` reports the
explicit Demo-mode client, while `isDemoPlaying()` is true only during `.rec`
playback. Selecting another build with `-t2-build` updates the build identifier,
demo tag, and DSO marker; it does not by itself add support for that build's
network packet or script-bytecode formats.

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
| F3 | Open observer target finder |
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
Enter to follow a target, and press Esc or F3 to close it. In mapper mode, Shift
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
