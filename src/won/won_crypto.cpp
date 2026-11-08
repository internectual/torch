#include "won/won_crypto.h"

#include "won/blowfish.h"
#include "won/hash.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <sys/stat.h>

namespace won {

Group localAuthGroup() {
    return {BigInt::fromDecimal("280113052720621736320677874810934783027"),
            BigInt::fromDecimal("140056526360310868160338937405467391513"), BigInt(4)};
}

DsaKey makeKey(const Group& group) {
    DsaKey k;
    k.p = group.p;
    k.q = group.q;
    k.g = group.g;
    k.x = BigInt::randomBelow(k.q - BigInt(1)) + BigInt(1);
    k.y = BigInt::powMod(k.g, k.x, k.p);
    return k;
}

// ---------------- DER ----------------

Bytes derLength(size_t length) {
    if (length < 128) return {(uint8_t)length};
    Bytes data;
    for (size_t v = length; v; v >>= 8) data.insert(data.begin(), (uint8_t)v);
    data.insert(data.begin(), (uint8_t)(0x80 | data.size()));
    return data;
}

Bytes derInteger(const BigInt& v) {
    Bytes data = v.toBytesBE();
    if (data[0] & 0x80) data.insert(data.begin(), 0);
    Bytes out{0x02};
    putBytes(out, derLength(data.size()));
    putBytes(out, data);
    return out;
}

static Bytes derSequence(const std::vector<const BigInt*>& values) {
    Bytes body;
    for (const BigInt* v : values) putBytes(body, derInteger(*v));
    Bytes out{0x30};
    putBytes(out, derLength(body.size()));
    putBytes(out, body);
    return out;
}

Bytes publicKeyDer(const DsaKey& k) { return derSequence({&k.p, &k.q, &k.g, &k.y}); }
Bytes privateKeyDer(const DsaKey& k) { return derSequence({&k.p, &k.q, &k.g, &k.y, &k.x}); }

Bytes privateKeyComponents(const DsaKey& k) {
    Bytes out{0};
    for (const BigInt* v : {&k.p, &k.q, &k.g, &k.y, &k.x}) {
        Bytes raw = v->toBytesBE();
        out.push_back(0x02);
        putBytes(out, derLength(raw.size()));
        putBytes(out, raw);
    }
    return out;
}

DsaKey readDerPublic(const Bytes& data) {
    size_t offset = 0;
    auto item = [&](uint8_t tag) -> size_t {
        if (offset >= data.size() || data[offset] != tag) throw WonError("Unexpected DER tag");
        ++offset;
        if (offset >= data.size()) throw WonError("Truncated DER");
        size_t length = data[offset++];
        if (length & 0x80) {
            size_t count = length & 0x7f;
            if (count < 1 || count > 2) throw WonError("Unsupported DER length");
            if (offset + count > data.size()) throw WonError("Truncated DER");
            length = 0;
            for (size_t i = 0; i < count; ++i) length = (length << 8) | data[offset + i];
            offset += count;
        }
        if (offset + length > data.size()) throw WonError("Truncated DER");
        return length;
    };
    size_t length = item(0x30);
    const size_t end = offset + length;
    DsaKey key;
    BigInt* fields[4] = {&key.p, &key.q, &key.g, &key.y};
    for (BigInt* f : fields) {
        length = item(2);
        *f = BigInt::fromBytesBE(&data[offset], length);
        offset += length;
    }
    if (offset != end) throw WonError("Unexpected public-key fields");
    return key;
}

// ---------------- ELF verifier ----------------

Group verifierGroupFromElf(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw WonError("Cannot read " + path);
    Bytes data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    static const uint8_t magic[6] = {0x7f, 'E', 'L', 'F', 1, 1};
    if (data.size() < 52 || memcmp(data.data(), magic, 6) != 0) throw WonError("Expected a Loki ELF32 little-endian game binary");
    const size_t phoff = getLE32(data, 28);
    const size_t entSize = getLE16(data, 42), count = getLE16(data, 44);
    // The client and the dedicated server hold the same key at these addresses.
    for (uint32_t root : {0x0849A860u, 0x0848F520u}) {
        for (size_t i = 0; i < count; ++i) {
            const size_t at = phoff + entSize * i;
            if (at + 32 > data.size()) break;
            const uint32_t kind = getLE32(data, at), offset = getLE32(data, at + 4), address = getLE32(data, at + 8),
                           length = getLE32(data, at + 16);
            if (kind != 1 || !(address <= root) || root + 817 > (uint64_t)address + length) continue;
            const size_t start = (size_t)offset + root - address;
            if (start + 817 > data.size()) continue;
            static const uint8_t der[4] = {0x30, 0x82, 0x03, 0x2c};
            if (memcmp(&data[start], der, 4) != 0) continue;
            DsaKey key = readDerPublic(slice(data, start, 817));
            if (key.p.bitLength() != 2048 || key.q.bitLength() < 128) throw WonError("Unsupported embedded WON verifier parameters");
            return {key.p, key.q, key.g};
        }
    }
    throw WonError("Embedded WON verifier not found");
}

// ---------------- key storage ----------------

static std::string jsonKey(const DsaKey& k, const char* indent) {
    std::ostringstream o;
    o << "{\n"
      << indent << "  \"p\": \"" << k.p.toHex() << "\",\n"
      << indent << "  \"q\": \"" << k.q.toHex() << "\",\n"
      << indent << "  \"g\": \"" << k.g.toHex() << "\",\n"
      << indent << "  \"y\": \"" << k.y.toHex() << "\",\n"
      << indent << "  \"x\": \"" << k.x.toHex() << "\"\n"
      << indent << "}";
    return o.str();
}

void saveKeys(const std::string& path, const Keys& keys) {
    const std::string tmp = path + ".tmp";
    {
        // Private keys: owner-only from creation.
        FILE* f = fopen(tmp.c_str(), "w");
        if (!f) throw WonError("cannot write " + path);
        chmod(tmp.c_str(), 0600);
        std::string text = "{\n  \"root\": " + jsonKey(keys.root, "  ") + ",\n  \"auth\": " +
                           jsonKey(keys.auth, "  ") + "\n}\n";
        fwrite(text.data(), 1, text.size(), f);
        fclose(f);
    }
    if (rename(tmp.c_str(), path.c_str()) != 0) throw WonError("cannot replace " + path);
}

// keys.json is a fixed two-level object of hex strings; scan "name": "hex" pairs.
std::optional<Keys> loadKeys(const std::string& path) {
    std::ifstream in(path);
    if (!in) return std::nullopt;
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    Keys keys;
    DsaKey* current = nullptr;
    size_t i = 0;
    auto readString = [&](std::string& out) {
        size_t a = text.find('"', i);
        if (a == std::string::npos) return false;
        size_t b = text.find('"', a + 1);
        if (b == std::string::npos) return false;
        out = text.substr(a + 1, b - a - 1);
        i = b + 1;
        return true;
    };
    std::string name;
    int seen = 0;
    while (readString(name)) {
        if (name == "root" || name == "auth") {
            current = name == "root" ? &keys.root : &keys.auth;
            continue;
        }
        if (!current) continue;
        size_t colon = text.find(':', i);
        if (colon == std::string::npos) break;
        i = colon + 1;
        std::string value;
        if (!readString(value)) break;
        BigInt v = BigInt::fromHex(value);
        if (name == "p") current->p = v;
        else if (name == "q") current->q = v;
        else if (name == "g") current->g = v;
        else if (name == "y") current->y = v;
        else if (name == "x") current->x = v;
        else continue;
        ++seen;
    }
    if (seen != 10) return std::nullopt;
    return keys;
}

Keys provisionKeys(const std::string& directory, const ProvisionOptions& opt) {
    mkdir(directory.c_str(), 0700);
    chmod(directory.c_str(), 0700);
    const std::string path = directory + "/keys.json";
    const Group rootGroup = opt.rootGroup ? *opt.rootGroup : localAuthGroup();
    const Group authGroup = opt.nativeAuthProfile ? rootGroup : localAuthGroup();
    std::optional<Keys> keys = loadKeys(path);
    if (keys) {
        chmod(path.c_str(), 0600);
        if (opt.rootGroup && (keys->root.p != rootGroup.p || keys->root.q != rootGroup.q ||
                              keys->root.g != rootGroup.g))
            throw WonError("Stored root key uses different client parameters");
        if (keys->auth.p != authGroup.p || keys->auth.q != authGroup.q || keys->auth.g != authGroup.g) {
            keys->auth = makeKey(authGroup);
            saveKeys(path, *keys);
        }
    } else {
        keys = Keys{makeKey(rootGroup), makeKey(authGroup)};
        saveKeys(path, *keys);
    }
    // verifier.der: the root public key, padded to the retail client's slot.
    Bytes root = publicKeyDer(keys->root);
    if (root.size() <= 817) root.resize(817, 0);
    const std::string pub = directory + "/verifier.der";
    if (FILE* f = fopen(pub.c_str(), "wb")) {
        fwrite(root.data(), 1, root.size(), f);
        fclose(f);
        chmod(pub.c_str(), 0600);
    }
    return *keys;
}

// ---------------- NR / MD5 ----------------

BigInt nrDigest(const DsaKey& key, const Bytes& message) {
    Bytes digest = md5(message);
    const size_t qBits = key.q.bitLength();
    if (digest.size() * 8 < qBits) return BigInt::fromBytesBE(digest);
    const size_t qBytes = (qBits + 7) / 8;
    return BigInt::fromBytesBE(digest.data(), qBytes) >> (qBytes * 8 - qBits + 1);
}

Bytes sign(const DsaKey& key, const Bytes& message) {
    const BigInt h = nrDigest(key, message);
    BigInt k, r;
    for (;;) {
        k = BigInt::randomBelow(key.q - BigInt(1)) + BigInt(1);
        r = (BigInt::powMod(key.g, k, key.p) + h) % key.q;
        if (!r.isZero()) break;
    }
    const BigInt s = BigInt::subMod(k, BigInt::mulMod(key.x, r, key.q), key.q);
    const size_t width = (key.q.bitLength() + 7) / 8;
    Bytes out = r.toBytesBE(width);
    putBytes(out, s.toBytesBE(width));
    return out;
}

bool verify(const DsaKey& key, const Bytes& message, const Bytes& signature) {
    const size_t width = (key.q.bitLength() + 7) / 8;
    if (signature.size() != 2 * width) return false;
    const BigInt r = BigInt::fromBytesBE(signature.data(), width);
    const BigInt s = BigInt::fromBytesBE(signature.data() + width, width);
    if (r.isZero() || r >= key.q || s >= key.q) return false;
    const BigInt h = nrDigest(key, message);
    BigInt lhs = BigInt::mulMod(BigInt::powMod(key.g, s, key.p), BigInt::powMod(key.y, r, key.p), key.p);
    return (lhs + h) % key.q == r;
}

Bytes keyBlock(const Keys& keys, int64_t now) {
    Bytes encoded = publicKeyDer(keys.auth);
    Bytes body;
    putLE16(body, 1);
    putLE32(body, (uint32_t)now);
    putLE32(body, (uint32_t)(now + 86400));
    putLE16(body, 1);
    putLE16(body, 1);
    putLE16(body, (uint32_t)encoded.size());
    putBytes(body, encoded);
    Bytes out = body;
    putBytes(out, sign(keys.root, body));
    return out;
}

// ---------------- AuthInfo / Auth1 ----------------

static Bytes authInfoString(const std::string& value, size_t limit, const char* label) {
    if (value.size() > limit) throw WonError(std::string("AuthInfo ") + label + " is too long");
    Bytes out;
    putLE16(out, (uint32_t)value.size());
    putBytes(out, toBytes(value));
    return out;
}

Bytes t2AuthInfoBlob(const std::string& warrior, const std::vector<AuthTribe>& tribes) {
    if (tribes.size() > kAuthInfoMaxTribes) throw WonError("AuthInfo has too many tribes");
    Bytes blob{(uint8_t)tribes.size()};
    for (const AuthTribe& t : tribes) {
        putLE32(blob, t.id);
        putBytes(blob, authInfoString(t.tag, kAuthInfoMaxTag, "tribe tag"));
        put8(blob, t.append ? 1 : 0);
        putBytes(blob, authInfoString(t.name, kAuthInfoMaxTribeName, "tribe name"));
        putLE32(blob, t.rank);
        if (t.rank > 9) putBytes(blob, authInfoString(t.title, kAuthInfoMaxTitle, "tribe title"));
    }
    putBytes(blob, authInfoString(warrior, kAuthInfoMaxWarrior, "warrior name"));
    return blob;
}

static std::string asciiLower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

uint32_t localAuthUserId(const std::string& username) {
    Bytes d = sha256(toBytes(asciiLower(username)));
    uint32_t v = getLE32(d, 0);
    return kLocalUserIdBase + (uint32_t)(v % (uint64_t)(kLocalUserIdLimit - kLocalUserIdBase + 1));
}

uint32_t legacyLocalAuthUserId(const std::string& username) {
    Bytes d = sha256(toBytes(asciiLower(username)));
    uint32_t v = getLE32(d, 0);
    return v ? v : 1;
}

Bytes auth1CertificateFor(const DsaKey& authKey, const DsaKey& clientKey, uint32_t userId, int64_t now,
                          int64_t expires, uint32_t communityId, uint32_t trustLevel) {
    Bytes encoded = publicKeyDer(clientKey);
    Bytes body;
    putLE16(body, 1);
    putLE32(body, (uint32_t)now);
    putLE32(body, (uint32_t)expires);
    putLE32(body, userId);
    putLE32(body, communityId);
    putLE16(body, trustLevel);
    putLE16(body, (uint32_t)encoded.size());
    putBytes(body, encoded);
    Bytes out = body;
    putBytes(out, sign(authKey, body));
    return out;
}

// UTF-8 to UTF-16LE (Python str.encode("utf-16le")).
static Bytes utf16le(const std::string& s) {
    Bytes out;
    size_t i = 0;
    while (i < s.size()) {
        uint32_t cp = (uint8_t)s[i];
        size_t extra = 0;
        if (cp >= 0xF0) { cp &= 0x07; extra = 3; }
        else if (cp >= 0xE0) { cp &= 0x0F; extra = 2; }
        else if (cp >= 0xC0) { cp &= 0x1F; extra = 1; }
        ++i;
        for (size_t k = 0; k < extra && i < s.size(); ++k, ++i) cp = (cp << 6) | ((uint8_t)s[i] & 0x3F);
        if (cp >= 0x10000) {
            cp -= 0x10000;
            putLE16(out, 0xD800 + (cp >> 10));
            putLE16(out, 0xDC00 + (cp & 0x3FF));
        } else {
            putLE16(out, cp);
        }
    }
    return out;
}

Auth1Reply auth1LoginReply(const Keys& keys, const Bytes& sessionKey, const std::string& username,
                           int64_t now, const DsaKey* clientKeyIn, uint32_t userIdIn,
                           const std::vector<AuthTribe>& tribes) {
    const DsaKey& authKey = keys.auth;
    if (sessionKey.empty() || sessionKey.size() > 56) throw WonError("Invalid Auth1 session key");
    Bytes name = utf16le(username);
    if (name.size() / 2 > 0xffff) throw WonError("Auth1 username is too long");
    const int64_t expires = now + 86400;
    const uint32_t userId = userIdIn ? userIdIn : localAuthUserId(username);
    if (!userId) throw WonError("Invalid Auth1 user ID");
    const uint32_t communityId = 1, trustLevel = 1;
    DsaKey clientKey;
    if (clientKeyIn) {
        clientKey = *clientKeyIn;
        if (!clientKey.hasPrivate() || BigInt::powMod(clientKey.g, clientKey.x, clientKey.p) != clientKey.y)
            throw WonError("Invalid Auth1 client key");
    } else {
        clientKey = makeKey({authKey.p, authKey.q, authKey.g});
    }
    Bytes encodedKey = publicKeyDer(clientKey);
    Bytes cert1 = auth1CertificateFor(authKey, clientKey, userId, now, expires, communityId, trustLevel);

    Bytes authData;
    putLE32(authData, userId);
    putLE16(authData, (uint32_t)encodedKey.size());
    putBytes(authData, encodedKey);
    putLE16(authData, (uint32_t)(name.size() / 2));
    putBytes(authData, name);
    put8(authData, 1);
    putLE32(authData, communityId);
    putLE16(authData, trustLevel);
    Bytes authInfo = t2AuthInfoBlob(username, tribes);
    Bytes community;
    putLE32(community, communityId);
    putLE16(community, (uint32_t)authInfo.size());
    putBytes(community, authInfo);
    Bytes body2;
    putLE16(body2, 2);
    putLE32(body2, (uint32_t)now);
    putLE32(body2, (uint32_t)expires);
    putLE16(body2, 2);
    putLE16(body2, 0);
    putLE16(body2, (uint32_t)authData.size());
    putBytes(body2, authData);
    putLE16(body2, 1);
    putLE16(body2, (uint32_t)community.size());
    putBytes(body2, community);
    Bytes cert2 = body2;
    putBytes(cert2, sign(authKey, body2));

    Bytes block = keyBlock(keys, now);
    Bytes clear;
    put8(clear, 3); put8(clear, 1);
    putLE16(clear, (uint32_t)cert1.size()); putBytes(clear, cert1);
    put8(clear, 3);
    putLE16(clear, (uint32_t)block.size()); putBytes(clear, block);
    put8(clear, 6);
    putLE16(clear, (uint32_t)cert2.size()); putBytes(clear, cert2);

    Bytes privateBlock = privateKeyComponents(clientKey);
    Bytes confirmation = randomBytes(2);
    putBytes(confirmation, sessionKey);
    Bytes entries;
    put8(entries, 2); put8(entries, 2);
    putLE16(entries, (uint32_t)privateBlock.size()); putBytes(entries, privateBlock);
    put8(entries, 4);
    putLE16(entries, (uint32_t)confirmation.size()); putBytes(entries, confirmation);
    Bytes encrypted = encryptWonCryptTransform(sessionKey, entries);

    Bytes reply;
    put8(reply, 5); putLE16(reply, 12); putLE16(reply, 6); putLE16(reply, 0); put8(reply, 0);
    putBytes(reply, clear);
    putBytes(reply, encrypted);
    return {reply, clientKey};
}

Auth1Material auth1LoginMaterial(const Bytes& reply) {
    if (reply.size() < 9) throw WonError("Truncated Auth1 reply");
    if (reply[0] != 5 || getLE16(reply, 1) != 12 || getLE16(reply, 3) != 6 || getLE16(reply, 5) != 0 ||
        reply[7] != 0)
        throw WonError("Unexpected Auth1 reply header");
    const size_t blockCount = reply[8];
    size_t offset = 9;
    Auth1Material m;
    bool haveKey = false, haveCert = false;
    for (size_t n = 0; n < blockCount; ++n) {
        if (offset + 3 > reply.size()) throw WonError("Truncated Auth1 certificate block");
        const uint8_t type = reply[offset];
        const size_t len = getLE16(reply, offset + 1);
        offset += 3;
        if (offset + len > reply.size()) throw WonError("Truncated Auth1 certificate data");
        Bytes block = slice(reply, offset, len);
        offset += len;
        if (type == 1) {
            if (block.size() < 22) throw WonError("Truncated Auth1 client public key");
            const size_t keyLen = getLE16(block, 20);
            if (keyLen > block.size() - 22) throw WonError("Truncated Auth1 client public key");
            m.clientKey = readDerPublic(slice(block, 22, keyLen));
            haveKey = true;
        } else if (type == 6) {
            m.auth2Certificate = block;
            haveCert = true;
        }
    }
    if (!haveKey || !haveCert) throw WonError("Auth1 reply omitted identity certificate material");
    return m;
}

// ---------------- ElGamal ----------------

static size_t keyWidth(const DsaKey& k) { return (k.p.bitLength() + 7) / 8; }

Bytes decryptElgamal(const DsaKey& key, const Bytes& ct) {
    const size_t width = keyWidth(key);
    if (ct.size() < 4) throw WonError("Truncated ElGamal block count");
    const uint32_t count = getLE32(ct, 0);
    if (!count || ct.size() != 4 + (size_t)count * 2 * width) throw WonError("Invalid ElGamal ciphertext size");
    Bytes plain;
    for (uint32_t i = 0; i < count; ++i) {
        const size_t off = 4 + (size_t)i * 2 * width;
        BigInt a = BigInt::fromBytesBE(&ct[off], width), b = BigInt::fromBytesBE(&ct[off + width], width);
        if (a.isZero() || a >= key.p) throw WonError("ElGamal first component out of range");
        if (BigInt::powMod(a, key.q, key.p) != BigInt(1))
            throw WonError("ElGamal first component is outside the q-order subgroup");
        BigInt shared = BigInt::powMod(a, key.x, key.p);
        BigInt value = BigInt::mulMod(b % key.p, BigInt::invMod(shared, key.p), key.p);
        putBytes(plain, value.toBytesBE(width));
    }
    return plain;
}

Bytes encryptElgamalChallenge(const DsaKey& key, const Bytes& plaintext) {
    const size_t width = keyWidth(key);
    const size_t maxChunk = std::min<size_t>(width - 3, 0xff);
    if (plaintext.empty() || width < 4 || maxChunk < 1) throw WonError("Invalid ElGamal challenge plaintext");
    const size_t chunks = (plaintext.size() + maxChunk - 1) / maxChunk;
    Bytes out;
    putLE32(out, (uint32_t)chunks);
    for (size_t off = 0; off < plaintext.size(); off += maxChunk) {
        Bytes chunk = slice(plaintext, off, std::min(maxChunk, plaintext.size() - off));
        chunk.push_back((uint8_t)chunk.size());
        BigInt message = BigInt::fromBytesBE(chunk);
        if (message >= key.p) throw WonError("ElGamal challenge chunk exceeds modulus");
        BigInt e = BigInt::randomBelow(key.q - BigInt(1)) + BigInt(1);
        BigInt first = BigInt::powMod(key.g, e, key.p);
        BigInt second = BigInt::mulMod(message, BigInt::powMod(key.y, e, key.p), key.p);
        putBytes(out, first.toBytesBE(width));
        putBytes(out, second.toBytesBE(width));
    }
    return out;
}

Bytes decryptElgamalChallengeChunks(const DsaKey& key, const Bytes& ciphertext) {
    Bytes decrypted = decryptElgamal(key, ciphertext);
    const size_t width = keyWidth(key);
    Bytes plaintext;
    for (size_t off = 0; off < decrypted.size(); off += width) {
        Bytes block = slice(decrypted, off, std::min(width, decrypted.size() - off));
        const size_t chunk = block.back();
        if (!chunk || chunk > std::min<size_t>(width - 3, 0xff) || chunk + 1 > block.size())
            throw WonError("Invalid WON IRC ElGamal chunk length");
        plaintext.insert(plaintext.end(), block.end() - 1 - chunk, block.end() - 1);
    }
    return plaintext;
}

// ---------------- Blowfish / CryptTransform ----------------

static const Bytes kIv(8, 0xff);

Bytes decryptBlowfishCbc(const Bytes& key, const Bytes& ct) { return blowfishCbc(key, ct, kIv, false); }

Bytes decryptWonCryptTransform(const Bytes& key, const Bytes& ct) {
    Bytes t = decryptBlowfishCbc(key, ct);
    if (t.size() < 4) throw WonError("Truncated WON CryptTransform data");
    const uint32_t len = getLE32(t, 0);
    if (len > t.size() - 4) throw WonError("Invalid WON CryptTransform plaintext length");
    return slice(t, 4, len);
}

Bytes encryptWonCryptTransform(const Bytes& key, const Bytes& plaintext) {
    Bytes data;
    putLE32(data, (uint32_t)plaintext.size());
    putBytes(data, plaintext);
    while (data.size() % 8) data.push_back(0);
    return blowfishCbc(key, data, kIv, true);
}

LoginData decryptWonLoginData(const DsaKey& authKey, const Bytes& encryptedKey, const Bytes& encryptedData) {
    Bytes material = decryptElgamal(authKey, encryptedKey);
    if (material.size() < 2) throw WonError("Truncated wrapped WON session key");
    const size_t keyLen = material.back();
    if (keyLen < 4 || keyLen > 56 || material.size() < keyLen + 1)
        throw WonError("Invalid wrapped WON session-key length");
    Bytes sessionKey(material.end() - 1 - keyLen, material.end() - 1);
    return {sessionKey, decryptWonCryptTransform(sessionKey, encryptedData)};
}

// ---------------- IRC tokens ----------------

std::string encodeWonToken(const Bytes& d) {
    auto a = [](uint32_t v) { return (char)(0x30 + v); };
    std::string out;
    const size_t full = d.size() - d.size() % 3;
    for (size_t o = 0; o < full; o += 3) {
        out += a(d[o] >> 2);
        out += a(((d[o] & 3) << 4) | (d[o + 1] >> 4));
        out += a(((d[o + 1] & 15) << 2) | (d[o + 2] >> 6));
        out += a(d[o + 2] & 63);
    }
    if (d.size() - full == 1) {
        out += a(d[full] >> 2);
        out += a((d[full] & 3) << 4);
    } else if (d.size() - full == 2) {
        out += a(d[full] >> 2);
        out += a(((d[full] & 3) << 4) | (d[full + 1] >> 4));
        out += a((d[full + 1] & 15) << 2);
    }
    return out;
}

Bytes decodeWonToken(const std::string& token) {
    for (unsigned char c : token)
        if (c < 0x30 || c > 0x6f) throw WonError("Invalid WON token");
    if (token.size() % 4 == 1) throw WonError("Invalid WON token");
    std::vector<uint32_t> v;
    for (unsigned char c : token) v.push_back(c - 0x30);
    Bytes out;
    const size_t full = v.size() - v.size() % 4;
    for (size_t o = 0; o < full; o += 4) {
        out.push_back((uint8_t)((v[o] << 2) | (v[o + 1] >> 4)));
        out.push_back((uint8_t)((v[o + 1] << 4) | (v[o + 2] >> 2)));
        out.push_back((uint8_t)((v[o + 2] << 6) | v[o + 3]));
    }
    const size_t rem = v.size() - full;
    if (rem >= 2) out.push_back((uint8_t)((v[full] << 2) | (v[full + 1] >> 4)));
    if (rem == 3) out.push_back((uint8_t)((v[full + 1] << 4) | (v[full + 2] >> 2)));
    return out;
}

IrcToken parseWonIrcToken(const std::string& token) {
    Bytes m = decodeWonToken(token);
    if (m.size() < 8) throw WonError("Truncated WON IRC auth message");
    if (getLE32(m, 0) != 0xcb) throw WonError("Unexpected WON IRC auth message type");
    return {getLE32(m, 4), slice(m, 8)};
}

IrcChallenge parseWonIrcChallenge(const std::string& token) {
    IrcToken t = parseWonIrcToken(token);
    if (t.subtype != 0x33) throw WonError("Expected a WON IRC CB33 challenge");
    size_t offset = 0;
    Bytes sections[2];
    for (Bytes& s : sections) {
        if (offset + 2 > t.payload.size()) throw WonError("Truncated WON IRC challenge section length");
        size_t len = getLE16(t.payload, offset);
        offset += 2;
        if (offset + len > t.payload.size()) throw WonError("Truncated WON IRC challenge section");
        s = slice(t.payload, offset, len);
        offset += len;
    }
    if (offset != t.payload.size()) throw WonError("Trailing data in WON IRC challenge");
    if (sections[0].size() < 4) throw WonError("Truncated WON IRC ElGamal challenge section");
    return {sections[0], sections[1]};
}

DecryptedIrcChallenge decryptWonIrcChallenge(const std::string& token, const DsaKey& key) {
    IrcChallenge s = parseWonIrcChallenge(token);
    Bytes plain = decryptElgamalChallengeChunks(key, s.encryptedChallenge);
    if (plain.size() < 2) throw WonError("Truncated WON IRC decrypted challenge");
    const size_t len = getLE16(plain, 0);
    if (len > plain.size() - 2) throw WonError("Invalid WON IRC decrypted challenge length");
    return {slice(plain, 2, len), slice(plain, 2 + len), s.context};
}

Bytes decodeWonIrcCb34Proof(const std::string& token, const DsaKey& key) {
    IrcToken t = parseWonIrcToken(token);
    if (t.subtype != 0x34) throw WonError("Expected a WON IRC CB34 response");
    if (t.payload.size() < 2) throw WonError("Truncated WON IRC CB34 response");
    if (getLE16(t.payload, 0) != t.payload.size() - 2) throw WonError("Invalid WON IRC CB34 ciphertext length");
    return decryptElgamalChallengeChunks(key, slice(t.payload, 2));
}

bool verifyWonIrcCb34(const std::string& token, const DsaKey& clientKey, const Bytes& sessionKey) {
    Bytes plain = decodeWonIrcCb34Proof(token, clientKey);
    Bytes expected;
    putLE16(expected, (uint32_t)sessionKey.size());
    putBytes(expected, sessionKey);
    putBytes(expected, sessionKey);
    return plain == expected;
}

std::optional<Bytes> extractWonIrcCb34Response(const std::string& token, const DsaKey& key,
                                               const Bytes& expectedChallenge) {
    Bytes plain = decodeWonIrcCb34Proof(token, key);
    if (plain.size() < 2) return std::nullopt;
    const size_t len = getLE16(plain, 0);
    if (len > plain.size() - 2) return std::nullopt;
    Bytes challenge = slice(plain, 2, len), response = slice(plain, 2 + len);
    if (challenge != expectedChallenge || response.empty() || response.size() > 56) return std::nullopt;
    return response;
}

Bytes wonPeerChallenge(const DsaKey& clientKey, const Bytes& challenge, const Bytes& certificate) {
    if (challenge.size() > 0xffff) throw WonError("WON peer challenge is too long");
    Bytes plain;
    putLE16(plain, (uint32_t)challenge.size());
    putBytes(plain, challenge);
    Bytes enc = encryptElgamalChallenge(clientKey, plain);
    Bytes out;
    putLE32(out, 0xcb);
    putLE32(out, 0x33);
    putLE16(out, (uint32_t)enc.size());
    putBytes(out, enc);
    putLE16(out, (uint32_t)certificate.size());
    putBytes(out, certificate);
    return out;
}

Bytes wonPeerComplete(const DsaKey& clientKey, const Bytes& secret) {
    if (secret.empty() || secret.size() > 0xffff) throw WonError("Invalid WON peer secret");
    Bytes plain;
    putLE16(plain, (uint32_t)secret.size());
    putBytes(plain, secret);
    Bytes enc = encryptElgamalChallenge(clientKey, plain);
    Bytes out;
    putLE32(out, 0xcb);
    putLE32(out, 0x35);
    putLE16(out, 0);
    putLE16(out, (uint32_t)enc.size());
    putBytes(out, enc);
    putLE16(out, 0);
    return out;
}

Bytes wonPeerResponseSecret(const Bytes& message, const DsaKey& serverKey, const Bytes& challenge) {
    if (message.size() < 10 || getLE32(message, 0) != 0xcb || getLE32(message, 4) != 0x34)
        throw WonError("Expected a WON peer-auth 0x34 response");
    if (getLE16(message, 8) != message.size() - 10) throw WonError("Invalid WON peer-auth 0x34 ciphertext length");
    Bytes plain = decryptElgamalChallengeChunks(serverKey, slice(message, 10));
    if (plain.size() < 2) throw WonError("Truncated WON peer-auth 0x34 proof");
    const size_t len = getLE16(plain, 0);
    if (len > plain.size() - 2) throw WonError("WON peer-auth 0x34 does not answer the challenge");
    Bytes echoed = slice(plain, 2, len), secret = slice(plain, 2 + len);
    if (echoed != challenge || secret.empty() || secret.size() > 56)
        throw WonError("WON peer-auth 0x34 does not answer the challenge");
    return secret;
}

PeerMessage decryptWonPeerMessage(const Bytes& key, const Bytes& payload) {
    if (payload.size() < 3 || payload[0] != kWonPeerEncrypted) throw WonError("Not a WON encrypted peer message");
    Bytes plain = decryptWonCryptTransform(key, slice(payload, 3));
    if (plain.size() < 2) throw WonError("Truncated WON encrypted peer message");
    return {getLE16(payload, 1), getLE16(plain, 0), slice(plain, 2)};
}

Bytes encryptWonPeerMessage(const Bytes& key, uint32_t sessionId, uint32_t sequence, const Bytes& message) {
    Bytes out{kWonPeerEncrypted};
    putLE16(out, sessionId);
    Bytes inner;
    putLE16(inner, sequence);
    putBytes(inner, message);
    putBytes(out, encryptWonCryptTransform(key, inner));
    return out;
}

std::string buildWonIrcCb33(const Bytes& reply, const Bytes& challenge) {
    Auth1Material m = auth1LoginMaterial(reply);
    return encodeWonToken(wonPeerChallenge(m.clientKey, challenge, m.auth2Certificate));
}

std::string buildWonIrcCb35(const Bytes& reply, const Bytes& sessionKey) {
    return encodeWonToken(wonPeerComplete(auth1LoginMaterial(reply).clientKey, sessionKey));
}

}  // namespace won
