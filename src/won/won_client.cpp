#include "won/won_client.h"

#include "won/hash.h"

#include <algorithm>

namespace won {

std::string authStatusCode(int status) {
    switch (status) {
    case 0: return "";
    case -1506: return "WS_AuthServ_UserNotFound";
    case -1507: return "WS_AuthServ_BadPassword";
    default: return "WS_AuthServ_Failed";
    }
}

void parseAuthInfoBlob(const Bytes& blob, std::string& warrior, std::vector<AuthTribe>& tribes) {
    Reader r(blob);
    const uint32_t count = r.u8();
    tribes.clear();
    for (uint32_t i = 0; i < count; ++i) {
        AuthTribe t;
        t.id = r.u32();
        t.tag = toString(r.take(r.u16()));
        t.append = r.u8() != 0;
        t.name = toString(r.take(r.u16()));
        t.rank = r.u32();
        if (t.rank > 9) t.title = toString(r.take(r.u16()));
        tribes.push_back(t);
    }
    warrior = toString(r.take(r.u16()));
}

namespace {

LoginOutcome fail(const std::string& error, int status = 0) {
    LoginOutcome o;
    o.error = error;
    o.status = status;
    o.code = status ? authStatusCode(status) : "WS_TimedOut";
    return o;
}

// Key block: body | signature. Returns the auth public key.
DsaKey verifyKeyBlock(const Bytes& block, const DsaKey& root) {
    const size_t width = (root.q.bitLength() + 7) / 8;
    if (block.size() < 2 * width + 18) throw WonError("short key block");
    Bytes body = slice(block, 0, block.size() - 2 * width);
    if (!verify(root, body, slice(block, block.size() - 2 * width))) throw WonError("key block signature invalid");
    Reader r(body);
    if (r.u16() != 1) throw WonError("unsupported key block family");
    r.u32();
    r.u32();
    r.u16();
    r.u16();
    return readDerPublic(r.take(r.u16()));
}

bool verifyCertificate(const Bytes& cert, const DsaKey& authKey) {
    const size_t width = (authKey.q.bitLength() + 7) / 8;
    if (cert.size() < 2 * width) return false;
    return verify(authKey, slice(cert, 0, cert.size() - 2 * width), slice(cert, cert.size() - 2 * width));
}

DsaKey parsePrivateComponents(const Bytes& block) {
    if (block.empty() || block[0] != 0) throw WonError("bad private key block");
    size_t off = 1;
    BigInt v[5];
    for (BigInt& n : v) {
        if (off + 2 > block.size() || block[off] != 2) throw WonError("bad private key integer");
        size_t len = block[off + 1];
        off += 2;
        if (len & 0x80) {
            size_t c = len & 0x7f;
            len = 0;
            for (size_t i = 0; i < c; ++i) len = (len << 8) | block.at(off + i);
            off += c;
        }
        if (off + len > block.size()) throw WonError("short private key integer");
        n = BigInt::fromBytesBE(&block[off], len);
        off += len;
    }
    DsaKey k;
    k.p = v[0]; k.q = v[1]; k.g = v[2]; k.y = v[3]; k.x = v[4];
    return k;
}

}  // namespace

LoginOutcome wonLogin(const LoginRequest& req) {
    try {
        FrameSocket s = FrameSocket::connectTo(req.host, req.port, req.timeoutMs);
        Bytes payload;

        Bytes hello;
        put8(hello, 5); putLE16(hello, 12); putLE16(hello, 1);
        s.sendFrame(hello);
        if (!s.recvFrame(payload)) return fail("auth server closed the connection");
        Reader kr(payload);
        if (kr.u8() != 5 || kr.u16() != 12 || kr.u16() != 2) return fail("unexpected key block reply");
        if ((int16_t)kr.u16() != 0) return fail("key block refused");
        const DsaKey authKey = verifyKeyBlock(kr.take(kr.u16()), req.rootPublic);

        // Login data: session key echo | block id | kind | user | password | flags | client.
        const size_t width = (authKey.p.bitLength() + 7) / 8;
        const size_t keyLen = std::min<size_t>(16, width - 3);
        const Bytes sessionKey = randomBytes(keyLen);
        Bytes data(sessionKey.begin(), sessionKey.begin() + 2);
        putLE16(data, 1);
        putLE32(data, 14);
        putWide(data, req.username);
        putWide(data, req.password);
        putLE16(data, 0);
        putLE16(data, 0);
        putWide(data, req.client);
        Bytes wrapped = sessionKey;
        wrapped.push_back((uint8_t)keyLen);
        // ElGamal-wrap session key || length into one block (decryptWonLoginData's inverse).
        BigInt message = BigInt::fromBytesBE(wrapped);
        if (message >= authKey.p) return fail("session key does not fit the auth key");
        BigInt e = BigInt::randomBelow(authKey.q - BigInt(1)) + BigInt(1);
        Bytes encKey;
        putLE32(encKey, 1);
        putBytes(encKey, BigInt::powMod(authKey.g, e, authKey.p).toBytesBE(width));
        putBytes(encKey, BigInt::mulMod(message, BigInt::powMod(authKey.y, e, authKey.p), authKey.p).toBytesBE(width));
        Bytes encData = encryptWonCryptTransform(sessionKey, data);
        Bytes login;
        put8(login, 5); putLE16(login, 12); putLE16(login, 3);
        putLE16(login, 1);
        putLE16(login, (uint32_t)encKey.size()); putBytes(login, encKey);
        putLE16(login, (uint32_t)encData.size()); putBytes(login, encData);
        s.sendFrame(login);

        if (!s.recvFrame(payload)) return fail("auth server closed the connection");
        Reader cr(payload);
        if (cr.u8() != 5 || cr.u16() != 12) return fail("unexpected login reply");
        const uint32_t msg = cr.u16();
        if (msg == 6) {
            const int status = (int16_t)cr.u16();
            return fail("login rejected", status ? status : -1);
        }
        if (msg != 4) return fail("unexpected login reply message");
        Bytes challenge = decryptWonCryptTransform(sessionKey, cr.take(cr.u16()));
        if (challenge.empty()) return fail("empty auth challenge");

        Bytes cipher = encryptWonCryptTransform(sessionKey, Bytes{0});
        Bytes response;
        put8(response, 5); putLE16(response, 12); putLE16(response, 5);
        putLE16(response, (uint32_t)cipher.size()); putBytes(response, cipher);
        s.sendFrame(response);

        if (!s.recvFrame(payload)) return fail("auth server closed the connection");
        if (payload.size() < 8 || payload[0] != 5 || getLE16(payload, 1) != 12 || getLE16(payload, 3) != 6)
            return fail("unexpected Auth1 reply");
        const int status = (int16_t)getLE16(payload, 5);
        if (status != 0) return fail("login rejected", status);

        // Header(8) | count | { type [subtype] u16 len data }* | CryptTransform tail.
        const size_t count = payload.at(8);
        size_t off = 9;
        for (size_t i = 0; i < count; ++i) {
            const size_t len = getLE16(payload, off + 1);
            off += 3 + len;
            if (off > payload.size()) return fail("truncated Auth1 reply");
        }
        LoginOutcome out;
        Auth1Material material = auth1LoginMaterial(payload);
        out.clientKey = material.clientKey;
        out.auth2Certificate = material.auth2Certificate;
        if (!verifyCertificate(material.auth2Certificate, authKey)) return fail("Auth2 certificate signature invalid");

        Bytes tail = slice(payload, off);
        Bytes entries = decryptWonCryptTransform(sessionKey, tail);
        Reader er(entries);
        bool confirmed = false;
        while (!er.atEnd()) {
            const uint32_t tag = er.u8();
            if (tag == 2) {
                er.u8();
                Bytes pk = er.take(er.u16());
                DsaKey full = parsePrivateComponents(pk);
                if (BigInt::powMod(full.g, full.x, full.p) != full.y) return fail("client private key mismatch");
                out.clientKey = full;
            } else if (tag == 4) {
                Bytes conf = er.take(er.u16());
                confirmed = conf.size() == sessionKey.size() + 2 &&
                            Bytes(conf.begin() + 2, conf.end()) == sessionKey;
            } else {
                break;
            }
        }
        if (!confirmed) return fail("session key confirmation missing");

        // Auth2 certificate: u16 2 | now | expires | u16 count | { u16 type, u16 len, data }*, then signature.
        const size_t sigWidth = 2 * ((authKey.q.bitLength() + 7) / 8);
        Reader c2(slice(material.auth2Certificate, 0, material.auth2Certificate.size() - sigWidth));
        c2.u16(); c2.u32(); c2.u32();
        const uint32_t entriesN = c2.u16();
        for (uint32_t i = 0; i < entriesN; ++i) {
            const uint32_t type = c2.u16();
            Bytes d = c2.take(c2.u16());
            Reader dr(d);
            if (type == 0) {
                out.userId = dr.u32();
                dr.take(dr.u16());
                out.name = utf8FromUtf16le(dr.take((size_t)dr.u16() * 2));
            } else if (type == 1) {
                dr.u32();
                Bytes blob = dr.take(dr.u16());
                parseAuthInfoBlob(blob, out.warrior, out.tribes);
            }
        }
        out.ok = true;
        out.reply = payload;
        out.sessionKey = sessionKey;
        return out;
    } catch (const WonError& e) {
        return fail(e.what());
    }
}

std::string ircCertToken() {
    Bytes m;
    putLE32(m, 0xcb);
    putLE32(m, 0x32);
    putBytes(m, Bytes{0x02, 0x01, 0x00, 0x00, 0x00, 0x00});
    return encodeWonToken(m);
}

std::string ircChallengeResponse(const std::string& cb33, const LoginOutcome& login) {
    try {
        if (!login.ok || !login.clientKey.hasPrivate()) return "";
        parseWonIrcChallenge(cb33);  // must be a CB33 challenge
        decryptWonIrcChallenge(cb33, login.clientKey);  // and one this client can open
        // The server checks the proof against the Auth1 session key: u16 len | key | key, under the client key.
        Bytes plain;
        putLE16(plain, (uint32_t)login.sessionKey.size());
        putBytes(plain, login.sessionKey);
        putBytes(plain, login.sessionKey);
        Bytes enc = encryptElgamalChallenge(login.clientKey, plain);
        Bytes m;
        putLE32(m, 0xcb);
        putLE32(m, 0x34);
        putLE16(m, (uint32_t)enc.size());
        putBytes(m, enc);
        return encodeWonToken(m);
    } catch (const WonError&) {
        return "";
    }
}

bool ircVerifyReply(const std::string& cb35, const LoginOutcome& login) {
    try {
        if (!login.ok || !login.clientKey.hasPrivate()) return false;
        IrcToken t = parseWonIrcToken(cb35);
        if (t.subtype != 0x35 || t.payload.size() < 4) return false;
        const size_t len = getLE16(t.payload, 2);
        Bytes plain = decryptElgamalChallengeChunks(login.clientKey, slice(t.payload, 4, len));
        return plain.size() > 2 && getLE16(plain, 0) == plain.size() - 2;
    } catch (const WonError&) {
        return false;
    }
}

LoginOutcome wonLoginViaDirectory(const std::string& directoryHost, int directoryPort, LoginRequest request) {
    try {
        auto entries = directoryLookup(directoryHost, directoryPort, "/TitanServers/Auth", request.timeoutMs);
        if (entries.empty()) return fail("directory lists no auth server");
        request.host = entries[0].address;
        request.port = entries[0].port;
    } catch (const WonError& e) {
        return fail(e.what());
    }
    return wonLogin(request);
}

}  // namespace won
