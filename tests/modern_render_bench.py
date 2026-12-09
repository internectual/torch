"""Run the isolated RiverDance frame benchmark started by modern_rendering_smoke.sh."""
import csv
import os
import re
import socket
import statistics
import sys
import time
from pathlib import Path

PREFERENCES = (
    "ModernLighting", "ShadowedFog", "WeatherSurfaces",
    "GroundCover", "WorldPostProcessing", "ModernCanopies",
)
PROFILES = {
    "classic": "000000", "modern": "100000", "fog": "110000",
    "weather": "101000", "cover": "100100", "post": "100010",
    "canopy": "100001", "all": "111111", "noPost": "111101",
    "noCover": "111011",
}
DEFAULT_ORDER = "classic,all,modern,fog,weather,cover,post,canopy,noPost,noCover,all,classic"


def connect(port):
    for _ in range(120):
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=1)
        except OSError:
            time.sleep(0.25)
    raise RuntimeError("Could not connect to the fixture console")


def read_until(sock, marker):
    data = bytearray()
    while marker not in data:
        chunk = sock.recv(65536)
        if not chunk:
            raise RuntimeError(f"The fixture console disconnected: {data[-1000:]!r}")
        data.extend(chunk)
    return data


def benchmark(port, root):
    order = os.getenv("TORCH_BENCH_ORDER", DEFAULT_ORDER).split(",")
    unknown = set(order) - PROFILES.keys()
    if unknown:
        raise ValueError(f"Unknown benchmark profiles: {', '.join(sorted(unknown))}")
    warm = float(os.getenv("TORCH_BENCH_WARM", "2"))
    seconds = float(os.getenv("TORCH_BENCH_SAMPLE", "4"))
    path = root / "out" / "frametimes.csv"
    with connect(port) as sock:
        sock.settimeout(15)
        read_until(sock, b"Enter Password:")
        sock.sendall(b"render-stack-fixture\r\n")
        read_until(sock, b"% ")
        number = 0

        def command(line):
            nonlocal number
            number += 1
            marker = f"BENCH_{number}".encode()
            sock.sendall(line.encode() + b' echo("' + marker + b'");\r\n')
            return read_until(sock, marker + b"\0")

        def count():
            result = command('frametiming("report");')
            match = re.search(rb"Frame timing: (\d+) frames", result)
            if not match:
                raise RuntimeError(f"Missing frame timing reply: {result[-1000:]!r}")
            return int(match[1])

        command("$pref::Video::disableVerticalSync = 1;")
        game_log = (root / "game.log").read_text()
        print(next(line for line in game_log.splitlines() if "Renderer: OpenGL" in line), flush=True)
        print("profile      frames       p50       p95    render     world      swap (ms)", flush=True)
        for name in order:
            command(" ".join(f"$pref::Torch::{pref}={value};"
                             for pref, value in zip(PREFERENCES, PROFILES[name])))
            time.sleep(warm)
            low = count()
            time.sleep(seconds)
            high = count()
            with path.open() as f:
                # The first interval includes the report's CSV write; drop
                # it and one following frame before timing steady draws.
                rows = list(csv.DictReader(f))[low + 2:high]
            sample = sorted(float(row["interval_ms"]) for row in rows)
            if len(sample) < 10:
                raise RuntimeError(f"{name}: only {len(sample)} frames; increase TORCH_BENCH_SAMPLE")

            def median(key):
                return statistics.median(float(row[key]) for row in rows)

            print(f"{name:12} {len(sample):6d} {statistics.median(sample):9.2f}"
                  f" {sample[round(0.95 * (len(sample) - 1))]:9.2f}"
                  f" {median('render_ms'):9.2f} {median('world_ms'):9.2f}"
                  f" {median('swap_ms'):9.2f}", flush=True)


if __name__ == "__main__":
    benchmark(int(sys.argv[1]), Path(sys.argv[2]))
