#!/usr/bin/env bash
set -euo pipefail

torch=$1
source_dir=$2
data=${TORCH_TEST_DATA:-"$HOME/t2-linux"}
if [[ ! -f "$data/base/scripts.vl2" ]]; then
    data="$HOME/.torch"
fi
if [[ ! -f "$data/base/scripts.vl2" ]]; then
    printf 'SKIP: no Tribes 2 install at %s\n' "$data"
    exit 0
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/torch-warrior-view.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/instance"

if ! timeout --kill-after=2s 60s xvfb-run -a env \
    TORCH_WON_MODE=off TORCH_PLAYER_VIEW_DIAG=1 TORCH_TMPDIR="$tmp/instance" \
    SDL_VIDEODRIVER=x11 SDL_AUDIODRIVER=dummy ALSOFT_DRIVERS=null \
    LIBGL_ALWAYS_SOFTWARE=1 \
    "$torch" -data "$data" -output "$tmp/output" \
    -exec "$source_dir/tests/warrior_player_view_smoke.cs" -nologin -debug \
    >"$tmp/run.log" 2>&1; then
    printf 'Warrior PlayerView smoke failed; log: %s\n' "$tmp/run.log" >&2
    while IFS= read -r line; do printf '%s\n' "$line" >&2; done <"$tmp/run.log"
    exit 1
fi

if ! grep -q "DTS: loaded 'bioderm_light'" "$tmp/output/console.log"; then
    printf 'Warrior Setup did not render its native bioderm_light preview\n' >&2
    while IFS= read -r line; do printf '%s\n' "$line" >&2; done <"$tmp/output/console.log"
    exit 1
fi

if ! grep -Eq 'Player preview bioderm_light: [1-9][0-9]* visible samples' "$tmp/output/console.log"; then
    printf 'Warrior Setup drew no visible player samples\n' >&2
    while IFS= read -r line; do printf '%s\n' "$line" >&2; done <"$tmp/output/console.log"
    exit 1
fi

if [[ ! -s "$tmp/output/warrior-preview.png" ]]; then
    printf 'Warrior Setup did not capture its preview frame\n' >&2
    while IFS= read -r line; do printf '%s\n' "$line" >&2; done <"$tmp/output/console.log"
    exit 1
fi

if [[ -n "${TORCH_WARRIOR_PREVIEW_ARTIFACT:-}" ]]; then
    cp "$tmp/output/warrior-preview.png" "$TORCH_WARRIOR_PREVIEW_ARTIFACT"
fi
