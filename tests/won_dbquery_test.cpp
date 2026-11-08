// The community query handlers against t2launch's DBProxyQuery: tests/won_dbquery_scenario.json is run
// through both; the Python answers are in tests/won_dbquery_golden.json (scripts/gen_dbquery_golden.py).
#include "won/won_dbquery.h"
#include "won/won_json.h"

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

// Dates and unix times depend on when the test runs.
static std::string normalize(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size();) {
        auto digit = [&](size_t k) { return k < s.size() && isdigit((unsigned char)s[k]); };
        if (digit(i) && digit(i + 1) && s[i + 2] == '/' && digit(i + 3) && digit(i + 4) && s[i + 5] == '/' && digit(i + 6) &&
            digit(i + 7) && digit(i + 8) && digit(i + 9)) {
            size_t j = i + 10;
            if (j + 5 < s.size() + 0 && s[j] == ' ' && digit(j + 1) && digit(j + 2) && s[j + 3] == ':' && digit(j + 4) && digit(j + 5)) j += 6;
            out += "<D>";
            i = j;
            continue;
        }
        if (digit(i) && (i == 0 || !digit(i - 1))) {
            size_t j = i;
            while (digit(j)) ++j;
            if (j - i == 10 && atoll(s.substr(i, 10).c_str()) >= 1600000000LL) { out += "<T>"; i = j; continue; }
            out += s.substr(i, j - i);
            i = j;
            continue;
        }
        out += s[i++];
    }
    return out;
}

int main() {
    const std::string dir = WON_TEST_DIR;
    Json scenario = Json::parse(slurp(dir + "/won_dbquery_scenario.json"));
    Json goldenFile = Json::parse(slurp(dir + "/won_dbquery_golden.json"));
    const Json& golden = *goldenFile.find("answers");

    EmulatorConfig cfg;
    cfg.passwordIterations = cfg.minVerifyIterations = 1000;
    cfg.motdEditors = {"Alice"};  // Alice may edit the MOTD and any news article
    Emulator emu(cfg);  // in-memory community store, nothing listens
    for (const Json& a : scenario.find("accounts")->items())
        emu.community()->createLocalAccount(a.find("name")->asString(), a.find("uid")->asInt(), a.find("password")->asString());

    std::map<std::string, DbSession> sessions;
    const auto& steps = scenario.find("steps")->items();
    const auto& answers = golden.items();
    CHECK(steps.size() == answers.size());
    int failures = 0;
    for (size_t i = 0; i < steps.size(); ++i) {
        const Json& st = steps[i];
        const std::string user = st.find("user")->asString();
        DbSession& session = sessions[user];
        if (session.username.empty()) {
            session.username = user;
            session.provider = "local";
            session.userId = (uint32_t)emu.community()->localAccountUserId(user).value_or(0);
        }
        const int ordinal = (int)st.find("ordinal")->asInt();
        const bool array = st.find("array")->asBool();
        const int limit = (int)st.find("limit")->asInt();
        std::vector<std::string> fields = {"1", (array ? "C" : "") + std::to_string(ordinal), std::to_string(limit)};
        DbQuery q{emu, session, 1, st.find("args")->asString(), fields, ordinal, array, limit};
        DbResult r = runDbQuery(q);
        const Json& want = answers[i];
        std::string got = normalize(r.status) + "|" + normalize(r.result);
        std::string expect = normalize(want.find("status")->asString()) + "|" + normalize(want.find("result")->asString());
        bool same = got == expect && r.rows.size() == want.find("rows")->items().size();
        for (size_t k = 0; same && k < r.rows.size(); ++k) same = normalize(r.rows[k]) == normalize(want.find("rows")->items()[k].asString());
        if (!same) {
            ++failures;
            fprintf(stderr, "step %zu (%s ordinal %d%s args '%s') differs\n  C++:    %s  rows=%zu\n  Python: %s  rows=%zu\n", i, user.c_str(),
                    ordinal, array ? " array" : "", st.find("args")->asString().c_str(), got.c_str(), r.rows.size(), expect.c_str(),
                    want.find("rows")->items().size());
            for (size_t k = 0; k < r.rows.size() && k < 3; ++k) fprintf(stderr, "    row C++:    %s\n", normalize(r.rows[k]).c_str());
            for (size_t k = 0; k < want.find("rows")->items().size() && k < 3; ++k)
                fprintf(stderr, "    row Python: %s\n", normalize(want.find("rows")->items()[k].asString()).c_str());
        }
    }
    CHECK(failures == 0);
    // Every query t2launch's table answers has a handler here.
    auto supported = supportedQueries();
    for (const Json& k : goldenFile.find("local_handler_keys")->items()) {
        const std::pair<int, bool> key = {(int)k.items()[0].asInt(), k.items()[1].asBool()};
        bool have = false;
        for (const auto& s : supported) have = have || s == key;
        if (!have) fprintf(stderr, "no handler for ordinal %d%s\n", key.first, key.second ? " (array)" : "");
        CHECK(have);
    }
    printf("won dbquery ok (%zu steps)\n", steps.size());
    return 0;
}
