#include "won/community_store.h"

#include "won/community_schema.h"
#include "won/hash.h"
#include "won/won_crypto.h"

#include <cstring>
#include <ctime>
#include <sqlite3.h>
#include <sys/stat.h>

namespace won {

// A bound or fetched value.
struct CommunityStore::Val {
    enum Type { Null, Int, Text, Blob } type = Null;
    int64_t i = 0;
    std::string s;
    Bytes b;
    Val() = default;
    Val(int64_t v) : type(Int), i(v) {}
    Val(int v) : type(Int), i(v) {}
    Val(const std::string& v) : type(Text), s(v) {}
    Val(const char* v) : type(Text), s(v) {}
    Val(const Bytes& v) : type(Blob), b(v) {}
    static Val null() { return Val(); }
};

// A prepared statement with positional binds.
struct CommunityStore::Stmt {
    sqlite3_stmt* st = nullptr;
    sqlite3* db;
    Stmt(sqlite3* d, const char* sql, std::initializer_list<Val> binds) : db(d) {
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK)
            throw WonError(std::string("sqlite: ") + sqlite3_errmsg(db));
        int n = 1;
        for (const Val& v : binds) {
            switch (v.type) {
            case Val::Null: sqlite3_bind_null(st, n); break;
            case Val::Int: sqlite3_bind_int64(st, n, v.i); break;
            case Val::Text: sqlite3_bind_text(st, n, v.s.data(), (int)v.s.size(), SQLITE_TRANSIENT); break;
            case Val::Blob: sqlite3_bind_blob(st, n, v.b.data(), (int)v.b.size(), SQLITE_TRANSIENT); break;
            }
            ++n;
        }
    }
    ~Stmt() { sqlite3_finalize(st); }
    Stmt(const Stmt&) = delete;
    // Returns true while a row is available.
    bool step() {
        int rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        throw WonError(std::string("sqlite: ") + sqlite3_errmsg(db));
    }
    int64_t i(int c) const { return sqlite3_column_int64(st, c); }
    std::string s(int c) const {
        const unsigned char* t = sqlite3_column_text(st, c);
        return t ? std::string((const char*)t, sqlite3_column_bytes(st, c)) : std::string();
    }
    Bytes b(int c) const {
        const uint8_t* p = (const uint8_t*)sqlite3_column_blob(st, c);
        return p ? Bytes(p, p + sqlite3_column_bytes(st, c)) : Bytes();
    }
    bool isNull(int c) const { return sqlite3_column_type(st, c) == SQLITE_NULL; }
    int changes() const { return sqlite3_changes(db); }
};

static int64_t nowSeconds() { return (int64_t)time(nullptr); }

CommunityStore::CommunityStore(const std::string& path) {
    if (path != ":memory:") {
        size_t slash = path.rfind('/');
        if (slash != std::string::npos && slash > 0) {
            const std::string dir = path.substr(0, slash);
            mkdir(dir.c_str(), 0700);
        }
    }
    if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
        std::string msg = db_ ? sqlite3_errmsg(db_) : "cannot open database";
        sqlite3_close(db_);
        db_ = nullptr;
        throw WonError("community store: " + msg);
    }
    sqlite3_busy_timeout(db_, 5000);
    exec("PRAGMA foreign_keys = ON");
    if (path != ":memory:") exec("PRAGMA journal_mode = WAL");
    for (const char* sql : kCommunitySchema) exec(sql);
    // Columns older databases lack (t2launch adds them the same way).
    auto addColumn = [&](const char* table, const char* column, const char* ddl) {
        bool has = false;
        {
            Stmt s(db_, (std::string("PRAGMA table_info(") + table + ")").c_str(), {});
            while (s.step()) has = has || s.s(1) == column;
        }
        if (!has) exec((std::string("ALTER TABLE ") + table + " ADD COLUMN " + column + " " + ddl).c_str());
    };
    addColumn("invitations", "inviter_id", "INTEGER REFERENCES profiles(user_id)");
    addColumn("mail", "to_list", "TEXT NOT NULL DEFAULT ''");
    addColumn("mail", "cc_list", "TEXT NOT NULL DEFAULT ''");
    addColumn("forum_topics", "locked", "INTEGER NOT NULL DEFAULT 0");
    addColumn("forum_topics", "lock_reason", "TEXT NOT NULL DEFAULT ''");
    addColumn("forum_topics", "update_id", "INTEGER NOT NULL DEFAULT 0");
    addColumn("forum_posts", "update_id", "INTEGER NOT NULL DEFAULT 0");
    addColumn("profiles", "primary_tribe", "TEXT NOT NULL DEFAULT ''");
    {
        Stmt s(db_, "UPDATE profiles SET graphic = ? WHERE graphic = ''", {kDefaultProfileGraphic});
        s.step();
    }
    if (path != ":memory:") chmod(path.c_str(), 0600);
}

CommunityStore::~CommunityStore() {
    if (db_) sqlite3_close(db_);
}

void CommunityStore::exec(const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : "error";
        sqlite3_free(err);
        throw WonError("sqlite: " + msg);
    }
}

bool CommunityStore::isLocalUserId(int64_t id) {
    return id >= (int64_t)kLocalUserIdBase && id <= (int64_t)kLocalUserIdLimit;
}

// ---------------- profiles ----------------

int64_t CommunityStore::freeUserId(int64_t userId) {
    auto taken = [&](int64_t id) {
        Stmt s(db_, "SELECT 1 FROM profiles WHERE user_id = ?", {id});
        return s.step();
    };
    if (!isLocalUserId(userId)) {
        if (taken(userId)) throw WonError("That GUID already belongs to another profile");
        return userId;
    }
    const int64_t span = (int64_t)kLocalUserIdLimit - kLocalUserIdBase + 1;
    for (int64_t step = 0; step < span; ++step) {
        int64_t candidate = kLocalUserIdBase + (userId - kLocalUserIdBase + step) % span;
        if (!taken(candidate)) return candidate;
    }
    throw WonError("No free local GUID");
}

void CommunityStore::insertProfile(const std::string& username, int64_t userId, int64_t now) {
    {
        Stmt s(db_, "SELECT 1 FROM profiles WHERE username = ? COLLATE NOCASE", {username});
        if (s.step()) return;
    }
    Stmt s(db_,
           "INSERT INTO profiles (user_id, username, display_name, graphic, registered_at, updated_at) "
           "VALUES (?, ?, ?, ?, ?, ?)",
           {freeUserId(userId), username, username, kDefaultProfileGraphic, now, now});
    s.step();
}

#define PROFILE_COLUMNS \
    "user_id, username, display_name, tag, appending, description, url, graphic, primary_tribe, registered_at, updated_at"

std::optional<Profile> CommunityStore::getProfile(const std::string& username) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt s(db_, "SELECT " PROFILE_COLUMNS " FROM profiles WHERE username = ? COLLATE NOCASE", {username});
    if (!s.step()) return std::nullopt;
    Profile p;
    p.userId = s.i(0); p.username = s.s(1); p.displayName = s.s(2); p.tag = s.s(3); p.appending = (int)s.i(4);
    p.description = s.s(5); p.url = s.s(6); p.graphic = s.s(7); p.primaryTribe = s.s(8);
    p.registeredAt = s.i(9); p.updatedAt = s.i(10);
    return p;
}

std::optional<Profile> CommunityStore::getProfileByUserId(int64_t userId) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt s(db_, "SELECT username FROM profiles WHERE user_id = ?", {userId});
    if (!s.step()) return std::nullopt;
    return getProfile(s.s(0));
}

Profile CommunityStore::ensureProfile(const std::string& usernameIn, int64_t userId) {
    std::string username = usernameIn;
    while (!username.empty() && isspace((unsigned char)username.back())) username.pop_back();
    while (!username.empty() && isspace((unsigned char)username.front())) username.erase(username.begin());
    if (username.empty()) throw WonError("Profile username cannot be empty");
    std::lock_guard<std::recursive_mutex> lock(mu_);
    insertProfile(username, userId, nowSeconds());
    auto p = getProfile(username);
    if (!p) throw WonError("Unable to create local community profile");
    return *p;
}

Profile CommunityStore::updateProfile(const std::string& username, int64_t userId,
                                      const std::map<std::string, std::string>& fields) {
    static const char* allowed[] = {"display_name", "tag", "appending", "description", "url", "graphic", "primary_tribe"};
    for (const auto& kv : fields) {
        bool ok = false;
        for (const char* a : allowed) ok = ok || kv.first == a;
        if (!ok) throw WonError("Unsupported profile field: " + kv.first);
    }
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Profile p = ensureProfile(username, userId);
    for (const auto& kv : fields) {
        const std::string sql = "UPDATE profiles SET " + kv.first + " = ?, updated_at = ? WHERE user_id = ?";
        Val v = kv.first == "appending" ? Val((int64_t)atoll(kv.second.c_str())) : Val(kv.second);
        Stmt s(db_, sql.c_str(), {v, nowSeconds(), p.userId});
        s.step();
    }
    return *getProfile(username);
}

// ---------------- local accounts ----------------

std::string CommunityStore::validateLocalUsername(const std::string& in) {
    std::string name = in;
    while (!name.empty() && isspace((unsigned char)name.back())) name.pop_back();
    while (!name.empty() && isspace((unsigned char)name.front())) name.erase(name.begin());
    bool bad = name.empty();
    for (unsigned char c : name) bad = bad || c < 32;
    // 31 UTF-16 code units at most.
    size_t units = 0;
    for (unsigned char c : name) if ((c & 0xC0) != 0x80) units += (c >= 0xF0 ? 2 : 1);
    if (bad || units > 31) throw WonError("Local username must contain 1 to 31 printable characters");
    return name;
}

Profile CommunityStore::createLocalAccount(const std::string& usernameIn, int64_t userId, const std::string& password) {
    const std::string username = validateLocalUsername(usernameIn);
    if (password.empty() || password.size() > 1024) throw WonError("Local password must contain 1 to 1024 UTF-8 bytes");
    const Bytes salt = randomBytes(16);
    const Bytes hash = pbkdf2HmacSha256(toBytes(password), salt, createIterations_, 32);
    std::lock_guard<std::recursive_mutex> lock(mu_);
    exec("BEGIN");
    try {
        insertProfile(username, userId, nowSeconds());
        {
            Stmt s(db_, "SELECT 1 FROM auth_accounts WHERE username = ? COLLATE NOCASE", {username});
            if (s.step()) throw WonError("A local account with this username already exists");
        }
        Stmt s(db_, "INSERT INTO auth_accounts (username, salt, password_hash, iterations, created_at) VALUES (?, ?, ?, ?, ?)",
               {username, salt, hash, (int64_t)createIterations_, nowSeconds()});
        s.step();
        exec("COMMIT");
    } catch (...) {
        exec("ROLLBACK");
        throw;
    }
    return *getProfile(username);
}

Profile CommunityStore::reserveLocalAccount(const std::string& usernameIn, int64_t userId) {
    const std::string username = validateLocalUsername(usernameIn);
    std::lock_guard<std::recursive_mutex> lock(mu_);
    exec("BEGIN");
    try {
        insertProfile(username, userId, nowSeconds());
        Stmt s(db_, "SELECT 1 FROM auth_accounts WHERE username = ? COLLATE NOCASE", {username});
        if (s.step()) throw WonError("A local account with this username already exists");
        Stmt ins(db_, "INSERT INTO auth_accounts (username, salt, password_hash, created_at) VALUES (?, NULL, NULL, ?)",
                 {username, nowSeconds()});
        ins.step();
        exec("COMMIT");
    } catch (...) {
        exec("ROLLBACK");
        throw;
    }
    return *getProfile(username);
}

std::optional<int64_t> CommunityStore::localAccountUserId(const std::string& username) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt s(db_,
           "SELECT p.user_id FROM auth_accounts AS a JOIN profiles AS p ON p.username = a.username COLLATE NOCASE "
           "WHERE a.username = ? COLLATE NOCASE",
           {username});
    if (!s.step()) return std::nullopt;
    return s.i(0);
}

bool CommunityStore::localAccountExists(const std::string& username) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt s(db_, "SELECT 1 FROM auth_accounts WHERE username = ? COLLATE NOCASE", {username});
    return s.step();
}

std::optional<std::string> CommunityStore::localAccountName(const std::string& username) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt s(db_, "SELECT username FROM auth_accounts WHERE username = ? COLLATE NOCASE", {username});
    if (!s.step()) return std::nullopt;
    return s.s(0);
}

std::vector<std::string> CommunityStore::localAccountUsernames() {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    std::vector<std::string> out;
    Stmt s(db_, "SELECT username FROM auth_accounts ORDER BY lower(username)", {});
    while (s.step()) out.push_back(s.s(0));
    return out;
}

PasswordCheck CommunityStore::verifyLocalAccount(const std::string& usernameIn, const std::string& password,
                                                 bool* enrolled) {
    if (enrolled) *enrolled = false;
    std::string username = usernameIn;
    while (!username.empty() && isspace((unsigned char)username.back())) username.pop_back();
    while (!username.empty() && isspace((unsigned char)username.front())) username.erase(username.begin());
    if (password.empty() || password.size() > 1024) return PasswordCheck::Invalid;
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Bytes salt, stored;
    int64_t iterations = 0;
    bool reserved = false;
    {
        Stmt s(db_, "SELECT salt, password_hash, iterations FROM auth_accounts WHERE username = ? COLLATE NOCASE",
               {username});
        if (!s.step()) return PasswordCheck::AccountMissing;
        reserved = s.isNull(0) || s.isNull(1);
        salt = s.b(0);
        stored = s.b(1);
        iterations = std::max<int64_t>((int64_t)minVerifyIterations_, s.i(2));
    }
    if (reserved) {
        // The first login to a reserved account chooses its password.
        Bytes newSalt = randomBytes(16);
        Bytes hash = pbkdf2HmacSha256(toBytes(password), newSalt, (uint32_t)iterations, 32);
        Stmt u(db_,
               "UPDATE auth_accounts SET salt = ?, password_hash = ?, iterations = ? WHERE username = ? COLLATE NOCASE "
               "AND salt IS NULL AND password_hash IS NULL",
               {newSalt, hash, iterations, username});
        u.step();
        if (enrolled) *enrolled = true;
        return PasswordCheck::Valid;
    }
    Bytes hash = pbkdf2HmacSha256(toBytes(password), salt, (uint32_t)iterations, 32);
    uint8_t diff = hash.size() == stored.size() ? 0 : 1;
    for (size_t i = 0; i < hash.size() && i < stored.size(); ++i) diff |= hash[i] ^ stored[i];
    return diff == 0 ? PasswordCheck::Valid : PasswordCheck::Invalid;
}

void CommunityStore::setLocalPassword(const std::string& username, const std::string& password) {
    if (password.empty() || password.size() > 1024) throw WonError("Local password must contain 1 to 1024 UTF-8 bytes");
    const Bytes salt = randomBytes(16);
    const Bytes hash = pbkdf2HmacSha256(toBytes(password), salt, createIterations_, 32);
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt s(db_, "UPDATE auth_accounts SET salt = ?, password_hash = ?, iterations = ? WHERE username = ? COLLATE NOCASE",
           {salt, hash, (int64_t)createIterations_, username});
    s.step();
    if (s.changes() == 0) throw WonError("No local account with this username");
}

// ---------------- account info ----------------

void CommunityStore::setAccountInfo(const std::string& username, const std::string& provider, const std::string& email,
                                    bool sendInfo) {
    std::string e = email;
    while (!e.empty() && isspace((unsigned char)e.back())) e.pop_back();
    while (!e.empty() && isspace((unsigned char)e.front())) e.erase(e.begin());
    bool bad = e.size() > 255;
    for (unsigned char c : e) bad = bad || c < 32;
    if (bad) throw WonError("Email must be at most 255 printable characters");
    const int64_t now = nowSeconds();
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt s(db_,
           "INSERT INTO account_info (username, provider, email, send_info, created_at, updated_at) "
           "VALUES (?, ?, ?, ?, ?, ?) ON CONFLICT(username) DO UPDATE SET provider = excluded.provider, "
           "email = excluded.email, send_info = excluded.send_info, updated_at = excluded.updated_at",
           {username, provider, e, (int64_t)(sendInfo ? 1 : 0), now, now});
    s.step();
}

std::optional<AccountInfo> CommunityStore::accountInfo(const std::string& username) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt s(db_, "SELECT username, provider, email, send_info FROM account_info WHERE username = ? COLLATE NOCASE", {username});
    if (!s.step()) return std::nullopt;
    return AccountInfo{s.s(0), s.s(1), s.s(2), s.i(3) != 0};
}

std::vector<std::string> CommunityStore::usernamesForEmail(const std::string& email) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    std::vector<std::string> out;
    Stmt s(db_, "SELECT username FROM account_info WHERE email = ? COLLATE NOCASE ORDER BY lower(username)", {email});
    while (s.step()) out.push_back(s.s(0));
    return out;
}

// ---------------- MOTD and news ----------------

std::optional<std::string> CommunityStore::getMotd() {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt s(db_, "SELECT value FROM settings WHERE key = 'motd'", {});
    if (!s.step()) return std::nullopt;
    return s.s(0);
}

std::string CommunityStore::setMotd(const std::string& textIn) {
    std::string text;
    for (char c : textIn) if (c != '\r' && c != '\0') text += c;
    // At most kMotdMaxCharacters characters (UTF-8 aware).
    size_t count = 0, cut = text.size();
    for (size_t i = 0; i < text.size(); ++i)
        if (((unsigned char)text[i] & 0xC0) != 0x80 && ++count > kMotdMaxCharacters) { cut = i; break; }
    text.resize(cut);
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt s(db_,
           "INSERT INTO settings (key, value, updated_at) VALUES ('motd', ?, ?) "
           "ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at",
           {text, nowSeconds()});
    s.step();
    return text;
}

static bool knownNewsCategory(int c) { return c == 105 || c == 35500 || c == 35501 || c == 35503 || c == 35504; }

int64_t CommunityStore::postNews(int category, const std::string& authorUsername, int64_t authorUserId,
                                 const std::string& titleIn, const std::string& body) {
    if (!knownNewsCategory(category)) throw WonError("Unknown news category");
    std::string title = titleIn;
    while (!title.empty() && isspace((unsigned char)title.back())) title.pop_back();
    while (!title.empty() && isspace((unsigned char)title.front())) title.erase(title.begin());
    if (title.empty()) throw WonError("News title cannot be empty");
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Profile p = ensureProfile(authorUsername, authorUserId);
    const int64_t now = nowSeconds();
    Stmt s(db_,
           "INSERT INTO news_articles (category_id, author_id, title, body, created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?)",
           {(int64_t)category, p.userId, title, body, now, now});
    s.step();
    return sqlite3_last_insert_rowid(db_);
}

std::vector<NewsArticle> CommunityStore::listNews(int category, int offset, int limit, int64_t* total) {
    offset = std::max(0, offset);
    limit = std::max(0, std::min(limit, 100));
    std::lock_guard<std::recursive_mutex> lock(mu_);
    std::vector<NewsArticle> out;
    {
        Stmt s(db_,
               "SELECT n.article_id, n.category_id, n.title, n.body, n.created_at, n.updated_at, p.username, p.user_id, "
               "p.tag, p.appending FROM news_articles AS n JOIN profiles AS p ON p.user_id = n.author_id "
               "WHERE n.category_id = ? AND n.is_deleted = 0 ORDER BY n.created_at DESC, n.article_id DESC LIMIT ? OFFSET ?",
               {(int64_t)category, (int64_t)limit, (int64_t)offset});
        while (s.step()) {
            NewsArticle a;
            a.articleId = s.i(0); a.categoryId = s.i(1); a.title = s.s(2); a.body = s.s(3);
            a.createdAt = s.i(4); a.updatedAt = s.i(5); a.authorName = s.s(6); a.authorId = s.i(7);
            a.authorTag = s.s(8); a.authorAppending = (int)s.i(9);
            out.push_back(a);
        }
    }
    if (total) {
        Stmt c(db_, "SELECT COUNT(*) FROM news_articles WHERE category_id = ? AND is_deleted = 0", {(int64_t)category});
        *total = c.step() ? c.i(0) : 0;
    }
    return out;
}

bool CommunityStore::editNews(int64_t articleId, const std::string& authorUsername, int category,
                              const std::string& title, const std::string& body, bool anyAuthor) {
    if (!knownNewsCategory(category)) throw WonError("Unknown news category");
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt s(db_,
           "UPDATE news_articles SET category_id = ?, title = ?, body = ?, updated_at = ? WHERE article_id = ? AND "
           "(? OR author_id = (SELECT user_id FROM profiles WHERE username = ? COLLATE NOCASE)) AND is_deleted = 0",
           {(int64_t)category, title, body, nowSeconds(), articleId, (int64_t)(anyAuthor ? 1 : 0), authorUsername});
    s.step();
    return s.changes() > 0;
}

bool CommunityStore::deleteNews(int64_t articleId, const std::string& authorUsername, bool anyAuthor) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt s(db_,
           "UPDATE news_articles SET is_deleted = 1, updated_at = ? WHERE article_id = ? AND "
           "(? OR author_id = (SELECT user_id FROM profiles WHERE username = ? COLLATE NOCASE)) AND is_deleted = 0",
           {nowSeconds(), articleId, (int64_t)(anyAuthor ? 1 : 0), authorUsername});
    s.step();
    return s.changes() > 0;
}

// ---------------- generic query API ----------------

static void bindAll(sqlite3_stmt* st, const std::vector<SqlValue>& binds) {
    int n = 1;
    for (const SqlValue& v : binds) {
        switch (v.type) {
        case SqlValue::Null: sqlite3_bind_null(st, n); break;
        case SqlValue::Int: sqlite3_bind_int64(st, n, v.i); break;
        case SqlValue::Text: sqlite3_bind_text(st, n, v.s.data(), (int)v.s.size(), SQLITE_TRANSIENT); break;
        case SqlValue::Blob: sqlite3_bind_blob(st, n, v.b.data(), (int)v.b.size(), SQLITE_TRANSIENT); break;
        }
        ++n;
    }
}

std::vector<SqlRow> CommunityStore::query(const std::string& sql, const std::vector<SqlValue>& binds) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
        throw WonError(std::string("sqlite: ") + sqlite3_errmsg(db_));
    bindAll(st, binds);
    std::vector<SqlRow> rows;
    for (;;) {
        int rc = sqlite3_step(st);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            std::string msg = sqlite3_errmsg(db_);
            sqlite3_finalize(st);
            throw WonError("sqlite: " + msg);
        }
        SqlRow row;
        for (int c = 0; c < sqlite3_column_count(st); ++c) {
            SqlValue v;
            switch (sqlite3_column_type(st, c)) {
            case SQLITE_INTEGER: v = SqlValue((int64_t)sqlite3_column_int64(st, c)); break;
            case SQLITE_TEXT: v = SqlValue(std::string((const char*)sqlite3_column_text(st, c), (size_t)sqlite3_column_bytes(st, c))); break;
            case SQLITE_FLOAT: v = SqlValue((int64_t)sqlite3_column_double(st, c)); break;
            case SQLITE_BLOB: {
                const uint8_t* p = (const uint8_t*)sqlite3_column_blob(st, c);
                v = SqlValue(Bytes(p, p + sqlite3_column_bytes(st, c)));
                break;
            }
            default: break;
            }
            row[sqlite3_column_name(st, c)] = v;
        }
        rows.push_back(std::move(row));
    }
    sqlite3_finalize(st);
    return rows;
}

int64_t CommunityStore::run(const std::string& sql, const std::vector<SqlValue>& binds, int64_t* lastInsertId) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
        throw WonError(std::string("sqlite: ") + sqlite3_errmsg(db_));
    bindAll(st, binds);
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {}
    if (rc != SQLITE_DONE) {
        std::string msg = sqlite3_errmsg(db_);
        sqlite3_finalize(st);
        throw WonError("sqlite: " + msg);
    }
    sqlite3_finalize(st);
    if (lastInsertId) *lastInsertId = sqlite3_last_insert_rowid(db_);
    return sqlite3_changes(db_);
}

// ---------------- players, mail, blocks, buddies ----------------

static int clampLimit(int limit) { return std::max(0, std::min(limit, 100)); }

std::vector<SqlRow> CommunityStore::searchPlayers(const std::string& termIn, int limit) {
    std::string term;
    for (char c : termIn) term += (char)tolower((unsigned char)c);
    while (!term.empty() && isspace((unsigned char)term.back())) term.pop_back();
    while (!term.empty() && isspace((unsigned char)term.front())) term.erase(term.begin());
    return query("SELECT user_id, username, display_name FROM profiles "
                 "WHERE instr(lower(username), ?) > 0 OR instr(lower(display_name), ?) > 0 "
                 "ORDER BY lower(display_name), user_id LIMIT ?",
                 {term, term, (int64_t)clampLimit(limit)});
}

int64_t CommunityStore::sendMail(const std::string& senderName, int64_t senderUserId, const std::vector<Recipient>& recipients,
                                 const std::string& subject, const std::string& body, const std::string& toList,
                                 const std::string& ccList) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Profile sender = ensureProfile(senderName, senderUserId);
    std::map<int64_t, std::pair<Profile, bool>> normalized;
    for (const Recipient& r : recipients) {
        std::string name = r.username;
        while (!name.empty() && isspace((unsigned char)name.back())) name.pop_back();
        while (!name.empty() && isspace((unsigned char)name.front())) name.erase(name.begin());
        if (name.empty()) continue;
        auto profile = getProfile(name);
        if (!profile) throw WonError("Player not found: " + name);
        normalized[profile->userId] = {*profile, r.cc};
    }
    if (normalized.empty()) throw WonError("At least one valid recipient is required");
    const int64_t now = nowSeconds();
    int64_t delivered = 0;
    for (const auto& kv : normalized) {
        const Profile& p = kv.second.first;
        if (!query("SELECT 1 FROM email_blocks WHERE owner_id = ? AND blocked_id = ?", {p.userId, sender.userId}).empty()) continue;
        run("INSERT INTO mail (sender_id, recipient_id, is_cc, to_list, cc_list, subject, body, created_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
            {sender.userId, p.userId, (int64_t)(kv.second.second ? 1 : 0), toList, ccList, subject, body, now});
        ++delivered;
    }
    return delivered;
}

std::vector<SqlRow> CommunityStore::inbox(const std::string& username, int64_t afterId, int limit, bool includeDeleted,
                                          bool deletedOnly) {
    return query(
        "SELECT m.mail_id, m.is_cc, m.to_list, m.cc_list, m.subject, m.body, m.created_at, m.is_read, m.is_deleted, "
        "sender.username AS sender_name, sender.user_id AS sender_id, sender.tag AS sender_tag, "
        "sender.appending AS sender_appending, recipient.username AS recipient_name, recipient.user_id AS recipient_id, "
        "recipient.tag AS recipient_tag, recipient.appending AS recipient_appending "
        "FROM mail AS m JOIN profiles AS sender ON sender.user_id = m.sender_id "
        "JOIN profiles AS recipient ON recipient.user_id = m.recipient_id "
        "WHERE recipient.username = ? COLLATE NOCASE AND m.mail_id > ? AND (? OR m.is_deleted = 0) "
        "AND (NOT ? OR m.is_deleted = 1) ORDER BY m.mail_id LIMIT ?",
        {username, afterId, (int64_t)(includeDeleted ? 1 : 0), (int64_t)(deletedOnly ? 1 : 0), (int64_t)clampLimit(limit)});
}

bool CommunityStore::updateMail(const std::string& username, int64_t mailId, int isRead, int isDeleted) {
    std::string assignments;
    std::vector<SqlValue> binds;
    if (isRead >= 0) { assignments += "is_read = ?"; binds.push_back((int64_t)(isRead ? 1 : 0)); }
    if (isDeleted >= 0) { assignments += std::string(assignments.empty() ? "" : ", ") + "is_deleted = ?"; binds.push_back((int64_t)(isDeleted ? 1 : 0)); }
    if (assignments.empty()) return false;
    binds.push_back(mailId);
    binds.push_back(username);
    return run("UPDATE mail SET " + assignments +
               " WHERE mail_id = ? AND recipient_id = (SELECT user_id FROM profiles WHERE username = ? COLLATE NOCASE)",
               binds) > 0;
}

std::vector<SqlRow> CommunityStore::emailBlockList(const std::string& username) {
    return query("SELECT p.username, p.user_id, p.tag, p.appending, 0 AS blocked_count FROM email_blocks AS eb "
                 "JOIN profiles AS owner ON owner.user_id = eb.owner_id JOIN profiles AS p ON p.user_id = eb.blocked_id "
                 "WHERE owner.username = ? COLLATE NOCASE ORDER BY lower(p.username)",
                 {username});
}

bool CommunityStore::setEmailBlock(const std::string& owner, const std::string& blocked) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    auto o = query("SELECT user_id FROM profiles WHERE username = ? COLLATE NOCASE", {owner});
    auto b = query("SELECT user_id FROM profiles WHERE username = ? COLLATE NOCASE", {blocked});
    if (o.empty() || b.empty()) throw WonError("Player not found");
    run("INSERT OR IGNORE INTO email_blocks (owner_id, blocked_id, created_at) VALUES (?, ?, ?)",
        {o[0]["user_id"], b[0]["user_id"], nowSeconds()});
    return true;
}

bool CommunityStore::removeEmailBlock(const std::string& owner, const std::string& blocked) {
    return run("DELETE FROM email_blocks WHERE owner_id = (SELECT user_id FROM profiles WHERE username = ? COLLATE NOCASE) "
               "AND blocked_id = (SELECT user_id FROM profiles WHERE username = ? COLLATE NOCASE)",
               {owner, blocked}) > 0;
}

std::vector<SqlRow> CommunityStore::listBuddies(const std::string& owner) {
    return query("SELECT p.user_id, p.username, p.display_name, p.tag, p.appending FROM buddies AS b "
                 "JOIN profiles AS owner ON owner.user_id = b.owner_id JOIN profiles AS p ON p.user_id = b.buddy_id "
                 "WHERE owner.username = ? COLLATE NOCASE ORDER BY lower(p.display_name), p.user_id",
                 {owner});
}

bool CommunityStore::addBuddy(const std::string& owner, int64_t ownerUserId, const std::string& buddy, int64_t buddyUserId) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Profile o = ensureProfile(owner, ownerUserId), b = ensureProfile(buddy, buddyUserId);
    run("INSERT OR IGNORE INTO buddies (owner_id, buddy_id, created_at) VALUES (?, ?, ?)", {o.userId, b.userId, nowSeconds()});
    return true;
}

bool CommunityStore::removeBuddy(const std::string& owner, const std::string& buddy) {
    return run("DELETE FROM buddies WHERE owner_id = (SELECT user_id FROM profiles WHERE username = ? COLLATE NOCASE) "
               "AND buddy_id = (SELECT user_id FROM profiles WHERE username = ? COLLATE NOCASE)",
               {owner, buddy}) > 0;
}

int64_t CommunityStore::clearBuddies(const std::string& owner) {
    return run("DELETE FROM buddies WHERE owner_id = (SELECT user_id FROM profiles WHERE username = ? COLLATE NOCASE)", {owner});
}

// ---------------- tribes ----------------

static std::string trimStr(std::string s) {
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    while (!s.empty() && isspace((unsigned char)s.front())) s.erase(s.begin());
    return s;
}

std::optional<SqlRow> CommunityStore::getTribe(const std::string& name) {
    auto rows = query("SELECT * FROM tribes WHERE name = ? COLLATE NOCASE", {name});
    if (rows.empty()) return std::nullopt;
    return rows[0];
}

std::optional<SqlRow> CommunityStore::tribeById(int64_t id) {
    auto rows = query("SELECT * FROM tribes WHERE tribe_id = ?", {id});
    if (rows.empty()) return std::nullopt;
    return rows[0];
}

std::optional<SqlRow> CommunityStore::createTribe(const std::string& nameIn, const std::string& tagIn, bool appending, bool recruiting,
                                                  const std::string& description, const std::string& founder, int64_t founderUserId) {
    const std::string name = trimStr(nameIn), tag = trimStr(tagIn);
    if (name.empty() || tag.empty()) throw WonError("Tribe name and tag are required");
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const int64_t now = nowSeconds();
    ensureProfile(founder, founderUserId);
    run("BEGIN");
    try {
        // The stock client gives members of tribes 1401 and 1402 Dynamix staff powers, so a local tribe never takes either id.
        auto next = query("SELECT MAX(COALESCE((SELECT seq FROM sqlite_sequence WHERE name = 'tribes'), 0), "
                          "COALESCE((SELECT MAX(tribe_id) FROM tribes), 0)) + 1 AS next_id");
        const int64_t nextId = next.empty() ? 1 : next[0]["next_id"].asInt();
        if (nextId == kReservedTribeStaff || nextId == kReservedTribeEditors)
            run("UPDATE sqlite_sequence SET seq = ? WHERE name = 'tribes'", {(int64_t)kReservedTribeEditors});
        int64_t tribeId = 0;
        run("INSERT INTO tribes (name, tag, appending, recruiting, description, created_at) VALUES (?, ?, ?, ?, ?, ?)",
            {name, tag, (int64_t)(appending ? 1 : 0), (int64_t)(recruiting ? 1 : 0), description, now}, &tribeId);
        run("INSERT INTO memberships (tribe_id, user_id, access, title, joined_at) VALUES (?, ?, 4, 'Founder', ?)",
            {tribeId, founderUserId, now});
        run("UPDATE profiles SET primary_tribe = ? WHERE user_id = ? AND primary_tribe = ''", {name, founderUserId});
        run("COMMIT");
    } catch (const WonError&) {
        run("ROLLBACK");
        throw WonError("Tribe already exists");
    }
    return getTribe(name);
}

std::optional<SqlRow> CommunityStore::updateTribe(const std::string& name, const std::map<std::string, SqlValue>& fields) {
    static const char* allowed[] = {"tag", "appending", "recruiting", "description", "graphic"};
    std::string assignments;
    std::vector<SqlValue> binds;
    for (const auto& kv : fields) {
        bool ok = false;
        for (const char* a : allowed) ok = ok || kv.first == a;
        if (!ok) throw WonError("Unsupported tribe fields: " + kv.first);
        assignments += (assignments.empty() ? "" : ", ") + kv.first + " = ?";
        binds.push_back(kv.second);
    }
    if (assignments.empty()) return getTribe(name);
    binds.push_back(name);
    run("UPDATE tribes SET " + assignments + " WHERE name = ? COLLATE NOCASE", binds);
    return getTribe(name);
}

bool CommunityStore::deleteTribe(const std::string& name) { return run("DELETE FROM tribes WHERE name = ? COLLATE NOCASE", {name}) > 0; }

std::vector<SqlRow> CommunityStore::searchTribes(const std::string& termIn, int limit) {
    std::string term;
    for (char c : trimStr(termIn)) term += (char)tolower((unsigned char)c);
    return query("SELECT t.tribe_id, t.name, t.tag, t.recruiting, t.appending, COUNT(m.user_id) AS member_count "
                 "FROM tribes AS t LEFT JOIN memberships AS m USING (tribe_id) "
                 "WHERE instr(lower(t.name), ?) > 0 OR instr(lower(t.tag), ?) > 0 GROUP BY t.tribe_id "
                 "ORDER BY lower(t.name), t.tribe_id LIMIT ?",
                 {term, term, (int64_t)clampLimit(limit)});
}

std::vector<SqlRow> CommunityStore::listTribeMembers(const std::string& name, int limit) {
    return query("SELECT p.user_id, p.username, p.display_name, m.access, m.title, m.joined_at FROM memberships AS m "
                 "JOIN tribes AS t USING (tribe_id) JOIN profiles AS p USING (user_id) WHERE t.name = ? COLLATE NOCASE "
                 "ORDER BY m.access DESC, lower(p.display_name) LIMIT ?",
                 {name, (int64_t)clampLimit(limit)});
}

std::vector<SqlRow> CommunityStore::listProfileTribes(const std::string& username, int limit) {
    return query("SELECT t.tribe_id, t.name, t.tag, t.appending, m.access, m.title, m.joined_at FROM memberships AS m "
                 "JOIN tribes AS t USING (tribe_id) JOIN profiles AS p USING (user_id) WHERE p.username = ? COLLATE NOCASE "
                 "ORDER BY m.access DESC, lower(t.name) LIMIT ?",
                 {username, (int64_t)clampLimit(limit)});
}

std::optional<SqlRow> CommunityStore::membership(const std::string& tribe, const std::string& username) {
    auto rows = query("SELECT m.* FROM memberships AS m JOIN tribes AS t USING (tribe_id) JOIN profiles AS p USING (user_id) "
                      "WHERE t.name = ? COLLATE NOCASE AND p.username = ? COLLATE NOCASE",
                      {tribe, username});
    if (rows.empty()) return std::nullopt;
    return rows[0];
}

std::optional<SqlRow> CommunityStore::updateMembership(const std::string& tribe, const std::string& username, const std::string* title,
                                                       const int* access) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    auto m = membership(tribe, username);
    if (!m) throw WonError("Tribe membership not found");
    std::string assignments;
    std::vector<SqlValue> binds;
    if (title) { assignments += "title = ?"; binds.push_back(*title); }
    if (access) { assignments += std::string(assignments.empty() ? "" : ", ") + "access = ?"; binds.push_back((int64_t)*access); }
    if (!assignments.empty()) {
        binds.push_back((*m)["tribe_id"]);
        binds.push_back((*m)["user_id"]);
        run("UPDATE memberships SET " + assignments + " WHERE tribe_id = ? AND user_id = ?", binds);
    }
    return membership(tribe, username);
}

bool CommunityStore::removeMembership(const std::string& tribe, const std::string& username) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    auto m = membership(tribe, username);
    if (!m) return false;
    run("DELETE FROM memberships WHERE tribe_id = ? AND user_id = ?", {(*m)["tribe_id"], (*m)["user_id"]});
    return true;
}

void CommunityStore::invite(const std::string& tribeName, const std::string& username, int64_t userId, const std::string* inviter,
                            int64_t inviterUserId) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    auto tribe = getTribe(tribeName);
    if (!tribe) throw WonError("Tribe not found");
    if (membership(tribeName, username)) throw WonError("Player is already a member of this tribe");
    Profile profile = ensureProfile(username, userId);
    std::optional<Profile> inviterProfile;
    if (inviter) inviterProfile = ensureProfile(*inviter, inviterUserId);
    SqlValue inviterId;
    if (inviterProfile) {
        inviterId = SqlValue(inviterProfile->userId);
    } else {
        auto founder = query("SELECT user_id FROM memberships WHERE tribe_id = ? AND access >= 4 ORDER BY access DESC, joined_at LIMIT 1",
                             {(*tribe)["tribe_id"]});
        if (!founder.empty()) inviterId = founder[0]["user_id"];
    }
    run("INSERT INTO invitations (tribe_id, user_id, inviter_id, status, created_at) VALUES (?, ?, ?, 'pending', ?) "
        "ON CONFLICT(tribe_id, user_id) DO UPDATE SET inviter_id=excluded.inviter_id, status='pending', created_at=excluded.created_at",
        {(*tribe)["tribe_id"], profile.userId, inviterId, nowSeconds()});
}

void CommunityStore::requestInvitation(const std::string& tribeName, const std::string& username, int64_t userId) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    auto tribe = getTribe(tribeName);
    if (!tribe) throw WonError("Tribe not found");
    Profile profile = ensureProfile(username, userId);
    if (membership(tribeName, username)) throw WonError("Already a member of this tribe");
    auto existing = query("SELECT status FROM invitations WHERE tribe_id = ? AND user_id = ?", {(*tribe)["tribe_id"], profile.userId});
    if (!existing.empty() && (existing[0]["status"].asString() == "pending" || existing[0]["status"].asString() == "requested"))
        throw WonError("An invitation or request already exists");
    run("INSERT INTO invitations (tribe_id, user_id, status, created_at) VALUES (?, ?, 'requested', ?) "
        "ON CONFLICT(tribe_id, user_id) DO UPDATE SET status='requested', created_at=excluded.created_at",
        {(*tribe)["tribe_id"], profile.userId, nowSeconds()});
}

std::string CommunityStore::respondToInvite(const std::string& action, const std::string& tribeName, const std::string& username,
                                            int64_t userId, const std::vector<std::string>& expected) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    auto tribe = getTribe(tribeName);
    if (!tribe) throw WonError("Tribe not found");
    Profile profile = ensureProfile(username, userId);
    std::string clause = "status IN (";
    std::vector<SqlValue> binds = {(*tribe)["tribe_id"], profile.userId};
    for (size_t i = 0; i < expected.size(); ++i) {
        clause += i ? ",?" : "?";
        binds.push_back(expected[i]);
    }
    clause += ")";
    auto invitation = query("SELECT invite_id FROM invitations WHERE tribe_id = ? AND user_id = ? AND " + clause, binds);
    if (invitation.empty()) throw WonError("Tribe invitation not found");
    std::string status;
    if (action == "accept") {
        run("INSERT OR IGNORE INTO memberships (tribe_id, user_id, access, title, joined_at) VALUES (?, ?, 1, 'Member', ?)",
            {(*tribe)["tribe_id"], profile.userId, nowSeconds()});
        status = "accepted";
    } else if (action == "reject") {
        status = "rejected";
    } else if (action == "cancel") {
        status = "cancelled";
    } else {
        throw WonError("Unknown tribe invitation action");
    }
    run("UPDATE invitations SET status=? WHERE invite_id=?", {status, invitation[0]["invite_id"]});
    return status;
}

std::vector<SqlRow> CommunityStore::listInvitations(const std::string& tribe) {
    return query("SELECT i.invite_id, i.created_at, i.status, invited.username AS invited_name, invited.user_id AS invited_id, "
                 "invited.tag AS invited_tag, invited.appending AS invited_appending, inviter.username AS inviter_name, "
                 "inviter.user_id AS inviter_id, inviter.tag AS inviter_tag, inviter.appending AS inviter_appending "
                 "FROM invitations AS i JOIN tribes AS t ON t.tribe_id = i.tribe_id "
                 "JOIN profiles AS invited ON invited.user_id = i.user_id "
                 "LEFT JOIN profiles AS inviter ON inviter.user_id = COALESCE(i.inviter_id, "
                 "(SELECT fm.user_id FROM memberships AS fm WHERE fm.tribe_id = t.tribe_id AND fm.access >= 4 "
                 "ORDER BY fm.access DESC, fm.joined_at LIMIT 1)) "
                 "WHERE t.name = ? COLLATE NOCASE AND i.status IN ('pending', 'requested') ORDER BY i.created_at, i.invite_id",
                 {tribe});
}

// ---------------- forums ----------------

static int64_t nextForumUpdate(CommunityStore& s) {
    int64_t id = 0;
    s.run("INSERT INTO forum_update_sequence DEFAULT VALUES", {}, &id);
    return id;
}

std::vector<SqlRow> CommunityStore::forumList(const std::string* username) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    auto rows = query("SELECT forum_id, name, flags, tribe_id FROM forums ORDER BY forum_id");
    if (username) {
        auto tribes = query("SELECT -t.tribe_id AS forum_id, t.name, 1 AS flags, t.tribe_id FROM memberships AS m "
                            "JOIN profiles AS p ON p.user_id = m.user_id JOIN tribes AS t ON t.tribe_id = m.tribe_id "
                            "WHERE p.username = ? COLLATE NOCASE ORDER BY lower(t.name)",
                            {*username});
        rows.insert(rows.end(), tribes.begin(), tribes.end());
    }
    return rows;
}

SqlRow CommunityStore::ensureForum(int64_t forumId) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    if (forumId < 0) {
        auto tribe = tribeById(-forumId);
        if (!tribe) throw WonError("Tribe forum not found");
        run("INSERT OR IGNORE INTO forums (forum_id, name, flags, tribe_id) VALUES (?, ?, 1, ?)",
            {forumId, (*tribe)["name"], (*tribe)["tribe_id"]});
    }
    auto rows = query("SELECT forum_id, name, flags, tribe_id FROM forums WHERE forum_id = ?", {forumId});
    if (rows.empty()) throw WonError("Forum not found");
    return rows[0];
}

CommunityStore::PostIds CommunityStore::createForumPost(int64_t forumId, int64_t topicId, int64_t parentId, const std::string& author,
                                                        int64_t authorUserId, const std::string& subjectIn, const std::string& body) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    ensureForum(forumId);
    Profile profile = ensureProfile(author, authorUserId);
    const int64_t now = nowSeconds();
    const std::string subject = trimStr(subjectIn);
    if (subject.empty()) throw WonError("Forum subject cannot be empty");
    PostIds ids;
    auto newTopic = [&] {
        if (query("SELECT forum_id FROM forums WHERE forum_id = ?", {forumId}).empty()) throw WonError("Forum not found");
        const int64_t update = nextForumUpdate(*this);
        int64_t topic = 0, post = 0;
        run("INSERT INTO forum_topics (forum_id, subject, author_id, created_at, updated_at, update_id) VALUES (?, ?, ?, ?, ?, ?)",
            {forumId, subject, profile.userId, now, now, update}, &topic);
        run("INSERT INTO forum_posts (topic_id, parent_id, author_id, subject, body, created_at, updated_at, update_id) "
            "VALUES (?, 0, ?, ?, ?, ?, ?, ?)",
            {topic, profile.userId, subject, body, now, now, update}, &post);
        ids = {topic, post};
    };
    run("BEGIN");
    try {
        if (topicId) {
            auto topic = query("SELECT topic_id, forum_id, locked FROM forum_topics WHERE topic_id = ? AND is_deleted = 0", {topicId});
            if (topic.empty() && !parentId) topicId = 0;
            else if (topic.empty() || topic[0]["forum_id"].asInt() != forumId) throw WonError("Forum topic not found");
            if (topicId && topic[0]["locked"].asInt()) throw WonError("Forum topic is locked");
            if (topicId && parentId &&
                query("SELECT post_id FROM forum_posts WHERE post_id = ? AND topic_id = ? AND is_deleted = 0", {parentId, topicId}).empty())
                throw WonError("Parent forum post not found");
            if (topicId) {
                const int64_t update = nextForumUpdate(*this);
                int64_t post = 0;
                run("INSERT INTO forum_posts (topic_id, parent_id, author_id, subject, body, created_at, updated_at, update_id) "
                    "VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
                    {topicId, parentId, profile.userId, subject, body, now, now, update}, &post);
                run("UPDATE forum_topics SET updated_at = ?, update_id = ? WHERE topic_id = ?", {now, update, topicId});
                ids = {topicId, post};
            } else {
                newTopic();
            }
        } else {
            newTopic();
        }
        run("COMMIT");
    } catch (...) {
        run("ROLLBACK");
        throw;
    }
    return ids;
}

std::vector<SqlRow> CommunityStore::listForumTopics(int64_t forumId, int offset, int limit) {
    ensureForum(forumId);
    return query("SELECT t.topic_id, t.forum_id, t.subject, t.created_at, t.updated_at, t.update_id, t.is_deleted, t.locked, "
                 "p.username AS author_name, (SELECT COUNT(*) FROM forum_posts AS fp WHERE fp.topic_id = t.topic_id AND fp.is_deleted = 0) "
                 "AS post_count FROM forum_topics AS t JOIN profiles AS p ON p.user_id = t.author_id "
                 "WHERE t.forum_id = ? AND t.is_deleted = 0 ORDER BY t.update_id DESC, t.topic_id DESC LIMIT ? OFFSET ?",
                 {forumId, (int64_t)clampLimit(limit), (int64_t)std::max(0, offset)});
}

std::vector<SqlRow> CommunityStore::listForumPosts(int64_t topicId, int64_t afterUpdateId, int limit) {
    return query("SELECT fp.post_id, fp.topic_id, fp.parent_id, fp.subject, fp.body, fp.created_at, fp.updated_at, fp.update_id, "
                 "fp.is_deleted, p.username AS author_name, p.user_id AS author_id, p.tag AS author_tag, p.appending AS author_appending "
                 "FROM forum_posts AS fp JOIN profiles AS p ON p.user_id = fp.author_id "
                 "WHERE fp.topic_id = ? AND fp.update_id > ? ORDER BY fp.update_id, fp.post_id LIMIT ?",
                 {topicId, afterUpdateId, (int64_t)clampLimit(limit)});
}

std::optional<SqlRow> CommunityStore::forumForTopic(int64_t topicId) {
    auto rows = query("SELECT f.* FROM forums AS f JOIN forum_topics AS t USING (forum_id) WHERE t.topic_id = ?", {topicId});
    if (rows.empty()) return std::nullopt;
    return rows[0];
}

std::optional<SqlRow> CommunityStore::forumForPost(int64_t postId) {
    auto rows = query("SELECT f.* FROM forums AS f JOIN forum_topics AS t USING (forum_id) JOIN forum_posts AS p USING (topic_id) "
                      "WHERE p.post_id = ?",
                      {postId});
    if (rows.empty()) return std::nullopt;
    return rows[0];
}

void CommunityStore::setForumTopicLocked(int64_t topicId, bool locked, const std::string& reason) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const int64_t update = nextForumUpdate(*this);
    if (run("UPDATE forum_topics SET locked = ?, lock_reason = ?, updated_at = ?, update_id = ? WHERE topic_id = ? AND is_deleted = 0",
            {(int64_t)(locked ? 1 : 0), locked ? reason : std::string(), nowSeconds(), update, topicId}) == 0)
        throw WonError("Forum topic not found");
}

void CommunityStore::moveForumTopic(int64_t topicId, int64_t targetForumId) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    ensureForum(targetForumId);
    const int64_t update = nextForumUpdate(*this);
    if (run("UPDATE forum_topics SET forum_id = ?, updated_at = ?, update_id = ? WHERE topic_id = ? AND is_deleted = 0",
            {targetForumId, nowSeconds(), update, topicId}) == 0)
        throw WonError("Forum topic not found");
}

bool CommunityStore::deleteForumTopic(int64_t topicId) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const int64_t now = nowSeconds(), update = nextForumUpdate(*this);
    const int64_t changed = run("UPDATE forum_topics SET is_deleted = 1, updated_at = ?, update_id = ? WHERE topic_id = ? AND is_deleted = 0",
                                {now, update, topicId});
    if (changed) run("UPDATE forum_posts SET is_deleted = 1, updated_at = ?, update_id = ? WHERE topic_id = ?", {now, update, topicId});
    return changed > 0;
}

bool CommunityStore::editForumPost(int64_t postId, const std::string& author, const std::string& subject, const std::string& body) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const int64_t update = nextForumUpdate(*this);
    const int64_t changed = run("UPDATE forum_posts SET subject = ?, body = ?, updated_at = ?, update_id = ? WHERE post_id = ? AND "
                                "author_id = (SELECT user_id FROM profiles WHERE username = ? COLLATE NOCASE) AND is_deleted = 0",
                                {subject, body, nowSeconds(), update, postId, author});
    if (changed) {
        run("UPDATE forum_topics SET subject = ? WHERE topic_id = (SELECT topic_id FROM forum_posts WHERE post_id = ?) "
            "AND ? = (SELECT MIN(post_id) FROM forum_posts WHERE topic_id = forum_topics.topic_id)",
            {subject, postId, postId});
        run("UPDATE forum_topics SET updated_at = ?, update_id = ? WHERE topic_id = (SELECT topic_id FROM forum_posts WHERE post_id = ?)",
            {nowSeconds(), update, postId});
    }
    return changed > 0;
}

bool CommunityStore::deleteForumPost(int64_t postId, const std::string& author) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const int64_t update = nextForumUpdate(*this);
    const int64_t changed = run("UPDATE forum_posts SET is_deleted = 1, updated_at = ?, update_id = ? WHERE post_id = ? AND "
                                "author_id = (SELECT user_id FROM profiles WHERE username = ? COLLATE NOCASE) AND is_deleted = 0",
                                {nowSeconds(), update, postId, author});
    if (changed)
        run("UPDATE forum_topics SET updated_at = ?, update_id = ? WHERE topic_id = (SELECT topic_id FROM forum_posts WHERE post_id = ?)",
            {nowSeconds(), update, postId});
    return changed > 0;
}

std::optional<std::string> CommunityStore::tribesnextPicture(int64_t guid) {
    auto rows = query("SELECT graphic FROM tribesnext_pictures WHERE guid = ?", {guid});
    if (rows.empty()) return std::nullopt;
    return rows[0]["graphic"].asString();
}

void CommunityStore::setTribesnextPicture(int64_t guid, const std::string& graphic) {
    run("INSERT INTO tribesnext_pictures (guid, graphic, updated_at) VALUES (?, ?, ?) "
        "ON CONFLICT(guid) DO UPDATE SET graphic = excluded.graphic, updated_at = excluded.updated_at",
        {guid, graphic, nowSeconds()});
}

}  // namespace won
