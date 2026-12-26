# Build and release packages

GitHub Actions builds x86-64 Linux and Windows packages. Pull requests run
builds. Pushing a tag beginning with `v` publishes a Torch release after both
platforms succeed. The Linux archive contains the client, server and
`torch_wonemu`, installed assets and SDL3. Other system runtime libraries and
Tribes 2 game data must be installed separately.

The `ci/release-builds` branch can publish a clearly marked Linux-only preview
when the Windows build fails. It is intended for initial build validation.

The standalone wonemu workflow builds the pinned `third_party/wonemu`
submodule independently of Torch. Tags beginning with `wonemu-v` publish its
packages after both platforms succeed. These tags and releases belong to the
Torch repository. The packages include the CLI, shared library and Python
wrapper. For the wrapper, add the package's `bin` directory to PATH, or set
`WONEMU_BIN` to the executable. `WONEMU_LIB_PATH` can override the library
location.

On the CI release branch, wonemu commit `510b0dbe` builds on both platforms.
Torch's Windows build still needs its own platform port. The Windows
diagnostic workflow reports missing POSIX headers and APIs across the
credential store, networking, filesystem and process handling code. Full
two-platform Torch releases remain gated on both builds succeeding.

The local working tree may still have a different submodule revision or
uncommitted changes. Check `git submodule status` before building.
