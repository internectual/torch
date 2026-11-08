#!/usr/bin/env python3
"""Regenerate src/won/community_schema.h from t2launch's community_store.py.
usage: gen_community_schema.py [t2launch dir] [output.h]
Extracts the CREATE TABLE statements from _initialize()."""
import os, re, sys
t2 = os.path.expanduser(sys.argv[1] if len(sys.argv) > 1 else "~/t2launch")
out = sys.argv[2] if len(sys.argv) > 2 else "src/won/community_schema.h"
src = open(os.path.join(t2, "community_store.py")).read()
body = src[src.index("def _initialize(self):"):src.index("def _free_user_id")]
keep = []
for s in re.findall(r'connection\.execute\("""(.*?)"""\)', body, re.S):
    t = " ".join(s.split())
    if t.startswith("CREATE TABLE IF NOT EXISTS") or t.startswith("INSERT OR IGNORE INTO forums"):
        keep.append(t)
lines = ["// Generated from t2launch community_store.py _initialize() by scripts/gen_community_schema.py.",
         "// Same schema as t2launch, so one community.sqlite3 serves both. Do not edit.",
         "#pragma once", "namespace won {", "inline const char* const kCommunitySchema[] = {"]
lines += ['    "%s",' % t.replace("\\", "\\\\").replace('"', '\\"') for t in keep]
lines += ["};", "}  // namespace won"]
open(out, "w").write("\n".join(lines) + "\n")
print("wrote", out, len(keep), "statements")
