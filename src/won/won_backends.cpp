#include "won/won_backends.h"

#include "won/won_json.h"

#include <algorithm>

namespace won {

const char* const kBackendKinds[3] = {"tribesnext", "native", "torque"};

void parseEndpoint(const std::string& text, std::string& host, int& port) {
    std::string t = text;
    while (!t.empty() && isspace((unsigned char)t.back())) t.pop_back();
    while (!t.empty() && isspace((unsigned char)t.front())) t.erase(t.begin());
    const size_t colon = t.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= t.size() ||
        t.find_first_not_of("0123456789", colon + 1) != std::string::npos || t.size() - colon - 1 > 5)
        throw WonError("Expected host:port, got '" + text + "'");
    const int p = atoi(t.c_str() + colon + 1);
    if (p <= 0 || p > 65535) throw WonError("Expected host:port, got '" + text + "'");
    host = t.substr(0, colon);
    port = p;
}

namespace {

// What each kind offers: 'n' no address, 'u' http(s) URL, 'e' host:port, 'c' optional chat address, 0 absent.
struct KindServices { char auth, master, irc; };
KindServices servicesOf(const std::string& kind) {
    if (kind == "tribesnext") return {'n', 'u', 'c'};
    if (kind == "native") return {'n', 'n', 'n'};
    if (kind == "torque") return {0, 'e', 0};
    throw WonError("Unknown backend kind: " + kind);
}

std::string stripSlash(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

std::string trim(std::string s) {
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    while (!s.empty() && isspace((unsigned char)s.front())) s.erase(s.begin());
    return s;
}

ServiceSetting parseService(const Json* entry, const char* service, char type, const std::string& kind,
                            const std::string& tribesnextUrl) {
    ServiceSetting s;
    if (!type) {
        // The kind has no such service: a truthy value is an error.
        bool truthy = entry && ((entry->isBool() && entry->asBool()) || (entry->isString() && !entry->asString().empty()));
        if (truthy) throw WonError("The " + kind + " backend has no " + service + " service");
        return s;
    }
    s.present = true;
    bool isTrue = false;
    std::string address;
    if (entry) {
        if (entry->isBool()) isTrue = entry->asBool();
        else if (entry->isString()) {
            if (entry->asString().empty()) isTrue = true;  // checked with no address
            else { isTrue = true; address = entry->asString(); }
        }
    }
    if (!isTrue) return s;
    s.enabled = true;
    if (type == 'n' || (type == 'c' && trim(address).empty())) return s;
    // An address-taking service.
    std::string resolved = trim(address);
    const bool bareTrue = entry && entry->isBool();
    if (resolved.empty() || bareTrue) {
        resolved = (kind == "tribesnext" && std::string(service) == "master") ? tribesnextUrl : "";
    }
    resolved = stripSlash(resolved);
    if (type == 'u') {
        if (resolved.rfind("http://", 0) != 0 && resolved.rfind("https://", 0) != 0)
            throw WonError("The " + kind + " " + service + " service needs an http(s) URL");
        s.address = resolved;
    } else {
        std::string host;
        int port = 0;
        parseEndpoint(resolved, host, port);
        s.address = host + ":" + std::to_string(port);
    }
    return s;
}

}  // namespace

std::vector<Backend> parseBackends(const std::string& spec, const std::string& tribesnextUrl) {
    Json entries = Json::parse(spec);
    if (!entries.isArray()) throw WonError("Backends must be a list");
    std::vector<Backend> out;
    for (const Json& e : entries.items()) {
        const Json* kind = e.isObject() ? e.find("kind") : nullptr;
        if (!kind || !kind->isString()) throw WonError("Unknown backend: " + e.dump());
        const KindServices k = servicesOf(kind->asString());  // throws for an unknown kind
        Backend b;
        b.kind = kind->asString();
        b.auth = parseService(e.find("auth"), "auth", k.auth, b.kind, tribesnextUrl);
        b.master = parseService(e.find("master"), "master", k.master, b.kind, tribesnextUrl);
        b.irc = parseService(e.find("irc"), "irc", k.irc, b.kind, tribesnextUrl);
        out.push_back(b);
    }
    bool anyAuth = false;
    for (const Backend& b : out) anyAuth = anyAuth || b.auth.enabled;
    if (!anyAuth) throw WonError("At least one backend must provide auth");
    return out;
}

static Json serviceJson(const ServiceSetting& s) {
    if (!s.enabled) return Json(false);
    return s.address.empty() ? Json(true) : Json(s.address);
}

std::string formatBackends(const std::vector<Backend>& backends) {
    Json list = Json::array();
    for (const Backend& b : backends) {
        Json o = Json::object();
        o.set("kind", b.kind);
        if (b.auth.present) o.set("auth", serviceJson(b.auth));
        if (b.master.present) o.set("master", serviceJson(b.master));
        if (b.irc.present) o.set("irc", serviceJson(b.irc));
        list.push(o);
    }
    return list.dump();
}

std::vector<Backend> defaultBackends(const std::string& tribesnextUrl) {
    Backend tn, native;
    tn.kind = "tribesnext";
    tn.auth = {true, "", true};
    tn.master = {true, stripSlash(tribesnextUrl), true};
    tn.irc = {true, "", true};
    native.kind = "native";
    native.auth = {true, "", true};
    native.master = {true, "", true};
    native.irc = {true, "", true};
    return {tn, native};
}

std::vector<MasterSource> backendsMasterSources(const std::vector<Backend>& backends) {
    std::vector<MasterSource> out;
    for (const Backend& b : backends) {
        if (!b.master.enabled) continue;
        MasterSource s;
        if (b.kind == "tribesnext") { s.kind = MasterSource::Kind::TribesNext; s.address = b.master.address; }
        else if (b.kind == "native") { s.kind = MasterSource::Kind::Lan; }
        else { s.kind = MasterSource::Kind::Torque; s.address = b.master.address; }
        bool dup = false;
        for (const MasterSource& o : out) dup = dup || (o.kind == s.kind && o.address == s.address);
        if (!dup) out.push_back(s);
    }
    return out;
}

std::vector<Backend> backendsFromMasterSources(const std::vector<MasterSource>& sources, const std::string& tribesnextUrl) {
    std::vector<Backend> b = defaultBackends(tribesnextUrl);
    b[0].master = {false, "", true};
    b[1].master = {false, "", true};
    for (const MasterSource& s : sources) {
        if (s.kind == MasterSource::Kind::TribesNext && !b[0].master.enabled) b[0].master = {true, s.address, true};
        if (s.kind == MasterSource::Kind::Lan) b[1].master = {true, "", true};
    }
    for (const MasterSource& s : sources) {
        if (s.kind != MasterSource::Kind::Torque) continue;
        Backend t;
        t.kind = "torque";
        t.master = {true, s.address, true};
        b.push_back(t);
    }
    return b;
}

std::vector<MasterSource> masterBackendSources(const std::string& choice, const std::string& tribesnextUrl) {
    const std::string url = stripSlash(tribesnextUrl);
    MasterSource lan, tn;
    tn.kind = MasterSource::Kind::TribesNext;
    tn.address = url;
    if (choice == "local") return {lan};
    if (choice == "tribesnext") return {tn};
    if (choice == "hybrid") return {tn, lan};
    throw WonError("Unknown master-server backend: " + choice);
}

std::vector<std::string> authOrder(const std::vector<Backend>& backends) {
    std::vector<std::string> out;
    for (const Backend& b : backends)
        if (b.auth.enabled) out.push_back(b.kind);
    return out;
}

std::vector<std::pair<std::string, std::string>> ircBackends(const std::vector<Backend>& backends) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const Backend& b : backends)
        if (b.irc.enabled) out.push_back({b.kind, b.irc.address});
    return out;
}

}  // namespace won
