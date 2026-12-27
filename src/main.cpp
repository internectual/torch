#include "core/engine.h"
#include "game/demo.h"
#include <cstring>
#include <cstdio>
#include <cstdlib>

int main(int argc, char* argv[]) {
    if (argc > 1 && std::strcmp(argv[1], "--replay-packet-fault") == 0) {
        if (argc != 3) {
            std::fprintf(stderr, "Usage: torch --replay-packet-fault DIRECTORY\n");
            return 2;
        }
        return DemoParser::replayPacketFault(argv[2]);
    }
    auto& engine = Engine::instance();

    if (!engine.init(argc, argv)) {
        engine.shutdown();
        fprintf(stderr, "Failed to initialize engine\n");
        return 1;
    }

    engine.run();
    engine.shutdown();

    return 0;
}
