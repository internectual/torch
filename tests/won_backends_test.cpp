// Backend lists, JSON, master-source helpers: parsed and formatted like t2launch's wonemu.py.
#include "won/won_backends.h"
#include "won/won_json.h"
#include "won_golden.h"

#include <cstdio>

using namespace won;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

int main() {
    // The oracle cases: each spec formats to the same canonical text, or both reject it.
    for (const auto& c : wongolden::kBackendCases) {
        std::string out;
        try {
            out = formatBackends(parseBackends(c.in));
        } catch (const WonError&) {
            out = "ERR";
        }
        if (out != c.out) {
            fprintf(stderr, "backend spec %s -> %s, expected %s\n", c.in, out.c_str(), c.out);
            return 1;
        }
    }
    // Derived views.
    auto b = parseBackends("[{\"kind\":\"native\",\"auth\":true,\"master\":true},"
                                                                      "{\"kind\":\"torque\",\"master\":\"example.org:28002\"}]");
    CHECK(authOrder(b) == std::vector<std::string>{"native"});
    auto src = backendsMasterSources(b);
    CHECK(src.size() == 2 && src[0].kind == MasterSource::Kind::Lan && src[1].address == "example.org:28002");
    CHECK(formatMasterSources(src) == "lan,torque=example.org:28002");
    auto def = defaultBackends();
    CHECK(authOrder(def).size() == 2 && authOrder(def)[0] == "tribesnext" && ircBackends(def).size() == 2);
    auto fromSources = backendsFromMasterSources(parseMasterSources("lan,torque=h:1"));
    CHECK(formatBackends(fromSources) ==
          "[{\"kind\":\"tribesnext\",\"auth\":true,\"master\":false,\"irc\":true},"
          "{\"kind\":\"native\",\"auth\":true,\"master\":true,\"irc\":true},{\"kind\":\"torque\",\"master\":\"h:1\"}]");
    CHECK(masterBackendSources("hybrid").size() == 2 && masterBackendSources("local").size() == 1);
    bool threw = false;
    try { masterBackendSources("bogus"); } catch (const WonError&) { threw = true; }
    CHECK(threw);
    std::string host;
    int port = 0;
    parseEndpoint(" example.org:28002 ", host, port);
    CHECK(host == "example.org" && port == 28002);
    threw = false;
    try { parseEndpoint("x:99999", host, port); } catch (const WonError&) { threw = true; }
    CHECK(threw);

    // JSON round trips and Python-compatible escaping.
    Json j = Json::parse("{\"a\":[1,true,null,\"x\\n\\u00e9\"],\"b\":{\"c\":-5}}");
    CHECK(j.find("a")->items().size() == 4 && j.find("b")->find("c")->asInt() == -5);
    CHECK(j.dump() == "{\"a\":[1,true,null,\"x\\n\\u00e9\"],\"b\":{\"c\":-5}}");
    Json built = Json::object();
    built.set("pid", 12345);
    built.set("ok", true);
    CHECK(built.dump() == "{\"pid\":12345,\"ok\":true}");
    threw = false;
    try { Json::parse("{\"a\":"); } catch (const WonError&) { threw = true; }
    CHECK(threw);
    puts("won backends ok");
    return 0;
}
