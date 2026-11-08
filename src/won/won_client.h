#pragma once
// WON client: what the retail executable does natively when the scripts call
// WONStartLogin() and friends. Talks the real wire protocol to any WON auth
// server (Torch's emulator, t2launch's wonemu.py, a TribesNext-fronting one).
#include "won/won_directory.h"
#include "won/won_crypto.h"

#include <string>
#include <vector>

namespace won {

struct LoginRequest {
    std::string host;
    int port = 0;                   // the auth service
    std::string username, password;
    std::string client = "Tribes2";
    DsaKey rootPublic;              // trusted verifier for the server's key block
    int timeoutMs = 8000;
};

struct LoginOutcome {
    bool ok = false;
    int status = 0;          // wire status (0 ok, e.g. -1506 user not found)
    std::string code;        // script-visible code text ("WS_AuthServ_BadPassword"); empty when ok
    std::string error;       // transport / protocol failure detail
    Bytes reply;             // the Auth1 reply
    Bytes sessionKey;
    DsaKey clientKey;        // with private part: signs IRC / DBProxy peer-auth
    Bytes auth2Certificate;
    uint32_t userId = 0;
    std::string name;        // account name as certified
    std::string warrior;     // from AuthInfo
    std::vector<AuthTribe> tribes;
    // Edit Account: the stored email and send-info flag, fetched after an editAcct login.
    std::string email;
    bool sendInfo = false;
};

LoginOutcome wonLogin(const LoginRequest& request);

// WONLoginResult()/script error code text for a wire status.
std::string authStatusCode(int status);

// Parse an AuthInfo blob (t2AuthInfoBlob's inverse).
void parseAuthInfoBlob(const Bytes& blob, std::string& warrior, std::vector<AuthTribe>& tribes);

// ---- IRC login tokens (what WONLoginIRC() does) ----
// No argument: the CERT token (CB32) the client sends first.
std::string ircCertToken();
// The server's CHALLENGE token (CB33) in, the CHALRESP token (CB34) out; "" if it cannot be answered.
std::string ircChallengeResponse(const std::string& cb33, const LoginOutcome& login);
// The server's CHALRESP_REPLY token (CB35): true if it decrypts for this login.
bool ircVerifyReply(const std::string& cb35, const LoginOutcome& login);

// Look up the auth service through the directory, then log in.
LoginOutcome wonLoginViaDirectory(const std::string& directoryHost, int directoryPort,
                                  LoginRequest request);

}  // namespace won
