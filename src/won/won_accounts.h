#pragma once
// Authentication backends (wonemu.py `auth_order`): each backend checks a
// login name and password and supplies the identity the Auth1 reply carries.
// `native` is the emulator's own account store; `tribesnext` (private.store)
// is added in a later phase behind the same interface.
#include "won/community_store.h"
#include "won/tribesnext.h"
#include "won/won_crypto.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace won {

enum class AuthOutcome { Valid, AccountMissing, Invalid };

struct AuthResult {
    AuthOutcome outcome = AuthOutcome::AccountMissing;
    std::string canonicalName;  // the name the account was registered with
    uint32_t userId = 0;        // 0: derive from the name
    std::vector<AuthTribe> tribes;
    std::string provider;       // "local", "tribesnext", "server"
    // A TribesNext login keeps the unlocked account key: the robot API acts with it.
    std::shared_ptr<AccountCredentials> credentials;
};

class AccountBackend {
public:
    virtual ~AccountBackend() = default;
    virtual const char* kind() const = 0;
    // `fromThisMachine`: the peer is loopback/this host (TribesNext keys never
    // serve another machine's login).
    virtual AuthResult authenticate(const std::string& username, const std::string& password,
                                    bool fromThisMachine) = 0;
};

// The emulator's own accounts, kept in the community store (PBKDF2 password
// hashes, as t2launch does) so they persist across runs.
class NativeAccounts : public AccountBackend {
public:
    explicit NativeAccounts(std::shared_ptr<CommunityStore> store) : store_(std::move(store)) {}
    const char* kind() const override { return "native"; }
    AuthResult authenticate(const std::string& username, const std::string& password,
                            bool fromThisMachine) override;
    // Returns false if the name is taken (case-insensitive) or invalid.
    bool createAccount(const std::string& username, const std::string& password);
    bool exists(const std::string& username) const { return store_->localAccountExists(username); }
    // Torch convenience (wonemu's "reserve a local account; the first login
    // enrolls the password"): an unknown name logs in and is created.
    void setAutoEnroll(bool on) { autoEnroll_ = on; }
    CommunityStore& store() { return *store_; }

private:
    std::shared_ptr<CommunityStore> store_;
    bool autoEnroll_ = false;
};

// TribesNext accounts from the installed public.store / private.store pair: the
// password is checked against the encrypted key (as t2launch does), the account's
// GUID is its certificate's. Only this machine's logins are served, since the
// keys are installed for, and used by, this machine.
class TribesNextAccounts : public AccountBackend {
public:
    explicit TribesNextAccounts(std::vector<std::string> storeDirs) : dirs_(std::move(storeDirs)) {}
    const char* kind() const override { return "tribesnext"; }
    AuthResult authenticate(const std::string& username, const std::string& password,
                            bool fromThisMachine) override;

private:
    std::vector<std::string> dirs_;
};

}  // namespace won
