#pragma once
// Persistent community store (port of t2launch community_store.py): accounts,
// profiles, account info, the message of the day and news. Same SQLite schema
// as t2launch (community_schema.h), so one community.sqlite3 serves both.
// Tribes, mail, buddies and forums have their tables created; their accessors
// arrive with the DBProxy query handlers.
#include "won/bytes.h"

#include <cstdint>
#include <map>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct sqlite3;

namespace won {

constexpr const char* kDefaultProfileGraphic = "texticons/twb/twb_Laserrifle.jpg";
constexpr size_t kMotdMaxCharacters = 1024;
// Tribe ids the stock client treats as Dynamix staff and news editors.
constexpr uint32_t kReservedTribeStaff = 1401, kReservedTribeEditors = 1402;

struct Profile {
    int64_t userId = 0;
    std::string username, displayName, tag, description, url, graphic, primaryTribe;
    int appending = 0;
    int64_t registeredAt = 0, updatedAt = 0;
};

struct AccountInfo {
    std::string username, provider, email;
    bool sendInfo = false;
};

struct NewsArticle {
    int64_t articleId = 0, categoryId = 0, createdAt = 0, updatedAt = 0, authorId = 0;
    std::string title, body, authorName, authorTag;
    int authorAppending = 0;
};

enum class PasswordCheck { Valid, Invalid, AccountMissing };

// A bound or fetched SQL value for the generic query API.
struct SqlValue {
    enum Type { Null, Int, Text, Blob } type = Null;
    int64_t i = 0;
    std::string s;
    Bytes b;
    SqlValue() = default;
    SqlValue(int64_t v) : type(Int), i(v) {}
    SqlValue(int v) : type(Int), i(v) {}
    SqlValue(const std::string& v) : type(Text), s(v) {}
    SqlValue(const char* v) : type(Text), s(v) {}
    SqlValue(const Bytes& v) : type(Blob), b(v) {}
    bool isNull() const { return type == Null; }
    int64_t asInt() const { return type == Int ? i : type == Text ? atoll(s.c_str()) : 0; }
    std::string asString() const { return type == Text ? s : type == Int ? std::to_string(i) : std::string(); }
};
using SqlRow = std::map<std::string, SqlValue>;

class CommunityStore {
public:
    // path ":memory:" gives a private in-memory database (tests).
    explicit CommunityStore(const std::string& path);
    ~CommunityStore();
    CommunityStore(const CommunityStore&) = delete;
    CommunityStore& operator=(const CommunityStore&) = delete;

    // PBKDF2 iterations for new passwords (t2launch: 310000) and the floor
    // accepted when verifying (t2launch: 100000). Tests lower both.
    void setPasswordIterations(uint32_t create, uint32_t minimumVerify) {
        createIterations_ = create;
        minVerifyIterations_ = minimumVerify;
    }

    // ---- profiles ----
    Profile ensureProfile(const std::string& username, int64_t userId);
    std::optional<Profile> getProfile(const std::string& username);
    std::optional<Profile> getProfileByUserId(int64_t userId);
    // Fields: display_name, tag, appending, description, url, graphic, primary_tribe.
    Profile updateProfile(const std::string& username, int64_t userId,
                          const std::map<std::string, std::string>& fields);

    // ---- local accounts ----
    // Throws WonError when the name is invalid or taken.
    Profile createLocalAccount(const std::string& username, int64_t userId, const std::string& password);
    Profile reserveLocalAccount(const std::string& username, int64_t userId);
    std::optional<int64_t> localAccountUserId(const std::string& username);
    bool localAccountExists(const std::string& username);
    std::optional<std::string> localAccountName(const std::string& username);
    std::vector<std::string> localAccountUsernames();
    // A reserved account (no password yet) enrolls the first password it sees.
    PasswordCheck verifyLocalAccount(const std::string& username, const std::string& password,
                                     bool* enrolled = nullptr);
    void setLocalPassword(const std::string& username, const std::string& password);

    // ---- account info ----
    void setAccountInfo(const std::string& username, const std::string& provider, const std::string& email,
                        bool sendInfo);
    std::optional<AccountInfo> accountInfo(const std::string& username);
    std::vector<std::string> usernamesForEmail(const std::string& email);

    // ---- MOTD and news ----
    std::optional<std::string> getMotd();
    std::string setMotd(const std::string& text);
    int64_t postNews(int category, const std::string& authorUsername, int64_t authorUserId,
                     const std::string& title, const std::string& body);
    std::vector<NewsArticle> listNews(int category, int offset, int limit, int64_t* total = nullptr);
    bool editNews(int64_t articleId, const std::string& authorUsername, int category, const std::string& title,
                  const std::string& body, bool anyAuthor);
    bool deleteNews(int64_t articleId, const std::string& authorUsername, bool anyAuthor);

    // The SQL the t2launch store uses, run as is: rows keyed by column name, and statements
    // returning their change count (and the last inserted rowid).
    std::vector<SqlRow> query(const std::string& sql, const std::vector<SqlValue>& binds = {});
    int64_t run(const std::string& sql, const std::vector<SqlValue>& binds = {}, int64_t* lastInsertId = nullptr);

    // ---- mail, blocks, buddies (community_store.py send_mail ... clear_buddies) ----
    struct Recipient { std::string username; bool cc = false; };
    // Throws WonError for an unknown recipient or no recipient; returns how many copies were delivered
    // (a recipient who blocked the sender gets none).
    int64_t sendMail(const std::string& sender, int64_t senderUserId, const std::vector<Recipient>& recipients,
                     const std::string& subject, const std::string& body, const std::string& toList = "",
                     const std::string& ccList = "");
    std::vector<SqlRow> inbox(const std::string& username, int64_t afterId = 0, int limit = 100,
                              bool includeDeleted = false, bool deletedOnly = false);
    // isRead / isDeleted: -1 leaves the flag alone.
    bool updateMail(const std::string& username, int64_t mailId, int isRead, int isDeleted);
    std::vector<SqlRow> emailBlockList(const std::string& username);
    bool setEmailBlock(const std::string& owner, const std::string& blocked);
    bool removeEmailBlock(const std::string& owner, const std::string& blocked);
    std::vector<SqlRow> listBuddies(const std::string& owner);
    bool addBuddy(const std::string& owner, int64_t ownerUserId, const std::string& buddy, int64_t buddyUserId);
    bool removeBuddy(const std::string& owner, const std::string& buddy);
    int64_t clearBuddies(const std::string& owner);
    std::vector<SqlRow> searchPlayers(const std::string& term = "", int limit = 100);

    // ---- tribes, memberships, invitations (community_store.py create_tribe ... list_invitations) ----
    std::optional<SqlRow> getTribe(const std::string& name);
    std::optional<SqlRow> tribeById(int64_t id);
    // Throws WonError ("Tribe name and tag are required", "Tribe already exists").
    std::optional<SqlRow> createTribe(const std::string& name, const std::string& tag, bool appending, bool recruiting,
                                      const std::string& description, const std::string& founder, int64_t founderUserId);
    // Fields: tag, appending, recruiting (0/1), description, graphic.
    std::optional<SqlRow> updateTribe(const std::string& name, const std::map<std::string, SqlValue>& fields);
    bool deleteTribe(const std::string& name);
    std::vector<SqlRow> searchTribes(const std::string& term = "", int limit = 100);
    std::vector<SqlRow> listTribeMembers(const std::string& name, int limit = 100);
    std::vector<SqlRow> listProfileTribes(const std::string& username, int limit = 100);
    std::optional<SqlRow> membership(const std::string& tribe, const std::string& username);
    // title / access: nullptr leaves it alone. Throws WonError when there is no membership.
    std::optional<SqlRow> updateMembership(const std::string& tribe, const std::string& username, const std::string* title,
                                           const int* access);
    bool removeMembership(const std::string& tribe, const std::string& username);
    void invite(const std::string& tribe, const std::string& username, int64_t userId, const std::string* inviter,
                int64_t inviterUserId);
    void requestInvitation(const std::string& tribe, const std::string& username, int64_t userId);
    // action: accept | reject | cancel; returns the new status. Throws WonError.
    std::string respondToInvite(const std::string& action, const std::string& tribe, const std::string& username,
                                int64_t userId, const std::vector<std::string>& expectedStatuses);
    std::vector<SqlRow> listInvitations(const std::string& tribe);

    // ---- forums (community_store.py forum_list ... delete_forum_post) ----
    std::vector<SqlRow> forumList(const std::string* username = nullptr);
    SqlRow ensureForum(int64_t forumId);  // throws WonError ("Forum not found", "Tribe forum not found")
    struct PostIds { int64_t topicId = 0, postId = 0; };
    PostIds createForumPost(int64_t forumId, int64_t topicId, int64_t parentId, const std::string& author, int64_t authorUserId,
                            const std::string& subject, const std::string& body);
    std::vector<SqlRow> listForumTopics(int64_t forumId, int offset = 0, int limit = 60);
    std::vector<SqlRow> listForumPosts(int64_t topicId, int64_t afterUpdateId = 0, int limit = 100);
    std::optional<SqlRow> forumForTopic(int64_t topicId);
    std::optional<SqlRow> forumForPost(int64_t postId);
    void setForumTopicLocked(int64_t topicId, bool locked, const std::string& reason = "");
    void moveForumTopic(int64_t topicId, int64_t targetForumId);
    bool deleteForumTopic(int64_t topicId);
    bool editForumPost(int64_t postId, const std::string& author, const std::string& subject, const std::string& body);
    bool deleteForumPost(int64_t postId, const std::string& author);

    // The in-game picture a TribesNext account chose (TribesNext has no such field), by certificate GUID.
    std::optional<std::string> tribesnextPicture(int64_t guid);
    void setTribesnextPicture(int64_t guid, const std::string& graphic);

    static bool isLocalUserId(int64_t id);

private:
    struct Val;
    sqlite3* db_ = nullptr;
    std::recursive_mutex mu_;
    uint32_t createIterations_ = 310000, minVerifyIterations_ = 100000;

    struct Stmt;
    int64_t freeUserId(int64_t userId);
    void insertProfile(const std::string& username, int64_t userId, int64_t now);
    static std::string validateLocalUsername(const std::string& username);
    void exec(const char* sql);
};

}  // namespace won
