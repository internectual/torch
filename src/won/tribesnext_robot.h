#pragma once
// TribesNext robot API client (port of t2launch tribesnext.py RobotClient and its
// parsers): the HTTP interface behind TribesNext's community pages. A session is a
// short-lived UUID obtained by answering an RSA challenge with the account key; it is
// kept in memory only. Responses are tab-separated lines.
#include "won/bytes.h"
#include "won/tribesnext.h"

#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace won {

constexpr const char* kRobotBaseUrl = "https://tribesnext.thyth.com/tn/robot/";
constexpr size_t kRobotMaxBytes = 2000000;
constexpr int kRobotSessionRefreshSeconds = 10 * 60;

// A robot endpoint returned an unusable response (tribesnext.RobotAPIError).
struct RobotError : WonError {
    using WonError::WonError;
};

struct RobotPlayer {  // name, tag, append, guid (padded)
    std::string name, tag, append, guid;
};

struct RobotMembership {
    std::string id, name, rank, title, tag, append;
};

struct RobotProfile {
    std::map<std::string, std::string> fields;  // name tag append creation website info online
    std::vector<RobotMembership> memberships;
    bool has(const std::string& k) const { return fields.count(k) != 0; }
    std::string get(const std::string& k, const std::string& fallback = "") const {
        auto it = fields.find(k);
        return it == fields.end() ? fallback : it->second;
    }
};

struct RobotSearchHit {  // user: name tag append guid; clan: id name
    std::string index, name, tag, append, guid, id;
};

struct RobotHistoryEvent {
    std::string type, time, payload, templ;
    RobotPlayer player, clan;
};

struct RobotMessageHeader {
    int64_t id = 0;
    std::string box, type, time, subject;
    bool read = false, hasTime = false;
    RobotPlayer sender;
};

struct RobotMessage {
    int64_t id = 0;
    bool deleted = false, hasId = false;
    std::string type, time, subject, body;
    RobotPlayer sender;
    std::vector<RobotPlayer> to, cc;
};

struct RobotClanMember {
    std::string name, tag, append, guid, rank, title, online;
};

struct RobotClan {
    std::map<std::string, std::string> fields;  // name tag append recruiting website creation picture active info
    std::vector<RobotClanMember> members;
    std::string get(const std::string& k, const std::string& fallback = "") const {
        auto it = fields.find(k);
        return it == fields.end() ? fallback : it->second;
    }
};

// ---- parsers (each throws RobotError on a malformed or ERR response) ----
std::vector<std::string> splitLines(const std::string& text);  // Python str.splitlines()
std::string robotUnescape(const std::string& value);
RobotProfile parseRobotProfile(const std::vector<std::string>& lines);
std::vector<RobotSearchHit> parseRobotSearch(const std::vector<std::string>& lines, bool userSearch);
std::vector<RobotHistoryEvent> parseRobotHistory(const std::vector<std::string>& lines);  // oldest first
std::string expandHistoryEvent(const RobotHistoryEvent& event);
std::vector<RobotPlayer> parseRobotList(const std::vector<std::string>& lines, const std::string& listName);
std::vector<RobotMessageHeader> parseRobotMailbox(const std::vector<std::string>& lines);
RobotMessage parseRobotMessage(const std::vector<std::string>& lines);
int64_t parseRobotMailSend(const std::vector<std::string>& lines);
RobotClan parseRobotClan(const std::vector<std::string>& lines);

// ---- transport ----
struct RobotTransport {
    virtual ~RobotTransport() = default;
    // The response body; throws RobotError for a non-200 status or an unreachable service.
    virtual std::string get(const std::string& url) = 0;
    virtual std::string post(const std::string& url, const std::string& body, const std::string& contentType) = 0;
};
std::shared_ptr<RobotTransport> curlRobotTransport(int timeoutSeconds = 5);

class RobotClient {
public:
    explicit RobotClient(std::string baseUrl = kRobotBaseUrl, std::shared_ptr<RobotTransport> transport = nullptr);

    // Tests: pretend a login already produced this session UUID for the account.
    void seedSession(uint64_t guid, const std::string& uuid);

    RobotProfile userView(const AccountCredentials& c, const std::string& guid);
    std::vector<RobotHistoryEvent> userHistory(const AccountCredentials& c, const std::string& guid);
    std::vector<RobotPlayer> playerList(const AccountCredentials& c, const std::string& listName);
    void addListPlayer(const AccountCredentials& c, const std::string& listName, const std::string& guid);
    void removeListPlayer(const AccountCredentials& c, const std::string& listName, const std::string& guid);
    std::vector<RobotPlayer> buddyList(const AccountCredentials& c) { return playerList(c, "buddy"); }
    void addBuddy(const AccountCredentials& c, const std::string& guid) { addListPlayer(c, "buddy", guid); }
    void removeBuddy(const AccountCredentials& c, const std::string& guid) { removeListPlayer(c, "buddy", guid); }
    void answerInvite(const AccountCredentials& c, const std::string& clanId, bool accept);
    std::vector<RobotMessageHeader> mailbox(const AccountCredentials& c, const std::string& box, int64_t first, int64_t last, int64_t since = 0);
    RobotMessage readMessage(const AccountCredentials& c, int64_t id);
    void deleteMessage(const AccountCredentials& c, int64_t id, bool deleted = true);
    int64_t sendMail(const AccountCredentials& c, const std::string& subject, const std::string& contents,
                     const std::vector<std::string>& toGuids, const std::vector<std::string>& ccGuids);
    RobotClan clanView(const AccountCredentials& c, const std::string& clanId);
    std::vector<RobotSearchHit> userSearch(const AccountCredentials& c, const std::string& name);
    std::vector<RobotSearchHit> clanSearch(const AccountCredentials& c, const std::string& name);

private:
    using Params = std::vector<std::pair<std::string, std::string>>;
    std::string base_;
    std::shared_ptr<RobotTransport> transport_;
    struct Session {
        std::string uuid;
        int64_t refreshedAt = 0;
    };
    std::map<uint64_t, Session> sessions_;
    std::recursive_mutex mu_;

    std::vector<std::string> request(const std::string& endpoint, const Params& params);
    std::vector<std::string> requestPost(const std::string& endpoint, const Params& fields);
    Session startSession(const AccountCredentials& c);
    Session& ensureSession(const AccountCredentials& c);
    std::vector<std::string> sessionCall(const AccountCredentials& c, const std::function<std::vector<std::string>(const Session&)>& send);
    std::vector<std::string> sessionGet(const char* endpoint, const AccountCredentials& c, const std::string& method, const Params& args);
    std::vector<std::string> sessionPost(const char* endpoint, const AccountCredentials& c, const std::string& method, const Params& fields);
};

}  // namespace won
