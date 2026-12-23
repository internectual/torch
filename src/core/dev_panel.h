#pragma once
// Developer panel: the Pause key shows it. The game keeps rendering in the
// window's upper-left (Platform draws it into an offscreen target and copies
// it there) while this panel fills the strip to the right and the strip below:
//   bottom - Console / Inspector / Telnet / Debugger tabs
//   right  - paged by the bottom tab: Console -> Session and Settings,
//            Inspector -> the object tree, Telnet and Debugger -> the options
//            for listening on a Torch port or connecting to another Tribes 2
//            instance or server (the link code itself is not written yet).
// It is an immediate-mode UI: update() runs right after the frame's events and
// takes the input the panel owns away from the game; draw() runs from
// Platform::swapBuffers on the window's own framebuffer.
#include "core/platform.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class Font;
class Renderer;

class DevPanel {
public:
    DevPanel();
    ~DevPanel();
    // Facts about the running session, refreshed by the engine every frame.
    struct Stats {
        int fps = 0;
        float frameMs = 0;
        size_t guiDialogs = 0;
        int gameState = 0;
        bool demoPlaying = false;
        int demoBlocksDone = 0, demoBlocksTotal = 0;
        std::string mission;
        std::string protocol;
    };
    // What the panel needs from the engine.
    struct Hooks {
        std::function<void(const std::string& path)> launchScript;
        std::string* cmdArgs = nullptr;
        bool* showMinimap = nullptr;
        // Persist a torch.cfg key (the WON and target-release settings).
        std::function<void(const std::string& key, const std::string& value)> saveConfig;
        std::function<void(const std::string& text)> copyText;  // to the clipboard
    };

    void setHooks(Hooks h) { hooks = std::move(h); }
    void setStats(const Stats& s) { stats = s; }

    bool visible() const { return shown; }
    void setTabs(int right, int bottom) { rightTab = right; bottomTab = bottom; }
    void toggle(Platform& plat);

    // Take this frame's panel input out of `in` so the game never sees it.
    void update(Platform& plat);
    // Draw the panel; window units, origin top-left.
    void draw(Renderer& r, Platform& plat, int32_t winW, int32_t winH, int32_t pxW, int32_t pxH);

private:
    struct Rect {
        float x = 0, y = 0, w = 0, h = 0;
        bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
        float right() const { return x + w; }
        float bottom() const { return y + h; }
    };
    struct Input {
        float mx = 0, my = 0;
        bool over = false;      // pointer is over the panel (not the game)
        bool down = false, pressed = false, released = false;
        int wheel = 0;
        double time = 0;
        std::string text;
        std::vector<int> keys;  // scancodes pressed this frame
        bool ctrl = false;
    };
    struct TreeRow { std::string key; int depth = 0; bool hasKids = false; bool open = false; };

    Hooks hooks;
    Stats stats;
    bool shown = false;
    Input in;
    bool pointerHeld = false;       // a press began on the panel and is still down
    bool prevLeft = false;
    bool pressClaimed = false;

    // Widgets
    uint32_t activeId = 0, focusId = 0;
    int caret = 0;
    double caretTime = 0;
    Renderer* r = nullptr;
    Font* ui = nullptr;
    Font* uiBold = nullptr;
    Font* mono = nullptr;
    float monoScale = 1.0f;
    float rowH = 20, pad = 8;
    std::vector<Rect> clipStack;
    std::string hoverHelp;
    float pxScale = 1.0f;
    int winPxH = 0;

    // Tabs and per-tab state
    int rightTab = 0, bottomTab = 0;
    float settingsScroll = 0, visionScroll = 0;
    std::string skySpeedInput;
    float lastSkySpeed = 0.5f;
    bool skySpeedInvalid = false;
    // Objects
    std::unordered_set<std::string> expanded;
    std::string selected;
    float treeScroll = 0;
    std::unordered_map<std::string, std::vector<std::string>> treeChildren;
    std::vector<std::string> treeRoots;
    std::unordered_set<std::string> treeMembers;
    uint64_t treeRevision = UINT64_MAX;
    bool treeDirty = true;
    std::vector<TreeRow> rows;
    std::string treeFilter;
    // Inspector
    float inspectScroll = 0;
    // Effects tab
    float effectsScroll = 0;
    std::string fxSaveName;
    bool showInternals = false;
    // Session
    std::string initPath, argsText;
    int uiSizeMode = 0;             // 0 auto, 1 small, 2 large
    // Telnet / debugger link settings (0 telnet, 1 debugger). Mode 0 listens on
    // a Torch port, mode 1 connects to another instance or server.
    int linkMode[2] = {0, 0};
    std::string linkHost[2], linkPort[2], linkPass[2];
    std::string linkReadPass, linkError[2], linkInput[2];
    float linkScroll[2] = {-1, -1}, linkOutput[2] = {};
    // Console
    std::vector<uint32_t> filtered;
    size_t scanned = 0;
    int filterBits = -1;
    double lastAiCheck = 0;
    bool showError = true, showWarn = true, showInfo = true, showDebug = false;
    std::string consoleInput;
    std::vector<std::string> history;
    int historyPos = -1;
    float consoleScroll = 0;
    bool consoleFollow = true;
    size_t logBase = 0;
    uint32_t dragBar = 0;
    float dragOffset = 0;

    void buildTree();
    void layoutRows();
    void drawRight(const Rect& area);
    void drawBottom(const Rect& area);
    void drawObjectsTab(const Rect& area);
    void drawSessionTab(const Rect& area);
    void drawSettingsTab(const Rect& area);
    void drawMapGeniusTab(const Rect& area);
    void drawEffectsTab(const Rect& area);
    void applyHookOption(const std::string& key, const std::string& value);
    // WON emulator, targeted release, service status and the CD key tools.
    void drawWonTab(const Rect& area);
    // Shazbot Vision: serve the page, show its address and clients, pick the in-window view.
    void drawVisionTab(const Rect& area);
    std::string visionPort, visionRoot, visionToken;
    std::string effectPaths[4];
    struct WonUi;
    std::unique_ptr<WonUi> won;
    void drawConsoleTab(const Rect& area);
    void drawInspectorTab(const Rect& area);
    // Telnet (0) and debugger (1): the upper-right options and the bottom view.
    void drawLinkOptions(const Rect& area, int which);
    void drawLinkView(const Rect& area, int which);

    // Widget helpers
    static uint32_t idOf(const char* s);
    void fill(const Rect& a, float cr, float cg, float cb, float ca = 1.0f);
    void outline(const Rect& a, float cr, float cg, float cb, float ca = 1.0f);
    float textWidth(Font* f, const std::string& s, float scale = 1.0f);
    void text(Font* f, const std::string& s, float x, float y, float cr, float cg, float cb,
              float ca = 1.0f, float scale = 1.0f);
    std::string fit(Font* f, const std::string& s, float maxW, float scale = 1.0f);
    void clipBegin(const Rect& a);
    void clipEnd();
    void applyClip(const Rect& a);
    bool pointerIn(const Rect& a) const;
    void help(const Rect& a, const char* message);
    void drawHelp(float width, float height);
    bool button(const Rect& a, const char* label, bool enabled = true);
    bool checkbox(const Rect& a, const char* label, bool& value);
    // Horizontal slider; true when the value changed. step > 0 snaps to it.
    bool slider(const Rect& a, const char* idText, float& value, float minimum, float maximum, float step);
    bool radio(const Rect& a, const char* label, int& value, int me);
    int tabBar(const Rect& a, const std::vector<std::string>& names, int active);
    bool textField(const Rect& a, const char* id, std::string& value, const char* hint = "", bool masked = false,
                   bool rightAligned = false);
    void group(const Rect& a, const char* title);
    // Vertical scrollbar down the right edge of the viewport.
    void scrollBar(const Rect& track, float total, float visible, float& offset, const char* id);
    void keyValueRow(const Rect& a, const std::string& key, const std::string& value, bool stripe,
                     float keyW);
    bool keyPressed(int scancode) const;
};
