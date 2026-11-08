#!/usr/bin/env python3
"""Writes tests/won_dbquery_tn_scenario.json: the canned TribesNext robot server and the queries a
TribesNext session runs against it (gen_dbquery_tn_golden.py records t2launch's answers)."""
import json
T = "\t"
def L(*rows): return [r.replace("<T>", T) for r in rows]
def rule(endpoint, method, lines, **key): return {"endpoint": endpoint, "method": method, "key": {k: str(v) for k, v in key.items()}, "lines": L(*lines)}
B, M = "robot_browser.php", "robot_mail.php"
invite_future = json.dumps({"clanid": 7, "expire": 4102444800})
invite_past = json.dumps({"clanid": 8, "expire": 1000000000})
server = [
 rule(B, "usearch", ["SEARCH<T>0<T>0<T>Zed<T>ZT<T>1<T>5002"], a0="Zed"),
 rule(B, "usearch", ["SEARCH<T>0<T>0<T>Alpha<T>AA<T>1<T>5003", "SEARCH<T>0<T>1<T>Alphabet<T><T>0<T>5004"], a0="Alpha"),
 rule(B, "usearch", ["SEARCH<T>0<T>0<T>Alpha<T>AA<T>1<T>5003", "SEARCH<T>0<T>1<T>Alphabet<T><T>0<T>5004", "SEARCH<T>0<T>2<T>Alice<T><T>0<T>5010"], a0="Al"),
 rule(B, "usearch", ["SEARCH<T>0<T>0<T>Alice<T><T>0<T>5010"], a0="Alice"),
 rule(B, "usearch", ["SEARCH<T>0<T>0<T>Tn<T>TN<T>1<T>5001"], a0="Tn"),
 rule(B, "usearch", [], a0="Nobody"),
 rule(B, "usearch", [], a0="Carol"),
 rule(B, "usearch", [], a0="Bo"),
 rule(B, "usearch", [], a0="Bob"),
 rule(B, "usearch", [], a0="zzz"),
 rule(B, "uview", ["PLAYER<T>NAME<T>0<T>Zed", "PLAYER<T>TAG<T>0<T>ZT<T>1", "PLAYER<T>DATE<T>0<T>1234567890", "PLAYER<T>SITE<T>0<T>http://zed.example",
                   "PLAYER<T>INFO<T>0<T>Zed line one\\nline two", "PLAYER<T>ONLINE<T>0<T>1",
                   "PLAYER<T>CLAN<T>0<T>0<T>7<T>Seven<T>3<T>Boss<T>SV<T>1", "PLAYER<T>CLAN<T>0<T>1<T>9<T>Nine<T>0<T><T>NN<T>0"], a0=5002),
 rule(B, "uview", ["PLAYER<T>NAME<T>0<T>Tn", "PLAYER<T>TAG<T>0<T>TN<T>1", "PLAYER<T>DATE<T>0<T>1300000000"], a0=5001),
 rule(B, "uview", ["PLAYER<T>NAME<T>0<T>Alice"], a0=5010),
 rule(B, "uview", ["ERR<T>1<T>Player not found"], a0=5003),
 rule(B, "uhist", ["PHIST<T>x<T>1<T>JOIN<T>1700000000<T>pay<T>@player joined @clan<T>Zed<T>ZT<T>1<T>7<T>Seven<T>SV<T>0",
                   "PHIST<T>x<T>0<T>LEAVE<T>1690000000<T>3<T>@player left @clan<T>Zed<T>ZT<T>1<T>8<T>Eight<T>EI<T>0"], a0=5002),
 rule(B, "uhist", ["PHIST<T>x<T>1<T>JOIN<T>1710000000<T>pay<T>@player joined @clan<T>Tn<T>TN<T>1<T>7<T>Seven<T>SV<T>0"], a0=5001),
 rule(B, "cview", ["CLAN<T>NAME<T>0<T>Seven", "CLAN<T>TAG<T>0<T>SV<T>1", "CLAN<T>RECR<T>0<T>1", "CLAN<T>PICT<T>0<T>seven.jpg",
                   "CLAN<T>MEMB<T>0<T>0<T>Zed<T>ZT<T>1<T>5002<T>3<T>Boss<T>1", "CLAN<T>MEMB<T>0<T>0<T>Tn<T>TN<T>0<T>5001<T>0<T><T>0",
                   "CLAN<T>INFO<T>0<T>Seven info\\ntext"], a0=7),
 rule(B, "cview", ["ERR<T>1<T>No clan"], a0=99),
 rule(B, "csearch", ["CSEARCH<T>0<T>0<T>7<T>Seven"], a0="Seven"),
 rule(B, "csearch", ["CSEARCH<T>0<T>0<T>7<T>Seven", "CSEARCH<T>0<T>1<T>8<T>Sevenfold"], a0="Sev"),
 rule(B, "csearch", [], a0="Nothing"),
 rule(B, "csearch", [], a0="Unknownclan"),
 rule(B, "csearch", [], a0="NoClan"),
 rule(B, "csearch", [], a0="Natives"),
 rule(B, "uaccept", ["OK"], a0=7), rule(B, "ureject", ["OK"], a0=7), rule(B, "ureject", ["OK"], a0=7),
 rule(M, "viewlist", ["LIST<T>buddy<T>0<T>Bud<T>BT<T>1<T>2001", "LIST<T>buddy<T>1<T>Pal<T><T>0<T>2003"], list="buddy"),
 rule(M, "viewlist", ["LIST<T>ignore<T>0<T>Ig<T><T>0<T>2002"], list="ignore"),
 rule(M, "addlist", ["OK"]), rule(M, "dellist", ["OK"]),
 rule(M, "box", ["MSG<T>11<T>inbox<T>false<T>normal<T>1700000000", "MSG<T>12<T>inbox<T>true<T>invite<T>1700000100",
                 "MSG<T>13<T>inbox<T>true<T>invite<T>1700000200", "SBJ<T>11<T>Hello\\n  there", "SBJ<T>12<T>Invitation to: Seven", "SBJ<T>13<T>Invitation to:",
                 "SNDR<T>11<T>Zed<T>ZT<T>1<T>5002"], box="inbox"),
 rule(M, "box", ["MSG<T>14<T>deleted<T>true<T>normal<T>1700000300", "SBJ<T>14<T>Old"], box="deleted"),
 rule(M, "read", ["MSG2<T>11<T>false<T>normal<T>1700000000", "SBJ<T>11<T>Hello\\n  there", "BDY<T>11<T>Body\\nline2\\nline3",
                  "SNDR<T>11<T>Zed<T>ZT<T>1<T>5002", "TO<T>11<T>0<T>Tn<T><T>0<T>5001", "CC<T>11<T>0<T>Pal<T><T>0<T>2003"], id=11),
 rule(M, "read", ["MSG2<T>12<T>false<T>invite<T>1700000100", "SBJ<T>12<T>Invitation to: Seven", "BDY<T>12<T>" + invite_future,
                  "SNDR<T>12<T>Zed<T>ZT<T>1<T>5002", "CC<T>12<T>0<T>Tn<T><T>0<T>5001"], id=12),
 rule(M, "read", ["MSG2<T>13<T>false<T>invite<T>1700000200", "SBJ<T>13<T>Invitation to:", "BDY<T>13<T>" + invite_past,
                  "SNDR<T>13<T>Zed<T>ZT<T>0<T>5002", "TO<T>13<T>0<T>Tn<T><T>0<T>5001"], id=13),
 rule(M, "read", ["MSG2<T>14<T>true<T>normal<T>1700000300", "SBJ<T>14<T>Old", "BDY<T>14<T>gone", "SNDR<T>14<T>Zed<T>ZT<T>1<T>5002",
                  "TO<T>14<T>0<T>Tn<T><T>0<T>5001"], id=14),
 rule(M, "delete", ["OK"]),
 rule(M, "send", ["SUCCESS<T>99"]),
]
def s(user, ordinal, array, args="", limit=100): return {"user": user, "ordinal": ordinal, "array": array, "args": args, "limit": limit}
N, T_ = "Alice", "Tn"
steps = [
 s(N, 23, False, "Bob"), s(N, 16, False, "Natives\tNT\t0\t1\tx\tA native tribe"),
 s(T_, 1, True, ""), s(T_, 1, True, "11"), s(T_, 14, True, ""), s(T_, 6, False, "11"), s(T_, 7, False, "12"), s(T_, 7, False, "x"), s(T_, 35, False, "11"),
 s(T_, 2, True, ""), s(T_, 9, False, "Zed"), s(T_, 9, False, "Nobody"), s(T_, 8, False, "Ig"), s(T_, 8, False, "nobody"),
 s(T_, 5, True, ""), s(T_, 5, True, "Other"), s(T_, 5, True, "tn"),
 s(T_, 10, False, "Zed"), s(T_, 10, False, "Nobody"), s(T_, 11, False, "Bud"), s(T_, 11, False, "Nobody"), s(T_, 26, False, ""),
 s(T_, 5, False, "Zed\t\tSubj\tbody"), s(T_, 5, False, "Zed\tAlpha\tSubj\tbody\tmore"), s(T_, 5, False, "Zed,Nobody\t\tS\tB"),
 s(T_, 5, False, "\t\tS\tB"), s(T_, 5, False, "Zed"),
 s(T_, 12, True, ""), s(T_, 12, True, "Zed"), s(T_, 12, True, "Nobody"), s(T_, 12, True, "5002"), s(T_, 12, True, "5099"),
 s(T_, 10, True, "Seven"), s(T_, 28, False, "accept\t7"), s(T_, 28, False, "reject\tSeven"), s(T_, 28, False, "retract\t7"), s(T_, 28, False, "accept\tNoClan"),
 s(T_, 31, False, "pic.jpg"), s(T_, 31, False, "bad\tpic"),
 s(T_, 23, False, ""), s(T_, 23, False, "Zed"), s(T_, 23, False, "Alice"), s(T_, 23, False, "Bob"), s(T_, 23, False, "Nobody"), s(T_, 23, False, "Alpha"),
 s(T_, 3, True, "Al"), s(T_, 3, True, "zzz"), s(T_, 3, True, "Bo"), s(T_, 3, True, "Zed", 1),
 s(T_, 4, True, "Sev"), s(T_, 4, True, "Nothing"), s(T_, 4, True, "Natives"),
 s(T_, 6, True, "Seven"), s(T_, 6, True, "7"), s(T_, 6, True, "99"), s(T_, 6, True, "Unknownclan"), s(T_, 6, True, "Natives"),
 s(T_, 22, False, "Seven"), s(T_, 22, False, "Unknownclan"), s(T_, 22, False, "Natives"), s(T_, 22, False, "99"),
 s(T_, 13, True, ""), s(T_, 13, True, "Zed"), s(T_, 13, True, "Nobody"), s(T_, 13, True, "Bob"), s(T_, 13, True, "Alpha"),
]
json.dump({"accounts": [{"name": "Alice", "uid": 1000000001, "password": "pw-a"}, {"name": "Bob", "uid": 1000000002, "password": "pw-b"}],
           "tn_user": {"name": "Tn", "guid": 5001}, "server": server, "steps": steps}, open("tests/won_dbquery_tn_scenario.json", "w"), indent=1)
print(len(server), "rules", len(steps), "steps")
