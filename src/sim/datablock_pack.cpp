#include "sim/datablock_pack.h"
#include "net/v12_registry.h"
#include "script/script_engine.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <sstream>
#include <strings.h>
#include <vector>

namespace DataBlockPack {

static const VMValue* field(const ScriptObject* data, const char* name) {
    if (!data) return nullptr;
    for (const auto& [key, value] : data->fields)
        if (strcasecmp(key.c_str(), name) == 0) return &value;
    return nullptr;
}

static std::vector<float> floats(const std::string& text) {
    std::vector<float> out;
    std::istringstream in(text);
    float v;
    while (in >> v) out.push_back(v);
    return out;
}

bool Context::has(const char* name) const { return field(data, name) != nullptr; }

static int findShapeName(const std::vector<std::string>& names, const std::string& name) {
    if (name.empty()) return -1;
    for (size_t i = 0; i < names.size(); ++i)
        if (strcasecmp(names[i].c_str(), name.c_str()) == 0) return (int)i;
    return -1;
}

int Context::findSequence(const std::string& name) const {
    const ShapeNames* names = shapeNames ? shapeNames(str("shapeFile")) : nullptr;
    return names ? findShapeName(names->sequences, name) : -1;
}

int Context::findSequenceIn(const char* shapeField, const std::string& name) const {
    const ShapeNames* names = shapeNames ? shapeNames(str(shapeField)) : nullptr;
    return names ? findShapeName(names->sequences, name) : -2;
}

int Context::findNode(const std::string& name) const {
    const ShapeNames* names = shapeNames ? shapeNames(str("shapeFile")) : nullptr;
    return names ? findShapeName(names->nodes, name) : -1;
}

std::string Context::str(const char* name, const std::string& fallback) const {
    const VMValue* v = field(data, name);
    return v ? v->toString() : fallback;
}

float Context::f32(const char* name, float fallback) const {
    const VMValue* v = field(data, name);
    return v ? (float)std::atof(v->toString().c_str()) : fallback;
}

int32_t Context::s32(const char* name, int32_t fallback) const {
    const VMValue* v = field(data, name);
    return v ? (int32_t)std::atoi(v->toString().c_str()) : fallback;
}

bool Context::boolean(const char* name, bool fallback) const {
    const VMValue* v = field(data, name);
    if (!v) return fallback;
    const std::string text = v->toString();
    return strcasecmp(text.c_str(), "true") == 0 || std::atof(text.c_str()) != 0.0;
}

std::array<float, 4> Context::colorF(const char* name, std::array<float, 4> fallback) const {
    const VMValue* v = field(data, name);
    if (!v) return fallback;
    const auto f = floats(v->toString());
    std::array<float, 4> out{0, 0, 0, 1};
    for (size_t i = 0; i < f.size() && i < 4; ++i) out[i] = f[i];
    return out;
}

std::array<float, 3> Context::point(const char* name, std::array<float, 3> fallback) const {
    const VMValue* v = field(data, name);
    if (!v) return fallback;
    const auto f = floats(v->toString());
    std::array<float, 3> out{0, 0, 0};
    for (size_t i = 0; i < f.size() && i < 3; ++i) out[i] = f[i];
    return out;
}

int Context::enumValue(const char* name, std::initializer_list<const char*> names, int fallback) const {
    const VMValue* v = field(data, name);
    if (!v) return fallback;
    const std::string text = v->toString();
    int i = 0;
    for (const char* candidate : names) {
        if (strcasecmp(text.c_str(), candidate) == 0) return i;
        ++i;
    }
    return fallback;
}

// A datablock field is resolved when the datablock is declared
// (TypeGameBaseDataPtr and friends): a name declared only later is unknown
// then, and the field stays empty. Datablock ids follow creation order, so a
// reference past the newest id at the declaration was such a forward name.
static uint32_t declaredRef(const ScriptObject* data, uint32_t id) {
    if (!data || !id || data->id <= 0) return id;
    int newest = data->id - 1;
    if (auto it = data->internals.find("__dbRedeclaredAt"); it != data->internals.end())
        newest = std::max(newest, std::atoi(it->second.toString().c_str()));
    return (int)id > newest && (int)id != data->id ? 0 : id;
}

uint32_t Context::ref(const char* name) const {
    const VMValue* v = field(data, name);
    if (!v || !resolver) return 0;
    const std::string text = v->toString();
    return text.empty() ? 0 : declaredRef(data, resolver(text));
}

uint32_t Context::resolve(const std::string& name) const {
    return resolver && !name.empty() ? declaredRef(data, resolver(name)) : 0;
}

void Context::writeRef(uint32_t id) {
    if (w.writeFlag(id >= ObjectIdFirst && id <= ObjectIdLast)) w.writeRangedU32(id, ObjectIdFirst, ObjectIdLast);
}

void Context::writeColorI(const std::array<float, 4>& c) {
    for (float v : c) w.writeInt((int32_t)std::clamp((int)(v * 255.0f + 0.5f), 0, 255), 8);
}

static std::map<std::string, PackFn>& table() {
    static std::map<std::string, PackFn> t;
    return t;
}

void registerClass(const std::string& className, PackFn fn) { table()[className] = std::move(fn); }

const PackFn* find(const std::string& className) {
    registerAll();
    auto it = table().find(className);
    return it == table().end() ? nullptr : &it->second;
}

int classIndex(const std::string& className) {
    for (size_t i = 0; i < V12::DataBlockClassCount; ++i)
        if (V12::DataBlockClassNames[i] == className) return (int)i;
    return -1;
}

void registerAll() {
    static bool done = false;
    if (done) return;
    done = true;
    registerShapes();
    registerProjectiles();
    registerEffects();
    registerMisc();
}

} // namespace DataBlockPack
