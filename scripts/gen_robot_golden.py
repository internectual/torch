#!/usr/bin/env python3
"""Run crafted TribesNext robot responses through t2launch's parsers (tribesnext.py) and record the
structures in tests/won_robot_golden.json; the C++ parsers must produce the same.
usage: gen_robot_golden.py [t2launch dir] [out.json]"""
import json, os, sys
t2 = os.path.expanduser(sys.argv[1] if len(sys.argv) > 1 else "~/t2launch")
out = sys.argv[2] if len(sys.argv) > 2 else "tests/won_robot_golden.json"
sys.path.insert(0, t2)
import tribesnext as tn  # noqa: E402

T = "\t"
def L(*rows): return [row.replace("<T>", T) for row in rows]

cases = [
 ("profile", L("PLAYER<T>NAME<T>0<T>TestPlayer", "PLAYER<T>TAG<T>0<T>^ABC<T>1", "PLAYER<T>DATE<T>0<T>1234567890",
               "PLAYER<T>SITE<T>0<T>http://x.example", "PLAYER<T>INFO<T>0<T>line\\none\\ttab\\\\end\\q", "PLAYER<T>ONLINE<T>0<T>1",
               "PLAYER<T>CLAN<T>0<T>0<T>12<T>Clan A<T>3<T>Boss\\tX<T>CA<T>1", "noise")),
 ("profile", L("PLAYER<T>NAME<T>0<T>OnlyName")),
 ("profile", L("ERR<T>1<T>Player not found")),
 ("profile", L("ERR<T>1")),
 ("profile", L("PLAYER<T>CLAN<T>0<T>0<T>x<T>Name<T>3<T>T<T>TG<T>0")),
 ("profile", L("PLAYER<T>TAG<T>0<T>onlytag")),
 ("profile", []),
 ("usearch", L("SEARCH<T>0<T>0<T>Alpha<T>AA<T>1<T>1001", "SEARCH<T>0<T>1<T>Alphabet<T><T>0<T>1002", "SEARCH<T>short", "other")),
 ("usearch", L("SEARCH<T>0<T>0<T>Bad<T>B<T>0<T>notnum")),
 ("usearch", L("ERR<T>1<T>Search broke")),
 ("csearch", L("CSEARCH<T>0<T>0<T>55<T>Clan Name", "CSEARCH<T>0<T>1<T>56<T>Other", "CSEARCH<T>0")),
 ("csearch", L("CSEARCH<T>0<T>0<T>zz<T>Bad")),
 ("history", L("PHIST<T>x<T>1<T>JOIN<T>1700000000<T>pay\\tload<T>@player joined @clan<T>Name<T>TAG<T>1<T>77<T>ClanName<T>CT<T>0<T>5",
               "PHIST<T>x<T>0<T>LEAVE<T>1699999999<T>3<T>@player left @clan @payload^<T>Other<T><T>0<T>78", "PHIST<T>short")),
 ("history", L("ERR<T>1<T>History failed")),
 ("history", L("PHIST<T>x<T>zz<T>A<T>1<T>p<T>t")),
 ("list", L("LIST<T>buddy<T>0<T>Bud<T>BT<T>1<T>2001", "LIST<T>ignore<T>0<T>Ig<T><T>0<T>2002", "LIST<T>buddy<T>1<T>Pal<T><T>0<T>2003")),
 ("list", L("ERR<T>1<T>Nope")),
 ("mailbox", L("MSG<T>5<T>inbox<T>true<T>normal<T>1700000000", "SBJ<T>5<T>Hello\\nthere", "SNDR<T>5<T>Sender<T>SN<T>1<T>3001",
               "MSG<T>6<T>inbox<T>false<T>invite<T>1700000100", "SBJ<T>99<T>orphan", "MSG<T>7<T>short")),
 ("mailbox", L("ERR<T>1<T>Box failed")),
 ("message", L("MSG2<T>5<T>false<T>normal<T>1700000000", "SBJ<T>5<T>Subj", "BDY<T>5<T>Body\\nline2", "SNDR<T>5<T>From<T>FT<T>0<T>3001",
               "TO<T>5<T>1<T>ToB<T><T>0<T>3002", "TO<T>5<T>0<T>ToA<T><T>0<T>3003", "CC<T>5<T>0<T>CcA<T>CC<T>1<T>3004")),
 ("message", L("SBJ<T>5<T>no id")),
 ("message", L("ERR<T>1<T>Read failed")),
 ("mailsend", L("SUCCESS<T>77")),
 ("mailsend", L("ERR<T>1<T>INVALID_RECIP")),
 ("mailsend", L("ERR<T>1<T>INVALID_SBJ")),
 ("mailsend", L("ERR<T>1<T>something else broke")),
 ("mailsend", []),
 ("clan", L("CLAN<T>NAME<T>0<T>Clan A", "CLAN<T>TAG<T>0<T>CA<T>1", "CLAN<T>RECR<T>0<T>1", "CLAN<T>PICT<T>0<T>pic.jpg",
            "CLAN<T>MEMB<T>0<T>0<T>Member One<T>M1<T>0<T>4001<T>3<T>Boss\\tx<T>1", "CLAN<T>MEMB<T>0<T>0<T>Two<T>M2<T>1<T>4002<T>0<T><T>0",
            "CLAN<T>INFO<T>0<T>Info\\ntext")),
 ("clan", L("CLAN<T>PICT<T>0<T>no name")),
 ("clan", L("ERR<T>1<T>No clan")),
]

def run(kind, lines):
    if kind == "profile": return tn.parse_robot_profile(lines)
    if kind == "usearch": return tn.parse_robot_search(lines, "user")
    if kind == "csearch": return tn.parse_robot_search(lines, "clan")
    if kind == "history":
        events = tn.parse_robot_history(lines)
        return [{**e, "text": tn.expand_history_event(e)} for e in events]
    if kind == "list": return tn.parse_robot_list(lines, "buddy")
    if kind == "mailbox": return tn.parse_robot_mailbox(lines)
    if kind == "message": return tn.parse_robot_message(lines)
    if kind == "mailsend": return tn.parse_robot_mail_send(lines)
    if kind == "clan": return tn.parse_robot_clan(lines)
    raise SystemExit(kind)

results = []
for kind, lines in cases:
    try:
        value = run(kind, lines)
        results.append({"kind": kind, "lines": lines, "result": value})
    except tn.RobotAPIError as exc:
        results.append({"kind": kind, "lines": lines, "error": str(exc)})
# History templates exercised on their own.
for template, payload in [("@player @clan @payload @payload^ @payload;0 @payload;1^ @unknown @player1 @@x", "3\t0"),
                          ("plain text", ""), ("@payload;0^ and @payload;2", "0.0\tx")]:
    event = {"type": "T", "time": "1", "payload": payload, "template": template,
             "player": ["Pl", "TG", "0", "1"], "clan": ["Cl", "CTAG", "1", "2"]}
    results.append({"kind": "expand", "event": event, "result": tn.expand_history_event(event)})
json.dump(results, open(out, "w"), indent=1, sort_keys=True)
print("wrote", out, len(results))
