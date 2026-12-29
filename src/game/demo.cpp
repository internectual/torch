#include "core/t2_version.h"
#include <set>
#include <filesystem>
#include <fstream>
#include <chrono>
#include "game/demo.h"
#include "net/remote_command.h"
#include "net/v12_datablocks.h"
#include "net/v12_registry.h"
#include "net/v12_ghosts.h"
#include "core/console.h"
#include "core/config.h"
#include "core/timer.h"
#include "game/mission_discovery.h"
#include "game/observer_parity.h"
#include "game/ghost_parity.h"
#include "game/hud_clock.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <algorithm>
#include <memory>

// Log prefix for the reader's free helpers, which have no parser at hand:
// "Net" while a live connection's packet is decoded, "Demo" otherwise.
static thread_local const char* t_logTag = "Demo";
namespace {
struct LogTagScope {
    const char* saved;
    explicit LogTagScope(const char* tag) : saved(t_logTag) { t_logTag = tag; }
    ~LogTagScope() { t_logTag = saved; }
};
}
#include <sstream>
#include <zlib.h>

namespace {
// A live parse owns the string-span tape. Delegate the trace to the V12
// sub-reader used by datablocks as well as to DemoParser's bitstream.
struct ActiveStringTrace {
    const BitStream* reader = nullptr;
    std::vector<V12BitStream::StringSpan>* output = nullptr;
};
thread_local ActiveStringTrace activeStringTrace;
struct ScopedStringTrace {
    ActiveStringTrace previous = activeStringTrace;
    ScopedStringTrace(const BitStream& reader, std::vector<V12BitStream::StringSpan>* output) {
        activeStringTrace = {&reader, output};
    }
    ~ScopedStringTrace() { activeStringTrace = previous; }
};
} // namespace

// Pending explosion events from projectile ghost parsers
std::vector<DemoParser::PendingExplosion> DemoParser::s_pendingExplosions;
std::vector<DemoPendingBlowUp> DemoParser::s_pendingBlowUps;
float DemoParser::s_packetTime = 0.0f;

// The QuatF of a Torque yaw about +Z (MatrixF::set(EulerF(0, 0, yaw)),
// which turns forward +Y toward +X), as torqueQuaternionToYUp reads it.
static Vec4 torqueYawQuaternion(float yaw) {
    const float half = yaw * 0.5f;
    return {0, 0, sinf(half), cosf(half)};
}

static std::string stripDemoColorCodes(const std::string& value) {
    std::string result;
    result.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 1 < value.size() && value[i + 1] == 'c') {
            i += (i + 2 < value.size()) ? 2 : 1;
            continue;
        }
        result.push_back(value[i]);
    }
    return result;
}

void DemoParser::extractMissionInfo() {
    initialBlock.missionDisplayName.clear();
    initialBlock.missionTypeDisplayName.clear();
    initialBlock.gameClassName.clear();
    initialBlock.serverDisplayName.clear();
    initialBlock.modName.clear();
    initialBlock.recorderName.clear();
    initialBlock.recorderClientId = -1;
    initialBlock.recordingDate.clear();

    for (size_t i = 0; i < initialBlock.demoValues.size(); ++i) {
        std::vector<std::string> fields;
        std::stringstream row(initialBlock.demoValues[i]);
        std::string field;
        while (std::getline(row, field, '\t')) fields.push_back(field);
        if (fields.size() >= 3 && fields[1].size() >= 4 &&
            fields[1].compare(fields[1].size() - 4, 4, "Game") == 0)
            initialBlock.gameClassName = fields[1];

        if (initialBlock.demoValues[i] != "readplayerinfo" || i + 1 >= initialBlock.demoValues.size())
            continue;
        const std::string& value = initialBlock.demoValues[++i];
        fields.clear();
        std::stringstream info(value);
        while (std::getline(info, field, '\t')) fields.push_back(field);
        if (fields.empty()) continue;
        if (fields[0] == "1") {
            if (fields.size() > 1) initialBlock.recorderClientId = std::atoi(fields[1].c_str());
            if (fields.size() > 2) initialBlock.recorderName = stripDemoColorCodes(fields[2]);
        } else if (fields[0] == "2") {
            if (fields.size() > 1) initialBlock.serverDisplayName = fields[1];
            if (fields.size() > 3) initialBlock.recordingDate = fields[3];
            if (fields.size() > 4) initialBlock.missionDisplayName = fields[4];
        } else if (fields[0] == "3") {
            if (fields.size() > 1) initialBlock.modName = fields[1];
            if (fields.size() > 2) initialBlock.missionTypeDisplayName = fields[2];
        }
    }
}

// ═══════════════════════════════════════════════════════════════
// Huffman processor
// ═══════════════════════════════════════════════════════════════
static const int CSM_CHAR_FREQS[256] = {
    0,0,0,0,0,0,0,0,0,329,21,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    2809,68,0,27,0,58,3,62,4,7,0,0,15,65,554,3,
    394,404,189,117,30,51,27,15,34,32,80,1,142,3,142,39,
    0,144,125,44,122,275,70,135,61,127,8,12,113,246,122,36,
    185,1,149,309,335,12,11,14,54,151,0,0,2,0,0,211,
    0,2090,344,736,993,2872,701,605,646,1552,328,305,1240,735,1533,1713,
    562,3,1775,1149,1469,979,407,553,59,279,31,0,0,0,68,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};

BitStream::HuffNode BitStream::s_huffNodes[512]{};
BitStream::HuffLeaf BitStream::s_huffLeaves[256]{};
int BitStream::s_huffNodeCount = 0;
bool BitStream::s_huffBuilt = false;

void BitStream::buildHuffmanTables() {
    if (s_huffBuilt) return;
    s_huffBuilt = true;
    s_huffNodeCount = 1;

    for (int i = 0; i < 256; i++) {
        int pop = CSM_CHAR_FREQS[i] + 1;
        if ((i >= '0' && i <= '9') || (i >= 'A' && i <= 'Z') || (i >= 'a' && i <= 'z'))
            pop += 1;
        s_huffLeaves[i] = {pop, i, 0, 0};
    }

    struct Wrap { int nodeIdx; int leafIdx; bool isNode; };
    Wrap wraps[512];
    int wrapCount = 256;
    for (int i = 0; i < 256; i++)
        wraps[i] = {-1, i, false};

    auto wrapPop = [&](const Wrap& w) {
        return w.isNode ? s_huffNodes[w.nodeIdx].pop : s_huffLeaves[w.leafIdx].pop;
    };

    while (wrapCount > 1) {
        int min1 = 0x7FFFFFFF, min2 = 0x7FFFFFFF;
        int idx1 = -1, idx2 = -1;
        for (int i = 0; i < wrapCount; i++) {
            int p = wrapPop(wraps[i]);
            if (p < min1) { min2 = min1; idx2 = idx1; min1 = p; idx1 = i; }
            else if (p < min2) { min2 = p; idx2 = i; }
        }
        HuffNode node;
        node.pop = wrapPop(wraps[idx1]) + wrapPop(wraps[idx2]);
        node.index0 = wraps[idx1].isNode ? wraps[idx1].nodeIdx : -(wraps[idx1].leafIdx + 1);
        node.index1 = wraps[idx2].isNode ? wraps[idx2].nodeIdx : -(wraps[idx2].leafIdx + 1);
        int nodeIdx = s_huffNodeCount++;
        s_huffNodes[nodeIdx] = node;

        int mergeIdx = idx1 < idx2 ? idx1 : idx2;
        int nukeIdx = idx1 > idx2 ? idx1 : idx2;
        wraps[mergeIdx] = {nodeIdx, -1, true};
        if (nukeIdx != wrapCount - 1)
            wraps[nukeIdx] = wraps[wrapCount - 1];
        wrapCount--;
    }

    s_huffNodes[0] = wraps[0].isNode ? s_huffNodes[wraps[0].nodeIdx] : HuffNode{0,0,0};

    struct StackFrame { int code, nodeIdx, depth; };
    StackFrame stack[256];
    int sp = 0;
    stack[sp++] = {0, 0, 0};
    while (sp > 0) {
        StackFrame f = stack[--sp];
        if (f.nodeIdx < 0) {
            HuffLeaf& leaf = s_huffLeaves[-(f.nodeIdx + 1)];
            leaf.code = f.code;
            leaf.numBits = f.depth;
        } else {
            HuffNode& n = s_huffNodes[f.nodeIdx];
            stack[sp++] = {f.code | (1 << f.depth), n.index1, f.depth + 1};
            stack[sp++] = {f.code, n.index0, f.depth + 1};
        }
    }
}

std::string BitStream::readHuffBuffer() {
    buildHuffmanTables();
    if (readFlag()) {
        int len = readInt(8);
        std::string r; r.reserve(len);
        for (int i = 0; i < len; i++) {
            int idx = 0;
            while (true) {
                if (idx >= 0) {
                    bool f = readFlag();
                    idx = f ? s_huffNodes[idx].index1 : s_huffNodes[idx].index0;
                } else {
                    r += (char)s_huffLeaves[-(idx + 1)].symbol;
                    break;
                }
            }
        }
        return r;
    } else {
        int len = readInt(8);
        std::string r; r.reserve(len);
        for (int i = 0; i < len; i++) r += (char)readU8();
        return r;
    }
}

// ═══════════════════════════════════════════════════════════════
// BitStream
// ═══════════════════════════════════════════════════════════════
BitStream::BitStream(const uint8_t* d, size_t sz, size_t bitOff)
    : data(d), dataLen(sz), bitNum((int)bitOff), maxReadBitNum((int)(sz * 8)), error(false) {}

bool BitStream::readFlag() {
    if (bitNum >= maxReadBitNum) { error = true; return false; }
    bool ret = (data[bitNum >> 3] & (1 << (bitNum & 7))) != 0;
    bitNum++;
    return ret;
}

int BitStream::readInt(int bitCount) {
    if (bitCount <= 0 || bitCount > 32) { error = true; return 0; }
    if (bitNum + bitCount > maxReadBitNum) { error = true; return 0; }
    int startByte = bitNum >> 3;
    int downShift = bitNum & 7;
    bitNum += bitCount;
    uint64_t val = 0;
    int bytesNeeded = (bitCount + downShift + 7) >> 3;
    for (int i = 0; i < bytesNeeded && (startByte + i) < (int)dataLen; i++)
        val |= (uint64_t)data[startByte + i] << (i * 8);
    val >>= downShift;
    if (bitCount < 32) val &= (1u << bitCount) - 1;
    return (int)(uint32_t)val;
}

int BitStream::readSignedInt(int bitCount) {
    if (bitCount < 1 || bitCount > 32) { error = true; return 0; }
    bool neg = readFlag();
    int mag = readInt(bitCount - 1);
    return neg ? -mag : mag;
}

float BitStream::readFloat(int bitCount) {
    if (bitCount < 1 || bitCount > 31) { error = true; return 0.0f; }
    return (float)readInt(bitCount) / (float)((1u << bitCount) - 1u);
}

float BitStream::readSignedFloat(int bitCount) {
    if (bitCount < 1 || bitCount > 31) { error = true; return 0.0f; }
    return ((float)readInt(bitCount) * 2.0f) / (float)((1u << bitCount) - 1u) - 1.0f;
}

int BitStream::readRangedU32(int rangeStart, int rangeEnd) {
    if (rangeEnd < rangeStart) { error = true; return rangeStart; }
    // getBinLog2(getNextPow2(size)) bits; a single-value range reads none.
    // The engine does not validate the value, so neither does the stream.
    const unsigned rangeSize = (unsigned)(rangeEnd - rangeStart) + 1u;
    int bits = 0;
    while (bits < 31 && (1u << bits) < rangeSize) bits++;
    const int value = (bits > 0 ? readInt(bits) : 0) + rangeStart;
    return std::min(value, rangeEnd);
}

uint8_t BitStream::readU8() { return (uint8_t)readInt(8); }
uint16_t BitStream::readU16() { return (uint16_t)readInt(16); }
uint32_t BitStream::readU32() { return (uint32_t)readInt(32); }
int32_t  BitStream::readS32() { return (int32_t)readU32(); }

    float BitStream::readF32() {
        if (bitNum + 32 > maxReadBitNum) { error = true; return 0; }
        int startByte = bitNum >> 3, downShift = bitNum & 7;
        bitNum += 32;
        uint8_t u8[4];
        if (downShift == 0) {
            u8[0] = data[startByte]; u8[1] = data[startByte+1];
            u8[2] = data[startByte+2]; u8[3] = data[startByte+3];
        } else {
            int upShift = 8 - downShift;
            for (int i = 0; i < 4; i++) {
                uint8_t cb = data[startByte + i];
                uint8_t nb = (startByte + i + 1 < (int)dataLen) ? data[startByte + i + 1] : 0;
                u8[i] = (uint8_t)(((cb >> downShift) | (nb << upShift)) & 0xff);
            }
        }
        float val; memcpy(&val, u8, 4); return val;
    }

bool BitStream::readBool() { return readU8() != 0; }
Vec3 BitStream::readPoint3F() { Vec3 v; v.x=readF32(); v.y=readF32(); v.z=readF32(); return v; }

Vec3 BitStream::readNormalVector(int bitCount) {
    float phi = readSignedFloat(bitCount + 1) * (float)M_PI;
    float theta = readSignedFloat(bitCount) * (float)(M_PI / 2.0);
    Vec3 v;
    v.x = sinf(phi) * cosf(theta);
    v.y = cosf(phi) * cosf(theta);
    v.z = sinf(theta);
    return v;
}

Vec3 BitStream::readCompressedPoint(const Vec3& cp, float scale) {
    if (!std::isfinite(scale) || scale <= 0.0f) { error = true; return cp; }
    int type = readInt(2);
    if (type == 3) return readPoint3F();
    static const int bitCounts[] = {16, 18, 20};
    int bits = bitCounts[type];
    Vec3 v;
    v.x = cp.x + (float)readSignedInt(bits) * scale;
    v.y = cp.y + (float)readSignedInt(bits) * scale;
    v.z = cp.z + (float)readSignedInt(bits) * scale;
    return v;
}

BitStream::AffineTransform BitStream::readAffineTransform(const Vec3&) {
    // BitStream::writeAffineTransform: mathWrite(Point3F), then the quaternion.
    AffineTransform at;
    at.position = readPoint3F();
    float qx=readF32(), qy=readF32(), qz=readF32();
    float qw = sqrtf(fmaxf(0, 1.0f - (qx*qx + qy*qy + qz*qz)));
    if (readFlag()) qw = -qw;
    at.rotation = {qx, qy, qz, qw};
    return at;
}

std::string BitStream::readString() {
    const auto start = static_cast<size_t>(getCurPos());
    // BitStream::readString: with the string buffer enabled, the prefix flag
    // is always present, including for the first string after enabling it.
    if (stringBufferEnabled && readFlag()) {
        int offset = readInt(8);
        stringBuffer = stringBuffer.substr(0, offset) + readHuffBuffer();
    } else {
        stringBuffer = readHuffBuffer();
    }
    if (stringTrace && !isError())
        stringTrace->push_back({start, static_cast<size_t>(getCurPos()), stringBuffer});
    return stringBuffer;
}

std::string BitStream::readRawString() {
    // Raw string format: U8 length + raw bytes (used in v24834)
    int len = readInt(8);
    if (len < 0 || len > 256 || isError()) return "";
    std::string r;
    r.resize(len);
    for (int i = 0; i < len; i++)
        r[i] = (char)readU8();
    return r;
}

std::string BitStream::unpackNetString() {
    int code = readInt(2);
    switch (code) {
        case 0: return ""; // null
        case 1: return readString(); // Huffman
        case 2: { // tagged string ref
            int tag = readInt(tagBits());
            return "\\x01" + std::to_string(tag);
        }
        case 3: { // integer
            bool neg = readFlag();
            int num;
            if (readFlag()) num = readInt(7);       // small
            else if (readFlag()) num = readInt(15); // medium
            else num = readInt(31);                 // large
            if (neg) num = -num;
            char buf[32];
            snprintf(buf, sizeof(buf), "%d", num);
            return buf;
        }
        default: return "";
    }
}

int* BitStream::readMatrixF(Vec3* outPos) {
    static float elements[16];
    for (int i = 0; i < 16; i++) elements[i] = readF32();
    // Torque MatrixF is row-major: the translation is column 3.
    if (outPos) { outPos->x = elements[3]; outPos->y = elements[7]; outPos->z = elements[11]; }
    return (int*)elements;
}

// ─── Read/discard a T2 Move from the bitstream ─────────────────
static PlayerPrediction::Move readMove(BitStream& bs) {
    // Move::unpack, then Move::unclamp.
    const uint32_t pyaw = bs.readFlag() ? (uint32_t)bs.readInt(16) : 0;
    const uint32_t ppitch = bs.readFlag() ? (uint32_t)bs.readInt(16) : 0;
    const uint32_t proll = bs.readFlag() ? (uint32_t)bs.readInt(16) : 0;
    const int px = bs.readInt(6), py = bs.readInt(6), pz = bs.readInt(6);
    const bool freeLook = bs.readFlag();
    bool triggers[6]{};
    for (int i = 0; i < T2Demo::MaxTriggerKeys; i++) {
        const bool trigger = bs.readFlag();
        if (i < 6) triggers[i] = trigger;
    }
    return PlayerPrediction::unclampMove(px, py, pz, pyaw, ppitch, proll, freeLook, triggers);
}

// ═══════════════════════════════════════════════════════════════
// GhostTracker
// ═══════════════════════════════════════════════════════════════
bool GhostTracker::hasGhost(int index) const { return ghosts.find(index) != ghosts.end(); }
const GhostEntry* GhostTracker::getGhost(int index) const {
    auto it = ghosts.find(index); return it != ghosts.end() ? &it->second : nullptr;
}
GhostEntry* GhostTracker::getMutableGhost(int index) {
    auto it = ghosts.find(index); return it != ghosts.end() ? &it->second : nullptr;
}
void GhostTracker::createGhost(int index, int classId, const std::string& cn) {
    const char* registeredName = (index >= 0 && classId >= 0)
        ? V12::ghostClassName((size_t)classId) : nullptr;
    if (index >= T2Demo::MaxGhostCount || index < 0 || classId < 0 || classId >= 128) {
        Console::instance().printf(LogLevel::Error,
            "%s: rejecting invalid ghost index/class (%d/%d)", t_logTag, index, classId);
        return;
    }
    GhostEntry e;
    e.lifetime = nextLifetime++;
    e.classId = classId;
    e.className = registeredName ? registeredName :
        (cn.empty() ? "Class" + std::to_string(classId) : cn);
    // Stock Vehicle ghosts start at zero and only change on an authored
    // EnergyMask. A spectator commonly never receives one. The Player's
    // separate energy field and default are unchanged.
    if (ObserverParity::isVehicleClass(e.className)) e.energy = 0.0f;
    ghosts[index] = e;
}
void GhostTracker::deleteGhost(int index) {
    ghosts.erase(index);
    // A parent can leave scope without sending a separate dismount mask.
    // Do not attach its riders to a future ghost that reuses the index.
    for (auto& [id, rider] : ghosts) {
        if (rider.mountObject != index) continue;
        rider.liveDismountRevision = rider.liveActionRevision;
        rider.liveNextContactProbe = 0.0f;
        rider.liveLastContact = -1.0f;
        rider.moveAnimValid = false;
        rider.animLastIndex = rider.animPrevIndex = -1;
        rider.mountObject = -1;
        rider.mountNode = 0;
        rider.hasRendered = false;
        rider.hasRenderModel = false;
    }
}
void GhostTracker::clear() { ghosts.clear(); }
int GhostTracker::size() const { return (int)ghosts.size(); }
std::vector<int> GhostTracker::getAllIndices() const {
    std::vector<int> r;
    r.reserve(ghosts.size());
    for (const auto& [k, v] : ghosts) r.push_back(k);
    // Ghost IDs are the native presentation order for observer targets and
    // player lists. Do not expose unordered_map iteration order to callers.
    std::sort(r.begin(), r.end());
    return r;
}

// ═══════════════════════════════════════════════════════════════
// DemoParser
// ═══════════════════════════════════════════════════════════════
DemoParser::DemoParser() {}
DemoParser::~DemoParser() {
    if (ownsBuffer && buf) free((void*)buf);
    if (decompressed) free(decompressed);
}

bool DemoParser::loadFile(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t* b = (uint8_t*)malloc(sz);
    if (!b) { fclose(f); return false; }
    size_t readBytes = fread(b, 1, sz, f); fclose(f);
    if ((long)readBytes != sz) { free(b); Console::instance().printf(LogLevel::Error, "Demo: short read %s", path); return false; }
    bool ok = loadData(b, (size_t)sz);
    free(b);
    return ok;
}

bool DemoParser::loadData(const uint8_t* data, size_t size) {
    uint8_t* b = (uint8_t*)malloc(size);
    if (!b) return false;
    memcpy(b, data, size);
    bool ok = load(b, size);
    if (ownsBuffer) free((void*)buf);
    buf = b; bufSize = size; ownsBuffer = true;
    return ok;
}

// ─── Header ──────────────────────────────────────────────────
void DemoParser::readHeader() {
    if (offset + 1 > bufSize) return;
    int strLen = buf[offset++];
    if (offset + strLen > bufSize) return;
    header.identString.assign((const char*)buf + offset, strLen);
    offset += strLen;
    auto r32 = [&]() -> uint32_t {
        if (offset + 4 > bufSize) return 0;
        uint32_t v = (uint32_t)buf[offset]|((uint32_t)buf[offset+1]<<8)|((uint32_t)buf[offset+2]<<16)|((uint32_t)buf[offset+3]<<24);
        offset += 4; return v;
    };
    header.protocolVersion = r32();
    header.demoLengthMs = r32();
    header.initialBlockSize = r32();
}

// ─── Initial Block Sub-Readers ───
QueuedMove DemoParser::readQueuedMove(BitStream& bs) {
    QueuedMove move{};
    move.pyaw = bs.readFlag() ? (uint32_t)bs.readInt(16) : 0;
    move.ppitch = bs.readFlag() ? (uint32_t)bs.readInt(16) : 0;
    move.proll = bs.readFlag() ? (uint32_t)bs.readInt(16) : 0;
    move.px = (uint32_t)bs.readInt(6);
    move.py = (uint32_t)bs.readInt(6);
    move.pz = (uint32_t)bs.readInt(6);
    move.freeLook = bs.readFlag();
    for (bool& trigger : move.trigger) trigger = bs.readFlag();
    return move;
}

std::vector<std::string> DemoParser::readDemoValues(BitStream& bs) {
    std::vector<std::string> values;
    while (bs.readFlag()) values.push_back(bs.readString());
    return values;
}

// Use the 25034 decoder registry internally. Values returned by these readers
// are semantic class identifiers, not raw IDs from the old recording.
static int readDemoEventClass(BitStream& bs) {
    int id = bs.readInt(T2Demo::NetEventClassBitSize);
    if (bs.legacy24834()) {
        if (id > 24) bs.fail();
        if (id >= 5) ++id; // 25034 added GravityEvent
    }
    return id + T2Demo::NetEventClassFirst;
}

static int readDemoGhostClass(BitStream& bs) {
    int id = bs.readInt(T2Demo::NetObjectClassBitSize);
    if (bs.legacy24834()) {
        if (id == 51 || id > 53) { // the retired WaterTest has no decoder
            bs.fail();
            return -1;
        }
        if (id > 51) --id;
    }
    return id + T2Demo::NetObjectClassFirst;
}

static int mapLegacyDemoDataBlock(int id) {
    switch (id) {
    case 128: case 129: case 130: case 132: case 133: case 135: return id;
    case 137: case 138: case 139: case 140: case 141: case 142: case 143:
    case 144: case 145: case 146: case 148: case 149: case 150: case 151:
    case 152: case 153: case 154: case 155: return id - 1;
    case 158: case 159: case 160: case 161: case 162: case 164: case 165: case 166:
    case 167: case 169: case 170: case 171: case 172: case 173: case 174:
    case 175: case 176: case 177: case 178: case 179: case 180: case 181:
    case 182: case 183: return id - 3;
    case 185: return 181;
    default: return -1;
    }
}

void DemoParser::readTaggedStrings(BitStream& bs) {
    if (bs.legacy24834()) {
        while (bs.readFlag()) {
            const int id = bs.readU16();
            if (!initialBlock.taggedStrings.emplace(id, bs.readString()).second) {
                bs.fail();
                break;
            }
        }
        return;
    }
    for (int id = 0; id < T2Demo::TaggedStringCount && !bs.isError(); ++id)
        if (bs.readFlag())
            initialBlock.taggedStrings[id] = bs.readString();
}

void DemoParser::readComplexTargetManager(BitStream& bs) {
    initialDefaultSensorColor_ = bs.readU32();
    for (int group = 0; group < 32; group++)
        for (int tg = 0; tg < 32; tg++)
            if (bs.readFlag()) initialSensorGroupColors_[{group, uint32_t(1) << tg}] = bs.readU32();
    for (int i = 0; i < 512; i++) {
        if (!bs.readFlag()) continue;
        TargetEntry te;
        te.targetId = i;
        if (bs.readFlag()) te.sensorData = bs.readF32();
        if (bs.readFlag()) te.voiceMapData = bs.readF32();
        auto readTargetName = [&]() -> std::string {
            if (!bs.readFlag()) return {};
            if (!bs.legacy24834()) return bs.readString();
            const auto tag = initialBlock.taggedStrings.find(bs.readU16());
            return tag != initialBlock.taggedStrings.end() ? tag->second : std::string{};
        };
        te.name = readTargetName();
        te.skin = readTargetName();
        te.skinPref = readTargetName();
        te.voice = readTargetName();
        te.typeDescription = readTargetName();
        te.sensorGroup = bs.readInt(5);
        te.targetData = bs.readInt(9);
        if (i >= 32 && bs.readFlag()) te.dataBlockRef = bs.readInt(11);
        te.damageLevel = bs.readFloat(7);
        initialBlock.targetEntries.push_back(te);
        DemoTargetState& target = initialTargets_[i];
        target.name = te.name;
        target.skin = te.skin;
        target.skinPref = te.skinPref;
        target.type = te.typeDescription;
        target.sensorGroup = te.sensorGroup;
        target.renderFlags = te.targetData;
        target.hasRenderFlags = true;
        target.dataBlockId = std::max(0, te.dataBlockRef);
    }
}

void DemoParser::readSimpleTargetManager(BitStream& bs) {
    bs.readU8(); bs.readU32(); bs.readU32(); bs.readU32(); bs.readU32();
}

void DemoParser::readConnectionProtocol(BitStream& bs) {
    for (int i = 0; i < 32; i++)
        initialBlock.connectionState.lastSeqRecvdAtSend[i] = bs.readU32();
    initialBlock.connectionState.lastSeqRecvd = bs.readU32();
    initialBlock.connectionState.highestAckedSeq = bs.readU32();
    initialBlock.connectionState.lastSendSeq = bs.readU32();
    initialBlock.connectionState.ackMask = bs.readU32();
    initialBlock.connectionState.connectSequence = bs.readU32();
    initialBlock.connectionState.lastRecvAckAck = bs.readU32();
    initialBlock.connectionState.connectionEstablished = bs.readBool();
}

std::vector<PathManagerEntry> DemoParser::readPathManager(BitStream& bs) {
    std::vector<PathManagerEntry> entries;
    int entryCount = (int)bs.readU32();
    for (int i = 0; i < entryCount; i++) {
        PathManagerEntry e;
        e.entryId = bs.readU32();
        int recCount = (int)bs.readU32();
        for (int j = 0; j < recCount; j++) {
            PathManagerRecord r;
            r.field0 = bs.readU32();
            r.field1 = bs.readU32();
            r.field2 = bs.readU32();
            r.auxField = bs.readU32();
            e.records.push_back(r);
        }
        entries.push_back(e);
    }
    return entries;
}

static bool readGhostClassData(BitStream& bs, int classId, bool isInitial,
                               const Vec3& cp, GhostEntry* entry);

// GameBase::onTargetInfoChanged: the ghost shows its target's current info;
// a slot with none (freed, or not sent yet) leaves it blank.
void DemoParser::seedDemoSensorGroup(const GhostEntry* control) {
    if (clientSensorGroupKnown_ || !control || control->className != "Player") return;
    const auto target = targets_.find(control->targetId);
    if (target == targets_.end() || !target->second.isClient() || target->second.sensorGroup < 0) return;
    clientSensorGroup_ = target->second.sensorGroup;
    clientSensorGroupKnown_ = true;
}

int DemoParser::commanderSensorGroup(int controlGhostIndex) const {
    if (live_ || clientSensorGroupKnown_) return clientSensorGroup_;
    const GhostEntry* control = ghostTracker.getGhost(controlGhostIndex);
    if (!control || control->className != "Player") return clientSensorGroup_;
    const auto target = targets_.find(control->targetId);
    if (target == targets_.end() || !target->second.isClient() ||
        target->second.sensorGroup < 0 || target->second.sensorGroup >= 32)
        return clientSensorGroup_;
    return target->second.sensorGroup;
}

void DemoParser::applyTarget(GhostEntry& ghost) const {
    static const DemoTargetState none;
    auto it = ghost.targetId >= 0 ? targets_.find(ghost.targetId) : targets_.end();
    const DemoTargetState& target = it == targets_.end() ? none : it->second;
    ghost.playerName = target.name;
    ghost.skinName = target.skin;
    ghost.targetType = target.type;
    if (target.sensorGroup >= 0) ghost.sensorGroup = target.sensorGroup;
    ghost.targetRenderFlags = target.hasRenderFlags ? target.renderFlags : 0;
    // A client target whose type has not arrived yet: its Player ghost
    // still marks it as the carrier's, not a flag.
    ghost.isFlag = target.isFlag() && !ObserverParity::isPlayerClass(ghost.className);
    ghost.flagTeamId = ghost.isFlag ? target.sensorGroup : 0;
    if (ghost.isFlag) ghost.teamId = target.sensorGroup;
}

void DemoParser::targetChanged(int targetId) {
    for (int index : ghostTracker.getAllIndices()) {
        GhostEntry* ghost = ghostTracker.getMutableGhost(index);
        if (ghost && ghost->targetId == targetId) applyTarget(*ghost);
    }
    syncTargetPlayer(targetId);
}

static std::optional<int> rosterNumber(std::string_view text) {
    if (text.empty()) return {};
    int value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) return {};
    return value;
}

static std::string rosterName(std::string_view value) {
    if (value.starts_with("\x01") || value.starts_with("\\x01")) return {};
    std::string name;
    for (unsigned char c : value) {
        if (name.size() == 63) break;
        if (c >= 32 && c != 127 && c != '<' && c != '>' && c != '&')
            name.push_back(static_cast<char>(c));
    }
    return name;
}

static int rosterTarget(std::string_view text) {
    const int target = rosterNumber(text).value_or(-1);
    return target >= 32 && target < 512 ? target : -1;
}

// Retain client-ID rows when the target is freed or its slot is reused.
// Target metadata is a fallback for recordings without a complete roster.
void DemoParser::syncTargetPlayer(int targetId) {
    auto inferred = std::find_if(playerInfo_.begin(), playerInfo_.end(),
        [&](const auto& player) { return player.clientId < 0 && player.targetId == targetId; });
    auto it = targets_.find(targetId);
    if (it != targets_.end()) {
        const auto& target = it->second;
        if (target.pendingType >= 0 || (target.isClient() && target.pendingName >= 0)) return;
        const auto name = rosterName(target.name);
        if (target.isClient() && !name.empty()) {
            auto confirmed = std::find_if(playerInfo_.begin(), playerInfo_.end(), [&](const auto& player) {
                return player.clientId >= 0 && player.targetId == targetId && player.name == name;
            });
            if (confirmed != playerInfo_.end()) {
                confirmed->skin = target.skin;
                if (inferred != playerInfo_.end()) playerInfo_.erase(inferred);
                return;
            }
            // Keep unmatched candidates only for recordings without a saved
            // client roster; never present a stale/reused slot as a second row.
            if (std::none_of(playerInfo_.begin(), playerInfo_.end(),
                             [](const auto& player) { return player.clientId >= 0; })) {
                if (inferred == playerInfo_.end()) {
                    playerInfo_.emplace_back();
                    inferred = playerInfo_.end() - 1;
                    inferred->targetId = targetId;
                }
                inferred->name = name;
                inferred->skin = target.skin;
                if (target.sensorGroup >= 0) inferred->teamId = target.sensorGroup;
                return;
            }
        }
    }
    if (inferred != playerInfo_.end()) playerInfo_.erase(inferred);
}

int DemoParser::scopedPlayerGhost(const PlayerInfo& player, int preferredGhost) const {
    if (player.teamId == 0 || player.name.empty()) return -1;
    // Some 25034 captures kept old client target IDs in the saved PlayerList;
    // the TargetManager's IDs belong to the current map. Use a unique full
    // name if the slot differs, never the unmatched numeric slot by itself.
    const bool uniqueName = std::count_if(playerInfo_.begin(), playerInfo_.end(),
        [&](const auto& row) { return row.name == player.name; }) == 1;
    int result = -1;
    int priority = -1;
    for (int index : ghostTracker.getAllIndices()) {
        const auto* ghost = ghostTracker.getGhost(index);
        if (!ghost || !ObserverParity::isPlayerClass(ghost->className) ||
            !ObserverParity::isReadySpectatableTarget(ghost->className, ghost->damageState, ghost->hasPosition) ||
            rosterName(ghost->playerName) != player.name) continue;
        const bool sameTarget = player.targetId >= 32 && ghost->targetId == player.targetId;
        if (!sameTarget && !uniqueName) continue;
        const int rank = (sameTarget ? 2 : 0) + (index == preferredGhost ? 1 : 0);
        if (rank > priority || (rank == priority && index < result)) {
            priority = rank;
            result = index;
        }
    }
    return result;
}

void DemoParser::applyRecordedRosterCommand(const std::vector<std::string>& args) {
    if (args.size() < 4 || args[0] != "ServerMessage") return;
    const auto& command = args[1];
    if (command == "SetLineHud") {
        // Match stock CTF player rows, never parse arbitrary score GUI markup.
        constexpr std::string_view row =
            "<tab:20,320>\t<spush>%5<clip:200>%1</clip><rmargin:260><just:right>%2<spop>"
            "<rmargin:560><just:left>\t%6<clip:200>%3</clip><just:right>%4";
        constexpr std::string_view observerRow =
            "<tab:20,320>\t<spush>%5<clip:200><a:gamelink\t%7>%1</a></clip>"
            "<rmargin:260><just:right>%2<spop><rmargin:560><just:left>\t%6<clip:200>"
            "<a:gamelink\t%8>%3</a></clip><just:right>%4";
        if (args.size() < 6 || args[3] != "scoreScreen" || !rosterNumber(args[4]) ||
            (args[5] != row && args[5] != observerRow)) return;
        for (int team = 1; team <= 2; ++team) {
            const size_t index = 6 + 2 * (team - 1);
            if (args.size() <= index + 1) continue;
            const auto name = rosterName(args[index]);
            if (name.empty()) continue;
            const auto score = rosterNumber(args[index + 1]);
            if (!score) continue;
            DemoPlayerInfo* match = nullptr;
            for (auto& player : playerInfo_) {
                if (player.teamId != team || player.name != name) continue;
                if (match) { match = nullptr; break; }
                match = &player;
            }
            if (match) match->score = score;
        }
        return;
    }
    const size_t idIndex = command == "MsgPlayerScore" ? 3 :
                           command == "MsgClientJoinTeam" || command == "MsgClientNameChanged" ? 5 : 4;
    if (args.size() <= idIndex) return;
    const auto id = rosterNumber(args[idIndex]);
    if (!id || *id <= 0) return;
    auto player = std::find_if(playerInfo_.begin(), playerInfo_.end(),
        [&](const auto& row) { return row.clientId == *id; });
    if (command == "MsgClientJoin") {
        auto name = rosterName(args[3]);
        if (name.empty() || player != playerInfo_.end() || playerInfo_.size() >= 128) return;
        DemoPlayerInfo added;
        added.clientId = *id;
        added.name = std::move(name);
        added.teamId = 0;
        if (args.size() > 5) added.targetId = rosterTarget(args[5]);
        std::erase_if(playerInfo_, [&](const auto& row) {
            return row.clientId < 0 && row.targetId == added.targetId && row.name == added.name;
        });
        playerInfo_.push_back(std::move(added));
        syncTargetPlayer(playerInfo_.back().targetId);
    } else if (player != playerInfo_.end()) {
        if (command == "MsgClientDrop") playerInfo_.erase(player);
        else if (command == "MsgClientJoinTeam" && args.size() >= 7) {
            if (auto team = rosterNumber(args[6]); team && *team >= 0 && *team <= 31)
                player->teamId = *team;
        } else if (command == "MsgClientNameChanged") {
            auto name = rosterName(args[4]);
            if (!name.empty()) player->name = std::move(name);
        } else if (command == "MsgPlayerScore" && args.size() >= 5) {
            if (auto score = rosterNumber(args[4])) player->score = score;
            if (args.size() >= 6) player->ping = rosterNumber(args[5]).value_or(player->ping);
            if (args.size() >= 7) player->packetLoss = rosterNumber(args[6]).value_or(player->packetLoss);
        }
    }
}

void DemoParser::readEventStartBlock(BitStream& bs) {
    initialBlock.nextRecvEventSeq = bs.readU32();
    while (bs.readFlag() && !bs.isError()) {
        NetEventInfo ev{};
        ev.classId = readDemoEventClass(bs);
        ev.guaranteed = true;
        ev.dataBitsStart = bs.getCurPos();
        const bool decoded = readEventPayload(bs, ev, Vec3{}, false);
        ev.dataBitsEnd = bs.getCurPos();
        initialBlock.initialEvents.push_back(ev);
        if (!decoded) {
            // Without a decoder the payload length is unknown; the rest of the
            // start block cannot be read reliably.
            Console::instance().printf(LogLevel::Error,
                "%s: unsupported start-block event class=%d at bit=%d", logTag(),
                ev.classId, ev.dataBitsStart);
            bs.fail();
            break;
        }
    }
}

bool DemoParser::readGhostStartBlock(BitStream& bs, bool useIBTracker) {
    if (bs.getRemainingBits() < 32) return false;
    initialBlock.ghostingSequence = bs.readU32();
    int created = 0;
    int lastGhostIndex = -1;
    int lastGhostClass = -1;
    while (bs.readFlag() && !bs.isError()) {
        GhostUpdate gu{};
        gu.index = bs.readInt(T2Demo::GhostIdBitSize);
        gu.classId = readDemoGhostClass(bs);
        lastGhostIndex = gu.index;
        lastGhostClass = gu.classId;
        std::string cn;
        if (const char* name = V12::ghostClassName((size_t)gu.classId)) cn = name;
        else
            cn = "Class" + std::to_string(gu.classId);
        GhostTracker& tracker = useIBTracker ? ibGhostTracker : ghostTracker;
        tracker.createGhost(gu.index, gu.classId, cn);
        GhostEntry* entry = tracker.getMutableGhost(gu.index);
        if (!entry) return false;
        gu.type = GhostUpdate::Create;
        gu.updateBitsStart = bs.getCurPos();
        if (!readGhostClassData(bs, gu.classId, true, Vec3{}, entry)) {
            Console::instance().printf(LogLevel::Error,
                "%s: unsupported initial ghost class %d (%s)", logTag(),
                gu.classId, cn.c_str());
            return false;
        }
        gu.updateBitsEnd = bs.getCurPos();
        initialBlock.initialGhosts.push_back(gu);
        created++;
    }
    if (bs.isError()) {
        Console::instance().printf(LogLevel::Error,
            "%s: ghost loop exhausted at bit %d after %d ghosts (last %d/%d)", logTag(),
            bs.getCurPos(), created, lastGhostIndex, lastGhostClass);
        return false;
    }

    Console::instance().printf(LogLevel::Debug, "GhostStartBlock: %d ghosts created, seq=%u, ctrlIdx=%d",
        created, initialBlock.ghostingSequence, -1);
    return true;
}

static bool readInitialControlPacket(BitStream& bs, const GhostEntry& ghost,
                                     float& viewYaw, float& viewPitch, Vec3& compressionPoint) {
    if (ghost.classId != 4 && ghost.classId != 25) {
        Console::instance().printf(LogLevel::Error,
            "%s: initial control packet parser missing for class %d (%s)", t_logTag,
            ghost.classId, ghost.className.c_str());
        return false;
    }

    bs.readF32(); // energy level
    bs.readF32(); // recharge rate
    if (ghost.classId == 4) {
        const Vec3 position = bs.readPoint3F();
        viewPitch = bs.readF32(); // rotation X
        viewYaw = bs.readF32(); // rotation Z
        const int mode = bs.readInt(3);
        if (mode == 3 || mode == 4) {
            bs.readF32();
            bs.readF32();
            bs.readF32();
            if (mode == 3) {
                bs.readFlag();
                bs.readInt(T2Demo::GhostIdBitSize);
            } else {
                bs.readCompressedPoint(compressionPoint);
            }
        }
        compressionPoint = position;
    } else {
        // Player::readPacketData after ShapeBase::readPacketData.
        bs.readInt(3); // action state
        if (bs.readFlag()) bs.readInt(7); // recover ticks
        if (bs.readFlag()) bs.readInt(7); // jump delay
        if (bs.readFlag()) {
            compressionPoint = bs.readPoint3F();
            bs.readPoint3F(); // velocity
            bs.readInt(4); // jump surface last contact
        }
        viewPitch = bs.readF32(); // head X
        bs.readF32(); // head Z
        viewYaw = bs.readF32(); // rotation Z

        if (bs.readFlag()) {
            const int pilotedIndex = bs.readInt(T2Demo::GhostIdBitSize);
            // A Player can recursively delegate to its piloted Vehicle. The
            // initial stream must consume that virtual readPacketData too.
            if (pilotedIndex >= 0) {
                bs.readF32(); // vehicle energy level
                bs.readF32(); // vehicle recharge rate
                bs.readF32(); // steering X
                bs.readF32(); // steering Y
                const Vec3 vehiclePosition = bs.readPoint3F();
                bs.readF32(); bs.readF32(); bs.readF32(); bs.readF32(); // orientation
                bs.readPoint3F(); // linear momentum
                bs.readPoint3F(); // angular momentum
                bs.readFlag(); // disable move
                bs.readFlag(); // frozen
                compressionPoint = vehiclePosition;
            }
        }
        bs.readFlag(); // disable move
        bs.readFlag(); // pilot
    }
    return !bs.isError();
}

bool DemoParser::readSimDataBlockEvent(BitStream& bs) {
    // SimDataBlockEvent::pack writes its own process flag (clear when the
    // client already has this modified key) before the object metadata.
    if (!bs.readFlag()) return !bs.isError();

    DataBlockHeader header{};
    header.objectId = (uint32_t)bs.readInt(T2Demo::SimDBEventObjectIdBits);
    header.classId = (uint32_t)bs.readInt(T2Demo::SimDBEventClassIdBits) + T2Demo::DataBlockClassFirst;
    if (bs.legacy24834()) {
        const int mapped = mapLegacyDemoDataBlock(header.classId);
        if (mapped < 0) {
            Console::instance().printf(LogLevel::Error,
                "%s: unverified 24834 datablock class %u", logTag(), header.classId);
            return false;
        }
        header.classId = static_cast<uint32_t>(mapped);
    }
    header.index = (uint32_t)bs.readInt(T2Demo::SimDBEventIndexBits);
    header.total = (uint32_t)bs.readInt(T2Demo::SimDBEventTotalBits);
    header.dataBitsStart = bs.getCurPos();

    if (bs.isError()) return false;
    if (onSimDataBlock) onSimDataBlock(header.index, header.total);

    // packData reads from the packet's stream, string buffer included.
    V12::DecodedDataBlock decoded;
    V12BitStream payload(bs.getBuffer(), bs.getBufferSize(),
                         (size_t)header.dataBitsStart);
    payload.restoreStringBuffer(bs.stringBufferOn(), bs.stringBufferContents());
    if (activeStringTrace.reader == &bs) payload.setStringTrace(activeStringTrace.output);
    if (!V12::readDataBlockPayload(payload, header.classId, &decoded, bs.legacy24834()) || payload.failed()) {
        const char* className = V12::dataBlockClassName(header.classId - T2Demo::DataBlockClassFirst);
        Console::instance().printf(LogLevel::Error,
            "%s: unsupported or malformed datablock class %u %s", logTag(),
            header.classId, className ? className : "");
        return false;
    }

    const size_t consumed = payload.position() - (size_t)header.dataBitsStart;
    if (consumed > (size_t)bs.getRemainingBits()) return false;
    bs.setCurPos(header.dataBitsStart + (int)consumed);
    bs.restoreStringBuffer(payload.stringBufferOn(), payload.stringBufferContents());
    initialBlock.dataBlockHeaders.push_back(header);
    ParsedDataBlock parsed;
    parsed.classId = header.classId;
    parsed.decoded = decoded;
    if (const char* name = V12::dataBlockClassName(header.classId - T2Demo::DataBlockClassFirst))
        parsed.className = name;
    parsed.objectId = header.objectId;
    if (!decoded.shapeFile.empty()) {
        parsed.data["shapeFile"] = decoded.shapeFile;
        initialBlock.datablockWeaponShapes[header.objectId] = decoded.shapeFile;
    }
    if (!decoded.debrisShape.empty()) parsed.data["debrisShape"] = decoded.debrisShape;
    if (!decoded.cmdCategory.empty()) parsed.data["cmdCategory"] = decoded.cmdCategory;
    const std::string parsedClass = parsed.className;
    initialBlock.dataBlocks[header.objectId] = std::move(parsed);
    // An AudioProfile only references its AudioDescription, which carries the volume, looping,
    // positional flag and distances. Resolve it in whichever order the two arrive; without this
    // every profile plays as flat full-volume audio however far away its source is.
    auto copyDescription = [](V12::DecodedDataBlock& profile, const V12::DecodedDataBlock& description) {
        profile.audioVolume = description.audioVolume;
        profile.audioLooping = description.audioLooping;
        profile.audioLoopCount = description.audioLoopCount;
        profile.audioMinLoopGapMs = description.audioMinLoopGapMs;
        profile.audioMaxLoopGapMs = description.audioMaxLoopGapMs;
        profile.audioIs3D = description.audioIs3D;
        profile.audioMinDistance = description.audioMinDistance;
        profile.audioMaxDistance = description.audioMaxDistance;
    };
    if (parsedClass == "AudioProfile" && decoded.audioDescriptionRef != 0) {
        auto description = initialBlock.dataBlocks.find(decoded.audioDescriptionRef);
        if (description != initialBlock.dataBlocks.end())
            copyDescription(initialBlock.dataBlocks[header.objectId].decoded, description->second.decoded);
    } else if (parsedClass == "AudioDescription") {
        for (auto& [id, block] : initialBlock.dataBlocks)
            if (block.className == "AudioProfile" && block.decoded.audioDescriptionRef == header.objectId)
                copyDescription(block.decoded, decoded);
    }
    return !bs.isError();
}

bool DemoParser::readDataBlocks(BitStream& bs) {
    int count = 0;
    while (bs.readFlag()) {
        if (++count > 4096) {
            Console::instance().printf(LogLevel::Error,
                "%s: too many initial datablocks", logTag());
            return false;
        }
        // The outer flag is the event list entry.
        if (!readSimDataBlockEvent(bs)) return false;
    }

    initialBlock.dataBlockCount = count;
    Console::instance().printf(LogLevel::Debug,
        "DataBlocks: %d decoded", initialBlock.dataBlockCount);
    return !bs.isError();
}

// Forward declaration
static bool readGhostClassData(BitStream& bs, int classId, bool isInitial, const Vec3& cp, GhostEntry* entry);

const std::string& DemoParser::getPlayerNameForSkin(const std::string& skin) const {
    static std::string empty;
    auto it = skinToPlayer_.find(skin);
    return it != skinToPlayer_.end() ? it->second : empty;
}

bool DemoParser::readInitialBlock(const uint8_t* data, size_t size, uint32_t protocolVersion) {
    LogTagScope logTagScope(logTag());
    BitStream bs(data, size);
    bs.setLegacy24834(protocolVersion == T2Demo::Legacy24834Tag);
    auto fail = [&](const char* stage) {
        Console::instance().printf(LogLevel::Error,
            "%s: initial block parse failed at %s (bit %d/%d)", logTag(),
            stage, bs.getCurPos(), bs.getMaxPos());
        return false;
    };
    // Tribes 2's build-25034 GameConnection reader starts with the tagged
    // string table and a separate datablock count. This is not the generic
    // Torque3D start-block order.
    readTaggedStrings(bs);
    const uint32_t expectedDataBlocks = bs.readU32();
    Console::instance().printf(LogLevel::Debug,
        "%s: initial tagged strings=%zu expected datablocks=%u bit=%d", logTag(),
        initialBlock.taggedStrings.size(), expectedDataBlocks, bs.getCurPos());
    if (expectedDataBlocks > 4096) return fail("datablock count");
    if (!readDataBlocks(bs)) return fail("datablocks");
    if ((uint32_t)initialBlock.dataBlockCount != expectedDataBlocks) {
        Console::instance().printf(LogLevel::Warn,
            "%s: datablock count header=%u entries=%d", logTag(),
            expectedDataBlocks, initialBlock.dataBlockCount);
    }

    initialBlock.firstPerson = bs.readU8() != 0;
    initialBlock.connectionFields.clear();
    for (int i = 0; i < 6; ++i) initialBlock.connectionFields.push_back(bs.readU32());
    initialBlock.stateArray.clear();
    for (int i = 0; i < 16; ++i) initialBlock.stateArray.push_back(bs.readU32());

    // A packed move is at least 3 + 18 + 1 + 6 = 28 bits.
    const uint32_t moveCount = bs.readU32();
    if ((uint64_t)moveCount * 28 > (uint64_t)bs.getRemainingBits())
        return fail("move count");
    initialBlock.queuedMoves.clear();
    for (uint32_t i = 0; i < moveCount; ++i)
        initialBlock.queuedMoves.push_back(readQueuedMove(bs));
    {
        std::vector<PlayerPrediction::Move> queued;
        for (const QueuedMove& m : initialBlock.queuedMoves)
            queued.push_back(PlayerPrediction::unclampMove((int)m.px, (int)m.py, (int)m.pz, m.pyaw, m.ppitch,
                                                            m.proll, m.freeLook, m.trigger));
        moveQueue_.reset(initialBlock.connectionFields[4], std::move(queued));
    }
    initialBlock.demoValues = readDemoValues(bs);
    extractMissionInfo();
    readComplexTargetManager(bs);
    if (bs.isError()) return fail("target manager");

    readConnectionProtocol(bs);
    initialBlock.roundTripTime = bs.readF32();
    initialBlock.packetLoss = bs.readF32();
    if (bs.legacy24834()) {
        const uint32_t paths = bs.readU32();
        if (paths > static_cast<uint32_t>(bs.getRemainingBits() / 64)) return fail("path count");
        for (uint32_t path = 0; path < paths; ++path) {
            bs.readU32(); // path ID
            const uint32_t records = bs.readU32();
            if (records > static_cast<uint32_t>(bs.getRemainingBits() / 128)) return fail("path record count");
            bs.skipBits(static_cast<int>(records * 128));
        }
        // The start block holds a second NetConnection string table, with
        // alternating runs of present strings and empty slots. None are the
        // TargetManager tags already read above.
        constexpr uint32_t slots = 65535;
        for (uint32_t pos = 0; pos < slots;) {
            const uint32_t present = bs.readU32();
            if (bs.isError() || present > slots - pos ||
                present > static_cast<uint32_t>(bs.getRemainingBits() / 9))
                return fail("legacy network string table");
            for (uint32_t n = 0; n < present; ++n) bs.readString();
            pos += present;
            if (pos == slots) break;
            const uint32_t absent = bs.readU32();
            if (bs.isError() || !absent || absent > slots - pos)
                return fail("legacy network string table");
            pos += absent;
        }
    } else {
        readPathManager(bs);
    }
    initialBlock.notifyCount = bs.readU32();
    readEventStartBlock(bs);
    if (!readGhostStartBlock(bs, true) || bs.isError())
        return fail("events or ghosts");

    initialBlock.controlObjectGhostIndex = bs.readS32();
    // 24834 records the control ghost index, not a copy of its control packet.
    if (initialBlock.controlObjectGhostIndex >= 0 && !bs.legacy24834()) {
        const GhostEntry* control = ibGhostTracker.getGhost(
            initialBlock.controlObjectGhostIndex);
        if (!control || !readInitialControlPacket(bs, *control, initialBlock.controlYaw,
                                                  initialBlock.controlPitch,
                                                  initialBlock.initialCompressionPoint))
            return fail("control object");
        initialBlock.hasControlRotation = true;
    }
    initialBlock.missionName = bs.readString();
    initialBlock.missionCRC = bs.readU32();
    readSimpleTargetManager(bs);
    readSimpleTargetManager(bs);
    if (bs.legacy24834() && (bs.getRemainingBits() < 8 || bs.getRemainingBits() > 15 ||
                             initialBlock.missionName.empty()))
        return fail("legacy mission tail");
    return bs.isError() ? fail("mission tail") : true;
}

// 24834 adds a millisecond timestamp before each otherwise-compatible block.
static bool unpackLegacyDemoBlocks(uint8_t* data, size_t& size, uint32_t duration,
                                   std::vector<uint32_t>& timestamps) {
    uint32_t lastTime = 0;
    size_t write = 0;
    for (size_t read = 0; read < size;) {
        if (size - read < 6) return false;
        const uint32_t time = uint32_t(data[read]) | (uint32_t(data[read + 1]) << 8) |
            (uint32_t(data[read + 2]) << 16) | (uint32_t(data[read + 3]) << 24);
        const unsigned word = data[read + 4] | (unsigned(data[read + 5]) << 8);
        const unsigned type = word >> 12, payload = word & 0xfff;
        if (time < lastTime || (duration && time > duration) || payload > size - read - 6)
            return false;
        switch (type) {
        case T2Demo::BlockTypePacket: if (!payload) return false; break;
        case T2Demo::BlockTypeSendPacket: if (payload != 0) return false; break;
        case T2Demo::BlockTypeMove: if (payload != 64) return false; break;
        case T2Demo::BlockTypeInfo: if (payload != 8) return false; break;
        default: return false;
        }
        lastTime = time;
        timestamps.push_back(time);
        memmove(data + write, data + read + 4, payload + 2);
        write += payload + 2;
        read += payload + 6;
    }
    size = write;
    return write != 0;
}

// ─── Block stream ────────────────────────────────────────────
bool DemoParser::load(const uint8_t* buffer, size_t size) {
    if (decompressed) {
        free(decompressed);
        decompressed = nullptr;
    }
    header = {};
    initialBlock = {};
    initialClockAnchor_.reset();
    clockAnchor_.reset();
    commandHud_ = {};
    ibGhostTracker.clear();
    ghostTracker.clear();
    playerInfo_.clear();
    initialTaggedStrings_.clear();
    initialPlayerInfo_.clear();
    skinToPlayer_.clear();
    targets_.clear();
    targetVisible_.fill(0);
    initialTargets_.clear();
    sensorGroupColors_.clear();
    initialSensorGroupColors_.clear();
    defaultSensorColor_ = initialDefaultSensorColor_ = 0xff0000ffu;
    clientSensorGroup_ = initialClientSensorGroup_ = 0;
    clientSensorGroupKnown_ = initialClientSensorGroupKnown_ = false;
    missionChanges_.clear();
    missionCrcChanges_.clear();
    eventLog_.clear();
    decompressedSize = 0;
    moveTicksBefore_.clear();
    legacyBlockTimesMs_.clear();
    packetsParsed = 0;
    parseFault_.clear();
    packetsDroppedAfterFault_ = 0;
    s_pendingExplosions.clear();
    s_pendingBlowUps.clear();
    buf = buffer; bufSize = size; offset = 0; ownsBuffer = false;
    decompressed = nullptr; decompressedSize = 0;

    readHeader();
    if (header.identString != "Tribes2 Recording") {
        Console::instance().printf(LogLevel::Error,
            "Demo: unsupported recording signature '%s'", header.identString.c_str());
        return false;
    }
    // Playback chooses its wire layout from the file independently of the
    // active DSO/network/recording target.
    const bool legacy24834 = header.protocolVersion == T2Demo::Legacy24834Tag;
    if (!T2Demo::isPlaybackTag(header.protocolVersion, T2Version::demoTag())) {
        const char* from = T2Version::nameForDemoTag(header.protocolVersion);
        Console::instance().printf(LogLevel::Error,
            "Demo: unsupported protocol 0x%08X%s%s (targeting 0x%08X, build %u)",
            (unsigned)header.protocolVersion, *from ? " from build " : "", from,
            (unsigned)T2Version::demoTag(), (unsigned)T2Version::build());
        return false;
    }

    {
        const char* ver = T2Version::nameForDemoTag(header.protocolVersion);
        if (!*ver) ver = "unknown";
        Console::instance().printf(LogLevel::Debug, "Demo: protocol 0x%08X (v%s), %u bytes initial block",
            (unsigned)header.protocolVersion, ver, (unsigned)header.initialBlockSize);
    }

    if (offset + header.initialBlockSize > bufSize) {
        Console::instance().printf(LogLevel::Error,
            "Demo: initial block exceeds file size");
        return false;
    }
    if (!readInitialBlock(buf + offset, header.initialBlockSize, header.protocolVersion)) {
        Console::instance().printf(LogLevel::Error,
            "Demo: invalid native initial block");
        return false;
    }
    ghostTracker.clear();
    for (int index : ibGhostTracker.getAllIndices()) {
        const GhostEntry* source = ibGhostTracker.getGhost(index);
        if (!source) continue;
        ghostTracker.createGhost(index, source->classId, source->className);
        if (GhostEntry* target = ghostTracker.getMutableGhost(index))
            *target = *source;
    }
    offset += header.initialBlockSize;

    playerInfo_.clear();
    // recordings.cs PLAYERLIST is saved independently of ghost scope.
    // A missing target (including the observer sentinel) is not a missing
    // client. Keep the recorded identity, team and score as typed data.
    if (initialBlock.demoValues.size() >= 2) {
        size_t valueIndex = 2;
        const auto playerCount = rosterNumber(initialBlock.demoValues[1]);
        const bool countValid = playerCount && *playerCount >= 0 && *playerCount <= 128 &&
            static_cast<size_t>(*playerCount) <= initialBlock.demoValues.size() - valueIndex;
        if (!countValid) valueIndex = initialBlock.demoValues.size();
        for (int i = 0; countValid && i < *playerCount; ++i) {
            std::array<std::string_view, 16> fields;
            std::string_view row = initialBlock.demoValues[valueIndex++];
            bool complete = true;
            for (size_t j = 0; j < fields.size(); ++j) {
                const auto tab = row.find('\t');
                if ((tab == std::string_view::npos) != (j + 1 == fields.size())) {
                    complete = false;
                    break;
                }
                fields[j] = row.substr(0, tab);
                if (tab != std::string_view::npos) row.remove_prefix(tab + 1);
            }
            if (!complete) continue;
            const auto id = rosterNumber(fields[2]);
            const auto team = fields[4].empty() ? std::optional<int>{0} : rosterNumber(fields[4]);
            auto name = rosterName(fields[0]);
            if (!id || *id <= 0 || !team || *team < 0 || *team > 31 || name.empty() ||
                std::any_of(playerInfo_.begin(), playerInfo_.end(), [&](const auto& player) {
                    return player.clientId == *id;
                })) continue;
            DemoPlayerInfo player;
            player.clientId = *id;
            player.name = std::move(name);
            player.teamId = *team;
            player.targetId = rosterTarget(fields[3]);
            player.score = rosterNumber(fields[5]);
            player.ping = rosterNumber(fields[6]).value_or(0);
            player.packetLoss = rosterNumber(fields[7]).value_or(0);
            playerInfo_.push_back(std::move(player));
        }
        // recordings.cs getState order after PLAYERLIST: RETICLE, BACKPACK,
        // WEAPON, INVENTORY (then SCORE, CLOCK, CHAT, GRAVITY).
        const auto& values = initialBlock.demoValues;
        auto next = [&]() -> std::vector<std::string> {
            std::vector<std::string> fields;
            if (valueIndex >= values.size()) return fields;
            std::string field;
            std::stringstream row(values[valueIndex++]);
            while (std::getline(row, field, '\t')) fields.push_back(field);
            return fields;
        };
        auto field = [](const std::vector<std::string>& fields, size_t i) {
            return i < fields.size() ? fields[i] : std::string();
        };
        initialWeaponsHud_ = {};
        initialBackpackHud_ = {};
        initialInventoryHud_ = {};
        initialAmmoHud_ = {};
        // RETICLE: bitmap, visible, centre, ammo visible, ammo value, ...
        const auto reticle = next();
        if (!field(reticle, 4).empty()) initialAmmoHud_.count = atoi(field(reticle, 4).c_str());
        // BACKPACK: icon bitmap, frame visible, text, text visible, pack.
        const auto backpack = next();
        initialBackpackHud_.bitmap = field(backpack, 0);
        initialBackpackHud_.active = atoi(field(backpack, 1).c_str()) != 0;
        initialBackpackHud_.text = field(backpack, 2);
        // Field 4 is the script's pack-present boolean, not an item index.
        // WEAPON: visible, background, highlight, infinite, count, slots,
        // active; count rows of (name, bitmap); slot rows of (id, count).
        const auto weapons = next();
        if (weapons.size() >= 7) {
            initialWeaponsHud_.backgroundBitmap = weapons[1];
            initialWeaponsHud_.highlightBitmap = weapons[2];
            initialWeaponsHud_.infiniteAmmoBitmap = weapons[3];
            const int count = std::clamp(atoi(weapons[4].c_str()), 0, 64);
            const int slotCount = std::clamp(atoi(weapons[5].c_str()), 0, 64);
            initialWeaponsHud_.activeIndex = atoi(weapons[6].c_str());
            for (int i = 0; i < count; ++i) {
                const auto item = next();
                if (!field(item, 0).empty()) initialWeaponsHud_.itemNames[i] = field(item, 0);
                if (!field(item, 1).empty()) initialWeaponsHud_.bitmaps[i] = field(item, 1);
            }
            for (int i = 0; i < slotCount; ++i) {
                const auto slot = next();
                if (!field(slot, 0).empty()) {
                    const int slotIndex = atoi(slot[0].c_str());
                    initialWeaponsHud_.slots[slotIndex] = atoi(field(slot, 1).c_str());
                    initialWeaponsHud_.slotOrder.push_back(slotIndex);
                }
            }
        }
        // INVENTORY: the same header; count rows of (bitmap); slot rows.
        const auto inventory = next();
        if (inventory.size() >= 7) {
            initialInventoryHud_.backgroundBitmap = inventory[1];
            initialInventoryHud_.highlightBitmap = inventory[2];
            initialInventoryHud_.infiniteAmountBitmap = inventory[3];
            if (!inventory[6].empty()) initialInventoryHud_.activeIndex = atoi(inventory[6].c_str());
            const int count = std::clamp(atoi(inventory[4].c_str()), 0, 64);
            const int slotCount = std::clamp(atoi(inventory[5].c_str()), 0, 64);
            for (int i = 0; i < count; ++i) {
                const auto item = next();
                if (!field(item, 0).empty()) initialInventoryHud_.bitmaps[i] = field(item, 0);
            }
            for (int i = 0; i < slotCount; ++i) {
                const auto slot = next();
                if (!field(slot, 0).empty()) {
                    const int id = atoi(slot[0].c_str());
                    const int amount = atoi(field(slot, 1).c_str());
                    if (initialInventoryHud_.slots.try_emplace(id, amount).second)
                        initialInventoryHud_.slotOrder.push_back(id);
                }
            }
        }
        // SCORE is a counted variable-length group before the CLOCK row.
        const auto score = next();
        if (score.size() >= 3) {
            size_t count = 0;
            const auto& number = score[2];
            const auto [end, code] = std::from_chars(number.data(), number.data() + number.size(), count);
            if (code == std::errc{} && end == number.data() + number.size() &&
                count < values.size() - valueIndex) {
                valueIndex += count;
                const auto clock = next();
                if (clock.size() == 2 && clock[0] == "1")
                    initialClockAnchor_ = HudClock::recordedAnchor(0, clock[1], 1.0 / 60.0);
            }
        }
    }
    initialTaggedStrings_ = initialBlock.taggedStrings;
    resetHudState();
    // Start-block ghosts carry target ids; resolve them against the initial
    // TargetManager state.
    targets_ = initialTargets_;
    for (const auto& [id, _] : targets_) syncTargetPlayer(id);
    initialPlayerInfo_ = playerInfo_;
    targetVisible_.fill(0);
    sensorGroupColors_ = initialSensorGroupColors_;
    defaultSensorColor_ = initialDefaultSensorColor_;
    // Most recordings start after the recorder joined their team, so the
    // first SetSensorGroupEvent may not be in the recording. A controlled
    // Player with a recorded client target establishes the opening team.
    seedDemoSensorGroup(ibGhostTracker.getGhost(initialBlock.controlObjectGhostIndex));
    initialClientSensorGroup_ = clientSensorGroup_;
    initialClientSensorGroupKnown_ = clientSensorGroupKnown_;
    for (GhostTracker* tracker : {&ibGhostTracker, &ghostTracker}) {
        for (int index : tracker->getAllIndices())
            if (GhostEntry* ghost = tracker->getMutableGhost(index))
                if (ghost->targetId >= 0) applyTarget(*ghost);
    }

    // Decompress block stream (raw deflate)
    size_t compSize = bufSize - offset;
    if (compSize == 0) return false;
    constexpr size_t kMaxCompressedBlock = 128u * 1024u * 1024u;
    constexpr size_t kMaxDecompressedBlock = 512u * 1024u * 1024u;
    if (compSize > kMaxCompressedBlock) {
        Console::instance().printf(LogLevel::Error,
            "Demo: compressed block exceeds safety limit");
        return false;
    }

    z_stream strm{};
    strm.next_in = (Bytef*)(buf + offset);
    strm.avail_in = (uInt)compSize;
    int ret = inflateInit2(&strm, -15);
    if (ret != Z_OK) return false;

    if (compSize > kMaxDecompressedBlock / 4) return false;
    size_t outSize = std::max(compSize * 4, (size_t)262144);
    if (outSize > kMaxDecompressedBlock) outSize = kMaxDecompressedBlock;
    decompressed = (uint8_t*)malloc(outSize);
    if (!decompressed) {
        inflateEnd(&strm);
        return false;
    }
    strm.next_out = decompressed;
    strm.avail_out = (uInt)outSize;

    ret = inflate(&strm, Z_FINISH);
    if (legacy24834) {
        while (ret == Z_BUF_ERROR && strm.avail_out == 0 && outSize < kMaxDecompressedBlock) {
            const size_t nextSize = std::min(outSize * 2, kMaxDecompressedBlock);
            auto* next = static_cast<uint8_t*>(realloc(decompressed, nextSize));
            if (!next) break;
            decompressed = next;
            strm.next_out = decompressed + outSize;
            strm.avail_out = static_cast<uInt>(nextSize - outSize);
            outSize = nextSize;
            ret = inflate(&strm, Z_FINISH);
        }
        decompressedSize = strm.total_out;
        const bool correct = ret == Z_STREAM_END && strm.avail_in == 0;
        inflateEnd(&strm);
        if (!correct || !unpackLegacyDemoBlocks(decompressed, decompressedSize, header.demoLengthMs, legacyBlockTimesMs_)) {
            Console::instance().printf(LogLevel::Error, "Demo: malformed or unsupported 24834 timed block stream");
            free(decompressed);
            decompressed = nullptr;
            decompressedSize = 0;
            legacyBlockTimesMs_.clear();
            return false;
        }
    } else if (ret == Z_STREAM_ERROR || ret == Z_DATA_ERROR || ret == Z_MEM_ERROR) {
        inflateEnd(&strm);
        memset(&strm, 0, sizeof(strm));
        strm.next_in = (Bytef*)(buf + offset);
        strm.avail_in = (uInt)compSize;
        ret = inflateInit2(&strm, 15 + 32);
        if (ret != Z_OK) { free(decompressed); decompressed = nullptr; return false; }
        strm.next_out = decompressed;
        strm.avail_out = (uInt)outSize;
        if (inflate(&strm, Z_FINISH) != Z_STREAM_END) {
            free(decompressed); decompressed = nullptr;
            inflateEnd(&strm); return false;
        }
    }
    if (!legacy24834) {
        decompressedSize = strm.total_out;
        inflateEnd(&strm);
    }

    // Init packet parser state
    std::copy(std::begin(initialBlock.connectionState.lastSeqRecvdAtSend),
              std::end(initialBlock.connectionState.lastSeqRecvdAtSend),
              std::begin(lastSeqRecvdAtSend));
    lastSeqRecvd = initialBlock.connectionState.lastSeqRecvd;
    highestAckedSeq = initialBlock.connectionState.highestAckedSeq;
    lastSendSeq = initialBlock.connectionState.lastSendSeq;
    recvAckMask = initialBlock.connectionState.ackMask;
    connectSequence = initialBlock.connectionState.connectSequence;
    lastRecvAckAck = initialBlock.connectionState.lastRecvAckAck;
    connectionEstablished = initialBlock.connectionState.connectionEstablished;
    nextRecvEventSeq = initialBlock.nextRecvEventSeq;
    packetsParsed = 0;
    compressionPoint = initialBlock.initialCompressionPoint;
    blockStreamOffset = 0; blockCursor_ = 0; blockCount_ = -1;
    ghostResets_ = 0;

    scanMissionChanges();

    return true;
}

int DemoParser::getBlockCount() {
    if (blockCount_ >= 0) return blockCount_;
    if (!decompressed) { blockCount_ = 0; return 0; }
    int count = 0, off = 0;
    while (off + 2 <= (int)decompressedSize) {
        int sz = decompressed[off] | (decompressed[off+1] << 8);
        sz &= 0xfff;
        off += 2 + sz;
        if (off > (int)decompressedSize) break;
        count++;
    }
    blockCount_ = count;
    return count;
}

int DemoParser::getMoveBlockCount() const {
    if (!decompressed) return 0;
    int count = 0;
    int off = 0;
    while (off + 2 <= (int)decompressedSize) {
        const int header = decompressed[off] | (decompressed[off + 1] << 8);
        const int type = header >> 12;
        const int size = header & 0xfff;
        off += 2 + size;
        if (off > (int)decompressedSize) break;
        if (type == T2Demo::BlockTypeMove) count++;
    }
    return count;
}

float DemoParser::playbackCursorTime(int cursor) {
    if (legacyBlockTimesMs_.empty())
        return T2Demo::playbackBlockTime(cursor, getMoveTicksBefore());
    if (cursor <= 0) return 0.0f;
    const size_t index = std::min(static_cast<size_t>(cursor), legacyBlockTimesMs_.size()) - 1;
    return static_cast<float>(legacyBlockTimesMs_[index] / 1000.0);
}

float DemoParser::playbackEventTime(int index) {
    // Unlike the 25034 tick clock, the old timestamp belongs to the block
    // itself. Its boundary is just after the block is consumed.
    if (!legacyBlockTimesMs_.empty() && index >= 0)
        return playbackCursorTime(std::min(static_cast<size_t>(index) + 1, legacyBlockTimesMs_.size()));
    return playbackCursorTime(index);
}

int DemoParser::playbackCursorAt(float seconds) {
    if (legacyBlockTimesMs_.empty())
        return T2Demo::playbackTargetBlock(seconds, getMoveTicksBefore());
    if (!std::isfinite(seconds) || seconds < 0.0f) return 0;
    // Compare in seconds to the exact same float conversion used for seeks:
    // every tied block at the selected millisecond becomes eligible together.
    auto it = std::upper_bound(legacyBlockTimesMs_.begin(), legacyBlockTimesMs_.end(), seconds,
        [](float t, uint32_t ms) { return t < static_cast<float>(ms / 1000.0); });
    return static_cast<int>(it - legacyBlockTimesMs_.begin());
}

const std::vector<int>& DemoParser::getMoveTicksBefore() {
    if (!moveTicksBefore_.empty() || !decompressed) return moveTicksBefore_;
    moveTicksBefore_.push_back(0);
    int off = 0;
    while (off + 2 <= (int)decompressedSize) {
        const int header = decompressed[off] | (decompressed[off + 1] << 8);
        off += 2 + (header & 0xfff);
        if (off > (int)decompressedSize) break;
        moveTicksBefore_.push_back(moveTicksBefore_.back() +
            ((header >> 12) == T2Demo::BlockTypeMove ? 1 : 0));
    }
    return moveTicksBefore_;
}

void DemoParser::beginLiveStream(uint32_t sequence) {
    liveRecorder_ = {};
    liveRecordingNextEvent_ = 0;
    liveRecordingAhead_ = {};
    legacyBlockTimesMs_.clear();
    moveQueue_ = {};
    if (decompressed) free(decompressed);
    decompressed = nullptr;
    decompressedSize = 0;
    header = {};
    initialBlock = {};
    ibGhostTracker.clear();
    ghostTracker.clear();
    playerInfo_.clear();
    initialTaggedStrings_.clear();
    initialPlayerInfo_.clear();
    skinToPlayer_.clear();
    targets_.clear();
    targetVisible_.fill(0);
    initialTargets_.clear();
    sensorGroupColors_.clear();
    initialSensorGroupColors_.clear();
    defaultSensorColor_ = initialDefaultSensorColor_ = 0xff0000ffu;
    clientSensorGroup_ = initialClientSensorGroup_ = 0;
    clientSensorGroupKnown_ = initialClientSensorGroupKnown_ = false;
    missionChanges_.clear();
    missionCrcChanges_.clear();
    eventLog_.clear();
    packetsParsed = 0;
    parseFault_.clear();
    packetsDroppedAfterFault_ = 0;
    s_pendingExplosions.clear();
    s_pendingBlowUps.clear();
    blockStreamOffset = 0;
    blockCursor_ = 0;
    blockCount_ = 0;
    moveTicksBefore_.assign(1, 0);
    connectSequence = sequence;
    live_ = true;
}

void DemoParser::appendLiveBlock(int type, const uint8_t* data, size_t size) {
    if (!live_ || size > 0xfff) return;
    uint8_t* grown = (uint8_t*)realloc(decompressed, decompressedSize + 2 + size);
    if (!grown) return;
    decompressed = grown;
    const int header16 = (type << 12) | (int)size;
    decompressed[decompressedSize] = (uint8_t)(header16 & 0xff);
    decompressed[decompressedSize + 1] = (uint8_t)(header16 >> 8);
    if (size) memcpy(decompressed + decompressedSize + 2, data, size);
    decompressedSize += 2 + size;
    ++blockCount_;
    moveTicksBefore_.push_back(moveTicksBefore_.back() + (type == T2Demo::BlockTypeMove ? 1 : 0));
}

DemoBlock* DemoParser::nextBlock() {
    if (!decompressed || blockStreamOffset + 2 > (int)decompressedSize) return nullptr;
    int ts = decompressed[blockStreamOffset] | (decompressed[blockStreamOffset+1] << 8);
    int type = ts >> 12, size = ts & 0xfff;
    if (blockStreamOffset + 2 + size > (int)decompressedSize) return nullptr;

    DemoBlock* block = new DemoBlock;
    block->index = blockCursor_++;
    block->type = type;
    block->size = size;
    block->data.assign(decompressed + blockStreamOffset + 2,
                       decompressed + blockStreamOffset + 2 + size);
    blockStreamOffset += 2 + size;
    if (live_ && liveRecorder_.recording() && block->type == T2Demo::BlockTypeMove && size == 64) {
        std::array<uint8_t, 64> move;
        std::copy_n(block->data.begin(), move.size(), move.begin());
        const uint32_t id = uint32_t(move[48]) | uint32_t(move[49]) << 8 |
                            uint32_t(move[50]) << 16 | uint32_t(move[51]) << 24;
        liveRecorder_.liveMove(move, id);
    }
    return block;
}

void DemoParser::reset() {
    commandHud_ = {};
    blockStreamOffset = 0; blockCursor_ = 0; blockCount_ = -1;
    ghostResets_ = 0;
    compressionPoint = initialBlock.initialCompressionPoint;
    missionCrcChanges_.clear();
    initialBlock.taggedStrings = initialTaggedStrings_;
    playerInfo_ = initialPlayerInfo_;
    targets_ = initialTargets_;
    targetVisible_.fill(0);
    sensorGroupColors_ = initialSensorGroupColors_;
    defaultSensorColor_ = initialDefaultSensorColor_;
    clientSensorGroup_ = initialClientSensorGroup_;
    clientSensorGroupKnown_ = initialClientSensorGroupKnown_;
    currentMissionCrc_ = initialBlock.missionCRC;
    currentMission_ = missionChanges_.empty() ? "" : missionChanges_[0].second;
    nextChangeIdx_ = 0;
    eventLog_.clear();
    resetHudState();
    s_pendingExplosions.clear();
    s_pendingBlowUps.clear();
    ghostTracker.clear();
    for (int index : ibGhostTracker.getAllIndices()) {
        const GhostEntry* source = ibGhostTracker.getGhost(index);
        if (!source) continue;
        ghostTracker.createGhost(index, source->classId, source->className);
        if (GhostEntry* target = ghostTracker.getMutableGhost(index))
            *target = *source;
    }
    std::copy(std::begin(initialBlock.connectionState.lastSeqRecvdAtSend),
              std::end(initialBlock.connectionState.lastSeqRecvdAtSend),
              std::begin(lastSeqRecvdAtSend));
    lastSeqRecvd = initialBlock.connectionState.lastSeqRecvd;
    highestAckedSeq = initialBlock.connectionState.highestAckedSeq;
    lastSendSeq = initialBlock.connectionState.lastSendSeq;
    recvAckMask = initialBlock.connectionState.ackMask;
    connectSequence = initialBlock.connectionState.connectSequence;
    lastRecvAckAck = initialBlock.connectionState.lastRecvAckAck;
    connectionEstablished = initialBlock.connectionState.connectionEstablished;
    nextRecvEventSeq = initialBlock.nextRecvEventSeq;
    packetsParsed = 0;
    parseFault_.clear();
    packetsDroppedAfterFault_ = 0;
}

void DemoParser::resetMissionState() {
    // The new mission's ghosts are the connection's (EndGhosting cleared the
    // old ones); roster identity persists on the same connection.
    resetHudState();
    s_pendingExplosions.clear();
    s_pendingBlowUps.clear();
}

// Default client $BackpackHudData from scripts/hud.cs. The network
// command carries only the index, not the graphic.
static const char* retailBackpackBitmap(int index) {
    static constexpr const char* bitmaps[] = {
        "gui/hud_new_packammo", "gui/hud_new_packcloak", "gui/hud_new_packenergy",
        "gui/hud_new_packrepair", "gui/hud_new_packsatchel", "gui/hud_new_packshield",
        "gui/hud_new_packinventory", "gui/hud_new_packmotionsens", "gui/hud_new_packradar",
        "gui/hud_new_packturretout", "gui/hud_new_packturretin", "gui/hud_new_packsensjam",
        "gui/hud_new_packturret", "gui/hud_new_packturret", "gui/hud_new_packturret",
        "gui/hud_new_packturret", "gui/hud_new_packturret", "gui/hud_new_packturret",
        "gui/hud_satchel_unarmed", "gui/hud_new_packenergy"
    };
    return index >= 0 && index < (int)std::size(bitmaps) ? bitmaps[index] : "";
}
static const char* retailBackpackModeBitmap(const std::string& name) {
    if (name == "setsatchelarmed") return "gui/hud_satchel_armed";
    if (name == "setcloakiconon") return "gui/hud_new_packcloak_armed";
    if (name == "setcloakiconoff") return "gui/hud_new_packcloak";
    if (name == "setrepairpackiconon") return "gui/hud_new_packrepair_armed";
    if (name == "setrepairpackiconoff") return "gui/hud_new_packrepair";
    if (name == "setshieldiconon") return "gui/hud_new_packshield_armed";
    if (name == "setshieldiconoff") return "gui/hud_new_packshield";
    if (name == "setsenjamiconon") return "gui/hud_new_packsensjam_armed";
    if (name == "setsenjamiconoff") return "gui/hud_new_packsensjam";
    return nullptr;
}

void DemoParser::handleHudRemoteCommand(const std::string& funcName,
                                        const std::vector<std::string>& args) {
    std::string name = funcName;
    for (char& c : name) c = (char)std::tolower((unsigned char)c);
    if (name.rfind("clientcmd", 0) == 0) name.erase(0, 9);
    const bool includesFunction = !args.empty() && args[0] == funcName;
    auto arg = [&](size_t index) -> std::string {
        const size_t actual = index + (includesFunction ? 1 : 0);
        return actual < args.size() ? args[actual] : std::string();
    };
    const size_t count = args.size() - (includesFunction ? 1 : 0);
    auto has = [&](size_t required) { return count >= required; };
    auto number = [&](size_t index) { return atoi(arg(index).c_str()); };
    if (name == "setweaponshuditem" && has(3)) {
        const int slot = number(0);
        if (number(2) != 0) {
            if (!weaponsHud_.slots.count(slot)) weaponsHud_.slotOrder.push_back(slot);
            weaponsHud_.slots[slot] = number(1);
            if (has(4)) {
                const int inventorySlot = number(3);
                if (inventorySlot >= 0) weaponsHud_.inventorySlots[slot] = inventorySlot;
            }
            std::unordered_map<int, size_t> arrivalOrder;
            for (size_t i = 0; i < weaponsHud_.slotOrder.size(); ++i)
                arrivalOrder[weaponsHud_.slotOrder[i]] = i;
            std::stable_sort(weaponsHud_.slotOrder.begin(), weaponsHud_.slotOrder.end(),
                [&](int left, int right) {
                    const auto leftSlot = weaponsHud_.inventorySlots.find(left);
                    const auto rightSlot = weaponsHud_.inventorySlots.find(right);
                    const bool leftMapped = leftSlot != weaponsHud_.inventorySlots.end();
                    const bool rightMapped = rightSlot != weaponsHud_.inventorySlots.end();
                    if (leftMapped && rightMapped && leftSlot->second != rightSlot->second)
                        return leftSlot->second < rightSlot->second;
                    if (leftMapped != rightMapped) return leftMapped;
                    return arrivalOrder[left] < arrivalOrder[right];
                });
        } else {
            weaponsHud_.slots.erase(slot); // the item goes; its bitmap stays
            weaponsHud_.inventorySlots.erase(slot);
            weaponsHud_.slotOrder.erase(
                std::remove(weaponsHud_.slotOrder.begin(), weaponsHud_.slotOrder.end(), slot),
                weaponsHud_.slotOrder.end());
        }
    } else if (name == "setweaponshudammo" && has(2)) {
        const int slot = number(0);
        if (weaponsHud_.slots.find(slot) != weaponsHud_.slots.end())
            weaponsHud_.slots[slot] = number(1);
    } else if (name == "setweaponshudbitmap" && has(3)) {
        weaponsHud_.itemNames[number(0)] = arg(1);
        weaponsHud_.bitmaps[number(0)] = arg(2);
    } else if (name == "setweaponshudbackgroundbmp" && has(1)) {
        weaponsHud_.backgroundBitmap = arg(0);
    } else if (name == "setweaponshudhighlightbmp" && has(1)) {
        weaponsHud_.highlightBitmap = arg(0);
    } else if (name == "setweaponshudinfiniteammobmp" && has(1)) {
        weaponsHud_.infiniteAmmoBitmap = arg(0);
    } else if (name == "setweaponshudactive" && has(1)) {
        weaponsHud_.activeIndex = number(0);
    } else if (name == "setammohudcount" && has(1)) {
        ammoHud_.count = number(0);
    } else if (name == "setweaponshudclearall") {
        // HudWeapons::clearAll drops the carried items; the bitmaps were sent
        // once on connect and stay.
        weaponsHud_.slots.clear();
        weaponsHud_.inventorySlots.clear();
        weaponsHud_.slotOrder.clear();
        weaponsHud_.activeIndex = -1;
    } else if (name == "setinventoryhuditem" && has(3)) {
        const int slot = number(0);
        if (number(2) != 0) {
            if (inventoryHud_.slots.try_emplace(slot, number(1)).second)
                inventoryHud_.slotOrder.push_back(slot);
        } else if (inventoryHud_.slots.erase(slot)) {
            std::erase(inventoryHud_.slotOrder, slot);
            if (inventoryHud_.activeIndex == slot) inventoryHud_.activeIndex = -1;
        }
    } else if (name == "setinventoryhudamount" && has(2)) {
        const int slot = number(0);
        if (inventoryHud_.slots.find(slot) != inventoryHud_.slots.end())
            inventoryHud_.slots[slot] = number(1);
    } else if (name == "setinventoryhudbitmap" && has(3)) {
        inventoryHud_.bitmaps[number(0)] = arg(2);
    } else if (name == "setinventoryhudbackgroundbmp" && has(1)) {
        inventoryHud_.backgroundBitmap = arg(0);
    } else if (name == "setinventoryhudclearall") {
        // clientCmdSetInventoryHudClearAll: clear the items and the backpack.
        inventoryHud_.slots.clear();
        inventoryHud_.slotOrder.clear();
        inventoryHud_.activeIndex = -1;
        backpackHud_ = {};
    } else if (name == "setbackpackhuditem" && has(2)) {
        backpackHud_.packIndex = number(0);
        backpackHud_.active = number(1) != 0;
        backpackHud_.bitmap = backpackHud_.active ? retailBackpackBitmap(backpackHud_.packIndex) : "";
        if (!backpackHud_.active) backpackHud_.text.clear();
    } else if (name == "setbackpackhudbitmap" && has(1)) {
        backpackHud_.bitmap = arg(0);
    } else if (name == "updatepacktext" && has(1)) {
        backpackHud_.text = arg(0);
    } else if (const char* bitmap = retailBackpackModeBitmap(name)) {
        // Activating/deactivating a pack changes its icon, not its presence.
        backpackHud_.bitmap = bitmap;
    } else if (name == "setvweaponshudactive" && has(1)) {
        vehicleHud_.activeWeapon = number(0);
        if (has(2)) vehicleHud_.vehicleType = arg(1);
    } else if (name == "setvweaponshudclearall") {
        vehicleHud_.activeWeapon = -1;
    } else if (name == "showvehiclegauges" && has(2)) {
        vehicleHud_.vehicleType = arg(0);
        vehicleHud_.node = number(1);
        vehicleHud_.dashboardVisible = true;
    } else if (name == "hidevehiclegauges") {
        // The stock HUD hides gauges independently of the active vehicle
        // weapon, so do not discard the vehicle identity or selected weapon.
        vehicleHud_.dashboardVisible = false;
    }
}

void DemoParser::resetHudState() {
    clockAnchor_ = initialClockAnchor_;
    weaponsHud_ = initialWeaponsHud_;
    backpackHud_ = initialBackpackHud_;
    inventoryHud_ = initialInventoryHud_;
    vehicleHud_ = {};
    ammoHud_ = initialAmmoHud_;
}

DemoParserSnapshot DemoParser::captureSnapshot() const {
    DemoParserSnapshot snapshot;
    snapshot.blockStreamOffset = (size_t)std::max(0, blockStreamOffset);
    snapshot.blockCount = blockCount_;
    snapshot.blockCursor = blockCursor_;
    snapshot.ghostResets = ghostResets_;
    snapshot.ghostTracker = ghostTracker;
    snapshot.compressionPoint = compressionPoint;
    std::copy(std::begin(lastSeqRecvdAtSend), std::end(lastSeqRecvdAtSend),
              std::begin(snapshot.lastSeqRecvdAtSend));
    snapshot.lastSeqRecvd = lastSeqRecvd;
    snapshot.highestAckedSeq = highestAckedSeq;
    snapshot.lastSendSeq = lastSendSeq;
    snapshot.recvAckMask = recvAckMask;
    snapshot.connectSequence = connectSequence;
    snapshot.lastRecvAckAck = lastRecvAckAck;
    snapshot.connectionEstablished = connectionEstablished;
    snapshot.nextRecvEventSeq = nextRecvEventSeq;
    snapshot.packetsParsed = packetsParsed;
    snapshot.parseFault = parseFault_;
    snapshot.packetsDroppedAfterFault = packetsDroppedAfterFault_;
    snapshot.missionChanges = missionChanges_;
    snapshot.missionCrcChanges = missionCrcChanges_;
    snapshot.taggedStrings = initialBlock.taggedStrings;
    snapshot.currentMissionCrc = currentMissionCrc_;
    snapshot.currentMission = currentMission_;
    snapshot.nextChangeIdx = nextChangeIdx_;
    snapshot.eventLog = eventLog_;
    snapshot.commandHud = commandHud_;
    snapshot.clockAnchor = clockAnchor_;
    snapshot.playerInfo = playerInfo_;
    snapshot.skinToPlayer = skinToPlayer_;
    snapshot.targets = targets_;
    snapshot.targetVisible = targetVisible_;
    snapshot.clientSensorGroup = clientSensorGroup_;
    snapshot.clientSensorGroupKnown = clientSensorGroupKnown_;
    snapshot.defaultSensorColor = defaultSensorColor_;
    snapshot.sensorGroupColors = sensorGroupColors_;
    snapshot.weaponsHud = weaponsHud_;
    snapshot.backpackHud = backpackHud_;
    snapshot.inventoryHud = inventoryHud_;
    snapshot.vehicleHud = vehicleHud_;
    snapshot.ammoHud = ammoHud_;
    snapshot.pendingExplosions = s_pendingExplosions;
    snapshot.pendingBlowUps = s_pendingBlowUps;
    snapshot.moveQueue = moveQueue_;
    return snapshot;
}

bool DemoParser::restoreSnapshot(const DemoParserSnapshot& snapshot) {
    if (!decompressed || snapshot.blockStreamOffset > decompressedSize ||
        snapshot.blockCursor < 0 || snapshot.nextChangeIdx < 0 ||
        snapshot.nextChangeIdx > (int)snapshot.missionChanges.size() ||
        (snapshot.blockCount >= 0 && snapshot.blockCursor > snapshot.blockCount))
        return false;
    blockStreamOffset = (int)snapshot.blockStreamOffset;
    blockCount_ = snapshot.blockCount;
    blockCursor_ = snapshot.blockCursor;
    ghostResets_ = snapshot.ghostResets;
    ghostTracker = snapshot.ghostTracker;
    compressionPoint = snapshot.compressionPoint;
    std::copy(std::begin(snapshot.lastSeqRecvdAtSend), std::end(snapshot.lastSeqRecvdAtSend),
              std::begin(lastSeqRecvdAtSend));
    lastSeqRecvd = snapshot.lastSeqRecvd;
    highestAckedSeq = snapshot.highestAckedSeq;
    lastSendSeq = snapshot.lastSendSeq;
    recvAckMask = snapshot.recvAckMask;
    connectSequence = snapshot.connectSequence;
    lastRecvAckAck = snapshot.lastRecvAckAck;
    connectionEstablished = snapshot.connectionEstablished;
    nextRecvEventSeq = snapshot.nextRecvEventSeq;
    packetsParsed = snapshot.packetsParsed;
    parseFault_ = snapshot.parseFault;
    packetsDroppedAfterFault_ = snapshot.packetsDroppedAfterFault;
    missionChanges_ = snapshot.missionChanges;
    missionCrcChanges_ = snapshot.missionCrcChanges;
    initialBlock.taggedStrings = snapshot.taggedStrings;
    currentMissionCrc_ = snapshot.currentMissionCrc;
    currentMission_ = snapshot.currentMission;
    nextChangeIdx_ = snapshot.nextChangeIdx;
    eventLog_ = snapshot.eventLog;
    commandHud_ = snapshot.commandHud;
    clockAnchor_ = snapshot.clockAnchor;
    playerInfo_ = snapshot.playerInfo;
    skinToPlayer_ = snapshot.skinToPlayer;
    targets_ = snapshot.targets;
    targetVisible_ = snapshot.targetVisible;
    clientSensorGroup_ = snapshot.clientSensorGroup;
    clientSensorGroupKnown_ = snapshot.clientSensorGroupKnown;
    defaultSensorColor_ = snapshot.defaultSensorColor;
    sensorGroupColors_ = snapshot.sensorGroupColors;
    weaponsHud_ = snapshot.weaponsHud;
    backpackHud_ = snapshot.backpackHud;
    inventoryHud_ = snapshot.inventoryHud;
    vehicleHud_ = snapshot.vehicleHud;
    ammoHud_ = snapshot.ammoHud;
    s_pendingExplosions = snapshot.pendingExplosions;
    s_pendingBlowUps = snapshot.pendingBlowUps;
    moveQueue_ = snapshot.moveQueue;
    return true;
}

int DemoParser::processBlocks(int count) {
    int proc = 0;
    for (int i = 0; i < count; i++) {
        DemoBlock* b = nextBlock();
        if (!b) break;
        delete b; proc++;
    }
    return proc;
}

bool DemoParser::seekToBlock(int blockIndex) {
    if (!decompressed || blockIndex < 0) return false;
    if (blockIndex < blockCursor_) reset();
    while (blockCursor_ < blockIndex) {
        std::unique_ptr<DemoBlock> block(nextBlock());
        if (!block) return false;
        if (block->type == T2Demo::BlockTypeSendPacket) {
            onSendPacketTrigger();
        } else if (block->type == T2Demo::BlockTypePacket) {
            parsePacket(block->data.data(), block->data.size(), block->index);
        }
    }
    setCurrentBlock(blockIndex);
    return true;
}

bool DemoParser::parseFull(std::vector<DemoBlock>& out) {
    out.clear();
    reset();
    while (auto* b = nextBlock()) { out.push_back(*b); delete b; }
    return !out.empty();
}

// ─── Mission Change Tracking ────────────────────────────────
// Scan all blocks for .mis paths and record which block index each appears at.
// This handles cross-map-load demos.
// Extract base map name from a mission path (e.g. "Missions/Katabatic.mis" -> "Katabatic")
static std::string extractMapName(const std::string& missionPath) {
    return missionLoadPath(missionPath);
}

static bool sameMissionName(const std::string& left, const std::string& right) {
    return missionLower(left) == missionLower(right);
}

static bool isMissionPath(const std::string& value) {
    std::string path = value;
    for (char& c : path) {
        if (c == '\\') c = '/';
        c = (char)std::tolower((unsigned char)c);
    }
    if (path.rfind("missions/", 0) != 0 &&
        path.rfind("base/missions/", 0) != 0)
        return false;
    if (!path.ends_with(".mis") && !path.ends_with(".mispk")) return false;
    for (char c : value) {
        if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e)
            return false;
    }
    return true;
}

void DemoParser::scanMissionChanges() {
    missionChanges_.clear();
    missionCrcChanges_.clear();
    if (!decompressed) return;
    if (!initialBlock.missionName.empty()) {
        const std::string initial = extractMapName(initialBlock.missionName);
        if (!initial.empty()) missionChanges_.push_back({0, initial});
    }
    // Save state and reset to scan from start
    int savedOffset = blockStreamOffset;
    int savedCursor = blockCursor_;
    blockStreamOffset = 0;
    blockCursor_ = 0;
    while (true) {
        if (blockStreamOffset + 2 > (int)decompressedSize) break;
        int ts = decompressed[blockStreamOffset] | (decompressed[blockStreamOffset+1] << 8);
        int size = ts & 0xfff;
        if (blockStreamOffset + 2 + size > (int)decompressedSize) break;
        int bi = blockCursor_++;
        const uint8_t* d = decompressed + blockStreamOffset + 2;
        for (int j = 0; j + 4 <= size; j++) {
            if (d[j] == '.' && (d[j+1] == 'm' || d[j+1] == 'M') &&
                (d[j+2] == 'i' || d[j+2] == 'I') &&
                (d[j+3] == 's' || d[j+3] == 'S')) {
                int start = (int)j;
                while (start > 0 && d[start-1] != 0 &&
                       d[start-1] >= 0x20) start--;
                std::string name((const char*)d + start, j + 4 - start);
                if (isMissionPath(name)) {
                    const std::string mapName = extractMapName(name);
                    if (missionChanges_.empty() ||
                        !sameMissionName(mapName, missionChanges_.back().second))
                        missionChanges_.push_back({bi, mapName});
                }
            }
        }
        blockStreamOffset += 2 + size;
    }
    // Restore state
    blockStreamOffset = savedOffset;
    blockCursor_ = savedCursor;
    nextChangeIdx_ = 0;
    currentMission_ = missionChanges_.empty() ? "" : missionChanges_[0].second;
    currentMissionCrc_ = initialBlock.missionCRC;
}
void DemoParser::setCurrentBlock(int blockIndex) {
    if (blockIndex < 0) return;
    // Recompute from the timeline so direct backward seeks cannot retain the
    // mission selected by a later block.
    nextChangeIdx_ = 0;
    currentMission_.clear();
    while (nextChangeIdx_ < (int)missionChanges_.size() &&
           blockIndex >= missionChanges_[nextChangeIdx_].first) {
        currentMission_ = missionChanges_[nextChangeIdx_].second;
        nextChangeIdx_++;
    }
    currentMissionCrc_ = initialBlock.missionCRC;
    for (const auto& change : missionCrcChanges_) {
        if (change.first > blockIndex) break;
        currentMissionCrc_ = change.second;
    }
}

// ─── Raw Move ────────────────────────────────────────────────
DemoMove DemoParser::readRawMove(const uint8_t* d, size_t sz) {
    DemoMove m{}; if (sz < 64) return m;
    auto r32 = [&](int o) { return (int32_t)(d[o]|(d[o+1]<<8)|(d[o+2]<<16)|(d[o+3]<<24)); };
    auto ru32 = [&](int o) { return (uint32_t)(d[o]|(d[o+1]<<8)|(d[o+2]<<16)|(d[o+3]<<24)); };
    auto rf32 = [&](int o) { uint32_t u=ru32(o); float v; memcpy(&v,&u,4); return v; };
    m.px=r32(0); m.py=r32(4); m.pz=r32(8);
    m.pyaw=ru32(12); m.ppitch=ru32(16); m.proll=ru32(20);
    m.x=rf32(24); m.y=rf32(28); m.z=rf32(32);
    m.yaw=rf32(36); m.pitch=rf32(40); m.roll=rf32(44);
    m.id=ru32(48); m.sendCount=ru32(52);
    m.freeLook=d[56]!=0;
    for (int i=0;i<6;i++) m.trigger[i]=d[57+i]!=0;
    return m;
}

InfoBlock DemoParser::readInfoBlock(const uint8_t* d, size_t sz) {
    InfoBlock ib{}; if (sz<8) return ib;
    auto ru32 = [&](int o) { return (uint32_t)(d[o]|(d[o+1]<<8)|(d[o+2]<<16)|(d[o+3]<<24)); };
    auto rf32 = [&](int o) { uint32_t u=ru32(o); float v; memcpy(&v,&u,4); return v; };
    ib.value1=ru32(0); ib.value2=rf32(4); return ib;
}

// ─── Packet Parsing ────────────────────────────────────────
DnetHeader DemoParser::readDnetHeader(BitStream& bs) {
    DnetHeader dh{};
    dh.gameFlag = bs.readFlag();
    dh.connectSeqBit = bs.readInt(1);
    dh.seqNumber = bs.readInt(9);
    dh.highestAck = bs.readInt(9);
    dh.packetType = bs.readInt(2);
    dh.ackByteCount = bs.readInt(3);
    dh.ackMask = 0;
    for (int i = 0; i < dh.ackByteCount; ++i)
        dh.ackMask |= (uint64_t)(uint32_t)bs.readInt(8) << (i * 8);
    return dh;
}

GameState DemoParser::readGameState(BitStream& bs) {
    GameState gs{};
    gs.compressionPoint = compressionPoint;
    gs.lastMoveAck = bs.readU32();
    moveQueue_.acknowledge(gs.lastMoveAck);

    // damageFlash and whiteOut (optional 7-bit floats)
    if (bs.readFlag()) {
        if (bs.readFlag()) {
            gs.damageFlash = bs.readFloat(7);
            gs.hasDamageFlash = true;
        }
        if (bs.readFlag()) {
            gs.whiteOut = bs.readFloat(7) * 1.5f;
            gs.hasWhiteOut = true;
        }
    }

    // selfLocked / selfHomed (gated by flag)
    if (bs.readFlag()) {
        gs.selfLocked = bs.readFlag();
        gs.selfHomed = bs.readFlag();
    }

    // seeker tracking (gated by flag)
    if (bs.readFlag()) {
        gs.seekerTracking = bs.readFlag();
        if (gs.seekerTracking) {
            gs.seekerTrackingPos.x = bs.readF32();
            gs.seekerTrackingPos.y = bs.readF32();
            gs.seekerTrackingPos.z = bs.readF32();
        }
        gs.seekerMode = bs.readRangedU32(0, 2);
        if (gs.seekerMode == 1) {
            // LockObject: ghost-index of locked target
            if (bs.readFlag())
                gs.seekerObjectGhostIndex = bs.readRangedU32(0, T2Demo::MaxGhostCount - 1);
        } else if (gs.seekerMode == 2) {
            // LockPosition: target position
            gs.targetPos.x = bs.readF32();
            gs.targetPos.y = bs.readF32();
            gs.targetPos.z = bs.readF32();
        }
    }

    // pinged / jammed
    gs.pinged = bs.readFlag();
    gs.jammed = bs.readFlag();

    // Control object section (gated)
    if (bs.readFlag()) {
        gs.controlObjectDirty = bs.readFlag();
        if (gs.controlObjectDirty) {
            // Full update: ghost index + readPacketData
            gs.controlObjectGhostIndex = bs.readInt(T2Demo::GhostIdBitSize);
            // ShapeBase::readPacketData reads: energy (f32) + rechargeRate (f32)
            gs.energy = bs.readF32();
            gs.rechargeRate = bs.readF32();
            const GhostEntry* control = ghostTracker.getGhost(gs.controlObjectGhostIndex);
            if (control && ghostClassIs(control->className, "Camera")) {
                gs.cameraPosition = {bs.readF32(), bs.readF32(), bs.readF32()};
                gs.cameraPitch = bs.readF32();
                gs.cameraYaw = bs.readF32();
                gs.hasCameraTransform = true;
                const int mode = bs.readRangedU32(0, 4);
                gs.cameraMode = mode;
                if (mode == 3 || mode == 4) {
                    gs.orbitMinDistance = bs.readF32();
                    gs.orbitMaxDistance = bs.readF32();
                    gs.orbitDistance = bs.readF32();
                    if (mode == 3) {
                        bs.readFlag();
                        gs.orbitObjectGhostIndex = bs.readInt(T2Demo::GhostIdBitSize);
                    } else {
                        // Relative to the previous compression point.
                        gs.orbitPoint = bs.readCompressedPoint(gs.compressionPoint);
                    }
                }
                gs.compressionPoint = gs.cameraPosition;
                gs.compressionPointUpdated = true;
            } else if (control && ghostClassIs(control->className,"Turret")) {
                // Turret::readPacketData follows the ShapeBase energy fields:
                // state Dormant..DeactivateForReplace, activation, phi, theta.
                bs.readRangedU32(0,4);
                auto& aim = gs.controlTurret;
                aim.activation = bs.readF32();
                aim.phi = bs.readF32();
                aim.theta = bs.readF32();
                aim.present = std::isfinite(aim.activation) && std::isfinite(aim.phi) && std::isfinite(aim.theta);
            } else if (control && control->classId == 25) {
                // Player::readPacketData: ShapeBase state, movement, view,
                // optional piloted object, and final movement flags.
                auto& cu = gs.controlPlayer;
                cu.hasEnergy = true;
                cu.energy = gs.energy;
                cu.energyNormalized = false;
                cu.actionState = bs.readInt(3);
                cu.hasRecoverTicks = bs.readFlag();
                cu.recoverTicks = cu.hasRecoverTicks ? bs.readInt(7) : 0;
                gs.controlJumpDelay = bs.readFlag() ? bs.readInt(7) : 0;
                if (bs.readFlag()) {
                    gs.compressionPoint = {bs.readF32(), bs.readF32(), bs.readF32()};
                    gs.compressionPointUpdated = true;
                    cu.hasPosition = true;
                    cu.position = {gs.compressionPoint.x, gs.compressionPoint.y, gs.compressionPoint.z};
                    cu.velocity = {bs.readF32(), bs.readF32(), bs.readF32()};
                    gs.controlJumpSurfaceLastContact = bs.readInt(4);
                }
                gs.controlHeadX = bs.readF32();
                gs.controlHeadZ = bs.readF32();
                gs.controlRotZ = bs.readF32();
                cu.headX = gs.controlHeadX;
                cu.headZ = gs.controlHeadZ;
                cu.rotZ = gs.controlRotZ;
                cu.headInRadians = true;
                cu.hasMovementFlags = false;
                cu.allowWarp = false; // readPacketData places the player exactly
                gs.hasControlRotation = true;
                if (bs.readFlag()) {
                    const int pilotedIndex = bs.readInt(T2Demo::GhostIdBitSize);
                    gs.controlPilotedGhostIndex = pilotedIndex;
                    const GhostEntry* piloted = ghostTracker.getGhost(pilotedIndex);
                    if (piloted && (piloted->classId == 4)) {
                        bs.readF32(); bs.readF32();
                        const Vec3 pos{bs.readF32(), bs.readF32(), bs.readF32()};
                        bs.readF32(); bs.readF32();
                        const int mode = bs.readInt(3);
                        if (mode == 3 || mode == 4) {
                            bs.readF32(); bs.readF32(); bs.readF32();
                            if (mode == 3) {
                                bs.readFlag(); bs.readInt(T2Demo::GhostIdBitSize);
                            } else {
                                bs.readCompressedPoint(gs.compressionPoint);
                            }
                        }
                        gs.compressionPoint = pos;
                        gs.compressionPointUpdated = true;
                    } else if (piloted && piloted->classId == 48) {
                        // Turret::readPacketData delegates to ShapeBase, then
                        // sends its turret state and three barrel rotations.
                        bs.readF32(); bs.readF32(); // energy/recharge
                        bs.readRangedU32(0, 4);      // turret state
                        bs.readF32(); bs.readF32(); bs.readF32(); // rotations
                    } else if (piloted && (piloted->classId == 10 ||
                                             piloted->classId == 14 ||
                                             piloted->classId == 52)) {
                        // Player::readPacketData delegates to the piloted
                        // vehicle's readPacketData. Missing this nested
                        // payload shifts the remainder of the packet.
                        bs.readF32(); bs.readF32(); // vehicle energy/recharge
                        auto& update = gs.controlVehicle;
                        update.present = true;
                        update.classId = piloted->classId;
                        update.steeringYaw = bs.readF32();
                        bs.readF32(); // steering Y
                        update.position = bs.readPoint3F();
                        gs.compressionPoint = update.position;
                        gs.compressionPointUpdated = true;
                        update.rotation = {bs.readF32(), bs.readF32(), bs.readF32(), bs.readF32()};
                        update.linearMomentum = bs.readPoint3F();
                        bs.readPoint3F(); // angular momentum
                        bs.readFlag(); // disable move
                        update.frozen = bs.readFlag();
                        if (piloted->classId == 52) {
                            bs.readFlag(); // braking
                            for (int i = 0; i < 18; ++i) bs.readF32();
                        }
                    }
                }
                gs.controlDisableMove = bs.readFlag();
                bs.readFlag(); // pilot
            }
        } else {
            // Compression point only
            gs.compressionPoint.x = bs.readF32();
            gs.compressionPoint.y = bs.readF32();
            gs.compressionPoint.z = bs.readF32();
            gs.compressionPointUpdated = true;
        }
    }

    // Target visibility: while(readFlag()) { readInt(4) index; readInt(32) mask; }
    while (bs.readFlag()) {
        int idx = bs.readInt(4);
        uint32_t mask = (uint32_t)bs.readInt(32);
        gs.targetVisibility.push_back({idx, (int)mask});
    }

    // Camera FOV (optional)
    if (bs.readFlag()) {
        gs.cameraFov = (float)bs.readInt(8);
    }

    return gs;
}

void DemoParser::readEvents(BitStream& bs, std::vector<NetEventInfo>& outEvents, const Vec3& compressionPoint) {
    bool guaranteedPhase = false;
    bool more = bs.readFlag();
    int previousGuaranteedSequence = -2;
    while (!bs.isError()) {
        if (!more) {
            if (guaranteedPhase) break;
            guaranteedPhase = true;
            more = bs.readFlag();
            if (!more || bs.isError()) break;
        }
        NetEventInfo ev{};
        ev.guaranteed = guaranteedPhase;
        if (guaranteedPhase) {
            if (bs.readFlag()) {
                ev.sequenceNumber = (previousGuaranteedSequence + 1) & 0x7f;
            } else {
                ev.sequenceNumber = bs.readInt(7);
            }
            previousGuaranteedSequence = ev.sequenceNumber;
        }
        ev.classId = readDemoEventClass(bs);
        const int rawId = ev.classId - T2Demo::NetEventClassFirst;
        if (rawId >= 0 && rawId < T2Demo::NetEventClassCount) {
            if (const char* name = V12::eventClassName((size_t)rawId)) ev.eventName = name;
        } else {
            ev.eventName = "Event" + std::to_string(rawId);
        }
        ev.dataBitsStart = bs.getCurPos();
        if (!readEventPayload(bs, ev, compressionPoint, true)) {
            // Event payloads are not length-delimited. Do not consume a guessed
            // base payload or reinterpret its bits as the next event/ghost.
            Console::instance().printf(LogLevel::Error,
                "%s: unsupported event payload class=%d name='%s' at bit=%d "
                "(previous class=%d bits=%d-%d); packet parsing stopped", logTag(),
                ev.classId, ev.eventName.empty() ? "<unknown>" : ev.eventName.c_str(),
                ev.dataBitsStart,
                outEvents.empty() ? -1 : (int)outEvents.back().classId,
                outEvents.empty() ? -1 : outEvents.back().dataBitsStart,
                outEvents.empty() ? -1 : outEvents.back().dataBitsEnd);
            ev.dataBitsEnd = bs.getCurPos();
            outEvents.push_back(ev);
            bs.fail();
            break;
        }
        ev.dataBitsEnd = bs.getCurPos();
        outEvents.push_back(ev);
        more = bs.readFlag();
    }
}

// Decodes one event payload. applyEffects is false for demo start-block
// events, which are queued behind every real sequence and never dispatch.
bool DemoParser::readEventPayload(BitStream& bs, NetEventInfo& ev,
                                  const Vec3& compressionPoint, bool applyEffects) {
    if (ev.classId == T2Demo::NetEventClassFirst + 22) { // SimpleMessageEvent
        ev.message = bs.readString();
    } else if (ev.classId == T2Demo::NetEventClassFirst + 9) { // RemoteCommandEvent
        int argc = bs.readInt(5);
        std::vector<bool> tagged;
        for (int i = 0; i < argc; i++) {
            std::string arg = bs.unpackNetString();
            // unpackNetString marks tagged strings as "\\x01<id>".
            const bool isTag = arg.size() > 4 && arg.compare(0, 4, "\\x01") == 0;
            if (isTag) {
                int tag = atoi(arg.c_str() + 4);
                auto it = initialBlock.taggedStrings.find(tag);
                if (it != initialBlock.taggedStrings.end()) arg = it->second;
            }
            ev.arguments.push_back(arg);
            tagged.push_back(isTag);
            if (!ev.message.empty()) ev.message += ' ';
            ev.message += arg;
        }
        ev.rawArguments = ev.arguments;
        ev.taggedArguments = tagged;
        RemoteCommand::expandTagged(ev.arguments, tagged);
    } else if (ev.classId == T2Demo::NetEventClassFirst + 3) { // GhostAlwaysObjectEvent
        // netGhost.cc: the ghost index, then the object's full update, sent
        // as an event while ghosting is activated.
        const int index = bs.readInt(10);
        if (bs.readFlag()) {
            const int classId = readDemoGhostClass(bs);
            if (bs.isError()) return false;
            std::string className;
            if (const char* name = V12::ghostClassName((size_t)classId)) className = name;
            else className = "Class" + std::to_string(classId);
            if (applyEffects) {
                ghostTracker.createGhost(index, classId, className);
                GhostEntry* entry = ghostTracker.getMutableGhost(index);
                if (!readGhostClassData(bs, classId, true, compressionPoint, entry)) {
                    ghostTracker.deleteGhost(index);
                    return false;
                }
                if (entry && entry->targetId >= 0) applyTarget(*entry);
            } else {
                GhostTracker scratch;
                scratch.createGhost(index, classId, className);
                if (!readGhostClassData(bs, classId, true, compressionPoint, scratch.getMutableGhost(index)))
                    return false;
            }
        }
    } else if (ev.classId == T2Demo::NetEventClassFirst + 8) { // PathManagerEvent
        // pathManager.cc: NewPaths (every path) or ModifyPath (one), each a
        // total time and its (position, msToNext) points.
        auto readPath = [&bs]() {
            bs.readU32(); // totalTime
            const uint32_t points = bs.readU32();
            if (points > 4096) { bs.fail(); return; }
            for (uint32_t j = 0; j < points && !bs.isError(); ++j) {
                bs.readF32(); bs.readF32(); bs.readF32();
                bs.readU32();
            }
        };
        if (bs.readFlag()) {
            const uint32_t count = bs.readU32();
            if (count > 4096) return false;
            for (uint32_t i = 0; i < count && !bs.isError(); ++i) readPath();
        } else {
            bs.readU32(); // path id
            readPath();
        }
    } else if (ev.classId == T2Demo::NetEventClassFirst + 7) { // NetStringEvent
        const int id = bs.readInt(bs.tagBits());
        if (bs.legacy24834() || bs.readFlag()) {
            const std::string value = bs.readString();
            if (applyEffects && !bs.isError()) {
                initialBlock.taggedStrings[id] = value;
                // Targets whose fields arrived ahead of this string.
                for (auto& [targetId, target] : targets_)
                    if (target.resolveString(id, value)) targetChanged(targetId);
            }
        }
    } else if (ev.classId == T2Demo::NetEventClassFirst + 4) { // GhostingMessageEvent
        ev.ghostSequence = bs.readU32();
        const int message = bs.readInt(3);
        ev.ghostCount = bs.readInt(11);
        ev.ghostMessage = message;
        // NetConnection::handleGhostMessage EndGhosting deletes the client's
        // ghosts (datablocks are connection state and stay). Events are read
        // before the packet's ghost section, as the engine applies them.
        constexpr int GhostMsgEndGhosting = 2;
        if (applyEffects && message == GhostMsgEndGhosting) {
            ghostTracker.clear();
            ++ghostResets_;
            ghostResetSeq_ = packetsSeen_;
        }
    } else if (ev.classId == T2Demo::NetEventClassFirst + 0) { // CRCChallengeEvent
        ev.crcSeed = bs.readU32();
        bs.readU32();
        ev.crcSequence = bs.readU32();
        ev.crcTextures = bs.readFlag();
        ev.hasCrcChallenge = !bs.isError();
    } else if (ev.classId == T2Demo::NetEventClassFirst + 1) { // CRCChallengeResponseEvent
        bs.readU32(); bs.readU32(); bs.readU32();
    } else if (ev.classId == T2Demo::NetEventClassFirst + 19) { // SimDataBlockEvent
        if (!readSimDataBlockEvent(bs)) bs.fail();
    } else if (ev.classId == T2Demo::NetEventClassFirst + 17 ||
               ev.classId == T2Demo::NetEventClassFirst + 18) {
        ev.audioProfileId = bs.readInt(11);
        ev.directAudioProfile = true;
        if (ev.classId == T2Demo::NetEventClassFirst + 18 && bs.readFlag()) {
            bs.readFloat(8); bs.readFloat(8); bs.readFloat(8);
            bs.readFlag(); // quaternion W sign
        }
        if (ev.classId == T2Demo::NetEventClassFirst + 18) {
            const Vec3 position = bs.readCompressedPoint(compressionPoint, 0.5f);
            ev.audioPosition = {position.x, position.y, position.z};
            ev.hasAudioPosition = true;
        }
    } else if (ev.classId == T2Demo::NetEventClassFirst + 20) { // SimTargetAudioEvent
        ev.targetId = bs.readInt(9);
        if (bs.legacy24834()) {
            bs.readU16(); // file tag
            if (bs.readFlag()) bs.readInt(11); // audio description ID
        } else {
            // SimTargetAudioEvent::unpack: a 10-bit string id, then the
            // description's 11-bit id behind a flag.
            bs.readInt(10); // file tag
            if (bs.readFlag()) bs.readInt(11); // audio description ID
        }
        if (bs.readFlag()) {
            const Vec3 position = bs.readCompressedPoint(compressionPoint, 0.5f);
            ev.audioPosition = {position.x, position.y, position.z};
            ev.hasAudioPosition = true;
        }
        bs.readFlag(); // update sound
    } else if (ev.classId == T2Demo::NetEventClassFirst + 2) { // FogChallengeEvent
        // No payload.
    } else if (ev.classId == T2Demo::NetEventClassFirst + 5) { // GravityEvent
        ev.gravity = bs.readF32();
        ev.hasGravity = true;
    } else if (ev.classId == T2Demo::NetEventClassFirst + 6) { // LightningStrikeEvent
        if (bs.readFlag()) {
            ev.lightningSource = bs.readInt(11);
            ev.lightningX = bs.readFloat(10);
            ev.lightningY = bs.readFloat(10);
            if (bs.readFlag()) ev.lightningTarget = bs.readInt(11);
        }
    } else if (ev.classId == T2Demo::NetEventClassFirst + 12) { // SensorGroupColorEvent
        const int sensorGroup = bs.readInt(5);
        const uint32_t updateMask = bs.readU32();
        for (int i = 0; i < 32; ++i) {
            if ((updateMask & (1u << i)) != 0) {
                if (bs.readFlag()) {
                    const uint32_t color = bs.readU32();
                    if (getenv("TORCH_NET_TRACE"))
                        Console::instance().printf(LogLevel::Info, "NET sensor color: viewer group %d target group %d = %08x (applied=%d)",
                                                   sensorGroup, i, color, applyEffects ? 1 : 0);
                    if (applyEffects)
                        sensorGroupColors_[{sensorGroup, uint32_t(1) << i}] = color;
                }
            }
        }
    } else if (ev.classId == T2Demo::NetEventClassFirst + 14) { // SetObjectActiveImageEvent
        bs.readRangedU32(0, 1023);
        bs.readRangedU32(0, 8);
    } else if (ev.classId == T2Demo::NetEventClassFirst + 15) { // SetSensorGroupEvent
        const int group = bs.readInt(5);
        if (getenv("TORCH_NET_TRACE"))
            Console::instance().printf(LogLevel::Info, "NET sensor group set: %d (applied=%d)", group, applyEffects ? 1 : 0);
        if (applyEffects) {
            clientSensorGroup_ = group;
            clientSensorGroupKnown_ = true;
        }
    } else if (ev.classId == T2Demo::NetEventClassFirst + 16) { // SetServerTargetEvent
        if (bs.readFlag()) bs.readInt(9);
        bs.readF32(); bs.readF32(); bs.readF32();
    } else if (ev.classId == T2Demo::NetEventClassFirst + 24) { // TargetInfoEvent
        ev.hasTargetInfo = true;
        ev.targetId = bs.readInt(9);
        // -1: not in this update.
        const int emptyTag = bs.legacy24834() ? DemoTargetState::LegacyEmptyTag : DemoTargetState::EmptyTag;
        auto readTag = [&](std::string& value) {
            if (!bs.readFlag()) return -1;
            const int tag = bs.readFlag() ? bs.readInt(bs.tagBits()) : emptyTag;
            if (tag != emptyTag) {
                auto it = initialBlock.taggedStrings.find(tag);
                if (it != initialBlock.taggedStrings.end()) value = it->second;
            }
            return tag;
        };
        const int nameTag = readTag(ev.targetName);
        const int skinTag = readTag(ev.targetSkin);
        const int skinPrefTag = readTag(ev.targetSkinPreference);
        readTag(ev.targetVoice);
        const int typeTag = readTag(ev.targetType);
        if (bs.readFlag()) ev.targetSensorGroup = bs.readInt(5);
        if (bs.readFlag()) ev.targetDataBlockId = bs.readFlag() ? bs.readInt(11) : 0;
        if (bs.readFlag()) {
            ev.targetRenderFlags = bs.readInt(9);
            ev.hasTargetRenderFlags = true;
        }
        if (bs.readFlag()) ev.targetVoicePitch = bs.readFloat(7) * 1.5f + 0.5f;
        if (!applyEffects) return true;
        DemoTargetState& target = targets_[ev.targetId];
        const auto& netStrings = initialBlock.taggedStrings;
        DemoTargetState::updateString(netStrings, target.name, target.pendingName, nameTag, emptyTag);
        DemoTargetState::updateString(netStrings, target.skin, target.pendingSkin, skinTag, emptyTag);
        DemoTargetState::updateString(netStrings, target.skinPref, target.pendingSkinPref, skinPrefTag, emptyTag);
        DemoTargetState::updateString(netStrings, target.type, target.pendingType, typeTag, emptyTag);
        if (ev.targetSensorGroup >= 0) target.sensorGroup = ev.targetSensorGroup;
        if (ev.targetDataBlockId != -2) target.dataBlockId = ev.targetDataBlockId;
        if (ev.hasTargetRenderFlags) {
            target.renderFlags = ev.targetRenderFlags;
            target.hasRenderFlags = true;
        }
        target.changes++;
        targetChanged(ev.targetId);
    } else if (ev.classId == T2Demo::NetEventClassFirst + 25) { // TargetToEvent
        ev.hasTargetTo = true;
        if (bs.readFlag()) ev.targetToId = bs.readInt(9);
        if (bs.readFlag()) {
            ev.targetToHasPosition = true;
            ev.targetToPosition.x = bs.readF32();
            ev.targetToPosition.y = bs.readF32();
            ev.targetToPosition.z = bs.readF32();
        }
        ev.targetToAssign = bs.readFlag();
    } else if (ev.classId == T2Demo::NetEventClassFirst + 23) { // TargetFreeEvent
        ev.hasTargetFree = true;
        ev.targetId = bs.readInt(9);
        if (!applyEffects) return true;
        // Target ids are not ghost indices; ghosts are removed only by the
        // ghost section's delete records.
        targets_.erase(ev.targetId);
        // TargetInfo::clear.
        targetVisible_[(ev.targetId >> 5) & 15] &= ~(1u << (ev.targetId & 31));
        // GameBase::onTargetInfoChanged: a ghost on the freed slot drops it,
        // so the slot's next holder never shows on it.
        for (int index : ghostTracker.getAllIndices()) {
            GhostEntry* ghost = ghostTracker.getMutableGhost(index);
            if (!ghost || ghost->targetId != ev.targetId) continue;
            ghost->targetId = -1;
            applyTarget(*ghost);
        }
        syncTargetPlayer(ev.targetId);
    } else if (ev.classId == T2Demo::NetEventClassFirst + 10) { // RemoveClientTargetTypeEvent
        ev.removeClientTargetType = (int)bs.readRangedU32(0, 3);
    } else if (ev.classId == T2Demo::NetEventClassFirst + 11) { // ResetClientTargetsEvent
        // TargetManager::resetClient clears every client target; tasks-only
        // clears just the HUD task list.
        const bool clientTargetsOnly = bs.readFlag();
        ev.resetClientTargets = clientTargetsOnly ? 1 : 0;
        if (applyEffects && !clientTargetsOnly) {
            targets_.clear();
            targetVisible_.fill(0);
        }
    } else if (ev.classId == T2Demo::NetEventClassFirst + 13) { // SetMissionCRCEvent
        ev.hasMissionCrc = true;
        ev.missionCrc = bs.readU32();
        if (!applyEffects) return true;
        currentMissionCrc_ = ev.missionCrc;
        if (parsingBlockIndex_ >= 0 &&
            (missionCrcChanges_.empty() ||
             missionCrcChanges_.back().first != parsingBlockIndex_ ||
             missionCrcChanges_.back().second != ev.missionCrc))
            missionCrcChanges_.push_back({parsingBlockIndex_, ev.missionCrc});
    } else {
        return false;
    }
    return true;
}

// ─── Ghost update data readers ──────────────────────────────────
// Ported from T2 decompiled TypeScript parsers.
// Each reads the class-specific unpackUpdate data from the bitstream
// and advances the stream past all data for that ghost.

static void readGameBaseData(BitStream& bs, bool, GhostEntry* entry = nullptr) {
    if (bs.readFlag()) {
        int datablockId = bs.readInt(11);
        if (entry) {
            entry->datablockId = datablockId;
            entry->hasDatablock = true;
        }
    }
    if (bs.readFlag()) { // TargetMask
        const int targetId = bs.readFlag() ? bs.readInt(9) : -1;
        if (entry) entry->targetId = targetId;
    }
}

static void readShapeBaseData(BitStream& bs, bool isInitial, GhostEntry* entry = nullptr) {
    readGameBaseData(bs, isInitial, entry);
    if (!bs.readFlag()) return;
    // DamageMask
    if (bs.readFlag()) {
        float dmg = bs.readFloat(6);
        int damageState = bs.readInt(2);
        const bool blowApart = bs.readFlag();
        const Vec3 damageDir = bs.readNormalVector(8);
        if (entry) {
            const int previous = entry->damageState;
            entry->health = (1.0f - dmg) * 100.0f;
            entry->damageState = damageState;
            entry->blowApart = blowApart;
            entry->damageDir = damageDir;
            if (!isInitial && ((previous != 2 && damageState == 2) || blowApart))
                DemoParser::s_pendingBlowUps.push_back({-1, damageDir}); // readGhosts sets the index
        }
    }
    // SoundMask (4 slots: flag -> playing flag -> optional profileId)
    if (bs.readFlag()) {
        for (int i = 0; i < 4; i++)
            if (bs.readFlag()) {
                bool playing = bs.readFlag();
                int profile = playing ? bs.readInt(11) : -1;
                if (entry) entry->soundThreads[i] = {profile, playing, true, nextSoundThreadRevision()};
            }
    }
    // ThreadMask: sequence/state plus compact direction/end flags.
    if (bs.readFlag()) {
        for (int i = 0; i < 4; i++)
            if (bs.readFlag()) {
                int sequence = bs.readInt(5);
                int state = bs.readInt(2);
                bool forward = bs.readFlag();
                bool atEnd = bs.readFlag();
                if (entry) {
                    const bool changed = !entry->threads[i].valid ||
                        entry->threads[i].sequence != sequence ||
                        entry->threads[i].state != state ||
                        entry->threads[i].forward != forward ||
                        entry->threads[i].atEnd != atEnd;
                    entry->threads[i].sequence = sequence;
                    entry->threads[i].state = state;
                    entry->threads[i].timescale = forward ? 1.0f : -1.0f;
                    entry->threads[i].position = atEnd ? (forward ? 1.0f : 0.0f) :
                        (changed ? 0.0f : entry->threads[i].position);
                    entry->threads[i].forward = forward;
                    entry->threads[i].atEnd = atEnd;
                    entry->threads[i].valid = true;
                    if (changed) entry->threadAnimTime = 0.0f;
                }
            }
    }
    // ImageMask (8 mounted image slots)
    if (bs.readFlag()) {
        for (int i = 0; i < 8; i++) {
            if (bs.readFlag()) {
                const bool wasFiring = entry && entry->mountedImages[i].isFiring;
                if (entry) {
                    // The state machine persists while the image datablock
                    // stays the same.
                    GhostEntry::MountedImage previous = std::move(entry->mountedImages[i]);
                    entry->mountedImages[i] = {};
                    entry->mountedImages[i].animation = std::move(previous.animation);
                    entry->mountedImages[i].animationDatablock = previous.animationDatablock;
                }
                if (bs.readFlag()) {
                    int dbId = bs.readInt(11);
                    if (entry && i < 8) {
                        entry->mountedImages[i].datablockId = dbId;
                        entry->mountedImages[i].initialMount = isInitial;
                    }
                }
                if (bs.readFlag()) {
                    if (bs.legacy24834()) bs.readU16();
                    else if (bs.readFlag()) bs.readInt(10);
                    else {
                        std::string value = bs.readString();
                        if (entry && entry->skinName.empty() && !value.empty())
                            entry->skinName = value;
                    }
                }
                const bool triggerDown = bs.readFlag();
                const bool loaded = bs.readFlag();
                const bool ammo = bs.readFlag();
                const bool wet = bs.readFlag();
                const bool target = bs.readFlag();
                const int fireCount = bs.readInt(3);
                const bool firing = fireCount != 0;
                const bool extraFlag = isInitial ? bs.readFlag() : false;
                if (entry && i < 8) {
                    auto& image = entry->mountedImages[i];
                    image.triggerDown = triggerDown;
                    image.loaded = loaded;
                    image.ammo = ammo;
                    image.wet = wet;
                    image.target = target;
                    image.fireCount = fireCount;
                    image.forceFire = extraFlag;
                    image.isFiring = firing;
                    if (wasFiring != firing) entry->threadAnimTime = 0.0f;
                }
            }
        }
    }
    // CloakMask + state-B + invincibility state.
    if (bs.readFlag()) {
        if (bs.readFlag()) {
            bool cloaked = bs.readFlag();
            bs.readFlag(); // controlled
            if (entry) {
                entry->cloaked = cloaked;
                entry->hasCloak = true;
            }
            if (bs.readFlag()) {
                const bool fadeOut = bs.readFlag();
                const float fadeTime = bs.readF32();
                if (entry) {
                    entry->fading = true;
                    entry->fadeOut = fadeOut;
                    entry->fadeTime = fadeTime;
                    entry->fadeFresh = true;
                }
            } else {
                const bool visible = bs.readFlag();
                if (entry) {
                    entry->fading = false;
                    entry->fadeVal = visible ? 1.0f : 0.0f;
                }
            }
        }
        if (bs.readFlag()) {
            if (bs.readFlag()) {
                bs.readFlag(); // state-B mode
            } else {
                const Vec3 shieldNormal=bs.readNormalVector(8);
                const float shield = bs.readFloat(5);
                if (entry) {
                    entry->shieldLevel = shield;
                    entry->shieldNormal={shieldNormal.x,shieldNormal.y,shieldNormal.z};
                    ++entry->shieldRevision;
                    entry->hasShield = true;
                }
            }
        }
        if (bs.readFlag()) {
            const float invincibleTime = bs.readF32();
            const float invincibleSpeed = bs.readF32();
            if (entry) {
                entry->invincibleTime = invincibleTime;
                entry->invincibleSpeed = invincibleSpeed;
                entry->hasInvincible = true;
                ++entry->invincibleRevision;
            }
        }
    }
    if (bs.readFlag()) { // MountedMask
        if (bs.readFlag()) {
            const int mount = bs.readInt(10);
            const int node = bs.readInt(5);
            if (entry) {
                entry->mountObject = mount;
                // ShapeBase::mountObject clamps an invalid slot to zero.
                entry->mountNode = node >= 0 && node < 32 ? node : 0;
            }
        } else if (entry) {
            entry->mountObject = -1;
        }
    }
}

static void readPlayerData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readShapeBaseData(bs, isInitial, entry);
    if (entry) {
        entry->playerUpdate.hasPosition = false;
        entry->playerUpdate.hasMove = false;
        entry->playerUpdate.hasEnergy = false;
    }
    if (bs.readFlag()) bs.readInt(3); // ImpactMask
    if (bs.readFlag()) { // ActionMask - action animation
        const int action = bs.readInt(8);
        const bool holdAtEnd = bs.readFlag();
        const bool atEnd = bs.readFlag();
        const bool firstPerson = bs.readFlag();
        float position = 0.0f;
        if (!atEnd && bs.readFlag()) position = bs.readSignedFloat(6);
        if (entry) {
            entry->actionAnim = action;
            entry->actionHoldAtEnd = holdAtEnd;
            entry->actionAtEnd = atEnd;
            entry->actionFirstPerson = firstPerson;
            entry->actionAnimPos = std::clamp(position, 0.0f, 1.0f);
            entry->actionTime = DemoParser::s_packetTime;
        }
    }
    if (bs.readFlag()) { // ArmAction
        const int armAction = bs.readInt(8);
        if (entry) entry->armAction = armAction;
    }
    if (bs.readFlag()) return; // control object shortcut
    if (bs.readFlag()) { // MoveMask
        const int actionState = bs.readInt(3);
        if (entry) entry->isMoving = (actionState > 0);
        const bool hasRecoverTicks = bs.readFlag();
        const int recoverTicks = hasRecoverTicks ? bs.readInt(7) : 0;
        const bool falling = bs.readFlag();
        const bool jetting = bs.readFlag();
        if (entry) entry->position = bs.readCompressedPoint(cp);
        else bs.readCompressedPoint(cp);
        Vec3 velocity{};
        if (bs.readFlag()) {
            const float speed = bs.readInt(13) / 32.0f;
            const Vec3 dir = bs.readNormalVector(10);
            velocity = {dir.x * speed, dir.y * speed, dir.z * speed};
        }
        if (entry) {
            entry->falling = falling;
            entry->jetting = jetting;
            entry->torqueVelocity = velocity;
        }
        float headX = bs.readSignedFloat(6); // head pitch
        float headZ = bs.readSignedFloat(6); // head yaw
    float bodyYaw = bs.readFloat(7) * (2.0f * (float)M_PI); // rotationZ (0-1 maps to 0-2PI)
        if (entry) {
            // Always update body yaw rotation from MoveMask
            entry->rotation = torqueYawQuaternion(bodyYaw);
            entry->hasRotation = true;
            entry->headPitch = headX;
            entry->headYaw = headZ;
            entry->bodyYaw = bodyYaw;
        }
        const PlayerPrediction::Move move = readMove(bs);
        const bool allowWarp = bs.readFlag();
        if (entry) {
            auto& u = entry->playerUpdate;
            u.hasPosition = true;
            u.position = {entry->position.x, entry->position.y, entry->position.z};
            u.velocity = {velocity.x, velocity.y, velocity.z};
            u.hasMove = true;
            u.move = move;
            u.actionState = actionState;
            u.recoverTicks = recoverTicks;
            u.hasRecoverTicks = hasRecoverTicks;
            u.headX = headX;
            u.headZ = headZ;
            u.rotZ = bodyYaw;
            u.falling = falling;
            u.jetting = jetting;
            u.allowWarp = allowWarp;
            u.headInRadians = false;
        }
    }
    float en = bs.readFloat(5); // energy
    if (entry) {
        entry->energy = en * 100.0f;
        entry->playerUpdate.hasEnergy = true;
        entry->playerUpdate.energy = en;
        entry->playerUpdate.energyNormalized = true;
        ++entry->playerUpdates;
    }
}

// ─── Vehicle ghost parsers ─────────────────────────────────────
static void readVehicleData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readShapeBaseData(bs, isInitial, entry);
    const bool jetting = bs.readFlag();
    if (entry) entry->vehicleJetting = jetting;
    if (bs.readFlag()) { // control shortcut
        return;
    }
    const float packedSteering = bs.readFloat(9);
    bs.readFloat(9); // steering Y component
    if (entry) {
        entry->steeringYaw = V12::decodeVehicleSteering(packedSteering);
        entry->hasSteering = true;
    }
    readMove(bs);
    const bool frozen = bs.readFlag();
    if (entry) entry->frozen = frozen;
    if (bs.readFlag()) { // PositionMask
        if (entry) {
            entry->position = bs.readCompressedPoint(cp);
        } else bs.readCompressedPoint(cp);
        float qx = bs.readF32(), qy = bs.readF32(), qz = bs.readF32(), qw = bs.readF32();
        if (entry) { entry->rotation = {qx, qy, qz, qw}; entry->hasRotation = true; }
        if (entry) {
            const Vec3 momentum = bs.readPoint3F(); // linMomentum
            // Vehicle datablock mass is not part of this ghost update. Use
            // the same native fallback as the reference parser until the
            // datablock mass can be resolved at render time.
            entry->velocity = {momentum.x / 200.0f, momentum.y / 200.0f,
                               momentum.z / 200.0f};
            entry->linearMomentum = momentum;
            entry->hasVelocity = true;
            entry->hasLinearMomentum = true;
        } else {
            bs.readPoint3F(); // linMomentum
        }
        bs.readPoint3F(); // angMomentum
    }
    if (bs.readFlag()) { // EnergyMask; absence leaves the previous value alone
        const float energy = bs.readFloat(8);
        if (entry) entry->energy = energy * 100.0f;
    }
}

static void readFlyingVehicleData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readVehicleData(bs, isInitial, cp, entry);
    if (bs.readFlag()) return; // FlyingVehicle control shortcut
    bs.readFlag(); // createHeightOn
    const int thrust = bs.readInt(3);
    if (entry) entry->thrustDirection = thrust;
}

static void readHoverVehicleData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readVehicleData(bs, isInitial, cp, entry);
    const int thrust = bs.readInt(3);
    if (entry) entry->thrustDirection = thrust;
}

static void readWheeledVehicleData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readVehicleData(bs, isInitial, cp, entry);
    bs.readFlag(); // braking
    if (bs.readFlag()) {
        for (int i = 0; i < 6; ++i) {
            const float angularVelocity = bs.readF32();
            const float longitudinalDeformation = bs.readF32();
            const float lateralDeformation = bs.readF32();
            if (entry)
                entry->wheels[i] = {angularVelocity, longitudinalDeformation, lateralDeformation, true};
        }
    }
}

static void readStaticShapeData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readShapeBaseData(bs, isInitial, entry);
    if (bs.readFlag()) {
        if (entry) {
            entry->position = bs.readPoint3F();
        } else {
            bs.readPoint3F();
        }
        float qx = bs.readF32(), qy = bs.readF32(), qz = bs.readF32();
        bool qwNeg = bs.readFlag();
        float qw = sqrtf(fmaxf(0, 1.0f - (qx*qx + qy*qy + qz*qz)));
        if (qwNeg) qw = -qw;
        if (entry) { entry->rotation = {qx, qy, qz, qw}; entry->hasRotation = true; }
        const Vec3 scale = bs.readPoint3F();
        if (entry) entry->staticScale = scale;
    }
    bs.readFlag(); // powered
}

static void readBeaconObjectData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readStaticShapeData(bs, isInitial, cp, entry);
    if (bs.readFlag()) {
        const int type = bs.readInt(2);
        if (entry) entry->beaconType = type;
    }
}

static void readItemData(BitStream& bs, bool isInitial, const Vec3&, GhostEntry* entry) {
    readShapeBaseData(bs, isInitial, entry);
    if (bs.readFlag()) { // InitialUpdateMask
        bs.readFlag(); // rotate
        const bool isStatic = bs.readFlag();
        if (entry) entry->itemStatic = isStatic;
        bs.readFlag(); // collideable
        if (bs.readFlag()) bs.readPoint3F(); // scale
    }
    if (bs.readFlag()) bs.readInt(10); // ThrowSrcMask
    if (bs.readFlag()) { bs.readFlag(); bs.readF32(); } // RotationMask (zSign, angle)
    if (bs.readFlag()) { // PositionMask
        const Vec3 position = bs.readPoint3F();
        const bool atRest = bs.readFlag();
        const Vec3 velocity = atRest ? Vec3{} : bs.readPoint3F();
        const bool warp = bs.readFlag();
        if (entry && !bs.isError()) {
            entry->position = position;
            entry->itemAtRest = atRest;
            entry->itemVelocity = velocity;
            entry->itemWarp = warp;
            ++entry->itemPositionUpdates;
        }
    }
}

static void readCameraData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readShapeBaseData(bs, isInitial, entry);
    if (bs.readFlag()) return; // control object shortcut
    if (bs.readFlag()) { // camera update mask
        const Vec3 position{bs.readF32(), bs.readF32(), bs.readF32()};
        const float pitch = bs.readF32();
        const float yaw = bs.readF32();
        if (entry) {
            entry->position = position;
            entry->cameraEuler = {pitch, 0.0f, yaw};
            entry->hasCameraEuler = true;
        }
    }
}

static void readMarkerData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    float qx = 0, qy = 0, qz = 0;
    Vec3 pos;
    if (entry) {
        pos = entry->position = bs.readCompressedPoint(cp);
        qx = bs.readF32(); qy = bs.readF32(); qz = bs.readF32();
        bool qwNeg = bs.readFlag();
        float qw = sqrtf(fmaxf(0, 1.0f - (qx*qx + qy*qy + qz*qz)));
        if (qwNeg) qw = -qw;
        entry->rotation = {qx, qy, qz, qw}; entry->hasRotation = true;
    } else {
        bs.readCompressedPoint(cp);
        bs.readF32(); bs.readF32(); bs.readF32(); bs.readFlag();
    }
}

static void readMissionMarkerData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readShapeBaseData(bs, isInitial, entry);
    if (bs.readFlag()) {
        if (entry) {
            entry->position = bs.readPoint3F();
            entry->hasPosition = true;
            const float qx = bs.readF32();
            const float qy = bs.readF32();
            const float qz = bs.readF32();
            float qw = sqrtf(fmaxf(0, 1.0f - (qx*qx + qy*qy + qz*qz)));
            if (bs.readFlag()) qw = -qw;
            entry->rotation = {qx, qy, qz, qw};
            entry->hasRotation = true;
        } else {
            bs.readPoint3F();
            bs.readF32(); bs.readF32(); bs.readF32(); bs.readFlag();
        }
        bs.readPoint3F(); // scale
    }
}

static void readSpawnSphereData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readMissionMarkerData(bs, isInitial, cp, entry);
    if (bs.readFlag()) {
        bs.readF32(); bs.readF32(); bs.readF32(); bs.readF32();
    }
}

static void readWayPointData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readMissionMarkerData(bs, isInitial, cp, entry);
    if (bs.readFlag()) {
        auto name = bs.readString();
        if (entry) entry->waypoint.name = std::move(name);
    }
    if (bs.readFlag()) {
        const int32_t team = bs.readS32();
        if (entry) entry->waypoint.team = team;
    }
    if (bs.readFlag()) {
        const bool hidden = bs.readFlag();
        if (entry) entry->waypoint.hidden = hidden;
    }
}

static void readProjectileData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readGameBaseData(bs, isInitial, entry);
    if (!bs.readFlag()) return; // non-full state
    if (entry) entry->position = bs.readCompressedPoint(cp);
    else bs.readCompressedPoint(cp);
    Vec3 velocity = bs.readCompressedPoint(cp); // velocity
    if (entry) {
        entry->velocity = velocity;
        entry->hasVelocity = true;
        const float length = sqrtf(velocity.x * velocity.x + velocity.y * velocity.y + velocity.z * velocity.z);
        if (length > 0.001f) {
            entry->rotation = torqueYawQuaternion(atan2f(velocity.x, velocity.y));
            entry->hasRotation = true;
        }
    }
    if (bs.readFlag()) bs.readInt(10); // source
    if (bs.readFlag()) bs.readInt(10); // vehicleObject
}

static void readELFProjectileData(BitStream& bs, bool isInitial, const Vec3&, GhostEntry* entry) {
    readGameBaseData(bs, isInitial, entry);
    if (bs.readFlag() && bs.readFlag()) {
        const int source = bs.readInt(11);
        const int slot = bs.readInt(3); // source image slot
        const int target = bs.readInt(11);
        if (entry) {
            entry->linkSourceGhost = source;
            entry->linkSourceSlot = slot;
            entry->linkTargetGhost = target;
        }
    }
}

static void readRepairProjectileData(BitStream& bs, bool isInitial, const Vec3&, GhostEntry* entry) {
    readGameBaseData(bs, isInitial, entry);
    if (bs.readFlag() && bs.readFlag()) {
        const int source = bs.readInt(11); // source object
        const int slot = bs.readInt(3); // source slot
        const int target = bs.readInt(11); // repairing object
        if (entry) {
            entry->linkSourceGhost = source;
            entry->linkSourceSlot = slot;
            entry->linkTargetGhost = target;
        }
    }
}

static void readDebrisData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readGameBaseData(bs, isInitial, entry);
    if (bs.readFlag()) {
        if (entry) entry->position = bs.readCompressedPoint(cp);
        else bs.readCompressedPoint(cp);
    }
    Vec3 velocity{bs.readF32(), bs.readF32(), bs.readF32()}; // velocity
    if (entry) {
        entry->velocity = velocity;
        entry->hasVelocity = true;
    }
    for (int i = 0; i < 4; i++) bs.readBool();
    for (int i = 0; i < 6; i++) bs.readF32();
    for (int i = 0; i < 2; i++) bs.readBool();
    for (int i = 0; i < 3; i++) bs.readF32();
    bs.readBool();
    bs.readString(); bs.readString();
    for (int i = 0; i < 3; i++) { if (bs.readFlag()) bs.readInt(11); }
}

static void readGrenadeData(BitStream& bs, bool isInitial, const Vec3&, GhostEntry* entry) {
    readGameBaseData(bs, isInitial, entry);
    if (bs.readFlag()) { // initial update
        if (entry) entry->position = bs.readPoint3F();
        else bs.readPoint3F();
        Vec3 vel = bs.readPoint3F(); // velocity
        if (entry) { entry->velocity = vel; entry->hasVelocity = true; }
        const uint32_t currTick = bs.readRangedU32(0, 4095);
        if (entry) {
            // The client flies the shell from this state; grenades stay
            // world-aligned (GrenadeProjectile::processTick).
            entry->ballisticSentPos = entry->position;
            entry->ballisticSentVel = vel;
            entry->ballisticCurrTick = (int)currTick;
            entry->hasBallistic = entry->ballisticFresh = true;
            entry->ballisticTime = 0.0f; // a new flight (the ghost index may be reused)
            entry->clientExploded = false;
            entry->ballisticStopped = false;
            entry->rotation = {0, 0, 0, 1};
            entry->hasRotation = true;
        }
        bs.readFlag(); // quickSplash
        if (bs.readFlag()) {
            Vec3 expPos = bs.readPoint3F();
            Vec3 normal = bs.readPoint3F();
            DemoParser::s_pendingExplosions.push_back({expPos, normal, 0.0f,
                entry ? entry->datablockId : -1, false, entry && entry->clientExploded});
            if (entry) entry->exploded = true;
        }
        if (bs.readFlag()) { bs.readRangedU32(0, 1024); bs.readRangedU32(0, 7); } // source
        if (bs.readFlag()) bs.readRangedU32(0, 1024); // vehicleObject
    } else { // non-initial
        if (bs.readFlag()) { // BounceMask: the server's corrected state
            if (entry) entry->position = bs.readPoint3F();
            else bs.readPoint3F();
            const Vec3 vel = bs.readPoint3F();
            if (entry) {
                entry->velocity = vel;
                entry->ballisticSentPos = entry->position;
                entry->ballisticSentVel = vel;
                entry->ballisticFresh = true;
            }
        }
        if (bs.readFlag()) {
            Vec3 expPos = bs.readPoint3F();
            Vec3 normal = bs.readPoint3F();
            DemoParser::s_pendingExplosions.push_back({expPos, normal, 0.0f,
                entry ? entry->datablockId : -1, false, entry && entry->clientExploded});
            if (entry) entry->exploded = true;
        }
    }
}

static void readSniperProjectileData(BitStream& bs, bool isInitial, GhostEntry* entry) {
    readGameBaseData(bs, isInitial, entry);
    if (bs.readFlag()) { // initial
        bs.readFloat(7); // energyPercentage
        Vec3 startPos = bs.readPoint3F();
        Vec3 endPos = bs.readPoint3F(); // endPos
        if (entry) {
            entry->position = startPos;
            entry->beamStart = startPos;
            entry->beamEnd = endPos;
            entry->hasBeam = true;
        }
        bs.readFlag(); bs.readFlag(); // truncated, hitWater
        if (bs.readFlag()) { bs.readRangedU32(0, 1024); bs.readRangedU32(0, 7); bs.readFlag(); }
    } else { // swing update
        if (bs.readFlag()) { bs.readRangedU32(0, 1024); bs.readRangedU32(0, 7); bs.readFlag(); }
        else {
            Vec3 pos = bs.readPoint3F();
            if (entry) entry->position = pos;
        }
        bs.readPoint3F(); // endPos
        bs.readFlag(); // truncated
    }
}

static void readTargetProjectileData(BitStream& bs, bool isInitial, GhostEntry* entry) {
    readGameBaseData(bs, isInitial, entry);
    auto readSource = [&] {
        const int source = (int)bs.readRangedU32(0, 1024);
        const int slot = (int)bs.readRangedU32(0, 7);
        bs.readFlag(); // client owned
        if (entry) {
            entry->linkSourceGhost = source;
            entry->linkSourceSlot = slot;
        }
    };

    Vec3 start{};
    Vec3 end{};
    bool hasStart = false;
    bool truncated = false;
    if (bs.readFlag()) { // InitialUpdateMask
        start = bs.readPoint3F();
        end = bs.readPoint3F();
        truncated = bs.readFlag();
        hasStart = true;
        if (bs.readFlag()) readSource();
    } else {
        if (bs.readFlag()) {
            readSource();
        } else {
            start = bs.readPoint3F();
            hasStart = true;
        }
        end = bs.readPoint3F();
        truncated = bs.readFlag();
    }
    if (entry) {
        if (hasStart) {
            entry->position = start;
            entry->beamStart = start;
            entry->hasPosition = true;
        }
        entry->beamEnd = end;
        entry->beamTruncated = truncated;
        entry->hasBeam = true;
    }
}

static void readShockLanceProjectileData(BitStream& bs, bool isInitial, GhostEntry* entry) {
    readGameBaseData(bs, isInitial, entry);
    if (bs.readFlag()) { // targetObject
        const int target = (int)bs.readRangedU32(0, 1024);
        if (entry) entry->linkTargetGhost = target;
    }
    if (bs.readFlag()) { // initial update
        Vec3 start = bs.readPoint3F();
        Vec3 end = bs.readPoint3F(); // end
        const bool hitObject = bs.readFlag();
        if (entry) {
            entry->position = start;
            entry->beamStart = start;
            entry->beamEnd = end;
            entry->hasBeam = true;
            entry->beamHit = hitObject;
            entry->shockFresh = true;
        }
        if (bs.readFlag()) {
            const int source = (int)bs.readRangedU32(0, 1024);
            const int slot = (int)bs.readRangedU32(0, 7);
            if (entry) { entry->linkSourceGhost = source; entry->linkSourceSlot = slot; }
        }
    }
}

static void readBombProjectileData(BitStream& bs, bool, const Vec3&, GhostEntry* entry) {
    // BombProjectile::unpackUpdate (FUN_00636050, a GrenadeProjectile): the
    // client flies the bomb from each transmitted state; bombs stay
    // world-aligned.
    if (bs.readFlag()) bs.readInt(11);
    if (bs.readFlag()) { if (bs.readFlag()) bs.readInt(9); }
    auto setFlight = [&](const Vec3& pos, const Vec3& vel, bool restart) {
        if (!entry) return;
        entry->position = pos;
        entry->velocity = vel;
        entry->hasVelocity = true;
        entry->ballisticSentPos = pos;
        entry->ballisticSentVel = vel;
        entry->hasBallistic = entry->ballisticFresh = true;
        entry->rotation = {0, 0, 0, 1};
        entry->hasRotation = true;
        if (restart) { entry->ballisticTime = 0.0f; entry->ballisticStopped = false; entry->clientExploded = false; }
    };
    auto explode = [&](const Vec3& point, const Vec3& normal) {
        DemoParser::s_pendingExplosions.push_back({point, normal, 0.0f, entry ? entry->datablockId : -1, false, entry && entry->clientExploded});
        if (entry) entry->exploded = true;
    };
    if (!bs.readFlag()) { // non-full
        if (bs.readFlag()) {
            const Vec3 pos = bs.readPoint3F();
            const Vec3 vel = bs.readPoint3F();
            setFlight(pos, vel, false);
        }
        if (!bs.readFlag()) return;
        const Vec3 point = bs.readPoint3F();
        const Vec3 normal = bs.readPoint3F();
        explode(point, normal);
        return;
    }
    // full state
    const Vec3 pos = bs.readPoint3F();
    const Vec3 vel = bs.readPoint3F();
    const int currTick = bs.readInt(12);
    setFlight(pos, vel, true);
    if (entry) entry->ballisticCurrTick = currTick;
    bs.readFlag(); // reset
    if (bs.readFlag()) {
        const Vec3 point = bs.readPoint3F();
        const Vec3 normal = bs.readPoint3F();
        explode(point, normal);
    }
    if (bs.readFlag()) { bs.readInt(11); bs.readInt(3); } // source object, slot
    if (bs.readFlag()) bs.readInt(11); // vehicle object
}

static void readLinearProjectileData(BitStream& bs, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    readGameBaseData(bs, isInitial, entry);
    if (bs.readFlag()) { // InitialUpdateMask
        if (bs.readFlag()) { // hidden/already exploded
            Vec3 expPos = bs.readCompressedPoint(cp);
            Vec3 normal = bs.readNormalVector(bs.legacy24834() ? 10 : 14);
            const bool endedWithDecal = bs.readFlag();
            DemoParser::s_pendingExplosions.push_back({expPos, normal, 0.0f,
                entry ? entry->datablockId : -1, endedWithDecal, entry && entry->clientExploded});
            if (entry) entry->exploded = true;
        } else { // live projectile
            if (entry) entry->position = bs.readCompressedPoint(cp);
            else bs.readCompressedPoint(cp);
             Vec3 dir = bs.readNormalVector(bs.legacy24834() ? 10 : 14); // direction
            if (entry && (dir.x != 0 || dir.y != 0 || dir.z != 0)) {
                float yaw = atan2f(dir.x, dir.y);
                entry->rotation = torqueYawQuaternion(yaw);
                entry->hasRotation = true;
            }
            const uint32_t currTick = bs.readRangedU32(0, 511);
            float excessVel = 0.0f;
            Vec3 excessDir{0, 0, 0};
            if (bs.readFlag()) {
                bs.readInt(10); bs.readRangedU32(0, 7); // source
                if (bs.readFlag()) {
                    excessVel = (float)bs.readRangedU32(0, 255);
                    excessDir = bs.readNormalVector(7);
                }
            }
            // LinearProjectile ghosts carry the initial state; the client
            // flies the segment (createSegments) from here.
            if (entry) {
                entry->linearStart = entry->position;
                entry->linearDir = dir;
                entry->linearExcess = {excessDir.x * excessVel, excessDir.y * excessVel,
                                       excessDir.z * excessVel};
                entry->linearCurrTick = (int)currTick;
                entry->hasLinearFlight = true;
                entry->linearSegmentValid = false;
                entry->clientExploded = false;
            }
            if (bs.readFlag()) bs.readInt(10); // vehicleObject
        }
    } else { // non-initial: explosion
        Vec3 expPos = bs.readCompressedPoint(cp);
        Vec3 normal = bs.readNormalVector(bs.legacy24834() ? 10 : 14);
        bs.readFlag();
        DemoParser::s_pendingExplosions.push_back({expPos, normal, 0.0f,
            entry ? entry->datablockId : -1, false, entry && entry->clientExploded});
        if (entry) entry->exploded = true;
    }
}

static void readSeekerProjectileData(BitStream& bs, bool isInitial, const Vec3&, GhostEntry* entry) {
    readGameBaseData(bs, isInitial, entry);
    // SeekerProjectile::unpackUpdate. The client coasts the missile on the
    // transmitted velocity between updates.
    auto setFlight = [&](const Vec3& pos, const Vec3& vel) {
        if (!entry) return;
        entry->position = pos;
        entry->velocity = vel;
        entry->hasVelocity = true;
        entry->ballisticSentPos = pos;
        entry->ballisticSentVel = vel;
        entry->hasBallistic = entry->ballisticFresh = entry->ballisticCoast = true;
    };
    auto readTarget = [&]() {
        if (bs.readFlag()) {
            if (!bs.readFlag()) bs.readPoint3F(); // target direction
            else bs.readInt(11);                  // target ghost
        }
    };
    const bool fullState = bs.readFlag();
    if (!fullState) {
        if (bs.readFlag()) { // explode(position, normal)
            const Vec3 expPos = bs.readPoint3F();
            const Vec3 normal = bs.readPoint3F();
            DemoParser::s_pendingExplosions.push_back({expPos, normal, 0.0f,
                entry ? entry->datablockId : -1, false, entry && entry->clientExploded});
            if (entry) entry->exploded = true;
            return;
        }
        const Vec3 pos = bs.readPoint3F();
        const Vec3 vel = bs.readPoint3F();
        setFlight(pos, vel);
        readTarget();
        return;
    }
    const Vec3 pos = bs.readPoint3F();
    const Vec3 vel = bs.readPoint3F();
    bs.readPoint3F(); // orientation
    setFlight(pos, vel);
    if (entry) { entry->ballisticTime = 0.0f; entry->ballisticStopped = false; entry->clientExploded = false; }
    if (bs.readFlag()) { bs.readInt(11); bs.readInt(3); } // source object, slot
    readTarget();
    bs.readFlag(); // timeout reset
}

// ─── Scene ghosts ────────────────────────────────────────────
// SceneObject ghosts (terrain, interiors, statics, sky, sun, water, mission
// area) carry what the client builds its world from. Their initial update is
// kept in mission-file form so the world loader reads it like a .mis object.
static std::string sceneFloats(std::initializer_list<float> values) {
    std::string out;
    char buf[32];
    for (float value : values) {
        snprintf(buf, sizeof(buf), "%.9g", value);
        if (!out.empty()) out += ' ';
        out += buf;
    }
    return out;
}

static void setSceneProp(GhostEntry* entry, const char* name, std::string value) {
    if (!entry) return;
    for (auto& prop : entry->sceneProps)
        if (prop.first == name) { prop.second = std::move(value); return; }
    entry->sceneProps.emplace_back(name, std::move(value));
}

// A row-major MatrixF as the mission's position and rotation (AngAxisF of
// QuatF::set(MatrixF), degrees) plus scale.
static void setSceneTransform(GhostEntry* entry, const float* m, const Vec3& scale) {
    if (!entry) return;
    auto at = [&](int r, int c) { return m[r * 4 + c]; };
    float q[4]; // x y z w
    const float trace = at(0, 0) + at(1, 1) + at(2, 2);
    if (trace > 0.0f) {
        float t = std::sqrt(trace + 1.0f);
        q[3] = t * 0.5f;
        t = 0.5f / t;
        q[0] = (at(1, 2) - at(2, 1)) * t;
        q[1] = (at(2, 0) - at(0, 2)) * t;
        q[2] = (at(0, 1) - at(1, 0)) * t;
    } else {
        int i = 0;
        if (at(1, 1) > at(0, 0)) i = 1;
        if (at(2, 2) > at(i, i)) i = 2;
        const int j = (i + 1) % 3, k = (j + 1) % 3;
        float t = std::sqrt((at(i, i) - (at(j, j) + at(k, k))) + 1.0f);
        q[i] = t * 0.5f;
        t = 0.5f / t;
        q[j] = (at(i, j) + at(j, i)) * t;
        q[k] = (at(i, k) + at(k, i)) * t;
        q[3] = (at(j, k) - at(k, j)) * t;
    }
    const float w = std::clamp(q[3], -1.0f, 1.0f);
    const float angle = std::acos(w) * 2.0f;
    const float sinHalf = std::sqrt(std::max(0.0f, 1.0f - w * w));
    Vec3 axis{1.0f, 0.0f, 0.0f};
    if (sinHalf != 0.0f) axis = {q[0] / sinHalf, q[1] / sinHalf, q[2] / sinHalf};
    setSceneProp(entry, "position", sceneFloats({at(0, 3), at(1, 3), at(2, 3)}));
    setSceneProp(entry, "rotation", sceneFloats({axis.x, axis.y, axis.z, angle * 180.0f / 3.14159265358979f}));
    setSceneProp(entry, "scale", sceneFloats({scale.x, scale.y, scale.z}));
}

static void readSkyData(BitStream& bs, bool, const Vec3&, GhostEntry* entry) {
    // Sky::unpackUpdate (retail layout, as the reference parser decodes it).
    if (bs.readFlag()) {
        setSceneProp(entry, "materialList", bs.readString());
        const float fr = bs.readF32(), fg = bs.readF32(), fb = bs.readF32();
        setSceneProp(entry, "fogColor", sceneFloats({fr, fg, fb, 1.0f}));
        const uint32_t fogCount = bs.readU32();
        if (fogCount > 64) { bs.skipBits(bs.getRemainingBits()); return; }
        setSceneProp(entry, "useSkyTextures", bs.readBool() ? "1" : "0");
        setSceneProp(entry, "renderBottomTexture", bs.readBool() ? "1" : "0");
        const float sr = bs.readF32(), sg = bs.readF32(), sb = bs.readF32();
        setSceneProp(entry, "SkySolidColor", sceneFloats({sr, sg, sb, 1.0f}));
        setSceneProp(entry, "windEffectPrecipitation", bs.readBool() ? "1" : "0");
        for (uint32_t i = 0; i < fogCount; ++i) {
            float v[6];
            for (float& value : v) value = bs.readF32();
            if (i < 3) {
                const std::string n = std::to_string(i + 1);
                setSceneProp(entry, ("fogVolume" + n).c_str(), sceneFloats({v[0], v[1], v[2]}));
                setSceneProp(entry, ("fogVolumeColor" + n).c_str(), sceneFloats({v[3], v[4], v[5], 1.0f}));
            }
        }
        for (int i = 0; i < 3; ++i) {
            const std::string texture = bs.readString();
            const float height = bs.readF32(), speed = bs.readF32();
            setSceneProp(entry, ("cloudText" + std::to_string(i + 1)).c_str(), texture);
            setSceneProp(entry, ("cloudHeightPer[" + std::to_string(i) + "]").c_str(), sceneFloats({height}));
            setSceneProp(entry, ("cloudSpeed" + std::to_string(i + 1)).c_str(), sceneFloats({speed}));
        }
        const Vec3 wind = bs.readPoint3F();
        setSceneProp(entry, "windVelocity", sceneFloats({wind.x, wind.y, wind.z}));
        setSceneProp(entry,"stormFogVolume",std::to_string(bs.readU32()));
        if (bs.readFlag()) {
            const float current=bs.readF32(),duration=bs.readF32();
            const uint32_t state=bs.readU32(),elapsed=bs.readU32();
            const float target=bs.readF32();
            setSceneProp(entry,"stormFogPercentage",sceneFloats({current}));
            setSceneProp(entry,"stormFogTime",sceneFloats({duration}));
            setSceneProp(entry,"stormFogState",std::to_string(state));
            setSceneProp(entry,"stormFogElapsed",std::to_string(elapsed));
            setSceneProp(entry,"stormFogEndPercentage",sceneFloats({target}));
        }
    }
    if (bs.readFlag()) setSceneProp(entry,"stormCloudsOn",bs.readBool()?"1":"0");
    if (bs.readFlag()) setSceneProp(entry,"stormFogOn",bs.readBool()?"1":"0");
    if (bs.readFlag()) {
        const float visible = bs.readF32(), fog = bs.readF32();
        setSceneProp(entry, "visibleDistance", sceneFloats({visible}));
        setSceneProp(entry, "fogDistance", sceneFloats({fog}));
    }
    if (bs.readFlag()) {
        const uint32_t state=bs.readU32();
        const float duration=bs.readF32();
        setSceneProp(entry,"stormCloudState",std::to_string(state));
        setSceneProp(entry,"stormCloudTime",sceneFloats({duration}));
    }
    if (bs.readFlag()) {
        const float target=bs.readF32(),duration=bs.readF32();
        const uint32_t volume=bs.readU32();
        setSceneProp(entry,"stormFogEndPercentage",sceneFloats({target}));
        setSceneProp(entry,"stormFogTime",sceneFloats({duration}));
        setSceneProp(entry,"stormFogVolume",std::to_string(volume));
    }
    if (bs.readFlag()) {
        const uint32_t realFog=bs.readU32();
        const float maximum=bs.readF32(),minimum=bs.readF32(),speed=bs.readF32();
        setSceneProp(entry,"realFog",std::to_string(realFog));
        setSceneProp(entry,"realFogMax",sceneFloats({maximum}));
        setSceneProp(entry,"realFogMin",sceneFloats({minimum}));
        setSceneProp(entry,"realFogSpeed",sceneFloats({speed}));
    }
    if (bs.readFlag()) {
        const Vec3 wind = bs.readPoint3F();
        setSceneProp(entry, "windVelocity", sceneFloats({wind.x, wind.y, wind.z}));
    }
}

static void readSunData(BitStream& bs, bool, const Vec3&, GhostEntry* entry) {
    if (bs.readFlag()) {
        for (int i = 0; i < 5; ++i) {
            const std::string texture = bs.readString();
            setSceneProp(entry, ("texture[" + std::to_string(i) + "]").c_str(), texture);
        }
    }
    if (bs.readFlag()) {
        float v[19];
        for (float& value : v) value = bs.readF32();
        setSceneProp(entry, "direction", sceneFloats({v[0], v[1], v[2]}));
        setSceneProp(entry, "color", sceneFloats({v[3], v[4], v[5], v[6]}));
        setSceneProp(entry, "ambient", sceneFloats({v[7], v[8], v[9], v[10]}));
        setSceneProp(entry, "lensFlareScale", sceneFloats({v[11]}));
        setSceneProp(entry, "lensFlareIntensity", sceneFloats({v[12]}));
        setSceneProp(entry, "frontFlareSize", sceneFloats({v[13]}));
        setSceneProp(entry, "backFlareSize", sceneFloats({v[14]}));
        setSceneProp(entry, "flareColor", sceneFloats({v[15], v[16], v[17], v[18]}));
    }
}

static void readLightningData(BitStream& bs, bool isInitial, const Vec3&, GhostEntry* entry) {
    readGameBaseData(bs, isInitial, entry);
    if (bs.readFlag()) { // InitialUpdateMask
        const Vec3 position = bs.readPoint3F();
        const Vec3 scale = bs.readPoint3F();
        if (entry) entry->position = position;
        setSceneProp(entry, "position", sceneFloats({position.x, position.y, position.z}));
        setSceneProp(entry, "scale", sceneFloats({scale.x, scale.y, scale.z}));
        setSceneProp(entry, "strikeWidth", sceneFloats({bs.readF32()}));
        setSceneProp(entry, "chanceToHitTarget", sceneFloats({bs.readF32()}));
        setSceneProp(entry, "strikeRadius", sceneFloats({bs.readF32()}));
        setSceneProp(entry, "boltStartRadius", sceneFloats({bs.readF32()}));
        const float r = bs.readF32(), g = bs.readF32(), b = bs.readF32();
        setSceneProp(entry, "color", sceneFloats({r, g, b, 1.0f}));
        const float fr = bs.readF32(), fg = bs.readF32(), fb = bs.readF32();
        setSceneProp(entry, "fadeColor", sceneFloats({fr, fg, fb, 1.0f}));
        setSceneProp(entry, "useFog", bs.readInt(8) != 0 ? "1" : "0");
        // Lightning::strikesPerMinute is a U32 on the wire.
        setSceneProp(entry, "strikesPerMinute", std::to_string(bs.readU32()));
    }
}

static void readMissionAreaData(BitStream& bs, GhostEntry* entry) {
    if (bs.readFlag()) {
        const int32_t x = bs.readS32(), y = bs.readS32(), w = bs.readS32(), h = bs.readS32();
        setSceneProp(entry, "area", std::to_string(x) + " " + std::to_string(y) + " " +
                                    std::to_string(w) + " " + std::to_string(h));
        setSceneProp(entry, "flightCeiling", sceneFloats({bs.readF32()}));
        setSceneProp(entry, "flightCeilingRange", sceneFloats({bs.readF32()}));
    }
}

static void readPhysicalZoneData(BitStream& bs, bool, const Vec3&, GhostEntry* entry) {
    if (!bs.readFlag()) {
        const bool active = bs.readFlag();
        if (entry) entry->physicalZone.active = active;
        return;
    }
    GhostEntry::PhysicalZoneState zone;
    const float* matrix = (const float*)bs.readMatrixF();
    std::copy(matrix, matrix + 16, zone.transform);
    zone.scale = bs.readPoint3F();
    const uint32_t pointCount = bs.readU32();
    if (pointCount > 4096) { bs.readFlag(); return; }
    for (uint32_t i = 0; i < pointCount; ++i) zone.points.push_back(bs.readPoint3F());
    const uint32_t planeCount = bs.readU32();
    if (planeCount > 4096) { bs.readFlag(); return; }
    for (uint32_t i = 0; i < planeCount; ++i) {
        std::array<float, 4> plane{};
        for (float& v : plane) v = bs.readF32();
        zone.planes.push_back(plane);
    }
    const uint32_t edgeCount = bs.readU32();
    if (edgeCount > 4096) { bs.readFlag(); return; }
    for (uint32_t i = 0; i < edgeCount; ++i)
        for (int j = 0; j < 4; ++j) bs.readU32();
    zone.velocityMod = bs.readF32();
    zone.gravityMod = bs.readF32();
    zone.appliedForce = bs.readPoint3F();
    zone.active = bs.readFlag();
    zone.valid = true;
    if (entry) entry->physicalZone = std::move(zone);
}

static void readForceFieldBareData(BitStream& bs, bool isInitial, const Vec3&, GhostEntry* entry) {
    // ForceFieldBare::unpackUpdate.
    readGameBaseData(bs, isInitial, entry);
    auto readTransform = [&]() {
        const auto at = bs.readAffineTransform();
        const Vec3 scale = bs.readPoint3F();
        if (!entry) return;
        entry->position = at.position;
        entry->rotation = at.rotation;
        entry->hasRotation = true;
        // QuatF::setMatrix (m_quatF_set_matF, row-major).
        const float qx = at.rotation.x, qy = at.rotation.y, qz = at.rotation.z, qw = at.rotation.w;
        const float xx = qx * qx, yy = qy * qy, zz = qz * qz, xy = qx * qy, xz = qx * qz,
                    yz = qy * qz, wx = qw * qx, wy = qw * qy, wz = qw * qz;
        const float m[16] = {1 - 2 * (yy + zz), 2 * (xy + wz), 2 * (xz - wy), at.position.x,
                             2 * (xy - wz), 1 - 2 * (xx + zz), 2 * (yz + wx), at.position.y,
                             2 * (xz + wy), 2 * (yz - wx), 1 - 2 * (xx + yy), at.position.z,
                             0, 0, 0, 1};
        setSceneTransform(entry, m, scale);
    };
    if (bs.readFlag()) readTransform();          // InitialUpdateMask
    else if (bs.readFlag()) readTransform();     // TransformMask
    if (bs.readFlag()) {                         // StateChangeMask
        const int state = bs.readInt(2);
        uint32_t position = 0;
        if (state == 1 || state == 2) position = bs.readU32();
        if (entry) {
            entry->forceFieldState = state;
            entry->forceFieldPosition = position;
            ++entry->forceFieldStateUpdates;
        }
    }
}

static void readTSStaticData(BitStream& bs, bool, const Vec3&, GhostEntry* entry) {
    // TSStatic::unpackUpdate: transform, scale and shape name, always.
    float m[16];
    const float* read = (const float*)bs.readMatrixF();
    std::copy(read, read + 16, m);
    const Vec3 scale = bs.readPoint3F();
    const std::string shapeName = bs.readString();
    setSceneTransform(entry, m, scale);
    setSceneProp(entry, "shapeName", shapeName);
}

static void readAudioEmitterData(BitStream& bs, GhostEntry* entry) {
    // AudioEmitter::unpackUpdate; the mission-file field names.
    bs.readFlag(); // initial update
    if (bs.readFlag()) {
        const Vec3 position = bs.readPoint3F();
        bs.readF32(); bs.readF32(); bs.readF32(); bs.readFlag(); // rotation
        setSceneProp(entry, "position", sceneFloats({position.x, position.y, position.z}));
        if (entry) entry->position = position;
    }
    if (bs.readFlag()) setSceneProp(entry, "audioProfileId", bs.readFlag() ? std::to_string(bs.readInt(11)) : "0");
    if (bs.readFlag()) setSceneProp(entry, "audioDescriptionId", bs.readFlag() ? std::to_string(bs.readInt(11)) : "0");
    if (bs.readFlag()) setSceneProp(entry, "fileName", bs.readString());
    if (bs.readFlag()) setSceneProp(entry, "useProfileDescription", bs.readFlag() ? "1" : "0");
    if (bs.readFlag()) setSceneProp(entry, "volume", sceneFloats({bs.readF32()}));
    if (bs.readFlag()) setSceneProp(entry, "isLooping", bs.readFlag() ? "1" : "0");
    if (bs.readFlag()) setSceneProp(entry, "is3D", bs.readFlag() ? "1" : "0");
    if (bs.readFlag()) setSceneProp(entry, "minDistance", sceneFloats({bs.readF32()}));
    if (bs.readFlag()) setSceneProp(entry, "maxDistance", sceneFloats({bs.readF32()}));
    if (bs.readFlag()) bs.readS32(); // cone inside angle
    if (bs.readFlag()) bs.readS32(); // cone outside angle
    if (bs.readFlag()) bs.readF32(); // cone outside volume
    if (bs.readFlag()) bs.readPoint3F(); // cone vector
    if (bs.readFlag()) setSceneProp(entry, "loopCount", std::to_string(bs.readS32()));
    if (bs.readFlag()) setSceneProp(entry, "minLoopGap", std::to_string(bs.readS32()));
    if (bs.readFlag()) setSceneProp(entry, "maxLoopGap", std::to_string(bs.readS32()));
    if (bs.readFlag()) bs.readS32(); // audio type
    if (bs.readFlag()) bs.readFlag(); // outside ambient
}

static void readTerrainBlockData(BitStream& bs, bool isInitial, const Vec3&, GhostEntry* entry) {
    auto readRuns = [&]() {
        const uint32_t count = bs.readU32();
        if (count > (uint32_t)(bs.getRemainingBits() / 32)) { bs.skipBits(bs.getRemainingBits()); return std::string(); }
        std::string runs;
        for (uint32_t i = 0; i < count; ++i) {
            if (!runs.empty()) runs += ' ';
            runs += std::to_string(bs.readU32());
        }
        return runs;
    };
    if (bs.readFlag()) { // InitMask
        bs.readU32(); // CRC
        setSceneProp(entry, "terrainFile", bs.readString());
        setSceneProp(entry, "detailTexture", bs.readString());
        const uint32_t squareSize = bs.readU32();
        setSceneProp(entry, "squareSize", std::to_string(squareSize));
        setSceneProp(entry, "emptySquares", readRuns());
        // TerrainBlock::onAdd centres the block: -squareSize * BlockSize / 2.
        const float corner = -(float)squareSize * 128.0f;
        setSceneProp(entry, "position", sceneFloats({corner, corner, 0.0f}));
    } else if (bs.readFlag()) { // EmptyMask
        setSceneProp(entry, "emptySquares", readRuns());
    }
}

static void readWaterBlockData(BitStream& bs, bool, const Vec3&, GhostEntry* entry) {
    // WaterBlock::unpackUpdate: everything, always.
    const Vec3 position = bs.readPoint3F();
    const float qx = bs.readF32(), qy = bs.readF32(), qz = bs.readF32();
    float qw = sqrtf(fmaxf(0, 1.0f - (qx * qx + qy * qy + qz * qz)));
    if (bs.readFlag()) qw = -qw;
    const Vec3 scale = bs.readPoint3F();
    const std::string surface = bs.readString(), envMap = bs.readString();
    const std::string submerge0 = bs.readString(), submerge1 = bs.readString();
    const int32_t liquidType = bs.readS32();
    const float density = bs.readF32(), viscosity = bs.readF32();
    const float waveMagnitude = bs.readF32(), surfaceOpacity = bs.readF32();
    const float envMapIntensity = bs.readF32();
    const bool removeWetEdges = bs.readU8() != 0;
    if (bs.readFlag()) bs.readInt(11); // audio environment
    if (entry) {
        entry->position = position;
        entry->rotation = {qx, qy, qz, qw};
        entry->hasRotation = true;
        // The quaternion as a MatrixF (m_quatF_set_matF, row-major).
        const float xx = qx * qx, yy = qy * qy, zz = qz * qz, xy = qx * qy, xz = qx * qz,
                    yz = qy * qz, wx = qw * qx, wy = qw * qy, wz = qw * qz;
        const float m[16] = {1 - 2 * (yy + zz), 2 * (xy + wz), 2 * (xz - wy), position.x,
                             2 * (xy - wz), 1 - 2 * (xx + zz), 2 * (yz + wx), position.y,
                             2 * (xz + wy), 2 * (yz - wx), 1 - 2 * (xx + yy), position.z,
                             0, 0, 0, 1};
        setSceneTransform(entry, m, scale);
        setSceneProp(entry, "surfaceTexture", surface);
        setSceneProp(entry, "envMapTexture", envMap);
        setSceneProp(entry, "submergeTexture[0]", submerge0);
        setSceneProp(entry, "submergeTexture[1]", submerge1);
        setSceneProp(entry, "liquidType", std::to_string(liquidType));
        setSceneProp(entry, "density", sceneFloats({density}));
        setSceneProp(entry, "viscosity", sceneFloats({viscosity}));
        setSceneProp(entry, "waveMagnitude", sceneFloats({waveMagnitude}));
        setSceneProp(entry, "surfaceOpacity", sceneFloats({surfaceOpacity}));
        setSceneProp(entry, "envMapIntensity", sceneFloats({envMapIntensity}));
        setSceneProp(entry, "removeWetEdges", removeWetEdges ? "1" : "0");
    }
}

static void readVehicleBlockerData(BitStream& bs) {
    bs.readMatrixF();
    bs.readPoint3F();
    bs.readPoint3F();
}

static void readInteriorData(BitStream& bs, bool, const Vec3&, GhostEntry* entry) {
    auto readTransform = [&]() {
        float m[16];
        Vec3 position;
        const float* read = (const float*)bs.readMatrixF(&position);
        std::copy(read, read + 16, m);
        const Vec3 scale = bs.readPoint3F();
        if (entry) entry->position = position;
        setSceneTransform(entry, m, scale);
    };
    if (bs.readFlag()) { // InitMask - full initial state
        bs.readU32(); // CRC
        setSceneProp(entry, "interiorFile", bs.readString());
        setSceneProp(entry, "showTerrainInside", bs.readFlag() ? "1" : "0");
        readTransform();
        const bool alarm = bs.readFlag();
        if (entry) entry->interiorAlarm = alarm;
        setSceneProp(entry, "skinBase", bs.readString());
        if (bs.readFlag()) bs.readInt(11);
        if (bs.readFlag()) bs.readInt(11);
    } else { // normal update
        if (bs.readFlag()) readTransform();
        const bool alarm = bs.readFlag();
        if (entry) entry->interiorAlarm = alarm;
        if (bs.readFlag()) setSceneProp(entry, "skinBase", bs.readString());
        if (bs.readFlag()) {
            if (bs.readFlag()) bs.readInt(11);
            if (bs.readFlag()) bs.readInt(11);
        }
    }
}

// ─── Ghost data dispatch ──────────────────────────────────────
// Dispatch by class name string (from tagged strings).
// Also checks default class ID indices as fallback for unnamed classes.
// Returns true if the class was known and data was read, false if unknown.
static bool readGhostClassData(BitStream& bs, int classId, bool isInitial, const Vec3& cp, GhostEntry* entry) {
    std::string cn = entry ? entry->className : "";
    bool known = true;
    if (ObserverParity::isPlayerClass(cn)) readPlayerData(bs, isInitial, cp, entry);
    else if (cn == "Vehicle") readVehicleData(bs, isInitial, cp, entry);
    else if (cn == "FlyingVehicle") readFlyingVehicleData(bs, isInitial, cp, entry);
    else if (cn == "HoverVehicle") readHoverVehicleData(bs, isInitial, cp, entry);
    else if (cn == "WheeledVehicle") readWheeledVehicleData(bs, isInitial, cp, entry);
    else if (cn == "StaticShape" || cn == "ScopeAlwaysShape"
        || cn == "Generator" || cn == "Sensor"
        || cn == "Vehicle Pad" || cn == "Teleport Station"
        || cn == "Deployed" || cn == "transfer pad" || cn == "VehicleDrop")
        readStaticShapeData(bs, isInitial, cp, entry);
    else if (cn == "Turret") {
        readStaticShapeData(bs, isInitial, cp, entry);
        if (bs.readFlag()) { // CapacitorEnergy
            const float capacitor = bs.readFloat(8);
            if (entry) entry->capacitor = capacitor;
        }
        if (bs.readFlag()) return true; // control shortcut
        if (bs.readFlag()) {
            // phi (around the primary axis), then theta, then activation.
            const float phi = bs.readFloat(10);
            const float theta = bs.readFloat(10);
            const float activation = bs.readFloat(8);
            if (entry) {
                entry->turretPhi = phi;
                entry->turretTheta = theta;
                entry->turretActivation = activation;
                entry->hasTurretAim = true;
                entry->barrelYaw = phi * 6.28318530717958647692f;
                entry->barrelPitch = theta * 3.14159265358979323846f;
            }
        }
    }
    else if (cn == "Item" || cn == "mine") readItemData(bs, isInitial, cp, entry);
    else if (cn == "BeaconObject") readBeaconObjectData(bs, isInitial, cp, entry);
    else if (cn == "Camera") readCameraData(bs, isInitial, cp, entry);
    else if (cn == "Marker") readMarkerData(bs, false, cp, entry);
    else if (cn == "MissionMarker") readMissionMarkerData(bs, isInitial, cp, entry);
    else if (cn == "MissionArea") readMissionAreaData(bs, entry);
    else if (cn == "Splash") {
        readGameBaseData(bs, isInitial, entry);
        if (bs.readFlag()) {
            if (entry) entry->position = bs.readPoint3F();
            else bs.readPoint3F();
        }
    }
    else if (cn == "Shockwave") {
        readGameBaseData(bs, isInitial, entry);
        if (bs.readFlag()) {
            if (entry) entry->position = bs.readPoint3F();
            else bs.readPoint3F();
            bs.readPoint3F();
        }
    }
    else if (cn == "ParticleEmissionDummy") {
        readGameBaseData(bs, isInitial, entry);
        float m[16];
        Vec3 position;
        const float* read = (const float*)bs.readMatrixF(&position);
        std::copy(read, read + 16, m);
        const Vec3 scale = bs.readPoint3F();
        if (entry) entry->position = position;
        setSceneTransform(entry, m, scale);
        // The emitter's up axis (the transform's z column).
        setSceneProp(entry, "emitterAxis", sceneFloats({m[2], m[6], m[10]}));
        if (bs.readFlag()) setSceneProp(entry, "emitterId", std::to_string(bs.readInt(11)));
    }
    else if (cn == "Trigger") {
        bs.readU32();
    }
    else if (cn == "PhysicalZone") readPhysicalZoneData(bs, isInitial, cp, entry);
    else if (cn == "WayPoint") readWayPointData(bs, isInitial, cp, entry);
    else if (cn == "SpawnSphere") readSpawnSphereData(bs, isInitial, cp, entry);
    else if (cn == "Debris") readDebrisData(bs, isInitial, cp, entry);
    else if (cn == "Projectile")
        readProjectileData(bs, isInitial, cp, entry);
    else if (cn == "ELFProjectile") readELFProjectileData(bs, isInitial, cp, entry);
    else if (cn == "EnergyProjectile" || cn == "FlareProjectile")
        readGrenadeData(bs, isInitial, cp, entry);
    else if (cn == "RepairProjectile") readRepairProjectileData(bs, isInitial, cp, entry);
    else if (cn == "BombProjectile") readBombProjectileData(bs, isInitial, cp, entry);
    else if (cn == "GrenadeProjectile") readGrenadeData(bs, isInitial, cp, entry);
    else if (cn == "LinearProjectile" || cn == "TracerProjectile" || cn == "LinearFlareProjectile")
        readLinearProjectileData(bs, isInitial, cp, entry);
    else if (cn == "SeekerProjectile") readSeekerProjectileData(bs, isInitial, cp, entry);
    else if (cn == "SniperProjectile") readSniperProjectileData(bs, isInitial, entry);
    else if (cn == "ShockLanceProjectile") readShockLanceProjectileData(bs, isInitial, entry);
    else if (cn == "Sky") readSkyData(bs, isInitial, cp, entry);
    else if (cn == "Sun") readSunData(bs, isInitial, cp, entry);
    else if (cn == "Lightning") readLightningData(bs, isInitial, cp, entry);
    else if (cn == "Precipitation") {
        // Precipitation::unpackUpdate.
        readGameBaseData(bs, isInitial, entry);
        auto nextStormSerial=[&]() {
            int serial=0;
            if (entry) for (const auto& prop:entry->sceneProps)
                if (prop.first=="stormSerial") { serial=std::atoi(prop.second.c_str()); break; }
            setSceneProp(entry,"stormSerial",std::to_string(serial+1));
        };
        if (bs.readFlag()) { // InitMask
            setSceneProp(entry, "percentage", sceneFloats({bs.readF32()}));
            const int colorCount = bs.readS32();
            if (colorCount < 0 || colorCount > 3) {
                Console::instance().printf(LogLevel::Error,
                    "%s: invalid precipitation color count %d", t_logTag, colorCount);
                return false;
            }
            for (int i = 0; i < colorCount; ++i) {
                // Stream::write(ColorF) sends a ColorI.
                const float r = bs.readU8() / 255.0f, g = bs.readU8() / 255.0f;
                const float b = bs.readU8() / 255.0f, a = bs.readU8() / 255.0f;
                setSceneProp(entry, ("color" + std::to_string(i + 1)).c_str(), sceneFloats({r, g, b, a}));
            }
            setSceneProp(entry, "offsetSpeed", sceneFloats({bs.readF32()}));
            setSceneProp(entry, "minVelocity", sceneFloats({bs.readF32()}));
            setSceneProp(entry, "maxVelocity", sceneFloats({bs.readF32()}));
            setSceneProp(entry, "maxNumDrops", std::to_string(bs.readS32()));
            // mRadius is an S32 (maxRadius, TypeS32).
            setSceneProp(entry, "maxRadius", std::to_string(bs.readS32()));
            if (bs.readFlag()) {
                setSceneProp(entry,"stormCurrentTime",sceneFloats({bs.readF32()}));
                setSceneProp(entry,"stormEndPercentage",sceneFloats({bs.readF32()}));
                setSceneProp(entry,"stormTime",sceneFloats({bs.readF32()}));
                nextStormSerial();
            }
        }
        if (bs.readFlag()) setSceneProp(entry, "stormShow", bs.readBool() ? "1" : "0");
        if (bs.readFlag()) {
            setSceneProp(entry,"stormEndPercentage",sceneFloats({bs.readF32()}));
            setSceneProp(entry,"stormTime",sceneFloats({bs.readF32()}));
            setSceneProp(entry,"stormCurrentTime",sceneFloats({0.0f}));
            nextStormSerial();
        }
        if (bs.readFlag()) {
            setSceneProp(entry, "percentage", sceneFloats({bs.readF32()}));
            int revision=0;
            if (entry) for (const auto& prop:entry->sceneProps)
                if (prop.first=="percentageRevision") { revision=std::atoi(prop.second.c_str()); break; }
            setSceneProp(entry,"percentageRevision",std::to_string(revision+1));
        }
    }
    else if (cn == "StationFXPersonal" || cn == "StationFXVehicle") {
        readGameBaseData(bs, isInitial, entry);
        // InitialUpdateMask: optional station object reference.
        if (bs.readFlag() && bs.readFlag()) bs.readRangedU32(0, 1024);
    }
    else if (cn == "TargetProjectile") readTargetProjectileData(bs, isInitial, entry);
    else if (cn == "TSStatic") readTSStaticData(bs, isInitial, cp, entry);
    else if (cn == "FireballAtmosphere") {
        // FireballAtmosphere::unpackUpdate.
        readGameBaseData(bs, isInitial, entry);
        if (bs.readFlag()) {
            setSceneProp(entry, "dropRadius", sceneFloats({bs.readF32()}));
            setSceneProp(entry, "dropsPerMinute", sceneFloats({bs.readF32()}));
            setSceneProp(entry, "maxDropAngle", sceneFloats({bs.readF32()}));
            setSceneProp(entry, "minDropAngle", sceneFloats({bs.readF32()}));
            setSceneProp(entry, "startVelocity", sceneFloats({bs.readF32()}));
            setSceneProp(entry, "dropHeight", sceneFloats({bs.readF32()}));
            const float x = bs.readF32(), y = bs.readF32(), z = bs.readF32();
            setSceneProp(entry, "dropDir", sceneFloats({x, y, z}));
        }
    }
    else if (cn == "AudioEmitter") readAudioEmitterData(bs, entry);
    else if (cn == "VehicleBlocker") readVehicleBlockerData(bs);
    else if (cn == "AIObjective") {
        readShapeBaseData(bs, isInitial, entry);
        if (bs.readFlag()) {
            if (entry) {
                entry->position = bs.readPoint3F();
                const float qx = bs.readF32();
                const float qy = bs.readF32();
                const float qz = bs.readF32();
                float qw = sqrtf(fmaxf(0, 1.0f - (qx*qx + qy*qy + qz*qz)));
                if (bs.readFlag()) qw = -qw;
                entry->rotation = {qx, qy, qz, qw};
                entry->hasRotation = true;
            } else {
                bs.readPoint3F();
                bs.readF32(); bs.readF32(); bs.readF32(); bs.readFlag();
            }
            bs.readPoint3F();
        }
        bs.readFlag();
    }
    else if (cn == "TerrainBlock") readTerrainBlockData(bs, isInitial, cp, entry);
    else if (cn == "WaterBlock") readWaterBlockData(bs, isInitial, cp, entry);
    else if (cn == "ForceFieldBare") readForceFieldBareData(bs, isInitial, cp, entry);
    else if (cn == "InteriorInstance") readInteriorData(bs, isInitial, cp, entry);
    else if (cn == "ShapeBase") readShapeBaseData(bs, isInitial, entry);
    else if (cn == "GameBase") readGameBaseData(bs, isInitial, entry);
    else known = false;

    if (!known) {
        Console::instance().printf(LogLevel::Warn,
            "%s: unsupported ghost payload class=%d name='%s' initial=%d bit=%d; "
            "payload left unconsumed", t_logTag,
            classId, cn.empty() ? "<unknown>" : cn.c_str(), isInitial ? 1 : 0,
            bs.getCurPos());
        return false;
    }
    // A decoded ghost payload establishes a position even when that position
    // is the valid world origin. Do not make renderers infer validity from
    // the coordinate value.
    // A WayPoint has no drawable position until its MissionMarker transform
    // arrives; a name-only or visibility update must not create one at (0,0,0).
    if (entry && cn != "WayPoint") entry->hasPosition = true;
    return true;
}

void DemoParser::readGhosts(BitStream& bs, std::vector<GhostUpdate>& outGhosts, int seqNumber,
                            const Vec3* compressionPoint,
                            std::vector<V12::ObserverDemoRecording::GhostRecord>* lifetime) {
    using Operation = V12::ObserverDemoRecording::GhostRecord::Operation;
    const auto noteLifetime = [&](int index, unsigned begin, Operation operation) {
        if (lifetime && !bs.isError())
            lifetime->push_back({static_cast<unsigned>(index), begin,
                                 static_cast<unsigned>(bs.getCurPos()), operation});
    };
    const Vec3 cp = compressionPoint ? *compressionPoint : Vec3{};
    if (!bs.readFlag()) return;
    int idSize = bs.readInt(3) + 3;
    if (bs.isError() || idSize > T2Demo::GhostIdBitSize) {
        Console::instance().printf(LogLevel::Error,
            "%s: malformed ghost section seq=%d at bit=%d: invalid id width=%d", logTag(),
            seqNumber, bs.getCurPos(), idSize);
        return;
    }
    int maxGhosts = 1024;
    // The update being read when the stream runs out (the malformed report).
    int failIndex = -1, failClass = -1, failStart = -1;
    bool failNew = false;
    while (true) {
        const auto recordStart = static_cast<unsigned>(bs.getCurPos());
        if (!bs.readFlag() || bs.isError() || (int)outGhosts.size() >= maxGhosts) break;
        GhostUpdate gu{};
        gu.index = bs.readInt(idSize);
        if (bs.isError()) break;
        const bool deleted = bs.readFlag();
        if (bs.isError()) break;
        if (deleted) {
            gu.type = GhostUpdate::Delete;
            noteLifetime(gu.index, recordStart, Operation::Delete);
            ghostTracker.deleteGhost(gu.index);
            if (gu.index >= 0 && gu.index < 1024) ghostDeletedSeq_[gu.index] = packetsSeen_;
            continue;
        }
        bool isNew = !ghostTracker.hasGhost(gu.index);
        if (isNew) {
            gu.type = GhostUpdate::Create;
            gu.classId = readDemoGhostClass(bs);
            if (bs.isError()) break;
            if (!V12::ghostClassName((size_t)gu.classId))
                Console::instance().printf(LogLevel::Error,
                    "%s: first unknown packet ghost seq=%d index=%d class=%d bit=%d", logTag(),
                    seqNumber, gu.index, gu.classId, bs.getCurPos());
            std::string cn;
            if (const char* name = V12::ghostClassName((size_t)gu.classId)) cn = name;
            else
                cn = "Class" + std::to_string(gu.classId);
            ghostTracker.createGhost(gu.index, gu.classId, cn);
            if (gu.index >= 0 && gu.index < 1024) ghostCreatedSeq_[gu.index] = packetsSeen_;
        } else {
            gu.type = GhostUpdate::Update;
            auto* existing = ghostTracker.getGhost(gu.index);
            if (existing) gu.classId = existing->classId;
        }
        gu.updateBitsStart = bs.savePos();
        failIndex = gu.index;
        failClass = gu.classId;
        failStart = gu.updateBitsStart;
        failNew = isNew;
        GhostEntry* entry = ghostTracker.getMutableGhost(gu.index);
        const size_t blowUpsBefore = s_pendingBlowUps.size();
        bool known = readGhostClassData(bs, gu.classId, isNew, cp, entry);
        for (size_t i = blowUpsBefore; i < s_pendingBlowUps.size(); ++i) s_pendingBlowUps[i].ghostIndex = gu.index;
        if (!known) {
            if (isNew) ghostTracker.deleteGhost(gu.index);
            Console::instance().printf(LogLevel::Error,
                "%s: stopped ghost section block=%d seq=%d index=%d class=%d at bit=%d "
                "(previous index=%d class=%d bits=%d-%d); unknown payload boundary", logTag(),
                parsingBlockIndex_, seqNumber, gu.index, gu.classId, gu.updateBitsStart,
                outGhosts.empty() ? -1 : outGhosts.back().index,
                outGhosts.empty() ? -1 : outGhosts.back().classId,
                outGhosts.empty() ? -1 : outGhosts.back().updateBitsStart,
                outGhosts.empty() ? -1 : outGhosts.back().updateBitsEnd);
            // Ghost payloads are not length-delimited; the stream is desynced.
            bs.fail();
            break;
        }
        // A class reader can recognize the class but run out of bits in
        // its fields. Never count that record as a completed update.
        if (bs.isError()) {
            if (isNew) ghostTracker.deleteGhost(gu.index);
            s_pendingBlowUps.resize(blowUpsBefore);
            break;
        }
        gu.updateBitsEnd = bs.getCurPos();
        noteLifetime(gu.index, recordStart, isNew ? Operation::Create : Operation::Update);
        // A TargetMask update may have moved the ghost off its target.
        if (entry) applyTarget(*entry);
        outGhosts.push_back(gu);
        // A live Item update can end on the last bit of the datagram,
        // without a separate "more" flag. Only infer that boundary after
        // the entire known payload, never for creates or other classes.
        if (live_ && !isNew && bs.getRemainingBits() == 0 && entry && entry->className == "Item")
            break;
    }
    if (bs.isError()) {
        const bool known = failIndex >= 0 && failIndex < 1024;
        Console::instance().printf(LogLevel::Error,
            "%s: ghost %d history: created at packet %d, deleted at packet %d, reset at packet %d, now packet %d, %d ghosts tracked", logTag(),
            failIndex, known ? ghostCreatedSeq_[failIndex] : -1, known ? ghostDeletedSeq_[failIndex] : -1,
            ghostResetSeq_, packetsSeen_, (int)ghostTracker.getAllIndices().size());
        const char* failName = failClass >= 0 ? V12::ghostClassName((size_t)failClass) : nullptr;
        Console::instance().printf(LogLevel::Error,
            "%s: malformed ghost section seq=%d at bit=%d/%d after %zu updates "
            "(reading index=%d class=%d %s %s from bit %d; previous index=%d class=%d %s bits %d-%d)", logTag(),
            seqNumber, bs.getCurPos(), bs.getMaxPos(), outGhosts.size(), failIndex, failClass,
            failName ? failName : "?", failNew ? "create" : "update", failStart,
            outGhosts.empty() ? -1 : outGhosts.back().index, outGhosts.empty() ? -1 : outGhosts.back().classId,
            outGhosts.empty() ? "" : (V12::ghostClassName((size_t)outGhosts.back().classId)
                                          ? V12::ghostClassName((size_t)outGhosts.back().classId) : "?"),
            outGhosts.empty() ? -1 : outGhosts.back().updateBitsStart,
            outGhosts.empty() ? -1 : outGhosts.back().updateBitsEnd);
    } else if ((int)outGhosts.size() >= maxGhosts) {
        Console::instance().printf(LogLevel::Error,
            "%s: ghost section seq=%d exceeded %d updates at bit=%d", logTag(),
            seqNumber, maxGhosts, bs.getCurPos());
    }
}

bool DemoParser::applyProtocolHeader(const DnetHeader& dnet, bool& dispatchData) {
    if (dnet.connectSeqBit != (int)(connectSequence & 1))
        return false;
    if (dnet.ackByteCount > 4 || dnet.packetType > 2)
        return false;

    uint32_t seq = (uint32_t)dnet.seqNumber | (lastSeqRecvd & 0xfffffe00u);
    if (seq < lastSeqRecvd) seq += 0x200;
    if (lastSeqRecvd + 0x1f < seq)
        return false;

    uint32_t highestAck = (uint32_t)dnet.highestAck |
        (highestAckedSeq & 0xfffffe00u);
    if (highestAck < highestAckedSeq) highestAck += 0x200;
    if (lastSendSeq < highestAck)
        return false;

    uint32_t shift = (seq - lastSeqRecvd) & 0x1f;
    recvAckMask <<= shift;
    if (dnet.packetType == 0) recvAckMask |= 1;
    for (uint32_t ackSeq = highestAckedSeq + 1; ackSeq <= highestAck; ++ackSeq) {
        const uint32_t age = highestAck - ackSeq;
        if (age < 32 && (dnet.ackMask & (1u << age))) {
            lastRecvAckAck = lastSeqRecvdAtSend[ackSeq & 0x1f];
            connectionEstablished = true;
        }
    }
    if (seq - lastRecvAckAck > 0x20) lastRecvAckAck = seq - 0x20;
    highestAckedSeq = highestAck;
    dispatchData = lastSeqRecvd != seq && dnet.packetType == 0;
    lastSeqRecvd = seq;
    packetsParsed++;
    packetsSeen_++;
    return true;
}

// context.bin starts with a versioned ASCII header, followed by live block
// headers and incoming bytes up to (but excluding) packet.bin. A move needs
// only its tick, never the player's inputs. Send markers advance the ACK window.
void DemoParser::dumpPacketFault(const char* stage, int blockIndex) const {
    namespace fs = std::filesystem;
    const auto save = [&]() -> fs::path {
        if (blockIndex < 0 || blockIndex != blockCursor_ - 1 || blockStreamOffset < 2 ||
            size_t(blockStreamOffset) > decompressedSize) return {};
        const fs::path root = fs::path(faultDumpRoot_) / "packet-faults";
        std::error_code ec;
        fs::create_directories(root, ec);
        if (ec) return {};
        const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const auto dir = root / (std::to_string(timestamp) + "-" + stage + "-" + std::to_string(blockIndex));
        if (!fs::create_directory(dir, ec)) return {};
#ifndef _WIN32
        fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, ec);
        if (ec) return {};
#endif
        std::ofstream context(dir / "context.bin", std::ios::binary);
        context << "TORCHFAULT1 " << (connectSequence & 1u) << ' ' << blockIndex << ' ' << stage << '\n';
        const auto* cursor = decompressed;
        const auto* end = decompressed + blockStreamOffset;
        for (int index = 0; index <= blockIndex; ++index) {
            if (end - cursor < 2) return {};
            const int header = cursor[0] | (cursor[1] << 8);
            const int type = header >> 12, length = header & 0xfff;
            cursor += 2;
            if (end - cursor < length) return {};
            if (index == blockIndex) {
                if (type != T2Demo::BlockTypePacket || cursor + length != end) return {};
                std::ofstream packet(dir / "packet.bin", std::ios::binary);
                packet.write(reinterpret_cast<const char*>(cursor), length);
                packet.close();
                context.close();
                if (!packet || !context) return {};
                return dir;
            }
            if (type == T2Demo::BlockTypePacket) {
                context.write(reinterpret_cast<const char*>(cursor - 2), length + 2);
            } else {
                context.put(0);
                context.put(static_cast<char>(type << 4));
            }
            cursor += length;
        }
        return {};
    };
    const auto path = save();
    if (path.empty())
        Console::instance().printf(LogLevel::Error, "Net: could not save packet fault under %s", faultDumpRoot_.c_str());
    else
        Console::instance().printf(LogLevel::Info, "Net: saved private packet dump. Replay: torch --replay-packet-fault \"%s\"",
                                   path.string().c_str());
}

int DemoParser::replayPacketFault(const std::string& directory) {
    namespace fs = std::filesystem;
    const auto invalid = [] {
        std::fprintf(stderr, "Invalid or incomplete Torch packet dump. Expected context.bin and packet.bin.\n");
        return 2;
    };
    std::ifstream context(fs::path(directory) / "context.bin", std::ios::binary);
    std::ifstream packet(fs::path(directory) / "packet.bin", std::ios::binary | std::ios::ate);
    char line[96];
    if (!context.getline(line, sizeof(line)) || !packet) return invalid();
    const auto length = packet.tellg();
    if (length <= 0 || length > 4095) return invalid();
    packet.seekg(0);
    std::istringstream header(line);
    std::string magic, stage;
    int parity, target;
    if (!(header >> magic >> parity >> target >> stage) || magic != "TORCHFAULT1" ||
        (parity != 0 && parity != 1) || target < 0 ||
        (stage != "gameState" && stage != "event" && stage != "ghost")) return invalid();

    auto parser = std::make_unique<DemoParser>();
    parser->beginLiveStream(parity);
    std::array<uint8_t, 4095> bytes;
    for (int i = 0; i < target; ++i) {
        const int lo = context.get(), hi = context.get();
        if (lo < 0 || hi < 0) return invalid();
        const int type = hi >> 4, size = lo | ((hi & 15) << 8);
        if (type == T2Demo::BlockTypePacket) {
            if (!size || !context.read(reinterpret_cast<char*>(bytes.data()), size)) return invalid();
            parser->parsePacket(bytes.data(), size, i);
            if (!parser->getParseFault().empty()) {
                std::fprintf(stderr, "Replay diverged before block %d: %s\n", target, parser->getParseFault().c_str());
                return 1;
            }
            parser->consumeExplosions();
            parser->consumeBlowUps();
        } else if (type == T2Demo::BlockTypeSendPacket && !size) {
            parser->onSendPacketTrigger();
        } else if (type != T2Demo::BlockTypeMove || size) return invalid();
        parser->moveTicksBefore_.push_back(parser->moveTicksBefore_.back() + (type == T2Demo::BlockTypeMove));
    }
    if (context.peek() != EOF || !packet.read(reinterpret_cast<char*>(bytes.data()), length)) return invalid();
    const auto decoded = parser->parsePacket(bytes.data(), length, target);
    const bool reproduced = parser->getParseFault() == stage + " section failed at block " + std::to_string(target);
    std::printf("%s %s fault at block %d (sequence %d, %ld bytes, %zu complete ghost updates)\n",
                reproduced ? "Reproduced" : "Did not reproduce", stage.c_str(), target,
                decoded.dnetHeader.seqNumber, static_cast<long>(length), decoded.ghosts.size());
    return reproduced ? 0 : 1;
}

void DemoParser::recordParseFault(const char* stage, int blockIndex) {
    if (!parseFault_.empty()) return;
    parseFault_ = std::string(stage) + " section failed at block " + std::to_string(blockIndex);
    if (live_ && !faultDumpRoot_.empty()) dumpPacketFault(stage, blockIndex);
    Console::instance().printf(LogLevel::Error,
        "%s: parse fault (%s); later packets are dropped", logTag(), parseFault_.c_str());
}

void DemoParser::applyRecordedCommandHud(const PacketData& packet, double seconds) {
    auto& markers = commandHud_.markers;
    auto expire = [seconds](const auto& marker) {
        return !marker.assigned && seconds > marker.receivedAt + RecordedCommandMarker::OfferLifetime;
    };
    if (!markers.empty()) std::erase_if(markers, expire);
    for (const auto& ev : packet.events) {
        if (ev.ghostMessage == 2 || ev.resetClientTargets >= 0) commandHud_ = {};
        if (!ev.arguments.empty()) {
            if (ev.arguments[0] == "TaskInfo" && ev.arguments.size() >= 5)
                commandHud_.pendingDescription = stripDemoColorCodes(ev.arguments[4]);
            else if (ev.arguments[0] == "ResetTaskList" || ev.arguments[0] == "MissionEnd")
                commandHud_ = {};
        }
        if (ev.hasTargetFree)
            std::erase_if(markers, [&](const auto& marker) { return marker.targetId == ev.targetId; });
        if (ev.removeClientTargetType == 0 || ev.removeClientTargetType == 1)
            std::erase_if(markers, [&](const auto& marker) { return marker.assigned == (ev.removeClientTargetType == 0); });
        if (!ev.hasTargetTo) continue;
        // The stock list has one assignment and up to 15 outstanding offers.
        // An accepted order replaces its temporary offer as well.
        if (ev.targetToAssign)
            std::erase_if(markers, [&](const auto& marker) {
                return marker.assigned || (ev.targetToId >= 0 && marker.targetId == ev.targetToId) ||
                    (ev.targetToId < 0 && marker.targetId < 0 && !commandHud_.pendingDescription.empty() &&
                     marker.text == commandHud_.pendingDescription);
            });
        else if (std::count_if(markers.begin(), markers.end(), [](const auto& m) { return !m.assigned; }) >= 15)
            markers.erase(std::find_if(markers.begin(), markers.end(), [](const auto& m) { return !m.assigned; }));
        markers.push_back({seconds, ev.targetToId, ev.targetToAssign, ev.targetToHasPosition,
                           ev.targetToPosition, commandHud_.pendingDescription});
    }
    if (std::none_of(markers.begin(), markers.end(), [](const auto& m) { return m.targetId >= 0; })) return;
    // Scoped objects supply the current position. If one drops out of scope
    // retain the recorded/last known position; never draw at a fabricated origin.
    for (int index : ghostTracker.getAllIndices()) {
        const auto* ghost = ghostTracker.getGhost(index);
        if (!ghost || ghost->targetId < 0 || !ghost->hasPosition) continue;
        for (auto& marker : markers) {
            if (marker.targetId != ghost->targetId) continue;
            marker.position = ghost->position;
            marker.hasPosition = true;
        }
    }
}

PacketData DemoParser::parsePacket(const uint8_t* data, size_t size, int blockIndex) {
    LogTagScope logTagScope(logTag());
    parsingBlockIndex_ = blockIndex;
    s_packetTime = blockIndex >= 0 ? playbackEventTime(blockIndex) : 0.0f;
    PacketData pd{};
    BitStream bs(data, size);
    bs.setLegacy24834(header.protocolVersion == T2Demo::Legacy24834Tag);
    pd.dnetHeader = readDnetHeader(bs);
    if (bs.isError()) {
        Console::instance().printf(LogLevel::Error,
            "%s: malformed packet header at bit=%d/%d (block=%d)", logTag(),
            bs.getCurPos(), bs.getMaxPos(), blockIndex);
        return pd;
    }
    if (!parseFault_.empty()) {
        // The engine has disconnected by now; a desynced stream is never
        // reinterpreted as later events or ghosts.
        ++packetsDroppedAfterFault_;
        return pd;
    }
    bool dispatchData = false;
    if (bs.legacy24834()) {
        // These are incoming packets captured by the game's demo writer, not
        // live traffic. The recording doesn't represent a sender we can ACK:
        // applying live ACK windows drops good data from retail fixtures.
        if (!pd.dnetHeader.gameFlag || pd.dnetHeader.ackByteCount > 4 ||
            pd.dnetHeader.packetType > 2) {
            recordParseFault("legacy packet header", blockIndex);
            return pd;
        }
        dispatchData = pd.dnetHeader.packetType == 0;
        ++packetsParsed;
        ++packetsSeen_;
    } else if (!applyProtocolHeader(pd.dnetHeader, dispatchData)) {
        Console::instance().printf(LogLevel::Error,
            "%s: rejected packet header seq=%d ack=%d type=%d at bit=%d (block=%d)", logTag(),
            pd.dnetHeader.seqNumber, pd.dnetHeader.highestAck,
            pd.dnetHeader.packetType, bs.getCurPos(), blockIndex);
        return pd;
    }
    if (!dispatchData) return pd;
    const size_t payloadStart = bs.getCurPos();
    std::vector<V12BitStream::StringSpan> liveRecordingStrings;
    auto* trace = live_ && liveRecorder_.needsSeed() ? &liveRecordingStrings : nullptr;
    const ScopedStringTrace scopedTrace(bs, trace);
    bs.traceStrings(trace);
    if (bs.readFlag()) { bs.readInt(10); bs.readInt(10); }
    if (bs.readFlag()) { bs.readInt(10); bs.readInt(10); }
    bs.setStringBufferEnabled(true);
    pd.gameState = readGameState(bs);
    compressionPoint = pd.gameState.compressionPoint;
    for (const auto& [index, mask] : pd.gameState.targetVisibility)
        targetVisible_[index & 15] ^= (uint32_t)mask;
    if (bs.isError()) {
        Console::instance().printf(LogLevel::Error,
            "%s: malformed packet seq=%d at game state bit=%d/%d (block=%d)", logTag(),
            pd.dnetHeader.seqNumber, bs.getCurPos(), bs.getMaxPos(), blockIndex);
        bs.setStringBufferEnabled(false);
        if (live_) liveRecorder_.invalidate();
        recordParseFault("gameState", blockIndex);
        return pd;
    }
    const int gameStateEnd = bs.getCurPos();
    readEvents(bs, pd.events, pd.gameState.compressionPoint);
    const int eventsEnd = bs.getCurPos();
    if (bs.isError()) {
        Console::instance().printf(LogLevel::Error,
            "%s: malformed or unsupported event section seq=%d at bit=%d/%d (block=%d)", logTag(),
            pd.dnetHeader.seqNumber, bs.getCurPos(), bs.getMaxPos(), blockIndex);
        bs.setStringBufferEnabled(false);
        if (live_) liveRecorder_.invalidate();
        recordParseFault("event", blockIndex);
        return pd;
    }
    std::vector<V12::ObserverDemoRecording::GhostRecord> lifetime;
    readGhosts(bs, pd.ghosts, pd.dnetHeader.seqNumber, &pd.gameState.compressionPoint,
               live_ && (liveRecorder_.ready() || liveRecorder_.recording()) ? &lifetime : nullptr);
    bs.setStringBufferEnabled(false);
    if (bs.legacy24834() && bs.getRemainingBits() > 7) bs.fail();
    if (bs.isError()) {
        // What preceded the ghosts: a desync upstream shows as a bad first ghost.
        std::string events;
        for (const auto& ev : pd.events) events += " " + std::to_string(ev.classId - T2Demo::NetEventClassFirst);
        Console::instance().printf(LogLevel::Error,
            "%s: packet seq=%d game state ended at bit %d, events [%s ] at bits %d-%d", logTag(),
            pd.dnetHeader.seqNumber, gameStateEnd, events.c_str(), gameStateEnd, eventsEnd);
        recordParseFault("ghost", blockIndex);
    } else if (pd.gameState.controlVehicle.present) {
        // The locally controlled vehicle sends a control shortcut instead
        // of its usual PositionMask. Both a live pilot and a demo recorder
        // need this full transform for the vehicle and its mounted eye.
        const auto& update = pd.gameState.controlVehicle;
        if (GhostEntry* v = ghostTracker.getMutableGhost(pd.gameState.controlPilotedGhostIndex);
            v && v->classId == update.classId) {
            v->position = update.position;
            v->hasPosition = true;
            v->rotation = update.rotation;
            v->hasRotation = true;
            v->linearMomentum = update.linearMomentum;
            v->hasLinearMomentum = true;
            v->steeringYaw = update.steeringYaw;
            v->hasSteering = true;
            v->frozen = update.frozen;
        }
    }
    if (!bs.isError() && pd.gameState.controlTurret.present) {
        const auto& aim = pd.gameState.controlTurret;
        if (GhostEntry* t = ghostTracker.getMutableGhost(pd.gameState.controlObjectGhostIndex);
            t && ghostClassIs(t->className,"Turret")) {
            float thetaMin = 45.0f, thetaMax = 135.0f;
            if (const auto db = initialBlock.dataBlocks.find(t->datablockId);
                db != initialBlock.dataBlocks.end() && db->second.decoded.hasTurretTheta) {
                thetaMin = db->second.decoded.turretThetaMin;
                thetaMax = db->second.decoded.turretThetaMax;
            }
            t->hasTurretAim = true;
            t->turretActivation = std::clamp(aim.activation,0.0f,1.0f);
            t->turretPhi = aim.phi/360.0f;
            t->turretTheta = std::clamp((aim.theta-thetaMin)/std::max(1.f,thetaMax-thetaMin),0.f,1.f);
        }
    }
    if (live_ && !bs.isError()) {
        std::vector<std::array<unsigned, 3>> dbs;
        std::vector<std::array<unsigned, 4>> ghosts;
        unsigned epoch = 0;
        bool startupComplete = false, boundary = false, privateMessage = false;
        for (const auto& event : pd.events) {
            if (event.guaranteed) {
                // NetConnection's ordered guaranteed events: a packet lost on
                // the way is sent again later, so events behind it can arrive
                // first. They are recorded as they come (playback orders them
                // the same way); the next expected sequence moves on once the
                // gap is filled.
                const unsigned delta = (event.sequenceNumber - liveRecordingNextEvent_) & 127u;
                if (delta >= 64) continue; // duplicate reliable event
                const unsigned slot = (unsigned)event.sequenceNumber & 127u;
                if (delta != 0) {
                    if (liveRecordingAhead_[slot]) continue; // already seen
                    liveRecordingAhead_[slot] = true;
                    if (std::getenv("TORCH_RECORD_TRACE"))
                        fprintf(stderr, "RECORD: reliable event ahead block=%d next=%u event=%d class=%d\n",
                                blockIndex, liveRecordingNextEvent_, event.sequenceNumber, event.classId);
                } else {
                    ++liveRecordingNextEvent_;
                    while (liveRecordingAhead_[liveRecordingNextEvent_ & 127u]) {
                        liveRecordingAhead_[liveRecordingNextEvent_ & 127u] = false;
                        ++liveRecordingNextEvent_;
                    }
                }
            }
            const int id = event.classId - T2Demo::NetEventClassFirst;
            if (id == 19 && liveRecorder_.needsSeed()) {
                BitStream fields(data, size, event.dataBitsStart);
                if (fields.readFlag())
                    dbs.push_back({static_cast<unsigned>(fields.readInt(11)),
                                   static_cast<unsigned>(event.dataBitsStart),
                                   static_cast<unsigned>(event.dataBitsEnd)});
            }
            if (id == 3 && liveRecorder_.needsSeed()) {
                BitStream fields(data, size, event.dataBitsStart);
                const unsigned index = fields.readInt(10);
                if (fields.readFlag()) {
                    const unsigned classId = fields.readInt(7);
                    ghosts.push_back({index, classId, static_cast<unsigned>(fields.getCurPos()),
                                      static_cast<unsigned>(event.dataBitsEnd)});
                }
            }
            if (event.ghostMessage == 3) epoch = event.ghostSequence;
            if (event.ghostMessage == 0) startupComplete = true;
            // We do not serialize two mission epochs into a single capture.
            if (event.ghostMessage == 2 || (event.ghostMessage == 3 && !liveRecorder_.needsSeed()))
                boundary = true;
            if (id == 20 || id == 22) privateMessage = true;
            if (id == 9)
                for (size_t i = 0; i < std::min<size_t>(2, event.arguments.size()); ++i) {
                    const auto& name = event.arguments[i];
                    if (name == "ChatMessage" || name == "CannedChatMessage" || name == "TeamMessage" ||
                        name == "ServerChatMessage" || name == "ServerMessageChat" || name == "ServerMessageTeam")
                        privateMessage = true;
                }
        }
        const auto& gs = pd.gameState;
        if (gs.cameraFov > 0) liveRecordingFov_ = gs.cameraFov;
        const bool wasReady = liveRecorder_.ready(), wasWaiting = liveRecorder_.needsSeed();
        // Record an explicit end flag for strict demo readers even if the
        // datagram ended exactly on the last complete update.
        std::span<const uint8_t> recordingPacket(data, size);
        std::vector<uint8_t> terminated;
        if (!lifetime.empty() && lifetime.back().end == size * 8) {
            terminated.assign(data, data + size);
            terminated.push_back(0);
            recordingPacket = terminated;
        }
        liveRecorder_.livePacket(recordingPacket, payloadStart, liveRecordingStrings,
            initialBlock.taggedStrings, dbs, ghosts, ghostTracker.size(),
            gs.compressionPoint.x == 0 && gs.compressionPoint.y == 0 && gs.compressionPoint.z == 0,
            liveRecordingNextEvent_, epoch, startupComplete,
            gs.hasControlRotation && gs.controlPlayer.hasPosition,
            privateMessage, boundary, liveRecordingFirstPerson_, liveRecordingFov_, lifetime);
        if (std::getenv("TORCH_RECORD_TRACE") &&
                (startupComplete || boundary || wasReady != liveRecorder_.ready() ||
                 wasWaiting != liveRecorder_.needsSeed() ||
                 (gs.hasControlRotation && gs.controlPlayer.hasPosition && blockIndex % 31 == 0)))
            fprintf(stderr, "RECORD: block=%d ready=%d>%d waiting=%d>%d ghostcount=%d dbpacket=%zu ghostpacket=%zu epoch=%u startup=%d priv=%d boundary=%d player=%d cp=(%f,%f,%f)\n",
                blockIndex, wasReady, liveRecorder_.ready(), wasWaiting, liveRecorder_.needsSeed(),
                ghostTracker.size(), dbs.size(), ghosts.size(), epoch, startupComplete,
                privateMessage, boundary, gs.hasControlRotation && gs.controlPlayer.hasPosition,
                gs.compressionPoint.x, gs.compressionPoint.y, gs.compressionPoint.z);
    } else if (live_ && bs.isError()) {
        liveRecorder_.invalidate();
    }
    // Some recordings start on a camera (e.g. before the round begins)
    // and acquire a Player in the timed stream. Do not infer a team for
    // cameras, spectators, or a live connection; explicit events take priority.
    if (!live_ && pd.gameState.controlObjectDirty)
        seedDemoSensorGroup(ghostTracker.getGhost(pd.gameState.controlObjectGhostIndex));
    if (blockIndex >= 0) {
        const double blockTime = playbackEventTime(blockIndex);
        if (!live_) applyRecordedCommandHud(pd, blockTime);
        if (!live_ && !bs.isError())
            for (const auto& event : pd.events)
                if (event.classId == T2Demo::NetEventClassFirst + 9)
                    applyRecordedRosterCommand(event.rawArguments.empty() ? event.arguments : event.rawArguments);
        for (const auto& event : pd.events) {
            // File replay, block seek and rewind all decode the same packets.
            // Reduce recorded HUD commands here without invoking historical
            // script callbacks, presentation effects, or audio.
            if (!live_ && !bs.isError() && event.classId == T2Demo::NetEventClassFirst + 9 &&
                !event.arguments.empty() && event.arguments[0] != "ServerMessage")
                handleHudRemoteCommand(event.arguments[0], event.arguments);
            if (!live_ && !bs.isError() && event.arguments.size() >= 5 &&
                event.arguments[0] == "ServerMessage" && event.arguments[1] == "MsgSystemClock") {
                if (auto anchor = HudClock::recordedAnchor(blockTime, event.arguments[4], 1000.0))
                    clockAnchor_ = anchor;
            }
            if (event.message.empty()) continue;
            DemoTimedEvent timeline;
            timeline.time = blockTime;
            timeline.text = event.message;
            timeline.type = event.classId == T2Demo::NetEventClassFirst + 22 ? 0 :
                event.classId == T2Demo::NetEventClassFirst + 9 ?
                    (!event.arguments.empty() && event.arguments[0] == "ChatMessage" ? 0 : 1) : 2;
            eventLog_.push_back(std::move(timeline));
        }
        if (eventLog_.size() > 200)
            eventLog_.erase(eventLog_.begin(), eventLog_.begin() +
                            (eventLog_.size() - 200));
    }
    return pd;
}

void DemoParser::onSendPacketTrigger() {
    ++lastSendSeq;
    lastSeqRecvdAtSend[lastSendSeq & 0x1f] = lastSeqRecvd;
}
