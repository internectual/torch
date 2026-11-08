#include "won/won_accounts.h"

#include "won/tribesnext.h"

namespace won {

AuthResult NativeAccounts::authenticate(const std::string& username, const std::string& password, bool) {
    AuthResult r;
    r.provider = "local";
    try {
        if (!store_->localAccountExists(username)) {
            if (!autoEnroll_ || username.empty() || !createAccount(username, password)) return r;
        }
        PasswordCheck check = store_->verifyLocalAccount(username, password);
        r.canonicalName = store_->localAccountName(username).value_or(username);
        auto id = store_->localAccountUserId(username);
        r.userId = id ? (uint32_t)*id : 0;
        r.outcome = check == PasswordCheck::Valid     ? AuthOutcome::Valid
                    : check == PasswordCheck::Invalid ? AuthOutcome::Invalid
                                                      : AuthOutcome::AccountMissing;
    } catch (const WonError&) {
        r.outcome = AuthOutcome::AccountMissing;
    }
    return r;
}

bool NativeAccounts::createAccount(const std::string& username, const std::string& password) {
    try {
        store_->createLocalAccount(username, localAuthUserId(username), password);
        return true;
    } catch (const WonError&) {
        return false;
    }
}

AuthResult TribesNextAccounts::authenticate(const std::string& username, const std::string& password,
                                            bool fromThisMachine) {
    AuthResult r;
    r.provider = "tribesnext";
    if (!fromThisMachine) return r;
    for (const std::string& dir : dirs_) {
        const std::string priv = dir + "/private.store", pub = dir + "/public.store";
        if (!privateStoreContains(priv, username)) continue;
        const StoreCheck check = verifyPrivateStorePassword(priv, username, password);
        if (check == StoreCheck::Invalid || check == StoreCheck::UnsupportedPassword) {
            r.outcome = AuthOutcome::Invalid;
            return r;
        }
        if (check != StoreCheck::Valid) continue;
        try {
            // The client uppercases the login name; the game shows the name the account was registered with.
            auto credentials = std::make_shared<AccountCredentials>(unlockAccount(pub, priv, username, password));
            const AccountCertificate& cert = credentials->certificate;
            r.credentials = credentials;
            r.canonicalName = cert.username;
            r.userId = (uint32_t)cert.guid;
            r.outcome = AuthOutcome::Valid;
            return r;
        } catch (const WonError&) {
            r.outcome = AuthOutcome::Invalid;
            return r;
        }
    }
    return r;  // not a TribesNext account installed here
}

}  // namespace won
