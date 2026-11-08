// A TribesNext community session's queries against t2launch's DBProxyQuery: the scenario's canned robot
// server (tests/won_dbquery_tn_scenario.json) answers the robot API for both sides; the Python answers are in
// tests/won_dbquery_tn_golden.json (scripts/gen_dbquery_tn_golden.py), for the TribesNext community alone and
// with the native community also checked.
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

// Dates and unix times depend on when the test runs and the time zone.
static std::string normalize(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size();) {
        auto digit = [&](size_t k) { return k < s.size() && isdigit((unsigned char)s[k]); };
        if (digit(i) && digit(i + 1) && i + 9 < s.size() && s[i + 2] == '/' && digit(i + 3) && digit(i + 4) && s[i + 5] == '/' &&
            digit(i + 6) && digit(i + 7) && digit(i + 8) && digit(i + 9)) {
            size_t j = i + 10;
            if (j + 5 < s.size() && s[j] == ' ' && digit(j + 1) && digit(j + 2) && s[j + 3] == ':' && digit(j + 4) && digit(j + 5)) j += 6;
            out += "<D>";
            i = j;
            continue;
        }
        if (digit(i) && (i == 0 || !digit(i - 1))) {
            size_t j = i;
            while (digit(j)) ++j;
            if (j - i == 10 && atoll(s.substr(i, 10).c_str()) >= 1600000000LL) out += "<T>";
            else out += s.substr(i, j - i);
            i = j;
            continue;
        }
        out += s[i++];
    }
    return out;
}

static std::string urlDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') out += ' ';
        else if (s[i] == '%' && i + 2 < s.size()) { out += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16); i += 2; }
        else out += s[i];
    }
    return out;
}

// The scenario's robot server: the first rule whose endpoint, method and key values match answers.
struct CannedRobot : RobotTransport {
    const Json* rules = nullptr;
    std::string answer(const std::string& endpoint, std::map<std::string, std::string> values) {
        for (const Json& r : rules->items()) {
            if (r.find("endpoint")->asString() != endpoint || values[std::string("method")] != r.find("method")->asString()) continue;
            bool match = true;
            for (const auto& kv : r.find("key")->members())
                match = match && values.count(kv.first) && values[kv.first] == kv.second.asString();
            if (!match) continue;
            std::string out;
            for (const Json& l : r.find("lines")->items()) out += l.asString() + "\n";
            return out;
        }
        throw RobotError("Unable to reach TribesNext robot service");
    }
    std::string get(const std::string& url) override {
        const size_t q = url.find('?');
        const std::string path = url.substr(0, q);
        std::map<std::string, std::string> values;
        size_t p = q == std::string::npos ? url.size() : q + 1;
        while (p < url.size()) {
            size_t amp = url.find('&', p);
            std::string pair = url.substr(p, amp == std::string::npos ? std::string::npos : amp - p);
            size_t eq = pair.find('=');
            values[urlDecode(pair.substr(0, eq))] = eq == std::string::npos ? "" : urlDecode(pair.substr(eq + 1));
            if (amp == std::string::npos) break;
            p = amp + 1;
        }
        return answer(path.substr(path.rfind('/') + 1), values);
    }
    std::string post(const std::string& url, const std::string& body, const std::string&) override {
        std::map<std::string, std::string> values;
        const std::string marker = "name=\"";
        for (size_t p = body.find(marker); p != std::string::npos; p = body.find(marker, p + 1)) {
            size_t nameEnd = body.find('"', p + marker.size());
            size_t valueStart = body.find("\r\n\r\n", nameEnd);
            size_t valueEnd = body.find("\r\n", valueStart + 4);
            if (nameEnd == std::string::npos || valueStart == std::string::npos || valueEnd == std::string::npos) break;
            values[body.substr(p + marker.size(), nameEnd - p - marker.size())] = body.substr(valueStart + 4, valueEnd - valueStart - 4);
        }
        return answer(url.substr(url.rfind('/') + 1), values);
    }
};

static int runMode(const Json& scenario, const Json& answers, bool merged, const char* label) {
    auto canned = std::make_shared<CannedRobot>();
    canned->rules = scenario.find("server");
    EmulatorConfig cfg;
    cfg.passwordIterations = cfg.minVerifyIterations = 1000;
    cfg.robotTransport = canned;
    cfg.backends = parseBackends(std::string("[{\"kind\":\"tribesnext\",\"auth\":true,\"master\":false,\"irc\":true},") +
                                 "{\"kind\":\"native\",\"auth\":true,\"master\":false,\"irc\":" + (merged ? "true" : "false") + "}]");
    Emulator emu(cfg);
    for (const Json& a : scenario.find("accounts")->items())
        emu.community()->createLocalAccount(a.find("name")->asString(), a.find("uid")->asInt(), a.find("password")->asString());
    const Json& tn = *scenario.find("tn_user");
    const std::string tnName = tn.find("name")->asString();
    auto credentials = std::make_shared<AccountCredentials>();
    credentials->certificate.username = tnName;
    credentials->certificate.guid = (uint64_t)tn.find("guid")->asInt();
    emu.robot().seedSession(credentials->certificate.guid, "u");

    std::map<std::string, DbSession> sessions;
    const auto& steps = scenario.find("steps")->items();
    const auto& want = answers.items();
    if (steps.size() != want.size()) { fprintf(stderr, "%s: %zu steps, %zu answers\n", label, steps.size(), want.size()); return 1; }
    int failures = 0;
    for (size_t i = 0; i < steps.size(); ++i) {
        const Json& st = steps[i];
        const std::string user = st.find("user")->asString();
        DbSession& session = sessions[user];
        if (session.username.empty()) {
            session.username = user;
            if (user == tnName) {
                session.provider = "tribesnext";
                session.community = "tribesnext";
                session.credentials = credentials;
                session.userId = (uint32_t)credentials->certificate.guid;
            } else {
                session.provider = "local";
                session.userId = (uint32_t)emu.community()->localAccountUserId(user).value_or(0);
            }
        }
        const int ordinal = (int)st.find("ordinal")->asInt();
        const bool array = st.find("array")->asBool();
        const int limit = (int)st.find("limit")->asInt();
        DbResult r;
        if (!queryAllowedFor(session.community, ordinal, array)) {
            r.status = "1\tTribesNext community operation unavailable";
        } else {
            std::vector<std::string> fields = {"1", (array ? "C" : "") + std::to_string(ordinal), std::to_string(limit)};
            DbQuery q{emu, session, 1, st.find("args")->asString(), fields, ordinal, array, limit};
            r = runDbQuery(q);
        }
        const Json& w = want[i];
        const std::string got = normalize(r.status) + "|" + normalize(r.result);
        const std::string expect = normalize(w.find("status")->asString()) + "|" + normalize(w.find("result")->asString());
        bool same = got == expect && r.rows.size() == w.find("rows")->items().size();
        for (size_t k = 0; same && k < r.rows.size(); ++k) same = normalize(r.rows[k]) == normalize(w.find("rows")->items()[k].asString());
        if (!same) {
            ++failures;
            fprintf(stderr, "[%s] step %zu (%s ordinal %d%s args '%s') differs\n  C++:    %s  rows=%zu\n  Python: %s  rows=%zu\n", label, i,
                    user.c_str(), ordinal, array ? " array" : "", st.find("args")->asString().c_str(), got.c_str(), r.rows.size(),
                    expect.c_str(), w.find("rows")->items().size());
            for (size_t k = 0; k < r.rows.size() && k < 3; ++k) fprintf(stderr, "    row C++:    %s\n", normalize(r.rows[k]).c_str());
            for (size_t k = 0; k < w.find("rows")->items().size() && k < 3; ++k)
                fprintf(stderr, "    row Python: %s\n", normalize(w.find("rows")->items()[k].asString()).c_str());
        }
    }
    return failures;
}

int main() {
    const std::string dir = WON_TEST_DIR;
    Json scenario = Json::parse(slurp(dir + "/won_dbquery_tn_scenario.json"));
    Json golden = Json::parse(slurp(dir + "/won_dbquery_tn_golden.json"));
    int failures = runMode(scenario, *golden.find("plain"), false, "tribesnext only");
    failures += runMode(scenario, *golden.find("merged"), true, "tribesnext + native");
    CHECK(failures == 0);
    // The allowed-query set matches wonemu's TRIBESNEXT_ALLOWED_QUERIES.
    size_t allowed = 0;
    for (int ordinal = 0; ordinal < 200; ++ordinal)
        for (int array = 0; array < 2; ++array) {
            bool pythonAllows = false;
            for (const Json& k : golden.find("allowed")->items())
                pythonAllows = pythonAllows || (k.items()[0].asInt() == ordinal && k.items()[1].asBool() == (array != 0));
            CHECK(queryAllowedFor("tribesnext", ordinal, array != 0) == pythonAllows);
            allowed += pythonAllows;
            CHECK(queryAllowedFor("native", ordinal, array != 0));
        }
    printf("won dbquery tribesnext ok (%zu steps x2, %zu allowed)\n", scenario.find("steps")->items().size(), allowed);
    return 0;
}
