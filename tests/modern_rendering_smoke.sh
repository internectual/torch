#!/usr/bin/env bash
set -euo pipefail
if (( $# < 2 || $# > 3 )); then
    echo "Usage: xvfb-run -a bash $0 /path/to/torch /path/to/retail/base [retail-recording.rec]" >&2
    exit 2
fi
torch=$(realpath "$1")
stock=$(realpath "$2")
testDir=$(dirname "$(realpath "$0")")
driver="$testDir/modern_rendering_smoke.cjs"
bench=${TORCH_RENDER_BENCH:-0}
recording=
if [[ $# == 3 ]]; then
    recording=$(realpath "$3")
    [[ -f "$recording" ]] || { echo "Missing recording: $3" >&2; exit 1; }
    driver="$testDir/modern_replay_seek.cjs"
fi
if [[ "$bench" == 1 && -n "$recording" ]]; then
    echo "The rendering benchmark uses a fixed RiverDance camera, not a recording." >&2
    exit 2
fi
root=$(mktemp -d)
game=
cleanup() {
    if [[ -n "$game" ]]; then kill "$game" 2>/dev/null || true; wait "$game" 2>/dev/null || true; fi
    if [[ ${TORCH_KEEP_RENDER_SMOKE:-0} == 1 ]]; then
        echo "Fixture retained: $root"
    else
        rm -rf "$root"
    fi
}
trap cleanup EXIT
mkdir -p "$root/data/base" "$root/out/base/prefs"
for archive in base badlands desert ice interiors lava lush missions scripts shapes skins textures; do
    [[ -f "$stock/$archive.vl2" ]] || { echo "Missing $stock/$archive.vl2" >&2; exit 1; }
    ln -s "$stock/$archive.vl2" "$root/data/base/$archive.vl2"
done
mapgenius=0
if [[ ${TORCH_RENDER_SMOKE_MAPGENIUS:-1} != 0 && -f "$stock/MapGenius.vl2" ]]; then
    ln -s "$stock/MapGenius.vl2" "$root/data/base/MapGenius.vl2"
    mapgenius=1
fi
if [[ -n "$recording" ]]; then
    mkdir -p "$root/data/base/recordings"
    cp -- "$recording" "$root/data/base/recordings/fixture.rec"
elif [[ "$bench" != 1 || ${TORCH_BENCH_STOCK:-0} != 1 ]]; then
python3 - "$root/data/base" <<'PY'
# Tiny deterministic fixture data attached to exact stock terrain texture bytes.
import pathlib, re, struct, sys, zipfile, zlib
base = pathlib.Path(sys.argv[1])
def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
header = struct.pack(">IIBBBBB", 128, 128, 8, 6, 0, 0, 0)
rows = b"".join(b"\0" + bytes(v for x in range(128) for v in
    (104 if x % 16 < 8 else 152, 128, 155, 144)) for y in range(128))
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")
for archive in ("lush", "textures"):
    with zipfile.ZipFile(base / (archive + ".vl2")) as z:
        for name in z.namelist():
            if re.fullmatch(r"textures/terrain/lushworld\.(rocklight|lakebed|dirtmossy|grassmixed)\.png", name, re.I):
                target = base / (name + f".torch-{zlib.crc32(z.read(name)):08x}.surface.png")
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(png)
PY
fi
read -r vision console < <(python3 - <<'PY'
import socket
s = [socket.socket(), socket.socket()]
for x in s: x.bind(("127.0.0.1", 0))
print(*(x.getsockname()[1] for x in s))
PY
)
cd "$root"
width=800 height=540 visionEnabled=1 video=x11 software=1
timing=()
if [[ "$bench" == 1 ]]; then
    width=${TORCH_BENCH_WIDTH:-1920} height=${TORCH_BENCH_HEIGHT:-1080}
    visionEnabled=0 video=${SDL_VIDEODRIVER:-offscreen} software=${LIBGL_ALWAYS_SOFTWARE:-0}
    timing=(-frametiming)
    export TORCH_FRAMETIMING_SYNC_GL=1
fi
if [[ -n "$recording" && ${TORCH_SNAPSHOT_MIXED:-0} == 1 ]]; then
    # Three software WebGL canvases share SwiftShader in this test.
    width=480 height=320
fi
cat >torch.cfg <<CFG
initScript = stack.cs
videoWidth = $width
videoHeight = $height
fullscreen = 0
hook.vision.enable = $visionEnabled
hook.vision.play = view
hook.vision.port = $vision
hook.vision.bind_all = 0
enableDynamicShadows = 1
CFG
cat >data/base/stack.cs <<CS
\$pref::CloudsOn = 1;
\$pref::skyRotationSpeed = 0;
\$pref::Torch::ModernLighting = 1;
\$pref::Torch::ModernWater = 1;
\$pref::Torch::ModernTrees = 1;
\$pref::Torch::ModernRain = 1;
\$pref::Torch::ModernLightning = 1;
\$pref::Torch::ShadowedFog = 1;
\$pref::Torch::WeatherSurfaces = 1;
\$pref::Torch::GroundCover = 1;
\$pref::Torch::WorldPostProcessing = 1;
\$pref::Torch::ModernCanopies = 1;
function stackRenderMode(%mode) {
    \$pref::Torch::ModernLighting = %mode;
    echo("STACK_MODE_" @ \$pref::Torch::ModernLighting);
}
telnetSetParameters($console, "render-stack-fixture", "");
CS
if [[ -z "$recording" ]]; then
    cat >>data/base/stack.cs <<'CS'
loadMission("RiverDance");
setFreeCamera(-135, 94, 372, -96, 69, 455);
setPrecipitation(0, 0.65);
CS
fi
HOME="$root" TORCH_TMPDIR="$root" SDL_VIDEODRIVER="$video" SDL_AUDIODRIVER=dummy ALSOFT_DRIVERS=null \
    LIBGL_ALWAYS_SOFTWARE="$software" LP_NUM_THREADS=3 \
    "$torch" "${timing[@]}" -won off -nologin -data "$root/data" -output "$root/out" -width "$width" -height "$height" \
    >game.log 2>&1 &
game=$!
if [[ "$bench" == 1 ]]; then
    python3 "$testDir/modern_render_bench.py" "$console" "$root" || { tail -45 game.log >&2; exit 1; }
    if [[ ${TORCH_BENCH_STOCK:-0} != 1 ]]; then
        grep -q 'Modern terrain: loaded' game.log
    fi
    if [[ "$mapgenius" == 1 ]]; then
        grep -q 'Modern terrain: loaded MapGenius macro normal' game.log
    fi
    exit 0
fi
for i in {1..150}; do
    kill -0 "$game" 2>/dev/null || { tail -60 game.log >&2; exit 1; }
    { [[ -n "$recording" ]] || grep -q 'Map loaded: RiverDance' game.log; } && curl --noproxy '*' -fs --max-time 1 \
        "http://127.0.0.1:$vision/play.html" >/dev/null && break
    sleep .25
done
node "$driver" "$vision" "$console" "$game" "$root" || { tail -65 game.log >&2; exit 1; }
if grep -qE 'Shader compile error|Failed to load (default|terrain|water|sky|cloud) shader' game.log; then
    tail -65 game.log >&2
    exit 1
fi
if [[ -n "$recording" ]]; then
    grep -q 'Protocol: 0x00330004' game.log
else
    grep -q 'Modern terrain: loaded' game.log
    if [[ "$mapgenius" == 1 ]]; then
        grep -q 'Modern terrain: loaded MapGenius macro normal' game.log
    fi
fi
