#include "won/credential_store.h"
#include "platform/windows_compat.h"
#include <wincred.h>

namespace won {
namespace {
std::string accountTarget(std::string user) {
    for (char& c : user) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    static constexpr char hex[] = "0123456789abcdef";
    std::string target = "Torch/Tribes2/";
    for (unsigned char c : user) { target += hex[c >> 4]; target += hex[c & 15]; }
    return target;
}
}
CredentialStore::CredentialStore(std::string dir, std::string tool)
    : fileDir_(std::move(dir)), secretTool_(std::move(tool)) {}
CredentialStore& CredentialStore::instance() {
    static CredentialStore store("", "windows-credentials");
    return store;
}
bool CredentialStore::validUser(const std::string& user) {
    return !user.empty() && user.size() <= 64 && user.find_first_of(std::string("\t\r\n\0", 4)) == std::string::npos;
}
bool CredentialStore::validPassword(const std::string& password) {
    return !password.empty() && password.size() <= 1024 && password.find('\0') == std::string::npos;
}
bool CredentialStore::keyringUsable() const { return !secretTool_.empty(); }
bool CredentialStore::save(const std::string& user, const std::string& password, std::string* where) {
    if (!validUser(user) || !validPassword(password) || !keyringUsable()) return false;
    const std::string target = accountTarget(user);
    CREDENTIALA cred{};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = const_cast<char*>(target.c_str());
    cred.CredentialBlobSize = static_cast<DWORD>(password.size());
    cred.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<char*>(password.data()));
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    if (!CredWriteA(&cred, 0)) return false;
    if (where) *where = "keyring";
    return true;
}
std::optional<std::string> CredentialStore::load(const std::string& user) {
    if (!validUser(user) || !keyringUsable()) return std::nullopt;
    const std::string target = accountTarget(user);
    PCREDENTIALA cred = nullptr;
    if (!CredReadA(target.c_str(), CRED_TYPE_GENERIC, 0, &cred)) return std::nullopt;
    std::string password(reinterpret_cast<const char*>(cred->CredentialBlob), cred->CredentialBlobSize);
    CredFree(cred);
    return validPassword(password) ? std::optional<std::string>(std::move(password)) : std::nullopt;
}
void CredentialStore::forget(const std::string& user) {
    if (validUser(user) && keyringUsable()) CredDeleteA(accountTarget(user).c_str(), CRED_TYPE_GENERIC, 0);
}
}
