// Community store: accounts, profiles, account info, MOTD, news, persistence.
#include "won/community_store.h"

#include <cstdio>
#include <functional>
#include <unistd.h>

using namespace won;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

static bool throws(const std::function<void()>& f) {
    try { f(); } catch (const WonError&) { return true; }
    return false;
}

int main() {
    char dir[] = "/tmp/won_community_XXXXXX";
    CHECK(mkdtemp(dir));
    const std::string path = std::string(dir) + "/community.sqlite3";
    {
        CommunityStore s(path);
        s.setPasswordIterations(1000, 1000);

        // ---- accounts ----
        Profile a = s.createLocalAccount("Warrior One", 1000000005, "pw1");
        CHECK(a.username == "Warrior One" && a.userId == 1000000005 && a.graphic == kDefaultProfileGraphic);
        CHECK(throws([&] { s.createLocalAccount("warrior one", 1000000006, "x"); }));
        CHECK(throws([&] { s.createLocalAccount("", 1, "x"); }));
        CHECK(throws([&] { s.createLocalAccount("tab\tname", 1, "x"); }));
        CHECK(throws([&] { s.createLocalAccount("pwless", 1, ""); }));
        CHECK(s.localAccountExists("WARRIOR ONE") && s.localAccountName("warrior one") == "Warrior One");
        CHECK(s.localAccountUserId("warrior one") == 1000000005);
        CHECK(s.verifyLocalAccount("warrior one", "pw1") == PasswordCheck::Valid);
        CHECK(s.verifyLocalAccount("Warrior One", "nope") == PasswordCheck::Invalid);
        CHECK(s.verifyLocalAccount("Warrior One", "") == PasswordCheck::Invalid);
        CHECK(s.verifyLocalAccount("ghost", "pw") == PasswordCheck::AccountMissing);

        // GUID collision probes forward within the local range.
        Profile b = s.createLocalAccount("Two", 1000000005, "pw2");
        CHECK(b.userId == 1000000006);

        // Reserved accounts enroll the first password.
        s.reserveLocalAccount("Reserved", 1000000100);
        CHECK(throws([&] { s.reserveLocalAccount("reserved", 1000000101); }));
        bool enrolled = false;
        CHECK(s.verifyLocalAccount("Reserved", "first", &enrolled) == PasswordCheck::Valid && enrolled);
        CHECK(s.verifyLocalAccount("Reserved", "other") == PasswordCheck::Invalid);
        CHECK(s.verifyLocalAccount("Reserved", "first", &enrolled) == PasswordCheck::Valid && !enrolled);

        s.setLocalPassword("Two", "newpw");
        CHECK(s.verifyLocalAccount("Two", "newpw") == PasswordCheck::Valid);
        CHECK(throws([&] { s.setLocalPassword("ghost", "x"); }));
        CHECK(s.localAccountUsernames().size() == 3);

        // ---- profiles ----
        s.updateProfile("Warrior One", 0, {{"tag", "WO"}, {"appending", "1"}, {"description", "hi"}});
        Profile p = *s.getProfile("warrior one");
        CHECK(p.tag == "WO" && p.appending == 1 && p.description == "hi");
        CHECK(throws([&] { s.updateProfile("Warrior One", 0, {{"bogus", "x"}}); }));
        CHECK(s.getProfileByUserId(1000000005)->username == "Warrior One");
        CHECK(!s.getProfile("nobody"));
        Profile tn = s.ensureProfile("TribesNextGuy", 42);  // a non-local GUID is kept as given
        CHECK(tn.userId == 42);
        CHECK(throws([&] { s.ensureProfile("Other", 42); }));

        // ---- account info ----
        s.setAccountInfo("Warrior One", "local", "w@example.com", true);
        auto info = s.accountInfo("warrior one");
        CHECK(info && info->email == "w@example.com" && info->sendInfo);
        CHECK(s.usernamesForEmail("W@EXAMPLE.COM").size() == 1);
        CHECK(throws([&] { s.setAccountInfo("x", "local", std::string(300, 'a'), false); }));

        // ---- MOTD ----
        CHECK(!s.getMotd());
        s.setMotd("hello\r\nworld");
        CHECK(*s.getMotd() == "hello\nworld");
        CHECK(s.setMotd(std::string(2000, 'x')).size() == kMotdMaxCharacters);

        // ---- news ----
        int64_t id1 = s.postNews(105, "Warrior One", 0, "  First  ", "body1");
        int64_t id2 = s.postNews(105, "Two", 0, "Second", "body2");
        CHECK(throws([&] { s.postNews(7, "Two", 0, "bad", ""); }));
        CHECK(throws([&] { s.postNews(105, "Two", 0, "   ", ""); }));
        int64_t total = 0;
        auto news = s.listNews(105, 0, 10, &total);
        CHECK(total == 2 && news.size() == 2 && news[0].articleId == id2 && news[1].title == "First");
        CHECK(news[0].authorName == "Two");
        CHECK(s.listNews(105, 1, 10).size() == 1);
        CHECK(!s.editNews(id1, "Two", 105, "x", "y", false));      // not the author
        CHECK(s.editNews(id1, "Warrior One", 35500, "Edited", "b", false));
        CHECK(s.editNews(id1, "anyone", 35500, "EditedByEditor", "b", true));
        CHECK(s.listNews(105, 0, 10).size() == 1 && s.listNews(35500, 0, 10)[0].title == "EditedByEditor");
        CHECK(s.deleteNews(id2, "Two", false) && !s.deleteNews(id2, "Two", false));
        CHECK(s.listNews(105, 0, 10, &total).empty() && total == 0);
    }
    // Persistence: everything survives reopening the database file.
    {
        CommunityStore s(path);
        s.setPasswordIterations(1000, 1000);
        CHECK(s.verifyLocalAccount("warrior one", "pw1") == PasswordCheck::Valid);
        CHECK(s.verifyLocalAccount("Reserved", "first") == PasswordCheck::Valid);
        CHECK(s.getProfile("Warrior One")->tag == "WO");
        CHECK(s.getMotd()->size() == kMotdMaxCharacters);
    }
    // In-memory databases are private and independent.
    {
        CommunityStore m(":memory:");
        CHECK(m.localAccountUsernames().empty());
    }
    unlink(path.c_str());
    unlink((path + "-wal").c_str());
    unlink((path + "-shm").c_str());
    rmdir(dir);
    puts("won community ok");
    return 0;
}
