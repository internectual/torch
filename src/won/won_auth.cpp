// Auth service (wonemu.py AuthHandler :2885): key block, login envelope,
// encrypted challenge, Auth1 reply.
#include "won/hash.h"
#include "won/won_emulator.h"

#include <ctime>

namespace won {

namespace {

constexpr int kStatusUserNotFound = -1506, kStatusBadPassword = -1507;

Bytes statusFrame(int status) {
    Bytes b;
    put8(b, 5);
    putLE16(b, 12);
    putLE16(b, 6);
    putLE16(b, (uint32_t)(status & 0xffff));
    return b;
}

struct LoginFields {
    std::string username, password, client;
};

// parse_login_payload
LoginFields parseLoginPayload(const Bytes& payload, const Bytes& sessionKey) {
    Reader r(payload);
    Bytes echo = r.take(2);
    if (echo != Bytes(sessionKey.begin(), sessionKey.begin() + 2))
        throw WonError("Login payload session-key echo mismatch");
    if (r.u16() != 1) throw WonError("Unsupported login key-block id");
    const uint32_t kind = r.u32();
    if (kind != 14 && kind != 15) throw WonError("Unknown native login payload type");
    LoginFields f;
    f.username = r.wide();
    f.password = r.wide();
    r.u16();
    r.u16();
    f.client = r.wide();
    // Some client builds append login extensions; ignore the opaque tail.
    return f;
}

bool isLoopback(const std::string& ip) { return ip.rfind("127.", 0) == 0; }

}  // namespace

void handleAuthConnection(Emulator& emu, FrameSocket& sock, const std::string& peerIp) {
    emu.dropAuthSession(peerIp);
    Bytes sessionKey;
    std::string loginName;
    AuthResult identity;
    Bytes payload;
    while (sock.recvFrame(payload)) {
        if (payload.size() < 5) throw WonError("Truncated authentication header");
        Reader hr(payload);
        const uint32_t header = hr.u8(), service = hr.u16(), message = hr.u16();
        if (header != 5 || service != 12) return;

        if (message == 1 && payload.size() == 5) {
            Bytes block = keyBlock(emu.keys(), (int64_t)time(nullptr));
            Bytes reply;
            put8(reply, 5);
            putLE16(reply, 12);
            putLE16(reply, 2);
            putLE16(reply, 0);
            putLE16(reply, (uint32_t)block.size());
            putBytes(reply, block);
            sock.sendFrame(reply);
            continue;
        }

        if (message == 3) {
            bool accepted = false, decoded = false;
            AuthResult result;
            try {
                Reader r(payload);
                r.take(5);
                if (r.u16() != 1) throw WonError("Unsupported authentication key-block id");
                Bytes encryptedKey = r.take(r.u16());
                Bytes encryptedData = r.take(r.u16());
                if (!r.atEnd()) throw WonError("Trailing login request bytes");
                LoginData ld = decryptWonLoginData(emu.keys().auth, encryptedKey, encryptedData);
                LoginFields f = parseLoginPayload(ld.data, ld.sessionKey);
                if (emu.config().acceptServerLogin && f.client == "Tribes2Server" && f.username == f.client &&
                    f.password == f.client) {
                    result.outcome = AuthOutcome::Valid;
                    result.provider = "server";
                    result.canonicalName = f.username;
                } else {
                    result = emu.authenticate(f.username, f.password, isLoopback(peerIp));
                }
                decoded = true;
                {
                    // Never the name or password: the outcome, where the account came from, and the client build.
                    Json ev = Json::object();
                    ev.set("peer", peerIp);
                    ev.set("account_validation", result.outcome == AuthOutcome::Valid ? "valid" : result.outcome == AuthOutcome::Invalid ? "invalid" : "account_missing");
                    ev.set("credential_source", result.provider);
                    ev.set("client_identifier", f.client);
                    emu.log().event("login_envelope", ev);
                }
                if (result.outcome == AuthOutcome::Valid) {
                    sessionKey = ld.sessionKey;
                    loginName = result.canonicalName;
                    identity = result;
                    Bytes challenge = randomBytes(16);
                    Bytes cipher = encryptWonCryptTransform(sessionKey, challenge);
                    Bytes reply;
                    put8(reply, 5);
                    putLE16(reply, 12);
                    putLE16(reply, 4);
                    putLE16(reply, (uint32_t)cipher.size());
                    putBytes(reply, cipher);
                    sock.sendFrame(reply);
                    accepted = true;
                }
            } catch (const WonError& e) {
                Json ev = Json::object();
                ev.set("peer", peerIp);
                ev.set("login_data_error", e.what());
                emu.log().event("login_decode_error", ev);
                result = AuthResult{};
            }
            if (accepted) continue;
            // AUTH_REJECTION_STATUS: a missing account is -1506, a wrong password -1507,
            // anything undecodable -1.
            int status = -1;
            if (decoded) status = result.outcome == AuthOutcome::Invalid ? kStatusBadPassword : kStatusUserNotFound;
            sock.sendFrame(statusFrame(status));
            return;
        }

        if (message == 5 && !sessionKey.empty()) {
            Reader r(payload);
            r.take(5);
            Bytes cipher = r.take(r.u16());
            if (!r.atEnd()) throw WonError("Trailing bytes in auth challenge response");
            Bytes response = decryptWonCryptTransform(sessionKey, cipher);
            if (response == Bytes{0} && !loginName.empty()) {
                const uint32_t userId = identity.userId ? identity.userId : localAuthUserId(loginName);
                identity.tribes = emu.authInfoTribes(loginName, identity.provider, identity.credentials.get());
                Auth1Reply a = auth1LoginReply(emu.keys(), sessionKey, loginName, (int64_t)time(nullptr),
                                               nullptr, userId, identity.tribes);
                AuthSession s;
                s.username = loginName;
                s.userId = userId;
                s.sessionKey = sessionKey;
                s.reply = a.reply;
                s.clientKey = a.clientKey;
                s.provider = identity.provider;
                s.tribesnext = identity.credentials;
                emu.sessionBackends(identity.provider, identity.credentials != nullptr, s.community, s.chatKind, s.chatAddress);
                // A native community session has a profile from its first login.
                if (s.community == "native" && identity.provider != "server") {
                    try { emu.community()->ensureProfile(loginName, emu.authUserId(loginName, identity.provider)); } catch (const WonError&) {}
                }
                emu.registerAuthSession(peerIp, s);
                {
                    Json ev = Json::object();
                    ev.set("peer", peerIp);
                    ev.set("provider", identity.provider);
                    ev.set("community", s.community);
                    ev.set("tribes", (int64_t)identity.tribes.size());
                    emu.log().event("auth_identity_selected", ev);
                }
                sock.sendFrame(a.reply);
            } else {
                sock.sendFrame(statusFrame(-1));
            }
            return;
        }
        return;  // unhandled message
    }
}

}  // namespace won
