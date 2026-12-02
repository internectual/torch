// Remembered login passwords for the login dialog's REMEMBER PASSWORD box.
//
// The password goes to the desktop keyring (Secret Service) through `secret-tool` when one is
// usable; the password is passed on its standard input, never on a command line. Without a
// keyring it falls back to a file readable only by the user. That file is NOT encrypted: its
// protection is the file mode, so anyone who can read your home directory or backups can read it.
// Nothing here ever writes a password into game scripts, prefs or logs.
#pragma once

#include <optional>
#include <string>

namespace won {

class CredentialStore {
public:
    // fileDir holds the fallback file ("credentials"). secretTool is the helper program;
    // an empty name turns the keyring off.
    CredentialStore(std::string fileDir, std::string secretTool = "secret-tool");

    // The per-user store: $TORCH_CREDENTIALS_DIR or ~/.torch. TORCH_CREDENTIAL_KEYRING=0
    // turns the keyring off.
    static CredentialStore& instance();

    // Account names are used as lookup keys: no tabs, line breaks or NULs, at most 64 bytes.
    static bool validUser(const std::string& user);
    static bool validPassword(const std::string& password);

    // Returns false if the password could not be stored anywhere. `where` (optional) is set to
    // "keyring" or "file".
    bool save(const std::string& user, const std::string& password, std::string* where = nullptr);
    std::optional<std::string> load(const std::string& user);
    // Removes the remembered password from the keyring and the file.
    void forget(const std::string& user);

private:
    bool keyringUsable() const;
    bool fileSave(const std::string& user, const std::string& password);
    std::optional<std::string> fileLoad(const std::string& user);
    void fileForget(const std::string& user);

    std::string fileDir_;
    std::string secretTool_;
};

}  // namespace won
