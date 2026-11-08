// TribesNext account creation and recovery through a fake account server: no network, and nothing is ever
// registered with the real TribesNext (accounts there cannot be deleted; try creation by hand).
#include "won/hash.h"
#include "won/tribesnext.h"
#include "won/won_accounts.h"
#include "won/won_emulator.h"

#include <cstdio>
#include <sys/stat.h>
#include <unistd.h>

using namespace won;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

static std::vector<std::string> tabs(const std::string& s) {
    std::vector<std::string> out;
    size_t p = 0;
    for (;;) {
        size_t t = s.find('\t', p);
        out.push_back(s.substr(p, t == std::string::npos ? std::string::npos : t - p));
        if (t == std::string::npos) return out;
        p = t + 1;
    }
}

// An account server that checks what T2CSRI sends: NAME availability, SIGN signature and RECOVER proof.
struct FakeServer {
    std::string takenName = "Taken";
    std::string user, password, certificate, encrypted;  // the one registered account
    int exchanges = 0, signs = 0;
    std::string refuseSign;  // answer SIGN with this status word instead
    std::string operator()(const std::string& payload) {
        ++exchanges;
        const auto f = tabs(payload.substr(0, payload.find('\n')));
        if (f[0] == "NAME") return f[1] == takenName ? "TAKEN" : "SUCCESS";
        if (f[0] == "SIGN") {
            ++signs;
            if (!refuseSign.empty()) return refuseSign;
            const std::string signedFields = f[1] + "\t" + f[2] + "\t" + f[3] + "\t" + f[4] + "\t" + f[5];
            const BigInt n = BigInt::fromHex(f[3]);
            BigInt recovered = BigInt::powMod(BigInt::fromHex(f[6]), BigInt(3), n);
            if (recovered != BigInt::fromHex(sha1Hex(signedFields)) % n) return "SIGNERROR";
            user = f[1];
            encrypted = f[4];
            certificate = f[1] + "\t4100\t3\t" + f[3] + "\t1";
            return certificate;
        }
        if (f[0] == "RECOVER") {
            const Bytes want = recoveryRequest(f[1], password, atoll(f[2].c_str()));
            if (f[1] != user) return "NOTFOUND";
            if (std::string(want.begin(), want.end()) != payload) return "INVALIDPASSWORD";
            return "CERT:" + certificate + "\nEXP:" + encrypted + "\n";
        }
        return "";
    }
};

int main() {
    char tmpl[] = "/tmp/torch-tn-acct-XXXXXX";
    CHECK(mkdtemp(tmpl));
    const std::string dir = tmpl, pub = dir + "/public.store", priv = dir + "/private.store";

    // Field validation.
    CHECK(([] { try { validateNewAccountFields("abc", "secret1"); } catch (const WonError&) { return true; } return false; })());
    CHECK(([] { try { validateNewAccountFields("abcd", "short"); } catch (const WonError&) { return true; } return false; })());
    CHECK(([] { try { validateNewAccountFields("ab cd", "secret1"); } catch (const WonError&) { return true; } return false; })());
    validateNewAccountFields("Valid_Name", "secret pass");

    // Key generation: right size, e = 3, d inverts it.
    AccountKey key = generateAccountKey(512);
    CHECK(key.modulus.bitLength() == 512);
    CHECK(BigInt::powMod(BigInt::powMod(BigInt(2), BigInt(3), key.modulus), key.privateExponent, key.modulus) == BigInt(2));
    bool bad = false;
    try { generateAccountKey(400); } catch (const WonError&) { bad = true; }
    CHECK(bad);

    // Creation through the fake server installs a store pair that unlocks.
    FakeServer server;
    server.password = "hunter22";
    AccountServerExchange exchange = [&](const std::string& p) { return server(p); };
    AccountCredentials made = createAccount("NewPlayer", "hunter22", pub, priv, exchange, 512);
    CHECK(made.certificate.guid == 4100 && made.certificate.username == "NewPlayer");
    CHECK(server.signs == 1);
    AccountCredentials again = unlockAccount(pub, priv, "newplayer", "hunter22");
    CHECK(again.privateExponent == made.privateExponent);
    CHECK(verifyPrivateStorePassword(priv, "NewPlayer", "wrong-pass") == StoreCheck::Invalid);

    // Already installed locally: refused before the server is asked.
    int before = server.exchanges;
    bool refused = false;
    try { createAccount("NewPlayer", "hunter22", pub, priv, exchange, 512); } catch (const WonError&) { refused = true; }
    CHECK(refused && server.exchanges == before);

    // The server's refusals carry their status words.
    std::string code;
    try { createAccount("Taken", "hunter22", pub, priv, exchange, 512); } catch (const AccountServerError& e) { code = e.code; }
    CHECK(code == "TAKEN");
    server.refuseSign = "REJECTED";
    code.clear();
    try { createAccount("Another", "hunter22", pub, priv, exchange, 512); } catch (const AccountServerError& e) { code = e.code; }
    CHECK(code == "REJECTED" && !privateStoreContains(priv, "Another"));
    server.refuseSign.clear();

    // Recovery into empty stores.
    const std::string dir2 = dir + "/second";
    CHECK(mkdir(dir2.c_str(), 0700) == 0);
    AccountCredentials recovered = recoverAccount("NewPlayer", "hunter22", dir2 + "/public.store", dir2 + "/private.store", exchange);
    CHECK(recovered.privateExponent == made.privateExponent);
    bool wrong = false;
    try { recoverAccount("NewPlayer", "bad-password", dir + "/x.pub", dir + "/x.priv", exchange); } catch (const WonError& e) { wrong = std::string(e.what()) == "INVALIDPASSWORD"; }
    CHECK(wrong);

    // The emulator: a login for an account missing here recovers it (once per failing name+password), and the
    // stock Create Account dialog creates through the account server when TribesNext is the first auth backend.
    const std::string dir3 = dir + "/third";
    CHECK(mkdir(dir3.c_str(), 0700) == 0);
    EmulatorConfig cfg;
    cfg.passwordIterations = cfg.minVerifyIterations = 1000;
    cfg.backends = parseBackends(R"([{"kind":"tribesnext","auth":true,"master":false,"irc":false}])");
    cfg.tribesnextStoreDirs = {dir3};
    cfg.refreshTribesnext = true;
    cfg.cdKeyPolicy = CdKeyPolicy::Off;
    cfg.accountServer = exchange;
    Emulator emu(cfg);
    emu.addBackend(std::make_shared<TribesNextAccounts>(cfg.tribesnextStoreDirs));

    int calls = server.exchanges;
    AuthResult miss = emu.authenticate("NewPlayer", "bad-password", true);
    CHECK(miss.outcome != AuthOutcome::Valid && server.exchanges == calls + 1);
    miss = emu.authenticate("NewPlayer", "bad-password", true);  // recently failed: the server is not asked again
    CHECK(miss.outcome != AuthOutcome::Valid && server.exchanges == calls + 1);
    AuthResult ok = emu.authenticate("NewPlayer", "hunter22", true);
    CHECK(ok.outcome == AuthOutcome::Valid && ok.provider == "tribesnext" && ok.userId == 4100);
    CHECK(privateStoreContains(dir3 + "/private.store", "NewPlayer"));
    // Another machine never triggers a recovery.
    calls = server.exchanges;
    CHECK(emu.authenticate("Elsewhere", "hunter22", false).outcome != AuthOutcome::Valid && server.exchanges == calls);

    StockAccountFields f;
    f.login = "FRESHONE";
    f.warrior = "FreshOne";
    f.password = "pass-word";
    f.email = "a@example.invalid";
    auto result = emu.createStockAccount(f, true);
    CHECK(result.first == 0);
    CHECK(privateStoreContains(dir3 + "/private.store", "FreshOne"));
    result = emu.createStockAccount(f, true);
    CHECK(result.first == kDbUserExists);
    f.login = f.warrior = "Taken";
    CHECK(emu.createStockAccount(f, true).first == kDbUserExists);
    f.login = f.warrior = "Other_One";
    result = emu.createStockAccount(f, false);  // TribesNext keys are only for this machine
    CHECK(result.first == kDbShowText);
    printf("won tribesnext account ok\n");
    return 0;
}
