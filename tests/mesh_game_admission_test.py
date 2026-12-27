#!/usr/bin/env python3
"""Run the real UDP mesh-admission test with a disposable local wonemu."""
import argparse
import json
import os
from pathlib import Path
import random
import socket
import struct
import subprocess
import tempfile
import sys
import time


def read_exact(conn, size):
    data = bytearray()
    while len(data) < size:
        chunk = conn.recv(size - len(data))
        if not chunk:
            raise EOFError("truncated WON response")
        data.extend(chunk)
    return data


def ready(port):
    with socket.create_connection(("127.0.0.1", port), timeout=0.4) as conn:
        payload = b"T2LAUNCH-WONEMU/1 MESH_IDENTITY_PUBLIC"
        conn.sendall(struct.pack("<I", len(payload) + 4) + payload)
        size, = struct.unpack("<I", read_exact(conn, 4))
        if not 4 <= size <= 4096:
            return False
        data = read_exact(conn, size - 4)
        return b"\t" in data and not data.startswith(b"ERR")


def stop(process):
    if process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("loopback_test", type=Path)
    parser.add_argument("wonemu", type=Path)
    parser.add_argument("sidecar", type=Path)
    args = parser.parse_args()
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("T2LAUNCH_WON_", "TORCH_WON_", "WONEMU_", "WON_MESH_"))}
    env.pop("TORCH_SERVER_MESH_AUTH", None)
    with tempfile.TemporaryDirectory(prefix="torch-game-mesh-test.") as state:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.bind(("127.0.0.1", 0))
            game_port = sock.getsockname()[1]
        # Feed a real signed listing into wonemu before exercising its live
        # owner recheck. The sidecar still handles all regular IPC commands.
        sidecar = Path(state) / "fixture-sidecar"
        listing = json.dumps({"op": "announce_server", "server": {
            "address": f"127.0.0.1:{game_port}", "max_players": 16, "ttl_seconds": 60,
        }})
        sidecar.write_text(f"""#!{sys.executable}
import subprocess
import sys
with subprocess.Popen([{str(args.sidecar.resolve())!r}, *sys.argv[1:]],
                      stdin=subprocess.PIPE) as process:
    try:
        process.stdin.write({(listing + chr(10)).encode()!r})
        process.stdin.flush()
        for line in sys.stdin.buffer:
            process.stdin.write(line)
            process.stdin.flush()
    finally:
        process.stdin.close()
""")
        sidecar.chmod(0o700)
        env["HOME"] = state
        env["TORCH_MESH_TEST_PORT"] = str(game_port)
        diagnostics = []
        for attempt in range(4):
            port = random.randrange(22000, 31000, 10)
            log_path = Path(state) / f"attempt-{attempt}.log"
            args_list = [
                str(args.wonemu.resolve()), "--log-dir", str(Path(state) / str(attempt)),
                "--base-port", str(port), "--client-binary", "/nonexistent",
                "--bind-address", "127.0.0.1", "--advertise-address", "127.0.0.1",
                "--backends", '[{"kind":"native","auth":true,"master":true,"irc":true}]',
                "--mesh-sidecar", str(sidecar), "--mesh-listen", "/ip4/127.0.0.1/tcp/0",
            ]
            with log_path.open("w") as log:
                process = subprocess.Popen(args_list, stdin=subprocess.DEVNULL, stdout=log,
                                           stderr=log, env=env)
                try:
                    until = time.monotonic() + 6
                    service_ready = False
                    while process.poll() is None and time.monotonic() < until:
                        try:
                            service_ready = ready(port)
                        except (OSError, EOFError):
                            pass
                        if service_ready:
                            break
                        time.sleep(0.1)
                    if service_ready:
                        env["T2LAUNCH_WON_ENDPOINTS"] = f"127.0.0.1:{port}"
                        return subprocess.run([str(args.loopback_test.resolve())],
                                              env=env, cwd=state, timeout=180, check=False).returncode
                finally:
                    stop(process)
            diagnostics.append(log_path.read_text()[-3000:])
        raise RuntimeError("Could not start isolated wonemu:\n" + "\n".join(diagnostics))


if __name__ == "__main__":
    raise SystemExit(main())
