"""Exercise the Developer Panel's outbound transport against Torch or stock Tribes 2."""
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

FIXTURE = """function torchProbeOuter() {
    %local = 31;
    torchProbeInner();
    echo("TORCH_DEBUG_DONE");
}
function torchProbeInner() { %local = 13;
    echo("TORCH_DEBUG_INNER");
    echo("TORCH_DEBUG_CONTINUED");
}
"""


def available_ports():
    with socket.socket() as a, socket.socket() as b:
        for s in (a, b):
            s.bind(("127.0.0.1", 0))
        return a.getsockname()[1], b.getsockname()[1]


def wait_for_banner(port, child):
    until = time.monotonic() + 30
    while time.monotonic() < until and child.poll() is None:
        try:
            with socket.create_connection(("127.0.0.1", port), 0.25) as s:
                s.settimeout(0.5)
                banner = b""
                while len(banner) < 128:
                    chunk = s.recv(128)
                    if not chunk:
                        break
                    banner += chunk
                    if b"Enter Password:\x00" in banner:
                        return
        except OSError:
            pass
        time.sleep(0.05)
    raise AssertionError("Engine did not send the retail Telnet banner")


def expect_data(sock, expected):
    collected = b""
    while expected not in collected:
        chunk = sock.recv(8192)
        if not chunk or len(collected) > 65536:
            raise AssertionError((expected, collected))
        collected += chunk
    return collected


def check_torch_wire(telnet_port, debugger_port):
    host = "127.0.0.1"
    with socket.create_connection((host, telnet_port), 3) as admin, \
         socket.create_connection((host, telnet_port), 3) as monitor:
        for sock in (admin, monitor):
            assert expect_data(sock, b"Enter Password:\x00").startswith(b"Tribes 2 Telnet\r\n\r\n")
        admin.sendall(b"torch-test\r\n")
        expect_data(admin, b"\r\n% ")
        monitor.sendall(b"torch-view\r\n")
        expect_data(monitor, b"Connected.\r\n")
        monitor.sendall(b'echo("MONITOR_ONLY_BAD");\r\n')
        expect_data(monitor, b"\r\n")
        admin.sendall(b'echo("LEGACY_" @ "OUTPUT");\r\n')
        assert b"MONITOR_ONLY_BAD" not in expect_data(monitor, b"LEGACY_OUTPUT\x00\r\n")
    with socket.create_connection((host, debugger_port), 3) as dbg:
        dbg.sendall(b"torch-")
        dbg.sendall(b"test\r\nEVAL probe 0 20+22\r\n")
        assert expect_data(dbg, b"EVALOUT probe 42\r\n").startswith(b"PASS Connected.\r\n")


def check(probe, executable, retail_data=None, retail_client=False, torch_client=False):
    telnet_port, debugger_port = available_ports()
    with TemporaryDirectory(prefix="torch-remote-interop.") as name:
        root = Path(name)
        data = root if retail_data else root / "data"
        scripts = data / "base" / "scripts"
        scripts.mkdir(parents=True)
        (scripts / "remoteprobe.cs").write_text(FIXTURE)
        if retail_data:
            profile = root / ".loki" / "tribes2" / "base" / "scripts"
            profile.mkdir(parents=True)
            (profile / "remoteprobe.cs").write_text(FIXTURE)
            for mode in ("base", "classic"):
                (data / mode).mkdir(exist_ok=True)
                for archive in (retail_data / mode).glob("*.vl2"):
                    (data / mode / archive.name).symlink_to(archive)
            options = ["-nologin", "-telnetParams", str(telnet_port), "torch-test", "torch-view"]
            if retail_client:
                (root / ".openalrc").write_text("(define devices '(null))\n")
                command = ["xvfb-run", "-a", executable, "-nosound", *options]
            else:
                command = [executable, "-dedicated", "Katabatic", "CTF", *options]
        else:
            (root / "torch.cfg").write_text("initScript = missing.cs\n")
            command = [executable, "-won", "off", "-nologin", "-data", str(data), "-output", str(root / "out")]
        if torch_client:
            setup = root / "enable.cs"
            setup.write_text(f'telnetSetParameters({telnet_port}, "torch-test", "torch-view");\n')
            command = ["xvfb-run", "-a", *command, "-demo-mode", "-exec", str(setup)]
        environment = {**os.environ, "HOME": name}
        if torch_client:
            environment.update(SDL_VIDEODRIVER="x11", SDL_AUDIODRIVER="dummy",
                               ALSOFT_DRIVERS="null", LIBGL_ALWAYS_SOFTWARE="1")
        log = root / "console"
        with log.open("w") as logfile:
            child = subprocess.Popen(command, cwd=root, env=environment,
                                     stdin=subprocess.PIPE, stdout=logfile, stderr=subprocess.STDOUT,
                                     start_new_session=True)
            try:
                if not retail_data and not torch_client:
                    child.stdin.write(f'telnetSetParameters({telnet_port}, "torch-test", "torch-view");\n'.encode())
                    child.stdin.flush()
                wait_for_banner(telnet_port, child)
                args = [probe, str(telnet_port), str(debugger_port)]
                if retail_data:
                    args.append("--retail")
                subprocess.run(args, check=True, timeout=65)
                if not retail_data:
                    check_torch_wire(telnet_port, debugger_port)
            except Exception:
                print(log.read_text(errors="replace")[-8500:], file=sys.stderr)
                raise
            finally:
                if child.poll() is None:
                    os.killpg(child.pid, signal.SIGTERM)
                try:
                    child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(child.pid, signal.SIGKILL)
                    child.wait()


if __name__ == "__main__":
    if len(sys.argv) == 3 or sys.argv[3] == "--torch-client":
        check(sys.argv[1], sys.argv[2], torch_client="--torch-client" in sys.argv[3:])
    else:
        check(sys.argv[1], sys.argv[2], Path(sys.argv[3]), "--retail-client" in sys.argv[4:])
