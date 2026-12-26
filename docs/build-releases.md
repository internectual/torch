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

The current pinned wonemu source uses POSIX APIs and its native Windows build
is not yet supported. Windows packages and full two-platform releases remain
blocked until that dependency and Torch's platform code are ported. Updating
the submodule to a commit containing the port is required before tagging a
full release.
