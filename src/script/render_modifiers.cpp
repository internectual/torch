#include "script/render_modifiers.h"

#include "core/console.h"
#include "core/engine.h"
#include "core/hook_options.h"
#include "game/game.h"
#include "script/script_engine.h"
#include "script/torquescript.h"

#include <cstdlib>
#include <strings.h>
#include <fstream>
#include <filesystem>
#include <sstream>

using namespace RenderRules;

namespace {

constexpr double kConnectRetryInterval = 0.5;  // seconds, as the hook (RENDER_CONNECT_RETRY_*)
constexpr double kConnectRetryWindow = 10.0;
constexpr double kDedicatedInterval = 1.0 / 60.0;

bool readFile(const std::string& path, std::string& out) {
    std::ifstream in(path);
    // Default rule files are shipped with Torch. Resolve them relative to the
    // executable when launched from a different working directory, including
    // both build-tree and installed layouts. Explicit paths keep their usual
    // working-directory semantics.
    if (!in && (path == "config/render-modifiers.datablocks.cfg" ||
                path == "config/render-modifiers.objects.cfg")) {
        std::error_code error;
        const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
        if (!error) {
            const auto root = executable.parent_path().parent_path();
            for (const auto& candidate : {root / path, root / "share" / "torch" / path}) {
                in.clear();
                in.open(candidate);
                if (in) break;
            }
        }
    }
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

// A scripted object or mission object, whichever holds the fields.
struct Target {
    int id;
    const std::string* className;
    const std::string* name;
    const FieldMap* fields;
};

std::string quoteForScript(const std::string& v) {
    std::string out = "\"";
    for (char c : v) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

struct Write {
    int id;
    std::string field, value;
    bool sky;  // a Sky field the engine caches (materialList, useSkyTextures)
};

bool isSky(const Target& t, const std::string& field) {
    return strcasecmp(t.className->c_str(), "Sky") == 0 &&
           (strcasecmp(field.c_str(), "materialList") == 0 || strcasecmp(field.c_str(), "useSkyTextures") == 0);
}

std::string currentValue(const FieldMap& fields, const std::string& field) {
    auto it = fields.find(field);
    return it == fields.end() ? std::string() : it->second.toString();
}

}  // namespace

RenderModifiers& RenderModifiers::instance() {
    static RenderModifiers m;
    return m;
}

void RenderModifiers::reload() {
    rules_.clear();
    auto& options = HookOptions::instance();
    struct Source { std::string path; bool frameOnly; };
    // Each file has its own switch; the path stays so a file can be turned off and on again.
    std::vector<Source> sources;
    if (options.getBool("render.datablock_rules_enabled")) {
        sources.push_back({options.get("render.datablock_rules"), false});
        if (const char* legacy = getenv("T2LAUNCH_DATABLOCK_CONFIG"); legacy && *legacy)
            sources.push_back({legacy, false});
    }
    if (options.getBool("render.object_rules_enabled"))
        sources.push_back({options.get("render.object_rules"), true});
    for (const auto& source : sources) {
        if (source.path.empty()) continue;
        std::string text;
        if (!readFile(source.path, text)) {
            Console::instance().printf(LogLevel::Warn, "render modifiers: cannot read %s", source.path.c_str());
            continue;
        }
        std::vector<int> badLines;
        const size_t before = rules_.size();
        parseText(text, source.frameOnly, rules_, &badLines);
        for (int line : badLines)
            Console::instance().printf(LogLevel::Warn, "render modifiers: %s:%d: invalid rule", source.path.c_str(), line);
        Console::instance().printf(LogLevel::Info, "render modifiers: %zu rule(s) from %s", rules_.size() - before,
                                   source.path.c_str());
    }
    optionRevision_ = options.revision();
    context_.clear();
}

std::string RenderModifiers::connectionContext() const {
    auto& engine = ScriptEngine::instance();
    auto idOf = [&](const char* name) {
        ScriptObject* o = engine.findObject(name);
        return o ? o->id : 0;
    };
    return std::to_string(idOf("ServerConnection")) + ":" + std::to_string(idOf("MissionGroup"));
}

void RenderModifiers::tick(double now, bool dedicated) {
    auto& options = HookOptions::instance();
    if (options.revision() != optionRevision_) reload();
    if (rules_.empty()) return;

    if (dedicated) {
        if (now - lastFrame_ < kDedicatedInterval) return;
        lastFrame_ = now;
    }
    // A new connection or mission restarts the connect-phase window; the
    // rules are idempotent, so retrying until objects exist is safe.
    const std::string context = connectionContext();
    if (context != context_) {
        context_ = context;
        connectUntil_ = now + kConnectRetryWindow;
        nextConnect_ = now;
    }
    if (now <= connectUntil_ && now >= nextConnect_) {
        apply(Phase::Connect, dedicated);
        nextConnect_ = now + kConnectRetryInterval;
    }
    apply(Phase::Frame, dedicated);
}

void RenderModifiers::apply(Phase phase, bool dedicated) {
    std::vector<const Rule*> active;
    for (const auto& rule : rules_) {
        if (rule.phase != phase) continue;
        if (rule.scope == Scope::Server && !dedicated) continue;
        if (rule.scope == Scope::Client && dedicated) continue;
        active.push_back(&rule);
    }
    if (active.empty()) return;

    auto& engine = ScriptEngine::instance();
    std::vector<Target> targets;
    targets.reserve(engine.objects.size());
    for (const auto& [key, object] : engine.objects)
        if (object) targets.push_back({object->id, &object->className, &object->name, &object->fields});
    for (const auto& object : engine.missionObjects())
        targets.push_back({object.id, &object.className, &object.name, &object.fields});

    std::vector<Write> writes;
    for (const Rule* rule : active) {
        for (const Target& target : targets) {
            const std::string& subject = rule->classSelector ? *target.className : *target.name;
            if (subject.empty() || !globMatch(rule->selector, subject)) continue;
            const FieldMap& fields = *target.fields;
            if (rule->conditions.empty()) {
                const std::string& value = rule->actions.front().value;
                if (hasWildcard(rule->fieldPattern)) {
                    // A wildcard field pattern covers registered and dynamic fields that exist.
                    for (const auto& [field, current] : fields)
                        if (globMatch(rule->fieldPattern, field) && current.toString() != value)
                            writes.push_back({target.id, field, value, isSky(target, field)});
                } else if (currentValue(fields, rule->fieldPattern) != value) {
                    writes.push_back({target.id, rule->fieldPattern, value, isSky(target, rule->fieldPattern)});
                }
                continue;
            }
            bool holds = true;
            for (const auto& c : rule->conditions)
                if (!conditionHolds(currentValue(fields, c.field), c.op, c.value)) { holds = false; break; }
            if (!holds) continue;
            for (const auto& a : rule->actions)
                if (currentValue(fields, a.field) != a.value) writes.push_back({target.id, a.field, a.value, isSky(target, a.field)});
        }
    }
    // Write through TorqueScript so GUI controls, datablocks and
    // onFieldModified see exactly what a script assignment does.
    std::string script;
    for (const auto& w : writes)
        script += "$RenderModifier::obj = " + std::to_string(w.id) + "; $RenderModifier::obj." + w.field + " = " +
                  quoteForScript(w.value) + ";\n";
    const bool hasWorld = Engine::instance().hasGame();
    const auto originalMaterial = hasWorld ? Engine::instance().game().world().skyMaterialList : std::string{};
    const bool originalSkyTextures = hasWorld && Engine::instance().game().world().sky()->useSkyTextures;
    if (!script.empty()) engine.executeString(script.c_str());

    // The world keeps its own copy of the material path; writing the script
    // object's field alone does not update it. Apply all Sky writes before
    // refreshing, including skies whose object name is not literally "Sky".
    if (hasWorld) {
        auto& world = Engine::instance().game().world();
        bool useSkyTextures = world.sky()->useSkyTextures;
        for (const auto& w : writes) {
            if (!w.sky) continue;
            if (strcasecmp(w.field.c_str(), "materialList") == 0)
                world.setSkyMaterialList(w.value);
            else if (strcasecmp(w.field.c_str(), "useSkyTextures") == 0)
                useSkyTextures = !(w.value == "0" || strcasecmp(w.value.c_str(), "false") == 0);
        }
        // A remote scene's Sky is reconstructed from a ghost, not necessarily
        // registered as a TorqueScript object. Apply class:Sky rules to that
        // rendered instance too, so default and user rules work during live
        // connections and recording playback.
        if (!dedicated && world.isLoaded()) {
            auto value = [&](const std::string& field) -> std::string {
                if (strcasecmp(field.c_str(), "materialList") == 0) return world.skyMaterialList;
                if (strcasecmp(field.c_str(), "useSkyTextures") == 0) return useSkyTextures ? "1" : "0";
                return {};
            };
            for (const Rule* rule : active) {
                if (!rule->classSelector || !globMatch(rule->selector, "Sky")) continue;
                bool matches = true;
                for (const auto& condition : rule->conditions)
                    if (!conditionHolds(value(condition.field), condition.op, condition.value)) {
                        matches = false;
                        break;
                    }
                if (!matches) continue;
                for (const auto& action : rule->actions) {
                    if (strcasecmp(action.field.c_str(), "materialList") == 0 &&
                        world.skyMaterialList != action.value) {
                        world.setSkyMaterialList(action.value);
                    } else if (strcasecmp(action.field.c_str(), "useSkyTextures") == 0) {
                        const bool enabled = !(action.value == "0" ||
                            strcasecmp(action.value.c_str(), "false") == 0);
                        useSkyTextures = enabled;
                    }
                }
            }
        }
        // Ghosted mission fields can stay at their authored values, so the
        // same script writes recur every frame. Reload assets only when the
        // final rendered sky differs, not for an idempotent assignment.
        if (world.skyMaterialList != originalMaterial || useSkyTextures != originalSkyTextures) {
            const bool loaded = world.refreshSky(useSkyTextures);
            Console::instance().printf(loaded ? LogLevel::Info : LogLevel::Warn,
                "render modifiers: sky material '%s' %s", world.skyMaterialList.c_str(),
                loaded ? "loaded" : "could not be loaded");
        }
    }
}
