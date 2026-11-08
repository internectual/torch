#!/usr/bin/env python3
"""Run tests/won_dbquery_scenario.json through t2launch's DBProxyQuery and record the answers
in tests/won_dbquery_golden.json, which the C++ query layer must reproduce.
usage: gen_dbquery_golden.py [t2launch dir] [scenario.json] [golden.json]"""
import json, os, sys, tempfile
from pathlib import Path
t2 = os.path.expanduser(sys.argv[1] if len(sys.argv) > 1 else "~/t2launch")
scenario = json.load(open(sys.argv[2] if len(sys.argv) > 2 else "tests/won_dbquery_scenario.json"))
out = sys.argv[3] if len(sys.argv) > 3 else "tests/won_dbquery_golden.json"
sys.path.insert(0, t2)
import wonemu  # noqa: E402

with tempfile.TemporaryDirectory() as tmp:
    em = wonemu.Emulator({s: 0 for s in wonemu.PORTS}, Path(tmp),
                         backends=[{"kind": "native", "auth": True, "master": False, "irc": False}],
                         motd_editors=("Alice",))
    for a in scenario["accounts"]:
        em.community.create_local_account(a["name"], a["uid"], a["password"])
    for line in scenario.get("setup", []):  # python statements for state the scenario file cannot express
        exec(line, {"em": em, "wonemu": wonemu})
    sessions = {}
    results = []
    for step in scenario["steps"]:
        session = sessions.setdefault(step["user"], {"username": step["user"], "auth_provider": "local"})
        fields = ["1", ("C" if step["array"] else "") + str(step["ordinal"]), str(step["limit"])]
        query = wonemu.DBProxyQuery(em, session, 1, step["args"], fields, step["ordinal"], step["array"], step["limit"])
        status, result, code, supported = query.run()
        results.append({"status": status, "result": result, "rows": query.rows, "code": code, "supported": supported})
    em.log.close()
# The handler table keys, so the C++ side can check it answers every query the Python one does.
keys = sorted([k[0], bool(k[1])] for k in wonemu.DBProxyQuery.LOCAL_HANDLERS)
json.dump({"answers": results, "local_handler_keys": keys}, open(out, "w"), indent=1)
print("wrote", out, len(results), "answers")
