#!/usr/bin/env python3
"""Run tests/won_dbquery_tn_scenario.json through t2launch's DBProxyQuery as a TribesNext community
session whose robot API is the scenario's canned server, in two setups: the TribesNext community alone
("plain") and with the native community also checked ("merged"). Answers go to
tests/won_dbquery_tn_golden.json for the C++ query layer to reproduce.
usage: gen_dbquery_tn_golden.py [t2launch dir] [scenario.json] [golden.json]"""
import json, os, re, sys, tempfile, urllib.parse
from pathlib import Path
t2 = os.path.expanduser(sys.argv[1] if len(sys.argv) > 1 else "~/t2launch")
scenario = json.load(open(sys.argv[2] if len(sys.argv) > 2 else "tests/won_dbquery_tn_scenario.json"))
out = sys.argv[3] if len(sys.argv) > 3 else "tests/won_dbquery_tn_golden.json"
sys.path.insert(0, t2)
import wonemu, tribesnext  # noqa: E402

def canned(endpoint, params, body):
    values = dict(params or {})
    if body:
        for name, value in re.findall(rb'name="([^"]+)"\r\n\r\n(.*?)\r\n', body, re.S):
            values[name.decode()] = value.decode()
    for r in scenario["server"]:
        if r["endpoint"] == endpoint and values.get("method") == r["method"] and \
                all(values.get(k) == v for k, v in r["key"].items()):
            return list(r["lines"])
    raise tribesnext.RobotAPIError("Unable to reach TribesNext robot service")

class FakeRobot(tribesnext.RobotClient):
    def _ensure_session(self, credentials): return {"uuid": "u", "refreshed_at": 0}
    def _request(self, endpoint, params=None, body=None, content_type=None): return canned(endpoint, params, body)

def run(merged):
    with tempfile.TemporaryDirectory() as tmp:
        backends = [{"kind": "tribesnext", "auth": True, "master": False, "irc": True},
                    {"kind": "native", "auth": True, "master": False, "irc": merged}]
        em = wonemu.Emulator({s: 0 for s in wonemu.PORTS}, Path(tmp), backends=backends)
        em.tribesnext_robot = FakeRobot()
        for a in scenario["accounts"]:
            em.community.create_local_account(a["name"], a["uid"], a["password"])
        user = scenario["tn_user"]
        cert = tribesnext.AccountCertificate(user["name"], user["guid"], 3, 1, 1, f"{user['name']}\t{user['guid']}\t3\t01\t1")
        creds = tribesnext.AccountCredentials(cert, 1)
        sessions = {}
        results = []
        for step in scenario["steps"]:
            name = step["user"]
            if name not in sessions:
                if name == user["name"]:
                    sessions[name] = {"username": name, "auth_provider": "tribesnext", "community": "tribesnext",
                                      "tribesnext_credentials": creds}
                else:
                    sessions[name] = {"username": name, "auth_provider": "local", "community": "native"}
            session = sessions[name]
            fields = ["1", ("C" if step["array"] else "") + str(step["ordinal"]), str(step["limit"])]
            if session["community"] == "tribesnext" and \
                    (step["ordinal"], step["array"]) not in wonemu.TRIBESNEXT_ALLOWED_QUERIES:
                results.append({"status": "1\tTribesNext community operation unavailable", "result": "", "rows": [], "code": 1,
                                "supported": True})
                continue
            query = wonemu.DBProxyQuery(em, session, 1, step["args"], fields, step["ordinal"], step["array"], step["limit"])
            status, result, code, supported = query.run()
            results.append({"status": status, "result": result, "rows": query.rows, "code": code, "supported": supported})
        em.log.close()
        return results

allowed = sorted([k[0], bool(k[1])] for k in wonemu.TRIBESNEXT_ALLOWED_QUERIES)
json.dump({"plain": run(False), "merged": run(True), "allowed": allowed}, open(out, "w"), indent=1)
print("wrote", out)
