#pragma once
// TribesNext account support (port of t2launch tribesnext.py and the hook's
// T2CSRI natives): account certificates, the public.store / private.store
// pair, unlocking an account's RSA key, the T2CSRI challenge arithmetic and
// recovering an account from TribesNext's auth server.
//
// A certificate is "name\tguid\te\tn\tsignature" (hex numbers); the signature
// is the TribesNext root key's RSA signature (e = 3) over the SHA-1 of the first
// four fields. The private exponent sits in private.store as
// "name<TAB>nonce:hex", RC4-drop-2048 encrypted under SHA1(password + nonce).
#include "won/bignum.h"
#include "won/bytes.h"

#include <string>
#include <functional>
#include <vector>

namespace won {

constexpr size_t kMaxCertBytes = 20000, kMaxRsaHexChars = 2048;
extern const char* const kTribesNextAuthLookupUrl;  // https://www.tribesnext.com/auth
extern const char* const kTribesNextRootModulus;    // hex, public exponent 3

struct AccountCertificate {
    std::string username, wireText;
    uint64_t guid = 0;
    BigInt exponent, modulus, signature;
};

struct AccountCredentials {
    AccountCertificate certificate;
    BigInt privateExponent;
};

// Throws WonError for a malformed certificate.
AccountCertificate parseCertificate(const std::string& text);
// Verifies the root signature over the first four fields (hook_tn_verify_cert).
// `rootModulusHex` is the TribesNext root unless a test supplies its own.
bool verifyCertificate(const std::string& text, const std::string& rootModulusHex = kTribesNextRootModulus);

enum class StoreCheck { Valid, Invalid, AccountMissing, StoreMissing, UnsupportedPassword };
// The GUID the public store records for `username` (0 when absent or out of range).
uint32_t publicStoreGuid(const std::string& publicStore, const std::string& username);
StoreCheck verifyPrivateStorePassword(const std::string& privateStore, const std::string& username,
                                      const std::string& password);
bool privateStoreContains(const std::string& privateStore, const std::string& username);
std::vector<std::string> privateStoreUsernames(const std::string& privateStore);
// Throws WonError unless the account unlocks and its key matches its certificate.
AccountCredentials unlockAccount(const std::string& publicStore, const std::string& privateStore,
                                 const std::string& username, const std::string& password);
// Atomically adds or replaces one store entry (owner-only permissions).
void storeAccount(const std::string& path, const std::string& username, const std::string& value, bool keyed);

// ---- T2CSRI helpers (the hook_* natives) ----
std::string sha1Hex(const std::string& text);
std::string rand64Hex();                              // unpadded lowercase hex of 64 random bits
std::string ipv4Hex(const std::string& dotted);       // "" when not an IPv4 address
std::string hexIpv4(const std::string& hex8);         // "" when not 8 hex digits
// (base ^ exp) mod modulus, all hex; "" on bad input.
std::string rsaModExpHex(const std::string& base, const std::string& exp, const std::string& mod);
// Decrypts a server challenge with the account key; returns the plaintext hex.
std::string decryptChallengeHex(const AccountCredentials& credentials, const std::string& encryptedHex);
// decrypt_server_challenge: checks the client nonce echo and returns the server half.
std::string decryptServerChallenge(const AccountCredentials& credentials, const std::string& encryptedHex,
                                   const std::string& clientChallenge);

// ---- account server (RECOVER) ----
Bytes recoveryRequest(const std::string& username, const std::string& password, int64_t utcSeconds = 0);
// Parses the CERT:/EXP: reply; throws WonError (message NOTFOUND, INVALIDPASSWORD, ...) otherwise.
void parseRecoveryResponse(const std::string& response, const std::string& expectedUsername,
                           std::string& certificate, std::string& encryptedKey);
// Resolves the official auth endpoint through its HTTP lookup.
void discoverAuthServer(std::string& host, int& port, int timeoutMs = 10000);

// One request/response with the account server (the bytes sent, the bytes received). Replaceable so tests
// and the emulator's embedders never need the network.
using AccountServerExchange = std::function<std::string(const std::string& payload)>;
// The real exchange: connects to host:port (looked up when empty), sends, reads until the server pauses.
AccountServerExchange tcpAccountServer(const std::string& host = "", int port = 0, int timeoutMs = 15000);

// Recovers an existing account over the network, stores it and returns its credentials.
AccountCredentials recoverAccount(const std::string& username, const std::string& password,
                                  const std::string& publicStore, const std::string& privateStore,
                                  const std::string& host = "", int port = 0, int timeoutMs = 15000);
AccountCredentials recoverAccount(const std::string& username, const std::string& password,
                                  const std::string& publicStore, const std::string& privateStore,
                                  const AccountServerExchange& exchange);

// ---- account creation (the T2CSRI NAME / SIGN protocol) ----
// The account server refused a request; `code` is its status word (TAKEN, TOOSHORT, REJECTED, ...).
struct AccountServerError : WonError {
    AccountServerError(const std::string& message, std::string statusCode) : WonError(message), code(std::move(statusCode)) {}
    std::string code;
};
// Throws WonError unless the name is 4-16 and the password 6-255 printable ASCII characters.
void validateNewAccountFields(const std::string& username, const std::string& password);
struct AccountKey {
    int exponent = 3;
    BigInt modulus, privateExponent;
};
// An RSA key of exactly 512, 768 or 1024 bits with public exponent 3 (self-contained generation).
AccountKey generateAccountKey(int bits = 1024);
// "nonce:RC4-drop2048(SHA1(password+nonce), private exponent)" as private.store keeps it.
std::string privateStoreValue(const std::string& privateExponentHex, const std::string& password);
// Registers a NEW account with the account server and installs it. This creates a real, permanent
// account on the live TribesNext server, so only call it with a real username and password on purpose;
// the tests drive it through a fake `exchange`.
AccountCredentials createAccount(const std::string& username, const std::string& password, const std::string& publicStore,
                                 const std::string& privateStore, const AccountServerExchange& exchange, int keyBits = 1024);
AccountCredentials createAccount(const std::string& username, const std::string& password, const std::string& publicStore,
                                 const std::string& privateStore, const std::string& host = "", int port = 0,
                                 int keyBits = 1024, int timeoutMs = 15000);

}  // namespace won
