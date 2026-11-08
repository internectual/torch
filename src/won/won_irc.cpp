#include "won/won_irc.h"

#include "won/hash.h"
#include "won/won_dbquery.h"
#include "won/won_emulator.h"

#include <algorithm>
#include <atomic>
#include <set>
#include <sys/socket.h>
#include <chrono>

namespace won {

// ---------------- hub ----------------

std::string IrcHub::lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

void IrcHub::add(IrcClient* c) {
    std::lock_guard<std::mutex> lock(mu_);
    byNick_[lower(c->nick)] = c;
}

void IrcHub::remove(IrcClient* c) {
    std::vector<std::pair<IrcClient*, std::string>> notify;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = byNick_.find(lower(c->nick));
        if (it != byNick_.end() && it->second == c) byNick_.erase(it);
        for (const std::string& ch : c->channels) {
            auto m = channels_.find(ch);
            if (m == channels_.end()) continue;
            m->second.erase(c);
            for (IrcClient* other : m->second) notify.push_back({other, ch});
            if (m->second.empty()) channels_.erase(m);
        }
        c->channels.clear();
        for (auto& n : notify) n.first->send(prefix(c) + " QUIT :Connection closed");
    }
}

void IrcHub::join(IrcClient* c, const std::string& channel) {
    std::lock_guard<std::mutex> lock(mu_);
    const std::string key = lower(channel);
    channels_[key].insert(c);
    c->channels.insert(key);
    std::string names;
    for (IrcClient* m : channels_[key]) names += (names.empty() ? "" : " ") + m->nick;
    for (IrcClient* m : channels_[key]) m->send(prefix(c) + " JOIN :" + channel);
    c->send(std::string(":") + kServer + " 353 " + c->nick + " = " + channel + " :" + names);
    c->send(std::string(":") + kServer + " 366 " + c->nick + " " + channel + " :End of /NAMES list.");
    c->send(std::string(":") + kServer + " 331 " + c->nick + " " + channel + " :No topic is set");
}

void IrcHub::part(IrcClient* c, const std::string& channel) {
    std::lock_guard<std::mutex> lock(mu_);
    const std::string key = lower(channel);
    auto m = channels_.find(key);
    c->send(prefix(c) + " PART " + channel);
    if (m == channels_.end()) return;
    m->second.erase(c);
    c->channels.erase(key);
    for (IrcClient* other : m->second) other->send(prefix(c) + " PART " + channel);
    if (m->second.empty()) channels_.erase(m);
}

bool IrcHub::message(IrcClient* from, const std::string& command, const std::string& target, const std::string& text) {
    std::lock_guard<std::mutex> lock(mu_);
    const std::string line = prefix(from) + " " + command + " " + target + " " + text;
    // The sender sees its own line echoed back, as the stock client expects.
    from->send(line);
    if (!target.empty() && (target[0] == '#' || target[0] == '&')) {
        auto m = channels_.find(lower(target));
        if (m == channels_.end()) return false;
        for (IrcClient* other : m->second)
            if (other != from) other->send(line);
        return true;
    }
    auto it = byNick_.find(lower(target));
    if (it == byNick_.end()) return false;
    if (it->second != from) it->second->send(line);
    return true;
}

size_t IrcHub::clientCount() {
    std::lock_guard<std::mutex> lock(mu_);
    return byNick_.size();
}

std::vector<std::string> IrcHub::members(const std::string& channel) {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::string> out;
    auto m = channels_.find(lower(channel));
    if (m != channels_.end())
        for (IrcClient* c : m->second) out.push_back(c->nick);
    return out;
}

// ---------------- connection handler ----------------

namespace {

std::string firstWord(const std::string& s, std::string* rest = nullptr) {
    size_t sp = s.find(' ');
    if (rest) *rest = sp == std::string::npos ? "" : s.substr(sp + 1);
    return s.substr(0, sp);
}

std::string upper(std::string s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    return s;
}

bool parseInt(const std::string& s, int64_t& out) {
    if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos || s.size() > 18) return false;
    out = atoll(s.c_str());
    return true;
}

// Splits "id op [rows]:query" into header fields and the query text.
bool splitHeader(const std::string& args, std::vector<std::string>& fields, std::string& rest) {
    size_t colon = args.find(':');
    if (colon == std::string::npos) return false;
    std::string header = args.substr(0, colon);
    rest = args.substr(colon + 1);
    fields.clear();
    size_t i = 0;
    while (i < header.size()) {
        while (i < header.size() && header[i] == ' ') ++i;
        size_t j = i;
        while (j < header.size() && header[j] != ' ') ++j;
        if (j > i) fields.push_back(header.substr(i, j - i));
        i = j;
    }
    return !fields.empty();
}

// DBQ text unescapes "\\n" to a newline and "\\\\" to a backslash.
std::string unescapeQuery(const std::string& s) {
    std::string a;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == 'n') { a += '\n'; ++i; }
        else a += s[i];
    }
    std::string b;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] == '\\' && i + 1 < a.size() && a[i + 1] == '\\') { b += '\\'; ++i; }
        else b += a[i];
    }
    return b;
}

std::string escapeField(const std::string& v) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        char c = v[i];
        if (c == '\r' || c == '\0') continue;
        if (c == '\\' && i + 1 < v.size() && v[i + 1] == 'S') {  // the reserved \S token becomes \s
            out += "\\\\s";
            ++i;
            continue;
        }
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else out += c;
    }
    return out;
}

}  // namespace

std::string ircNickname(const std::string& username) {
    std::string nick;
    for (char ch : username) {
        if (ch == ' ') ch = '_';
        if (std::string("~@#$!+%/|^{&*()<>").find(ch) != std::string::npos) continue;
        nick += ch;
    }
    if (nick.size() > 30) nick.resize(30);
    return nick.empty() ? "Tribes2Player" : nick;
}

bool ircRelayCommand(const std::string& c) {
    static const std::set<std::string> commands = {"JOIN", "PART", "PRIVMSG", "NOTICE", "NAMES", "TOPIC", "WHO",
                                                   "WHOIS", "AWAY", "MODE", "LIST", "INVITE", "KICK", "ISON"};
    return commands.count(c) != 0;
}

IrcRelay::IrcRelay(const std::string& address, const std::string& nickname, const std::string& ident, Callbacks callbacks)
    : address_(address), nickname_(nickname), ident_(ident), cb_(std::move(callbacks)) {
    const size_t colon = address.rfind(':');
    if (colon == std::string::npos || colon == 0) throw WonError("Invalid IRC endpoint");
    const std::string p = address.substr(colon + 1);
    if (p.empty() || p.find_first_not_of("0123456789") != std::string::npos || atoi(p.c_str()) < 1 || atoi(p.c_str()) > 65535)
        throw WonError("Invalid IRC endpoint");
    host_ = address.substr(0, colon);
    port_ = atoi(p.c_str());
    thread_ = std::thread([this] { run(); });
}

IrcRelay::~IrcRelay() {
    close();
    if (thread_.joinable()) thread_.join();
}

void IrcRelay::sendLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_ || fd_ < 0) return;
    const std::string data = line + "\r\n";
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(fd_, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) return;
        sent += (size_t)n;
    }
}

void IrcRelay::relay(const std::string& line) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!registered_) {
            if (pending_.size() < 50) pending_.push_back(line);
            return;
        }
    }
    sendLine(line);
}

bool IrcRelay::registered() {
    std::lock_guard<std::mutex> lock(mu_);
    return registered_;
}

void IrcRelay::close() {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) return;
    closed_ = true;
    if (fd_ >= 0) ::shutdown(fd_, SHUT_RDWR);  // unblocks the reader; run() closes the descriptor
}

void IrcRelay::run() {
    static const std::set<std::string> hidden = {"001", "002", "003", "004", "005", "250", "251", "252", "253", "254",
                                                 "255", "265", "266", "372", "375", "376", "422"};
    bool wasOpen = true;
    try {
        FrameSocket s = FrameSocket::connectTo(host_, port_, 10000);
        s.setTimeout(500);
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_) return;
            fd_ = s.fd();
        }
        // Declared after the socket, so the descriptor is forgotten before it is closed.
        struct ForgetFd {
            IrcRelay* relay;
            ~ForgetFd() {
                std::lock_guard<std::mutex> lock(relay->mu_);
                relay->fd_ = -1;
            }
        } forget{this};
        sendLine("NICK " + nickname_);
        sendLine("USER " + ident_ + " 0 * :Tribes 2 player");
        std::string buffer;
        int nickAttempts = 0;
        uint8_t buf[4096];
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (closed_) break;
            }
            long n = s.recvSome(buf, sizeof buf);
            if (n == 0) break;
            if (n < 0) continue;
            buffer.append((const char*)buf, (size_t)n);
            if (buffer.size() > 65536) break;
            size_t nl;
            while ((nl = buffer.find('\n')) != std::string::npos) {
                std::string text = buffer.substr(0, nl);
                buffer.erase(0, nl + 1);
                while (!text.empty() && text.back() == '\r') text.pop_back();
                std::vector<std::string> parts;
                for (size_t p = 0;;) {
                    size_t sp = text.find(' ', p);
                    parts.push_back(text.substr(p, sp == std::string::npos ? std::string::npos : sp - p));
                    if (sp == std::string::npos) break;
                    p = sp + 1;
                }
                const std::string command = !text.empty() && text[0] == ':' && parts.size() > 1 ? parts[1] : parts[0];
                if (command == "PING") {
                    sendLine(text.find(' ') != std::string::npos ? "PONG " + text.substr(text.find(' ') + 1) : "PONG");
                    continue;
                }
                if (command == "433" && !registered() && nickAttempts < 3) {
                    ++nickAttempts;
                    nickname_ = (nickname_ + "_").substr(0, 30);
                    sendLine("NICK " + nickname_);
                    continue;
                }
                if (command == "001") {
                    std::vector<std::string> pending;
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        registered_ = true;
                        pending.swap(pending_);
                    }
                    const std::string upstreamNick = parts.size() > 2 ? parts[2] : nickname_;
                    if (cb_.nickChanged) cb_.nickChanged(upstreamNick);
                    for (const std::string& line : pending) sendLine(line);
                }
                if (hidden.count(command)) continue;
                if (cb_.toClient) cb_.toClient(text);
            }
        }
    } catch (const WonError&) {
    }
    bool registered;
    {
        std::lock_guard<std::mutex> lock(mu_);
        wasOpen = !closed_;
        registered = registered_;
        closed_ = true;
    }
    if (wasOpen && cb_.lost) cb_.lost(registered);
}

void handleIrcConnection(Emulator& emu, FrameSocket& sock, const std::string& peerIp) {
    const uint64_t connection = emu.nextConnectionId();
    auto logIrc = [&](const char* name, const char* reason = nullptr) {
        Json ev = Json::object();
        ev.set("service", "irc");
        ev.set("connection", (int64_t)connection);
        ev.set("peer", peerIp);
        if (reason) ev.set("reason", reason);
        emu.log().event(name, ev);
    };
    logIrc("connected");
    std::mutex sendMu;
    auto sendRaw = [&](const std::string& line) {
        std::lock_guard<std::mutex> lock(sendMu);
        Bytes data = toBytes(line + "\r\n");
        sock.sendAll(data);
    };
    AuthSession session;
    if (!emu.findAuthSession(peerIp, session)) {
        sendRaw("ERROR :Authentication required");
        return;
    }
    sock.setTimeout(30000);

    IrcClient client;
    client.send = [&](const std::string& line) {
        try { sendRaw(line); } catch (const WonError&) {}
    };
    bool authenticated = false, challengeSent = false, registered = false, presence = false;
    Bytes ircChallenge;
    std::map<int64_t, std::string> chunks;
    std::set<int64_t> rejected;
    DbSession dbSession;
    dbSession.username = session.username;
    dbSession.provider = session.provider;
    dbSession.userId = session.userId;
    dbSession.community = session.community;
    dbSession.credentials = session.tribesnext;
    // Chat goes to an upstream IRC network when this session's chat backend is a remote TribesNext server.
    std::unique_ptr<IrcRelay> relay;
    std::atomic<bool> relayActive{false};
    std::mutex relayNickMu;
    std::string relayNick;
    std::string pendingPing;
    auto pingSent = std::chrono::steady_clock::now();
    std::string buffer;

    auto sendDbmsg = [&](int64_t id, const std::string& body) {
        const std::string prefix = std::string(":") + IrcHub::kServer + " DBMSG " + std::to_string(id) + " 0 :";
        const size_t maxPayload = std::min<size_t>(400, 510 - prefix.size());
        std::vector<std::string> parts;
        std::string current;
        for (size_t i = 0; i < body.size();) {
            size_t len = 1;
            unsigned char c = (unsigned char)body[i];
            if (c >= 0xF0) len = 4; else if (c >= 0xE0) len = 3; else if (c >= 0xC0) len = 2;
            len = std::min(len, body.size() - i);
            if (!current.empty() && current.size() + len > maxPayload) { parts.push_back(current); current.clear(); }
            current += body.substr(i, len);
            i += len;
        }
        if (!current.empty() || parts.empty()) parts.push_back(current);
        for (size_t i = 0; i < parts.size(); ++i)
            sendRaw(std::string(":") + IrcHub::kServer + " DBMSG " + std::to_string(id) + " " +
                    (i == parts.size() - 1 ? "1" : "0") + " :" + parts[i]);
    };

    auto runQuery = [&](const std::string& args) {
        std::vector<std::string> fields;
        std::string query;
        if (!authenticated || !splitHeader(args, fields, query) || fields.size() < 2) return;
        int64_t id = 0, ordinal = 0;
        std::string op = fields[1];
        bool array = !op.empty() && (op[0] == 'C' || op[0] == 'c');
        if (array) op = op.substr(1);
        if (!parseInt(fields[0], id) || !parseInt(op, ordinal)) return;
        int limit = 100;
        if (fields.size() > 2) {
            int64_t m = 0;
            if (parseInt(fields[2], m)) limit = m <= 0 ? 100 : (int)std::min<int64_t>(m, 100);
        }
        if (!queryAllowedFor(dbSession.community, (int)ordinal, array)) {
            // A TribesNext session answers only the robot handlers and a few native lookups.
            logIrc("irc_rejected", "tribesnext_query_unavailable");
            sendDbmsg(id, "1\tTribesNext community operation unavailable\\S0\\S");
            return;
        }
        DbQuery q{emu, dbSession, connection, unescapeQuery(query), fields, (int)ordinal, array, limit};
        DbResult r = runDbQuery(q);
        {
            Json ev = Json::object();
            ev.set("connection", (int64_t)connection);
            ev.set("query_id", id);
            ev.set("ordinal", ordinal);
            ev.set("array_query", array);
            ev.set("argument_characters", (int64_t)q.arguments.size());
            ev.set("supported", r.supported);
            ev.set("status", (int64_t)r.code);
            ev.set("row_count", (int64_t)r.rows.size());
            if (!r.error.empty()) ev.set("error", r.error);
            emu.log().event("irc_dbproxy_query", ev);
        }
        std::string body = escapeField(r.status) + "\\S" + escapeField(r.result);
        for (const std::string& row : r.rows) body += "\\S" + escapeField(row);
        body += "\\S";
        sendDbmsg(id, body);
    };

    auto handleLine = [&](const std::string& line) {
        std::string arguments;
        std::string command = upper(firstWord(line, &arguments));
        if (command == "DBQA") {
            if (!authenticated) return;  // pre-auth chunks carry the native certificate
            std::vector<std::string> fields;
            std::string chunk;
            int64_t id = 0;
            if (!splitHeader(arguments, fields, chunk) || !parseInt(fields[0], id)) return;
            std::string& pending = chunks[id];
            if (pending.size() + chunk.size() > 65536) {
                chunks.erase(id);
                rejected.insert(id);
                return;
            }
            if (chunks.size() > 64) { chunks.erase(id); return; }
            pending += chunk;
            return;
        }
        if (command == "DBQAX") {
            std::vector<std::string> fields;
            std::string finalChunk;
            if (splitHeader(arguments, fields, finalChunk)) {
                int64_t id = 0;
                if (parseInt(fields[0], id)) {
                    if (rejected.erase(id)) { sendDbmsg(id, "1\tDBProxy query exceeds size limit\\S0\\S"); return; }
                    std::string pending;
                    auto it = chunks.find(id);
                    if (it != chunks.end()) { pending = it->second; chunks.erase(it); }
                    if (pending.size() + finalChunk.size() > 65536) { sendDbmsg(id, "1\tDBProxy query exceeds size limit\\S0\\S"); return; }
                    // Re-join the header and the accumulated text.
                    std::string header = arguments.substr(0, arguments.find(':'));
                    runQuery(header + ":" + pending + finalChunk);
                    return;
                }
            }
            runQuery(arguments);
            return;
        }
        if (command == "DBQC") {
            int64_t id = 0;
            std::string a = arguments;
            while (!a.empty() && a.back() == ' ') a.pop_back();
            if (parseInt(a, id)) { chunks.erase(id); rejected.erase(id); }
            return;
        }
        while (!arguments.empty() && arguments.back() == ' ') arguments.pop_back();
        if (command == "CERT") {
            if (challengeSent) return;
            std::string token = arguments;
            if (!token.empty() && token[0] == ':') token.erase(0, 1);
            try {
                IrcToken t = parseWonIrcToken(token);
                if (t.subtype != 0x32) throw WonError("subtype");
                ircChallenge = randomBytes(8);
                sendRaw(std::string(":") + IrcHub::kServer + " CHALLENGE " + buildWonIrcCb33(session.reply, ircChallenge));
            } catch (const WonError&) {
                logIrc("irc_rejected", "invalid_certificate");
                sendRaw("ERROR :Invalid certificate");
            }
            challengeSent = true;
            return;
        }
        if (command == "CHALRESP") {
            std::string token = arguments;
            if (!token.empty() && token[0] == ':') token.erase(0, 1);
            try {
                IrcToken t = parseWonIrcToken(token);
                if (t.subtype != 0x34 || t.payload.size() < 2) throw WonError("subtype");
                const size_t encLen = getLE16(t.payload, 0);
                if (encLen > t.payload.size() - 2) throw WonError("truncated");
                Bytes enc = slice(t.payload, 2, encLen);
                const size_t width = (emu.keys().auth.p.bitLength() + 7) / 8;
                if (enc.size() < 4 || getLE32(enc, 0) == 0 || enc.size() != 4 + (size_t)getLE32(enc, 0) * 2 * width)
                    throw WonError("ciphertext");
                Bytes secret = session.sessionKey;
                bool strict = false;
                try { strict = verifyWonIrcCb34(token, session.clientKey, session.sessionKey); } catch (const WonError&) {}
                if (!strict) {
                    // Legacy builds differ in their CB34 plaintext layout; the Auth1-bound peer address
                    // already authenticated this socket, so keep IRC compatible (wonemu does the same).
                    for (const DsaKey* key : std::initializer_list<const DsaKey*>{&emu.keys().auth, &session.clientKey}) {
                        try {
                            auto r = extractWonIrcCb34Response(token, *key, ircChallenge);
                            if (r) { secret = *r; break; }
                        } catch (const WonError&) {}
                    }
                }
                client.nick = session.username;
                for (char& c : client.nick) if (c == ' ') c = '_';
                client.ident = std::to_string(session.userId);
                sendRaw(std::string(":") + IrcHub::kServer + " CHALRESP_REPLY " + client.nick + " " + client.ident + " " +
                        buildWonIrcCb35(session.reply, secret));
                authenticated = true;
                logIrc("irc_authenticated");
                emu.updateIrcPresence(session.userId, connection, true);
                presence = true;
                emu.irc().add(&client);
                registered = true;
                if (session.chatKind == "tribesnext" && !session.chatAddress.empty()) {
                    relayNick = client.nick;
                    IrcRelay::Callbacks cb;
                    cb.toClient = [&](const std::string& line) { try { sendRaw(line); } catch (const WonError&) {} };
                    cb.nickChanged = [&](const std::string& upstream) {
                        std::lock_guard<std::mutex> lock(relayNickMu);
                        if (upstream == relayNick) return;
                        try { sendRaw(":" + relayNick + "!" + client.ident + "@localhost NICK :" + upstream); } catch (const WonError&) {}
                        relayNick = upstream;
                    };
                    cb.lost = [&](bool wasRegistered) {
                        relayActive = false;
                        std::string nick;
                        {
                            std::lock_guard<std::mutex> lock(relayNickMu);
                            nick = relayNick;
                        }
                        logIrc("irc_relay_closed", wasRegistered ? "registered" : "never_registered");
                        try {
                            sendRaw(std::string(":") + IrcHub::kServer + " NOTICE " + nick + " :" +
                                    (wasRegistered ? "Disconnected from" : "Could not reach") + " TribesNext chat (" +
                                    session.chatAddress + "); using local chat");
                        } catch (const WonError&) {}
                    };
                    try {
                        relay = std::make_unique<IrcRelay>(session.chatAddress, ircNickname(session.username), client.ident, cb);
                        relayActive = true;
                        logIrc("irc_relay_started");
                    } catch (const WonError&) {
                        logIrc("irc_relay_unavailable");
                    }
                }
            } catch (const WonError&) {
                logIrc("irc_rejected", "invalid_challenge_response");
                sendRaw("ERROR :Invalid challenge response");
            }
            return;
        }
        if (command == "PING") {
            sendRaw(std::string(":") + IrcHub::kServer + " PONG :" + (arguments.rfind(':', 0) == 0 ? arguments.substr(1) : arguments));
            return;
        }
        if (!authenticated) {
            if (command == "QUIT") sendRaw(std::string(":") + IrcHub::kServer + " ERROR :Closing connection");
            return;
        }
        if (relay && relayActive) {
            if (ircRelayCommand(command)) {
                relay->relay(line);
                return;
            }
            if (command == "QUIT") {
                relay->relay(line);
                relay->close();
            }
        }
        std::string rest;
        const std::string target = firstWord(arguments, &rest);
        if (command == "JOIN") {
            if (!target.empty()) emu.irc().join(&client, target);
        } else if (command == "PART") {
            if (!target.empty()) emu.irc().part(&client, target);
        } else if (command == "MODE") {
            if (!target.empty() && (target[0] == '#' || target[0] == '&'))
                sendRaw(std::string(":") + IrcHub::kServer + " 324 " + client.nick + " " + target + " +nt");
        } else if (command == "PRIVMSG" || command == "NOTICE") {
            if (!target.empty() && !rest.empty()) {
                if (!emu.irc().message(&client, command, target, rest))
                    sendRaw(std::string(":") + IrcHub::kServer + " 401 " + client.nick + " " + target + " :No such nick/channel");
            }
        } else if (command == "QUIT") {
            sendRaw(std::string(":") + IrcHub::kServer + " ERROR :Closing connection");
        }
    };

    try {
        uint8_t buf[4096];
        for (;;) {
            long n = sock.recvSome(buf, sizeof buf);
            if (n == 0) break;
            if (n < 0) {  // idle: ping once, then drop after 30 more seconds
                if (!authenticated) break;
                if (!pendingPing.empty()) {
                    if (std::chrono::steady_clock::now() - pingSent >= std::chrono::seconds(30)) break;
                } else {
                    pendingPing = std::to_string(connection) + "-" + std::to_string(time(nullptr));
                    pingSent = std::chrono::steady_clock::now();
                    sendRaw("PING :" + pendingPing);
                }
                continue;
            }
            buffer.append((const char*)buf, (size_t)n);
            if (buffer.size() > 65536) break;
            size_t eol;
            while ((eol = buffer.find("\r\n")) != std::string::npos) {
                std::string line = buffer.substr(0, eol);
                buffer.erase(0, eol + 2);
                std::string a;
                std::string cmd = upper(firstWord(line, &a));
                if (cmd == "PONG" && !pendingPing.empty() && (a.rfind(':', 0) == 0 ? a.substr(1) : a) == pendingPing)
                    pendingPing.clear();
                handleLine(line);
            }
        }
    } catch (const WonError&) {
    }
    relay.reset();  // joins the relay thread before the state its callbacks use goes away
    if (registered) emu.irc().remove(&client);
    if (presence) emu.updateIrcPresence(session.userId, connection, false);
}

}  // namespace won
