#pragma once
#include "script/script_engine.h"
#include "script/script_scheduler.h"
#include <vector>
#include <string>
#include <unordered_map>
#include <functional>
#include <cstdint>
#include <deque>

struct TSPosition {
    const char* ptr{};
    int line = 1;
    int col = 1;
};

enum class TSTokenType {
    Eof, Ident, Number, String, Semicolon, Comma, Colon, Dot,
    LParen, RParen, LBrace, RBrace, LBracket, RBracket,
    Plus, Minus, Star, Slash, Percent, At, Dollar, Tilde,
    Eq, EqEq, Neq, Lt, Gt, Le, Ge, StrEq, StrNeq,
    And, Or, Not, BitwiseAnd, BitwiseOr, BitwiseXor,
    Question, Shl, Shr,
    PlusPlus, MinusMinus,
    PlusEq, MinusEq, StarEq, SlashEq, PercentEq, BitAndEq, BitOrEq, BitXorEq,
    ShlEq, ShrEq,
    Hash, New, If, Else, For, While, Do, Switch, Case, Default,
    Return, Break, Continue, Function, Package, Datablock, Parent, This,
    True, False, Null, SwitchStr
};

struct TSToken {
    TSTokenType type;
    std::string text;
    double numVal{};
    TSPosition pos;
    bool tagged = false; // 'single-quoted': a tagged string
};

class TSLocals {
public:
    void push();
    void pop();
    void set(const std::string& name, const VMValue& val);
    VMValue get(const std::string& name);
    size_t depth() const { return scopes.size(); }
    std::unordered_map<std::string, VMValue>& top() { return scopes.back(); }
private:
    // A paused debugger can evaluate against an older scope while pushing a temporary one.
    std::deque<std::unordered_map<std::string, VMValue>> scopes;
};

struct DSOFunction;
class TSFunc {
public:
    std::vector<std::string> params;
    std::string body;
    std::string filename;
    int line = 1;          // file line of the body's opening brace
    bool isDSO = false;
    DSOFunction* dsoFunc = nullptr;
};

class TorqueScript {
public:
    TorqueScript();
    ~TorqueScript();

    void init();
    void shutdown();

    VMValue execute(const std::string& source, const std::string& filename = "");
    // The remote debugger: code run in a compiled function's frame (its
    // %locals read and written back), and a source file's break lines.
    VMValue executeWithLocals(const std::string& source, std::unordered_map<std::string, VMValue>& vmLocals,
                              bool keysHaveSigil = true);
    std::vector<int> breakLines(const std::string& file);
    VMValue executeFile(const std::string& path);
    void unloadFile(const std::string& path);
    bool hasFunction(const std::string& name) const;
    // Console isFunction: a script function or a native in the global namespace.
    bool isFunction(const std::string& name) const;
    const std::string& dbgFile() const;
    int dbgLine() const;
    std::string currentFunction() const;
    VMValue callFunction(const std::string& name, const std::vector<VMValue>& args);
    bool activatePackage(const std::string& name);
    bool deactivatePackage(const std::string& name);
    void clearPackages();
    bool isActivePackage(const std::string& name) const;
    // A package of that name has been declared (isPackage).
    bool isPackage(const std::string& name) const;
    int scheduleEvent(double now, double delay, const std::string& object,
                      const std::string& command, const std::vector<VMValue>& args, bool onObject = false);
    // obj.method(args): the object's linked namespaces in order (script
    // function, then console method), then Torch's flat console methods.
    // Returns false when nothing handles it.
    bool callObjectMethod(const std::string& object, const std::string& method,
                          const std::vector<VMValue>& args, VMValue* result = nullptr);
    bool cancelEvent(int id);
    size_t cancelEventsForObject(const std::string& object);
    bool isEventPending(int id) const;
    size_t processScheduledEvents(double now);
    void clearScheduledEvents();
    bool dispatchClientCommand(const std::vector<std::string>& args);
    bool dispatchServerCommand(const std::vector<std::string>& args);
    bool dispatchMissionCallback(const std::string& name,
                                 const std::vector<VMValue>& args = {});

    void setGlobal(const std::string& name, const VMValue& val);
    // Con::setLocalVariable: sets a variable in the executing function's frame
    // (a native uses it to return values through a named argument, as nextToken does).
    void setLocal(const std::string& name, const VMValue& val);
    VMValue getGlobal(const std::string& name);
    // Dictionary::deleteVariables: removes every global matching the
    // wildcard pattern (* and ?, case-insensitive; "$" optional).
    size_t deleteGlobals(const std::string& pattern);
    // Every global's name (with its "$").
    std::vector<std::string> globalNames() const;
    // trace(bool): log script function entry and exit (compiledEval.cc).
    void setTrace(bool on);
    bool traceEnabled() const;
    // The script functions being executed, outermost first (backtrace()).
    const std::vector<std::string>& callStack() const;

    void registerNative(const std::string& name,
        std::function<VMValue(const std::vector<VMValue>&)> fn);

    VMValue callFunctionImpl(const std::string& name, const std::vector<VMValue>& args);

    // Nested exec: save outer state, execute source, restore outer state, return result
    VMValue executeNested(const std::string& source, const std::string& path);
    // Loads compiled bytecode (a retail or Torch-built .dso), registers its
    // functions and runs its top-level code. False if the VM rejects the file.
    // Object creation shared with the DSO VM (see the .cpp).
    void nameNewObject(ScriptObject* obj);
    VMValue registerNewObject(ScriptObject* obj, ScriptObject* enclosing);
    VMValue registerNewDatablock(ScriptObject* object);
    bool executeDsoBytes(const std::vector<uint8_t>& dsoData, const std::string& dsoPath,
                         const std::string& scriptPath);
    bool writeCompileDependencyManifest(const std::string& dsoPath,
                                        const std::string& sourcePath);

    using NativeFunc = std::function<VMValue(const std::vector<VMValue>&)>;
    const std::unordered_map<std::string, NativeFunc>& getNatives() const;

private:
    bool dispatchPrefixedFunction(const std::string& prefix,
                                  const std::vector<std::string>& words);
    struct Impl;
    Impl* impl;
};
