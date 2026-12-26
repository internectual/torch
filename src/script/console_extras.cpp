// Retail (build 25034) console functions Torch did not register before:
// string and record helpers, file helpers, trace/backtrace, the bad-word
// filter, and the platform and debug functions the stock scripts call. Each
// follows the retail callback (decompiled from tribes2.dynamic); comments name
// the behavior where it is not obvious.
#include "script/console_extras.h"
#include "platform/paths.h"
#include "platform/process.h"
#include "script/torquescript.h"
#include "script/script_engine.h"
#include "core/console.h"
#include "core/engine.h"
#include "fs/path_policy.h"
#include "game/game.h"
#include "render/renderer.h"
#include "game/show_tool.h"
#include "render/gui_menu_bar.h"
#include "render/object_tree.h"
#include "render/gui_inspector.h"
#include "net/network.h"
#include "net/v12_protocol.h"
#include "won/won_runtime.h"
#include "sim/server_container.h"
#include "sim/net_object.h"
#include "sim/engine_classes.h"
#include "script/retail_commands.h"
#include "script/remote_debug.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <strings.h>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

using Args = std::vector<VMValue>;

std::string arg(const Args& a, size_t i) { return i < a.size() ? a[i].toString() : std::string(); }

// consoleFunctions.cc removeUnit: the unit at `index` and the separator after
// it are dropped; an index past the end returns the string unchanged.
std::string removeUnit(const std::string& text, int index, const char* set) {
    size_t start = 0;
    while (index > 0) {
        const size_t len = std::strcspn(text.c_str() + start, set);
        if (start + len >= text.size()) return text;
        start += len + 1;
        --index;
    }
    std::string out = text.substr(0, start);
    const size_t len = std::strcspn(text.c_str() + start, set);
    if (start + len < text.size()) out += text.substr(start + len + 1);
    return out;
}

// T2 setRecord: replaces record `index` ("\n" separated), padding with empty
// records when the text has fewer.
std::string setRecord(const std::string& text, int index, const std::string& replace) {
    size_t pos = 0;
    int pad = 0;
    while (index > 0) {
        const size_t len = std::strcspn(text.c_str() + pos, "\n");
        if (pos + len >= text.size()) { pos += len; pad = index; break; }
        pos += len + 1;
        --index;
    }
    std::string out = text.substr(0, pos);
    out.append((size_t)pad, '\n');
    out += replace;
    const size_t len = std::strcspn(text.c_str() + pos, "\n");
    if (pos + len < text.size() || len) out += text.substr(pos + len);
    return out;
}

// console.cc expandEscape, with T2's colour code table (\c0..\c9 are
// 0x2..0x8, 0xb, 0xc, 0xe; \cr \cp \co are 0xf 0x10 0x11).
std::string expandEscape(const std::string& text) {
    static const char digits[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : text) {
        switch (c) {
            case '"': out += "\\\""; continue;
            case '\\': out += "\\\\"; continue;
            case '\r': out += "\\r"; continue;
            case '\n': out += "\\n"; continue;
            case '\t': out += "\\t"; continue;
            case '\'': out += "\\'"; continue;
            default: break;
        }
        static const unsigned char colour[] = {0x2, 0x3, 0x4, 0x5, 0x6, 0x7, 0x8, 0xb, 0xc, 0xe};
        int code = -1;
        for (int i = 0; i < 10; ++i) if (colour[i] == c) code = i;
        if (code >= 0) { out += "\\c"; out += (char)('0' + code); continue; }
        if (c == 0xf) { out += "\\cr"; continue; }
        if (c < 0x20) {
            out += "\\x";
            out += digits[c >> 4];
            out += digits[c & 0xf];
            continue;
        }
        out += (char)c;
    }
    return out;
}

// GuiMLTextCtrl StripMLControlChars: drops control characters and the
// markup tags the ML text control understands, keeping at most 31 characters.
std::string stripMLControlChars(const std::string& text) {
    std::string out;
    const char* p = text.c_str();
    // A tag with an argument ends at '>' (or a ':' for <font:face:size>);
    // returns the position after the tag, or null when it is not complete.
    auto argTag = [](const char* q, size_t prefix, bool font) -> const char* {
        const char* a = q + prefix;
        const char* e = a;
        while (*e && *e != '>' && *e != ':' && *e != '\n') ++e;
        if (font) {
            if (*e != ':' || e == a) return nullptr;
            const char* b = e + 1;
            const char* f = b;
            while (*f && *f != '>' && *f != ':' && *f != '\n') ++f;
            return *f == '>' && f != b ? f + 1 : nullptr;
        }
        return *e == '>' && e != a ? e + 1 : nullptr;
    };
    while (*p && out.size() < 31) {
        const unsigned char c = (unsigned char)*p;
        if (c < 0x20) { ++p; continue; }
        if (c == '<') {
            const char* q = p + 1;
            const char* next = nullptr;
            auto is = [&](const char* tag) { return std::strncmp(q, tag, std::strlen(tag)) == 0; };
            if (is("font:")) next = argTag(p, 6, true);
            else if (is("tag:")) next = argTag(p, 5, false);
            else if (is("color:")) {
                const char* e = argTag(p, 7, false);
                next = e && e - p == 14 ? e : nullptr; // exactly six hex digits
            }
            else if (is("bitmap:")) next = argTag(p, 8, false);
            else if (is("spush>")) next = p + 7;
            else if (is("spop>")) next = p + 6;
            else if (is("sbreak>")) next = p + 8;
            else if (is("just:left>")) next = p + 11;
            else if (is("just:right>")) next = p + 12;
            else if (is("just:center>")) next = p + 13;
            else if (is("a:")) next = argTag(p, 3, false);
            else if (is("/a>")) next = p + 4;
            else if (is("lmargin%:")) next = argTag(p, 10, false);
            else if (is("lmargin:")) next = argTag(p, 9, false);
            else if (is("rmargin%:")) next = argTag(p, 10, false);
            else if (is("rmargin:")) next = argTag(p, 9, false);
            else if (is("clip:")) next = argTag(p, 6, false);
            else if (is("/clip>")) next = p + 7;
            else if (is("div:")) next = argTag(p, 5, false);
            else if (is("tab:")) next = argTag(p, 5, false);
            if (next) { p = next; continue; }
        }
        // Copy a run up to the next tag, tab or control character.
        out += *p++;
        while (*p && out.size() < 31) {
            const unsigned char d = (unsigned char)*p;
            if (d == '\t' || d == '<' || d < 0x20) break;
            out += *p++;
        }
    }
    return out;
}

// T2 formatTimeString: local time by tokens; doubled letters are the long
// or zero-padded form (D/DD day name, M/MM month name, d/dd, m/mm, h/hh
// (12 hour), H/HH, n/nn minutes, s/ss, y (two digits) / yy (four), a/A am/pm).
std::string formatTimeString(const std::string& format) {
    static const char* days[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    static const char* months[] = {"January", "February", "March", "April", "May", "June", "July",
                                   "August", "September", "October", "November", "December"};
    const std::time_t now = std::time(nullptr);
    std::tm t{};
    localtime_r(&now, &t);
    std::string out;
    char buf[16];
    for (size_t i = 0; i < format.size(); ++i) {
        const char c = format[i];
        const bool twice = i + 1 < format.size() && format[i + 1] == c;
        auto number = [&](unsigned value) {
            std::snprintf(buf, sizeof(buf), twice ? "%02u" : "%u", value);
            out += buf;
            if (twice) ++i;
        };
        switch (c) {
            case 'A': out += t.tm_hour < 12 ? "AM" : "PM"; break;
            case 'a': out += t.tm_hour < 12 ? "am" : "pm"; break;
            case 'D': out += twice ? days[t.tm_wday] : std::string(days[t.tm_wday], 3); if (twice) ++i; break;
            case 'M': out += twice ? months[t.tm_mon] : std::string(months[t.tm_mon], 3); if (twice) ++i; break;
            case 'H': number((unsigned)t.tm_hour); break;
            case 'h': number((unsigned)(t.tm_hour % 12 ? t.tm_hour % 12 : 12)); break;
            case 'd': number((unsigned)t.tm_mday); break;
            case 'm': number((unsigned)t.tm_mon + 1); break;
            case 'n': number((unsigned)t.tm_min); break;
            case 's': number((unsigned)t.tm_sec); break;
            case 'y':
                if (twice) { std::snprintf(buf, sizeof(buf), "%u", (unsigned)t.tm_year + 1900); ++i; }
                else std::snprintf(buf, sizeof(buf), "%02u", (unsigned)t.tm_year % 100);
                out += buf;
                break;
            default: out += c; break;
        }
    }
    return out;
}

// T2 IRCToByte: four characters ('0' + six bits each) to three bytes.
std::string ircToByte(const std::string& text) {
    std::string out;
    const size_t whole = text.size() & ~(size_t)3;
    auto v = [&](size_t i) { return i < text.size() ? (int)(unsigned char)text[i] - '0' : 0; };
    for (size_t i = 0; i < whole; i += 4) {
        out += (char)((v(i) << 2) + (v(i + 1) >> 4));
        out += (char)((text[i + 1] << 4) + (v(i + 2) >> 2));
        out += (char)((text[i + 2] << 6) + v(i + 3));
    }
    const size_t rest = text.size() & 3;
    if (rest) {
        out += (char)((v(whole) << 2) + (v(whole + 1) >> 4));
        if (rest == 3) out += (char)((text[whole + 1] << 4) + (v(whole + 2) >> 2));
    }
    return out;
}

// The bad word filter (chat): a trie over letters, where the character map
// folds case, accents and the digits 0/1, and ignores everything else.
struct BadWords {
    static constexpr uint16_t Leaf = 0xffff, None = 0xfffe;
    std::vector<std::array<uint16_t, 26>> nodes;
    BadWords() { nodes.push_back(fresh()); }
    static std::array<uint16_t, 26> fresh() { std::array<uint16_t, 26> n; n.fill(None); return n; }
    static char fold(unsigned char c) {
        static const char map[] =
            "------------------------------------------------OI---------------ABCDEFGHIJKLMNOPQRSTUVWXYZ------"
            "ABCDEFGHIJKLMNOPQRSTUVWXYZ-----C--F--TT--S-C-Z-----------S-C-ZY--CLOY-S-CA---R---UT-UP--IO-----"
            "AAAAAAACEEEEIIIIDNOOOOOXOUUUUYDBAAAAAAACEEEEIIIIDNOOOOO-OUUUUYDY";
        return map[c];
    }
    bool add(const std::string& word) {
        if (word.size() > 32) return false;
        for (unsigned char c : word) if (fold(c) == '-') return false;
        size_t node = 0;
        for (size_t i = 0; i < word.size(); ++i) {
            uint16_t& slot = nodes[node][fold((unsigned char)word[i]) - 'A'];
            if (slot == Leaf) return false;
            if (slot == None) {
                if (i + 1 == word.size()) { slot = Leaf; break; }
                slot = (uint16_t)nodes.size();
                nodes.push_back(fresh());
            }
            node = nodes[node][fold((unsigned char)word[i]) - 'A'];
        }
        return true;
    }
    bool contains(const std::string& text) const {
        for (size_t start = 0; start < text.size(); ++start) {
            size_t node = 0;
            for (size_t i = start; i < text.size(); ++i) {
                const char f = fold((unsigned char)text[i]);
                if (f == '-') continue;
                const uint16_t slot = nodes[node][f - 'A'];
                if (slot == Leaf) return true;
                if (slot == None) break;
                node = slot;
            }
        }
        return false;
    }
};
BadWords& badWords() { static BadWords words; return words; }

std::string outputPath(const std::string& logical) {
    const std::string outDir = Console::instance().getStringVariable("outputDir", "");
    const std::string mod = Console::instance().getStringVariable("modPath", "base");
    std::string path;
    if (outDir.empty() || !TorchPath::safeOutputPath(outDir.c_str(), (mod + "/" + logical).c_str(), path))
        return {};
    return path;
}

bool redbookError(const char* message) {
    Console::instance().setVariable("Torch::redbookLastError", message);
    return false;
}


// SimObject::write: "new Class(Name) {", the fields, the children, "};",
// three spaces per level, \r\n line ends.
void writeObject(TorqueScript& ts, ScriptObject* object, int depth, std::string& out) {
    auto& engine = ScriptEngine::instance();
    const std::string indent((size_t)depth * 3, ' ');
    out += indent + "new " + object->className + "(" + object->name + ") {\r\n";
    std::vector<std::pair<std::string, std::string>> fields;
    for (const auto& [name, value] : object->fields) {
        const std::string text = value.toString();
        if (!text.empty()) fields.emplace_back(name, text);
    }
    std::sort(fields.begin(), fields.end(),
              [](const auto& a, const auto& b) { return strcasecmp(a.first.c_str(), b.first.c_str()) < 0; });
    for (const auto& [name, text] : fields) out += indent + "   " + name + " = \"" + expandEscape(text) + "\";\r\n";
    const std::string key = engine.objectKey(object);
    VMValue count;
    if (ts.callObjectMethod(key, "getCount", {}, &count)) {
        if (count.toInt() > 0) out += "\r\n";
        for (int i = 0; i < count.toInt(); ++i) {
            VMValue child;
            if (!ts.callObjectMethod(key, "getObject", {VMValue(i)}, &child)) continue;
            if (ScriptObject* member = engine.findObject(child.toString().c_str())) writeObject(ts, member, depth + 1, out);
        }
    }
    out += indent + "};\r\n";
}

} // namespace

std::string consoleExpandEscape(const std::string& text) { return expandEscape(text); }

void registerConsoleExtras(TorqueScript& ts) {
    // --- strings -----------------------------------------------------------
    ts.registerNative("removeWord", [](const Args& a) -> VMValue {
        return VMValue(removeUnit(arg(a, 0), a.size() > 1 ? a[1].toInt() : 0, " \t\n"));
    });
    ts.registerNative("removeField", [](const Args& a) -> VMValue {
        return VMValue(removeUnit(arg(a, 0), a.size() > 1 ? a[1].toInt() : 0, "\t\n"));
    });
    ts.registerNative("removeRecord", [](const Args& a) -> VMValue {
        return VMValue(removeUnit(arg(a, 0), a.size() > 1 ? a[1].toInt() : 0, "\n"));
    });
    ts.registerNative("setRecord", [](const Args& a) -> VMValue {
        return VMValue(setRecord(arg(a, 0), a.size() > 1 ? a[1].toInt() : 0, arg(a, 2)));
    });
    ts.registerNative("expandEscape", [](const Args& a) -> VMValue { return VMValue(expandEscape(arg(a, 0))); });
    ts.registerNative("StripMLControlChars", [](const Args& a) -> VMValue {
        return VMValue(stripMLControlChars(arg(a, 0)));
    });
    // T2 getExpandedStrlen: tagged-string marks (0x10) and high bytes count twice.
    ts.registerNative("getExpandedStrlen", [](const Args& a) -> VMValue {
        int n = 0;
        for (unsigned char c : arg(a, 0)) n += (c == 0x10 || c >= 0x80) ? 2 : 1;
        return VMValue(n);
    });
    ts.registerNative("IRCToByte", [](const Args& a) -> VMValue { return VMValue(ircToByte(arg(a, 0))); });
    ts.registerNative("formatTimeString", [](const Args& a) -> VMValue {
        return VMValue(formatTimeString(arg(a, 0)));
    });
    ts.registerNative("addBadWord", [](const Args& a) -> VMValue { return VMValue(badWords().add(arg(a, 0)) ? 1 : 0); });
    ts.registerNative("containsBadWords", [](const Args& a) -> VMValue {
        return VMValue(badWords().contains(arg(a, 0)) ? 1 : 0);
    });

    // --- script engine -----------------------------------------------------
    ts.registerNative("deleteVariables", [&ts](const Args& a) -> VMValue {
        ts.deleteGlobals(arg(a, 0));
        return VMValue("");
    });
    ts.registerNative("trace", [&ts](const Args& a) -> VMValue {
        ts.setTrace(!a.empty() && a[0].toBool());
        Console::instance().printf(LogLevel::Info, "Console trace is %s", ts.traceEnabled() ? "on." : "off.");
        return VMValue("");
    });
    ts.registerNative("backtrace", [&ts](const Args&) -> VMValue {
        std::string trace;
        for (const auto& name : ts.callStack()) trace += "->" + name;
        Console::instance().printf(LogLevel::Info, "BackTrace: %s", trace.c_str());
        return VMValue("");
    });
    // Debug hooks with no behavior in the shipped build.
    ts.registerNative("callDebugFunction", [](const Args&) -> VMValue { return VMValue(""); });
    ts.registerNative("FreeMemoryDump", [](const Args&) -> VMValue {
        Console::instance().printf(LogLevel::Info, "FreeMemoryDump: Torch uses the system allocator.");
        return VMValue("");
    });
    ts.registerNative("MathInit", [](const Args& a) -> VMValue {
        // Torch always runs the C math path; unknown names warn as retail does.
        for (const auto& value : a) {
            std::string name = value.toString();
            for (char& c : name) c = (char)std::toupper((unsigned char)c);
            if (name != "DETECT" && name != "C" && name != "FPU" && name != "MMX" && name != "3DNOW" && name != "SSE")
                Console::instance().printf(LogLevel::Info,
                    "Error: MathInit(): ignoring unknown math extension '%s'", value.toString().c_str());
        }
        return VMValue("");
    });
    // DNetSetLogging(bool): trace packet headers and acknowledgements.
    ts.registerNative("DNetSetLogging", [](const Args& a) -> VMValue {
        V12::gDNetLog = !a.empty() && a[0].toBool()
            ? +[](const char* line) { Console::instance().printf(LogLevel::Info, "%s", line); }
            : nullptr;
        return VMValue("");
    });
    ts.registerNative("dbgSetParameters", [](const Args& a) -> VMValue {
        RemoteDebug::setDebugParameters(atoi(arg(a, 0).c_str()), arg(a, 1));
        return VMValue("");
    });

    // --- build and install -------------------------------------------------
    ts.registerNative("isAddon", [](const Args&) -> VMValue { return VMValue(0); });
    ts.registerNative("cdFileCheck", [](const Args&) -> VMValue { return VMValue(1); });
    // A PURE server is one whose scripts hash-verify against the shipped set;
    // Torch cannot verify that, which is retail's unverified answer.
    ts.registerNative("isPureServer", [](const Args&) -> VMValue { return VMValue(0); });
    ts.registerNative("WONUpdateCertificate", [](const Args&) -> VMValue {
        return VMValue(won::WonRuntime::instance().updateCertificate() ? 1 : 0);
    });

    // --- files ---------------------------------------------------------------
    ts.registerNative("getFileCount", [&ts](const Args& a) -> VMValue {
        // findFirstFile's match set (archives, loose files and the output dir).
        if (!ts.isFunction("findFirstFile")) return VMValue(0);
        int count = 0;
        for (VMValue f = ts.callFunction("findFirstFile", {VMValue(arg(a, 0))}); !f.toString().empty();
             f = ts.callFunction("findNextFile", {}))
            ++count;
        return VMValue(count);
    });
    ts.registerNative("getFileCreateTime", [](const Args& a) -> VMValue {
        const std::string name = arg(a, 0);
        if (name.empty()) return VMValue("");
        struct stat st{};
        const std::string path = outputPath(name);
        if (!path.empty() && ::stat(path.c_str(), &st) == 0)
            return VMValue(std::to_string((long)st.st_ctime));
        if (!Engine::instance().filesys) return VMValue("");
        const int64_t modified = Engine::instance().fs().fileModifyTime(name.c_str());
        return modified > 0 ? VMValue(std::to_string((long)modified)) : VMValue("");
    });
    // renameFile(cur, new): the new name keeps cur's directory and must not
    // exist; only written (on-disk) files can be renamed.
    ts.registerNative("renameFile", [](const Args& a) -> VMValue {
        const std::string from = arg(a, 0), to = arg(a, 1);
        const size_t slash = to.rfind('/');
        if (from.empty() || slash == std::string::npos || slash + 1 >= to.size()) return VMValue(0);
        const std::string fromPath = outputPath(from);
        const size_t fromSlash = from.rfind('/');
        const std::string target = (fromSlash == std::string::npos ? std::string() : from.substr(0, fromSlash + 1)) +
                                   to.substr(slash + 1);
        const std::string toPath = outputPath(target);
        std::error_code ec;
        if (fromPath.empty() || toPath.empty() || !std::filesystem::is_regular_file(fromPath, ec) ||
            std::filesystem::exists(toPath, ec))
            return VMValue(0);
        std::filesystem::rename(fromPath, toPath, ec);
        if (ec) return VMValue(0);
        Console::instance().printf(LogLevel::Info, "Renaming file '%s' to '%s'.", from.c_str(), to.c_str());
        return VMValue(1);
    });
    // Torch lists written files from disk on every search, so there is no
    // resource cache to rebuild.
    ts.registerNative("rebuildModPaths", [](const Args&) -> VMValue { return VMValue(""); });

    // --- platform ------------------------------------------------------------
    ts.registerNative("getClipboard", [](const Args&) -> VMValue {
        if (!SDL_HasClipboardText()) return VMValue("");
        char* text = SDL_GetClipboardText();
        std::string value = text ? text : "";
        SDL_free(text);
        return VMValue(value);
    });
    ts.registerNative("gotoWebPage", [](const Args& a) -> VMValue {
        std::string url = arg(a, 0);
        if (url.find("://") == std::string::npos && url.rfind("mailto:", 0) != 0) url = "http://" + url;
        if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0 && url.rfind("mailto:", 0) != 0)
            return VMValue("");
        if (!SDL_OpenURL(url.c_str()))
            Console::instance().printf(LogLevel::Warn, "gotoWebPage: %s", SDL_GetError());
        return VMValue("");
    });
    // getJoystickAxes(device): "" without a joystick, else the axis count and
    // a tab-separated letter per axis (X Y Z R U V), from the first stick.
    ts.registerNative("getJoystickAxes", [](const Args&) -> VMValue {
        int count = 0;
        SDL_JoystickID* sticks = SDL_GetJoysticks(&count);
        int axes = -1;
        if (sticks && count > 0) {
            if (SDL_Joystick* stick = SDL_GetJoystickFromID(sticks[0])) axes = SDL_GetNumJoystickAxes(stick);
        }
        SDL_free(sticks);
        if (axes < 0) return VMValue("");
        static const char* const names[6] = {"\tX", "\tY", "\tZ", "\tR", "\tU", "\tV"};
        axes = std::min(axes, 6);
        std::string out = std::to_string(axes);
        for (int i = 0; i < axes; ++i) out += names[i];
        return VMValue(out);
    });
    ts.registerNative("snapToggle", [](const Args&) -> VMValue {
        const bool on = !Console::instance().getBoolVariable("Torch::snap", false);
        Console::instance().setVariable("Torch::snap", on ? "1" : "0");
        return VMValue("");
    });
    // launchDedicatedServer(missionType, map, bots, [pure]): a dedicated
    // server in a terminal window, as retail starts tribes2d.
    ts.registerNative("launchDedicatedServer", [](const Args& a) -> VMValue {
        const auto self = torch_executable_path();
        if (self.empty()) return VMValue(0);
        const std::string server = (std::filesystem::path(self).parent_path() /
#ifdef _WIN32
                                    "torch_server.exe"
#else
                                    "torch_server"
#endif
                                   ).string();
        const std::string type = arg(a, 0), map = arg(a, 1);
        Console::instance().printf(LogLevel::Info,
            "** launching dedicated server - command line = \"%s -mission %s %s\" **",
            server.c_str(), map.c_str(), type.c_str());
#ifdef _WIN32
        return VMValue(torch_spawn({server, "-mission", map, type}, false) == 0 ? 1 : 0);
#else
        const pid_t pid = fork();
        if (pid != 0) return VMValue(pid != -1 ? 1 : 0);
        setsid();
        for (const char* term : {"xterm", "konsole", "rxvt"})
            execlp(term, term, "-T", "Tribes 2 Dedicated Server", "-e", server.c_str(), "-mission",
                   map.c_str(), type.c_str(), (char*)nullptr);
        execl(server.c_str(), server.c_str(), "-mission", map.c_str(), type.c_str(), (char*)nullptr);
        _exit(255);
#endif
    });
    ts.registerNative("pushServerAddress", [](const Args& a) -> VMValue {
        if (!Engine::instance().net) return VMValue("");
        auto& network = Engine::instance().network();
        if (!network.isQuerying()) network.querySingleServer(arg(a, 0).c_str());
        return VMValue("");
    });
    ts.registerNative("getDemoCurrentTime", [](const Args&) -> VMValue {
        if (!Engine::instance().hasGame() || !Engine::instance().game().isDemoPlaying()) return VMValue(-1);
        // The demo's tick count times 32 ms.
        return VMValue(((int)(Engine::instance().game().getDemoTime() * 1000.0f) >> 5) << 5);
    });

    // --- terrain -------------------------------------------------------------
    ts.registerNative("getTerrainHeight", [](const Args& a) -> VMValue {
        float x = 0, y = 0, height = 0;
        std::sscanf(arg(a, 0).c_str(), "%f %f", &x, &y);
        Point3F origin{};
        float square = 0;
        if (ServerContainer::terrainBlock(origin, square))
            ServerContainer::terrainHeight({x - origin.x, y - origin.y}, &height);
        return VMValue(height);
    });
    // echoTerrainTextures: each of the terrain's (up to eight) materials.
    ts.registerNative("echoTerrainTextures", [](const Args&) -> VMValue {
        if (!Engine::instance().hasGame() || !Engine::instance().game().hasWorld()) return VMValue("");
        const TerrainBlock* terrain = Engine::instance().game().world().terrain();
        if (!terrain) return VMValue("");
        for (size_t i = 0; i < terrain->textureNames.size() && i < 8; ++i)
            if (!terrain->textureNames[i].empty())
                Console::instance().printf(LogLevel::Info, "have terrain texture: %s", terrain->textureNames[i].c_str());
        return VMValue("");
    });
    // makeTestTerrain(fileName, [dml1..dml8]): a version 3 .ter in
    // base/terrains with a test heightfield (a bump every 128 squares, height
    // (1 - min(1, d / 64))^2 x 20000 in the file's fixed point), no square
    // flags, the given materials (extension dropped; "Default" without any)
    // and the texture/heightfield scripts empty.
    ts.registerNative("makeTestTerrain", [](const Args& a) -> VMValue {
        std::vector<std::string> materials;
        for (size_t i = 1; i < a.size() && materials.size() < 8; ++i) {
            std::string name = a[i].toString();
            const size_t dot = name.find('.');
            if (dot != std::string::npos) name.resize(dot);
            materials.push_back(name.substr(0, 255));
        }
        if (materials.empty()) materials.push_back("Default");
        std::string file = arg(a, 0);
        const size_t dot = file.rfind('.');
        if (dot == std::string::npos || strcasecmp(file.c_str() + dot, ".ter") != 0) file += ".ter";
        const std::string path = outputPath("terrains/" + file);
        if (path.empty()) return VMValue("");
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        FILE* out = std::fopen(path.c_str(), "wb");
        if (!out) return VMValue("");
        std::vector<uint8_t> bytes;
        bytes.reserve(1 + 65536 * 3 + 300);
        bytes.push_back(3);
        for (int y = 0; y < 256; ++y)
            for (int x = 0; x < 256; ++x) {
                const int dx = 64 - (x & 127), dy = 64 - (y & 127);
                const float d = std::min(1.0f, std::sqrt((float)(dx * dx + dy * dy)) * 0.015625f);
                const uint16_t h = (uint16_t)std::lround((1.0f - d) * (1.0f - d) * 20000.0f);
                bytes.push_back((uint8_t)(h & 0xff));
                bytes.push_back((uint8_t)(h >> 8));
            }
        bytes.insert(bytes.end(), 65536, 0);
        for (int i = 0; i < 8; ++i) {
            const std::string name = i < (int)materials.size() ? materials[(size_t)i] : std::string();
            bytes.push_back((uint8_t)name.size());
            bytes.insert(bytes.end(), name.begin(), name.end());
        }
        for (size_t i = 0; i < materials.size(); ++i) bytes.insert(bytes.end(), 65536, i == 0 ? 255 : 0);
        for (int i = 0; i < 8; ++i) bytes.push_back(0); // empty texture and heightfield scripts
        const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
        std::fclose(out);
        if (!ok) Console::instance().printf(LogLevel::Warn, "makeTestTerrain: could not write %s", path.c_str());
        return VMValue("");
    });
    // resetLighting: LightManager re-reads the hardware light limit
    // ($pref::OpenGL::maxHardwareLights), capped at what the renderer has.
    ts.registerNative("resetLighting", [](const Args&) -> VMValue {
        if (!Engine::instance().hasRenderer()) {
            Console::instance().printf(LogLevel::Info, "LightManager::cResetLighting: no client scenegraph!");
            return VMValue("");
        }
        const std::string pref = ScriptEngine::instance().ts() ? ScriptEngine::instance().ts()->getGlobal("$pref::OpenGL::maxHardwareLights").toString() : std::string();
        int lights = pref.empty() ? Engine::instance().renderer().config().maxLights : std::atoi(pref.c_str());
        if (lights > Renderer::maxDynamicLights()) {
            Console::instance().printf(LogLevel::Info, "LightManager::setMaxGLLights: too many lights.");
            lights = Renderer::maxDynamicLights();
        }
        Engine::instance().renderer().config().maxLights = std::max(0, lights);
        return VMValue("");
    });
    // panoramaScreenShot(file[, count]): count shots (3 by default) turning
    // 0.75 of the field of view each, saved as file-0.png, file-1.png, ...
    ts.registerNative("panoramaScreenShot", [](const Args& a) -> VMValue {
        if (!Engine::instance().hasGame() || !Engine::instance().hasRenderer()) return VMValue("");
        const std::string outputDir = Console::instance().getStringVariable("outputDir", "");
        std::string path;
        if (!TorchPath::safeOutputPath(outputDir.c_str(), arg(a, 0).c_str(), path)) {
            Console::instance().printf(LogLevel::Error, "Unsafe screenshot path: %s", arg(a, 0).c_str());
            return VMValue("");
        }
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        Engine::instance().game().startPanorama(path, a.size() > 1 ? a[1].toInt() : 3);
        return VMValue("");
    });

    // --- CD audio: Torch opens no CD device ----------------------------------
    ts.registerNative("redbookGetDeviceCount", [](const Args&) -> VMValue { return VMValue(0); });
    ts.registerNative("redbookGetDeviceName", [](const Args&) -> VMValue { return VMValue(""); });
    ts.registerNative("redbookGetTrackCount", [](const Args&) -> VMValue {
        redbookError("No device is currently open");
        return VMValue(0);
    });
    ts.registerNative("redbookGetVolume", [](const Args&) -> VMValue {
        redbookError("No device is currently open");
        return VMValue(0.0f);
    });
    ts.registerNative("redbookGetLastError", [](const Args&) -> VMValue {
        return VMValue(Console::instance().getStringVariable("Torch::redbookLastError", ""));
    });


    // --- SimObject / SimSet --------------------------------------------------
    // SimObject::dump: the fields, then the console methods its namespaces
    // reach.
    ts.registerNative("SimObject::dump", [&ts](const Args& a) -> VMValue {
        ScriptObject* object = a.empty() ? nullptr : ScriptEngine::instance().findObject(a[0].toString().c_str());
        if (!object) return VMValue("");
        auto& con = Console::instance();
        con.printf(LogLevel::Info, "Member Fields:");
        std::vector<std::pair<std::string, std::string>> fields;
        for (const auto& [name, value] : object->fields) fields.emplace_back(name, value.toString());
        std::sort(fields.begin(), fields.end(),
                  [](const auto& x, const auto& y) { return strcasecmp(x.first.c_str(), y.first.c_str()) < 0; });
        for (const auto& [name, text] : fields)
            if (!text.empty()) con.printf(LogLevel::Info, "  %s = \"%s\"", name.c_str(), expandEscape(text).c_str());
        con.printf(LogLevel::Info, "Tagged Fields:");
        con.printf(LogLevel::Info, "Methods:");
        std::vector<std::pair<std::string, std::string>> methods;
        for (const auto& space : ScriptEngine::instance().objectNamespaces(object))
            for (const auto& [key, command] : RetailCommands::table().byKey)
                if (strcasecmp(command->ns, space.c_str()) == 0 &&
                    std::none_of(methods.begin(), methods.end(),
                                 [&](const auto& m) { return strcasecmp(m.first.c_str(), command->name) == 0; }))
                    methods.emplace_back(command->name, command->usage);
        std::sort(methods.begin(), methods.end(),
                  [](const auto& x, const auto& y) { return strcasecmp(x.first.c_str(), y.first.c_str()) < 0; });
        for (const auto& [name, usage] : methods) con.printf(LogLevel::Info, "  %s() - %s", name.c_str(), usage.c_str());
        (void)ts;
        return VMValue("");
    });
    // SimSet::listObjects: "   id,"name": Class" per member ("(g)" after a group).
    ts.registerNative("SimSet::listObjects", [&ts](const Args& a) -> VMValue {
        if (a.empty()) return VMValue("");
        auto& engine = ScriptEngine::instance();
        const std::string set = a[0].toString();
        VMValue count;
        if (!ts.callObjectMethod(set, "getCount", {}, &count)) return VMValue("");
        for (int i = 0; i < count.toInt(); ++i) {
            VMValue member;
            if (!ts.callObjectMethod(set, "getObject", {VMValue(i)}, &member)) continue;
            ScriptObject* object = engine.findObject(member.toString().c_str());
            if (!object) continue;
            const bool group = EngineClasses::isA(object->className, "SimGroup");
            if (object->name.empty())
                Console::instance().printf(LogLevel::Info, "   %d: %s %s", engine.objectId(object),
                                           object->className.c_str(), group ? "(g)" : "");
            else
                Console::instance().printf(LogLevel::Info, "   %d,\"%s\": %s %s", engine.objectId(object),
                                           object->name.c_str(), object->className.c_str(), group ? "(g)" : "");
        }
        return VMValue("");
    });
    // SimObject::save(fileName, [selectedOnly]): the object as script between
    // the OBJECT WRITE markers, keeping what the file had around them.
    ts.registerNative("SimObject::save", [&ts](const Args& a) -> VMValue {
        ScriptObject* object = a.empty() ? nullptr : ScriptEngine::instance().findObject(a[0].toString().c_str());
        const std::string path = outputPath(arg(a, 1));
        if (!object || path.empty()) return VMValue(0);
        static const char* begin = "//--- OBJECT WRITE BEGIN ---";
        static const char* end = "//--- OBJECT WRITE END ---";
        std::string before, after, line;
        if (FILE* in = std::fopen(path.c_str(), "rb")) {
            std::string old;
            char buf[4096];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof(buf), in)) > 0) old.append(buf, n);
            std::fclose(in);
            const size_t b = old.find(begin);
            const size_t e = old.find(end);
            before = b == std::string::npos ? old : old.substr(0, b);
            if (e != std::string::npos) {
                const size_t next = old.find('\n', e);
                after = next == std::string::npos ? std::string() : old.substr(next + 1);
            }
        }
        std::string body;
        writeObject(ts, object, 0, body);
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        FILE* out = std::fopen(path.c_str(), "wb");
        if (!out) return VMValue(0);
        const std::string text = before + begin + "\r\n" + body + end + "\r\n" + after;
        std::fwrite(text.data(), 1, text.size(), out);
        std::fclose(out);
        return VMValue(1);
    });

    // --- terrain and editor ---------------------------------------------------
    for (const char* field : {"textureScript", "heightfieldScript"}) {
        const std::string name(field);
        const std::string upper = (char)std::toupper((unsigned char)name[0]) + name.substr(1);
        ts.registerNative("TerrainBlock::set" + upper, [name](const Args& a) -> VMValue {
            if (ScriptObject* t = a.empty() ? nullptr : ScriptEngine::instance().findObject(a[0].toString().c_str()))
                t->internals["__" + name] = VMValue(arg(a, 1));
            return VMValue("");
        });
        ts.registerNative("TerrainBlock::get" + upper, [name](const Args& a) -> VMValue {
            ScriptObject* t = a.empty() ? nullptr : ScriptEngine::instance().findObject(a[0].toString().c_str());
            if (!t) return VMValue("");
            auto it = t->internals.find("__" + name);
            return it == t->internals.end() ? VMValue("") : it->second;
        });
    }
    // The terrain's eight material names, one per line
    // (TerrainBlock::mMaterialFileName).
    ts.registerNative("TerrainEditor::getTerrainMaterials", [](const Args&) -> VMValue {
        if (!Engine::instance().hasGame()) return VMValue("");
        const TerrainBlock* t = Engine::instance().game().world().terrain();
        if (!t) return VMValue("");
        std::string list;
        for (size_t i = 0; i < 8; ++i) list += (i < t->textureNames.size() ? t->textureNames[i] : std::string()) + "\n";
        return VMValue(list);
    });
    // New material names: the terrain's material map is rebuilt with them.
    ts.registerNative("TerrainEditor::setTerrainMaterials", [](const Args& a) -> VMValue {
        if (!Engine::instance().hasGame()) return VMValue("");
        TerrainBlock* t = Engine::instance().game().world().terrain();
        if (!t) return VMValue("");
        std::vector<std::string> names;
        const std::string list = arg(a, 1);
        size_t start = 0;
        for (int i = 0; i < 8 && start <= list.size(); ++i) {
            size_t end = list.find('\n', start);
            if (end == std::string::npos) end = list.size();
            std::string name = list.substr(start, end - start);
            if (!name.empty() && name.back() == '\r') name.pop_back();
            if (!name.empty() && names.size() < 6) names.push_back(name);
            start = end + 1;
        }
        t->textureNames = std::move(names);
        t->buildMaterialMap();
        return VMValue("");
    });
    // Empty in the shipped engine.
    ts.registerNative("TerrainEditor::setTerraformOverlay", [](const Args&) -> VMValue { return VMValue(""); });
    GuiMenuBars::registerNatives(ts);
    ObjectTree::registerNatives(ts);
    GuiInspectors::registerNatives(ts);
    // SecureHTTPObject::setAuthenticated: later requests carry the login.
    ts.registerNative("SecureHTTPObject::setAuthenticated", [](const Args& a) -> VMValue {
        if (ScriptObject* o = a.empty() ? nullptr : ScriptEngine::instance().findObject(a[0].toString().c_str()))
            o->internals["__authenticated"] = VMValue(1);
        return VMValue("");
    });

    // --- the shape viewer (tribes2 -show) -----------------------------------
    ShowTool::registerNatives(ts);
}
