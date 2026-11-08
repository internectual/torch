#include "won/tribesnext.h"

#include "won/blowfish.h"
#include "won/hash.h"
#include "won/won_master.h"
#include "won/won_wire.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace won {

const char* const kTribesNextAuthLookupUrl = "https://www.tribesnext.com/auth";

// The TribesNext authentication server's RSA modulus (public exponent 3), from
// TribesNext's t2Dll.cpp; copied from t2launch t2_hook.c tribesnext_root_modulus.
const char* const kTribesNextRootModulus =
    "a2303d7c7d3ff28daa2dfd4f7fddcbb939aa461a3a298f22f4cbc8f87c6e584479861b1a638ea2daf87a18420f65b486"
    "cbe70453ce4f5f38a55b30026457eab3ef2716aa409d25cb8b809a9ef06e3bcdc5b37f0d975cca972601d6a6d4be10e8"
    "e5994708e878ab846caa58466eea79ccd1b49f9f06e4d6b335ba2b47b6dc81a04167a2c2fa2b9f847c1375cb6fef1a3c"
    "7ced04f750a9605fab584d2d2a4bbed6d41d4c2eeb5e223ac3bc6d8ac025f4b25bb1058998f768025baea18272a3bdda"
    "b58f94a9cb4a14452eaf7a50812e012fc42feb5d986183da134f168b447e4da6e00c351bc679b098b78bfdf3e17efcd6"
    "5ec3d2098a14426957db5e30fa01292961f3caf3aadb12aff45782dd9f8737953491c90ad4df8b76ef2559b4ef3bae95"
    "7f964cf4c9ded3d2171c9d190ba5a6a079a3d75f2c583217db626bd4074a2559794b475a9c2384096aa2b4816d2e61c1"
    "44d1de14164b77428a5329da3a4a8174b6a84d8733495ac6bc7efa981f23b4f401a6216e18771856721c74ff136c1cbe"
    "7449de0dff26c04f940d3ce31ef369e3b09932ffe7ffb347554bd2171dc5c79337a6d0dad0f8aa5f45bf054d0d0e5b73"
    "eaa83e6fdcaf4cbf2422697aa570823c682d76087b6815b0212c80e3ed550420a45f70533214619efc468548af45b6e7"
    "3fec0acbae55b08c978c0c3de09c79a50626502c49b541b7bf002508cc5a8095";

namespace {

bool isHex(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s)
        if (!isxdigit(c)) return false;
    return true;
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

std::string stripLeadingZeros(std::string s) {
    size_t i = 0;
    while (i + 1 < s.size() && s[i] == '0') ++i;
    return s.substr(i);
}

BigInt hexNumber(const std::string& v, const char* label) {
    if (v.empty() || v.size() > kMaxRsaHexChars || !isHex(v)) throw WonError(std::string("Invalid certificate ") + label);
    return BigInt::fromHex(v);
}

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out.push_back(line);
    }
    return out;
}

std::string readFile(const std::string& path, bool& ok) {
    std::ifstream in(path, std::ios::binary);
    ok = (bool)in;
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// The store line for `username` (first tab field, case-insensitive); the value is the rest.
bool findStoreLine(const std::string& path, const std::string& username, std::string& line, std::string& value) {
    bool ok = false;
    const std::string text = readFile(path, ok);
    if (!ok) return false;
    for (const std::string& l : lines(text)) {
        const size_t tab = l.find('\t');
        if (tab == std::string::npos) continue;
        if (lower(l.substr(0, tab)) == lower(username)) {
            line = l;
            value = l.substr(tab + 1);
            while (!value.empty() && isspace((unsigned char)value.back())) value.pop_back();
            while (!value.empty() && isspace((unsigned char)value.front())) value.erase(value.begin());
            return true;
        }
    }
    return false;
}

std::string base64Decode(const std::string& in) {
    static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, bits = -8;
    for (unsigned char c : in) {
        if (c == '=') break;
        size_t p = chars.find((char)c);
        if (p == std::string::npos) throw WonError("Malformed encoded TribesNext store entry");
        val = (val << 6) | (int)p;
        bits += 6;
        if (bits >= 0) {
            out += (char)((val >> bits) & 0xff);
            bits -= 8;
        }
    }
    return out;
}

std::string decodeStoreValue(const std::string& v) { return v.find(':') != std::string::npos ? v : base64Decode(v); }

}  // namespace

AccountCertificate parseCertificate(const std::string& valueIn) {
    std::string value = valueIn;
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n')) value.pop_back();
    while (!value.empty() && (value.front() == '\r' || value.front() == '\n')) value.erase(value.begin());
    if (value.size() > kMaxCertBytes) throw WonError("Certificate exceeds TribesNext size limit");
    std::vector<std::string> f;
    size_t start = 0;
    for (;;) {
        size_t tab = value.find('\t', start);
        f.push_back(value.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
        if (tab == std::string::npos) break;
        start = tab + 1;
    }
    if (f.size() != 5) throw WonError("Certificate must contain five tab-separated fields");
    bool badName = f[0].empty();
    for (unsigned char c : f[0]) badName = badName || c < 32 || c > 125;
    if (badName) throw WonError("Invalid certificate username");
    if (f[1].empty() || f[1].find_first_not_of("0123456789") != std::string::npos || f[1].size() > 18)
        throw WonError("Invalid certificate GUID");
    AccountCertificate c;
    c.username = f[0];
    c.guid = strtoull(f[1].c_str(), nullptr, 10);
    c.exponent = hexNumber(f[2], "exponent");
    c.modulus = hexNumber(f[3], "modulus");
    c.signature = hexNumber(f[4], "signature");
    c.wireText = f[0] + "\t" + f[1] + "\t" + f[2] + "\t" + f[3] + "\t" + f[4];
    if (c.exponent < BigInt(3) || c.modulus.isZero() || c.signature.isZero())
        throw WonError("Certificate RSA values are out of range");
    return c;
}

bool verifyCertificate(const std::string& cert, const std::string& rootModulusHex) {
    // Five non-empty fields; the guid is decimal (<= 10 digits), the rest hex.
    std::vector<std::string> f;
    size_t start = 0;
    for (;;) {
        size_t tab = cert.find('\t', start);
        f.push_back(cert.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
        if (tab == std::string::npos) break;
        start = tab + 1;
    }
    if (f.size() != 5) return false;
    for (const auto& s : f)
        if (s.empty()) return false;
    if (f[1].size() > 10 || f[1].find_first_not_of("0123456789") != std::string::npos) return false;
    if (!isHex(f[2]) || !isHex(f[3]) || !isHex(f[4]) || f[4].size() > rootModulusHex.size()) return false;
    const std::string signedText = f[0] + "\t" + f[1] + "\t" + f[2] + "\t" + f[3];
    const std::string digest = hexEncode(sha1(toBytes(signedText)));
    const BigInt root = BigInt::fromHex(rootModulusHex);
    const std::string recovered = BigInt::powMod(BigInt::fromHex(f[4]), BigInt(3), root).toHex();
    return stripLeadingZeros(lower(digest)) == stripLeadingZeros(lower(recovered));
}

// ---------------- stores ----------------

StoreCheck verifyPrivateStorePassword(const std::string& path, const std::string& username, const std::string& password) {
    bool ok = false;
    readFile(path, ok);
    if (!ok) return StoreCheck::StoreMissing;
    std::string line, value;
    if (!findStoreLine(path, username, line, value)) return StoreCheck::AccountMissing;
    try {
        value = decodeStoreValue(value);
    } catch (const WonError&) {
        return StoreCheck::Invalid;
    }
    size_t colon = value.find(':');
    if (colon == std::string::npos || value.find(':', colon + 1) != std::string::npos) return StoreCheck::Invalid;
    const std::string nonce = value.substr(0, colon), cipherHex = value.substr(colon + 1);
    if (nonce.empty() || cipherHex.empty() || cipherHex.size() % 2) return StoreCheck::Invalid;
    for (unsigned char c : password + nonce)
        if (c > 127) return StoreCheck::UnsupportedPassword;
    try {
        const Bytes key = toBytes(sha1Hex(password + nonce));
        const std::string decrypted = hexEncode(rc4Drop2048(key, hexDecode(cipherHex)));
        return lower(sha1Hex(decrypted)) == lower(nonce) ? StoreCheck::Valid : StoreCheck::Invalid;
    } catch (const WonError&) {
        return StoreCheck::Invalid;
    }
}

uint32_t publicStoreGuid(const std::string& path, const std::string& username) {
    bool ok = false;
    const std::string text = readFile(path, ok);
    if (!ok) return 0;
    for (const std::string& l : lines(text)) {
        std::vector<std::string> f;
        size_t start = 0;
        for (;;) {
            size_t tab = l.find('\t', start);
            f.push_back(l.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
            if (tab == std::string::npos) break;
            start = tab + 1;
        }
        if (f.size() < 2 || lower(f[0]) != lower(username)) continue;
        if (!f[1].empty() && f[1].find_first_not_of("0123456789") == std::string::npos && f[1].size() <= 10) {
            const unsigned long long v = strtoull(f[1].c_str(), nullptr, 10);
            return v > 0 && v <= 0xffffffffull ? (uint32_t)v : 0;
        }
        return 0;
    }
    return 0;
}

bool privateStoreContains(const std::string& path, const std::string& username) {
    std::string line, value;
    return findStoreLine(path, username, line, value);
}

std::vector<std::string> privateStoreUsernames(const std::string& path) {
    std::vector<std::string> out;
    bool ok = false;
    const std::string text = readFile(path, ok);
    if (!ok) return out;
    for (const std::string& l : lines(text)) {
        const size_t tab = l.find('\t');
        if (tab != std::string::npos && tab > 0) out.push_back(l.substr(0, tab));
    }
    return out;
}

AccountCredentials unlockAccount(const std::string& publicStore, const std::string& privateStore,
                                 const std::string& username, const std::string& password) {
    std::string certLine, certValue, privLine, encrypted;
    if (!findStoreLine(publicStore, username, certLine, certValue) || !findStoreLine(privateStore, username, privLine, encrypted))
        throw WonError("TribesNext account stores are missing or have no entry for " + username);
    AccountCertificate cert = parseCertificate(certLine);
    if (verifyPrivateStorePassword(privateStore, cert.username, password) != StoreCheck::Valid)
        throw WonError("Unable to unlock existing TribesNext account");
    const std::string text = decodeStoreValue(encrypted);
    const size_t colon = text.find(':');
    if (colon == std::string::npos || text.find(':', colon + 1) != std::string::npos)
        throw WonError("Malformed TribesNext private-key entry");
    const std::string nonce = text.substr(0, colon), cipherHex = text.substr(colon + 1);
    const Bytes key = toBytes(sha1Hex(password + nonce));
    const BigInt d = BigInt::fromBytesBE(rc4Drop2048(key, hexDecode(cipherHex)));
    if (d.isZero()) throw WonError("Unlocked TribesNext private exponent is empty");
    const BigInt probe(2);
    if (BigInt::powMod(BigInt::powMod(probe, cert.exponent, cert.modulus), d, cert.modulus) != probe)
        throw WonError("Unlocked TribesNext key does not match its certificate");
    return {cert, d};
}

void storeAccount(const std::string& path, const std::string& username, const std::string& value, bool keyed) {
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos && slash > 0) mkdir(path.substr(0, slash).c_str(), 0755);
    std::vector<std::string> kept;
    bool ok = false;
    const std::string text = readFile(path, ok);
    if (ok)
        for (const std::string& l : lines(text)) {
            const size_t tab = l.find('\t');
            if (tab != std::string::npos && lower(l.substr(0, tab)) == lower(username)) continue;
            if (!l.empty()) kept.push_back(l);
        }
    kept.push_back(keyed ? username + "\t" + value : value);
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) throw WonError("cannot write " + path);
        for (const std::string& l : kept) out << l << "\n";
    }
    chmod(tmp.c_str(), 0600);
    if (rename(tmp.c_str(), path.c_str()) != 0) throw WonError("cannot replace " + path);
}

// ---------------- T2CSRI helpers ----------------

std::string sha1Hex(const std::string& text) { return hexEncode(sha1(toBytes(text))); }

std::string rand64Hex() {
    Bytes b = randomBytes(8);
    return BigInt::fromBytesBE(b).toHex();
}

std::string ipv4Hex(const std::string& dotted) {
    unsigned a, b, c, d;
    char tail;
    if (sscanf(dotted.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
        return "";
    char out[16];
    snprintf(out, sizeof out, "%02x%02x%02x%02x", a, b, c, d);
    return out;
}

std::string hexIpv4(const std::string& hex8) {
    if (hex8.size() != 8 || !isHex(hex8)) return "";
    Bytes b = hexDecode(hex8);
    char out[20];
    snprintf(out, sizeof out, "%d.%d.%d.%d", b[0], b[1], b[2], b[3]);
    return out;
}

std::string rsaModExpHex(const std::string& base, const std::string& exp, const std::string& mod) {
    if (!isHex(base) || !isHex(exp) || !isHex(mod) || base.size() > 4096 || exp.size() > 4096 || mod.size() > 4096) return "";
    const BigInt m = BigInt::fromHex(mod);
    if (m.isZero()) return "";
    return BigInt::powMod(BigInt::fromHex(base), BigInt::fromHex(exp), m).toHex();
}

std::string decryptChallengeHex(const AccountCredentials& cred, const std::string& encryptedHex) {
    if (!isHex(encryptedHex) || encryptedHex.size() > kMaxRsaHexChars) return "";
    const BigInt e = BigInt::fromHex(encryptedHex);
    if (e >= cred.certificate.modulus) return "";
    return BigInt::powMod(e, cred.privateExponent, cred.certificate.modulus).toHex();
}

std::string decryptServerChallenge(const AccountCredentials& cred, const std::string& encryptedHex,
                                   const std::string& clientChallenge) {
    const std::string plain = decryptChallengeHex(cred, encryptedHex);
    if (plain.empty()) throw WonError("Encrypted server challenge could not be decrypted");
    if (lower(plain).rfind(lower(clientChallenge), 0) != 0) throw WonError("Server challenge did not echo the client nonce");
    const std::string half = plain.substr(clientChallenge.size());
    if (half.empty() || !isHex(half)) throw WonError("Malformed server challenge");
    return half;
}

// ---------------- account server ----------------

Bytes recoveryRequest(const std::string& username, const std::string& password, int64_t utc) {
    if (username.empty() || username.find_first_of("\t\r\n") != std::string::npos) throw WonError("Invalid TribesNext username");
    if (password.find_first_of("\r\n") != std::string::npos) throw WonError("Invalid TribesNext password");
    if (utc == 0) utc = (int64_t)time(nullptr);
    const std::string lowerName = lower(username), utcText = std::to_string(utc);
    const std::string authStored = sha1Hex("3.14159265" + lowerName + password);
    const std::string timeNonce = sha1Hex(utcText + lowerName);
    const std::string requestHash = sha1Hex(authStored + timeNonce);
    return toBytes("RECOVER\t" + username + "\t" + utcText + "\t" + requestHash + "\n");
}

void parseRecoveryResponse(const std::string& responseIn, const std::string& expectedUsername, std::string& certificate,
                           std::string& encryptedKey) {
    std::string text = responseIn;
    while (!text.empty() && isspace((unsigned char)text.back())) text.pop_back();
    while (!text.empty() && isspace((unsigned char)text.front())) text.erase(text.begin());
    std::string upper = text;
    for (char& c : upper) c = (char)toupper((unsigned char)c);
    if (upper == "NOTFOUND" || upper == "INVALIDPASSWORD" || upper == "RECOVERERROR") throw WonError(upper);
    auto l = lines(text);
    if (l.size() < 2 || l[0].rfind("CERT:", 0) != 0 || l[1].rfind("EXP:", 0) != 0)
        throw WonError("Malformed TribesNext account recovery response");
    auto trim = [](std::string s) {
        while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
        while (!s.empty() && isspace((unsigned char)s.front())) s.erase(s.begin());
        return s;
    };
    AccountCertificate c = parseCertificate(trim(l[0].substr(5)));
    if (lower(c.username) != lower(expectedUsername)) throw WonError("Recovered certificate account does not match request");
    const std::string enc = trim(l[1].substr(4));
    if (enc.empty() || enc.size() > kMaxCertBytes || enc.find_first_of("\r\n\t") != std::string::npos)
        throw WonError("Malformed encrypted account key");
    certificate = c.wireText;
    encryptedKey = enc;
}

void discoverAuthServer(std::string& host, int& port, int timeoutMs) {
    const std::string body = curlFetcher(std::max(1, timeoutMs / 1000))(kTribesNextAuthLookupUrl);
    for (const std::string& l : lines(body)) {
        std::string address = l.substr(0, l.find('\t'));
        const size_t colon = address.rfind(':');
        if (colon == std::string::npos) continue;
        const std::string p = address.substr(colon + 1);
        if (colon > 0 && !p.empty() && p.find_first_not_of("0123456789") == std::string::npos && atoi(p.c_str()) > 0 &&
            atoi(p.c_str()) <= 65535) {
            host = address.substr(0, colon);
            port = atoi(p.c_str());
            return;
        }
    }
    throw WonError("Official TribesNext auth lookup returned no endpoint");
}

AccountServerExchange tcpAccountServer(const std::string& hostIn, int portIn, int timeoutMs) {
    return [=](const std::string& payload) {
        std::string host = hostIn;
        int port = portIn;
        if (host.empty() || !port) discoverAuthServer(host, port, std::min(timeoutMs, 10000));
        FrameSocket s = FrameSocket::connectTo(host, port, timeoutMs);
        s.setTimeout(700);
        s.sendAll(Bytes(payload.begin(), payload.end()));
        std::string received;
        uint8_t buf[4096];
        while (received.size() < kMaxCertBytes * 2) {
            long n = s.recvSome(buf, sizeof buf);
            if (n <= 0) break;
            received.append((const char*)buf, (size_t)n);
        }
        return received;
    };
}

namespace {

std::string trimSpace(std::string s) {
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    while (!s.empty() && isspace((unsigned char)s.front())) s.erase(s.begin());
    return s;
}

// Checks the certificate/key pair unlocks (against temporary stores) before touching the real stores.
AccountCredentials installChecked(const std::string& username, const std::string& password, const std::string& certificate,
                                  const std::string& encrypted, const std::string& publicStore, const std::string& privateStore) {
    char tmpl[] = "/tmp/torch-tn-XXXXXX";
    if (!mkdtemp(tmpl)) throw WonError("cannot create a temporary directory");
    const std::string dir = tmpl, pub = dir + "/public.store", priv = dir + "/private.store";
    AccountCredentials cred;
    try {
        storeAccount(pub, username, certificate, false);
        storeAccount(priv, username, encrypted, true);
        cred = unlockAccount(pub, priv, username, password);
    } catch (...) {
        unlink(pub.c_str());
        unlink(priv.c_str());
        rmdir(dir.c_str());
        throw;
    }
    unlink(pub.c_str());
    unlink(priv.c_str());
    rmdir(dir.c_str());
    storeAccount(publicStore, username, certificate, false);
    storeAccount(privateStore, username, encrypted, true);
    return cred;
}

}  // namespace

AccountCredentials recoverAccount(const std::string& username, const std::string& password, const std::string& publicStore,
                                  const std::string& privateStore, const AccountServerExchange& exchange) {
    const Bytes request = recoveryRequest(username, password);
    const std::string received = exchange(std::string(request.begin(), request.end()));
    std::string certificate, encrypted;
    parseRecoveryResponse(received, username, certificate, encrypted);
    return installChecked(username, password, certificate, encrypted, publicStore, privateStore);
}

AccountCredentials recoverAccount(const std::string& username, const std::string& password, const std::string& publicStore,
                                  const std::string& privateStore, const std::string& host, int port, int timeoutMs) {
    return recoverAccount(username, password, publicStore, privateStore, tcpAccountServer(host, port, timeoutMs));
}

void validateNewAccountFields(const std::string& username, const std::string& password) {
    bool nameOk = username.size() >= 4 && username.size() <= 16;
    for (unsigned char ch : username) nameOk = nameOk && ch >= 33 && ch <= 126;
    if (!nameOk) throw WonError("Account names must be 4-16 printable ASCII characters");
    bool passwordOk = password.size() >= 6 && password.size() <= 255;
    for (unsigned char ch : password) passwordOk = passwordOk && ch >= 32 && ch <= 126;
    if (!passwordOk) throw WonError("Passwords must be 6-255 printable ASCII characters");
}

AccountKey generateAccountKey(int bits) {
    if (bits != 512 && bits != 768 && bits != 1024) throw WonError("TribesNext account keys must be 512, 768, or 1024 bits");
    const BigInt two(2), three(3);
    auto prime = [&] {
        for (;;) {
            BigInt p = BigInt::randomPrime((size_t)bits / 2);
            if ((p % three) == two) return p;  // gcd(3, p - 1) = 1 so 3 is invertible
        }
    };
    for (;;) {
        BigInt p = prime(), q = prime();
        if (p == q) continue;
        BigInt n = p * q;
        if (n.bitLength() != (size_t)bits) continue;
        AccountKey key;
        key.modulus = n;
        key.privateExponent = BigInt::invMod(three, (p - BigInt(1)) * (q - BigInt(1)));
        return key;
    }
}

std::string privateStoreValue(const std::string& privateExponentHex, const std::string& password) {
    const std::string nonce = sha1Hex(privateExponentHex);
    const Bytes key = toBytes(sha1Hex(password + nonce));
    return nonce + ":" + hexEncode(rc4Drop2048(key, hexDecode(privateExponentHex)));
}

AccountCredentials createAccount(const std::string& username, const std::string& password, const std::string& publicStore,
                                 const std::string& privateStore, const AccountServerExchange& exchange, int keyBits) {
    validateNewAccountFields(username, password);
    std::string ignoredLine, ignoredValue;
    if (findStoreLine(publicStore, username, ignoredLine, ignoredValue) || privateStoreContains(privateStore, username))
        throw WonError("An account with that name is already installed locally");

    const std::string nameStatus = trimSpace(exchange("NAME\t" + username + "\n"));
    if (nameStatus != "SUCCESS") {
        static const std::map<std::string, std::string> errors = {{"TOOSHORT", "Account name is too short"},
                                                                  {"TOOLONG", "Account name is too long"},
                                                                  {"INVALID", "Account name is not accepted"},
                                                                  {"TAKEN", "Account name is already taken"}};
        auto it = errors.find(nameStatus);
        throw AccountServerError(it == errors.end() ? "Authentication server name check failed" : it->second, nameStatus);
    }

    AccountKey key = generateAccountKey(keyBits);
    const std::string exponentHex = "3", modulusHex = key.modulus.toHex();
    std::string privateHex = key.privateExponent.toHex();
    if (privateHex.size() % 2) privateHex = "0" + privateHex;
    const std::string encryptedPrivate = privateStoreValue(privateHex, password);
    const std::string authHash = sha1Hex("3.14159265" + lower(username) + password);
    const std::string signedFields = username + "\t" + exponentHex + "\t" + modulusHex + "\t" + encryptedPrivate + "\t" + authHash;
    const std::string signature =
        BigInt::powMod(BigInt::fromHex(sha1Hex(signedFields)), key.privateExponent, key.modulus).toHex();
    const std::string response = exchange("SIGN\t" + signedFields + "\t" + signature + "\n");

    AccountCertificate certificate;
    try {
        certificate = parseCertificate(response);
    } catch (const WonError&) {
        static const std::map<std::string, std::string> errors = {
            {"REJECTED", "Authentication server rejected this registration"},
            {"INVALIDNAME", "Authentication server rejected the account name"},
            {"SIGNERROR", "Authentication server rejected the signed request"}};
        std::string status = trimSpace(response);
        for (char& ch : status) ch = (char)toupper((unsigned char)ch);
        auto it = errors.find(status);
        throw AccountServerError(it == errors.end() ? "Malformed account registration response" : it->second, status);
    }
    if (lower(certificate.username) != lower(username) || certificate.exponent != BigInt(3) || certificate.modulus != key.modulus)
        throw WonError("Authentication server returned a certificate for a different key");
    return installChecked(username, password, certificate.wireText, encryptedPrivate, publicStore, privateStore);
}

AccountCredentials createAccount(const std::string& username, const std::string& password, const std::string& publicStore,
                                 const std::string& privateStore, const std::string& host, int port, int keyBits, int timeoutMs) {
    return createAccount(username, password, publicStore, privateStore, tcpAccountServer(host, port, timeoutMs), keyBits);
}

}  // namespace won
