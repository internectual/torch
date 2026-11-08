#pragma once
// WON public-key encoding, NR/MD5 signatures, ElGamal, Auth1 replies, IRC
// auth tokens and CryptTransform. C++ port of t2launch's woncrypto.py (synced
// with t2launch 6cf4fea); each function names its Python counterpart. See
// src/won/PORTING.md.
#include "won/bignum.h"
#include "won/bytes.h"

#include <ctime>
#include <optional>
#include <string>
#include <vector>

namespace won {

// A DSA-style group (p, q, g) with public y and, for private keys, x.
struct DsaKey {
    BigInt p, q, g, y, x;
    bool hasPrivate() const { return !x.isZero(); }
};

struct Group {
    BigInt p, q, g;
};

// LOCAL_AUTH_PARAMETERS: the 128-bit-q group used for the auth key by default.
Group localAuthGroup();

// make_key: fresh key in `group`.
DsaKey makeKey(const Group& group);

struct Keys {
    DsaKey root, auth;
};

// ---- DER (der_integer / public_key / private_key / read_der_public) ----
Bytes derLength(size_t length);
Bytes derInteger(const BigInt& v);
Bytes publicKeyDer(const DsaKey& k);
Bytes privateKeyDer(const DsaKey& k);
Bytes privateKeyComponents(const DsaKey& k);  // Auth1 ClientPrivateKey block
DsaKey readDerPublic(const Bytes& der);       // p, q, g, y only

// The 2048-bit root group embedded in a Loki #25034 game binary (tribes2.dynamic or
// tribes2d.dynamic), which a retail client verifies key blocks against. Throws WonError
// when the file is not such a binary.
Group verifierGroupFromElf(const std::string& path);

// ---- Key storage (provision()); keys.json is hex, same shape as t2launch ----
struct ProvisionOptions {
    // Root group: empty uses the compat group; otherwise e.g. the group from
    // the retail client's embedded verifier (parsed from a verifier.der).
    std::optional<Group> rootGroup;
    bool nativeAuthProfile = false;  // auth key in the root group instead of compat
};
Keys provisionKeys(const std::string& directory, const ProvisionOptions& opt = {});
// Reads keys.json only (no creation).
std::optional<Keys> loadKeys(const std::string& path);
void saveKeys(const std::string& path, const Keys& keys);

// ---- NR/MD5 signatures (_nr_digest / sign / verify) ----
BigInt nrDigest(const DsaKey& key, const Bytes& message);
Bytes sign(const DsaKey& key, const Bytes& message);
bool verify(const DsaKey& key, const Bytes& message, const Bytes& signature);

// key_block: signed auth public key valid for 24 h.
Bytes keyBlock(const Keys& keys, int64_t now);

// ---- AuthInfo / Auth1 reply ----
struct AuthTribe {
    uint32_t id = 0;
    std::string tag, name, title;  // Latin-1 bytes
    bool append = false;
    uint32_t rank = 0;
};
constexpr size_t kAuthInfoMaxTribes = 10, kAuthInfoMaxTag = 15, kAuthInfoMaxTribeName = 63,
                 kAuthInfoMaxTitle = 40, kAuthInfoMaxWarrior = 31;
Bytes t2AuthInfoBlob(const std::string& warrior, const std::vector<AuthTribe>& tribes);

constexpr uint32_t kLocalUserIdBase = 1000000000u, kLocalUserIdLimit = 0x7fffffffu;
uint32_t localAuthUserId(const std::string& username);        // local_auth_user_id
uint32_t legacyLocalAuthUserId(const std::string& username);  // legacy_local_auth_user_id

Bytes auth1CertificateFor(const DsaKey& authKey, const DsaKey& clientKey, uint32_t userId, int64_t now,
                          int64_t expires, uint32_t communityId = 1, uint32_t trustLevel = 1);

struct Auth1Reply {
    Bytes reply;
    DsaKey clientKey;
};
// auth1_login_reply. userId 0 selects localAuthUserId(username).
Auth1Reply auth1LoginReply(const Keys& keys, const Bytes& sessionKey, const std::string& username,
                           int64_t now, const DsaKey* clientKey = nullptr, uint32_t userId = 0,
                           const std::vector<AuthTribe>& tribes = {});

struct Auth1Material {
    DsaKey clientKey;
    Bytes auth2Certificate;
};
Auth1Material auth1LoginMaterial(const Bytes& reply);

// ---- ElGamal ----
Bytes decryptElgamal(const DsaKey& key, const Bytes& ciphertext);
Bytes encryptElgamalChallenge(const DsaKey& key, const Bytes& plaintext);
Bytes decryptElgamalChallengeChunks(const DsaKey& key, const Bytes& ciphertext);

// ---- Blowfish / CryptTransform ----
Bytes decryptBlowfishCbc(const Bytes& key, const Bytes& ciphertext);
Bytes decryptWonCryptTransform(const Bytes& key, const Bytes& ciphertext);
Bytes encryptWonCryptTransform(const Bytes& key, const Bytes& plaintext);
struct LoginData {
    Bytes sessionKey, data;
};
LoginData decryptWonLoginData(const DsaKey& authKey, const Bytes& encryptedKey, const Bytes& encryptedData);

// ---- IRC auth tokens ----
std::string encodeWonToken(const Bytes& data);
Bytes decodeWonToken(const std::string& token);
struct IrcToken {
    uint32_t subtype = 0;
    Bytes payload;
};
IrcToken parseWonIrcToken(const std::string& token);
struct IrcChallenge {
    Bytes encryptedChallenge, context;
};
IrcChallenge parseWonIrcChallenge(const std::string& token);
struct DecryptedIrcChallenge {
    Bytes challenge, challengeExtra, context;
};
DecryptedIrcChallenge decryptWonIrcChallenge(const std::string& token, const DsaKey& key);
Bytes decodeWonIrcCb34Proof(const std::string& token, const DsaKey& key);
bool verifyWonIrcCb34(const std::string& token, const DsaKey& clientKey, const Bytes& sessionKey);
std::optional<Bytes> extractWonIrcCb34Response(const std::string& token, const DsaKey& key,
                                               const Bytes& expectedChallenge);
Bytes wonPeerChallenge(const DsaKey& clientKey, const Bytes& challenge, const Bytes& certificate);
Bytes wonPeerComplete(const DsaKey& clientKey, const Bytes& secret);
Bytes wonPeerResponseSecret(const Bytes& message, const DsaKey& serverKey, const Bytes& challenge);
constexpr uint8_t kWonPeerEncrypted = 0x0C;
struct PeerMessage {
    uint32_t sessionId = 0, sequence = 0;
    Bytes message;
};
PeerMessage decryptWonPeerMessage(const Bytes& key, const Bytes& payload);
Bytes encryptWonPeerMessage(const Bytes& key, uint32_t sessionId, uint32_t sequence, const Bytes& message);
std::string buildWonIrcCb33(const Bytes& reply, const Bytes& challenge);
std::string buildWonIrcCb35(const Bytes& reply, const Bytes& sessionKey);

}  // namespace won
