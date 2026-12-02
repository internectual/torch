#include "won/credential_store.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;
using won::CredentialStore;

static std::string slurp(const fs::path& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static mode_t modeOf(const fs::path& path) {
    struct stat st {};
    assert(stat(path.c_str(), &st) == 0);
    return st.st_mode & 07777;
}

int main() {
    const fs::path root = fs::temp_directory_path() / ("torch-credential-test-" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root);

    // Names and passwords that cannot be keys or secrets.
    assert(CredentialStore::validUser("LouCypher"));
    assert(!CredentialStore::validUser(""));
    assert(!CredentialStore::validUser("a\tb"));
    assert(!CredentialStore::validUser("a\nb"));
    assert(!CredentialStore::validUser(std::string(65, 'x')));
    assert(CredentialStore::validPassword("p@ss word"));
    assert(!CredentialStore::validPassword(""));
    assert(!CredentialStore::validPassword(std::string("a\0b", 3)));

    // File fallback (no keyring): round trip, overwrite, case folding, several accounts.
    {
        const fs::path dir = root / "file" / "nested";
        CredentialStore store(dir.string(), "");
        assert(!store.load("LouCypher"));
        std::string where;
        assert(store.save("LouCypher", "hunter2", &where));
        assert(where == "file");
        assert(modeOf(dir) == 0700);
        assert(modeOf(dir / "credentials") == 0600);
        assert(store.load("LouCypher").value() == "hunter2");
        assert(store.load("loucypher").value() == "hunter2");  // account names are not case-sensitive
        assert(!store.load("someoneelse"));
        // Tabs, quotes, spaces and non-ASCII survive.
        const std::string odd = "p\tq \"x\" \xc3\xa9\xe2\x82\xac=";
        assert(store.save("Other", odd));
        assert(store.load("Other").value() == odd);
        assert(store.load("LouCypher").value() == "hunter2");
        assert(store.save("LOUCYPHER", "newpass"));  // overwrites the same account
        assert(store.load("LouCypher").value() == "newpass");
        // The stored text is not the plain password.
        assert(slurp(dir / "credentials").find("newpass") == std::string::npos);
        store.forget("loucypher");
        assert(!store.load("LouCypher"));
        assert(store.load("Other").value() == odd);
        store.forget("Other");
        assert(!fs::exists(dir / "credentials"));
        // Bad input is refused and writes nothing.
        assert(!store.save("a\tb", "x"));
        assert(!store.save("ok", ""));
        assert(!fs::exists(dir / "credentials"));
    }

    // A loosened file is tightened before use.
    {
        const fs::path dir = root / "loose";
        CredentialStore store(dir.string(), "");
        assert(store.save("a", "b"));
        chmod((dir / "credentials").c_str(), 0644);
        assert(store.load("a").value() == "b");
        assert(modeOf(dir / "credentials") == 0600);
    }

    // No keyring and no directory: nothing can be saved, and it says so.
    {
        CredentialStore store("", "");
        assert(!store.save("a", "b"));
        assert(!store.load("a"));
    }

    // Keyring path with a stand-in secret-tool that records how it was called.
    {
        setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent", 1);
        const fs::path bin = root / "bin", log = root / "tool.log", vault = root / "vault";
        fs::create_directories(bin);
        fs::create_directories(vault);
        {
            std::ofstream tool(bin / "fake-secret-tool");
            tool << "#!/bin/sh\n"
                    "echo \"$@\" >> '" << log.string() << "'\n"
                    "action=$1; shift\n"
                    "account=''\n"
                    "while [ $# -gt 0 ]; do [ \"$1\" = account ] && account=$2; shift; done\n"
                    "case $action in\n"
                    "  store) cat > '" << vault.string() << "'/$account ;;\n"
                    "  lookup) [ -f '" << vault.string() << "'/$account ] || exit 1; cat '" << vault.string() << "'/$account ;;\n"
                    "  clear) rm -f '" << vault.string() << "'/$account ;;\n"
                    "esac\n";
        }
        chmod((bin / "fake-secret-tool").c_str(), 0755);
        const fs::path dir = root / "keyring-files";
        CredentialStore store(dir.string(), (bin / "fake-secret-tool").string());
        std::string where;
        assert(store.save("LouCypher", "s3cret pass", &where));
        assert(where == "keyring");
        assert(!fs::exists(dir / "credentials"));          // nothing on disk
        assert(slurp(vault / "loucypher") == "s3cret pass");  // the password arrived on stdin, unchanged
        assert(slurp(log).find("s3cret") == std::string::npos);  // and never as an argument
        assert(slurp(log).find("store") != std::string::npos);
        assert(store.load("LouCypher").value() == "s3cret pass");
        // An older file copy is removed when the keyring takes over.
        {
            CredentialStore filesOnly(dir.string(), "");
            assert(filesOnly.save("loucypher", "old"));
            assert(fs::exists(dir / "credentials"));
        }
        assert(store.save("LouCypher", "s3cret pass", &where) && where == "keyring");
        assert(!fs::exists(dir / "credentials"));
        store.forget("LouCypher");
        assert(!fs::exists(vault / "loucypher"));
        assert(!store.load("LouCypher"));
        // A keyring that fails (secret-tool exits 1 on every call) falls back to the file.
        {
            std::ofstream tool(bin / "broken-tool");
            tool << "#!/bin/sh\ncat >/dev/null\nexit 1\n";
        }
        chmod((bin / "broken-tool").c_str(), 0755);
        CredentialStore broken(dir.string(), (bin / "broken-tool").string());
        assert(broken.save("x", "y", &where) && where == "file");
        assert(broken.load("x").value() == "y");
        // A missing helper behaves the same way.
        CredentialStore missing(dir.string(), (bin / "does-not-exist").string());
        assert(missing.save("m", "n", &where) && where == "file");
        assert(missing.load("m").value() == "n");
        // No session bus: the helper is not even tried.
        unsetenv("DBUS_SESSION_BUS_ADDRESS");
        unsetenv("XDG_RUNTIME_DIR");
        const std::string logBefore = slurp(log);
        CredentialStore noBus(dir.string(), (bin / "fake-secret-tool").string());
        assert(noBus.save("nb", "pw", &where) && where == "file");
        assert(slurp(log) == logBefore);
    }

    fs::remove_all(root);
    std::cout << "credential store test passed\n";
    return 0;
}
