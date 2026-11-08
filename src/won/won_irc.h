#pragma once
// IRC service (wonemu.py IRCHandler :1076): the certificate/challenge login,
// DBQA/DBQAX/DBMSG tunnelling for the community queries, and chat. Unlike
// t2launch's single-user echo, chat here is a real hub: channel members see
// each other's JOIN/PART/PRIVMSG and private messages reach their target.
#include "won/won_wire.h"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace won {

class Emulator;

struct IrcClient {
    std::string nick, ident;
    std::set<std::string> channels;  // lower-case
    std::function<void(const std::string&)> send;  // one full line without CRLF
};

class IrcHub {
public:
    static constexpr const char* kServer = "wonemu.local";

    // Registers a client under its nick; a second login of the same nick
    // supersedes the first.
    void add(IrcClient* c);
    void remove(IrcClient* c);
    void join(IrcClient* c, const std::string& channel);
    void part(IrcClient* c, const std::string& channel);
    // Delivers to the channel's other members or the nick; returns false if the target is unknown.
    bool message(IrcClient* from, const std::string& command, const std::string& target, const std::string& text);
    size_t clientCount();
    std::vector<std::string> members(const std::string& channel);

private:
    std::mutex mu_;
    std::map<std::string, IrcClient*> byNick_;                 // lower-case nick
    std::map<std::string, std::set<IrcClient*>> channels_;     // lower-case channel
    static std::string lower(std::string s);
    static std::string prefix(const IrcClient* c) { return ":" + c->nick + "!" + c->ident + "@localhost"; }
};

// A player's nick on a public IRC network, as TribesNext's client fix forms it.
std::string ircNickname(const std::string& username);
// The chat commands relayed upstream, and the registration numerics hidden from the game.
bool ircRelayCommand(const std::string& upperCommand);

// One player's connection to an upstream IRC network, mirrored to the game (wonemu IRCRelay). It
// connects on its own thread so a slow chat server never stalls the login; client lines queue (up to 50)
// until registration. The callbacks run on the relay thread.
class IrcRelay {
public:
    struct Callbacks {
        std::function<void(const std::string& line)> toClient;     // an upstream line for the game (no CRLF)
        std::function<void(const std::string& newNick)> nickChanged; // the upstream nick differs from the game's
        std::function<void(bool registered)> lost;                  // the connection ended without close()
    };
    // Throws WonError for a bad "host:port".
    IrcRelay(const std::string& address, const std::string& nickname, const std::string& ident, Callbacks callbacks);
    ~IrcRelay();
    void relay(const std::string& line);   // a client line, queued until registration
    void close();
    bool registered();
    const std::string& address() const { return address_; }

private:
    void run();
    void sendLine(const std::string& line);
    std::string address_, host_, nickname_, ident_;
    int port_ = 0;
    Callbacks cb_;
    std::mutex mu_;
    bool registered_ = false, closed_ = false;
    std::vector<std::string> pending_;
    int fd_ = -1;
    std::thread thread_;
};

void handleIrcConnection(Emulator& emulator, FrameSocket& socket, const std::string& peerIp);

}  // namespace won
