#!/usr/bin/env python3
"""Regenerate src/won/tribesnext_scripts.h from t2launch's t2_hook.c.

The hook carries TribesNext's T2CSRI client and server handlers as C string
literals (tribesnext_runtime_script, server_core_script, server_tribesnext_script).
This extracts them, evaluates the C escapes and string concatenation, and writes
C++ raw strings, so Torch runs the same script text t2launch's hook injects.
usage: gen_tribesnext_scripts.py [t2launch dir] [output.h]"""
import os, re, sys

t2 = os.path.expanduser(sys.argv[1] if len(sys.argv) > 1 else "~/t2launch")
out = sys.argv[2] if len(sys.argv) > 2 else "src/won/tribesnext_scripts.h"
src = open(os.path.join(t2, "t2_hook.c")).read()

ESC = {"n": "\n", "t": "\t", "r": "\r", "\\": "\\", '"': '"', "'": "'", "0": "\0"}


def c_literal(text, name):
    m = re.search(r"static const char %s\[\]\s*=" % re.escape(name), text)
    if not m:
        raise SystemExit("missing " + name)
    i, parts = m.end(), []
    while True:
        while text[i] in " \t\r\n":
            i += 1
        if text.startswith("/*", i):
            i = text.index("*/", i) + 2
            continue
        if text[i] == ";":
            break
        if text[i] != '"':
            raise SystemExit("unexpected %r in %s" % (text[i:i + 20], name))
        i += 1
        buf = []
        while text[i] != '"':
            if text[i] == "\\":
                i += 1
                buf.append(ESC[text[i]])
            else:
                buf.append(text[i])
            i += 1
        parts.append("".join(buf))
        i += 1
    return "".join(parts)


names = [("kTribesNextClientScript", "tribesnext_runtime_script"),
         ("kTribesNextServerCoreScript", "server_core_script"),
         ("kTribesNextServerScript", "server_tribesnext_script")]
lines = ["// Generated from t2launch t2_hook.c by scripts/gen_tribesnext_scripts.py. Do not edit.",
         "// TribesNext's T2CSRI client and server handlers, evaluated at startup (never written",
         "// into game scripts or assets).",
         "#pragma once", "namespace won {"]
for cname, cvar in names:
    body = c_literal(src, cvar)
    assert ')T2CSRI"' not in body
    lines.append('inline const char* const %s = R"T2CSRI(%s)T2CSRI";' % (cname, body))
lines.append("}  // namespace won")
open(out, "w").write("\n".join(lines) + "\n")
print("wrote", out)
