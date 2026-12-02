#!/usr/bin/env bash
set -euo pipefail

torch=$1
for dep in node Xvfb; do
    command -v "$dep" >/dev/null || exit 77
done
root=$(mktemp -d "${TMPDIR:-/tmp}/torch-dso-native.XXXXXX")
xvfb_pid=
cleanup() {
    [[ -n "$xvfb_pid" ]] && kill "$xvfb_pid" 2>/dev/null || true
    rm -rf "$root"
}
trap cleanup EXIT
Xvfb -displayfd 3 -screen 0 1024x768x24 -ac -nolisten tcp 3>"$root/display" >"$root/xvfb.log" 2>&1 &
xvfb_pid=$!
for _ in $(seq 1 50); do
    [[ -s "$root/display" ]] && break
    sleep .1
done
read -r display <"$root/display"

run_torch() {
    timeout --kill-after=3s 18s env DISPLAY=":$display" \
        TORCH_TMPDIR="$root" SDL_VIDEODRIVER=x11 SDL_AUDIODRIVER=dummy ALSOFT_DRIVERS=null LIBGL_ALWAYS_SOFTWARE=1 LP_NUM_THREADS=2 \
        "$torch" -data "$root/data" -mod base -output "$root/out" -demo-mode -nologin -won off "$@"
}

src="$root/data/base/scripts/autoexec"
out="$root/out/base/scripts/autoexec"
mkdir -p "$src" "$out"

for build in 25034 24834; do
    cat > "$src/native$build.cs" <<SCRIPT
function NativeProbe$build(%n) { if (%n < 2) return 0; return %n * 3 + 5; }
echo("native-$build:" @ NativeProbe$build(4));
SCRIPT
    compile_log="$root/compile$build.log"
    run_torch -t2-build "$build" -compile "scripts/autoexec/native$build.cs" >"$compile_log" 2>&1 || {
        cat "$compile_log"; exit 1;
    }
    grep -F "completed for build $build" "$compile_log"
    # Make runtime execution possible only from real compiled output.
    mv "$src/native$build.cs" "$root/compiled-source-$build.cs"
done

# A source-backed legacy cache must use the full source and must not be rewritten.
# An orphan must not be enumerated as a script, nor decoded even on explicit exec.
for name in orphan withSource; do
    printf '\002OST\000\000\000\000' >"$out/$name.cs.dso"
done
printf 'echo("full-source-top-level");\n' >"$src/withSource.cs"
printf 'echo("new-source-top-level");\n' >"$src/clean.cs"
cat > "$root/data/base/scripts/driver.cs" <<'SCRIPT'
for (%file = findFirstFile("scripts/autoexec/*.cs"); %file !$= ""; %file = findNextFile("scripts/autoexec/*.cs")) {
    echo("discovered:" @ %file);
    exec(%file);
}
echo("orphan-result:" @ exec("scripts/autoexec/orphan.cs"));
quit();
SCRIPT
run_torch -t2-build 25034 -exec scripts/driver.cs -quit-after-frames 2 >"$root/client.log" 2>&1 || {
    cat "$root/client.log"; exit 1;
}
log="$root/client.log"
grep -F "VM: loaded 'scripts/autoexec/native25034.cs.dso' v174" "$log"
grep -F "VM: loaded 'scripts/autoexec/native24834.cs.dso' v140" "$log"
for expected in native-25034:17 native-24834:17 full-source-top-level new-source-top-level orphan-result:0; do
    grep -Fx "[INFO] $expected" "$log"
done
if grep -Ei 'discovered:.*orphan|DSO marker 0x54534f02|float table truncated|cannot open script file|failed to load DSO' "$log"; then
    exit 1
fi
test ! -e "$out/clean.cs.dso"
cmp "$out/orphan.cs.dso" "$out/withSource.cs.dso"
