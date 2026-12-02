# Torch handoff: modernization and spectator tools

## Read this first (for the Claude CLI session picking this up)
You are a fresh session with full access to the user's machine, which the previous
chat session did not have. It could only write code and test pure headers. You can
build, run and look at things. Use that.

Where things are (all on the user's machine, paths as of 2026-11-30):
- Torch repo (work here): `/home/methodown/torch`. Build dir: `/home/methodown/torch/build` (Release, already configured).
- Game data Torch loads: `/home/methodown/Downloads/t2-linux.zip#t2-linux/` (set as `dataDir` in `/home/methodown/torch/torch.cfg`). Output/logs: `~/.torch`.
- Sibling project, same user, same goal family: `/home/methodown/t2launch` (Linux launcher plus LD_PRELOAD hook for retail Tribes 2; its own `HANDOFF.md`, `PLAN.md`, `README.md`). Torch shares `hook.*` option keys with it (`t2options.py`, `src/core/hook_options.h`).
- MapGenius source (the web viewer being borrowed from): `/home/methodown/t2-mapper` (also github.com/exogen/t2-mapper). Its base game scripts live under `docs/base/@vl2/scripts.vl2/scripts/`.
- Other project the user works on, not part of this task: `/home/methodown/shazbot` (a Tribes 2 bot; has a `CLAUDE.md` with its own rules, do not apply them to Torch).
- Test recordings already on disk: `/home/methodown/torch/build/*/*.rec` (for example `starfallen-gpu.*/treachery.rec`).

Suggested order:
1. `cd /home/methodown/torch && git status --short | wc -l` (expect ~90 lines of pre-existing changes; leave them alone).
2. Build and run tests (commands below), fix compile errors in the files this session touched.
3. Launch Torch offscreen or windowed on a test recording or mission and try `camtour`, `quickcam_save 1`, `quickcam 1`, and `hook.render.object_cull = 1` (README has the offscreen recipe).
4. Then pick up "Not wired yet" and "Not started" below.

Working rules inherited from the user: no commits or pushes unless asked; stay
client-local so retail 25034 and 24834 clients and servers are unaffected; keep
retail visuals as the default and put new rendering behind `hook.*` options; verify
before claiming anything works, and say whether it was built, unit-tested, or seen
running.

Ready-to-paste prompt for the CLI:
> Read /home/methodown/torch/HANDOFF.md fully, then continue from "First steps".
> Build torch, run ctest, and fix any compile errors in the changes listed there.
> Then verify the camtour/quickcam commands and the object_cull option actually
> work on a real mission or the recordings in build/, and report what you saw.
> Do not commit.

Written 2026-11-30 by a Claude chat session that could NOT build or run Torch
(sandboxed VM: no cmake, SDL3, GLEW or OpenAL, no network). Everything below
marked "unbuilt" was only checked by reading headers and by compiling the pure
headers standalone with g++. Start by building.

## Status after the CLI session (2026-11-30): read this before the older notes below
The "unbuilt" notes, "Suggested order", "First steps" and "Things to verify" sections are out of date.

Built (Release, no errors) and all 129 ctest tests passed after the last code change. Nothing committed.

Fixed in that session:
- Free camera is in Torque space during demo playback: `camtour`/`quickcam*` now respect that (`engine.cpp`).
- Tour no longer counts flag stands or `.dif` buildings (`flagbridge.dif` matched "flag").
- Tour uses `World::castStaticRay` for line of sight instead of a top-down height probe, and picks one
  clear orbit arc per stop (`CameraTour::chooseArc`). Each stop is logged to the console.

Seen running (offscreen, AMD GPU, mapper mode, Katabatic, still screenshots only):
- 2 flags, 4 generators, 18 stations, 4 large turrets framed; `sta07`/`sta12` rooms are very dark;
  the 2 sentry turrets are centred but tiny.
- Quick cams round-trip in the mission and in `treachery.rec` playback (checked before the arc change).
- `hook.render.object_cull`: no missing objects in 5 mission views; no measurable frame-time gain.
  Culled-object count is not instrumented. Not tried in a demo.

Open:
- Demo `camtour` now builds stops from ghosts (`demoTourSubjects` in `engine.cpp`) and follows the shown
  ghost's position. `treachery.rec`: 48 stops; only the first 8 were viewed: see the FOV note below for how they look. Ghost list is a snapshot of
  what is in scope at command time. Only one flag appeared; carried flags are not followed to the carrier.
  Following a moving ghost is built but has not been watched (unit test covers the Tour side only).
- Fixed with user approval: the recording's FOV is no longer applied while free cam is active
  (`game.cpp`, `!freeCamActive`), so tour and F1 free cam use the viewer's FOV. This was the cause of the
  zoomed demo views: re-captured, first 8 demo stops are all framed (one station room is very dark).
- Camera motion between screenshots (wall pull-in jumps) not watched. Other maps not checked.
- Line-of-sight ignores static shapes, only interiors, force fields and terrain.
- `Torch-Modern.ini` untested: SMAA.fx/CAS.fx were not found on this machine.
- Fixed: demo free cam treated Y as up (confirmed with real key presses on Xvfb: jump went north, D went
  up, mouse axes swapped, F1 restored a stale direction). Uses `freeCameraBasis`/`freeCameraAngles`
  (`input_parity.h`, tested in `parity_test`). Re-run with the same keys behaved correctly.
- `camtour`/`quickcam` now refuse while connected to a game, spectating included, and an active tour stops
  (`cameraCommandsAllowed`, `engine.cpp`). They had no check. NOT tested against a live server.
  Allowing spectators is the user's decision.
- `setFreeCamera` now uses the same rule (`LiveMovePolicy::shouldAllowCameraCommand`, `live_move.h`,
  checked in `network_loopback_test`); no callers found in the repo or `~/.torch` scripts. Connecting
  already clears free cam (`startLiveClient`). By code, `startLocalGame` creates no connection, so the
  rule allows it. NOT tested against a server.
- Fixed by code reading, not by listening: during demo free cam the audio listener got Torque-space `freeCamPos`
  although sounds use Y-up positions; the listener now converts with `Math::torquePointToYUp` (`game.cpp`,
  "Free camera toggle during demos" block). Still Torque space: the three `traceGhostSound` distance prints
  that use `freeCamPos` (debug output only).
- Command map right clicks (`treachery.rec` playback, real right clicks on Xvfb): no crash, task menus show for
  map icons, side-list rows and bare ground, and choosing an entry closes the menu. Fixed: in recordings there
  is no `ServerConnection` object, so the stock `issueCommand` got -1 from `ServerConnection.getSensorGroup()` and
  gave friendly targets the enemy list (Attack/Laze/Mortar/Bomb); `commander_map.cpp` now registers
  `ServerConnection::getSensorGroup` (the group the map colours by). Friendly targets now get Repair/Defend.
  NOT tested: a live server (the original retail crash), or a real click on an enemy-team target (none in scope in
  this recording). The enemy list was built by calling the stock `buildPopupCommands` from script with group 1
  vs the viewer's 2: Attack/Laze/Mortar/Bomb, as expected. Needs `mousedown`, ~1 s hold, `mouseup` under llvmpipe; `xdotool click` is lost.
- Remembered password (user request; nothing may be written into scripts on disk): `src/won/credential_store.*`
  keeps it in the Secret Service via `secret-tool` (password on stdin, never argv) with a 0600 file fallback
  (`~/.torch/credentials`, NOT encrypted). The stock `LoginPasswordBox.savePassword()` call (console_start.cs,
  after a successful login with `$pref::RememberPassword`) is now a native, `GuiLoginPasswordCtrl::savePassword`
  (`won_natives.cpp`); a successful login with the box unticked forgets it. `credential_script.h` is evaluated in
  memory to prefill the dialog; it also calls `LoginPasswordBox.setText` because a focused text edit does not
  re-read its variable. Tested: unit test (file, case folding, modes, fake `secret-tool`), real keyring via a
  throwaway account, and real dialog runs on Xvfb with the local WON emulator and a scratch prefs copy (prefill
  shows masked characters; save, forget on unticked, wrong password keeps it). NOT tested: Edit Account's
  `EA_NewPassword.savePassword()`, a locked keyring prompt (lookup times out after 8 s on the main thread), or
  KWallet/GNOME specifically (only the Secret Service here). `-online` is needed for the login dialog.
- User preference: heavy work as `nice -n 19 ionice -c3`, `-j1`/`-j2`; -j8 made the machine unusable.
- Offscreen recipe: copy `~/.torch/base/prefs` into `<output>/base/` (else the license dialog blocks
  `-mapper`), use `-width 1920 -height 1080`, `ALSOFT_DRIVERS=null`, `setDemoSpeed(0.1)` for treachery.rec.

## Goal (from the user)
Improve Torch's rendering, performance and polish without breaking compatibility
with retail Tribes 2 clients and servers (25034 and 24834). Torch is already very
close to retail pixels; add things retail can't do (like the 24834 support that
already exists) and borrow ideas from MapGenius (exogen/t2-mapper: free-fly and
observer cameras, camera tours of flags/stations/generators/turrets, auto-director,
quick cams, follow, timeline seek, jump to match events, shareable `?demo=&t=` links,
heatmaps, command circuit map).

Compatibility rule used: **client-local only.** No changes to the network protocol,
simulation, datablocks or anything a peer can observe. Defaults must keep the retail look.

## First steps
1. `git status`: the tree already had ~71 modified files and many untracked ones from
   earlier work before this session. Do not assume they are mine. Do not commit or push
   unless the user asks.
2. Build and test:
   `cmake --build build -j2 2>&1 | grep -E "error|FAILED"; ctest --test-dir build --output-on-failure`
3. Fix any compile errors in the files listed below (all unbuilt).
4. Game data: `dataDir` in `torch.cfg` is `~/Downloads/t2-linux.zip#t2-linux/`.

## What this session changed
Existing files (small additive edits; locate by the names in quotes):
- `src/core/engine.cpp` (+98): `#include "game/camera_tour.h"`; an anonymous-namespace
  block after `g_configPath` ("Spectator tools (client-local)") with `g_cameraTour`,
  `g_quickCams`, `yUpToTorque`, `tourGround`, `tickCameraTour`; console commands `camtour`,
  `camtour_stop`, `quickcam_save`, `quickcam`, `quickcam_show` registered just before
  `postfx_reload`; and one call `tickCameraTour(*g);` immediately before `g->update(dt);`
  in the client main loop.
- `src/game/game.cpp` (+18): includes `render/object_cull.h` and `core/hook_options.h`;
  in `World::render` a `cullFrustum` optional is built when `hook.render.object_cull` is
  on, and the render-queue loop skips plain static shapes outside the frustum.
- `src/core/hook_options.h`: new bool option `render.object_cull`, default 0.
- `CMakeLists.txt`: four `torch_add_unit_test` lines after `torch_render_rules_test`.
- `README.md`: new section "Spectator tools and performance options".

New files:
- `src/render/object_cull.h`, `tests/object_cull_test.cpp`
- `src/game/camera_tour.h`, `tests/camera_tour_test.cpp` (tours, quick cams)
- `src/game/spectator_director.h`, `tests/spectator_director_test.cpp` (auto-director)
- `src/game/spectator_link.h`, `tests/spectator_link_test.cpp` (share links)
- `config/reshade-presets/Torch-Modern.ini` (SMAA + CAS preset)

The four headers and their tests compiled and passed standalone with
`g++ -std=c++20 -Wall -Wextra -Isrc tests/<name>_test.cpp`. `hook_options_test` also passed
standalone. Nothing else was run.

## Things to verify (unbuilt or unconfirmed)
- Compile of `engine.cpp` and `game.cpp` edits. The helper block uses `Engine::instance().game()`,
  `game.hasWorld()`, `game.world().objects()`, `getFloorHeight(x, 10000.0f, -y)`, `Math::torquePointToYUp`,
  `Timer::now()`, `std::optional`; names were checked by grep only.
- `camtour` builds subjects from `world().objects()` using `className` and `shapeName`. Confirm
  these contain what `CameraTour::classify` expects on real missions (flags, generators,
  stations, turrets), and whether demo ghosts appear in `objects()` at all. If not, tours only
  work for mission-loaded modes (mapper, preview, local missions).
- Coordinates: the free camera is Y-up; Torque space is Z-up. Conversion is
  Torque (x,y,z) to Y-up (x,z,-y) via `Math::torquePointToYUp`; the inverse used for saving
  quick cams is Y-up (a,b,c) to Torque (a,-c,b). Check a saved cam round-trips.
- `tickCameraTour` stops the tour when free cam is inactive (F1 toggles it). Confirm that
  matches the intended feel and that `Game::setFreeCamTarget` (which also derives free-cam
  rotation) behaves well when called every frame.
- Object culling is conservative but unproven: `WorldObject::boundsRadius` is the farthest
  raw mesh vertex from the model origin (`World::addObject`), ignoring node transforms and
  animation, so the helper pads it (`radius * scale * 1.5 + 8`). Excluded from culling:
  interiors, force fields, `rotate`, `itemPickup`, translucent, and anything with a `label`.
  Compare screenshots with the option on and off, and measure with `-frametiming`
  (see README "Offscreen rendering tests on Linux").
- The preset's technique names (`SMAA@SMAA.fx`, `ContrastAdaptiveSharpen@CAS.fx`) are from
  memory of crosire/reshade-shaders. Run `postfx_check` to confirm they load.

## Not wired yet (pure logic exists and is tested)
- Auto-director (`SpectatorDirector::Director::update(candidates, now)` returns a ghost id to
  follow). Needs a per-tick list of candidates (id, pos, speed, alive, flag carrier, recent
  damage/kill times, objective distance, nearby count) and a way to follow a demo ghost.
  Relevant code: demo orbit camera and `demoObserveGhost` in `game.cpp`, `Game::demoOrbitCamActive`,
  and the F3 roster; Shazbot replays use `!follow <ghost-id>` (`src/net/observer_replay_control.h`).
- Share links (`SpectatorLink::format/parse`, MapGenius-style `demo=<file>&t=<sec>&cam=x,y,z,tx,ty,tz`).
  Needs a seek-by-time call and the current demo's file name; neither was found as a simple
  accessor in `game.h` (there is `seekDemoBlock`, `getDemoTime`). Demo names are validated as bare
  file names so a link cannot point playback at arbitrary paths; keep that.

## Not started
- Rendering quality (opt-in, retail look by default): gamma-correct lighting, AO, dithering to
  reduce fog banding, better distant detail. These touch shaders in `src/render/shader.cpp`,
  `terrain.cpp`, `dts_loader.cpp`; they need a GL context to test.
- Performance: the main loop sort in `World::render` recomputes distances in the comparator
  (precompute keys); batching/instancing; load times; profile first with `-frametiming` and
  `TORCH_PROFILE_SYNC_GL`.
- Polish: widescreen/HiDPI HUD scaling, settings panel, capture tools.
- MapGenius ideas not yet considered: jump-to-event timeline, heatmaps.

## Existing facts worth knowing
- Torch already has anisotropic filtering, mipmaps, MSAA, vsync, shadow maps, terrain frustum
  culling (`terrain_clip.h`), a ReShade-compatible runtime (`src/postfx`), demo/observer playback,
  F3 roster, orbit camera, free cam, mapper mode, and `hook.*` options edited in the dev panel.
- Terrain normals and splat/lightmap coordinates already mirror MapGenius (`terrain.cpp`).
- `HookOptions` keys are shared with t2launch (`t2options.py`); a key added only here is fine
  but will not exist there.
- The sibling project t2launch has its own rules (no new `.cs`, no edits to shipped game files,
  commit directly to main, never auto-launch the game to verify). Those rules are for t2launch,
  not necessarily Torch; ask the user before assuming they apply here.

## User preferences seen this session
- Wants real progress without a lot of questions, but did not answer scope or working-tree
  questions, so the session assumed: a few solid toggleable wins, edit in place, no commits.
- Cost-conscious about runs that burn time or tokens.

## View screens (`hook.render.view_screens`)
- Draws each player's first-person view as a screen in the world (src/render/view_screen.h, pass in Game::render before the demo path trail, `Game::captureViewScreenHud`). Geometry and compass ticks are unit-tested (torch_view_screen); a mirrored-screen sign bug was caught by that test and fixed.
- Seen running: demo playback on Xvfb, free camera behind the control player; the real HUD texture renders on that player's screen, unmirrored. TORCH_VIEWSCREEN_TRACE=1 logs how many capture pixels have alpha.
- World picture (`hook.render.view_screen_picture`): `Game::renderViewScreenPicture` runs Game::render a second time into an FBO with `viewPassActive_` set. In that pass: camera is the player's eye at 90 degrees, dt is 0, camera shake and chase queue are off, audio (applyShapeBaseAudio, footsteps) is skipped, the sun shadow map is reused from the main pass instead of regenerated, the viewed ghost is not drawn (so their weapon and arms are missing too), the HUD, GUI, commander capture and screen overlay are skipped, and telemetry zones are off. The jet and wake sound loops are left to run since they are state-based and idempotent.
- Seen running (demo on Xvfb, llvmpipe): the screen shows the terrain and sky from the player's eye with the HUD over it; the frame outside the screen rectangle differs from an option-off run by under one pixel (10% fuzz), so the main picture is unchanged.
- Camera-space bug (fixed): the orbit, recorder chase and authored observer cameras in `Game::render` mark their position as already Y-up (`cameraCoordinatesConverted`). The view pass supplies a Torque-space eye, so it must clear that flag or the picture comes from the wrong place (a flat tan wall in SES_Divinity). Checked A/B on the real GPU, demo paused at one instant: `TORCH_VIEWSCREEN_NOFIX=1` reproduces the old behaviour, default shows the corridor the player faces.
- Who gets the picture: the followed player (`viewScreenFollowedGhost`: spectated ghost, the `demoObserve` chase ghost, the orbited ghost, else the control ghost). When that screen is not in front of the camera (you look through it, as in first person online) the nearest other player's screen within 60 m gets it. `TORCH_VIEWSCREEN_TRACE=1` logs which ghost that is.
- Live (BLP, headless client with the saved login, `-online`): screens appear for other players, the followed player's own screen with picture and HUD shows in third person, and the trace shows the picture assigned to nearby players. Not seen: a nearby player's screen with its picture large in frame while in first person online.
- The dev-panel toggle needs Alt held to click when the mouse is captured; clicks without Alt do not reach the panel (the panel hint says so).
- NOT verified: frame cost (not measured), effects that spawn on a timer rather than on ghost state (they could double-spawn in the second pass; none seen), other players' generic crosshair and compass up close, a player in a vehicle or turret getting the right eye, and the ghosted Warrior Setup model seen once after a demo (not reproduced, not shown to be related).

## Live team IFF and render modifiers
- Live clients compare sensor groups for the allied or enemy triangle when no friendly mask exists (the server's masks never reach the client); recorded demos already did. `TORCH_NET_TRACE=1` prints `NavHud player` (viewer and target group, friend, colour) and `NavHud acquire` (name, target id, distance, visibleDistance, in range, edge, reticle distance) lines; `TORCH_HUD_ACQUIRE_TRACE=1` prints `HUD acquired`.
- Render modifiers: `render.datablock_rules_enabled` and `render.object_rules_enabled` (Bool, default on) switch each rules file on or off without touching its path; the legacy `T2LAUNCH_DATABLOCK_CONFIG` file follows the datablock switch. Torch-only keys.
