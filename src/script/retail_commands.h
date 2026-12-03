#pragma once
// The retail (build 25034) console command table and the argument checks the
// engine's Namespace::Entry::execute applies before running a command:
//
//   if (argc < mMinArgs || (mMaxArgs && argc > mMaxArgs)) {
//       Con::warnf("%s::%s - wrong number of arguments.", ns, name);
//       Con::warnf("usage: %s", mUsage);
//       return "";
//   }
//
// argc counts the function name and, for methods, the object. Torch natives
// get the arguments without the name (the object first for methods), so
// argc = args.size() + 1 in both cases.
//
// Torch registers some console methods under their bare name so the method
// dispatch can fall back to it. Retail has no global function by those names,
// so a global call to one is an unknown command (isMethodOnly).
#include "core/console.h"
#include "script/script_engine.h"

#include <cctype>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace RetailCommands {

struct Command {
    const char* ns;    // "" for a global function
    const char* name;
    int min, max;      // raw argc; max 0 = unlimited
    char type;         // S string, V void, I int, B bool
    const char* usage;
};

inline std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

struct Table {
    std::unordered_map<std::string, const Command*> byKey; // "ns::name" lowercase ("::name" global)
    std::unordered_set<std::string> globals, methods;      // lowercase bare names
};

inline const Table& table() {
    static const Command commands[] = {
#include "script/retail_commands.inc"
    };
    static const Table built = [] {
        Table t;
        for (const Command& c : commands) {
            t.byKey.emplace(lower(std::string(c.ns) + "::" + c.name), &c);
            (c.ns[0] ? t.methods : t.globals).insert(lower(c.name));
        }
        return t;
    }();
    return built;
}

inline const Command* find(std::string_view ns, std::string_view name) {
    const auto& t = table();
    auto it = t.byKey.find(lower(std::string(ns) + "::" + std::string(name)));
    return it == t.byKey.end() ? nullptr : it->second;
}

// A retail console method name with no retail global function of that name.
inline bool isMethodOnly(std::string_view name) {
    const auto& t = table();
    const std::string key = lower(name);
    return t.methods.count(key) && !t.globals.count(key);
}

// Namespace::Entry::execute's argument check; false (after the warnings)
// when the call must return "" without running.
inline bool argsOk(const Command& c, size_t argc) {
    if ((int)argc >= c.min && (c.max == 0 || (int)argc <= c.max)) return true;
    Console::instance().printf(LogLevel::Warn, "%s::%s - wrong number of arguments.", c.ns, c.name);
    Console::instance().printf(LogLevel::Warn, "usage: %s", c.usage);
    return false;
}

// The method call in progress: set by the method dispatch around a native
// call, so a native registered under its bare name can find the retail entry
// along the object's namespaces. Consumed by the first native that matches,
// so script code that native runs sees no method scope.
struct MethodCall {
    const std::vector<std::string>* spaces;
    std::string method;
    bool consumed = false;
};
inline std::vector<MethodCall*>& methodCalls() {
    static thread_local std::vector<MethodCall*> calls;
    return calls;
}
class MethodScope {
public:
    MethodScope(const std::vector<std::string>& spaces, const std::string& method)
        : call{&spaces, lower(method)} { methodCalls().push_back(&call); }
    ~MethodScope() { methodCalls().pop_back(); }
    MethodScope(const MethodScope&) = delete;
    MethodScope& operator=(const MethodScope&) = delete;
private:
    MethodCall call;
};

// The retail entry a method call reaches: the first of the object's
// namespaces with a console method of that name.
inline const Command* findAlong(const std::vector<std::string>& spaces, std::string_view method) {
    for (const auto& space : spaces)
        if (const Command* c = find(space, method)) return c;
    return nullptr;
}

using NativeFunc = std::function<VMValue(const std::vector<VMValue>&)>;

// Wraps a native registered as `registered` ("Ns::name" or a bare name) with
// the retail argument check.
inline NativeFunc wrap(const std::string& registered, NativeFunc fn) {
    const size_t split = registered.find("::");
    if (split != std::string::npos) {
        const Command* c = find(registered.substr(0, split), registered.substr(split + 2));
        if (!c) return fn;
        return [c, fn = std::move(fn)](const std::vector<VMValue>& args) -> VMValue {
            auto& calls = methodCalls();
            if (!calls.empty() && !calls.back()->consumed && calls.back()->method == lower(c->name))
                calls.back()->consumed = true;
            if (!argsOk(*c, args.size() + 1)) return VMValue("");
            return fn(args);
        };
    }
    const Command* global = find("", registered);
    if (!global && !table().methods.count(lower(registered))) return fn;
    return [global, name = lower(registered), fn = std::move(fn)](const std::vector<VMValue>& args) -> VMValue {
        const Command* c = global;
        auto& calls = methodCalls();
        if (!calls.empty() && !calls.back()->consumed && calls.back()->method == name) {
            calls.back()->consumed = true;
            c = findAlong(*calls.back()->spaces, name);
        }
        if (c && !argsOk(*c, args.size() + 1)) return VMValue("");
        return fn(args);
    };
}

} // namespace RetailCommands
