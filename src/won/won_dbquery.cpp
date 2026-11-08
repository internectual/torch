#include "won/won_dbquery.h"

#include "won/tribesnext.h"

#include <ctime>
#include <set>
#include <map>
#include <optional>

namespace won {

namespace {

std::vector<std::string> splitTabs(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        size_t t = s.find('\t', start);
        out.push_back(s.substr(start, t == std::string::npos ? std::string::npos : t - start));
        if (t == std::string::npos) break;
        start = t + 1;
    }
    return out;
}

std::string joinTabs(const std::vector<std::string>& v, size_t from) {
    std::string out;
    for (size_t i = from; i < v.size(); ++i) out += (i > from ? "\t" : "") + v[i];
    return out;
}

DbResult ok(const std::string& text, const std::string& result = "") {
    DbResult r;
    r.status = "0\t" + text;
    r.result = result;
    return r;
}

DbResult fail(const std::string& text, const std::string& result = "") {
    DbResult r;
    r.status = "1\t" + text;
    r.result = result;
    r.code = 1;
    return r;
}

std::string formatDate(int64_t t) {
    time_t tt = (time_t)t;
    tm tmv{};
    localtime_r(&tt, &tmv);
    char buf[32];
    strftime(buf, sizeof buf, "%m/%d/%Y %H:%M", &tmv);
    return buf;
}

bool pyInt(const std::string& text, int64_t& out, std::string& error);  // defined with the other helpers below

bool parseInt(const std::string& s, int64_t& out) {
    if (s.empty()) return false;
    size_t i = s[0] == '-' ? 1 : 0;
    if (i == s.size() || s.find_first_not_of("0123456789", i) != std::string::npos) return false;
    out = atoll(s.c_str());
    return true;
}

bool motdEditor(DbQuery& q) { return q.emulator.isMotdEditor(q.session.username, q.session.provider); }

// (0, False): the welcome / message of the day.
DbResult welcome(DbQuery& q) {
    auto motd = q.emulator.community()->getMotd();
    return ok("", motd ? *motd : q.emulator.config().defaultMotd);
}

// (4, False)
DbResult updateMotd(DbQuery& q) {
    if (!motdEditor(q)) return fail("Only T2Launch MOTD editors can change the message of the day");
    q.emulator.community()->setMotd(q.arguments);
    return ok("Message of the day updated");
}

// (0, True) and (100, True)
DbResult news(DbQuery& q) {
    try {
        auto f = splitTabs(q.arguments);
        int64_t category = 105;
        if (q.ordinal == 100) {
            std::string err;
            if (!f.empty() && !f.back().empty() && !pyInt(f.back(), category, err)) return fail(err, "0");
            q.session.newsCategory = (int)category;
        } else {
            category = q.session.newsCategory;
        }
        int64_t page = q.fields.size() > 2 ? atoll(q.fields[2].c_str()) : 0;
        page = std::max<int64_t>(0, std::min<int64_t>(page, 100));
        int64_t total = 0;
        auto articles = q.emulator.community()->listNews((int)category, (int)(page * 23), 23, &total);
        DbResult r;
        r.status = "0\t\t" + std::to_string(total) + "\t0";
        r.result = std::to_string(total);
        for (size_t i = 0; i < articles.size(); ++i) {
            const NewsArticle& a = articles[i];
            std::vector<std::string> row = {std::to_string(i), std::to_string(a.articleId), std::to_string(a.articleId), "1",
                                            formatDate(a.createdAt), std::to_string(a.updatedAt), std::to_string(a.authorId), "",
                                            a.authorName, std::to_string(a.authorId), a.authorTag,
                                            std::to_string(a.authorAppending), std::to_string(a.categoryId), a.title, a.body};
            r.rows.push_back(joinTabs(row, 0));
        }
        return r;
    } catch (const WonError& e) {
        return fail(e.what(), "0");
    }
}

// (1, False)
DbResult postNews(DbQuery& q) {
    try {
        auto f = splitTabs(q.arguments);
        int64_t category = 0;
        std::string err;
        if (f.size() < 3) throw WonError("Invalid news post request");
        if (!pyInt(f[0], category, err)) throw WonError(err);
        int64_t id = q.emulator.community()->postNews((int)category, q.session.username, q.session.userId, f[1], joinTabs(f, 2));
        return ok("Article submitted", std::to_string(id));
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (2, False)
DbResult editNews(DbQuery& q) {
    try {
        auto f = splitTabs(q.arguments);
        int64_t id = 0, category = 0;
        std::string err;
        if (f.size() < 6) throw WonError("Article not found or not owned by this account");
        if (!pyInt(f[1], id, err) || !pyInt(f[4], category, err)) throw WonError(err);
        if (!q.emulator.community()->editNews(id, q.session.username, (int)category, f[5], joinTabs(f, 6), motdEditor(q)))
            throw WonError("Article not found or not owned by this account");
        return ok("Article updated");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (3, False)
DbResult deleteNews(DbQuery& q) {
    try {
        auto f = splitTabs(q.arguments);
        int64_t id = 0;
        std::string err;
        if (!pyInt(f[0], id, err)) throw WonError(err);
        if (!q.emulator.community()->deleteNews(id, q.session.username, motdEditor(q)))
            throw WonError("Article not found or not owned by this account");
        return ok("Article deleted");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (69, *): one digit per requested user id, 1 when that user has an IRC session.
DbResult onlineStatus(DbQuery& q) {
    auto online = q.emulator.onlineUserIds();
    std::string result;
    if (!q.arguments.empty())
        for (const std::string& id : splitTabs(q.arguments)) {
            int64_t v = 0;
            result += parseInt(id, v) && v >= 0 && online.count(v) ? '1' : '0';
        }
    return ok("", result);
}

// ---- helpers shared by the community handlers ----

std::string lowerAscii(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

std::string trimmed(std::string s) {
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    while (!s.empty() && isspace((unsigned char)s.front())) s.erase(s.begin());
    return s;
}

bool allDigits(const std::string& s) { return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos; }

// int(text) as Python spells its failure (the message the stock UI would show).
bool pyInt(const std::string& text, int64_t& out, std::string& error) {
    std::string t = trimmed(text);
    size_t i = (!t.empty() && (t[0] == '-' || t[0] == '+')) ? 1 : 0;
    if (i >= t.size() || t.find_first_not_of("0123456789", i) != std::string::npos) {
        error = "invalid literal for int() with base 10: '" + text + "'";
        return false;
    }
    out = atoll(t.c_str());
    return true;
}

std::vector<std::string> csvNames(const std::string& s) {
    std::vector<std::string> out;
    size_t p = 0;
    while (p <= s.size()) {
        size_t c = s.find(',', p);
        std::string name = trimmed(s.substr(p, c == std::string::npos ? std::string::npos : c - p));
        if (!name.empty()) out.push_back(name);
        if (c == std::string::npos) break;
        p = c + 1;
    }
    return out;
}

// str.splitlines() count.
size_t splitlinesCount(const std::string& s) {
    size_t lines = 0;
    bool open = false;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\n' || c == '\r' || c == '\v' || c == '\f' || c == 0x1c || c == 0x1d || c == 0x1e) {
            ++lines;
            open = false;
            if (c == '\r' && i + 1 < s.size() && s[i + 1] == '\n') ++i;
        } else {
            open = true;
        }
    }
    return lines + (open ? 1 : 0);
}

std::optional<Profile> resolveProfile(DbQuery& q, const std::string& usernameIn) {
    const std::string username = trimmed(usernameIn);
    CommunityStore& store = *q.emulator.community();
    auto profile = store.getProfile(username);
    if (!profile && allDigits(username)) profile = store.getProfileByUserId(atoll(username.c_str()));
    if (!profile && q.emulator.accountExists(username))
        profile = store.ensureProfile(username, q.emulator.authUserId(username));
    return profile;
}

std::optional<Profile> resolveProfileReference(DbQuery& q, const std::string& referenceIn) {
    const std::string reference = trimmed(referenceIn);
    auto profile = reference.empty() ? std::nullopt : resolveProfile(q, reference);
    if (!profile && (reference.empty() || allDigits(reference))) {
        // Some legacy profile tabs pass a numeric metadata field: reuse the profile last returned here.
        const std::string fallback = !q.session.lastProfileUsername.empty() ? q.session.lastProfileUsername : q.session.username;
        profile = q.emulator.community()->ensureProfile(fallback, q.emulator.authUserId(fallback));
    }
    return profile;
}

std::string mailRow(const SqlRow& m) {
    auto s = [&](const char* k) { return m.at(k).asString(); };
    const std::string body = s("body");
    std::vector<std::string> f = {s("mail_id"), s("sender_name"), s("sender_tag"), s("sender_appending"), s("sender_id"),
                                  s("recipient_name"), s("recipient_tag"), s("recipient_appending"), s("recipient_id"),
                                  formatDate(m.at("created_at").asInt()), s("is_cc"), s("is_deleted"), s("is_read"),
                                  s("to_list"), s("cc_list"), s("subject"), std::to_string(std::max<size_t>(1, splitlinesCount(body))), body};
    return joinTabs(f, 0);
}

// (1, True): the inbox after a mail id.
DbResult inbox(DbQuery& q) {
    int64_t after = 0;
    std::string err;
    const std::string arg = trimmed(q.arguments);
    if (!arg.empty() && !pyInt(arg, after, err)) return fail(err, "0");
    auto messages = q.emulator.community()->inbox(q.session.username, after, q.limit);
    DbResult r = ok("", std::to_string(messages.size()));
    for (const SqlRow& m : messages) r.rows.push_back(mailRow(m));
    return r;
}

// (14, True)
DbResult deletedMail(DbQuery& q) {
    auto messages = q.emulator.community()->inbox(q.session.username, 0, q.limit, true, true);
    DbResult r = ok("", std::to_string(messages.size()));
    for (const SqlRow& m : messages) r.rows.push_back(mailRow(m));
    return r;
}

// (6, False) delete and (7, False) mark read
DbResult updateMail(DbQuery& q) {
    int64_t id = 0;
    std::string err;
    if (!pyInt(q.arguments, id, err)) return fail(err);
    if (!q.emulator.community()->updateMail(q.session.username, id, q.ordinal == 7 ? 1 : -1, q.ordinal == 6 ? 1 : -1))
        return fail("Mail message not found");
    return ok("Updated");
}

// (5, False)
DbResult sendMail(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    if (f.size() < 4) return fail("Invalid mail request");
    const auto toNames = csvNames(f[0]), ccNames = csvNames(f[1]);
    std::vector<CommunityStore::Recipient> recipients;
    for (const auto& n : toNames) recipients.push_back({n, false});
    for (const auto& n : ccNames) recipients.push_back({n, true});
    try {
        auto known = q.emulator.knownAccountNames(q.session.username);
        for (const auto& r : recipients) {
            if (!known.count(lowerAscii(r.username))) throw WonError("Player not found: " + r.username);
            q.emulator.community()->ensureProfile(r.username, q.emulator.authUserId(r.username));
        }
        auto join = [](const std::vector<std::string>& v) {
            std::string out;
            for (size_t i = 0; i < v.size(); ++i) out += (i ? ", " : "") + v[i];
            return out;
        };
        const int64_t count = q.emulator.community()->sendMail(q.session.username, q.emulator.authUserId(q.session.username, q.session.provider),
                                                               recipients, f[2], joinTabs(f, 3), join(toNames), join(ccNames));
        return ok("Mail sent", std::to_string(count));
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (2, True)
DbResult blockList(DbQuery& q) {
    auto blocked = q.emulator.community()->emailBlockList(q.session.username);
    if ((int)blocked.size() > q.limit) blocked.resize((size_t)q.limit);
    DbResult r = ok("", std::to_string(blocked.size()));
    for (const SqlRow& e : blocked)
        r.rows.push_back(joinTabs({e.at("username").asString(), e.at("tag").asString(), e.at("appending").asString(),
                                   e.at("user_id").asString(), e.at("blocked_count").asString()}, 0));
    return r;
}

// (8, False) unblock and (9, False) block
DbResult changeBlock(DbQuery& q) {
    const std::string name = trimmed(q.arguments);
    try {
        if (!q.emulator.knownAccountNames(q.session.username).count(lowerAscii(name))) throw WonError("Player not found");
        q.emulator.community()->ensureProfile(name, q.emulator.authUserId(name));
        if (q.ordinal == 9) {
            q.emulator.community()->setEmailBlock(q.session.username, name);
            return ok("Sender blocked");
        }
        if (!q.emulator.community()->removeEmailBlock(q.session.username, name)) throw WonError("Blocked sender not found");
        return ok("Block removed");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (5, True)
DbResult buddyList(DbQuery& q) {
    std::string target = trimmed(q.arguments);
    if (target.empty()) target = q.session.username;
    auto profile = resolveProfileReference(q, target);
    if (!profile) return fail("Player not found", "0");
    auto buddies = q.emulator.community()->listBuddies(profile->username);
    if ((int)buddies.size() > q.limit) buddies.resize((size_t)q.limit);
    DbResult r = ok("", std::to_string(buddies.size()));
    for (const SqlRow& b : buddies)
        r.rows.push_back(joinTabs({b.at("display_name").asString(), b.at("tag").asString(), b.at("appending").asString(),
                                   b.at("user_id").asString(), ""}, 0));
    return r;
}

// (10, False) add and (11, False) remove
DbResult changeBuddy(DbQuery& q) {
    const std::string name = trimmed(q.arguments);
    try {
        if (!q.emulator.knownAccountNames(q.session.username).count(lowerAscii(name))) throw WonError("Player not found");
        if (q.ordinal == 10) {
            q.emulator.community()->addBuddy(q.session.username, q.emulator.authUserId(q.session.username, q.session.provider),
                                             name, q.emulator.authUserId(name));
            return ok("Buddy added");
        }
        if (!q.emulator.community()->removeBuddy(q.session.username, name)) throw WonError("Buddy not found");
        return ok("Buddy removed");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (26, False)
DbResult clearBuddies(DbQuery& q) {
    q.emulator.community()->clearBuddies(q.session.username);
    return ok("Buddy list cleared");
}

// (12, True): a profile's history; the local community only records when it first saw the player.
DbResult history(DbQuery& q) {
    auto profile = resolveProfileReference(q, q.arguments);
    if (!profile) return fail("Player not found", "0");
    DbResult r = ok("", "1");
    r.rows.push_back("Local community profile first seen on " + formatDate(profile->registeredAt) + ".");
    return r;
}

// (15, True)
DbResult links(DbQuery& q) {
    std::vector<std::pair<std::string, std::string>> all = {{"Tribes 2 Home Page", "www.tribes2.com"},
                                                            {"T2 Technical Information", "sierrastudios.com/games/tribes2/support"}};
    if ((int)all.size() > q.limit) all.resize((size_t)q.limit);
    DbResult r = ok("", std::to_string(all.size()));
    for (auto& l : all) r.rows.push_back("0\t" + l.first + "\t" + l.second);
    return r;
}

// ---- profiles and tribes ----

SqlRow requireTribeAdmin(DbQuery& q, const std::string& tribe, int minimumAccess = 2) {
    auto m = q.emulator.community()->membership(tribe, q.session.username);
    if (!m || (*m)["access"].asInt() < minimumAccess) throw WonError("Tribe administrator access required");
    return *m;
}

std::string firstField(const std::string& s) { return trimmed(s.substr(0, s.find('\t'))); }
std::string fieldAt(const std::vector<std::string>& f, size_t i, const std::string& fallback = "") { return i < f.size() ? f[i] : fallback; }

std::string formatDay(int64_t t) {
    time_t tt = (time_t)t;
    tm tmv{};
    localtime_r(&tt, &tmv);
    char buf[16];
    strftime(buf, sizeof buf, "%m/%d/%Y", &tmv);
    return buf;
}

// ---- TribesNext sessions: lookups and community queries answered through the robot API ----

// "Native" stands for Python's None (not a TribesNext session, or a name TribesNext does not know that
// the native community may); "Unavailable" for False.
enum class Remote { Native, Unavailable, NotFound, Ok };

bool isTribesNext(DbQuery& q) { return q.session.community == "tribesnext"; }
bool mergesNative(DbQuery& q) { return q.emulator.mergesNativeCommunity(q.session.community); }

Remote tnSearch(DbQuery& q, bool clans, const std::string& search, std::vector<RobotSearchHit>& out) {
    if (!isTribesNext(q)) return Remote::Native;
    if (!q.session.credentials) return Remote::Unavailable;
    try {
        out = clans ? q.emulator.robot().clanSearch(*q.session.credentials, search)
                    : q.emulator.robot().userSearch(*q.session.credentials, search);
        return Remote::Ok;
    } catch (const WonError&) {
        return Remote::Unavailable;
    }
}

struct Guid {
    Remote state = Remote::NotFound;  // Ok, NotFound (None) or Unavailable (False)
    int64_t value = 0;
};

// A player name or GUID to a GUID: the installed public store first, then the robot's exact-name search.
Guid tnGuid(DbQuery& q, const std::string& referenceIn) {
    const std::string reference = trimmed(referenceIn);
    Guid g;
    if (allDigits(reference)) { g.state = Remote::Ok; g.value = atoll(reference.c_str()); return g; }
    for (const std::string& dir : q.emulator.config().tribesnextStoreDirs)
        if (uint32_t guid = publicStoreGuid(dir + "/public.store", reference)) { g.state = Remote::Ok; g.value = guid; return g; }
    std::vector<RobotSearchHit> matches;
    if (tnSearch(q, false, reference, matches) == Remote::Unavailable) { g.state = Remote::Unavailable; return g; }
    for (const auto& m : matches)
        if (lowerAscii(m.name) == lowerAscii(reference)) { g.state = Remote::Ok; g.value = atoll(m.guid.c_str()); return g; }
    return g;
}

struct TnProfile {
    Remote state = Remote::Native;
    RobotProfile profile;
    int64_t guid = 0;
};

TnProfile tnProfile(DbQuery& q, const std::string& reference) {
    TnProfile r;
    if (!isTribesNext(q)) return r;
    if (!q.session.credentials) { r.state = Remote::Unavailable; return r; }
    Guid g = tnGuid(q, reference);
    if (g.state == Remote::Unavailable) { r.state = Remote::Unavailable; return r; }
    if (g.state == Remote::NotFound) {
        // With the native community also checked, an unknown TribesNext name may be a native player.
        r.state = mergesNative(q) ? Remote::Native : Remote::NotFound;
        return r;
    }
    try {
        r.profile = q.emulator.robot().userView(*q.session.credentials, std::to_string(g.value));
    } catch (const WonError&) {
        r.state = Remote::Unavailable;
        return r;
    }
    r.state = Remote::Ok;
    r.guid = g.value;
    return r;
}

struct TnClan {
    Remote state = Remote::Native;
    RobotClan clan;
};

TnClan tnClan(DbQuery& q, const std::string& referenceIn) {
    TnClan r;
    if (!isTribesNext(q)) return r;
    if (!q.session.credentials) { r.state = Remote::Unavailable; return r; }
    const std::string reference = trimmed(referenceIn);
    try {
        std::string clanId;
        if (allDigits(reference)) {
            clanId = reference;
        } else {
            const RobotSearchHit* hit = nullptr;
            std::vector<RobotSearchHit> matches = q.emulator.robot().clanSearch(*q.session.credentials, reference);
            for (const auto& m : matches)
                if (!hit && lowerAscii(m.name) == lowerAscii(reference)) hit = &m;
            if (!hit) { r.state = mergesNative(q) ? Remote::Native : Remote::NotFound; return r; }
            clanId = hit->id;
        }
        r.clan = q.emulator.robot().clanView(*q.session.credentials, clanId);
        r.state = Remote::Ok;
    } catch (const WonError&) {
        r.state = Remote::Unavailable;
    }
    return r;
}

// (23, *)
DbResult playerProfile(DbQuery& q) {
    std::string requested = firstField(q.arguments);
    if (requested.empty()) requested = q.session.username;
    CommunityStore& store = *q.emulator.community();
    TnProfile remote = tnProfile(q, requested);
    if (remote.state == Remote::Unavailable) return fail("TribesNext profile unavailable");
    if (remote.state == Remote::NotFound) return fail("Player not found");
    if (remote.state == Remote::Ok) {
        q.session.lastProfileUsername = requested;
        const RobotProfile& p = remote.profile;
        int64_t created = 0;
        std::string err;
        DbResult r = ok("");
        r.status = joinTabs({"0", "", p.get("name", requested), p.get("tag"), p.get("append", "0"), std::to_string(remote.guid),
                             pyInt(p.get("creation", "0"), created, err) ? formatDay(created) : std::string(), p.get("online", "0"),
                             p.get("website"), store.tribesnextPicture(remote.guid).value_or("")}, 0);
        r.result = p.get("info");
        return r;
    }
    bool found;
    if (isTribesNext(q)) {
        // TribesNext did not know the name and the native community is also checked: an existing native
        // profile only, never a new one.
        found = store.getProfile(requested).has_value();
    } else {
        found = store.localAccountExists(requested) || lowerAscii(requested) == lowerAscii(q.session.username) ||
                q.emulator.accountExists(requested);
    }
    if (!found) return fail("Player not found");
    Profile p = store.ensureProfile(requested, q.emulator.authUserId(requested));
    q.session.lastProfileUsername = p.username;
    DbResult r = ok("");
    r.status = joinTabs({"0", "", p.displayName, p.tag, std::to_string(p.appending), std::to_string(p.userId),
                         formatDay(p.registeredAt), "1", p.url, p.graphic}, 0);
    r.result = p.description;
    return r;
}

// (3, True)
DbResult playerSearch(DbQuery& q) {
    const std::string raw = trimmed(splitTabs(q.arguments)[0]);
    const std::string search = lowerAscii(raw);
    CommunityStore& store = *q.emulator.community();
    std::vector<RobotSearchHit> remote;
    Remote state = tnSearch(q, false, raw, remote);
    const bool merge = mergesNative(q);
    if (state == Remote::Unavailable && merge) state = Remote::Ok;  // still list the native players
    if (state == Remote::Unavailable) return fail("TribesNext search unavailable", "0");
    if (state == Remote::Native) {
        std::set<std::string> known;
        for (const SqlRow& p : store.searchPlayers("", 100)) known.insert(lowerAscii(p.at("username").asString()));
        std::set<std::string> names;
        for (const std::string& dir : q.emulator.config().tribesnextStoreDirs)
            for (const std::string& n : privateStoreUsernames(dir + "/private.store")) names.insert(n);
        for (const std::string& n : store.localAccountUsernames()) names.insert(n);
        for (const std::string& name : names) {
            const std::string l = lowerAscii(name);
            if (!known.count(l) && l.find(search) != std::string::npos) {
                store.ensureProfile(name, q.emulator.authUserId(name));
                known.insert(l);
            }
        }
        auto matches = store.searchPlayers(search, q.limit);
        DbResult r = ok("", std::to_string(matches.size()));
        for (size_t i = 0; i < matches.size(); ++i)
            r.rows.push_back(joinTabs({std::to_string(i), matches[i].at("display_name").asString(), "", "", matches[i].at("user_id").asString()}, 0));
        return r;
    }
    DbResult r = ok("");
    if ((int)remote.size() > q.limit) remote.resize((size_t)q.limit);
    for (size_t i = 0; i < remote.size(); ++i)
        r.rows.push_back(joinTabs({std::to_string(i), remote[i].name, remote[i].tag, remote[i].append.empty() ? "0" : remote[i].append,
                                   remote[i].guid}, 0));
    if (merge) {
        // Existing native profiles only; a search never creates records.
        std::set<std::string> seen;
        for (const auto& m : remote) seen.insert(lowerAscii(m.name));
        for (const SqlRow& p : store.searchPlayers(search, q.limit)) {
            const std::string name = p.at("display_name").asString();
            if ((int)r.rows.size() >= q.limit || seen.count(lowerAscii(name))) continue;
            seen.insert(lowerAscii(name));
            r.rows.push_back(joinTabs({std::to_string(r.rows.size()), name, "", "", p.at("user_id").asString()}, 0));
        }
    }
    r.result = std::to_string(r.rows.size());
    return r;
}

// (17, 31, 32, 33): one profile field of the caller.
DbResult profileField(DbQuery& q) {
    const char* field = q.ordinal == 17 ? "description" : q.ordinal == 31 ? "graphic" : q.ordinal == 32 ? "url" : "display_name";
    q.emulator.community()->updateProfile(q.session.username, q.emulator.authUserId(q.session.username, q.session.provider),
                                          {{field, q.arguments}});
    return ok("Updated");
}

// (13, True): the tribes a player belongs to.
DbResult memberships(DbQuery& q) {
    const std::string target = trimmed(q.arguments);
    TnProfile remote = tnProfile(q, target);
    std::optional<Profile> profile;
    if (remote.state == Remote::Native) profile = resolveProfileReference(q, target);
    if (remote.state == Remote::NotFound || (remote.state == Remote::Native && !profile)) return fail("Player not found", "0");
    if (remote.state == Remote::Unavailable) return fail("TribesNext profile unavailable", "0");
    if (remote.state == Remote::Ok) {
        auto list = remote.profile.memberships;
        if ((int)list.size() > q.limit) list.resize((size_t)q.limit);
        DbResult r = ok("", std::to_string(list.size()));
        for (const RobotMembership& m : list) {
            const int64_t rank = atoll(trimmed(m.rank).c_str());
            r.rows.push_back(joinTabs({m.name, m.tag, std::to_string(atoll(trimmed(m.id).c_str())), std::to_string(rank),
                                       rank >= 2 ? "1" : "0", m.title}, 0));
        }
        return r;
    }
    auto tribes = q.emulator.community()->listProfileTribes(profile->username, q.limit);
    DbResult r = ok("", std::to_string(tribes.size()));
    for (const SqlRow& t : tribes) {
        const int64_t rank = t.at("access").asInt();
        r.rows.push_back(joinTabs({t.at("name").asString(), t.at("tag").asString(), t.at("tribe_id").asString(), std::to_string(rank),
                                   rank >= 2 ? "1" : "0", t.at("title").asString()}, 0));
    }
    return r;
}

// (4, True)
DbResult tribeSearch(DbQuery& q) {
    const std::string search = trimmed(splitTabs(q.arguments)[0]);
    std::vector<RobotSearchHit> remote;
    Remote state = tnSearch(q, true, search, remote);
    const bool merge = mergesNative(q);
    if (state == Remote::Unavailable && merge) state = Remote::Ok;
    if (state == Remote::Unavailable) return fail("TribesNext search unavailable", "0");
    if (state == Remote::Native) {
        auto matches = q.emulator.community()->searchTribes(search, q.limit);
        DbResult r = ok("", std::to_string(matches.size()));
        for (size_t i = 0; i < matches.size(); ++i)
            r.rows.push_back(joinTabs({std::to_string(i), matches[i].at("name").asString(), matches[i].at("tag").asString(),
                                       matches[i].at("member_count").asString()}, 0));
        return r;
    }
    DbResult r = ok("");
    if ((int)remote.size() > q.limit) remote.resize((size_t)q.limit);
    for (size_t i = 0; i < remote.size(); ++i) r.rows.push_back(joinTabs({std::to_string(i), remote[i].name, "", ""}, 0));
    size_t count = remote.size();
    if (merge) {
        std::set<std::string> seen;
        for (const auto& m : remote) seen.insert(lowerAscii(m.name));
        for (const SqlRow& t : q.emulator.community()->searchTribes(search, q.limit)) {
            const std::string name = t.at("name").asString();
            if ((int)r.rows.size() >= q.limit || seen.count(lowerAscii(name))) continue;
            seen.insert(lowerAscii(name));
            r.rows.push_back(joinTabs({std::to_string(r.rows.size()), name, t.at("tag").asString(), t.at("member_count").asString()}, 0));
        }
        count = r.rows.size();
    }
    r.result = std::to_string(count);
    return r;
}

// (6, True)
DbResult tribeMembers(DbQuery& q) {
    const std::string name = firstField(q.arguments);
    TnClan remote = tnClan(q, name);
    if (remote.state == Remote::Unavailable) return fail("TribesNext clan unavailable", "0");
    DbResult r = ok("");
    size_t count = 0;
    if (remote.state == Remote::Ok) {
        auto members = remote.clan.members;
        if ((int)members.size() > q.limit) members.resize((size_t)q.limit);
        count = members.size();
        for (const auto& m : members)
            r.rows.push_back(joinTabs({m.name, m.tag, m.append.empty() ? "0" : m.append, m.guid, m.title, m.rank, "", "",
                                       atoll(trimmed(m.rank).c_str()) >= 2 ? "1" : "0", m.online}, 0));
    } else if (remote.state == Remote::Native) {
        auto members = q.emulator.community()->listTribeMembers(name, q.limit);
        auto online = q.emulator.onlineUserIds();
        count = members.size();
        for (const SqlRow& m : members) {
            const int64_t access = m.at("access").asInt();
            r.rows.push_back(joinTabs({m.at("display_name").asString(), "", "", m.at("user_id").asString(), m.at("title").asString(),
                                       std::to_string(access), m.at("joined_at").asString(), "", access >= 2 ? "1" : "0",
                                       online.count(m.at("user_id").asInt()) ? "1" : "0"}, 0));
        }
    }
    // A clan TribesNext does not know ends as an empty, successful answer (wonemu overwrites its own
    // "Tribe not found" the same way).
    r.result = std::to_string(count);
    return r;
}

// (10, True): the tribe's security-action rules are not kept locally, so an empty array.
DbResult tribeOptions(DbQuery& q) {
    if (!q.emulator.community()->getTribe(trimmed(q.arguments))) return fail("Tribe not found", "0");
    return ok("", "0");
}

// (11, True)
DbResult tribeInvitations(DbQuery& q) {
    const std::string name = trimmed(q.arguments);
    try {
        requireTribeAdmin(q, name);
        auto list = q.emulator.community()->listInvitations(name);
        if ((int)list.size() > q.limit) list.resize((size_t)q.limit);
        DbResult r = ok("", std::to_string(list.size()));
        for (const SqlRow& inv : list) {
            const bool requested = inv.at("status").asString() == "requested";
            auto orEmpty = [&](const char* k, const char* zero) {
                return inv.at(k).isNull() ? std::string(zero) : inv.at(k).asString();
            };
            std::vector<std::string> inviter = requested ? std::vector<std::string>{"", "0", "", "0"}
                                                         : std::vector<std::string>{orEmpty("inviter_name", ""), orEmpty("inviter_id", "0"),
                                                                                    orEmpty("inviter_tag", ""), orEmpty("inviter_appending", "0")};
            std::vector<std::string> f = {inv.at("invite_id").asString(), formatDate(inv.at("created_at").asInt())};
            f.insert(f.end(), inviter.begin(), inviter.end());
            f.push_back(inv.at("invited_name").asString());
            f.push_back(inv.at("invited_id").asString());
            f.push_back(inv.at("invited_tag").asString());
            f.push_back(inv.at("invited_appending").asString());
            f.push_back(requested ? "1" : "0");
            f.push_back("0");
            r.rows.push_back(joinTabs(f, 0));
        }
        return r;
    } catch (const WonError& e) {
        return fail(e.what(), "0");
    }
}

// (15, False)
DbResult tribeDescription(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    if (f.size() < 3) return fail("Invalid tribe description update");
    try {
        requireTribeAdmin(q, f[0]);
        q.emulator.community()->updateTribe(f[0], {{"description", joinTabs(f, 2)}});
        return ok("Updated");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (16, *): Python's bool(text) makes any non-empty text, even "0", true.
DbResult createTribe(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    if (f.size() < 6) return fail("Invalid tribe creation request");
    try {
        q.emulator.community()->createTribe(f[0], f[1], !f[2].empty(), !f[3].empty(), joinTabs(f, 5), q.session.username,
                                            q.emulator.authUserId(q.session.username, q.session.provider));
        return ok("Created");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (22, *)
DbResult tribeProfile(DbQuery& q) {
    const std::string name = firstField(q.arguments);
    TnClan remote = tnClan(q, name);
    if (remote.state == Remote::Unavailable) return fail("TribesNext clan unavailable");
    if (remote.state == Remote::NotFound) return fail("Tribe not found");
    if (remote.state == Remote::Ok) {
        const RobotClan& c = remote.clan;
        DbResult r = ok("");
        r.status = joinTabs({"0", "", c.get("id"), c.get("name"), c.get("tag"), c.get("append", "0"), c.get("recruiting", "0"),
                             c.get("picture")}, 0);
        r.result = c.get("info");
        return r;
    }
    auto tribe = q.emulator.community()->getTribe(name);
    if (!tribe) return fail("Tribe not found");
    DbResult r = ok("");
    r.status = joinTabs({"0", "", tribe->at("tribe_id").asString(), tribe->at("name").asString(), tribe->at("tag").asString(),
                         tribe->at("appending").asString(), tribe->at("recruiting").asString(), tribe->at("graphic").asString()}, 0);
    r.result = tribe->at("description").asString();
    return r;
}

// ---- the queries a TribesNext session answers from the robot API ----

struct RobotCtx {
    DbQuery& q;
    const AccountCredentials& cred;
    RobotClient& robot;
    int64_t ownGuid;
};

std::string mailDate(const std::string& time) {
    int64_t t = 0;
    std::string err;
    return pyInt(time, t, err) ? formatDate(t) : std::string();
}

// tribesnext_invite_body: an invitation's JSON body as text with the stock accept/reject links; "" if it is not one.
std::string inviteBody(const RobotMessage& m, const std::string& subject, const std::string& recipient) {
    int64_t clanId = 0, expires = 0;
    try {
        Json invite = Json::parse(m.body);
        const Json* c = invite.isObject() ? invite.find("clanid") : nullptr;
        const Json* e = invite.isObject() ? invite.find("expire") : nullptr;
        if (!c || !e) return "";
        auto number = [](const Json& j, int64_t& out) {
            std::string err;
            if (j.isString()) return pyInt(j.asString(), out, err);
            out = j.asInt();
            return true;
        };
        if (!number(*c, clanId) || !number(*e, expires)) return "";
    } catch (const WonError&) {
        return "";
    }
    const RobotPlayer& s = m.sender;
    const std::string sender = s.append == "1" ? s.name + s.tag : s.tag + s.name;
    std::string clan = subject;
    if (clan.rfind("Invitation to:", 0) == 0) clan = clan.substr(14);
    clan = trimmed(clan);
    if (clan.empty()) clan = "a tribe";
    const std::string until = formatDate(expires);
    std::string text = sender + " has invited you to join " + clan + ".\n\n";
    if (expires <= (int64_t)time(nullptr)) return text + "This invitation expired on " + until + ".";
    return text + "This invitation is valid until " + until + ".\n\n<a:acceptinvite\t" + std::to_string(clanId) + "\t" + recipient +
           ">Accept invitation</a>     <a:rejectinvite\t" + std::to_string(clanId) + "\t" + recipient + ">Reject invitation</a>";
}

std::string tnMailRow(const RobotMessageHeader& header, const RobotMessage& m, const std::vector<std::string>& recipient) {
    const std::string created = mailDate(!m.time.empty() ? m.time : header.time);
    const std::string& recipientGuid = recipient[3];
    bool inCc = false, inTo = false;
    for (const auto& p : m.cc) inCc = inCc || p.guid == recipientGuid;
    for (const auto& p : m.to) inTo = inTo || p.guid == recipientGuid;
    const bool isCc = inCc && !inTo;
    // The client splits rows on tabs and messages into newline records.
    std::string subject, word;
    for (size_t i = 0; i <= m.subject.size(); ++i) {
        if (i < m.subject.size() && !isspace((unsigned char)m.subject[i])) { word += m.subject[i]; continue; }
        if (!word.empty()) { subject += (subject.empty() ? "" : " ") + word; word.clear(); }
    }
    std::string body = m.body;
    if ((!m.type.empty() ? m.type : header.type) == "invite") {
        std::string rendered = inviteBody(m, subject, recipient[0]);
        if (!rendered.empty()) body = rendered;
    }
    auto names = [](const std::vector<RobotPlayer>& v) {
        std::string out;
        for (size_t i = 0; i < v.size(); ++i) out += (i ? "," : "") + v[i].name;
        return out;
    };
    std::vector<std::string> f = {std::to_string(header.id), m.sender.name, m.sender.tag, m.sender.append, m.sender.guid};
    f.insert(f.end(), recipient.begin(), recipient.end());
    f.push_back(created);
    f.push_back(isCc ? "1" : "0");
    f.push_back(m.deleted ? "1" : "0");
    f.push_back(header.read ? "1" : "0");
    f.push_back(names(m.to));
    f.push_back(names(m.cc));
    f.push_back(subject);
    f.push_back(std::to_string(std::max<size_t>(1, splitlinesCount(body))));
    f.push_back(body);
    return joinTabs(f, 0);
}

// The robot handlers throw WonError when TribesNext cannot answer; runDbQuery turns that into "service unavailable".
DbResult tnBuddyList(RobotCtx& c) {
    const std::string target = trimmed(c.q.arguments);
    std::vector<RobotPlayer> buddies;
    // The robot only exposes the authenticated account's own list.
    if (target.empty() || lowerAscii(target) == lowerAscii(c.q.session.username)) {
        buddies = c.robot.buddyList(c.cred);
        if ((int)buddies.size() > c.q.limit) buddies.resize((size_t)c.q.limit);
    }
    DbResult r;
    for (const auto& b : buddies) r.rows.push_back(joinTabs({b.name, b.tag, b.append, b.guid, ""}, 0));
    r.status = "0\t";
    r.result = std::to_string(r.rows.size());
    return r;
}

DbResult tnClearBuddies(RobotCtx& c) {
    for (const auto& b : c.robot.buddyList(c.cred)) c.robot.removeBuddy(c.cred, b.guid);
    return ok("Buddy list cleared");
}

DbResult tnTribeOptions(RobotCtx&) { return ok("", "0"); }

DbResult tnAnswerInvite(RobotCtx& c) {
    auto f = splitTabs(c.q.arguments);
    const std::string action = lowerAscii(trimmed(f[0])), tribe = f.size() > 1 ? trimmed(f[1]) : "";
    if (action != "accept" && action != "reject") return fail("TribesNext invitations cannot be retracted here");
    // Invite mail links carry the clan ID; other links carry the name.
    std::string clanId;
    bool haveId = false;
    if (allDigits(tribe)) {
        clanId = std::to_string(atoll(tribe.c_str()));
        haveId = true;
    } else {
        for (const auto& clan : c.robot.clanSearch(c.cred, tribe))
            if (!haveId && lowerAscii(clan.name) == lowerAscii(tribe)) { clanId = std::to_string(atoll(clan.id.c_str())); haveId = true; }
    }
    if (!haveId) return fail("Tribe not found");
    try {
        c.robot.answerInvite(c.cred, clanId, action == "accept");
        return ok("Invitation updated");
    } catch (const RobotError& e) {
        return fail(e.what());
    }
}

DbResult tnChangeBuddy(RobotCtx& c) {
    const std::string name = trimmed(c.q.arguments);
    Guid g;
    if (c.q.ordinal == 11) {
        for (const auto& b : c.robot.buddyList(c.cred))
            if (g.state != Remote::Ok && lowerAscii(b.name) == lowerAscii(name)) { g.state = Remote::Ok; g.value = atoll(b.guid.c_str()); }
    } else {
        g = tnGuid(c.q, name);
    }
    if (g.state == Remote::Unavailable) throw RobotError("TribesNext player lookup failed");
    if (g.state == Remote::NotFound) return fail(c.q.ordinal == 10 ? "Player not found" : "Buddy not found");
    if (c.q.ordinal == 10) {
        c.robot.addBuddy(c.cred, std::to_string(g.value));
        return ok("Buddy added", "\t\t" + name);  // the Browser reads the added name from result field 2
    }
    c.robot.removeBuddy(c.cred, std::to_string(g.value));
    return ok("Buddy removed");
}

DbResult tnMailbox(RobotCtx& c) {
    constexpr int kPage = 25;  // each new message costs one robot read, so a poll fetches at most this many
    std::vector<RobotMessageHeader> headers;
    if (c.q.ordinal == 1) {
        const std::string after = trimmed(c.q.arguments);
        const int64_t afterId = allDigits(after) ? atoll(after.c_str()) : 0;
        for (const auto& h : c.robot.mailbox(c.cred, "inbox", 0, kPage, afterId + 1))
            if (h.id > afterId) headers.push_back(h);
    } else {
        headers = c.robot.mailbox(c.cred, "deleted", 0, kPage);
    }
    const std::vector<std::string> recipient = {c.q.session.username, "", "0", std::to_string(c.ownGuid)};
    // The client advances its last-seen ID row by row, so send oldest first.
    std::stable_sort(headers.begin(), headers.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    if ((int)headers.size() > c.q.limit) headers.resize((size_t)c.q.limit);
    DbResult r;
    for (const auto& h : headers) r.rows.push_back(tnMailRow(h, c.robot.readMessage(c.cred, h.id), recipient));
    r.status = c.q.ordinal == 14 && r.rows.empty() ? "0\t\tYou have no deleted messages." : "0\t";
    r.result = std::to_string(r.rows.size());
    return r;
}

DbResult tnSendMail(RobotCtx& c) {
    auto f = splitTabs(c.q.arguments);
    if (f.size() < 4) return fail("Invalid mail request");
    std::vector<std::string> to, cc;
    std::string missing;
    for (int field = 0; field < 2; ++field) {
        for (const std::string& name : csvNames(f[(size_t)field])) {
            Guid g = tnGuid(c.q, name);
            if (g.state == Remote::Unavailable) throw RobotError("TribesNext player lookup failed");
            if (g.state == Remote::NotFound) {
                if (missing.empty()) missing = name;
            } else {
                (field == 0 ? to : cc).push_back(std::to_string(g.value));
            }
        }
    }
    if (!missing.empty()) return fail("Player not found: " + missing);
    if (to.empty()) return fail("A To recipient is required");
    try {
        c.robot.sendMail(c.cred, f[2], joinTabs(f, 3), to, cc);
        return ok("Mail sent", std::to_string(to.size() + cc.size()));
    } catch (const RobotError& e) {
        return fail(e.what());
    }
}

DbResult tnUpdateMail(RobotCtx& c) {
    const std::string id = trimmed(c.q.arguments);
    if (!allDigits(id)) return fail("Mail message not found");
    if (c.q.ordinal == 6) c.robot.deleteMessage(c.cred, atoll(id.c_str()));
    else if (c.q.ordinal == 7) c.robot.readMessage(c.cred, atoll(id.c_str()));
    // 35 (remove from Deleted) has no robot method; TribesNext purges deleted messages itself.
    return ok("Updated");
}

DbResult tnBlockList(RobotCtx& c) {
    auto blocked = c.robot.playerList(c.cred, "ignore");
    if ((int)blocked.size() > c.q.limit) blocked.resize((size_t)c.q.limit);
    DbResult r;
    for (const auto& p : blocked) r.rows.push_back(joinTabs({p.name, p.tag, p.append, p.guid, "0"}, 0));
    r.status = "0\t";
    r.result = std::to_string(r.rows.size());
    return r;
}

DbResult tnChangeBlock(RobotCtx& c) {
    const std::string name = trimmed(c.q.arguments);
    Guid g;
    if (c.q.ordinal == 8) {
        for (const auto& p : c.robot.playerList(c.cred, "ignore"))
            if (g.state != Remote::Ok && lowerAscii(p.name) == lowerAscii(name)) { g.state = Remote::Ok; g.value = atoll(p.guid.c_str()); }
    } else {
        g = tnGuid(c.q, name);
    }
    if (g.state == Remote::Unavailable) throw RobotError("TribesNext player lookup failed");
    if (g.state == Remote::NotFound) return fail(c.q.ordinal == 8 ? "Blocked sender not found" : "Player not found");
    if (c.q.ordinal == 9) {
        c.robot.addListPlayer(c.cred, "ignore", std::to_string(g.value));
        return ok("Sender blocked");
    }
    c.robot.removeListPlayer(c.cred, "ignore", std::to_string(g.value));
    return ok("Block removed");
}

DbResult tnHistory(RobotCtx& c) {
    const std::string target = trimmed(c.q.arguments);
    Guid g;
    if (target.empty() || lowerAscii(target) == lowerAscii(c.q.session.username)) { g.state = Remote::Ok; g.value = c.ownGuid; }
    else g = tnGuid(c.q, target);
    if (g.state == Remote::Unavailable) throw RobotError("TribesNext player lookup failed");
    if (g.state == Remote::NotFound) return fail("Player not found", "0");
    // The robot lists oldest first; the Browser shows newest first.
    auto events = c.robot.userHistory(c.cred, std::to_string(g.value));
    std::reverse(events.begin(), events.end());
    if ((int)events.size() > c.q.limit) events.resize((size_t)c.q.limit);
    DbResult r;
    for (const auto& e : events) r.rows.push_back(trimmed(mailDate(e.time) + " " + expandHistoryEvent(e)));
    r.status = "0\t";
    r.result = std::to_string(r.rows.size());
    return r;
}

DbResult tnSetPicture(RobotCtx& c) {
    const std::string graphic = trimmed(c.q.arguments);
    if (graphic.size() > 255 || graphic.find_first_of("\t\r\n") != std::string::npos) return fail("Invalid picture");
    c.q.emulator.community()->setTribesnextPicture(c.ownGuid, graphic);
    return ok("Updated");
}

using RobotHandler = DbResult (*)(RobotCtx&);

const std::map<std::pair<int, bool>, RobotHandler>& robotHandlers() {
    static const std::map<std::pair<int, bool>, RobotHandler> table = {
        {{1, true}, tnMailbox},       {{2, true}, tnBlockList},      {{5, false}, tnSendMail},     {{5, true}, tnBuddyList},
        {{6, false}, tnUpdateMail},   {{7, false}, tnUpdateMail},    {{8, false}, tnChangeBlock},  {{9, false}, tnChangeBlock},
        {{10, false}, tnChangeBuddy}, {{10, true}, tnTribeOptions},  {{11, false}, tnChangeBuddy}, {{12, true}, tnHistory},
        {{14, true}, tnMailbox},      {{26, false}, tnClearBuddies}, {{28, false}, tnAnswerInvite}, {{31, false}, tnSetPicture},
        {{35, false}, tnUpdateMail},
    };
    return table;
}

// (18, *)
DbResult deleteTribe(DbQuery& q) {
    const std::string name = firstField(q.arguments);
    try {
        requireTribeAdmin(q, name, 4);
        if (!q.emulator.community()->deleteTribe(name)) throw WonError("Tribe not found");
        return ok("Tribe deleted");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (19, *)
DbResult removeTribeMember(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    const std::string tribe = f.size() > 1 ? trimmed(f[1]) : "", member = f.empty() ? "" : trimmed(f[0]);
    try {
        SqlRow actor = requireTribeAdmin(q, tribe);
        auto target = q.emulator.community()->membership(tribe, member);
        if (!target) throw WonError("Tribe member not found");
        if ((*target)["user_id"].asInt() == actor["user_id"].asInt() || (*target)["access"].asInt() >= actor["access"].asInt())
            throw WonError("Cannot remove an equal- or higher-ranked tribe member");
        if (!q.emulator.community()->removeMembership(tribe, member)) throw WonError("Tribe member not found");
        return ok("Member removed");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (20, *)
DbResult tribeSetting(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    const std::string action = lowerAscii(f.empty() ? "" : trimmed(f[0])), tribe = f.size() > 1 ? trimmed(f[1]) : "",
                      value = f.size() > 2 ? trimmed(f[2]) : "0";
    try {
        if (action != "recruiting" && action != "appending") throw WonError("Unknown tribe setting");
        requireTribeAdmin(q, tribe);
        q.emulator.community()->updateTribe(tribe, {{action, (int64_t)(value != "0" ? 1 : 0)}});
        return ok("Updated");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (21, *)
DbResult updateTribeMember(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    const std::string tribe = f.empty() ? "" : trimmed(f[0]), member = f.size() > 1 ? trimmed(f[1]) : "", title = fieldAt(f, 2);
    try {
        int64_t access = 0;
        std::string err;
        if (f.size() > 3 && !pyInt(f[3], access, err)) throw WonError(err);
        SqlRow actor = requireTribeAdmin(q, tribe, 3);
        auto target = q.emulator.community()->membership(tribe, member);
        if (!target) throw WonError("Tribe membership not found");
        if (access < 0 || access > 4) throw WonError("Tribe rank must be between 0 and 4");
        const bool self = (*target)["user_id"].asInt() == actor["user_id"].asInt();
        const int64_t actorAccess = actor["access"].asInt(), targetAccess = (*target)["access"].asInt();
        if ((!self && targetAccess >= actorAccess) || access > actorAccess || (!self && access >= actorAccess))
            throw WonError("Cannot modify an equal- or higher-ranked tribe member");
        const int newAccess = (int)access;
        q.emulator.community()->updateMembership(tribe, member, &title, &newAccess);
        return ok("Member profile updated");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (24, *)
DbResult leaveTribe(DbQuery& q) {
    if (q.emulator.community()->removeMembership(firstField(q.arguments), q.session.username)) return ok("Membership removed");
    return fail("Tribe membership not found");
}

// (25, *)
DbResult primaryTribe(DbQuery& q) {
    std::string tribe = firstField(q.arguments);
    if (lowerAscii(tribe) == "none") tribe = "";
    else if (!q.emulator.community()->membership(tribe, q.session.username)) return fail("Tribe membership not found");
    q.emulator.community()->updateProfile(q.session.username, q.emulator.authUserId(q.session.username, q.session.provider),
                                          {{"primary_tribe", tribe}});
    return ok("Primary tribe updated", tribe);
}

// (27, *)
DbResult invite(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    const std::string tribe = f.empty() ? "" : trimmed(f[0]), invited = f.size() > 1 ? trimmed(f[1]) : "";
    try {
        requireTribeAdmin(q, tribe);
        if (lowerAscii(invited) != lowerAscii(q.session.username) && !q.emulator.accountExists(invited)) throw WonError("Player not found");
        q.emulator.community()->invite(tribe, invited, q.emulator.authUserId(invited), &q.session.username,
                                       q.emulator.authUserId(q.session.username, q.session.provider));
        return ok("Invitation sent");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (28, *)
DbResult answerInvite(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    const std::string action = lowerAscii(f.empty() ? "" : trimmed(f[0])), tribe = f.size() > 1 ? trimmed(f[1]) : "",
                      target = f.size() > 2 ? trimmed(f[2]) : q.session.username;
    try {
        std::vector<std::string> expected;
        if (action == "cancel") {
            requireTribeAdmin(q, tribe);
            expected = {"pending", "requested"};
        } else if (lowerAscii(target) != lowerAscii(q.session.username)) {
            requireTribeAdmin(q, tribe);
            expected = {"requested"};
        } else {
            expected = {"pending"};
        }
        DbResult r = ok("Invitation updated");
        r.result = q.emulator.community()->respondToInvite(action, tribe, target, q.emulator.authUserId(target), expected);
        return r;
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (34, False)
DbResult requestInvitation(DbQuery& q) {
    try {
        q.emulator.community()->requestInvitation(trimmed(q.arguments), q.session.username,
                                                  q.emulator.authUserId(q.session.username, q.session.provider));
        return ok("Invitation request sent");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (29, *) tribe graphic and (30, *) tribe tag by id
DbResult tribeGraphicOrTag(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    try {
        std::string tribeName, graphic;
        if (q.ordinal == 29) {
            tribeName = trimmed(f[0]);
            graphic = joinTabs(f, 1);
        } else {
            int64_t id = 0;
            std::string err;
            if (!pyInt(f[0], id, err)) throw WonError(err);
            auto tribe = q.emulator.community()->tribeById(id);
            if (!tribe) throw WonError("Tribe not found");
            tribeName = tribe->at("name").asString();
        }
        requireTribeAdmin(q, tribeName, 3);
        if (q.ordinal == 29) q.emulator.community()->updateTribe(tribeName, {{"graphic", graphic}});
        else q.emulator.community()->updateTribe(tribeName, {{"tag", joinTabs(f, 1)}});
        return ok("Updated");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// ---- forums ----

SqlRow requireForumAccess(DbQuery& q, int64_t forumId) {
    SqlRow forum = q.emulator.community()->ensureForum(forumId);
    if (forum["tribe_id"].asInt()) {
        auto tribe = q.emulator.community()->tribeById(forum["tribe_id"].asInt());
        if (!tribe || !q.emulator.community()->membership((*tribe)["name"].asString(), q.session.username))
            throw WonError("Tribe membership required for this forum");
    }
    return forum;
}

SqlRow requireForumModerator(DbQuery& q, int64_t forumId) {
    SqlRow forum = requireForumAccess(q, forumId);
    if (!forum["tribe_id"].asInt()) throw WonError("Forum moderator access required");
    auto tribe = q.emulator.community()->tribeById(forum["tribe_id"].asInt());
    auto m = tribe ? q.emulator.community()->membership((*tribe)["name"].asString(), q.session.username) : std::nullopt;
    if (!m || (*m)["access"].asInt() < 3) throw WonError("Tribe moderator access required");
    return forum;
}

int64_t needInt(const std::string& s) {
    int64_t v = 0;
    std::string err;
    if (!pyInt(s, v, err)) throw WonError(err);
    return v;
}

// (7, True)
DbResult forums(DbQuery& q) {
    auto list = q.emulator.community()->forumList(&q.session.username);
    if ((int)list.size() > q.limit) list.resize((size_t)q.limit);
    DbResult r = ok("", std::to_string(list.size()));
    for (const SqlRow& f : list)
        r.rows.push_back(joinTabs({f.at("forum_id").asString(), f.at("name").asString(), f.at("flags").asString(), f.at("tribe_id").asString()}, 0));
    return r;
}

// (8, True)
DbResult forumTopics(DbQuery& q) {
    try {
        const int64_t forumId = needInt(q.arguments);
        int64_t page = q.fields.size() > 2 ? needInt(q.fields[2]) : 0;
        page = (page >= 0 && page <= 5) ? page : 0;
        requireForumAccess(q, forumId);
        auto topics = q.emulator.community()->listForumTopics(forumId, (int)(page * 60), 60);
        auto all = q.emulator.community()->listForumTopics(forumId, 0, 100);
        DbResult r = ok("", std::to_string(all.size()));
        for (const SqlRow& t : topics)
            r.rows.push_back(joinTabs({"", t.at("topic_id").asString(), t.at("subject").asString(), t.at("post_count").asString(), "", "",
                                       formatDate(t.at("created_at").asInt()), "", t.at("author_name").asString(), "", "", "", "0",
                                       t.at("locked").asString(), t.at("update_id").asString()}, 0));
        return r;
    } catch (const WonError& e) {
        return fail(e.what(), "0");
    }
}

// (9, True)
DbResult forumPosts(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    try {
        const int64_t topicId = needInt(f[0]);
        const int64_t after = f.size() > 1 ? needInt(f[1]) : 0;
        auto forum = q.emulator.community()->forumForTopic(topicId);
        if (!forum) throw WonError("Forum topic not found");
        requireForumAccess(q, (*forum)["forum_id"].asInt());
        auto posts = q.emulator.community()->listForumPosts(topicId, after, q.limit);
        DbResult r = ok("", std::to_string(posts.size()));
        for (const SqlRow& p : posts)
            r.rows.push_back(joinTabs({lowerAscii(p.at("author_name").asString()) == lowerAscii(q.session.username) ? "1" : "0", "",
                                       p.at("post_id").asString(), p.at("parent_id").asString(), p.at("update_id").asString(),
                                       p.at("author_name").asString(), p.at("author_id").asString(), p.at("author_tag").asString(),
                                       p.at("author_appending").asString(), "", formatDate(p.at("created_at").asInt()), "",
                                       p.at("is_deleted").asString(), p.at("subject").asString(), p.at("body").asString()}, 0));
        return r;
    } catch (const WonError& e) {
        return fail(e.what(), "0");
    }
}

// (66, False) lock and (67, False) unlock
DbResult lockTopic(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    try {
        const int64_t topicId = needInt(f[0]);
        auto forum = q.emulator.community()->forumForTopic(topicId);
        if (!forum) throw WonError("Forum topic not found");
        requireForumModerator(q, (*forum)["forum_id"].asInt());
        q.emulator.community()->setForumTopicLocked(topicId, q.ordinal == 66, q.ordinal == 66 ? joinTabs(f, 1) : "");
        return ok(q.ordinal == 66 ? "Topic locked" : "Topic unlocked");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (68, False)
DbResult moveTopic(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    try {
        const int64_t topicId = needInt(f[0]);
        if (f.size() < 2) throw WonError("list index out of range");
        const int64_t target = needInt(f[1]);
        auto source = q.emulator.community()->forumForTopic(topicId);
        if (!source) throw WonError("Forum topic not found");
        requireForumModerator(q, (*source)["forum_id"].asInt());
        if (target < 0) requireForumModerator(q, target);
        q.emulator.community()->moveForumTopic(topicId, target);
        return ok("Topic moved");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (62, False)
DbResult removeTopic(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    try {
        if (f.size() < 2 || trimmed(f[0]) != "0") throw WonError("Unsupported topic moderation action");
        const int64_t topicId = needInt(f[1]);
        auto forum = q.emulator.community()->forumForTopic(topicId);
        if (!forum) throw WonError("Forum topic not found");
        requireForumModerator(q, (*forum)["forum_id"].asInt());
        if (!q.emulator.community()->deleteForumTopic(topicId)) throw WonError("Forum topic not found");
        return ok("Topic removed");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (12, False)
DbResult createForumPost(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    if (f.size() < 5) return fail("Invalid forum post request");
    try {
        const int64_t forumId = needInt(f[0]);
        requireForumAccess(q, forumId);
        auto created = q.emulator.community()->createForumPost(forumId, needInt(f[1].empty() ? "0" : f[1]), needInt(f[2].empty() ? "0" : f[2]),
                                                               q.session.username, q.emulator.authUserId(q.session.username, q.session.provider),
                                                               f[3], joinTabs(f, 4));
        return ok("Post created", std::to_string(created.postId));
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (13, False)
DbResult editForumPost(DbQuery& q) {
    auto f = splitTabs(q.arguments);
    try {
        const int64_t postId = needInt(f[0]);
        auto forum = q.emulator.community()->forumForPost(postId);
        if (!forum) throw WonError("Forum post not found");
        requireForumAccess(q, (*forum)["forum_id"].asInt());
        if (f.size() < 3 || !q.emulator.community()->editForumPost(postId, q.session.username, f[1], joinTabs(f, 2)))
            throw WonError("Forum post not found or not owned by this account");
        return ok("Post updated");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

// (14, False)
DbResult deleteForumPost(DbQuery& q) {
    try {
        const int64_t postId = needInt(q.arguments);
        auto forum = q.emulator.community()->forumForPost(postId);
        if (!forum) throw WonError("Forum post not found");
        requireForumAccess(q, (*forum)["forum_id"].asInt());
        if (!q.emulator.community()->deleteForumPost(postId, q.session.username))
            throw WonError("Forum post not found or not owned by this account");
        return ok("Post removed");
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

const std::map<std::pair<int, bool>, DbHandler>& handlers() {
    static const std::map<std::pair<int, bool>, DbHandler> table = {
        {{0, false}, welcome},    {{0, true}, news},        {{1, false}, postNews}, {{2, false}, editNews},
        {{3, false}, deleteNews}, {{4, false}, updateMotd}, {{100, true}, news},    {{69, false}, onlineStatus},
        {{69, true}, onlineStatus},
        {{1, true}, inbox},       {{14, true}, deletedMail}, {{6, false}, updateMail}, {{7, false}, updateMail},
        {{5, false}, sendMail},   {{2, true}, blockList},    {{8, false}, changeBlock}, {{9, false}, changeBlock},
        {{5, true}, buddyList},   {{10, false}, changeBuddy}, {{11, false}, changeBuddy}, {{26, false}, clearBuddies},
        {{12, true}, history},    {{15, true}, links},
        {{3, true}, playerSearch}, {{4, true}, tribeSearch}, {{6, true}, tribeMembers}, {{10, true}, tribeOptions},
        {{11, true}, tribeInvitations}, {{13, true}, memberships}, {{15, false}, tribeDescription},
        {{16, false}, createTribe}, {{16, true}, createTribe}, {{17, false}, profileField}, {{17, true}, profileField},
        {{18, false}, deleteTribe}, {{18, true}, deleteTribe}, {{19, false}, removeTribeMember}, {{19, true}, removeTribeMember},
        {{20, false}, tribeSetting}, {{20, true}, tribeSetting}, {{21, false}, updateTribeMember}, {{21, true}, updateTribeMember},
        {{22, false}, tribeProfile}, {{22, true}, tribeProfile}, {{23, false}, playerProfile}, {{23, true}, playerProfile},
        {{24, false}, leaveTribe}, {{24, true}, leaveTribe}, {{25, false}, primaryTribe}, {{25, true}, primaryTribe},
        {{27, false}, invite}, {{27, true}, invite}, {{28, false}, answerInvite}, {{28, true}, answerInvite},
        {{29, false}, tribeGraphicOrTag}, {{29, true}, tribeGraphicOrTag}, {{30, false}, tribeGraphicOrTag}, {{30, true}, tribeGraphicOrTag},
        {{31, false}, profileField}, {{31, true}, profileField}, {{32, false}, profileField}, {{32, true}, profileField},
        {{33, false}, profileField}, {{33, true}, profileField}, {{34, false}, requestInvitation},
        {{7, true}, forums}, {{8, true}, forumTopics}, {{9, true}, forumPosts}, {{12, false}, createForumPost},
        {{13, false}, editForumPost}, {{14, false}, deleteForumPost}, {{62, false}, removeTopic}, {{66, false}, lockTopic},
        {{67, false}, lockTopic}, {{68, false}, moveTopic},
    };
    return table;
}

}  // namespace

std::vector<std::pair<int, bool>> supportedQueries() {
    std::vector<std::pair<int, bool>> out;
    for (const auto& kv : handlers()) out.push_back(kv.first);
    return out;
}

bool queryAllowedFor(const std::string& community, int ordinal, bool arrayQuery) {
    if (community != "tribesnext") return true;
    const std::pair<int, bool> key = {ordinal, arrayQuery};
    if (robotHandlers().count(key)) return true;
    static const std::set<std::pair<int, bool>> native = {{3, true}, {4, true}, {6, true}, {13, true}, {22, false}, {23, false}, {69, false}};
    return native.count(key) != 0;
}

DbResult runDbQuery(DbQuery& q) {
    // A TribesNext session's mail, buddies, blocks, history and similar come from the robot API.
    if (q.session.community == "tribesnext") {
        auto robot = robotHandlers().find({q.ordinal, q.arrayQuery});
        if (robot != robotHandlers().end()) {
            try {
                if (!q.session.credentials) throw RobotError("TribesNext session credentials unavailable");
                RobotCtx ctx{q, *q.session.credentials, q.emulator.robot(), (int64_t)q.session.credentials->certificate.guid};
                return robot->second(ctx);
            } catch (const WonError& e) {
                DbResult r = fail("TribesNext service unavailable", "0");
                r.error = e.what();
                return r;
            }
        }
    }
    auto it = handlers().find({q.ordinal, q.arrayQuery});
    if (it == handlers().end()) {
        DbResult r = fail("Unsupported DBProxy query " + std::to_string(q.ordinal));
        r.supported = false;
        return r;
    }
    try {
        return it->second(q);
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

}  // namespace won
