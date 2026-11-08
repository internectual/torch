// TribesNext robot API: the C++ parsers against t2launch's tribesnext.py parsers
// (tests/won_robot_golden.json, scripts/gen_robot_golden.py), and the client's session
// handling and request shapes against a scripted transport.
#include "won/tribesnext_robot.h"
#include "won/won_json.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>

using namespace won;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

static std::string slurp(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Same value with every object's keys sorted, so key order cannot matter.
static Json sorted(const Json& j) {
    if (j.isArray()) {
        Json a = Json::array();
        for (const Json& v : j.items()) a.push(sorted(v));
        return a;
    }
    if (j.isObject()) {
        std::vector<std::pair<std::string, Json>> m = j.members();
        std::sort(m.begin(), m.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        Json o = Json::object();
        for (auto& kv : m) o.set(kv.first, sorted(kv.second));
        return o;
    }
    return j;
}

static Json player(const RobotPlayer& p) {
    Json a = Json::array();
    for (const std::string& s : {p.name, p.tag, p.append, p.guid}) a.push(s);
    return a;
}

static Json fieldsObject(const std::map<std::string, std::string>& f) {
    Json o = Json::object();
    for (const auto& kv : f) o.set(kv.first, kv.second);
    return o;
}

static Json runParser(const std::string& kind, const std::vector<std::string>& lines) {
    if (kind == "profile") {
        RobotProfile p = parseRobotProfile(lines);
        Json o = fieldsObject(p.fields);
        Json m = Json::array();
        for (const auto& x : p.memberships) {
            Json e = Json::object();
            e.set("id", x.id); e.set("name", x.name); e.set("rank", x.rank); e.set("title", x.title); e.set("tag", x.tag); e.set("append", x.append);
            m.push(e);
        }
        o.set("memberships", m);
        return o;
    }
    if (kind == "usearch" || kind == "csearch") {
        const bool user = kind == "usearch";
        Json a = Json::array();
        for (const auto& h : parseRobotSearch(lines, user)) {
            Json e = Json::object();
            e.set("index", h.index); e.set("name", h.name);
            if (user) { e.set("tag", h.tag); e.set("append", h.append); e.set("guid", h.guid); }
            else e.set("id", h.id);
            a.push(e);
        }
        return a;
    }
    if (kind == "history") {
        Json a = Json::array();
        for (const auto& h : parseRobotHistory(lines)) {
            Json e = Json::object();
            e.set("type", h.type); e.set("time", h.time); e.set("payload", h.payload); e.set("template", h.templ);
            e.set("player", player(h.player)); e.set("clan", player(h.clan)); e.set("text", expandHistoryEvent(h));
            a.push(e);
        }
        return a;
    }
    if (kind == "list") {
        Json a = Json::array();
        for (const auto& p : parseRobotList(lines, "buddy")) {
            Json e = Json::object();
            e.set("name", p.name); e.set("tag", p.tag); e.set("append", p.append); e.set("guid", p.guid);
            a.push(e);
        }
        return a;
    }
    if (kind == "mailbox") {
        Json a = Json::array();
        for (const auto& h : parseRobotMailbox(lines)) {
            Json e = Json::object();
            e.set("id", h.id); e.set("subject", h.subject); e.set("sender", player(h.sender)); e.set("box", h.box);
            e.set("read", h.read); e.set("type", h.type); e.set("time", h.time);
            a.push(e);
        }
        return a;
    }
    if (kind == "message") {
        RobotMessage m = parseRobotMessage(lines);
        Json e = Json::object();
        e.set("id", m.id); e.set("deleted", m.deleted); e.set("type", m.type); e.set("time", m.time);
        e.set("subject", m.subject); e.set("body", m.body); e.set("sender", player(m.sender));
        Json to = Json::array(), cc = Json::array();
        for (const auto& p : m.to) to.push(player(p));
        for (const auto& p : m.cc) cc.push(player(p));
        e.set("to", to); e.set("cc", cc);
        return e;
    }
    if (kind == "mailsend") return Json(parseRobotMailSend(lines));
    if (kind == "clan") {
        RobotClan c = parseRobotClan(lines);
        Json o = fieldsObject(c.fields);
        Json members = Json::array();
        for (const auto& m : c.members) {
            Json e = Json::object();
            e.set("name", m.name); e.set("tag", m.tag); e.set("append", m.append); e.set("guid", m.guid);
            e.set("rank", m.rank); e.set("title", m.title); e.set("online", m.online);
            members.push(e);
        }
        o.set("members", members);
        return o;
    }
    throw WonError("unknown parser " + kind);
}

// A transport that answers from a script and records every request.
struct Scripted : RobotTransport {
    std::vector<std::pair<std::string, std::string>> requests;  // url, body
    std::vector<std::function<std::string(const std::string&)>> handlers;
    size_t next = 0;
    std::string get(const std::string& url) override {
        requests.push_back({url, ""});
        if (next >= handlers.size()) throw RobotError("Unable to reach TribesNext robot service");
        return handlers[next++](url);
    }
    std::string post(const std::string& url, const std::string& body, const std::string&) override {
        requests.push_back({url, body});
        if (next >= handlers.size()) throw RobotError("Unable to reach TribesNext robot service");
        return handlers[next++](url);
    }
};

int main() {
    const std::string dir = WON_TEST_DIR;
    Json golden = Json::parse(slurp(dir + "/won_robot_golden.json"));
    int failures = 0;
    for (const Json& c : golden.items()) {
        const std::string kind = c.find("kind")->asString();
        std::string got;
        if (kind == "expand") {
            const Json& e = *c.find("event");
            RobotHistoryEvent ev;
            ev.type = e.find("type")->asString(); ev.time = e.find("time")->asString(); ev.payload = e.find("payload")->asString();
            ev.templ = e.find("template")->asString();
            auto pl = [&](const Json& a) {
                RobotPlayer p;
                p.name = a.items()[0].asString(); p.tag = a.items()[1].asString(); p.append = a.items()[2].asString(); p.guid = a.items()[3].asString();
                return p;
            };
            ev.player = pl(*e.find("player"));
            ev.clan = pl(*e.find("clan"));
            got = expandHistoryEvent(ev);
            if (got != c.find("result")->asString()) {
                fprintf(stderr, "expand '%s': got '%s', want '%s'\n", ev.templ.c_str(), got.c_str(), c.find("result")->asString().c_str());
                ++failures;
            }
            continue;
        }
        std::vector<std::string> lines;
        for (const Json& l : c.find("lines")->items()) lines.push_back(l.asString());
        const Json* err = c.find("error");
        try {
            Json value = runParser(kind, lines);
            if (err) {
                fprintf(stderr, "%s: parsed, but Python raised '%s'\n", kind.c_str(), err->asString().c_str());
                ++failures;
            } else if (sorted(value).dump() != sorted(*c.find("result")).dump()) {
                fprintf(stderr, "%s differs\n  C++:    %s\n  Python: %s\n", kind.c_str(), sorted(value).dump().c_str(), sorted(*c.find("result")).dump().c_str());
                ++failures;
            }
        } catch (const RobotError& e) {
            if (!err) {
                fprintf(stderr, "%s: C++ raised '%s' but Python parsed it\n", kind.c_str(), e.what());
                ++failures;
            } else if (err->asString() != e.what()) {
                fprintf(stderr, "%s error '%s', want '%s'\n", kind.c_str(), e.what(), err->asString().c_str());
                ++failures;
            }
        }
    }
    CHECK(failures == 0);

    // splitlines and unescape.
    CHECK(splitLines("a\r\nb\nc\rd\n").size() == 4 && splitLines("").empty() && splitLines("x").size() == 1);
    CHECK(robotUnescape("a\\tb\\nc\\\\d\\z") == "a\tb\nc\\d\\z");

    // ---- client: session login, a session call, and re-login after UNAUTHENTICATED ----
    // A small account key (e = 3) the scripted "server" encrypts its challenge to.
    AccountCredentials cred;
    {
        // p, q = 2 mod 3 primes; n = p*q; d = 3^-1 mod (p-1)(q-1).
        BigInt p = BigInt::fromDecimal("1000000007"), q = BigInt::fromDecimal("1000000009");  // 2 mod 3? check below
        auto isTwoMod3 = [](const BigInt& x) { return (x % BigInt(3)) == BigInt(2); };
        // Find primes congruent to 2 mod 3.
        while (!(p.isProbablePrime() && isTwoMod3(p))) p = p + BigInt(1);
        q = p + BigInt(2);
        while (!(q.isProbablePrime() && isTwoMod3(q))) q = q + BigInt(1);
        BigInt phi = (p - BigInt(1)) * (q - BigInt(1));
        cred.certificate.guid = 4242;
        cred.certificate.exponent = BigInt(3);
        cred.certificate.modulus = p * q;
        cred.privateExponent = BigInt::invMod(BigInt(3), phi);
        cred.certificate.username = "Tester";
        cred.certificate.wireText = "Tester\t4242\t3\t" + cred.certificate.modulus.toHex() + "\t1";
    }
    auto transport = std::make_shared<Scripted>();
    int logins = 0;
    std::string nonceSeen;
    // 1: robot_login.php?guid&nonce -> CHALLENGE (the nonce and "server" part encrypted with e = 3)
    transport->handlers.push_back([&](const std::string& url) {
        size_t n = url.find("nonce=");
        nonceSeen = url.substr(n + 6);
        BigInt plain = BigInt::fromHex(nonceSeen + "abc123");
        return "CHALLENGE: " + BigInt::powMod(plain, BigInt(3), cred.certificate.modulus).toHex() + "\n";
    });
    // 2: ...?guid&response=abc123 -> UUID
    transport->handlers.push_back([&](const std::string& url) {
        ++logins;
        return url.find("response=abc123") != std::string::npos ? std::string("UUID: u-1\n") : std::string("ERR: bad response\n");
    });
    // 3: the actual call
    transport->handlers.push_back([&](const std::string&) {
        return std::string("SEARCH\t0\t0\tAlpha\tAA\t1\t1001\n");
    });
    // 4: a call answered UNAUTHENTICATED -> 5,6 new login, 7 retried call
    transport->handlers.push_back([&](const std::string&) { return std::string("ERR\t1\tUNAUTHENTICATED\n"); });
    transport->handlers.push_back([&](const std::string& url) {
        size_t n = url.find("nonce=");
        BigInt plain = BigInt::fromHex(url.substr(n + 6) + "def456");
        return "CHALLENGE: " + BigInt::powMod(plain, BigInt(3), cred.certificate.modulus).toHex() + "\n";
    });
    transport->handlers.push_back([&](const std::string&) { ++logins; return std::string("UUID: u-2\n"); });
    transport->handlers.push_back([&](const std::string&) { return std::string("CSEARCH\t0\t0\t7\tClanSeven\n"); });
    RobotClient client("https://robot.example/tn/robot/", transport);
    auto hits = client.userSearch(cred, "Al pha");
    CHECK(hits.size() == 1 && hits[0].name == "Alpha" && hits[0].guid == "1001");
    CHECK(nonceSeen.size() == cred.certificate.modulus.toHex().size() / 2 && nonceSeen[0] == '1');
    CHECK(transport->requests.size() == 3);
    CHECK(transport->requests[0].first.rfind("https://robot.example/tn/robot/robot_login.php?guid=4242&nonce=", 0) == 0);
    CHECK(transport->requests[2].first == "https://robot.example/tn/robot/robot_browser.php?guid=4242&uuid=u-1&method=usearch&a0=Al+pha");
    auto clans = client.clanSearch(cred, "Seven");  // the stale session is replaced once, then the call is retried
    CHECK(clans.size() == 1 && clans[0].id == "7" && clans[0].name == "ClanSeven" && logins == 2);
    CHECK(transport->requests.size() == 7);
    CHECK(transport->requests[6].first.find("uuid=u-2") != std::string::npos);
    // An unreachable service is a RobotError.
    bool threw = false;
    try { client.userView(cred, "1"); } catch (const RobotError&) { threw = true; }
    CHECK(threw);
    puts("won robot ok");
    return 0;
}
