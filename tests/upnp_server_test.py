"""Launch Torch's real headless game loop with a simulated UPnP helper."""
import os
from pathlib import Path
import socket
import subprocess
import sys
from tempfile import TemporaryDirectory
import time


HELPER = """import os
from pathlib import Path
import sys

events = Path(os.environ["TORCH_MOCK_UPNP_LOG"])
bind, port = sys.argv[1:]
def record(event):
    with events.open("a") as out:
        print(f"{event} {bind} {port}", file=out)
record("start")
print("8.8.4.4", flush=True)
assert not sys.stdin.read()
record("stop")
"""


def udp_socket():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("0.0.0.0", 0))
    return sock


def check(server, config, test, final_events):
    with TemporaryDirectory(prefix="torch-upnp-server.") as name:
        base = Path(name)
        (base / "data" / "base").mkdir(parents=True)
        (base / "torch.cfg").write_text("initScript = missing.cs\n" + config)
        (base / "helper.py").write_text(HELPER)
        (base / "events").touch()
        environ = dict(os.environ, TORCH_TMPDIR=name, TORCH_UPNP_HELPER=str(base / "helper.py"),
                       TORCH_MOCK_UPNP_LOG=str(base / "events"))
        output = base / "console"
        with output.open("w") as logfile:
            child = subprocess.Popen(
                [server, "-won", "off", "-nologin", "-data", str(base / "data"), "-output", str(base / "out")],
                cwd=base, env=environ, stdin=subprocess.PIPE, text=True, stdout=logfile, stderr=subprocess.STDOUT,
            )
            try:
                def send(command):
                    child.stdin.write(command + "\n")
                    child.stdin.flush()

                def wait_for(predicate):
                    deadline = time.monotonic() + 5
                    while time.monotonic() < deadline:
                        if predicate():
                            return
                        if child.poll() not in (None, 0):
                            break
                        time.sleep(0.02)
                    assert predicate(), (output.read_text(), (base / "events").read_text())

                def events():
                    return (base / "events").read_text().splitlines()

                def sync(label):
                    send(f'echo("{label}");')
                    wait_for(lambda: label in output.read_text())

                sync("ReadyForUPnP")
                test(send, wait_for, events, sync, output)
                send("quit();")
                assert child.wait(timeout=5) == 0, output.read_text()
                wait_for(lambda: events() == final_events)
            finally:
                if child.poll() is None:
                    child.kill()
                    child.wait()


def main(server):
    with udp_socket() as blocked, udp_socket() as one, udp_socket() as two:
        fail, port1, port2 = (sock.getsockname()[1] for sock in (blocked, one, two))
    # Leave one UDP port genuinely occupied to force a failed game bind.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as blocked:
        blocked.bind(("0.0.0.0", fail))

        def disabled(send, wait, events, sync, output):
            send(f'$HostGameType = "LAN"; setNetPort({port1}); allowConnections(true);')
            sync("EnabledHostingButNotUPnP")
            send('echo("DefaultUPnP:" @ hook_option("server.upnp"));')
            wait(lambda: "DefaultUPnP:0" in output.read_text())
            assert not events()

        check(server, "", disabled, [])

        start1, stop1 = (f"{event} 0.0.0.0 {port1}" for event in ("start", "stop"))
        start2, stop2 = (f"{event} 0.0.0.0 {port2}" for event in ("start", "stop"))

        def enabled(send, wait, events, sync, output):
            send(f'$HostGameType = "LAN"; setNetPort({port1});')
            sync("OnlyBound")
            assert not events()
            send(f'allowConnections(true); setNetPort({fail});')
            sync("FailedToBind")
            assert not events()
            send('setNetPort(0);')
            sync("OnlyBrowsingPort")
            assert not events()
            send(f'$HostGameType = "SinglePlayer"; setNetPort({port1});')
            sync("SinglePlayer")
            assert not events()
            send('$HostGameType = "LAN";')
            wait(lambda: events() == [start1])
            # The worker opens its log just before writing to the pipe.
            time.sleep(0.12)
            send('echo("MappedWAN:" @ hook_option("server.public_address"));')
            wait(lambda: "MappedWAN:8.8.4.4" in output.read_text())
            send('allowConnections(false);')
            wait(lambda: events() == [start1, stop1])
            send('echo("ClearedWAN:" @ hook_option("server.public_address") @ ":");')
            wait(lambda: "ClearedWAN::" in output.read_text())
            send(f'setNetPort({port2}); allowConnections(true);')
            wait(lambda: events() == [start1, stop1, start2])

        check(server, "hook.server.upnp = 1\n", enabled, [start1, stop1, start2, stop2])


if __name__ == "__main__":
    main(str(Path(sys.argv[1]).resolve()))
