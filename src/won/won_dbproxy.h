#pragma once
// DBProxy (WON service 14), the account side the stock login screen uses
// (wonemu.py DBProxyHandler :827): account lookup, Create Account, Edit
// Account, password/login-name mail (no mail is ever sent). Plus the matching
// client calls Torch's natives use against a remote server.
#include "won/won_client.h"
#include "won/won_emulator.h"

namespace won {

constexpr uint32_t kDbproxyService = 14;
constexpr uint32_t kDbproxyKeyRequest = 2, kDbproxySessionKey = 4, kDbproxyEncrypted = 5, kDbproxyRequest = 1002;
constexpr uint32_t kDbproxyCreateAccount = 2, kDbproxyUpdateAccount = 4, kDbproxyAccountInfo = 6,
                   kDbproxyPasswordEmail = 8, kDbproxyLoginNameEmail = 14, kDbproxyAccountLookup = 16;

// u8 5 | u16 14 | u16 message | u16 sub | i16 status | u16 text length + text | 0x80 | body
Bytes dbproxyReply(uint32_t message, uint32_t sub, int status, const std::string& text, const Bytes& body = {});
StockAccountFields parseDbproxyCreateAccount(const Bytes& message);
StockAccountFields parseDbproxyUpdateAccount(const Bytes& message);
Bytes accountInfoBody(const std::string& email, bool sendInfo);

// Server-side connection handler.
void handleDbproxyConnection(Emulator& emulator, FrameSocket& socket, const std::string& peerIp);

// ---- client ----
struct DbproxyResult {
    bool ok = false;           // the exchange completed (the status may still be an error)
    int status = 0;            // DBProxy status; 0 success
    std::string text, error;
    Bytes body;
};
// The stock Create Account request over the wire (key request, wrapped session
// key, encrypted request). `cdKey` is sent as typed.
DbproxyResult dbproxyCreateAccount(const std::string& host, int port, const StockAccountFields& fields,
                                   int timeoutMs = 8000);
// Account lookup by login name; on success `body` holds the u32 GUID.
DbproxyResult dbproxyLookup(const std::string& host, int port, const std::string& username, int timeoutMs = 8000);
// Peer-authenticated requests (account info / update) use the Auth1 session.
class DbproxyPeer {
public:
    // Runs the 0xCB 0x32..0x35 exchange with the account's client key.
    static DbproxyPeer open(const std::string& host, int port, const LoginOutcome& login, int timeoutMs = 8000);
    DbproxyResult accountInfo();
    DbproxyResult updateAccount(const StockAccountFields& fields);

private:
    std::string host_;
    int port_ = 0, timeoutMs_ = 8000;
    Bytes key_;
    uint32_t sequence_ = 0;
    DbproxyResult request(const Bytes& message);
};

}  // namespace won
