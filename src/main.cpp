#include "core/engine.h"
#include "game/demo.h"
#include "platform/paths.h"
#include "platform/process.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#include <unistd.h>

namespace {
int launchMeshPanel(int argc, char* argv[], const char* filename) {
    namespace fs = std::filesystem;
    std::error_code error;
    const auto exe = fs::path(torch_executable_path());
    const auto bin = exe.parent_path();
    const fs::path choices[] = {
        bin / filename,
        bin.parent_path() / "share/torch" / filename,
        fs::path(TORCH_SOURCE_DIR) / "third_party/wonemu/python" / filename,
    };
    fs::path script;
    for (const auto& path : choices) {
        // Do not load a panel from the caller's working directory.
        if (path.is_absolute() && fs::is_regular_file(path, error)) {
            script = path;
            break;
        }
    }
    if (script.empty()) {
        std::fputs("Torch mesh panel could not be found.\n", stderr);
        return 1;
    }
    const char* python = std::getenv("TORCH_MESH_PYTHON");
    if (!python || !*python) python = std::getenv("TORCH_MESH_FILES_PYTHON");
    std::string packaged;
    if ((!python || !*python) && std::strcmp(filename, "mesh_profiles_gui.py") == 0) {
        const char* data = std::getenv("XDG_DATA_HOME");
        const char* home = std::getenv("HOME");
        fs::path base;
        if (data && *data) base = data;
        else if (home && *home) base = fs::path(home) / ".local/share";
        const auto installed = base / "t2launch/venv/bin/python";
        if (installed.is_absolute() && access(installed.string().c_str(), X_OK) == 0) {
            packaged = installed.string();
            python = packaged.c_str();
        }
    }
    if (!python || !*python) {
#ifdef _WIN32
        python = "python";
#else
        python = "python3";
#endif
    }
    std::vector<std::string> words{python, script.string(), "torch"};
    for (int i = 2; i < argc; ++i) words.emplace_back(argv[i]);
#ifdef _WIN32
    return torch_spawn(words, true);
#else
    std::vector<char*> args;
    for (auto& word : words) args.push_back(word.data());
    args.push_back(nullptr);
    execvp(python, args.data());
    std::perror("Torch mesh panel could not start Python");
    return 1;
#endif
}
} // namespace

int main(int argc, char* argv[]) {
    if (argc > 1 && std::strcmp(argv[1], "--replay-packet-fault") == 0) {
        if (argc != 3) {
            std::fprintf(stderr, "Usage: torch --replay-packet-fault DIRECTORY\n");
            return 2;
        }
        return DemoParser::replayPacketFault(argv[2]);
    }
    if (argc > 1 && std::strcmp(argv[1], "--mesh-files") == 0)
        return launchMeshPanel(argc, argv, "mesh_files_gui.py");
    if (argc > 1 && std::strcmp(argv[1], "--mesh-identity") == 0)
        return launchMeshPanel(argc, argv, "mesh_identity_gui.py");
    if (argc > 1 && std::strcmp(argv[1], "--mesh-profiles") == 0)
        return launchMeshPanel(argc, argv, "mesh_profiles_gui.py");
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
