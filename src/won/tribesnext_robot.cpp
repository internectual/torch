#include "won/tribesnext_robot.h"

#include "won/hash.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <curl/curl.h>

namespace won {

// ---------------- parsing helpers ----------------

std::vector<std::string> splitLines(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    bool pending = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\n' || c == '\r' || c == '\v' || c == '\f' || c == 0x1c || c == 0x1d || c == 0x1e) {
            out.push_back(cur);
            cur.clear();
            pending = false;
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
        } else {
            cur += c;
            pending = true;
        }
    }
    if (pending) out.push_back(cur);
    return out;
}

static std::vector<std::string> tabs(const std::string& line) {
    std::vector<std::string> f;
    size_t start = 0;
    for (;;) {
        size_t t = line.find('\t', start);
        f.push_back(line.substr(start, t == std::string::npos ? std::string::npos : t - start));
        if (t == std::string::npos) break;
        start = t + 1;
    }
    return f;
}

static std::string joinFrom(const std::vector<std::string>& f, size_t from, const char* sep = " ") {
    std::string out;
    for (size_t i = from; i < f.size(); ++i) out += (i > from ? sep : "") + f[i];
    return out;
}

static bool isDecimal(const std::string& s) { return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos; }

static std::string decimal(const std::string& v, const char* label) {
    if (!isDecimal(v)) throw RobotError(std::string("Malformed TribesNext ") + label);
    return v;
}

std::string robotUnescape(const std::string& v) {
    std::string out;
    for (size_t i = 0; i < v.size();) {
        if (v[i] == '\\' && i + 1 < v.size()) {
            const char e = v[i + 1];
            if (e == '\\') out += '\\';
            else if (e == 't') out += '\t';
            else if (e == 'n') out += '\n';
            else { out += '\\'; out += e; }
            i += 2;
        } else {
            out += v[i++];
        }
    }
    return out;
}

static void raiseRobotError(const std::vector<std::string>& lines, const std::string& fallback) {
    for (const std::string& line : lines) {
        auto f = tabs(line);
        if (f.size() >= 2 && f[0] == "ERR") {
            std::string msg = joinFrom(f, 2);
            throw RobotError(msg.empty() ? fallback : msg);
        }
    }
}

static RobotPlayer robotPlayer(const std::vector<std::string>& f, size_t from) {
    RobotPlayer p;
    auto at = [&](size_t i) { return from + i < f.size() ? f[from + i] : std::string(); };
    p.name = at(0); p.tag = at(1); p.append = at(2); p.guid = at(3);
    return p;
}

// ---------------- parsers ----------------

RobotProfile parseRobotProfile(const std::vector<std::string>& lines) {
    RobotProfile profile;
    for (const std::string& line : lines) {
        auto f = tabs(line);
        if (f.size() >= 3 && f[0] == "ERR") {
            std::string m = joinFrom(f, 2);
            throw RobotError(m.empty() ? "TribesNext profile lookup failed" : m);
        }
        if (f.size() < 3 || f[0] != "PLAYER") continue;
        const std::string& kind = f[1];
        if (kind == "CLAN" && f.size() >= 10) {
            profile.memberships.push_back({decimal(f[4], "clan ID"), f[5], decimal(f[6], "clan rank"), robotUnescape(f[7]), f[8], f[9]});
        } else if ((kind == "NAME" || kind == "TAG" || kind == "DATE" || kind == "SITE" || kind == "INFO" || kind == "ONLINE") && f.size() >= 4) {
            const char* key = kind == "NAME" ? "name" : kind == "TAG" ? "tag" : kind == "DATE" ? "creation" : kind == "SITE" ? "website"
                              : kind == "INFO" ? "info" : "online";
            profile.fields[key] = robotUnescape(f[3]);
            if (kind == "TAG" && f.size() > 4) profile.fields["append"] = f[4];
        }
    }
    if (!profile.has("name") && !profile.has("website") && !profile.has("info") && !profile.has("creation"))
        throw RobotError("TribesNext robot returned no usable profile");
    return profile;
}

std::vector<RobotSearchHit> parseRobotSearch(const std::vector<std::string>& lines, bool user) {
    std::vector<RobotSearchHit> out;
    const std::string expected = user ? "SEARCH" : "CSEARCH";
    for (const std::string& line : lines) {
        auto f = tabs(line);
        if (f.size() >= 3 && f[0] == "ERR") {
            std::string m = joinFrom(f, 2);
            throw RobotError(m.empty() ? "TribesNext search failed" : m);
        }
        if (f[0] != expected) continue;
        RobotSearchHit h;
        if (user && f.size() >= 7) {
            h.index = f[2]; h.name = f[3]; h.tag = f[4]; h.append = f[5]; h.guid = decimal(f[6], "player GUID");
            out.push_back(h);
        } else if (!user && f.size() >= 5) {
            h.index = f[2]; h.id = decimal(f[3], "clan ID"); h.name = f[4];
            out.push_back(h);
        }
    }
    return out;
}

std::vector<RobotHistoryEvent> parseRobotHistory(const std::vector<std::string>& lines) {
    raiseRobotError(lines, "TribesNext history lookup failed");
    std::map<int64_t, RobotHistoryEvent> events;
    for (const std::string& line : lines) {
        auto f = tabs(line);
        if (f[0] != "PHIST" || f.size() < 7) continue;
        const int64_t index = atoll(decimal(f[2], "history index").c_str());
        RobotHistoryEvent e;
        e.type = f[3]; e.time = f[4]; e.payload = robotUnescape(f[5]); e.templ = f[6];
        e.player = robotPlayer(f, 7);
        e.clan = robotPlayer(f, 11);
        events[index] = e;
    }
    std::vector<RobotHistoryEvent> out;
    for (auto& kv : events) out.push_back(kv.second);
    return out;
}

// _torque_true: a leading number that is not zero.
static bool torqueTrue(const std::string& v) {
    size_t i = 0;
    while (i < v.size() && isspace((unsigned char)v[i])) ++i;
    const size_t start = i;
    if (i < v.size() && (v[i] == '-' || v[i] == '+')) ++i;
    size_t digits = 0;
    while (i < v.size() && isdigit((unsigned char)v[i])) { ++i; ++digits; }
    if (digits) {
        if (i < v.size() && v[i] == '.') { ++i; while (i < v.size() && isdigit((unsigned char)v[i])) ++i; }
    } else if (i < v.size() && v[i] == '.' && i + 1 < v.size() && isdigit((unsigned char)v[i + 1])) {
        ++i;
        while (i < v.size() && isdigit((unsigned char)v[i])) ++i;
    } else {
        return false;
    }
    return atof(v.substr(start, i - start).c_str()) != 0.0;
}

std::string expandHistoryEvent(const RobotHistoryEvent& e) {
    auto playerText = [](const RobotPlayer& p) {
        if (p.tag.empty()) return p.name;
        return p.append == "1" ? p.name + p.tag : p.tag + p.name;
    };
    auto yesNo = [](const std::string& v) { return std::string(torqueTrue(v) ? "YES" : "NO"); };
    std::map<std::string, std::string> values = {{"@player", playerText(e.player)}, {"@clan", e.clan.tag}, {"@player1", ""},
                                                 {"@player2", ""}, {"@payload", e.payload}, {"@payload^", yesNo(e.payload)}};
    auto fields = tabs(e.payload);
    for (size_t i = 0; i < fields.size(); ++i) {
        values["@payload;" + std::to_string(i)] = fields[i];
        values["@payload;" + std::to_string(i) + "^"] = yesNo(fields[i]);
    }
    // Replace every token matching @[0-9a-z@;^]* with its value (unknown tokens become empty).
    std::string out;
    const std::string& t = e.templ;
    for (size_t i = 0; i < t.size();) {
        if (t[i] != '@') { out += t[i++]; continue; }
        size_t j = i + 1;
        while (j < t.size() && (isdigit((unsigned char)t[j]) || (t[j] >= 'a' && t[j] <= 'z') || t[j] == '@' || t[j] == ';' || t[j] == '^')) ++j;
        auto it = values.find(t.substr(i, j - i));
        if (it != values.end()) out += it->second;
        i = j;
    }
    return out;
}

std::vector<RobotPlayer> parseRobotList(const std::vector<std::string>& lines, const std::string& listName) {
    raiseRobotError(lines, "TribesNext list lookup failed");
    std::map<int64_t, RobotPlayer> players;
    for (const std::string& line : lines) {
        auto f = tabs(line);
        if (f[0] != "LIST" || f.size() < 7 || f[1] != listName) continue;
        const int64_t index = atoll(decimal(f[2], "list index").c_str());
        players[index] = {f[3], f[4], f[5], decimal(f[6], "player GUID")};
    }
    std::vector<RobotPlayer> out;
    for (auto& kv : players) out.push_back(kv.second);
    return out;
}

std::vector<RobotMessageHeader> parseRobotMailbox(const std::vector<std::string>& lines) {
    raiseRobotError(lines, "TribesNext mailbox lookup failed");
    std::map<int64_t, RobotMessageHeader> headers;
    std::vector<int64_t> order;  // dict insertion order
    for (const std::string& line : lines) {
        auto f = tabs(line);
        if (f.size() < 3) continue;
        if (f[0] == "MSG" && f.size() >= 6) {
            const int64_t id = atoll(decimal(f[1], "message ID").c_str());
            if (!headers.count(id)) { headers[id].id = id; order.push_back(id); }
            RobotMessageHeader& h = headers[id];
            h.box = f[2]; h.read = f[3] == "true"; h.type = f[4]; h.time = f[5]; h.hasTime = true;
        } else if ((f[0] == "SBJ" || f[0] == "SNDR") && isDecimal(f[1])) {
            auto it = headers.find(atoll(f[1].c_str()));
            if (it == headers.end()) continue;
            if (f[0] == "SBJ") it->second.subject = robotUnescape(f[2]);
            else it->second.sender = robotPlayer(f, 2);
        }
    }
    std::vector<RobotMessageHeader> out;
    for (int64_t id : order)
        if (headers[id].hasTime) out.push_back(headers[id]);
    return out;
}

RobotMessage parseRobotMessage(const std::vector<std::string>& lines) {
    raiseRobotError(lines, "TribesNext message read failed");
    RobotMessage m;
    std::map<int64_t, RobotPlayer> to, cc;
    for (const std::string& line : lines) {
        auto f = tabs(line);
        if (f.size() < 3) continue;
        const std::string& kind = f[0];
        if (kind == "MSG2" && f.size() >= 5) {
            m.id = atoll(decimal(f[1], "message ID").c_str());
            m.hasId = true;
            m.deleted = f[2] == "true";
            m.type = f[3];
            m.time = f[4];
        } else if (kind == "SBJ") {
            m.subject = robotUnescape(f[2]);
        } else if (kind == "BDY") {
            m.body = robotUnescape(f[2]);
        } else if (kind == "SNDR") {
            m.sender = robotPlayer(f, 2);
        } else if ((kind == "TO" || kind == "CC") && f.size() >= 4 && isDecimal(f[2])) {
            (kind == "TO" ? to : cc)[atoll(f[2].c_str())] = robotPlayer(f, 3);
        }
    }
    if (!m.hasId) throw RobotError("TribesNext robot returned no usable message");
    for (auto& kv : to) m.to.push_back(kv.second);
    for (auto& kv : cc) m.cc.push_back(kv.second);
    return m;
}

int64_t parseRobotMailSend(const std::vector<std::string>& lines) {
    for (const std::string& line : lines) {
        auto f = tabs(line);
        if (f.size() >= 3 && f[0] == "ERR") {
            if (f[2] == "INVALID_RECIP") throw RobotError("Invalid recipient");
            if (f[2] == "INVALID_SBJ") throw RobotError("A subject is required");
            if (f[2] == "INVALID_BODY") throw RobotError("A message body is required");
            throw RobotError(joinFrom(f, 2));
        }
        if (f[0] == "SUCCESS" && f.size() >= 2) return atoll(decimal(f[1], "message ID").c_str());
    }
    throw RobotError("TribesNext robot did not confirm the sent message");
}

RobotClan parseRobotClan(const std::vector<std::string>& lines) {
    RobotClan clan;
    for (const std::string& line : lines) {
        auto f = tabs(line);
        if (f.size() >= 3 && f[0] == "ERR") {
            std::string m = joinFrom(f, 2);
            throw RobotError(m.empty() ? "TribesNext clan lookup failed" : m);
        }
        if (f.size() < 3 || f[0] != "CLAN") continue;
        const std::string& kind = f[1];
        if (kind == "MEMB" && f.size() >= 11) {
            clan.members.push_back({f[4], f[5], f[6], decimal(f[7], "player GUID"), decimal(f[8], "clan rank"), robotUnescape(f[9]), f[10]});
        } else if ((kind == "NAME" || kind == "TAG" || kind == "RECR" || kind == "SITE" || kind == "DATE" || kind == "PICT" ||
                    kind == "ACTIVE" || kind == "INFO") && f.size() >= 4) {
            const char* key = kind == "NAME" ? "name" : kind == "TAG" ? "tag" : kind == "RECR" ? "recruiting" : kind == "SITE" ? "website"
                              : kind == "DATE" ? "creation" : kind == "PICT" ? "picture" : kind == "ACTIVE" ? "active" : "info";
            clan.fields[key] = robotUnescape(f[3]);
            if (kind == "TAG" && f.size() > 4) clan.fields["append"] = f[4];
        }
    }
    if (clan.get("name").empty()) throw RobotError("TribesNext robot returned no usable clan");
    return clan;
}

// ---------------- transport ----------------

namespace {

size_t curlSink(char* p, size_t size, size_t n, void* user) {
    std::string* out = (std::string*)user;
    if (out->size() + size * n > kRobotMaxBytes + 1) return 0;
    out->append(p, size * n);
    return size * n;
}

bool validUtf8(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        size_t extra = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : (size_t)-1;
        if (extra == (size_t)-1 || i + extra >= s.size() + (extra ? 0 : 1)) { if (extra != 0) return false; }
        for (size_t k = 1; k <= extra; ++k)
            if (i + k >= s.size() || ((unsigned char)s[i + k] & 0xC0) != 0x80) return false;
        i += extra + 1;
    }
    return true;
}

std::string latin1ToUtf8(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (c < 0x80) out += (char)c;
        else { out += (char)(0xC0 | (c >> 6)); out += (char)(0x80 | (c & 0x3F)); }
    }
    return out;
}

class CurlRobotTransport : public RobotTransport {
public:
    explicit CurlRobotTransport(int timeout) : timeout_(timeout) {}
    std::string get(const std::string& url) override { return perform(url, nullptr, ""); }
    std::string post(const std::string& url, const std::string& body, const std::string& type) override { return perform(url, &body, type); }

private:
    int timeout_;
    std::string perform(const std::string& url, const std::string* body, const std::string& type) {
        CURL* curl = curl_easy_init();
        if (!curl) throw RobotError("Unable to reach TribesNext robot service");
        std::string out;
        curl_slist* headers = nullptr;
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "Tribes 2");
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)timeout_);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlSink);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
        if (body) {
            headers = curl_slist_append(headers, ("Content-Type: " + (type.empty() ? std::string("application/octet-stream") : type)).c_str());
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
            curl_easy_setopt(curl, CURLOPT_POST, 1L);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body->data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body->size());
        }
        CURLcode rc = curl_easy_perform(curl);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_cleanup(curl);
        if (headers) curl_slist_free_all(headers);
        if (rc == CURLE_WRITE_ERROR) throw RobotError("TribesNext robot response exceeds size limit");
        if (rc != CURLE_OK) throw RobotError("Unable to reach TribesNext robot service");
        if (status != 200) throw RobotError("TribesNext robot endpoint returned HTTP " + std::to_string(status));
        return validUtf8(out) ? out : latin1ToUtf8(out);
    }
};

std::string quotePlus(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '_' || c == '.' || c == '-' || c == '~') out += (char)c;
        else if (c == ' ') out += '+';
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

int64_t monotonicSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

std::shared_ptr<RobotTransport> curlRobotTransport(int timeoutSeconds) { return std::make_shared<CurlRobotTransport>(timeoutSeconds); }

// ---------------- client ----------------

RobotClient::RobotClient(std::string baseUrl, std::shared_ptr<RobotTransport> transport) : transport_(std::move(transport)) {
    while (!baseUrl.empty() && baseUrl.back() == '/') baseUrl.pop_back();
    if (baseUrl.rfind("http://", 0) != 0 && baseUrl.rfind("https://", 0) != 0) throw WonError("Invalid TribesNext robot base URL");
    base_ = baseUrl + "/";
    if (!transport_) transport_ = curlRobotTransport();
}

std::vector<std::string> RobotClient::request(const std::string& endpoint, const Params& params) {
    std::string url = base_ + endpoint;
    if (!params.empty()) {
        url += "?";
        for (size_t i = 0; i < params.size(); ++i) url += (i ? "&" : "") + quotePlus(params[i].first) + "=" + quotePlus(params[i].second);
    }
    return splitLines(transport_->get(url));
}

std::vector<std::string> RobotClient::requestPost(const std::string& endpoint, const Params& fields) {
    const std::string boundary = "---------------------------" + hexEncode(randomBytes(12));
    std::string body;
    for (const auto& kv : fields) body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + kv.first + "\"\r\n\r\n" + kv.second + "\r\n";
    body += "--" + boundary + "--\r\n";
    return splitLines(transport_->post(base_ + endpoint, body, "multipart/form-data; boundary=" + boundary));
}

static std::string lineValue(const std::vector<std::string>& lines, const std::string& prefix) {
    for (const std::string& line : lines) {
        if (line.rfind(prefix, 0) == 0) {
            std::string v = line.substr(prefix.size());
            while (!v.empty() && isspace((unsigned char)v.back())) v.pop_back();
            while (!v.empty() && isspace((unsigned char)v.front())) v.erase(v.begin());
            return v;
        }
        if (line.rfind("ERR:", 0) == 0) {
            std::string m = line.substr(4);
            while (!m.empty() && isspace((unsigned char)m.back())) m.pop_back();
            while (!m.empty() && isspace((unsigned char)m.front())) m.erase(m.begin());
            throw RobotError(m.empty() ? "TribesNext robot login failed" : m);
        }
    }
    return "";
}

static bool isHexText(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s)
        if (!isxdigit(c)) return false;
    return true;
}

RobotClient::Session RobotClient::startSession(const AccountCredentials& c) {
    const AccountCertificate& cert = c.certificate;
    // Nonce: "1" + random hex, half the modulus's hex length.
    const size_t modulusChars = tabs(cert.wireText)[3].size();
    const size_t nonceChars = modulusChars / 2;
    if (nonceChars < 1 || nonceChars > 512) throw RobotError("Invalid TribesNext account modulus length");
    const std::string nonce = "1" + hexEncode(randomBytes((nonceChars + 1) / 2)).substr(0, nonceChars - 1);
    auto challenge = request("robot_login.php", {{"guid", std::to_string(cert.guid)}, {"nonce", nonce}});
    const std::string encrypted = lineValue(challenge, "CHALLENGE: ");
    if (!isHexText(encrypted)) throw RobotError("Malformed TribesNext robot challenge");
    const BigInt e = BigInt::fromHex(encrypted);
    if (e >= cert.modulus) throw RobotError("TribesNext robot challenge exceeds account modulus");
    std::string plain = BigInt::powMod(e, c.privateExponent, cert.modulus).toHex();
    auto lower = [](std::string s) { for (char& ch : s) ch = (char)tolower((unsigned char)ch); return s; };
    if (lower(plain).rfind(lower(nonce), 0) != 0) throw RobotError("TribesNext robot challenge did not echo its nonce");
    const std::string response = plain.substr(nonce.size());
    if (response.empty()) throw RobotError("TribesNext robot challenge response is empty");
    auto uuidLines = request("robot_login.php", {{"guid", std::to_string(cert.guid)}, {"response", response}});
    const std::string uuid = lineValue(uuidLines, "UUID: ");
    if (uuid.empty()) throw RobotError("TribesNext robot did not return a session UUID");
    Session s{uuid, monotonicSeconds()};
    sessions_[cert.guid] = s;
    return s;
}

void RobotClient::seedSession(uint64_t guid, const std::string& uuid) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    sessions_[guid] = Session{uuid, monotonicSeconds()};
}

RobotClient::Session& RobotClient::ensureSession(const AccountCredentials& c) {
    const uint64_t guid = c.certificate.guid;
    auto it = sessions_.find(guid);
    if (it == sessions_.end()) {
        startSession(c);
        return sessions_[guid];
    }
    if (monotonicSeconds() - it->second.refreshedAt < kRobotSessionRefreshSeconds) return it->second;
    auto lines = request("robot_login.php", {{"guid", std::to_string(guid)}, {"uuid", it->second.uuid}});
    for (const std::string& l : lines)
        if (l.rfind("REFRESHED", 0) == 0) {
            it->second.refreshedAt = monotonicSeconds();
            return it->second;
        }
    sessions_.erase(guid);
    startSession(c);
    return sessions_[guid];
}

std::vector<std::string> RobotClient::sessionCall(const AccountCredentials& c, const std::function<std::vector<std::string>(const Session&)>& send) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    std::vector<std::string> lines = send(ensureSession(c));
    bool unauth = false;
    for (const std::string& l : lines) {
        auto f = tabs(l);
        static const std::string suffix = "\tUNAUTHENTICATED";
        if (f[0] == "ERR" && l.size() >= suffix.size() && l.compare(l.size() - suffix.size(), suffix.size(), suffix) == 0) unauth = true;
    }
    if (!unauth) return lines;
    sessions_.erase(c.certificate.guid);
    Session s;
    try {
        s = startSession(c);
    } catch (const RobotError&) {
        return lines;
    }
    return send(s);
}

std::vector<std::string> RobotClient::sessionGet(const char* endpoint, const AccountCredentials& c, const std::string& method, const Params& args) {
    return sessionCall(c, [&](const Session& s) {
        Params params = {{"guid", std::to_string(c.certificate.guid)}, {"uuid", s.uuid}, {"method", method}};
        params.insert(params.end(), args.begin(), args.end());
        return request(endpoint, params);
    });
}

std::vector<std::string> RobotClient::sessionPost(const char* endpoint, const AccountCredentials& c, const std::string& method, const Params& fields) {
    return sessionCall(c, [&](const Session& s) {
        Params values = {{"guid", std::to_string(c.certificate.guid)}, {"uuid", s.uuid}, {"method", method}};
        values.insert(values.end(), fields.begin(), fields.end());
        return requestPost(endpoint, values);
    });
}

RobotProfile RobotClient::userView(const AccountCredentials& c, const std::string& guid) {
    return parseRobotProfile(sessionGet("robot_browser.php", c, "uview", {{"a0", guid}}));
}
std::vector<RobotHistoryEvent> RobotClient::userHistory(const AccountCredentials& c, const std::string& guid) {
    return parseRobotHistory(sessionGet("robot_browser.php", c, "uhist", {{"a0", guid}}));
}
std::vector<RobotPlayer> RobotClient::playerList(const AccountCredentials& c, const std::string& list) {
    return parseRobotList(sessionGet("robot_mail.php", c, "viewlist", {{"list", list}}), list);
}
void RobotClient::addListPlayer(const AccountCredentials& c, const std::string& list, const std::string& guid) {
    raiseRobotError(sessionGet("robot_mail.php", c, "addlist", {{"list", list}, {"target", guid}}), "TribesNext " + list + " list update failed");
}
void RobotClient::removeListPlayer(const AccountCredentials& c, const std::string& list, const std::string& guid) {
    raiseRobotError(sessionGet("robot_mail.php", c, "dellist", {{"list", list}, {"target", guid}}), "TribesNext " + list + " list update failed");
}
void RobotClient::answerInvite(const AccountCredentials& c, const std::string& clanId, bool accept) {
    raiseRobotError(sessionGet("robot_browser.php", c, accept ? "uaccept" : "ureject", {{"a0", clanId}}), "TribesNext invitation response failed");
}
std::vector<RobotMessageHeader> RobotClient::mailbox(const AccountCredentials& c, const std::string& box, int64_t first, int64_t last, int64_t since) {
    return parseRobotMailbox(sessionGet("robot_mail.php", c, "box",
                                        {{"box", box}, {"first", std::to_string(first)}, {"last", std::to_string(last)}, {"since", std::to_string(since)}}));
}
RobotMessage RobotClient::readMessage(const AccountCredentials& c, int64_t id) {
    return parseRobotMessage(sessionGet("robot_mail.php", c, "read", {{"id", std::to_string(id)}}));
}
void RobotClient::deleteMessage(const AccountCredentials& c, int64_t id, bool deleted) {
    raiseRobotError(sessionGet("robot_mail.php", c, "delete", {{"id", std::to_string(id)}, {"set", deleted ? "1" : "0"}}), "TribesNext message delete failed");
}
int64_t RobotClient::sendMail(const AccountCredentials& c, const std::string& subject, const std::string& contents,
                              const std::vector<std::string>& toGuids, const std::vector<std::string>& ccGuids) {
    // The robot rejects an empty CC list, and drops a CC recipient already on To: repeat one To GUID.
    std::vector<std::string> cc = ccGuids;
    if (cc.empty() && !toGuids.empty()) cc.push_back(toGuids[0]);
    auto join = [](const std::vector<std::string>& v) {
        std::string out;
        for (size_t i = 0; i < v.size(); ++i) out += (i ? "," : "") + v[i];
        return out;
    };
    return parseRobotMailSend(sessionPost("robot_mail.php", c, "send", {{"subject", subject}, {"contents", contents}, {"to", join(toGuids)}, {"cc", join(cc)}}));
}
RobotClan RobotClient::clanView(const AccountCredentials& c, const std::string& clanId) {
    return parseRobotClan(sessionGet("robot_browser.php", c, "cview", {{"a0", clanId}}));
}
std::vector<RobotSearchHit> RobotClient::userSearch(const AccountCredentials& c, const std::string& name) {
    return parseRobotSearch(sessionGet("robot_browser.php", c, "usearch", {{"a0", name}}), true);
}
std::vector<RobotSearchHit> RobotClient::clanSearch(const AccountCredentials& c, const std::string& name) {
    return parseRobotSearch(sessionGet("robot_browser.php", c, "csearch", {{"a0", name}}), false);
}

}  // namespace won
