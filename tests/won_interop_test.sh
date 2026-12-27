#!/bin/sh
# Torch's WON client against t2launch's wonemu.py (skips when t2launch is absent).
# usage: won_interop_test.sh <won_interop_probe>
PROBE="$1"
T2L="${T2LAUNCH_DIR:-$HOME/t2launch}"
WRAPPER="$T2L/third_party/wonemu/python/wonemu.py"
[ -f "$WRAPPER" ] || WRAPPER="$T2L/wonemu.py"
[ -f "$WRAPPER" ] || { echo "t2launch WON wrapper not found; skipping"; exit 77; }
command -v python3 >/dev/null || exit 77
DIR=$(mktemp -d)
PORT=$((22000 + RANDOM % 9000))  # below the ephemeral range (32768+)
python3 "$WRAPPER" --log-dir "$DIR" --base-port "$PORT" \
    --backends '[{"kind":"native","auth":true,"master":false,"irc":false}]' >"$DIR/out.log" 2>&1 &
PY=$!
trap 'kill $PY 2>/dev/null; rm -rf "$DIR"' EXIT
i=0
while ! grep -q "Ready on" "$DIR/out.log" 2>/dev/null; do
    i=$((i + 1)); [ $i -gt 100 ] && { echo "wonemu.py did not start"; cat "$DIR/out.log"; exit 77; }
    kill -0 $PY 2>/dev/null || { echo "wonemu.py exited"; cat "$DIR/out.log"; exit 77; }
    sleep 0.1
done
OUT=$("$PROBE" 127.0.0.1 "$PORT" "$DIR/verifier.der" Tribes2Server Tribes2Server Tribes2Server) || { echo "$OUT"; exit 1; }
echo "$OUT"
case "$OUT" in OK*) exit 0;; *) exit 1;; esac
