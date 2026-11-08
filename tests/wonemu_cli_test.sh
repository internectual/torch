#!/usr/bin/env bash
# torch_wonemu: ensure starts a service, a second ensure reuses it, a changed setting restarts
# it, stop ends it, and the CD key / reserve actions work. usage: wonemu_cli_test.sh <torch_wonemu>
set -eu
W=$1
DIR=$(mktemp -d)
PORT=21000
trap '"$W" --log-dir "$DIR" --base-port "$PORT" --stop >/dev/null 2>&1 || true; rm -rf "$DIR"' EXIT
BACKENDS='[{"kind":"native","auth":true,"master":true,"irc":true}]'

key=$("$W" --generate-cd-key)
[[ $key =~ ^[A-Z0-9]{4}(-[A-Z0-9]{4}){4}$ ]] || { echo "bad CD key: $key"; exit 1; }

"$W" --log-dir "$DIR" --reserve-local-account Reserved | grep -q "Reserved local account Reserved"

# Ports stay below the kernel's ephemeral range (32768+) so parallel tests cannot take them;
# a clash with another service just tries a different base.
started=0
for attempt in 1 2 3 4 5; do
    PORT=$((21000 + (RANDOM % 1000) * 10))
    COMMON=(--log-dir "$DIR" --base-port "$PORT" --client-binary /nonexistent --backends "$BACKENDS")
    out=$("$W" "${COMMON[@]}" --ensure 2>&1) || true
    echo "$out"
    if [[ $out == *"Ready (PID"* ]]; then started=1; break; fi
done
[[ $started == 1 ]] || { echo "first ensure did not start the service"; exit 1; }
out=$("$W" "${COMMON[@]}" --ensure 2>&1); echo "$out"
[[ $out == *"Reusing PID"* ]] || { echo "second ensure did not reuse"; exit 1; }
out=$("$W" "${COMMON[@]}" --no-account-creation --ensure 2>&1); echo "$out"
[[ $out == *"differs in account_creation"* && $out == *"Ready (PID"* ]] || { echo "changed setting did not restart"; exit 1; }
for f in keys.json verifier.der community.sqlite3 traffic.jsonl wonemu.log; do
    [[ -e "$DIR/$f" ]] || { echo "missing $f"; exit 1; }
done
[[ $(stat -c %a "$DIR/keys.json") == 600 ]] || { echo "keys.json is not owner-only"; exit 1; }
"$W" "${COMMON[@]}" --stop | grep -q "Stopping"
sleep 1
if "$W" "${COMMON[@]}" --stop 2>/dev/null; then echo "service still running after stop"; exit 1; fi
echo ok
