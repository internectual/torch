# MapGenius rendering parity

The reference is [MapGenius commit 5078235411d1e85b015407b9ac4ae8027e629e36](https://github.com/exogen/t2-mapper/commit/5078235411d1e85b015407b9ac4ae8027e629e36).
The Dev Panel's MapGenius tab links to the repository and this revision.

## Verification scope

Torch builds with WebP and KTX2 support when the corresponding libraries are
available. The generated `MapGenius.vl2` supplies companion textures, render
profiles, lighting bundles and tree models. The engine mounts it after stock
archives. The original files remain available for fallback.

The shader validation test compiles and links the shared material, terrain,
water, precipitation, snow, reflection and shelter shaders when
`glslangValidator` is available. A local RiverDance smoke run also exercised
the reflection capture, snow drift geometry, shelter map and rain and snow
rendering paths. A Reversion smoke run initialized the storm renderer.
These checks establish that the paths run. Image comparisons are still needed
to establish visual agreement with the reference.

The `torch_mapgenius_settings` test checks the Dev Panel slider defaults,
ranges and steps against the pinned reference values and checks that each
setting has a rendering consumer. Set `MAPGENIUS_SOURCE_DIR` to the reference
checkout to additionally check its defaults and terrain falloff ranges.
Set `MAPGENIUS_TEST_VL2` to the generated archive to also load every
tree companion through the GLB reader in the parity test. The synthetic
tree test covers nested transforms, shared meshes, detail selection,
quantized normals and cyclic node references without external fixtures.

## Remaining visual differences

The following areas still need reference-image comparisons and additional
implementation before full visual parity can be claimed.

| Area | Current limitation |
| --- | --- |
| Water | River channels use depth-dependent color and body opacity, a cross-filtered bed height and a shallow refracted screen-space bed sample. The complete shoreline marks, cached and reprojected capture scheduling, and bank treatment still differ. Other water types, reflections and camera angles still need comparison. |
| Weather | Snow drift geometry and deposition use approximations. Rain exposure is a local height map and cannot represent every moving or overlapping surface. Rain uses MapGenius's authored-size width and sky-tint lighting formulas, though its streak geometry, density and exposure handling still differ. |
| Lightning | Torch renders seeded branching channels, pulses, contact glow and smoke. Channel handoffs, detailed cooling, contact geometry and cloud illumination still differ from MapGenius. |
| Atmosphere | Fog now samples extinction, shadows, cloud coverage and wind-driven noise along each view ray. MapGenius uses a filtered, lower-resolution volume atlas and additional fixture lighting. The two paths still need image comparisons. |
| Vegetation | Torch uses companion tree assets and procedural ground cover, including fallen leaves, twigs, gravel, a second grass band, broadleaf plants and hillside sod. Grass cover uses stable per-clump cutoffs, and meadow and mossy soil influence broadleaf placement. Tree scenes preserve node transforms and select the authored detail meshes. Canopy wind uses MapGenius's gust and strength response, with rain deflection on exposed leaf cards. Growth, ivy, hillside geometry and placement still differ. |
| Reflections | The RiverDance room probe and planar water reflections use different filtering and capture paths from MapGenius. |
| Materials | Terrain and interior lighting include approximate physical shading. Inspect the map views against reference assets to validate individual material profiles and texture channels. |

For local checks, build both `torch` and `torch_server`, then run
`ctest --test-dir build --output-on-failure -j1`. Tests requiring a retail
installation can use `TORCH_TEST_DATA` pointing to an extracted installation.
Some optional tests skip when their external fixtures are unavailable.

A local MapGenius viewer capture was obtained with the pinned checkout and
temporary viewer dependencies. A RiverDance view used the same eye, target and
800 by 489 canvas size as Torch. The viewer capture includes a 51-pixel header,
which was excluded when measuring the canvas. In the central water region at
canvas coordinates x=100..350 and y=360..460, Torch's RGB mean is
(63.5, 90.6, 63.8), compared with (60.2, 89.1, 62.9) in MapGenius. The broader
region x=60..400 and y=340..470 measures (64.0, 90.8, 64.4) in Torch and
(62.1, 90.1, 64.4) in MapGenius. The average colors are close, while visible
differences remain in surface detail, vegetation and precipitation. Weather
timing is not synchronized, so these means are diagnostic rather than a final
image-difference score.

The pinned MapGenius revision's final performance update adds per-instance
ground-cover distance filtering and avoids rewriting a frozen object's matrix
when two snapshots have the same rotation. Torch applies the MapGenius grass,
stone, root, vine, leaf and litter distance bands, includes the second grass
band out to 88 m with a five metre fade, and compacts per-instance visibility on the CPU before
the draw. Torch's normalized linear snapshot interpolation already leaves
identical rotation endpoints unchanged. MapGenius retains resident instance
rows and updates a compact slot attribute; Torch rebuilds a compact instance
buffer for each visible tile each frame. The culling result matches the
reference cutoff, while the buffer update strategy still differs.

## Latest verification run

The previous full CTest run passed all 128 tests; `torch_won_interop` was
skipped because its external fixture was unavailable. The ground-cover LOD,
MapGenius settings and shader tests passed. `torch_runtime_lifecycle` passed
after restoring `initScript = console_start.cs`; a stale temporary
`capture.cs` setting had prevented the dedicated server from running its
startup script. A RiverDance preview smoke run also completed and saved a
screenshot. `git diff --check` passes.

The subsequent ground-cover and riverbed changes passed the focused
ground-cover, settings and shader checks and the Torch build. Upstream HEAD
was checked against the pinned revision.

These checks establish that the current paths build and run, not that every
MapGenius scene looks identical. The water, weather and other visual gaps in
the table above remain open, and the RiverDance image comparison is not a
complete visual parity suite.

## Comparing frames

With Pillow installed, compare aligned screenshots using
`python3 tools/compare_mapgenius_frames.py REFERENCE.png TORCH.png`.
Use `--reference-crop X Y WIDTH HEIGHT` or `--torch-crop` to remove
viewer chrome. The script reports RGB error on the 0–255 scale, including
an error after a small blur. An optional `--max-mae` sets a local threshold.
Synchronize camera, weather and time before using a threshold for acceptance.

The final RiverDance preview produced a valid image after disabling the
temporary Mesa shader cache to work around host disk-quota errors. Against
the existing aligned reference capture, its mean absolute error was 17.77
and the blurred error was 17.21. The captures still show differences in
lighting, vegetation and water, and weather timing is unsynchronized.
Screenshot writes now check both the write and close results so a failed
write reports failure.
