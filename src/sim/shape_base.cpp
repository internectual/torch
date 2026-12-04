#include "sim/shape_base.h"
#include "sim/shape_collision_math.h"
#include "sim/server_container.h"
#include "sim/vehicle.h"
#include "sim/static_shapes.h"
#include "sim/trigger.h"
#include "sim/sim_state.h"
#include <unordered_map>
#include "core/engine.h"
#include "render/dts_loader.h"
#include "sim/datablock_pack.h"
#include "sim/engine_classes.h"
#include "sim/game_connection.h"
#include "sim/nav_graph.h"
#include "sim/net_string_table.h"
#include "sim/player.h"
#include "sim/projectiles.h"
#include "sim/force_field.h"
#include "sim/shape_node_transform.h"
#include "sim/target_manager.h"
#include "sim/containers.h"
#include "sim/torque_math.h"
#include "script/script_engine.h"
#include "script/torquescript.h"
#include "core/console.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <limits>
#include <strings.h>

static const char* sDamageStateName[] = {"Enabled", "Disabled", "Destroyed"};

float ShapeBase::getEnergyValue() const {
    const float max = maxEnergy();
    return max > 0.0f ? energy / max : 0.0f;
}

void ShapeBase::setEnergyLevel(float level) {
    if (damageState == Enabled) energy = std::clamp(level, 0.0f, std::max(0.0f, maxEnergy()));
}

void ShapeBase::setControlDirty() {
    if (controllingClient.empty()) return;
    if (auto* connection = EngineObjects::get<GameConnection>(controllingClient))
        connection->setControlObjectDirty();
}

void ShapeBase::readFields() {
    SceneObject::readFields();
    heat = std::clamp(dataFloat("heat", 1.0f), 0.0f, 1.0f);
    updateMass();
}

bool ShapeBase::playAudio(uint32_t slot, uint32_t profileId) {
    if (slot >= MaxSoundThreads || profileId < DataBlockPack::ObjectIdFirst ||
        profileId > DataBlockPack::ObjectIdLast)
        return false;
    auto& sound = soundThreads[slot];
    const uint32_t profileIndex = profileId - DataBlockPack::ObjectIdFirst;
    if (!sound.playing || sound.profileId != profileIndex) {
        sound.playing = true;
        sound.profileId = profileIndex;
        setMaskBits(SoundMaskN << slot);
    }
    return true;
}

bool ShapeBase::stopAudio(uint32_t slot) {
    if (slot >= MaxSoundThreads) return false;
    auto& sound = soundThreads[slot];
    if (sound.playing) {
        sound.playing = false;
        setMaskBits(SoundMaskN << slot);
    }
    return true;
}

void ShapeBase::updateMass() {
    effectiveMass = dataFloat("mass", 1.0f);
    for (const MountedImage& image : images)
        if (image.dataBlock) effectiveMass += image.dataBlock->mass;
}

void ShapeBase::onRemove() {
    if (auto* driver = controllingObject.empty() ? nullptr : EngineObjects::get<PlayerObject>(controllingObject))
        driver->setControlObject({});
    controllingObject.clear();
    GameBase::onRemove();
}

bool ShapeBase::onNewDataBlock() {
    if (!GameBase::onNewDataBlock()) return false;
    setMaskBits(DamageMask);
    for (uint32_t i = 0; i < MaxScriptThreads; i++)
        if (threads[i].sequence != -1) setThreadSequence(i, threads[i].sequence, true);
    energy = 0;
    damage = 0;
    damageState = Enabled;
    repairReserve = 0;
    updateDamageLevel();
    cameraFov = dataFloat("cameraDefaultFov", 90.0f);
    updateMass();
    return true;
}

void ShapeBase::setDamageLevel(float level) {
    if (invincible() || level == damage) return;
    damage = std::clamp(level, 0.0f, maxDamage());
    updateDamageLevel();
    setMaskBits(DamageMask);
    callDataBlock("onDamage");
}

void ShapeBase::applyRepair(float amount) {
    if (amount > 0 && (repairReserve += amount) > damage) repairReserve = damage;
}

float ShapeBase::getDamageValue() const {
    const float max = maxDamage();
    return max > 0.0f ? damage / max : 0.0f;
}

const char* ShapeBase::damageStateName() const { return sDamageStateName[damageState]; }

void ShapeBase::setDamageState(DamageState state) {
    if (damageState == state) return;
    const char* callback = nullptr;
    const std::string lastState = damageStateName();
    switch (state) {
        case Destroyed:
            if (damageState == Enabled) setDamageState(Disabled);
            callback = "onDestroyed";
            break;
        case Disabled:
            if (damageState == Enabled) callback = "onDisabled";
            break;
        case Enabled:
            callback = "onEnabled";
            break;
    }
    damageState = state;
    if (damageState != Enabled) {
        repairReserve = 0;
        energy = 0;
    }
    if (callback) callDataBlock(callback, {lastState});
}

bool ShapeBase::setDamageState(const std::string& name) {
    for (int i = 0; i < 3; ++i)
        if (strcasecmp(name.c_str(), sDamageStateName[i]) == 0) {
            setDamageState(DamageState(i));
            return true;
        }
    return false;
}

// ---------------------------------------------------------------------------
// ShapeBaseImageData (shapeImage.cc): onAdd's state[] from the persist fields.

namespace {

constexpr float TickSec = 0.032f; // TickMs / 1000
using Matrix = std::array<float, 16>;
const Matrix kIdentity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

std::string indexed(const char* base, int index) {
    return std::string(base) + "[" + std::to_string(index) + "]";
}

// The datablock object `name` names when it is a ShapeBaseImageData (the
// engine's Sim::findObject(argv, ShapeBaseImageData*)).
ScriptObject* imageDataBlockObject(const std::string& name) {
    if (name.empty()) return nullptr;
    ScriptObject* object = ScriptEngine::instance().findObject(name.c_str());
    if (!object || !object->internals.count("__datablockKey") ||
        !EngineClasses::isA(object->className, "ShapeBaseImageData"))
        return nullptr;
    return object;
}

int imageDataBlockId(const std::string& name) {
    ScriptObject* object = imageDataBlockObject(name);
    return object ? ScriptEngine::instance().objectId(object) : 0;
}

// MatrixF::set(EulerF(x, 0, 0)) and set(EulerF(0, 0, z)) (m_matF_set_euler).
Matrix rotX(float x) {
    const float c = std::cos(x), s = std::sin(x);
    return {1, 0, 0, 0, 0, c, s, 0, 0, -s, c, 0, 0, 0, 0, 1};
}
Matrix rotZ(float z) {
    const float c = std::cos(z), s = std::sin(z);
    return {c, s, 0, 0, -s, c, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
}

// Player fallback when a shape has no "eye" node; otherwise the named node
// transform is read from its current DTS thread pose.
float boxHeight(const ShapeBase& shape) {
    ScriptObject* data = ScriptEngine::instance().findObject(shape.dataBlock().c_str());
    return Fields::point(data, "boxSize", {1, 1, 2})[2]; // PlayerData's default
}
float eyeHeight(const ShapeBase& shape) {
    return dynamic_cast<const PlayerObject*>(&shape) ? boxHeight(shape) * 0.9f : 0.0f;
}

// Bind-pose node transforms for image shapes, whose instances are not
// controlled by the owning ShapeBase script threads.
const std::unordered_map<std::string, TorqueMath::Matrix>* shapeNodes(const std::string& shapeFile) {
    static std::unordered_map<std::string, std::unordered_map<std::string, TorqueMath::Matrix>> cache;
    if (shapeFile.empty() || !Engine::instance().filesys) return nullptr;
    std::string key = shapeFile;
    for (char& ch : key) ch = (char)std::tolower((unsigned char)ch);
    auto it = cache.find(key);
    if (it == cache.end()) {
        std::unordered_map<std::string, TorqueMath::Matrix> nodes;
        const auto bytes = Engine::instance().fs().read(("shapes/" + shapeFile).c_str());
        if (!bytes.empty()) {
            const DTSLoadResult shape = loadDTS(bytes.data(), bytes.size(), shapeFile.c_str());
            for (size_t n = 0; n < shape.nodes.size() && n < shape.defaultTransforms.size(); ++n) {
                std::string name = shape.nodes[n].name;
                for (char& ch : name) ch = (char)std::tolower((unsigned char)ch);
                nodes[name] = ShapeNodeTransform::toTorque(shape.defaultTransforms[n]);
            }
        }
        it = cache.emplace(key, std::move(nodes)).first;
    }
    return &it->second;
}

// The shape's bounds (TSShape::bounds, shape space).
bool shapeBounds(const std::string& shapeFile, float lo[3], float hi[3]) {
    static std::unordered_map<std::string, std::array<float, 6>> cache;
    if (shapeFile.empty() || !Engine::instance().filesys) return false;
    std::string key = shapeFile;
    for (char& ch : key) ch = (char)std::tolower((unsigned char)ch);
    auto it = cache.find(key);
    if (it == cache.end()) {
        std::array<float, 6> box{0, 0, 0, -1, -1, -1};
        const auto bytes = Engine::instance().fs().read(("shapes/" + shapeFile).c_str());
        if (!bytes.empty()) {
            const DTSLoadResult shape = loadDTS(bytes.data(), bytes.size(), shapeFile.c_str());
            // The loader's frame has height in y and forward in z.
            if (shape.hasBounds)
                box = {shape.boundsMin.x, shape.boundsMin.z, shape.boundsMin.y,
                       shape.boundsMax.x, shape.boundsMax.z, shape.boundsMax.y};
        }
        it = cache.emplace(key, box).first;
    }
    const auto& b = it->second;
    if (b[3] < b[0]) return false;
    lo[0] = b[0]; lo[1] = b[1]; lo[2] = b[2]; hi[0] = b[3]; hi[1] = b[4]; hi[2] = b[5];
    return true;
}

bool shapeNodeTransform(const std::string& shapeFile, const char* node, TorqueMath::Matrix& out) {
    const auto* nodes = shapeNodes(shapeFile);
    if (!nodes) return false;
    const auto found = nodes->find(node);
    if (found == nodes->end()) return false;
    out = found->second;
    return true;
}

std::string objectShapeFile(const ShapeBase& shape) {
    ScriptObject* data = ScriptEngine::instance().findObject(shape.dataBlock().c_str());
    return Fields::string(data, "shapeFile", "");
}

std::array<float, 16> translation(const float p[3]) {
    return {1, 0, 0, p[0], 0, 1, 0, p[1], 0, 0, 1, p[2], 0, 0, 0, 1};
}

} // namespace

std::string shapeFileOf(const ShapeBase& shape) { return objectShapeFile(shape); }

namespace {
// TSShape::sequences as the shape stores them: name, duration, cyclic.
struct SequenceInfo { std::string name; float duration; bool cyclic; };
const DTSLoadResult* shapeData(const std::string& shapeFile) {
    static std::unordered_map<std::string, DTSLoadResult> cache;
    if (shapeFile.empty() || !Engine::instance().filesys) return nullptr;
    std::string key = shapeFile;
    for (char& ch : key) ch = (char)std::tolower((unsigned char)ch);
    auto it = cache.find(key);
    if (it == cache.end()) {
        DTSLoadResult shape;
        const auto bytes = Engine::instance().fs().read(("shapes/" + shapeFile).c_str());
        if (!bytes.empty()) {
            shape = loadDTS(bytes.data(), bytes.size(), shapeFile.c_str());
            // Pose evaluation needs only the hierarchy, bind transforms, and
            // sequence keys. Do not retain mesh/texture buffers per object
            // shape just because a script queried an eye or mount node.
            shape.meshes.clear();
            shape.skins.clear();
            shape.textures.clear();
            shape.materialFlags.clear();
            shape.iflMaterials.clear();
            shape.objectDefaults.clear();
            shape.objectStartMesh.clear();
            shape.objectNumMeshes.clear();
            shape.meshTVerts.clear();
            for (auto& animation : shape.animations) {
                animation.objectKeyframes.clear();
                animation.iflMatters.clear();
            }
        }
        it = cache.emplace(key, std::move(shape)).first;
    }
    return it->second.nodes.empty() ? nullptr : &it->second;
}

bool animatedShapeNodeTransform(const ShapeBase& object, const char* nodeName, Matrix& out) {
    const DTSLoadResult* shape = shapeData(objectShapeFile(object));
    if (!shape) return false;
    int nodeIndex = -1;
    for (size_t i = 0; i < shape->nodes.size(); ++i) {
        if (strcasecmp(shape->nodes[i].name.c_str(), nodeName) == 0) {
            nodeIndex = (int)i;
            break;
        }
    }
    if (nodeIndex < 0 || nodeIndex >= (int)shape->defaultTransforms.size()) return false;
    std::vector<std::pair<int, float>> activeThreads;
    for (const auto& thread : object.threads)
        if (thread.state != ShapeBase::ScriptThread::Stop && thread.sequence >= 0 &&
            thread.sequence < (int)shape->animations.size())
            activeThreads.emplace_back(thread.sequence, thread.pos);
    const std::vector<MatrixF> pose = dtsThreadsPose(*shape, activeThreads);
    if (nodeIndex >= (int)pose.size()) return false;
    out = ShapeNodeTransform::toTorque(pose[nodeIndex]);
    return true;
}

const std::vector<SequenceInfo>& shapeSequences(const std::string& shapeFile) {
    static std::unordered_map<std::string, std::vector<SequenceInfo>> cache;
    static const std::vector<SequenceInfo> none;
    if (shapeFile.empty() || !Engine::instance().filesys) return none;
    std::string key = shapeFile;
    for (char& ch : key) ch = (char)std::tolower((unsigned char)ch);
    auto it = cache.find(key);
    if (it == cache.end()) {
        std::vector<SequenceInfo> list;
        const auto bytes = Engine::instance().fs().read(("shapes/" + shapeFile).c_str());
        if (!bytes.empty()) {
            const DTSLoadResult shape = loadDTS(bytes.data(), bytes.size(), shapeFile.c_str());
            for (const auto& a : shape.animations) list.push_back({a.name, a.duration, a.looping});
        }
        it = cache.emplace(key, std::move(list)).first;
    }
    return it->second;
}
} // namespace

// The shape's first collision detail (collisionDetails[0], "Collision-1"),
// its vertices in object space.
const ShapeCollisionHullData* shapeCollisionData(const std::string& shapeFile) {
    static std::unordered_map<std::string, ShapeCollisionHullData> cache;
    if (shapeFile.empty() || !Engine::instance().filesys) return nullptr;
    std::string key = shapeFile;
    for (char& ch : key) ch = (char)std::tolower((unsigned char)ch);
    auto it = cache.find(key);
    if (it == cache.end()) {
        ShapeCollisionHullData hull;
        const auto bytes = Engine::instance().fs().read(("shapes/" + shapeFile).c_str());
        if (!bytes.empty()) {
            const DTSLoadResult shape = loadDTS(bytes.data(), bytes.size(), shapeFile.c_str());
            bool firstCollisionDetail=true;
            for (const auto& d : shape.collisionDetails) {
                ShapeCollisionHull detailHull;
                const MatrixF* detailTransform=nullptr;
                detailHull.nodeIndex=-1;
                for (int32_t mi:d.meshIndices) {
                    if (mi<0||mi>=(int)shape.meshes.size()) continue;
                    const int32_t nodeIndex=shape.meshes[mi].nodeIndex;
                    detailHull.nodeIndex=nodeIndex;
                    if (nodeIndex>=0&&nodeIndex<(int)shape.defaultTransforms.size())
                        detailTransform=&shape.defaultTransforms[nodeIndex];
                    break;
                }
                for (int32_t mi : d.meshIndices) {
                    if (mi < 0 || mi >= (int)shape.meshes.size()) continue;
                    const MeshData& mesh = shape.meshes[mi];
                    const uint32_t base = (uint32_t)detailHull.vertices.size();
                    for (const auto& v : mesh.vertices) {
                        // ShapeBaseConvex applies the first mesh's node
                        // transform to the complete collision detail.
                        const Point3F p = detailTransform ? detailTransform->transform(v.pos) : v.pos;
                        // The loader's frame has height in y and forward in z.
                        detailHull.vertices.push_back({p.x, p.z, p.y});
                        detailHull.rawVertices.push_back({v.pos.x,v.pos.z,v.pos.y});
                    }
                    for (size_t triangle = 0; triangle + 2 < mesh.indices.size(); triangle += 3) {
                        std::array<uint32_t,3> face{};
                        bool valid = true;
                        for (size_t corner = 0; corner < 3; ++corner) {
                            const uint32_t index = mesh.indices[triangle + corner];
                            if (index >= mesh.vertices.size()) { valid = false; break; }
                            face[corner] = base + index;
                        }
                        if (!valid) continue;
                        detailHull.faces.push_back(face);
                    }
                }
                ShapeCollisionMath::compactVertices(detailHull.vertices,&detailHull.rawVertices,detailHull.faces);
                detailHull.edges=ShapeCollisionMath::featureEdges(detailHull.vertices,detailHull.faces);
                if (firstCollisionDetail) {
                    hull.vertices=std::move(detailHull.vertices);
                    hull.edges=std::move(detailHull.edges);
                    hull.faces=std::move(detailHull.faces);
                    firstCollisionDetail=false;
                } else {
                    hull.additional.push_back(std::move(detailHull));
                }
            }
        }
        it = cache.emplace(key, std::move(hull)).first;
    }
    const auto& hull=it->second;
    const bool hasAdditional=std::any_of(hull.additional.begin(),hull.additional.end(),
        [](const ShapeCollisionHull& detail) { return !detail.vertices.empty(); });
    return !hull.vertices.empty()||hasAdditional ? &hull : nullptr;
}

bool shapeCollisionNodePose(const ShapeBase& shape, int32_t nodeIndex, MatrixF& pose) {
    if (nodeIndex<0||!Engine::instance().filesys) return false;
    struct CachedPose {
        std::string shapeFile;
        std::array<int,ShapeBase::MaxScriptThreads> sequences{};
        std::array<float,ShapeBase::MaxScriptThreads> positions{};
        std::vector<MatrixF> nodes;
        bool valid=false;
    };
    static std::unordered_map<const ShapeBase*,CachedPose> poseCache;
    static std::unordered_map<std::string,DTSShape> cache;
    const std::string shapeFile=objectShapeFile(shape);
    if (shapeFile.empty()) return false;
    std::string key=shapeFile;
    for (char& ch:key) ch=(char)std::tolower((unsigned char)ch);
    auto found=cache.find(key);
    if (found==cache.end()) {
        DTSShape animation;
        const auto bytes=Engine::instance().fs().read(("shapes/"+shapeFile).c_str());
        if (bytes.empty()) return false;
        const DTSLoadResult loaded=loadDTS(bytes.data(),bytes.size(),shapeFile.c_str());
        animation.nodes=loaded.nodes;
        animation.defaultLocalTransforms=loaded.defaultLocalTransforms;
        animation.animations=loaded.animations;
        found=cache.emplace(key,std::move(animation)).first;
    }
    if (found->second.defaultLocalTransforms.size()<found->second.nodes.size()) return false;
    CachedPose& cached=poseCache[&shape];
    std::array<int,ShapeBase::MaxScriptThreads> sequences{};
    std::array<float,ShapeBase::MaxScriptThreads> positions{};
    std::vector<std::pair<int,float>> threads;
    for (size_t i=0;i<ShapeBase::MaxScriptThreads;++i) {
        const auto& thread=shape.threads[i];
        sequences[i]=thread.sequence;
        positions[i]=thread.pos;
        if (thread.sequence>=0) threads.emplace_back(thread.sequence,thread.pos);
    }
    if (!cached.valid||cached.shapeFile!=key||cached.sequences!=sequences||cached.positions!=positions) {
        cached.shapeFile=key;
        cached.sequences=sequences;
        cached.positions=positions;
        cached.nodes=dtsThreadsPose(found->second,threads);
        cached.valid=true;
    }
    if (nodeIndex>=(int32_t)cached.nodes.size()) return false;
    pose=cached.nodes[nodeIndex];
    if (poseCache.size()>256) {
        auto discard=poseCache.begin();
        if (discard->first==&shape&&++discard==poseCache.end()) discard=poseCache.begin();
        if (discard->first!=&shape) poseCache.erase(discard);
    }
    return true;
}

const std::vector<Point3F>* shapeCollisionHull(const std::string& shapeFile) {
    const ShapeCollisionHullData* hull = shapeCollisionData(shapeFile);
    return hull ? &hull->vertices : nullptr;
}

bool ShapeBase::collisionBox(float lo[3], float hi[3]) const {
    const auto* hull=shapeCollisionData(objectShapeFile(*this));
    if (!hull) return false;
    for (int i = 0; i < 3; ++i) { lo[i] = 1e30f; hi[i] = -1e30f; }
    auto include=[&](const ShapeCollisionHull& detail) {
        for (const auto& p:detail.vertices) {
            const float o[3]={p.x*scale[0],p.y*scale[1],p.z*scale[2]};
            float w[3];
            TorqueMath::mulP(transform,o,w);
            for (int i=0;i<3;++i) { lo[i]=std::min(lo[i],w[i]);hi[i]=std::max(hi[i],w[i]); }
        }
    };
    include(*hull);
    for (const auto& detail:hull->additional) include(detail);
    return true;
}

bool shapeHasCollision(const std::string& shapeFile) {
    static std::unordered_map<std::string, bool> cache;
    if (shapeFile.empty() || !Engine::instance().filesys) return false;
    std::string key = shapeFile;
    for (char& ch : key) ch = (char)std::tolower((unsigned char)ch);
    auto it = cache.find(key);
    if (it == cache.end()) {
        bool any = false;
        const auto bytes = Engine::instance().fs().read(("shapes/" + shapeFile).c_str());
        if (!bytes.empty()) {
            const DTSLoadResult shape = loadDTS(bytes.data(), bytes.size(), shapeFile.c_str());
            any=!shape.collisionDetails.empty();
            for (const auto& d : shape.utilityDetails)
                if (strncasecmp(d.name.c_str(), "LOS-", 4) == 0)
                    any = true;
        }
        it = cache.emplace(key, any).first;
    }
    return it->second;
}

int ShapeBase::findSequence(const std::string& name) const {
    const auto& list = shapeSequences(objectShapeFile(*this));
    for (size_t i = 0; i < list.size(); ++i)
        if (strcasecmp(list[i].name.c_str(), name.c_str()) == 0) return (int)i;
    return -1;
}

// ShapeBase::updateThread: the time scale (and position) for the state.
static void updateThread(ShapeBase::ScriptThread& st) {
    switch (st.state) {
    case ShapeBase::ScriptThread::Stop:
        st.pos = 0;
        [[fallthrough]];
    case ShapeBase::ScriptThread::Pause:
        st.timeScale = 0;
        break;
    case ShapeBase::ScriptThread::Play:
        if (st.atEnd) {
            st.pos = st.forward ? 1 : 0;
            st.timeScale = 0;
        } else {
            st.timeScale = st.forward ? 1 : -1;
        }
        break;
    }
}

bool ShapeBase::setThreadSequence(uint32_t slot, int sequence, bool reset) {
    ScriptThread& st = threads[slot];
    if (st.sequence == sequence && st.state == ScriptThread::Play) return true;
    // Retail's playThread callback rejects sequence indices above 30 before
    // installing the script thread (even though the packed field is 5 bits).
    if (sequence < 0 || sequence > 30) return false;
    setMaskBits(ThreadMaskN << slot);
    st.sequence = sequence;
    if (reset) {
        st.state = ScriptThread::Play;
        st.atEnd = false;
        st.forward = true;
    }
    st.pos = 0;
    updateThread(st);
    return true;
}

bool ShapeBase::stopThread(uint32_t slot) {
    ScriptThread& st = threads[slot];
    if (st.sequence == -1 || st.state == ScriptThread::Stop) return false;
    setMaskBits(ThreadMaskN << slot);
    st.state = ScriptThread::Stop;
    updateThread(st);
    return true;
}

bool ShapeBase::pauseThread(uint32_t slot) {
    ScriptThread& st = threads[slot];
    if (st.sequence == -1 || st.state == ScriptThread::Pause) return false;
    setMaskBits(ThreadMaskN << slot);
    st.state = ScriptThread::Pause;
    updateThread(st);
    return true;
}

bool ShapeBase::playThread(uint32_t slot) {
    ScriptThread& st = threads[slot];
    if (st.sequence == -1 || st.state == ScriptThread::Play) return false;
    setMaskBits(ThreadMaskN << slot);
    st.state = ScriptThread::Play;
    updateThread(st);
    return true;
}

bool ShapeBase::setThreadDir(uint32_t slot, bool forward) {
    ScriptThread& st = threads[slot];
    if (st.sequence == -1) return false;
    if (st.forward != forward) {
        setMaskBits(ThreadMaskN << slot);
        st.forward = forward;
        st.atEnd = false;
        updateThread(st);
    }
    return true;
}

// ShapeBase::advanceThreads: TSThread::advanceTime over the sequence's
// duration; a non-cyclic sequence at its end calls onEndSequence.
void ShapeBase::advanceThreads(float dt) {
    const auto& sequences = shapeSequences(objectShapeFile(*this));
    for (uint32_t i = 0; i < MaxScriptThreads; ++i) {
        ScriptThread& st = threads[i];
        if (st.sequence < 0 || st.sequence >= (int)sequences.size()) continue;
        const SequenceInfo& seq = sequences[st.sequence];
        if (!seq.cyclic && !st.atEnd && (st.forward ? st.pos >= 1.0f : st.pos <= 0.0f)) {
            st.atEnd = true;
            updateThread(st);
            callDataBlock("onEndSequence", {std::to_string(i)});
        }
        if (seq.duration > 0) {
            st.pos += dt * st.timeScale / seq.duration;
            if (seq.cyclic) st.pos -= std::floor(st.pos);
            else st.pos = std::clamp(st.pos, 0.0f, 1.0f);
        }
    }
}
bool shapeFileBounds(const std::string& shapeFile, float lo[3], float hi[3]) { return shapeBounds(shapeFile, lo, hi); }

int ShapeBaseImageData::lookupState(const std::string& name) const {
    if (name.empty()) return -1;
    for (int i = 0; i < MaxStates; ++i)
        if (!state[i].name.empty() && strcasecmp(name.c_str(), state[i].name.c_str()) == 0) return i;
    Console::instance().printf(LogLevel::Error, "ShapeBaseImageData:: Could not resolve state \"%s\" for image \"%s\"",
                               name.c_str(), std::to_string(id).c_str());
    return 0;
}

std::shared_ptr<const ShapeBaseImageData> ShapeBaseImageData::find(const std::string& name) {
    ScriptObject* object = imageDataBlockObject(name);
    if (!object) return nullptr;
    auto data = std::make_shared<ShapeBaseImageData>();
    data->id = ScriptEngine::instance().objectId(object);
    data->className = object->className;
    // The datablock packer's field conventions (console type parsing and
    // the engine constructor's defaults).
    TorqueBitWriter unused;
    const DataBlockPack::Context c(object, unused, nullptr);
    data->mountPoint = c.s32("mountPoint", 0);
    data->offsetTransform = DataBlockPack::imageOffsetTransform(c);
    data->eyeOffsetTransform = DataBlockPack::imageEyeOffsetTransform(c);
    data->useEyeOffset = data->eyeOffsetTransform != kIdentity;
    data->correctMuzzleVector = c.boolean("correctMuzzleVector", true);
    data->shapeFile = c.str("shapeFile");
    data->mass = c.f32("mass", 0.0f);
    data->usesEnergy = c.boolean("usesEnergy", false);
    data->minEnergy = c.f32("minEnergy", 2.0f);
    data->accuFire = c.boolean("accuFire", false);
    data->isSeeker = c.boolean("isSeeker", false);
    data->seekRadius = c.f32("seekRadius", 0.0f);
    data->maxSeekAngle = c.f32("maxSeekAngle", 0.0f);
    data->seekTime = c.f32("seekTime", 0.0f);
    data->minSeekHeat = c.f32("minSeekHeat", 0.4f);
    data->targetingDist = c.f32("targetingDist", 0.0f);
    data->useTargetAudio = c.boolean("useTargetAudio", true);
    data->projectile = c.str("projectile");
    for (int i = 0; i < MaxStates; ++i) data->state[i].name = c.str(indexed("stateName", i).c_str());
    for (int i = 0; i < MaxStates; ++i) {
        StateData& s = data->state[i];
        auto field = [i](const char* base) { return indexed(base, i); };
        auto lookup = [&](const char* base) { return data->lookupState(c.str(field(base).c_str())); };
        s.transition.loaded[0] = lookup("stateTransitionOnNotLoaded");
        s.transition.loaded[1] = lookup("stateTransitionOnLoaded");
        s.transition.ammo[0] = lookup("stateTransitionOnNoAmmo");
        s.transition.ammo[1] = lookup("stateTransitionOnAmmo");
        s.transition.target[0] = lookup("stateTransitionOnNoTarget");
        s.transition.target[1] = lookup("stateTransitionOnTarget");
        s.transition.wet[0] = lookup("stateTransitionOnNotWet");
        s.transition.wet[1] = lookup("stateTransitionOnWet");
        s.transition.trigger[0] = lookup("stateTransitionOnTriggerUp");
        s.transition.trigger[1] = lookup("stateTransitionOnTriggerDown");
        s.transition.timeout = lookup("stateTransitionOnTimeout");
        s.waitForTimeout = c.boolean(field("stateWaitForTimeout").c_str(), true);
        s.timeoutValue = c.f32(field("stateTimeoutValue").c_str(), 0.0f);
        s.fire = c.boolean(field("stateFire").c_str(), false);
        s.ejectShell = c.boolean(field("stateEjectShell").c_str(), false);
        s.energyDrain = c.f32(field("stateEnergyDrain").c_str(), 0.0f);
        s.allowImageChange = c.boolean(field("stateAllowImageChange").c_str(), true);
        s.scaleAnimation = true; // stateScaleAnimation is not a retail persist field
        s.direction = c.boolean(field("stateDirection").c_str(), true);
        s.loaded = (StateData::LoadedState)c.enumValue(field("stateLoadedFlag").c_str(), {"Ignore", "Loaded", "Empty"}, 0);
        s.spin = (StateData::SpinState)c.enumValue(field("stateSpinThread").c_str(),
                                                   {"Ignore", "Stop", "SpinUp", "SpinDown", "FullSpeed"}, 0);
        s.recoil = (StateData::RecoilState)c.enumValue(field("stateRecoil").c_str(),
                                                       {"NoRecoil", "LightRecoil", "MediumRecoil", "HeavyRecoil"}, 0);
        s.script = c.str(field("stateScript").c_str());
        s.ignoreLoadedForReady = c.boolean(field("stateIgnoreLoadedForReady").c_str(), false);
        // The first state marked as "fire" is the state entered on the
        // client when it receives a fire event.
        if (s.fire && data->fireState == -1) data->fireState = i;
    }
    return data;
}

// ---------------------------------------------------------------------------
// ShapeBase mounted images (shapeImage.cc), server side: isGhost() is false
// throughout, so the client-only branches (shape instances, animation, spin
// and flash threads, sounds, emitters, shell casings) are not here.

bool ShapeBase::mountImage(std::shared_ptr<const ShapeBaseImageData> imageData, uint32_t slot, bool loaded,
                           uint32_t skinTag) {
    MountedImage& image = images[slot];
    if (image.dataBlock && imageData && image.dataBlock->id == imageData->id && image.desiredTag == skinTag) {
        // Image already loaded
        image.hasNext = false;
        image.nextImage = nullptr;
        return true;
    }
    setImage(slot, std::move(imageData), skinTag, loaded);
    return true;
}

bool ShapeBase::unmountImage(uint32_t slot) {
    if (!images[slot].dataBlock) return false;
    setImage(slot, nullptr, 0, false);
    return true;
}

const ShapeBaseImageData* ShapeBase::getPendingImage(uint32_t slot) const {
    return images[slot].hasNext ? images[slot].nextImage.get() : nullptr;
}

bool ShapeBase::isImageFiring(uint32_t slot) const {
    const MountedImage& image = images[slot];
    return image.dataBlock && image.stateData().fire;
}

bool ShapeBase::isImageReady(uint32_t slot, int ns, uint32_t depth) const {
    // Will pressing the trigger lead to a fire state?
    const MountedImage& image = images[slot];
    if (depth++ > 5 || !image.dataBlock) return false;
    const ShapeBaseImageData::StateData& stateData = ns == -1 ? image.stateData() : image.dataBlock->state[ns];
    if (stateData.fire) return true;
    const auto& t = stateData.transition;
    if ((ns = t.loaded[stateData.ignoreLoadedForReady ? 1 : image.loaded]) != -1 && isImageReady(slot, ns, depth))
        return true;
    if ((ns = t.ammo[image.ammo]) != -1 && isImageReady(slot, ns, depth)) return true;
    if ((ns = t.target[image.target]) != -1 && isImageReady(slot, ns, depth)) return true;
    if ((ns = t.wet[image.wet]) != -1 && isImageReady(slot, ns, depth)) return true;
    if ((ns = t.trigger[1]) != -1 && isImageReady(slot, ns, depth)) return true;
    if ((ns = t.timeout) != -1 && isImageReady(slot, ns, depth)) return true;
    return false;
}

bool ShapeBase::isImageMounted(int imageId) const {
    return getMountSlot(imageId) != -1;
}

int ShapeBase::getMountSlot(int imageId) const {
    for (int i = 0; i < MaxMountedImages; ++i)
        if (images[i].dataBlock && images[i].dataBlock->id == imageId) return i;
    return -1;
}

uint32_t ShapeBase::getImageSkinTag(uint32_t slot) const {
    return images[slot].dataBlock ? images[slot].skinTag : 0;
}

const char* ShapeBase::getImageState(uint32_t slot) const {
    return images[slot].dataBlock ? images[slot].stateData().name.c_str() : nullptr;
}

void ShapeBase::setImageAmmoState(uint32_t slot, bool ammo) {
    MountedImage& image = images[slot];
    if (image.dataBlock && !image.dataBlock->usesEnergy && image.ammo != ammo) {
        setMaskBits(ImageMaskN << slot);
        image.ammo = ammo;
    }
}

bool ShapeBase::getImageAmmoState(uint32_t slot) const {
    return images[slot].dataBlock ? images[slot].ammo : false;
}

void ShapeBase::setImageTargetState(uint32_t slot, bool target) {
    MountedImage& image = images[slot];
    if (image.dataBlock && image.target != target) {
        setMaskBits(ImageMaskN << slot);
        image.target = target;
    }
}

bool ShapeBase::getImageTargetState(uint32_t slot) const {
    return images[slot].dataBlock ? images[slot].target : false;
}

void ShapeBase::setImageWetState(uint32_t slot, bool wet) {
    MountedImage& image = images[slot];
    if (image.dataBlock && image.wet != wet) {
        setMaskBits(ImageMaskN << slot);
        image.wet = wet;
    }
}

bool ShapeBase::getImageWetState(uint32_t slot) const {
    return images[slot].dataBlock ? images[slot].wet : false;
}

void ShapeBase::setImageLoadedState(uint32_t slot, bool loaded) {
    MountedImage& image = images[slot];
    if (image.dataBlock && image.loaded != loaded) {
        setMaskBits(ImageMaskN << slot);
        image.loaded = loaded;
    }
}

bool ShapeBase::getImageLoadedState(uint32_t slot) const {
    return images[slot].dataBlock ? images[slot].loaded : false;
}

// Con::executef(image.dataBlock, 3, function, scriptThis(), slot):
// %imageData.function(%obj, %slot).
void ShapeBase::scriptCallback(uint32_t slot, const std::string& function) {
    const MountedImage& image = images[slot];
    auto* ts = ScriptEngine::instance().ts();
    if (!image.dataBlock || !ts || function.empty()) return;
    ts->callObjectMethod(std::to_string(image.dataBlock->id), function,
                         {VMValue(handle()), VMValue(std::to_string(slot))});
}

void ShapeBase::setImage(uint32_t slot, std::shared_ptr<const ShapeBaseImageData> imageData, uint32_t skinTag,
                         bool loaded, bool ammo, bool triggerDown, bool target) {
    MountedImage& image = images[slot];
    const int currentId = image.dataBlock ? image.dataBlock->id : 0;
    const int newId = imageData ? imageData->id : 0;
    if (currentId == newId) {
        image.hasNext = false;
        image.nextImage = nullptr;
        if (image.skinTag != skinTag) {
            setMaskBits(ImageMaskN << slot);
            image.skinTag = skinTag;
        }
        return;
    }

    // Delay image changes until these states are through
    if (imageData && image.dataBlock && !image.stateData().allowImageChange) {
        image.hasNext = true;
        image.nextImage = std::move(imageData);
        image.nextTeam = skinTag;
        image.nextLoaded = loaded;
        return;
    }
    setMaskBits(ImageMaskN << slot);

    // Notify script unmount
    if (image.dataBlock) scriptCallback(slot, "onUnmount");

    // No new type, just unselecting the current item
    if (!imageData) {
        resetImageSlot(slot);
        return;
    }

    // Init new shape
    resetImageSlot(slot);
    image.dataBlock = std::move(imageData);
    image.state = 0;
    image.skinTag = skinTag;
    image.loaded = loaded;
    image.ammo = ammo;
    image.triggerDown = triggerDown;
    image.target = target;
    setImageState(slot, 0, true);
    updateMass();

    // Notify script mount
    scriptCallback(slot, "onMount");
}

void ShapeBase::resetImageSlot(uint32_t slot) {
    // Clear out current image. fireCount and wet are left alone, as in the
    // engine.
    MountedImage& image = images[slot];
    image.dataBlock = nullptr;
    image.hasNext = false;
    image.nextImage = nullptr;
    image.skinTag = 0;
    image.nextTeam = 0;
    image.state = 0;
    image.delayTime = 0;
    image.ammo = false;
    image.triggerDown = false;
    image.loaded = false;
    updateMass();
}

bool ShapeBase::getImageTriggerState(uint32_t slot) const {
    return images[slot].dataBlock ? images[slot].triggerDown : false;
}

void ShapeBase::setImageTriggerState(uint32_t slot, bool trigger) {
    MountedImage& image = images[slot];
    if (!image.dataBlock) return;
    if (trigger) {
        if (!image.triggerDown) {
            image.triggerDown = true;
            setMaskBits(ImageMaskN << slot);
            updateImageState(slot, 0);
        }
    } else if (image.triggerDown) {
        image.triggerDown = false;
        setMaskBits(ImageMaskN << slot);
        updateImageState(slot, 0);
    }
}

uint32_t ShapeBase::getImageFireState(uint32_t slot) const {
    // If there is no fire state, then try state 0
    const MountedImage& image = images[slot];
    if (image.dataBlock && image.dataBlock->fireState != -1) return (uint32_t)image.dataBlock->fireState;
    return 0;
}

void ShapeBase::setImageState(uint32_t slot, uint32_t newState, bool force) {
    MountedImage& image = images[slot];
    if (!image.dataBlock || newState >= (uint32_t)ShapeBaseImageData::MaxStates) return;
    // Scripts called below may remount or unmount the slot; the state data
    // stays with this datablock.
    const std::shared_ptr<const ShapeBaseImageData> imageData = image.dataBlock;

    // If going back into the same state, just reset the timer and invoke
    // the script callback
    if (!force && image.state == (int)newState) {
        image.delayTime = image.stateData().timeoutValue;
        if (!image.stateData().script.empty()) scriptCallback(slot, image.stateData().script);
        return;
    }

    image.state = (int)newState;
    const ShapeBaseImageData::StateData& stateData = imageData->state[newState];

    // Mount pending images
    if (image.hasNext && stateData.allowImageChange) {
        setImage(slot, image.nextImage, image.nextTeam, image.nextLoaded);
        return;
    }

    // Check for immediate transitions
    int ns;
    if ((ns = stateData.transition.loaded[image.loaded]) != -1) { setImageState(slot, ns); return; }
    if ((ns = stateData.transition.ammo[image.ammo]) != -1) { setImageState(slot, ns); return; }
    if ((ns = stateData.transition.target[image.target]) != -1) { setImageState(slot, ns); return; }
    if ((ns = stateData.transition.wet[image.wet]) != -1) { setImageState(slot, ns); return; }
    if ((ns = stateData.transition.trigger[image.triggerDown]) != -1) { setImageState(slot, ns); return; }

    // Initialize the new state...
    image.delayTime = stateData.timeoutValue;
    if (stateData.loaded != ShapeBaseImageData::StateData::IgnoreLoaded)
        image.loaded = stateData.loaded == ShapeBaseImageData::StateData::Loaded;
    if ((int)newState == imageData->fireState) {
        setMaskBits(ImageMaskN << slot);
        image.fireCount = (image.fireCount + 1) & 0x7;
    }
    // Recoil (onImageRecoil) only drives the Player's recoil animation
    // thread; sounds, sequences and emitters play on the client. The spin
    // thread's timeout scaling applies only where a spin thread exists,
    // which is on the client.

    // Script callback on server
    if (!stateData.script.empty()) scriptCallback(slot, stateData.script);

    // If there is a zero timeout, and a timeout transition, then go ahead
    // and transition immediately.
    if (!image.delayTime && (ns = stateData.transition.timeout) != -1) setImageState(slot, ns);
}

void ShapeBase::updateImageState(uint32_t slot, float dt) {
    MountedImage& image = images[slot];
    if (!image.dataBlock) return;
    const std::shared_ptr<const ShapeBaseImageData> imageData = image.dataBlock;
    const ShapeBaseImageData::StateData& stateData = image.stateData();
    image.delayTime -= dt;

    // Energy management
    if (imageData->usesEnergy) {
        const float newEnergy = std::max(0.0f, getEnergyLevel() - stateData.energyDrain * dt);
        setEnergyLevel(newEnergy);
        const bool ammo = newEnergy > imageData->minEnergy;
        if (ammo != image.ammo) {
            setMaskBits(ImageMaskN << slot);
            image.ammo = ammo;
        }
    }

    // Check for transitions. On some states we must wait for the full
    // timeout value before moving on.
    int ns;
    if (image.delayTime <= 0 || !stateData.waitForTimeout) {
        if ((ns = stateData.transition.loaded[image.loaded]) != -1) { setImageState(slot, ns); return; }
        if ((ns = stateData.transition.ammo[image.ammo]) != -1) { setImageState(slot, ns); return; }
        if ((ns = stateData.transition.target[image.target]) != -1) { setImageState(slot, ns); return; }
        if ((ns = stateData.transition.wet[image.wet]) != -1) { setImageState(slot, ns); return; }
        if ((ns = stateData.transition.trigger[image.triggerDown]) != -1) { setImageState(slot, ns); return; }
        if (image.delayTime <= 0 && (ns = stateData.transition.timeout) != -1) { setImageState(slot, ns); return; }
    }
    // The spin thread's time scale: client only.
}

// ---------------------------------------------------------------------------
// Image transforms. The server has DTS bind-pose node transforms but no
// animated ShapeInstance node transforms:
//   mount:  mObjToWorld * mShapeInstance->mNodeTransforms[mountPointNode[n]]
//   image:  mount * (offsetTransform * inverse(image shape "mountPoint" node))
//   muzzle: image * image shapeInstance->mNodeTransforms[muzzleNode]
//   eye:    mObjToWorld * mNodeTransforms[eyeNode]

// ShapeBase::getAIRepairPoint: the shape's AIRepairNode, (0,0,0) without one.
Point3F ShapeBase::getAIRepairPoint() const {
    Matrix node;
    if (!animatedShapeNodeTransform(*this, "AIRepairNode", node)) return {0, 0, 0};
    const Matrix world = TorqueMath::mul(transform, node);
    return {world[3], world[7], world[11]};
}

std::array<float, 16> ShapeBase::getMountTransform(uint32_t mountPoint) const {
    // The mount-point virtual returns the animated node transform in world
    // space; the object transform is the fallback for an absent node.
    Matrix node;
    const std::string name = "mount" + std::to_string(mountPoint);
    if (animatedShapeNodeTransform(*this, name.c_str(), node)) return TorqueMath::mul(transform, node);
    Matrix m = transform;
    const float h = eyeHeight(*this);
    m[3] += m[2] * h;
    m[7] += m[6] * h;
    m[11] += m[10] * h;
    return m;
}

std::array<float, 16> ShapeBase::getImageTransform(uint32_t slot) const {
    const MountedImage& image = images[slot];
    if (!image.dataBlock) return transform;
    if (image.dataBlock->useEyeOffset)
        return TorqueMath::mul(getEyeTransform(), image.dataBlock->eyeOffsetTransform);
    Matrix mount = TorqueMath::mul(getMountTransform((uint32_t)image.dataBlock->mountPoint), image.dataBlock->offsetTransform);
    // mountTransform = offsetTransform * inverse(image "mountPoint" node).
    Matrix node;
    if (shapeNodeTransform(image.dataBlock->shapeFile, "mountpoint", node)) {
        mount = TorqueMath::mul(mount, ShapeNodeTransform::inverseRigid(node));
    }
    return mount;
}

// ShapeBase::getMuzzleTransform, including Player's image-origin to
// retractionPoint collision pullback and head-pitch orientation.
std::array<float, 16> ShapeBase::getMuzzleTransform(uint32_t slot) const {
    if (!images[slot].dataBlock) return transform;
    const auto& image = images[slot];
    const Matrix imageMat = getImageTransform(slot);
    Matrix muzzleMat = imageMat;
    Matrix muzzleNode;
    if (shapeNodeTransform(image.dataBlock->shapeFile, "muzzlepoint", muzzleNode))
        muzzleMat = TorqueMath::mul(imageMat, muzzleNode);
    if (auto* player = dynamic_cast<const PlayerObject*>(this)) {
        if (damageState == Enabled) {
            Matrix retractMat = imageMat, retractNode;
            if (shapeNodeTransform(image.dataBlock->shapeFile, "retractionpoint", retractNode))
                retractMat = TorqueMath::mul(imageMat, retractNode);
            else
                retractMat = muzzleMat;
            const Point3F start{imageMat[3], imageMat[7], imageMat[11]};
            const Point3F end{retractMat[3], retractMat[7], retractMat[11]};
            SimContainer::RayInfo hit;
            if (SimContainer::castRay(start, end, 0xFFFFFFFFu, hit, {script})) {
                retractMat[3] = hit.point.x;
                retractMat[7] = hit.point.y;
                retractMat[11] = hit.point.z;
                muzzleMat = retractMat;
            }
        }
        Matrix mat = TorqueMath::mul(transform, rotX(player->state.headPitch));
        mat[3] = muzzleMat[3];
        mat[7] = muzzleMat[7];
        mat[11] = muzzleMat[11];
        return mat;
    }
    return muzzleMat;
}

// ShapeBase::getEyeTransform / Player::getEyeTransform: bind-pose eye node,
// with a Player's head yaw then pitch; eyeHeight is the missing-node fallback.
std::array<float, 16> ShapeBase::getEyeTransform() const {
    Matrix eyeNode;
    const bool haveEyeNode = animatedShapeNodeTransform(*this, "eye", eyeNode);
    if (auto* player = dynamic_cast<const PlayerObject*>(this)) {
        const Matrix head = TorqueMath::mul(rotZ(player->state.headYaw), rotX(player->state.headPitch));
        Matrix pmat;
        if (haveEyeNode) {
            pmat = TorqueMath::mul(head, eyeNode);
        } else {
            const float eye[3] = {0, 0, eyeHeight(*this)};
            // The fallback eye point is an offset from the body's origin;
            // head pitch/yaw rotate the view, not the height of that point.
            pmat = TorqueMath::mul(translation(eye), head);
        }
        return TorqueMath::mul(transform, pmat);
    }
    return haveEyeNode ? TorqueMath::mul(transform, eyeNode) : transform;
}

// ShapeBase::getCorrectedAim: aim the muzzle at what is 500 m straight ahead
// of the eye, stopping at the first server-container object or world hit.
bool ShapeBase::getCorrectedAim(const std::array<float, 16>& muzzleMat, float result[3]) const {
    const float pullInD = 6.0f, maxAdjD = 500.0f;
    const Matrix eyeMat = getEyeTransform();
    const float eyePos[3] = {eyeMat[3], eyeMat[7], eyeMat[11]};
    const float ahead[3] = {0, maxAdjD, 0};
    float aheadVec[3];
    TorqueMath::mulV(eyeMat, ahead, aheadVec);
    const float aheadPoint[3] = {eyePos[0] + aheadVec[0], eyePos[1] + aheadVec[1], eyePos[2] + aheadVec[2]};
    const float muzzlePos[3] = {muzzleMat[3], muzzleMat[7], muzzleMat[11]};
    float collidePoint[3] = {aheadPoint[0], aheadPoint[1], aheadPoint[2]};
    SimContainer::RayInfo hit;
    if (SimContainer::castRay({eyePos[0], eyePos[1], eyePos[2]},
                              {aheadPoint[0], aheadPoint[1], aheadPoint[2]},
                              0xFFFFFFFFu, hit, {script})) {
        collidePoint[0] = hit.point.x;
        collidePoint[1] = hit.point.y;
        collidePoint[2] = hit.point.z;
    }
    float collideVector[3] = {collidePoint[0] - eyePos[0], collidePoint[1] - eyePos[1], collidePoint[2] - eyePos[2]};
    // For close collision we want to NOT aim at ground since we're bending
    // the ray here as it is. But we don't want to pop, so adjust continuously.
    float lenSq = collideVector[0] * collideVector[0] + collideVector[1] * collideVector[1] +
                  collideVector[2] * collideVector[2];
    if (lenSq < pullInD * pullInD && lenSq > 0.04f) {
        const float scale = pullInD / std::sqrt(lenSq);
        for (int i = 0; i < 3; ++i) {
            collideVector[i] *= scale;
            collidePoint[i] = eyePos[i] + collideVector[i];
        }
    }
    float muzzleToCollide[3] = {collidePoint[0] - muzzlePos[0], collidePoint[1] - muzzlePos[1],
                                collidePoint[2] - muzzlePos[2]};
    lenSq = muzzleToCollide[0] * muzzleToCollide[0] + muzzleToCollide[1] * muzzleToCollide[1] +
            muzzleToCollide[2] * muzzleToCollide[2];
    if (lenSq > 0.04f) {
        const float inv = 1.0f / std::sqrt(lenSq);
        for (int i = 0; i < 3; ++i) result[i] = muzzleToCollide[i] * inv;
        return true;
    }
    return false;
}

void ShapeBase::getMuzzleVector(uint32_t slot, float vec[3]) const {
    const Matrix mat = getMuzzleTransform(slot);
    // A first-person human client aims at what its eye sees.
    if (images[slot].dataBlock && images[slot].dataBlock->correctMuzzleVector && !controllingClient.empty())
        if (auto* connection = EngineObjects::get<GameConnection>(controllingClient))
            if (!(connection->script && EngineClasses::isA(connection->script->className, "AIConnection")) &&
                connection->firstPerson && getCorrectedAim(mat, vec))
                return;
    const float forward[3] = {0, 1, 0};
    TorqueMath::mulV(mat, forward, vec);
}

void ShapeBase::getMuzzlePoint(uint32_t slot, float pos[3]) const {
    const Matrix mat = getMuzzleTransform(slot);
    pos[0] = mat[3];
    pos[1] = mat[7];
    pos[2] = mat[11];
}

// ShapeBase::processTick, server side: energy and repair, the wet and
// seeker target states, the images, then the onTrigger callbacks; for a
// Player, Player::updateMove's image triggers.
// ShapeBase::mountObject / unmountObject (onMount / onUnmount on the
// mounted object's datablock).
void ShapeBase::mountObject(ShapeBase& object, int node) {
    if (!object.mount.empty()) object.unmount();
    object.mount = handle();
    object.mountNode = node >= 0 && node < 8 ? node : 0;
    mounted.insert(mounted.begin(), object.handle());
    object.setMaskBits(MountedMask);
    object.callDataBlock("onMount", {handle(), std::to_string(node)});
}

void ShapeBase::unmountObject(ShapeBase& object) {
    if (object.mount != handle()) return;
    mounted.erase(std::remove(mounted.begin(), mounted.end(), object.handle()), mounted.end());
    object.mount.clear();
    object.setMaskBits(MountedMask);
    object.callDataBlock("onUnmount", {handle(), std::to_string(object.mountNode)});
}

void ShapeBase::unmount() {
    if (auto* m = mount.empty() ? nullptr : EngineObjects::get<ShapeBase>(mount)) m->unmountObject(*this);
    else mount.clear();
}

void ShapeBase::followMount() {
    auto* m = mount.empty() ? nullptr : EngineObjects::get<ShapeBase>(mount);
    if (!m) { mount.clear(); return; }
    transform = m->getMountTransform((uint32_t)mountNode);
}

bool ShapeBase::worldBox(float lo[3], float hi[3]) const {
    float blo[3], bhi[3];
    if (!shapeBounds(objectShapeFile(*this), blo, bhi)) {
        // No shape: a point at the origin.
        for (int i = 0; i < 3; ++i) lo[i] = hi[i] = transform[i * 4 + 3];
        return false;
    }
    for (int i = 0; i < 3; ++i) { lo[i] = 1e30f; hi[i] = -1e30f; }
    for (int c = 0; c < 8; ++c) {
        const float p[3] = {(c & 1) ? bhi[0] * scale[0] : blo[0] * scale[0],
                            (c & 2) ? bhi[1] * scale[1] : blo[1] * scale[1],
                            (c & 4) ? bhi[2] * scale[2] : blo[2] * scale[2]};
        float w[3];
        TorqueMath::mulP(transform, p, w);
        for (int i = 0; i < 3; ++i) { lo[i] = std::min(lo[i], w[i]); hi[i] = std::max(hi[i], w[i]); }
    }
    return true;
}

void ShapeBase::queueCollision(const std::string& other) {
    const uint64_t now = SimState::server().timeMs;
    auto it = collisionTimeouts.find(other);
    if (it != collisionTimeouts.end() && it->second >= now) return;
    collisionTimeouts[other] = now + 250;
    collisionsQueued.push_back({other});
}

void ShapeBase::notifyCollision() {
    std::vector<CollisionEvent> queued;
    queued.swap(collisionsQueued);
    const std::string self = handle();
    for (const auto& event : queued) {
        auto* shape = EngineObjects::get<ShapeBase>(event.object);
        if (!shape) continue;
        callDataBlock("onCollision",{shape->handle()});
        if (!EngineObjects::get<ShapeBase>(self)) return; // deleted by the callback
        if (auto* still = EngineObjects::get<ShapeBase>(event.object))
            still->callDataBlock("onCollision",{self});
        if (!EngineObjects::get<ShapeBase>(self)) return;
    }
}

void ShapeBase::processMove(const ClientMoveIn* move) {
    processShapeTick();
    if (!mount.empty()) followMount();
    auto* player = dynamic_cast<PlayerObject*>(this);
    if (player) {
        // mWaterCoverage (updateContainer, from the last tick's position):
        // the fraction of the box under the water surface.
        const auto& water = serverCollision().water;
        const float surface = water ? water(transform[3], transform[7]) : std::numeric_limits<float>::quiet_NaN();
        const float height = boxHeight(*this);
        waterCoverage = std::isfinite(surface) && height > 0
            ? std::clamp((surface - transform[11]) / height, 0.0f, 1.0f) : 0.0f;
    }
    // update wet state
    setImageWetState(0, waterCoverage > 0.4f); // more than 40 percent covered
    if (waterCoverage < 0.4f && images[0].dataBlock && images[0].dataBlock->isSeeker && move) {
        thinkAboutLocking();
        tracking = lockMode == NotLocked && !potentialTargets.empty();
        setImageWetState(0, false);
        // update the targeting for seeker images
        setImageTargetState(0, tracking || lockMode == LockObject || lockMode == LockPosition);
    } else {
        tracking = false;
        potentialTargets.clear();
        setLockedTarget(nullptr);
    }

    // Advance images
    for (uint32_t i = 0; i < MaxMountedImages; ++i)
        if (images[i].dataBlock) updateImageState(i, TickSec);

    // Script on trigger state changes: %data.onTrigger(%obj, %trigger, %state).
    if (move)
        for (int i = 0; i < MaxTriggerKeys; ++i)
            if (move->trigger[i] != trigger[i]) {
                trigger[i] = move->trigger[i];
                callDataBlock("onTrigger", {std::to_string(i), trigger[i] ? "1" : "0"});
            }

    // Player::updateMove (NullMove when there is no move): the fire and
    // alternate triggers drive image slots 0 and 1.
    if (player && damageState == Enabled) {
        setImageTriggerState(0, move && move->trigger[0]);
        setImageTriggerState(1, move && move->trigger[1]);
    }
}

// Player::findContact's item and corpse contacts: overlapping world boxes.
void PlayerContacts::queue(PlayerObject& player) {
    float plo[3], phi[3];
    player.worldBox(plo, phi);
    const std::string self = player.handle();
    // Triggers in the working set: potentialEnterObject.
    triggersPotentialEnter(self, plo, phi);
    for (auto& [name, object] : ScriptEngine::instance().objects) {
        auto* shape = object ? dynamic_cast<ShapeBase*>(object->engine.get()) : nullptr;
        if (!shape || shape == &player) continue;
        auto* item = dynamic_cast<ItemObject*>(shape);
        auto* corpse = dynamic_cast<PlayerObject*>(shape);
        auto* vehicle = dynamic_cast<VehicleObject*>(shape);
        if (!item && !vehicle && !(corpse && corpse->damageState != ShapeBase::Enabled)) continue;
        // A vehicle the player rides is not touched.
        if (vehicle && player.mount == ScriptEngine::instance().objectKey(vehicle->script)) continue;
        if (shape->hidden) continue;
        if (item && item->collisionObject == self) continue;
        float lo[3], hi[3];
        shape->worldBox(lo, hi);
        if (lo[0] <= phi[0] && hi[0] >= plo[0] && lo[1] <= phi[1] && hi[1] >= plo[1] && lo[2] <= phi[2] && hi[2] >= plo[2]) {
            player.queueCollision(shape->handle());
        }
    }
}

// ShapeBase::startFade: fade out (or in) over fadeTime after fadeDelay (s).
void ShapeBase::startFade(float time, float delay, bool out) {
    setMaskBits(CloakMask);
    fadeElapsedTime = 0;
    fading = true;
    fadeDelay = std::max(0.0f, delay);
    fadeTime = std::max(0.0f, time);
    fadeOut = out;
    fadeVal = out ? 1.0f : 0.0f;
}

void ShapeBase::updateContainer() {
    drag = 0;
    buoyancy = 0;
    gravityMod = 1;
    appliedForce = {0, 0, 0};
    float lo[3], hi[3];
    worldBox(lo, hi);
    ServerContainer::WaterInfo water;
    waterCoverage = ServerContainer::waterFind({lo[0], lo[1], lo[2]}, {hi[0], hi[1], hi[2]}, water)
        ? std::clamp(water.coverage, 0.0f, 1.0f) : 0.0f;
    liquidType = water.liquidType;
    if (waterCoverage >= 0.1f) {
        drag = dataFloat("drag", defaultDrag()) * water.viscosity * waterCoverage;
        buoyancy = (water.density / dataFloat("density", defaultDensity())) * waterCoverage;
    }
    const auto zones = PhysicalZones::effects(lo, hi);
    gravityMod = zones.gravityMod;
    appliedForce = zones.appliedForce;
}

void ShapeBase::processShapeTick() {
    advanceThreads(0.032f);
    if (fading) {
        const float newElapsed = fadeElapsedTime + 0.032f;
        if (fadeElapsedTime < fadeDelay && newElapsed >= fadeDelay) setMaskBits(CloakMask);
        fadeElapsedTime = newElapsed;
        if (fadeElapsedTime > fadeTime + fadeDelay) {
            fadeVal = fadeOut ? 0.0f : 1.0f;
            fading = false;
        }
    }
    // ShapeBase::processTick: the damage flash and white-out fade by
    // $SB::DFDec and $SB::WODec (0.007) a tick.
    if (damageFlash > 0.0f || whiteOut > 0.0f) {
        TorqueScript* ts = ScriptEngine::exists() ? ScriptEngine::instance().ts() : nullptr;
        auto decrement = [ts](const char* name) {
            const std::string text = ts ? ts->getGlobal(name).toString() : std::string();
            return text.empty() ? 0.007f : std::strtof(text.c_str(), nullptr);
        };
        if (damageFlash > 0.0f) damageFlash = std::max(0.0f, damageFlash - decrement("$SB::DFDec"));
        if (whiteOut > 0.0f) whiteOut = std::max(0.0f, whiteOut - decrement("$SB::WODec"));
    }
    // Energy management
    if (damageState == Enabled && !dataBool("inheritEnergyFromMount", false))
        energy = std::clamp(energy + rechargeRate, 0.0f, std::max(0.0f, maxEnergy()));
    // Repair management
    if (!invincible()) {
        const float store = damage;
        damage = std::clamp(damage - repairRate, 0.0f, maxDamage());
        if (repairReserve > damage) repairReserve = damage;
        if (repairReserve > 0.0f) {
            const float rate = std::min(dataFloat("repairRate", 0.0033f), repairReserve);
            damage -= rate;
            repairReserve -= rate;
        }
        if (store != damage) callDataBlock("onDamage");
    }
}

// Retail ShapeBase::packUpdate, in the order the client reads it: damage,
// sounds, threads, images, cloak/shield/invincibility, mount.
uint32_t ShapeBase::packUpdate(GameConnection& connection, uint32_t mask, TorqueBitWriter& w) {
    const uint32_t ret = GameBase::packUpdate(connection, mask, w);
    if (mask & InitialUpdateMask) {
        // No sound plays and no script thread runs yet; mask off images
        // that aren't mounted.
        mask &= ~SoundMask;
        for (uint32_t i = 0; i < MaxScriptThreads; ++i)
            if (threads[i].sequence == -1) mask &= ~(ThreadMaskN << i);
        for (uint32_t i = 0; i < MaxMountedImages; ++i)
            if (!images[i].dataBlock) mask &= ~(ImageMaskN << i);
    }
    if (!w.writeFlag(mask & (DamageMask | SoundMask | ThreadMask | ImageMask | CloakMask | MountedMask |
                             InvincibleMask | ShieldMask)))
        return ret;
    if (w.writeFlag(mask & DamageMask)) {
        const float max = maxDamage();
        w.writeFloat(std::clamp(max > 0.0f ? damage / max : 0.0f, 0.0f, 1.0f), 6);
        w.writeInt((int32_t)damageState, 2);
        w.writeFlag(blowApart);
        w.writeNormalVector({damageDir.x, damageDir.y, damageDir.z}, 8);
    }
    // The shipped order (ShapeBase::unpackUpdate, FUN_005ef0e0): sounds, then
    // threads as sequence, state, direction and end flags (V12 has threads
    // first with float time scale and position).
    if (w.writeFlag(mask & SoundMask))
        for (uint32_t i = 0; i < MaxSoundThreads; ++i) {
            if (!w.writeFlag(mask & (SoundMaskN << i))) continue;
            const SoundThread& sound = soundThreads[i];
            if (w.writeFlag(sound.playing)) w.writeInt((int32_t)sound.profileId, 11);
        }
    if (w.writeFlag(mask & ThreadMask))
        for (uint32_t i = 0; i < MaxScriptThreads; ++i) {
            const ScriptThread& st = threads[i];
            if (!w.writeFlag(st.sequence != -1 && (mask & (ThreadMaskN << i)))) continue;
            w.writeInt(st.sequence, 5);
            w.writeInt(st.state, 2);
            w.writeFlag(st.forward);
            w.writeFlag(st.atEnd);
        }
    if (w.writeFlag(mask & ImageMask))
        for (uint32_t i = 0; i < MaxMountedImages; ++i) {
            if (!w.writeFlag(mask & (ImageMaskN << i))) continue;
            const MountedImage& image = images[i];
            if (w.writeFlag(image.dataBlock != nullptr))
                w.writeInt(image.dataBlock->id - (int)DataBlockPack::ObjectIdFirst, 11);
            // NetConnection::packNetStringHandleU: a valid handle, then its
            // id when the client has it, else the string. The connection's
            // sent-string state is private to it, so the text goes along;
            // the client reads both forms.
            if (w.writeFlag(image.skinTag != 0)) {
                w.writeFlag(false);
                const std::string* text = NetStrings::lookup(image.skinTag);
                w.writeString(text ? *text : std::string());
            }
            // The retail order (V12 writes wet, ammo, loaded, target, trigger).
            w.writeFlag(image.triggerDown);
            w.writeFlag(image.loaded);
            w.writeFlag(image.ammo);
            w.writeFlag(image.wet);
            w.writeFlag(image.target);
            w.writeInt((int32_t)image.fireCount, 3);
            if (mask & InitialUpdateMask) w.writeFlag(isImageFiring(i));
        }
    if (w.writeFlag(mask & (ShieldMask | CloakMask | InvincibleMask))) {
        if (w.writeFlag(mask & CloakMask)) {
            w.writeFlag(cloaked);
            w.writeFlag(!controllingClient.empty());
            if (w.writeFlag(fading && fadeElapsedTime >= fadeDelay)) {
                w.writeFlag(fadeOut);
                w.writeF32(fadeTime);
            } else {
                w.writeFlag(fadeVal == 1.0f);
            }
        }
        if (w.writeFlag(mask & ShieldMask)) {
            if (w.writeFlag(jammerFX)) {
                jammerFX = false;
                w.writeFlag(false);
            } else {
                w.writeNormalVector({shieldNormal.x, shieldNormal.y, shieldNormal.z}, 8);
                w.writeFloat(getEnergyValue(), 5);
            }
        }
        if (w.writeFlag(mask & InvincibleMask)) {
            w.writeF32(invincibleTime);
            w.writeF32(invincibleSpeed);
        }
    }
    uint32_t retMask = ret;
    if (mask & MountedMask) {
        if (!mount.empty()) {
            const int ghost = connection.ghostIndex(mount);
            if (w.writeFlag(ghost != -1)) {
                w.writeFlag(true);
                w.writeInt(ghost, 10);
                w.writeInt(mountNode, 5);
            } else {
                retMask |= MountedMask; // try again once the mount is ghosted
            }
        } else if (w.writeFlag(!(mask & InitialUpdateMask))) {
            w.writeFlag(false); // unmount
        }
    } else {
        w.writeFlag(false);
    }
    return retMask;
}

bool ShapeBase::writePacketData(GameConnection& connection, TorqueBitWriter& w) {
    const bool ret = GameBase::writePacketData(connection, w);
    w.writeF32(getEnergyLevel());
    w.writeF32(rechargeRate);
    return ret;
}

// cSetDeployRotation / cGetDeployTransform: z along the surface normal, x
// across it (from +y when the normal is mostly vertical, else +z).
static std::array<float, 16> deployTransform(const std::string& position, const std::string& normalText) {
    Point3F pos{0, 0, 0}, n{0, 0, 0};
    std::sscanf(position.c_str(), "%f %f %f", &pos.x, &pos.y, &pos.z);
    std::sscanf(normalText.c_str(), "%f %f %f", &n.x, &n.y, &n.z);
    const float nl = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
    n = nl > 0 ? Point3F{n.x / nl, n.y / nl, n.z / nl} : Point3F{0, 0, 1};
    auto cross = [](const Point3F& a, const Point3F& b) {
        return Point3F{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    };
    const Point3F x = std::fabs(n.z) > std::fabs(n.x) && std::fabs(n.z) > std::fabs(n.y) ? cross({0, 1, 0}, n)
                                                                                          : cross({0, 0, 1}, n);
    const Point3F y = cross(n, x);
    return {x.x, y.x, n.x, pos.x, x.y, y.y, n.y, pos.y, x.z, y.z, n.z, pos.z, 0, 0, 0, 1};
}

void registerShapeBaseNatives(TorqueScript& ts) {
    EngineObjects::registerClass("ShapeBase", [] { return std::make_shared<ShapeBase>(); });
    using Args = std::vector<VMValue>;
    auto self = [](const Args& args) -> ShapeBase* {
        return args.empty() ? nullptr : EngineObjects::get<ShapeBase>(args[0].toString());
    };
    auto arg = [](const Args& args, size_t i) { return i < args.size() ? args[i] : VMValue(""); };
    // ShapeBaseData::getDeployTransform(position, normal): "pos axis angle".
    ts.registerNative("ShapeBaseData::getDeployTransform", [](const Args& args) -> VMValue {
        const auto m = deployTransform(args.size() > 1 ? args[1].toString() : "", args.size() > 2 ? args[2].toString() : "");
        const TorqueMath::AngAxis aa = TorqueMath::angAxis(TorqueMath::quat(m));
        char buffer[256];
        std::snprintf(buffer, sizeof(buffer), "%g %g %g %g %g %g %g", m[3], m[7], m[11], aa.x, aa.y, aa.z, aa.angle);
        return VMValue(buffer);
    });
    // ShapeBaseData::checkDeployPos(transform): no interior or static shape
    // polygon inside the shape's bounds shrunk to 90% there.
    ts.registerNative("ShapeBaseData::checkDeployPos", [](const Args& args) -> VMValue {
        ScriptObject* data = args.empty() ? nullptr : ScriptEngine::instance().findObject(args[0].toString().c_str());
        float lo[3], hi[3];
        const std::string shapeFile = data ? Fields::string(data, "shapeFile") : std::string();
        if (shapeFile.empty() || !shapeFileBounds(shapeFile, lo, hi)) return VMValue(0);
        float pos[3] = {0, 0, 0};
        TorqueMath::AngAxis aa{0, 0, 1, 0};
        std::sscanf(args.size() > 1 ? args[1].toString().c_str() : "", "%f %f %f %f %f %f %f", &pos[0], &pos[1], &pos[2],
                    &aa.x, &aa.y, &aa.z, &aa.angle);
        const auto mat = TorqueMath::matrix(pos, aa);
        Point3F blo{0, 0, 0}, bhi{0, 0, 0};
        for (int i = 0; i < 3; ++i) {
            const float c = (lo[i] + hi[i]) * 0.5f;
            (&blo.x)[i] = c + (lo[i] - c) * 0.9f;
            (&bhi.x)[i] = c + (hi[i] - c) * 0.9f;
        }
        const bool blocked = SimContainer::polysInBox(mat, blo, bhi,
                                                      SimContainer::InteriorObjectType | SimContainer::StaticShapeObjectType);
        return VMValue(blocked ? 0 : 1);
    });
    // The retail ShapeBaseData::checkDeployPurchase(xform, radius[, mask]):
    // eight rays through the deploy plane (0.2 above to 0.2 below it) on a
    // circle of the radius must all hit the mask (default interiors) no
    // further than 0.13 of the radius off the plane.
    ts.registerNative("ShapeBaseData::checkDeployPurchase", [](const Args& args) -> VMValue {
        ScriptObject* data = args.empty() ? nullptr : ScriptEngine::instance().findObject(args[0].toString().c_str());
        float lo[3], hi[3];
        const std::string shapeFile = data ? Fields::string(data, "shapeFile") : std::string();
        if (shapeFile.empty() || !shapeFileBounds(shapeFile, lo, hi)) return VMValue(0);
        float pos[3] = {0, 0, 0};
        TorqueMath::AngAxis aa{0, 0, 1, 0};
        std::sscanf(args.size() > 1 ? args[1].toString().c_str() : "", "%f %f %f %f %f %f %f", &pos[0], &pos[1], &pos[2],
                    &aa.x, &aa.y, &aa.z, &aa.angle);
        const auto mat = TorqueMath::matrix(pos, aa);
        const float radius = args.size() > 2 ? args[2].toFloat() : 0.0f;
        const uint32_t mask = args.size() > 3 ? (uint32_t)args[3].toInt() : SimContainer::InteriorObjectType;
        if (radius < 0.01f) return VMValue(1);
        const float up[3] = {0, 0, 1};
        float normal[3];
        TorqueMath::mulV(mat, up, normal);
        for (uint32_t i = 0; i < 8; ++i) {
            const float angle = (float)(i * 0.78539816339744830962);
            const float c = std::cos(angle) * radius, s = std::sin(angle) * radius;
            const float a[3] = {c, s, 0.2f}, b[3] = {c, s, -0.2f};
            float start[3], end[3];
            TorqueMath::mulP(mat, a, start);
            TorqueMath::mulP(mat, b, end);
            SimContainer::RayInfo info;
            if (!SimContainer::castRay({start[0], start[1], start[2]}, {end[0], end[1], end[2]}, mask, info))
                return VMValue(0);
            const float inv = 1.0f / radius;
            const float v[3] = {(info.point.x - pos[0]) * inv, (info.point.y - pos[1]) * inv,
                                (info.point.z - pos[2]) * inv};
            if (!(std::fabs(v[0] * normal[0] + v[1] * normal[1] + v[2] * normal[2]) <= 0.13f)) return VMValue(0);
        }
        return VMValue(1);
    });
    // GameBase::setDataBlock (gameBase.cc cSetDataBlock).
    ts.registerNative("GameBase::setDataBlock", [](const Args& args) -> VMValue {
        auto* object = args.empty() ? nullptr : EngineObjects::get<GameBase>(args[0].toString());
        const std::string name = args.size() > 1 ? args[1].toString() : std::string();
        ScriptObject* data = ScriptEngine::instance().findObject(name.c_str());
        if (!data || !EngineClasses::isA(data->className, "GameBaseData")) {
            Console::instance().printf(LogLevel::Info, "Could not find data block \"%s\"", name.c_str());
            return VMValue(0);
        }
        return VMValue(object && object->setDataBlock(data) ? 1 : 0);
    });
    auto method = [&ts](const char* name, std::function<VMValue(ShapeBase&, const Args&)> body) {
        ts.registerNative(std::string("ShapeBase::") + name, [name, body](const Args& args) -> VMValue {
            ShapeBase* shape = args.empty() ? nullptr : EngineObjects::get<ShapeBase>(args[0].toString());
            if (!shape) {
                Console::instance().printf(LogLevel::Warn, "ShapeBase::%s: '%s' is not a ShapeBase",
                                           name, args.empty() ? "" : args[0].toString().c_str());
                return VMValue("");
            }
            return body(*shape, args);
        });
    };
    (void)self;
    method("setVelocity", [arg](ShapeBase& s, const Args& a) {
        Point3F velocity{};
        std::sscanf(arg(a, 1).toString().c_str(), "%f %f %f", &velocity.x, &velocity.y, &velocity.z);
        s.setVelocity(velocity);
        s.setControlDirty();
        return VMValue(1);
    });
    method("scopeWhenSensorVisible", [arg](ShapeBase& s, const Args& a) {
        s.scopeWhenSensorVisible = arg(a, 1).toBool();
        return VMValue("");
    });
    // playThread(slot [, sequence]), stopThread, pauseThread, setThreadDir.
    method("playThread", [arg](ShapeBase& s, const Args& a) {
        const int slot = arg(a, 1).toInt();
        if (slot < 0 || slot >= ShapeBase::MaxScriptThreads) return VMValue(0);
        if (a.size() > 2) {
            const int seq = s.findSequence(a[2].toString());
            return VMValue(seq != -1 && s.setThreadSequence(slot, seq) ? 1 : 0);
        }
        return VMValue(s.playThread(slot) ? 1 : 0);
    });
    method("stopThread", [arg](ShapeBase& s, const Args& a) {
        const int slot = arg(a, 1).toInt();
        return VMValue(slot >= 0 && slot < ShapeBase::MaxScriptThreads && s.stopThread(slot) ? 1 : 0);
    });
    method("pauseThread", [arg](ShapeBase& s, const Args& a) {
        const int slot = arg(a, 1).toInt();
        return VMValue(slot >= 0 && slot < ShapeBase::MaxScriptThreads && s.pauseThread(slot) ? 1 : 0);
    });
    method("setThreadDir", [arg](ShapeBase& s, const Args& a) {
        const int slot = arg(a, 1).toInt();
        return VMValue(slot >= 0 && slot < ShapeBase::MaxScriptThreads && s.setThreadDir(slot, arg(a, 2).toBool()) ? 1 : 0);
    });
    // ShapeBase::setHidden: out of the scene, so every client's ghost goes.
    method("hide", [arg](ShapeBase& s, const Args& a) {
        const bool hide = arg(a, 1).toBool();
        if (hide != s.hidden) {
            s.setMaskBits(ShapeBase::CloakMask);
            s.hidden = hide;
        }
        return VMValue("");
    });
    method("isHidden", [](ShapeBase& s, const Args&) { return VMValue(s.hidden ? 1 : 0); });
    // Object mounting queries (mMount.list order: newest first).
    auto idOf = [](const std::string& handle) -> VMValue {
        ScriptObject* o = handle.empty() ? nullptr : ScriptEngine::instance().findObject(handle.c_str());
        return VMValue(o ? ScriptEngine::instance().objectId(o) : 0);
    };
    method("mountObject", [arg](ShapeBase& s, const Args& a) {
        auto* object = EngineObjects::get<ShapeBase>(arg(a, 1).toString());
        if (!object) return VMValue(0);
        s.mountObject(*object, arg(a, 2).toInt());
        return VMValue(1);
    });
    method("unmountObject", [arg](ShapeBase& s, const Args& a) {
        auto* object = EngineObjects::get<ShapeBase>(arg(a, 1).toString());
        if (!object) return VMValue(0);
        s.unmountObject(*object);
        return VMValue(1);
    });
    method("unmount", [](ShapeBase& s, const Args&) { s.unmount(); return VMValue(""); });
    method("isMounted", [](ShapeBase& s, const Args&) { return VMValue(s.mount.empty() ? 0 : 1); });
    method("getObjectMount", [idOf](ShapeBase& s, const Args&) { return idOf(s.mount); });
    method("getMountedObjectCount", [](ShapeBase& s, const Args&) { return VMValue((int)s.mounted.size()); });
    method("getMountedObject", [arg, idOf](ShapeBase& s, const Args& a) {
        const int i = arg(a, 1).toInt();
        return i >= 0 && i < (int)s.mounted.size() ? idOf(s.mounted[i]) : VMValue(0);
    });
    method("getMountedObjectNode", [arg](ShapeBase& s, const Args& a) {
        const int i = arg(a, 1).toInt();
        if (i < 0 || i >= (int)s.mounted.size()) return VMValue(-1);
        auto* o = EngineObjects::get<ShapeBase>(s.mounted[i]);
        return VMValue(o ? o->mountNode : -1);
    });
    method("getMountNodeObject", [arg, idOf](ShapeBase& s, const Args& a) {
        const int node = arg(a, 1).toInt();
        for (const auto& handle : s.mounted)
            if (auto* o = EngineObjects::get<ShapeBase>(handle); o && o->mountNode == node) return idOf(handle);
        return VMValue(0);
    });
    // startFade(timeMS, delayMS, fadeOut).
    method("startFade", [arg](ShapeBase& s, const Args& a) {
        s.startFade(arg(a, 1).toInt() / 1000.0f, arg(a, 2).toInt() / 1000.0f, arg(a, 3).toBool());
        return VMValue("");
    });
    // ShapeBase::getControllingClient: the connection's id, 0 when none.
    method("getControllingClient", [](ShapeBase& s, const Args&) {
        ScriptObject* client = s.controllingClient.empty() ? nullptr
            : ScriptEngine::instance().findObject(s.controllingClient.c_str());
        return VMValue(client ? ScriptEngine::instance().objectId(client) : 0);
    });
    // ShapeBase::getControllingObject: the player this object is the control
    // object of, 0 when none.
    method("getControllingObject", [](ShapeBase& s, const Args&) {
        ScriptObject* owner = s.controllingObject.empty() ? nullptr
            : ScriptEngine::instance().findObject(s.controllingObject.c_str());
        return VMValue(owner ? ScriptEngine::instance().objectId(owner) : 0);
    });
    method("setEnergyLevel", [arg](ShapeBase& s, const Args& a) {
        s.setEnergyLevel(arg(a, 1).toFloat());
        s.setControlDirty();
        return VMValue("");
    });
    method("getEnergyLevel", [](ShapeBase& s, const Args&) { return VMValue(s.getEnergyLevel()); });
    method("getEnergyPercent", [](ShapeBase& s, const Args&) { return VMValue(s.getEnergyValue()); });
    method("setDamageLevel", [arg](ShapeBase& s, const Args& a) { s.setDamageLevel(arg(a, 1).toFloat()); return VMValue(""); });
    method("getDamageLevel", [](ShapeBase& s, const Args&) { return VMValue(s.damage); });
    method("getDamagePercent", [](ShapeBase& s, const Args&) { return VMValue(s.getDamageValue()); });
    method("setDamageState", [arg](ShapeBase& s, const Args& a) { return VMValue(s.setDamageState(arg(a, 1).toString()) ? 1 : 0); });
    method("getDamageState", [](ShapeBase& s, const Args&) { return VMValue(s.damageStateName()); });
    method("isDestroyed", [](ShapeBase& s, const Args&) { return VMValue(s.damageState == ShapeBase::Destroyed ? 1 : 0); });
    method("isDisabled", [](ShapeBase& s, const Args&) { return VMValue(s.damageState != ShapeBase::Enabled ? 1 : 0); });
    method("isEnabled", [](ShapeBase& s, const Args&) { return VMValue(s.damageState == ShapeBase::Enabled ? 1 : 0); });
    method("applyDamage", [arg](ShapeBase& s, const Args& a) { s.applyDamage(arg(a, 1).toFloat()); return VMValue(""); });
    method("applyRepair", [arg](ShapeBase& s, const Args& a) { s.applyRepair(arg(a, 1).toFloat()); return VMValue(""); });
    method("setRepairRate", [arg](ShapeBase& s, const Args& a) { s.repairRate = std::max(0.0f, arg(a, 1).toFloat()); return VMValue(""); });
    method("getRepairRate", [](ShapeBase& s, const Args&) { return VMValue(s.repairRate); });
    method("setRechargeRate", [arg](ShapeBase& s, const Args& a) {
        s.rechargeRate = arg(a, 1).toFloat();
        if (auto* connection = s.controllingClient.empty() ? nullptr
                : EngineObjects::get<GameConnection>(s.controllingClient))
            connection->setControlObjectDirty();
        return VMValue("");
    });
    method("getRechargeRate", [](ShapeBase& s, const Args&) { return VMValue(s.rechargeRate); });
    method("setDamageFlash", [arg](ShapeBase& s, const Args& a) { s.damageFlash = std::clamp(arg(a, 1).toFloat(), 0.0f, 1.0f); return VMValue(""); });
    method("getDamageFlash", [](ShapeBase& s, const Args&) { return VMValue(s.damageFlash); });
    method("setWhiteOut", [arg](ShapeBase& s, const Args& a) { s.whiteOut = std::clamp(arg(a, 1).toFloat(), 0.0f, 1.5f); return VMValue(""); });
    method("getWhiteOut", [](ShapeBase& s, const Args&) { return VMValue(s.whiteOut); });
    method("setInvincibleMode", [arg](ShapeBase& s, const Args& a) {
        s.invincibleTime = arg(a, 1).toFloat();
        s.invincibleSpeed = arg(a, 2).toFloat();
        s.setMaskBits(ShapeBase::InvincibleMask);
        return VMValue("");
    });
    method("setCloaked", [arg](ShapeBase& s, const Args& a) {
        const bool cloaked = arg(a, 1).toBool();
        if (s.cloaked != cloaked) {
            s.cloaked = cloaked;
            s.setMaskBits(ShapeBase::CloakMask);
        }
        return VMValue("");
    });
    method("isCloaked", [](ShapeBase& s, const Args&) { return VMValue(s.cloaked ? 1 : 0); });
    method("setPassiveJammed", [arg](ShapeBase& s, const Args& a) { s.passiveJammed = arg(a, 1).toBool(); return VMValue(""); });
    method("isPassiveJammed", [](ShapeBase& s, const Args&) { return VMValue(s.passiveJammed ? 1 : 0); });
    method("setHeat", [arg](ShapeBase& s, const Args& a) {
        const float heat = arg(a, 1).toFloat();
        if (!std::isfinite(heat)) {
            Console::instance().printf(LogLevel::Error, "Heat must be finite");
            return VMValue("");
        }
        // ShapeBase::setHeat in the retail engine clamps finite values to the
        // inclusive [0, 1] range rather than rejecting out-of-range values.
        s.heat = std::clamp(heat, 0.0f, 1.0f);
        return VMValue("");
    });
    method("getHeat", [](ShapeBase& s, const Args&) { return VMValue(s.heat); });
    // The retail setJammerFX ignores its argument.
    method("setJammerFX", [](ShapeBase& s, const Args&) {
        s.jammerFX = true;
        s.setMaskBits(ShapeBase::ShieldMask);
        return VMValue("");
    });
    // The force field whose polygons reach into the world box, else 0.
    method("isInForceField", [](ShapeBase& s, const Args&) {
        float lo[3], hi[3];
        s.worldBox(lo, hi);
        ScriptObject* field = SimContainer::forceFieldInBox({lo[0], lo[1], lo[2]}, {hi[0], hi[1], hi[2]});
        return VMValue(field ? ScriptEngine::instance().objectId(field) : 0);
    });
    method("getLockedTarget", [](ShapeBase& s, const Args&) { return VMValue(s.lockedTargetId()); });
    // ShapeBase::setLockedTarget: 0 unlocks (true); an unknown shape also
    // unlocks, and answers false.
    method("setLockedTarget", [arg](ShapeBase& s, const Args& a) {
        const int id = arg(a, 1).toInt();
        if (id == 0) {
            s.setLockedTarget(nullptr);
            return VMValue(1);
        }
        auto* target = EngineObjects::get<ShapeBase>(std::to_string(id));
        s.setLockedTarget(target);
        return VMValue(target ? 1 : 0);
    });
    method("getLockedPosition", [](ShapeBase& s, const Args&) {
        char buffer[128];
        std::snprintf(buffer, sizeof(buffer), "%f %f %f", s.lockPosition.x, s.lockPosition.y, s.lockPosition.z);
        return VMValue(buffer);
    });
    method("isLocked", [](ShapeBase& s, const Args&) { return VMValue(s.lockMode != ShapeBase::NotLocked ? 1 : 0); });
    method("isTracking", [](ShapeBase& s, const Args&) { return VMValue(s.tracking ? 1 : 0); });
    // ShapeBase::applyImpulse: the shape's own response (Player, Vehicle and
    // Item override it); a plain shape ignores it.
    method("applyImpulse", [](ShapeBase& s, const Args&) {
        s.setControlDirty();
        return VMValue(1);
    });
    method("blowup", [](ShapeBase& s, const Args&) {
        s.blowApart = true;
        s.setMaskBits(ShapeBase::DamageMask);
        return VMValue("");
    });
    method("setMomentumVector", [arg](ShapeBase& s, const Args& a) {
        Point3F n{0, 0, 0};
        std::sscanf(arg(a, 1).toString().c_str(), "%f %f %f", &n.x, &n.y, &n.z);
        const float l = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
        s.damageDir = l > 0 ? Point3F{n.x / l, n.y / l, n.z / l} : Point3F{0, 0, 1};
        return VMValue("");
    });
    // ShapeBase::canCloak: "jammed" while an enemy sensor jams its target.
    method("canCloak", [](ShapeBase& s, const Args&) {
        const ServerTargets::Target* target = ServerTargets::serverTarget(s.targetId);
        if (target && (target->sensorFlags & ServerTargets::EnemySensorJammed)) return VMValue("jammed");
        return VMValue("true");
    });
    method("getAIRepairPoint", [](ShapeBase& s, const Args&) {
        const Point3F p = s.getAIRepairPoint();
        char buffer[200];
        std::snprintf(buffer, sizeof(buffer), "%g %g %g", p.x, p.y, p.z);
        return VMValue(buffer);
    });
    // ShapeBase::setDeployRotation(position, normal): stood on the surface.
    method("setDeployRotation", [arg](ShapeBase& s, const Args& a) {
        const auto m = deployTransform(arg(a, 1).toString(), arg(a, 2).toString());
        if (auto* player = dynamic_cast<PlayerObject*>(&s)) {
            player->setTransform(m);
        } else {
            s.transform = m;
            s.setMaskBits(0xFFFFFFFFu & ~1u);
        }
        return VMValue("");
    });
    // ShapeBase::playShieldEffect: the clients play the shield hit toward
    // the (normalized) vector.
    method("playShieldEffect", [arg](ShapeBase& s, const Args& a) {
        Point3F n{0, 0, 0};
        std::sscanf(arg(a, 1).toString().c_str(), "%f %f %f", &n.x, &n.y, &n.z);
        const float l = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
        s.shieldNormal = l > 0 ? Point3F{n.x / l, n.y / l, n.z / l} : Point3F{0, 0, 1};
        s.setMaskBits(ShapeBase::ShieldMask);
        return VMValue("");
    });
    method("playAudio", [arg](ShapeBase& s, const Args& a) {
        const int slot = arg(a, 1).toInt();
        if (slot < 0 || slot >= ShapeBase::MaxSoundThreads) return VMValue(0);
        ScriptObject* profile = ScriptEngine::instance().findObject(arg(a, 2).toString().c_str());
        if (!profile || (strcasecmp(profile->className.c_str(), "AudioProfile") != 0 &&
                         !EngineClasses::isA(profile->className, "AudioProfile")))
            return VMValue(0);
        const uint32_t id = (uint32_t)ScriptEngine::instance().objectId(profile);
        return VMValue(s.playAudio((uint32_t)slot, id) ? 1 : 0);
    });
    method("stopAudio", [arg](ShapeBase& s, const Args& a) {
        const int slot = arg(a, 1).toInt();
        return VMValue(slot >= 0 && s.stopAudio((uint32_t)slot) ? 1 : 0);
    });
    method("hide", [arg](ShapeBase& s, const Args& a) { s.hidden = arg(a, 1).toBool(); return VMValue(""); });
    method("isHidden", [](ShapeBase& s, const Args&) { return VMValue(s.hidden ? 1 : 0); });
    method("getCameraFov", [](ShapeBase& s, const Args&) { return VMValue(s.cameraFov); });
    method("setCameraFov", [arg](ShapeBase& s, const Args& a) {
        s.setCameraFov(arg(a, 1).toFloat());
        return VMValue("");
    });

    // Mounted images (shapeBase.cc cMountImage ... cGetEyeTransform).
    auto slotOf = [arg](const Args& a, size_t i, int& slot) {
        slot = arg(a, i).toInt();
        return slot >= 0 && slot < ShapeBase::MaxMountedImages;
    };
    auto triple = [](const float v[3]) {
        char buffer[100];
        std::snprintf(buffer, sizeof(buffer), "%g %g %g", v[0], v[1], v[2]);
        return VMValue(buffer);
    };
    // obj.mountImage(DataBlock, slot, [loaded=true], [skinTag]). As in the
    // engine, `loaded` is read only when exactly three arguments are given
    // (argc == 5) and the skin tag only as a tagged string.
    method("mountImage", [arg](ShapeBase& s, const Args& a) {
        if (auto image = ShapeBaseImageData::find(arg(a, 1).toString())) {
            const uint32_t slot = (uint32_t)arg(a, 2).toInt();
            const size_t argc = a.size() + 1;
            const bool loaded = argc == 5 ? arg(a, 3).toBool() : true;
            uint32_t team = 0;
            if (argc == 6) {
                const std::string tag = arg(a, 4).toString();
                if (NetStrings::isTag(tag)) team = NetStrings::tagId(tag);
            }
            if (slot < (uint32_t)ShapeBase::MaxMountedImages) s.mountImage(std::move(image), slot, loaded, team);
        }
        return VMValue(0);
    });
    method("unmountImage", [slotOf](ShapeBase& s, const Args& a) {
        int slot;
        return VMValue(slotOf(a, 1, slot) && s.unmountImage((uint32_t)slot) ? 1 : 0);
    });
    method("getMountedImage", [slotOf](ShapeBase& s, const Args& a) {
        int slot;
        const ShapeBaseImageData* data = slotOf(a, 1, slot) ? s.getMountedImage((uint32_t)slot) : nullptr;
        return VMValue(data ? data->id : 0);
    });
    method("getPendingImage", [slotOf](ShapeBase& s, const Args& a) {
        int slot;
        const ShapeBaseImageData* data = slotOf(a, 1, slot) ? s.getPendingImage((uint32_t)slot) : nullptr;
        return VMValue(data ? data->id : 0);
    });
    method("isImageFiring", [slotOf](ShapeBase& s, const Args& a) {
        int slot;
        return VMValue(slotOf(a, 1, slot) && s.isImageFiring((uint32_t)slot) ? 1 : 0);
    });
    method("isImageMounted", [arg](ShapeBase& s, const Args& a) {
        const int id = imageDataBlockId(arg(a, 1).toString());
        return VMValue(id && s.isImageMounted(id) ? 1 : 0);
    });
    method("getMountSlot", [arg](ShapeBase& s, const Args& a) {
        const int id = imageDataBlockId(arg(a, 1).toString());
        return VMValue(id ? s.getMountSlot(id) : -1);
    });
    method("getImageSkinTag", [slotOf](ShapeBase& s, const Args& a) {
        int slot;
        return VMValue(slotOf(a, 1, slot) ? (int32_t)s.getImageSkinTag((uint32_t)slot) : -1);
    });
    method("getImageState", [slotOf](ShapeBase& s, const Args& a) {
        int slot;
        if (!slotOf(a, 1, slot)) return VMValue("Error");
        const char* state = s.getImageState((uint32_t)slot);
        return VMValue(state ? state : "");
    });
    method("getImageTrigger", [slotOf](ShapeBase& s, const Args& a) {
        int slot;
        return VMValue(slotOf(a, 1, slot) && s.getImageTriggerState((uint32_t)slot) ? 1 : 0);
    });
    method("setImageTrigger", [slotOf, arg](ShapeBase& s, const Args& a) {
        int slot;
        if (!slotOf(a, 1, slot)) return VMValue(0);
        s.setImageTriggerState((uint32_t)slot, arg(a, 2).toBool());
        return VMValue(s.getImageTriggerState((uint32_t)slot) ? 1 : 0);
    });
    method("getImageAmmo", [slotOf](ShapeBase& s, const Args& a) {
        int slot;
        return VMValue(slotOf(a, 1, slot) && s.getImageAmmoState((uint32_t)slot) ? 1 : 0);
    });
    method("setImageAmmo", [slotOf, arg](ShapeBase& s, const Args& a) {
        int slot;
        if (!slotOf(a, 1, slot)) return VMValue(0);
        const bool ammo = arg(a, 2).toBool();
        s.setImageAmmoState((uint32_t)slot, ammo);
        return VMValue(ammo ? 1 : 0);
    });
    method("getImageTarget", [slotOf](ShapeBase& s, const Args& a) {
        int slot;
        return VMValue(slotOf(a, 1, slot) && s.getImageTargetState((uint32_t)slot) ? 1 : 0);
    });
    method("setImageTarget", [slotOf, arg](ShapeBase& s, const Args& a) {
        int slot;
        if (!slotOf(a, 1, slot)) return VMValue(0);
        const bool target = arg(a, 2).toBool();
        s.setImageTargetState((uint32_t)slot, target);
        return VMValue(target ? 1 : 0);
    });
    method("getImageLoaded", [slotOf](ShapeBase& s, const Args& a) {
        int slot;
        return VMValue(slotOf(a, 1, slot) && s.getImageLoadedState((uint32_t)slot) ? 1 : 0);
    });
    method("setImageLoaded", [slotOf, arg](ShapeBase& s, const Args& a) {
        int slot;
        if (!slotOf(a, 1, slot)) return VMValue(0);
        const bool loaded = arg(a, 2).toBool();
        s.setImageLoadedState((uint32_t)slot, loaded);
        return VMValue(loaded ? 1 : 0);
    });
    method("getMuzzleVector", [slotOf, triple](ShapeBase& s, const Args& a) {
        int slot;
        if (!slotOf(a, 1, slot)) return VMValue("0 1 0");
        float v[3];
        s.getMuzzleVector((uint32_t)slot, v);
        return triple(v);
    });
    method("getMuzzlePoint", [slotOf, triple](ShapeBase& s, const Args& a) {
        int slot;
        if (!slotOf(a, 1, slot)) return VMValue("0 0 0");
        float p[3];
        s.getMuzzlePoint((uint32_t)slot, p);
        return triple(p);
    });
    // getSlotTransform(slot): the mount point's transform (identity for a
    // slot out of range).
    method("getSlotTransform", [slotOf](ShapeBase& s, const Args& a) {
        int slot;
        const std::array<float, 16> xf = slotOf(a, 1, slot) ? s.getMountTransform((uint32_t)slot) : kIdentity;
        return VMValue(TorqueMath::format(xf));
    });
    method("getEyeVector", [triple](ShapeBase& s, const Args&) {
        const float forward[3] = {0, 1, 0};
        float v[3];
        TorqueMath::mulV(s.getEyeTransform(), forward, v);
        return triple(v);
    });
    method("getEyeTransform", [](ShapeBase& s, const Args&) { return VMValue(TorqueMath::format(s.getEyeTransform())); });
    // On the client a script's objects are ghosts (ids from the ghost
    // state). The control object looks where the view looks; another
    // player along its body yaw, turned and pitched by its head.
    {
        const auto shapeEyeVector = ts.getNatives().at("shapebase::geteyevector");
        auto eyeVector = [shapeEyeVector, triple](const Args& args) -> VMValue {
            if (args.empty() || EngineObjects::get<ShapeBase>(args[0].toString())) return shapeEyeVector(args);
            const int id = args[0].toInt();
            ScriptObjectState state;
            if (id <= 0 || args[0].toString() != std::to_string(id) ||
                !ScriptEngine::instance().objectState(id, state)) return shapeEyeVector(args);
            float v[3];
            if (id == ScriptEngine::instance().controlObjectId() && Engine::instance().hasRenderer()) {
                const Renderer& r = Engine::instance().renderer();
                // Y-up view to Torque: x, -z, y.
                v[0] = r.cameraTarget.x - r.cameraPos.x;
                v[1] = -(r.cameraTarget.z - r.cameraPos.z);
                v[2] = r.cameraTarget.y - r.cameraPos.y;
            } else {
                // A rotation about z (quaternion x y z w), then the head.
                const float bodyYaw = state.hasRotation ? 2.0f * std::atan2(state.rotation.z, state.rotationW) : 0.0f;
                const float yaw = bodyYaw + state.headYaw, pitch = state.headPitch;
                v[0] = -std::sin(yaw) * std::cos(pitch);
                v[1] = std::cos(yaw) * std::cos(pitch);
                v[2] = -std::sin(pitch);
            }
            const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (!(length > 0.0f)) return VMValue("0 1 0");
            for (float& c : v) c /= length;
            return triple(v);
        };
        ts.registerNative("ShapeBase::getEyeVector", eyeVector);
        // A ghost id has no ShapeBase namespace: the call falls back to the
        // global name, as getClassName and getPosition do.
        if (!ts.getNatives().count("geteyevector")) ts.registerNative("getEyeVector", eyeVector);
    }

    // The script engine's mission-object mountImage/unmountImage stand-ins
    // are registered per class ("Player::mountImage", ...) and would shadow
    // ShapeBase's along the namespace chain; engine ShapeBase objects take
    // the image system, anything else keeps the stand-in.
    for (const char* name : {"mountImage", "unmountImage"}) {
        std::string suffix = std::string("::") + name, own = std::string("ShapeBase") + suffix;
        for (auto& c : suffix) c = (char)std::tolower((unsigned char)c);
        for (auto& c : own) c = (char)std::tolower((unsigned char)c);
        const auto natives = ts.getNatives();
        const auto mine = natives.at(own);
        for (const auto& [key, previous] : natives) {
            if (key == own || key.size() <= suffix.size() ||
                key.compare(key.size() - suffix.size(), suffix.size(), suffix) != 0)
                continue;
            ts.registerNative(key, [mine, previous](const Args& args) -> VMValue {
                if (!args.empty() && EngineObjects::get<ShapeBase>(args[0].toString())) return mine(args);
                return previous(args);
            });
        }
    }
}

namespace {

Point3F boxCenter(const ShapeBase& shape) {
    float lo[3], hi[3];
    shape.worldBox(lo, hi);
    return {(lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f};
}

// GameBase::getTarget: a beacon's point (its position while it has a target;
// a targeting beam's end once it struck something).
bool beaconPoint(GameBase& beacon, Point3F& point) {
    if (auto* laser = dynamic_cast<TargetProjectileObject*>(&beacon)) {
        if (!laser->truncated) return false;
        point = laser->endPoint;
        return true;
    }
    if (beacon.targetId < 0) return false;
    point = {beacon.transform[3], beacon.transform[7], beacon.transform[11]};
    return true;
}

// GameBase::mBeaconType (enemy 0, friend 1, vehicle 2).
int beaconTypeOf(GameBase& beacon) {
    if (auto* object = dynamic_cast<BeaconObject*>(&beacon)) return object->beaconType;
    const std::string type = beacon.script ? Fields::string(ScriptEngine::instance().findObject(beacon.dataBlock().c_str()), "beaconType") : "";
    return strcasecmp(type.c_str(), "friend") == 0 ? 1 : strcasecmp(type.c_str(), "vehicle") == 0 ? 2 : 0;
}

float dot3(const Point3F& a, const Point3F& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Point3F sub3(const Point3F& a, const Point3F& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Point3F norm3(Point3F v) {
    const float l = std::sqrt(dot3(v, v));
    return l > 0 ? Point3F{v.x / l, v.y / l, v.z / l} : Point3F{0, 0, 1};
}
Point3F cross3(const Point3F& a, const Point3F& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

} // namespace

// ShapeBase::thinkAboutLocking: the seeker image's cone gathers heat
// sources (and, for players, friendly beacons) held long enough, then
// locks the one nearest the aim.
void ShapeBase::thinkAboutLocking() {
    const ShapeBaseImageData* image = getMountedImage(0);
    if (!image || !image->isSeeker) return;
    auto& engine = ScriptEngine::instance();
    float mv[3], mp[3];
    getMuzzleVector(0, mv);
    getMuzzlePoint(0, mp);
    const Point3F muzzleVector{mv[0], mv[1], mv[2]}, muzzlePoint{mp[0], mp[1], mp[2]};
    Point3F coord0 = std::fabs(muzzleVector.z) < 0.9f ? cross3(muzzleVector, {0, 0, 1}) : cross3(muzzleVector, {0, 1, 0});
    coord0 = norm3(coord0);
    Point3F coord1 = norm3(cross3(muzzleVector, coord0));
    const float seekAngle = image->maxSeekAngle / 2.0f;
    const float sinSeekAngle = std::sin(seekAngle * (float)M_PI / 180.0f), cosSeekAngle = std::cos(seekAngle * (float)M_PI / 180.0f);
    const Point3F end{muzzlePoint.x + muzzleVector.x * image->seekRadius, muzzlePoint.y + muzzleVector.y * image->seekRadius,
                      muzzlePoint.z + muzzleVector.z * image->seekRadius};
    const float r = image->seekRadius * sinSeekAngle;
    coord0 = {coord0.x * r, coord0.y * r, coord0.z * r};
    coord1 = {coord1.x * r, coord1.y * r, coord1.z * r};
    Point3F lo = muzzlePoint, hi = muzzlePoint;
    for (float s0 : {1.0f, -1.0f})
        for (float s1 : {1.0f, -1.0f}) {
            const Point3F c{end.x + s0 * coord0.x + s1 * coord1.x, end.y + s0 * coord0.y + s1 * coord1.y,
                            end.z + s0 * coord0.z + s1 * coord1.z};
            lo = {std::min(lo.x, c.x), std::min(lo.y, c.y), std::min(lo.z, c.z)};
            hi = {std::max(hi.x, c.x), std::max(hi.y, c.y), std::max(hi.z, c.z)};
        }
    // range = lifetime * maxVelocity
    float maxRange = -1.0f;
    if (ScriptObject* projectile = engine.findObject(image->projectile.c_str()))
        if (EngineClasses::isA(projectile->className, "SeekerProjectileData"))
            maxRange = (Fields::f32(projectile, "lifetimeMS", 0) / 1000.0f) * Fields::f32(projectile, "maxVelocity", 0);
    const bool isPlayer = dynamic_cast<PlayerObject*>(this) != nullptr;
    const uint32_t mySensorGroup = sensorGroupOf(*this);
    constexpr uint32_t losMask = SimContainer::TerrainObjectType | SimContainer::InteriorObjectType |
                                 SimContainer::PlayerObjectType | SimContainer::VehicleObjectType;
    auto addPotential = [&](const std::string& key, bool isTarget, uint32_t tag) {
        for (auto& lock : potentialTargets)
            if (lock.key == key) {
                lock.tag = tag;
                lock.numTicks++;
                return;
            }
        potentialTargets.insert(potentialTargets.begin(), {key, isTarget, tag, 1});
    };
    static uint32_t sTag = 0;
    sTag++;
    const uint32_t mask = SimContainer::SensorObjectType | SimContainer::TurretObjectType |
                          SimContainer::PlayerObjectType | SimContainer::VehicleObjectType;
    for (ScriptObject* object : SimContainer::findObjects(lo, hi, mask)) {
        auto* target = dynamic_cast<ShapeBase*>(object->engine.get());
        if (!target || target == this) continue;
        if (target->heat < image->minSeekHeat || target->damageState == Destroyed) continue;
        // require that beacon objects be processed through targetSet
        if (target->dataBool("beacon", false)) continue;
        // players do not use the visible state of the target (heat only)
        if ((!ServerTargets::isTargetVisible(target->targetId, mySensorGroup) && !isPlayer) ||
            ServerTargets::isTargetFriendly(targetId, sensorGroupOf(*target)))
            continue;
        const Point3F centerBox = boxCenter(*target);
        const float distance = std::sqrt(dot3(sub3(centerBox, muzzlePoint), sub3(centerBox, muzzlePoint)));
        // must be within the targeting dist
        if (distance <= image->targetingDist) continue;
        if (maxRange >= 0.0f && distance > maxRange) continue;
        // make sure there is an los to this object...
        SimContainer::RayInfo info;
        if (SimContainer::castRay(muzzlePoint, centerBox, losMask, info, {script, object})) continue;
        if (dot3(norm3(sub3(centerBox, muzzlePoint)), muzzleVector) < cosSeekAngle) continue;
        addPotential(engine.objectKey(object), false, sTag);
    }
    // grab all the beacon'd objects (probably just 'beacons' and target beams);
    // only players allowed to fire on beacons/targets
    if (isPlayer)
        for (auto& [key, object] : engine.objects) {
            auto* beacon = object ? dynamic_cast<GameBase*>(object->engine.get()) : nullptr;
            if (!beacon || !beacon->dataBool("beacon", false)) continue;
            // dont allow freind beacons to be locked (these are the marker ones)
            if (beaconTypeOf(*beacon) == 1) continue;
            // needs to be friendly
            if (!ServerTargets::isTargetVisible(beacon->targetId, mySensorGroup) ||
                !ServerTargets::isTargetFriendly(targetId, sensorGroupOf(*beacon)))
                continue;
            Point3F point;
            if (!beaconPoint(*beacon, point)) continue;
            const float distance = std::sqrt(dot3(sub3(point, muzzlePoint), sub3(point, muzzlePoint)));
            if (distance <= image->targetingDist) continue;
            if (maxRange >= 0.0f && distance > maxRange) continue;
            if (dot3(norm3(sub3(point, muzzlePoint)), muzzleVector) < cosSeekAngle) continue;
            addPotential(engine.objectKey(object), true, sTag);
        }
    // Choose best from potentialTargets...
    float maxDp = -2.0f;
    ShapeBase* best = nullptr;
    GameBase* bestBeacon = nullptr;
    Point3F bestPosition{0, 0, 0};
    for (auto it = potentialTargets.begin(); it != potentialTargets.end();) {
        auto* gameBase = EngineObjects::get<GameBase>(it->key);
        if (!it->isTarget) {
            auto* target = dynamic_cast<ShapeBase*>(gameBase);
            if (!target || it->tag != sTag || target->heat < image->minSeekHeat) {
                it = potentialTargets.erase(it);
                continue;
            }
            if (it->numTicks * PlayerPrediction::TickSec >= (2.0f - target->heat) * image->seekTime) {
                const Point3F centerBox = boxCenter(*target);
                SimContainer::RayInfo info;
                if (SimContainer::castRay(muzzlePoint, centerBox, losMask, info, {script, target->script})) {
                    // it's occluded...
                    it = potentialTargets.erase(it);
                    continue;
                }
                const float dp = dot3(norm3(sub3(centerBox, muzzlePoint)), muzzleVector);
                if (dp > maxDp) {
                    maxDp = dp;
                    best = target;
                }
            }
        } else {
            Point3F point;
            if (!gameBase || it->tag != sTag || !beaconPoint(*gameBase, point)) {
                it = potentialTargets.erase(it);
                continue;
            }
            if (it->numTicks > 8) {
                // (the shipped comparison is against the shapes' best, maxDp)
                const float dp = dot3(norm3(sub3(point, muzzlePoint)), muzzleVector);
                if (dp > maxDp) {
                    bestBeacon = gameBase;
                    bestPosition = point;
                }
            }
        }
        ++it;
    }
    if (best) {
        if (lockedTargetId() != ScriptEngine::instance().objectId(best->script)) setLockedTarget(best);
    } else if (bestBeacon) {
        setLockedTargetPosition(bestPosition);
    } else {
        setLockedTarget(nullptr);
    }
}

void ShapeBase::setCameraFov(float fov) {
    cameraFov = std::clamp(fov, dataFloat("cameraMinFov", 5.0f), dataFloat("cameraMaxFov", 120.0f));
}

void ShapeBase::setLockedTarget(ShapeBase* target) {
    const ShapeBaseImageData* image = getMountedImage(0);
    const bool targetAudio = image && image->useTargetAudio;
    auto* current = lockTarget.empty() ? nullptr : EngineObjects::get<ShapeBase>(lockTarget);
    if (target) {
        if (current && targetAudio) current->decLockCount();
        lockTarget = ScriptEngine::instance().objectKey(target->script);
        lockMode = LockObject;
        if (targetAudio) target->incLockCount();
    } else {
        if (current && targetAudio) current->decLockCount();
        lockTarget.clear();
        lockMode = NotLocked;
    }
}

void ShapeBase::setLockedTargetPosition(const Point3F& position) {
    lockTarget.clear();
    lockPosition = position;
    lockMode = LockPosition;
}

int ShapeBase::lockedTargetId() const {
    auto* target = lockTarget.empty() ? nullptr : EngineObjects::get<ShapeBase>(lockTarget);
    return target && target->script ? ScriptEngine::instance().objectId(target->script) : 0;
}
