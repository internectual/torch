#include "won/won_dbproxy.h"

#include "won/hash.h"

namespace won {

namespace {
constexpr uint32_t kProductData = 0x62, kSendInfo = 1;

// WON data objects: kind 1 is u16 key + bool; kind 2 is u16 key + blob.
void readDataObjects(Reader& r, std::map<uint32_t, bool>& flags, std::map<uint32_t, Bytes>& blobs) {
    const uint32_t count = r.u16();
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t kind = r.u16();
        Bytes d = r.take(r.u16());
        Reader dr(d);
        const uint32_t key = dr.u16();
        if (kind == 1) flags[key] = dr.remaining() ? dr.u8() != 0 : false;
        else if (kind == 2) blobs[key] = dr.take(dr.remaining());
    }
}

std::string asciiField(Reader& r) { return toString(r.take(r.u16())); }

bool isLoopback(const std::string& ip) { return ip.rfind("127.", 0) == 0; }
}  // namespace

Bytes dbproxyReply(uint32_t message, uint32_t sub, int status, const std::string& text, const Bytes& body) {
    Bytes b;
    put8(b, 5);
    putLE16(b, kDbproxyService);
    putLE16(b, message);
    putLE16(b, sub);
    putLE16(b, (uint32_t)(status & 0xffff));
    putLE16(b, (uint32_t)text.size());
    putBytes(b, toBytes(text));
    put8(b, 0x80);
    putBytes(b, body);
    return b;
}

StockAccountFields parseDbproxyCreateAccount(const Bytes& message) {
    Reader r(slice(message, 7));
    StockAccountFields f;
    f.login = r.wide();
    f.password = r.wide();
    f.email = asciiField(r);
    std::map<uint32_t, bool> flags;
    std::map<uint32_t, Bytes> blobs;
    readDataObjects(r, flags, blobs);
    Bytes product = blobs.count(kProductData) ? blobs[kProductData] : Bytes();
    Reader pr(product);
    f.cdKey = toString(pr.take(pr.u8()));
    f.warrior = toString(pr.take(pr.u8()));  // Latin-1 bytes
    f.sendInfo = flags.count(kSendInfo) && flags[kSendInfo];
    return f;
}

StockAccountFields parseDbproxyUpdateAccount(const Bytes& message) {
    Reader r(slice(message, 7));
    StockAccountFields f;
    f.password = r.wide();
    f.email = asciiField(r);
    std::map<uint32_t, bool> flags;
    std::map<uint32_t, Bytes> blobs;
    readDataObjects(r, flags, blobs);
    f.sendInfo = flags.count(kSendInfo) && flags[kSendInfo];
    return f;
}

Bytes accountInfoBody(const std::string& email, bool sendInfo) {
    std::string e = email.substr(0, 255);
    Bytes b;
    put8(b, (uint32_t)e.size());
    putBytes(b, toBytes(e));
    putLE16(b, 1);  // one data object
    putLE16(b, 1);  // kind: flag
    putLE16(b, 3);
    putLE16(b, kSendInfo);
    put8(b, sendInfo ? 1 : 0);
    return b;
}

// ---------------- server ----------------

namespace {

// Returns the reply to an account request, or an empty optional-like (false) for an unknown message.
bool accountRequest(Emulator& emu, const std::string& peerIp, const Bytes& message, bool encrypted,
                    const PeerSession* peer, Bytes& reply) {
    Reader r(message);
    if (r.u8() != 5 || r.u16() != kDbproxyService || r.u16() != kDbproxyRequest) return false;
    const uint32_t sub = r.u16();
    const bool thisMachine = isLoopback(peerIp);
    int status = 0;
    std::string text;
    Bytes body;
    if (sub == kDbproxyAccountLookup) {
        Reader nr(slice(message, 7));
        const std::string username = nr.wide();
        if (emu.accountExists(username)) {
            putLE32(body, emu.accountUserId(username));
        } else {
            status = -1;
            text = "User not found";
        }
    } else if (sub == kDbproxyCreateAccount && encrypted) {
        auto res = emu.createStockAccount(parseDbproxyCreateAccount(message), thisMachine);
        status = res.first;
        text = res.second;
    } else if (sub == kDbproxyAccountInfo && peer) {
        auto info = emu.community()->accountInfo(peer->username);
        body = accountInfoBody(info ? info->email : "", info && info->sendInfo);
    } else if (sub == kDbproxyUpdateAccount && peer) {
        auto res = emu.updateStockAccount(*peer, parseDbproxyUpdateAccount(message));
        status = res.first;
        text = res.second;
    } else if (sub == kDbproxyPasswordEmail) {
        Reader nr(slice(message, 7));
        // No mail is ever sent; say whether the name exists, nothing more.
        status = emu.accountExists(nr.wide()) ? kDbNoModule : kDbUserDoesNotExist;
    } else if (sub == kDbproxyLoginNameEmail) {
        status = kDbNoModule;
    } else {
        return false;
    }
    reply = dbproxyReply(kDbproxyRequest, sub + 1, status, text, body);
    return true;
}

}  // namespace

void handleDbproxyConnection(Emulator& emu, FrameSocket& sock, const std::string& peerIp) {
    Bytes wrappedKey;
    bool haveWrapped = false;
    Bytes challenge;
    Bytes payload;
    while (sock.recvFrame(payload)) {
        if (payload.empty()) return;
        Bytes reply;
        if (payload[0] == 0xcb) {  // peer authentication
            if (payload.size() < 8) return;
            const uint32_t subtype = getLE32(payload, 4);
            AuthSession session;
            if (!emu.findAuthSession(peerIp, session)) return;
            const DsaKey clientKey = auth1LoginMaterial(session.reply).clientKey;
            if (subtype == 0x32) {
                challenge = randomBytes(8);
                const int64_t now = (int64_t)time(nullptr);
                Bytes certificate = auth1CertificateFor(emu.keys().auth, emu.dbproxyKey(), 1, now, now + 86400);
                sock.sendFrame(wonPeerChallenge(clientKey, challenge, certificate));
            } else if (subtype == 0x34 && !challenge.empty()) {
                Bytes secret = wonPeerResponseSecret(payload, emu.dbproxyKey(), challenge);
                emu.openPeerSession(peerIp, challenge, session);
                {
                    Json ev = Json::object();
                    ev.set("peer", peerIp);
                    ev.set("provider", session.provider);
                    emu.log().event("dbproxy_peer_authenticated", ev);
                }
                sock.sendFrame(wonPeerComplete(clientKey, secret));
            } else {
                return;
            }
            continue;
        }
        if (payload[0] == kWonPeerEncrypted) {  // a message inside the peer session
            PeerSession peer;
            if (!emu.peerSession(peerIp, peer)) return;
            PeerMessage m = decryptWonPeerMessage(peer.key, payload);
            uint32_t replySequence = 0;
            if (!emu.advancePeerSequence(peerIp, m.sequence, replySequence)) return;
            Bytes plain;
            if (!accountRequest(emu, peerIp, m.message, false, &peer, plain)) return;
            sock.sendFrame(encryptWonPeerMessage(peer.key, m.sessionId, replySequence, plain));
            continue;
        }
        Reader hr(payload);
        if (hr.u8() != 5 || hr.u16() != kDbproxyService) return;
        const uint32_t message = hr.u16();
        if (message == kDbproxyKeyRequest) {
            Bytes key = publicKeyDer(emu.dbproxyKey());
            Bytes r;
            put8(r, 5); putLE16(r, kDbproxyService); putLE16(r, 3);
            putLE16(r, 0); putLE16(r, 0); putLE16(r, 0); put8(r, 0x80);
            putLE16(r, (uint32_t)key.size());
            putBytes(r, key);
            sock.sendFrame(r);
        } else if (message == kDbproxySessionKey) {
            Reader kr(slice(payload, 7));
            wrappedKey = kr.take(kr.u16());
            haveWrapped = true;
        } else if (message == kDbproxyEncrypted && haveWrapped) {
            LoginData ld = decryptWonLoginData(emu.dbproxyKey(), wrappedKey, slice(payload, 7));
            if (!accountRequest(emu, peerIp, ld.data, true, nullptr, reply)) return;
            sock.sendFrame(reply);
        } else if (message == kDbproxyRequest) {
            if (!accountRequest(emu, peerIp, payload, false, nullptr, reply)) return;
            sock.sendFrame(reply);
        } else {
            return;
        }
    }
}

// ---------------- client ----------------

namespace {

DbproxyResult parseReply(const Bytes& payload, uint32_t expectSub) {
    DbproxyResult res;
    Reader r(payload);
    if (r.u8() != 5 || r.u16() != kDbproxyService || r.u16() != kDbproxyRequest) {
        res.error = "unexpected DBProxy reply";
        return res;
    }
    const uint32_t sub = r.u16();
    res.status = (int16_t)r.u16();
    res.text = toString(r.take(r.u16()));
    if (r.u8() != 0x80 || sub != expectSub) {
        res.error = "malformed DBProxy reply";
        return res;
    }
    res.body = r.take(r.remaining());
    res.ok = true;
    return res;
}

Bytes createMessage(const StockAccountFields& f) {
    Bytes product;
    put8(product, (uint32_t)f.cdKey.size());
    putBytes(product, toBytes(f.cdKey));
    put8(product, (uint32_t)f.warrior.size());
    putBytes(product, toBytes(f.warrior));
    Bytes m;
    put8(m, 5); putLE16(m, kDbproxyService); putLE16(m, kDbproxyRequest); putLE16(m, kDbproxyCreateAccount);
    putWide(m, f.login);
    putWide(m, f.password);
    putLE16(m, (uint32_t)f.email.size());
    putBytes(m, toBytes(f.email));
    putLE16(m, 2);
    putLE16(m, 1); putLE16(m, 3); putLE16(m, kSendInfo); put8(m, f.sendInfo ? 1 : 0);
    putLE16(m, 2); putLE16(m, (uint32_t)product.size() + 2); putLE16(m, kProductData); putBytes(m, product);
    return m;
}

}  // namespace

DbproxyResult dbproxyCreateAccount(const std::string& host, int port, const StockAccountFields& fields, int timeoutMs) {
    try {
        FrameSocket s = FrameSocket::connectTo(host, port, timeoutMs);
        Bytes req;
        put8(req, 5); putLE16(req, kDbproxyService); putLE16(req, kDbproxyKeyRequest); putLE16(req, 1);
        s.sendFrame(req);
        Bytes payload;
        if (!s.recvFrame(payload)) return {false, 0, "", "DBProxy closed the connection", {}};
        Reader r(payload);
        if (r.u8() != 5 || r.u16() != kDbproxyService || r.u16() != 3) return {false, 0, "", "unexpected key reply", {}};
        r.take(2 + 2 + 2 + 1);  // sub, status, text length, 0x80
        const DsaKey server = readDerPublic(r.take(r.u16()));

        const Bytes sessionKey = randomBytes(8);
        Bytes wrapped = encryptElgamalChallenge(server, sessionKey);
        Bytes m4;
        put8(m4, 5); putLE16(m4, kDbproxyService); putLE16(m4, kDbproxySessionKey); putLE16(m4, 1);
        putLE16(m4, (uint32_t)wrapped.size());
        putBytes(m4, wrapped);
        s.sendFrame(m4);

        Bytes m5;
        put8(m5, 5); putLE16(m5, kDbproxyService); putLE16(m5, kDbproxyEncrypted); putLE16(m5, 1);
        putBytes(m5, encryptWonCryptTransform(sessionKey, createMessage(fields)));
        s.sendFrame(m5);
        if (!s.recvFrame(payload)) return {false, 0, "", "DBProxy closed the connection", {}};
        return parseReply(payload, kDbproxyCreateAccount + 1);
    } catch (const WonError& e) {
        return {false, 0, "", e.what(), {}};
    }
}

DbproxyResult dbproxyLookup(const std::string& host, int port, const std::string& username, int timeoutMs) {
    try {
        FrameSocket s = FrameSocket::connectTo(host, port, timeoutMs);
        Bytes m;
        put8(m, 5); putLE16(m, kDbproxyService); putLE16(m, kDbproxyRequest); putLE16(m, kDbproxyAccountLookup);
        putWide(m, username);
        s.sendFrame(m);
        Bytes payload;
        if (!s.recvFrame(payload)) return {false, 0, "", "DBProxy closed the connection", {}};
        return parseReply(payload, kDbproxyAccountLookup + 1);
    } catch (const WonError& e) {
        return {false, 0, "", e.what(), {}};
    }
}

DbproxyPeer DbproxyPeer::open(const std::string& host, int port, const LoginOutcome& login, int timeoutMs) {
    DbproxyPeer p;
    p.host_ = host;
    p.port_ = port;
    p.timeoutMs_ = timeoutMs;
    FrameSocket s = FrameSocket::connectTo(host, port, timeoutMs);
    Bytes hello;
    putLE32(hello, 0xcb);
    putLE32(hello, 0x32);
    putBytes(hello, Bytes{0x02, 0x01, 0x00, 0x00, 0x00, 0x00});
    s.sendFrame(hello);
    Bytes payload;
    if (!s.recvFrame(payload)) throw WonError("DBProxy closed the connection");
    DecryptedIrcChallenge dc = decryptWonIrcChallenge(encodeWonToken(payload), login.clientKey);
    const Bytes& cert = dc.context;
    if (cert.size() < 22) throw WonError("short DBProxy certificate");
    const DsaKey server = readDerPublic(slice(cert, 22, getLE16(cert, 20)));
    Bytes secret = randomBytes(8);
    Bytes plain;
    putLE16(plain, (uint32_t)dc.challenge.size());
    putBytes(plain, dc.challenge);
    putBytes(plain, secret);
    Bytes proof = encryptElgamalChallenge(server, plain);
    Bytes m;
    putLE32(m, 0xcb);
    putLE32(m, 0x34);
    putLE16(m, (uint32_t)proof.size());
    putBytes(m, proof);
    s.sendFrame(m);
    if (!s.recvFrame(payload) || payload.size() < 8 || getLE32(payload, 4) != 0x35)
        throw WonError("DBProxy peer authentication failed");
    p.key_ = dc.challenge;
    return p;
}

DbproxyResult DbproxyPeer::request(const Bytes& message) {
    try {
        FrameSocket s = FrameSocket::connectTo(host_, port_, timeoutMs_);
        ++sequence_;
        s.sendFrame(encryptWonPeerMessage(key_, 0, sequence_, message));
        Bytes payload;
        if (!s.recvFrame(payload)) return {false, 0, "", "DBProxy closed the connection", {}};
        PeerMessage m = decryptWonPeerMessage(key_, payload);
        Reader r(m.message);
        r.u8(); r.u16(); r.u16();
        const uint32_t sub = r.u16();
        return parseReply(m.message, sub);
    } catch (const WonError& e) {
        return {false, 0, "", e.what(), {}};
    }
}

DbproxyResult DbproxyPeer::accountInfo() {
    Bytes m;
    put8(m, 5); putLE16(m, kDbproxyService); putLE16(m, kDbproxyRequest); putLE16(m, kDbproxyAccountInfo);
    return request(m);
}

DbproxyResult DbproxyPeer::updateAccount(const StockAccountFields& f) {
    Bytes m;
    put8(m, 5); putLE16(m, kDbproxyService); putLE16(m, kDbproxyRequest); putLE16(m, kDbproxyUpdateAccount);
    putWide(m, f.password);
    putLE16(m, (uint32_t)f.email.size());
    putBytes(m, toBytes(f.email));
    putLE16(m, 1);
    putLE16(m, 1); putLE16(m, 3); putLE16(m, kSendInfo); put8(m, f.sendInfo ? 1 : 0);
    return request(m);
}

}  // namespace won
