#pragma once
// Backend configuration (wonemu.py BACKEND_KINDS, parse_backends, format_backends,
// default_backends, backends_master_sources and friends). A backend list is
// ordered by priority; each entry names a kind and which services it provides:
//   tribesnext  auth (installed account keys), master (HTTP URL), irc (community data,
//               optionally relaying chat to an address)
//   native      auth (the emulator's own accounts), master (heartbeating servers), irc
//   torque      master (another Torque master, host:port; read only)
#include "won/won_master.h"

#include <string>
#include <vector>

namespace won {

struct ServiceSetting {
    bool enabled = false;
    std::string address;  // empty with enabled: the service takes no address / uses the default
    bool present = false; // this kind offers the service at all (false: left out of the output)
};

struct Backend {
    std::string kind;  // "tribesnext" | "native" | "torque"
    ServiceSetting auth, master, irc;
};

extern const char* const kBackendKinds[3];

// Throws WonError for an unknown kind, a service the kind does not have, a bad address,
// or a list with no auth provider.
std::vector<Backend> parseBackends(const std::string& json, const std::string& tribesnextUrl = kTribesNextMasterUrl);
// Compact JSON in t2launch's canonical form: [{"kind":..,"auth":true,"master":"..","irc":true},..].
std::string formatBackends(const std::vector<Backend>& backends);
std::vector<Backend> defaultBackends(const std::string& tribesnextUrl = kTribesNextMasterUrl);

// The ordered master sources a backend list enables.
std::vector<MasterSource> backendsMasterSources(const std::vector<Backend>& backends);
// Backends equal to a master-source list, keeping the default auth and IRC.
std::vector<Backend> backendsFromMasterSources(const std::vector<MasterSource>& sources,
                                               const std::string& tribesnextUrl = kTribesNextMasterUrl);
// The older --master-backend choices: "local", "tribesnext", "hybrid".
std::vector<MasterSource> masterBackendSources(const std::string& choice,
                                               const std::string& tribesnextUrl = kTribesNextMasterUrl);

// Auth providers in priority order, and the IRC/community providers (kind, chat address).
std::vector<std::string> authOrder(const std::vector<Backend>& backends);
std::vector<std::pair<std::string, std::string>> ircBackends(const std::vector<Backend>& backends);

// "host:port" validation (parse_endpoint); throws WonError.
void parseEndpoint(const std::string& text, std::string& host, int& port);

}  // namespace won
