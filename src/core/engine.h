#pragma once

#include "core/platform.h"
#include "core/console.h"
#include "core/math.h"
#include "core/timer.h"
#include "core/string_table.h"
#include "core/dev_panel.h"

#include "render/renderer.h"
#include "render/gui_renderer.h"
#include "audio/audio_system.h"
#include "script/script_engine.h"
#include "fs/file_system.h"
#include "net/network.h"
#include "game/game.h"
#include <vector>

class Engine {
public:
    Engine();
    ~Engine();

    bool init(int argc, char* argv[]);
    void run();
    // TORCH_DEDICATED: the headless server loop.
    void runDedicated();
    void shutdown();
    bool isRunning() const;

    static Engine& instance();
    bool hasGame() const { return g != nullptr; }
    bool hasPlatform() const { return plat != nullptr; }
    bool hasGuiRenderer() const { return gui != nullptr; }
    bool hasRenderer() const { return ren != nullptr; }

    Platform& platform() { return *plat; }
    Console& console() { return *con; }
    Renderer& renderer() { return *ren; }
    AudioSystem& audio() { return *aud; }
    FileSystem& fs() { return *filesys; }
    ScriptEngine& script() { return *scr; }
    NetworkManager& network() { return *net; }
    Game& game() { return *g; }
    GuiRenderer& guiRenderer() { return *gui; }
    Timer& timer() { return *tim; }

    void quit() { running = false; quitRequested = true; }

    // Developer panel (triggered by Pause)
    void toggleOverlay() { if (plat) devPanel.toggle(*plat); }
    bool overlayActive() const { return devPanel.visible(); }

    // Console (now handled by GUI dialog ConsoleDlg)
    bool consoleActive() const { return gui && gui->isDialogActive("ConsoleDlg"); }
    Font* guiFont() const { return overlayFont; }

    Point3F getPreviewCamPos() const { return previewCamPos; }
    Point3F getPreviewCamTarget() const { return previewCamTarget; }
    bool hasPreviewCam() const { return usePreviewCam; }

    std::string testShapePath;
    std::string testDifPath;
    bool shapeViewerMode = false;
    std::string mapperMap;  // map name for -mapper mode
    bool mapperMode = false;
    // -mapper: 1 waiting for the shell, 2 waiting for the server mission,
    // 3 inspecting (startPendingMapper).
    int mapperStage = 0;
    bool explicitPreviewCamera = false;
    int mapperCamera = 0;
    void startPendingMapper();
    void loadMapperWorld();
    std::vector<std::string> preloadFiles;
    std::string cmdArgs;
    std::string previewImgPath;
    std::string canvasBgPath;
    std::string execFile;
    std::string compileFile;

    // Key bindings
    int getBind(const char* action) const;
    void setBind(const char* action, int scancode);
    const char* scancodeName(int scancode) const;
    int nameToScancode(const char* name) const;
    void syncBindsFromActionMap();

    // Fresh press of any key bound to "toggleConsole" on GlobalActionMap
    // (default: ~ / grave). Per-key previous state is shared across all
    // callers (main loop + nested event pump) so one press can't double-fire.
    bool toggleConsoleKeyEdge();

    // Color-blind mode
    bool colorBlindMode = false;

private:
    Platform* plat{};
    Console* con{};
    Renderer* ren{};
    AudioSystem* aud{};
public: // TEST HARNESS: temporarily public so dts_one can install an empty FS
    FileSystem* filesys{};
    ScriptEngine* scr{};
    NetworkManager* net{};
    Game* g{};
    Timer* tim{};
    GuiRenderer* gui{};

    bool running = false;
    bool quitRequested = false;
    bool previewDone = false;
    std::string previewMap;
    std::string demoPath;
    // -demo: the recording waiting for the shell (see startPendingDemo).
    std::string pendingDemo;
    void startPendingDemo();
    bool demoMode = false; // Explicit -demo-mode launch flag, not recording playback.
    int maxFrames = 0;
    Point3F previewCamPos{0, 200, -400};
    Point3F previewCamTarget{0, 0, 0};
    bool usePreviewCam = false;
    DevPanel devPanel;
    // testkey console command: taps replayed as real key events after the next poll.
    std::vector<int> testKeyTaps, testKeyReleases;
    bool showMinimap = true;
    int lockFd = -1;

    void renderMinimap();
    Font* overlayFont = nullptr;
    bool overlayFontOwned = false;
    Font* panelHeaderFont = nullptr; // native-size bold GFT for the dev-panel title (no bitmap magnification)
};
