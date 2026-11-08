// Log in to any WON auth server through its directory (e.g. t2launch's wonemu.py).
// usage: won_interop_probe <dirHost> <dirPort> <verifier.der> <user> <password> [client]
#include "won/won_client.h"

#include <cstdio>
#include <fstream>
#include <iterator>

using namespace won;

int main(int argc, char** argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: %s dirHost dirPort verifier.der user password [client]\n", argv[0]);
        return 2;
    }
    std::ifstream in(argv[3], std::ios::binary);
    Bytes der((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    LoginRequest req;
    req.username = argv[4];
    req.password = argv[5];
    if (argc > 6) req.client = argv[6];
    try {
        req.rootPublic = readDerPublic(der);
    } catch (const WonError& e) {
        fprintf(stderr, "bad verifier: %s\n", e.what());
        return 2;
    }
    LoginOutcome o = wonLoginViaDirectory(argv[1], atoi(argv[2]), req);
    if (!o.ok) {
        printf("FAIL status=%d code=%s error=%s\n", o.status, o.code.c_str(), o.error.c_str());
        return 1;
    }
    printf("OK name=%s warrior=%s userId=%u tribes=%zu\n", o.name.c_str(), o.warrior.c_str(), o.userId,
           o.tribes.size());
    return 0;
}
