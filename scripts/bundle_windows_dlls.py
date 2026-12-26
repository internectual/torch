"""Copy the transitive MinGW runtime DLLs needed by installed executables."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

destination = Path(sys.argv[1]).resolve()
toolchain_bin = Path(sys.executable).resolve().parent
system_dir = Path(os.environ["SystemRoot"]) / "System32"
libraries = {p.name.lower(): p for p in toolchain_bin.glob("*.dll")}
system_libraries = {p.name.lower() for p in system_dir.glob("*.dll")}
pending = list(destination.glob("*.exe")) + list(destination.glob("*.dll"))
if not pending:
    raise SystemExit("No installed executables or DLLs found")
seen = set()
while pending:
    binary = pending.pop()
    if binary.name.lower() in seen:
        continue
    seen.add(binary.name.lower())
    output = subprocess.check_output(["objdump", "-p", str(binary)], text=True)
    for name in re.findall(r"DLL Name:\s*(\S+)", output):
        key = name.lower()
        if key in seen or key.startswith(("api-ms-", "ext-ms-")):
            continue
        if key in libraries:
            target = destination / libraries[key].name
            shutil.copy2(libraries[key], target)
            pending.append(target)
        elif key not in system_libraries:
            raise SystemExit(f"Cannot locate dependency {name} of {binary.name}")
