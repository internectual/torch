#include "render/glb_loader.h"
#include "core/console.h"
#include "fs/file_system.h"
#include "core/engine.h"
#include <GL/glew.h>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <cstdlib>
#include <cmath>
#include <algorithm>
#include <functional>

// GLB safety caps
static const int kMaxGLB = 1 << 20;            // 1M elements per accessor/array
static const int kMaxJSONDepth = 256;
static const size_t kMaxJSONArray = 1u << 20;
static inline int clampGLBCount(int v) {
    if (v < 0) return 0;
    if (v > kMaxGLB) return kMaxGLB;
    return v;
}

static float glbHalfToFloat(uint16_t half) {
    const uint32_t sign = (uint32_t)(half & 0x8000u) << 16;
    int exponent = (half >> 10) & 0x1f;
    uint32_t mantissa = half & 0x03ffu;
    uint32_t bits;
    if (exponent == 0) {
        if (mantissa == 0) bits = sign;
        else {
            exponent = -14;
            while ((mantissa & 0x0400u) == 0) { mantissa <<= 1; --exponent; }
            mantissa &= 0x03ffu;
            bits = sign | ((uint32_t)(exponent + 127) << 23) | (mantissa << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7f800000u | (mantissa << 13);
    } else {
        bits = sign | ((uint32_t)(exponent + 112) << 23) | (mantissa << 13);
    }
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}


// ─── Minimal JSON parser ───────────────────────────────────────────

enum class JType { Null, Bool, Num, Str, Arr, Obj };

struct JVal {
    JType t = JType::Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<JVal> a;
    std::map<std::string, JVal> o;

    const JVal& operator[](const std::string& k) const {
        static JVal nullVal;
        auto it = o.find(k);
        return it != o.end() ? it->second : nullVal;
    }
    const JVal& operator[](size_t i) const {
        static JVal nullVal;
        return i < a.size() ? a[i] : nullVal;
    }
    int64_t asInt() const { return (int64_t)n; }
    double asNum() const { return n; }
    const std::string& asStr() const { return s; }
    size_t size() const { return a.size(); }
};

static void skipWS(const char*& p) {
    while (*p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
}

static void skipValue(const char*& p) {
    skipWS(p);
    if (!*p) return;
    char c = *p;
    if (c == '{' || c == '[') {
        int d = 0;
        while (*p) {
            if (*p == '\"') {
                ++p;
                while (*p && *p != '\"') { if (*p == '\\') ++p; ++p; }
                if (*p) ++p;
                continue;
            }
            if (*p == '{' || *p == '[') ++d;
            else if (*p == '}' || *p == ']') { --d; if (d == 0) { ++p; return; } }
            ++p;
        }
        return;
    }
    if (c == '\"') {
        ++p;
        while (*p && *p != '\"') { if (*p == '\\') ++p; ++p; }
        if (*p) ++p;
        return;
    }
    // scalar (number / true / false / null / garbage): scan to next structural char
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ':' &&
           *p != ' ' && *p != '\n' && *p != '\t' && *p != '\r') ++p;
}

static JVal parseVal(const char*& p, int depth = 0);

static std::string parseStr(const char*& p) {
    std::string r;
    if (*p != '"') return r;
    ++p;
    while (*p && *p != '"') {
        if (*p == '\\') {
            ++p;
            switch (*p) {
                case '"': r += '"'; break;
                case '\\': r += '\\'; break;
                case '/': r += '/'; break;
                case 'b': r += '\b'; break;
                case 'f': r += '\f'; break;
                case 'n': r += '\n'; break;
                case 'r': r += '\r'; break;
                case 't': r += '\t'; break;
                case 'u': {
                    // minimal unicode escape handling
                    char hex[5] = {p[1], p[2], p[3], p[4], 0};
                    unsigned long cp = std::strtoul(hex, nullptr, 16);
                    if (cp < 0x80) r += (char)cp;
                    else r += '?';
                    p += 4;
                    break;
                }
                default: r += *p;
            }
        } else {
            r += *p;
        }
        ++p;
    }
    if (*p == '"') ++p;
    return r;
}

static JVal parseArr(const char*& p, int depth) {
    JVal v; v.t = JType::Arr;
    if (*p != '[') return v;
    ++p;
    skipWS(p);
    if (*p == ']') { ++p; return v; }
    while (true) {
        if (!*p) return v; // end of input: stop (prevents infinite loop)
        if (v.a.size() >= kMaxJSONArray) skipValue(p); // cap stored, still consume
        else v.a.push_back(parseVal(p, depth + 1));
        skipWS(p);
        if (*p == ']') { ++p; return v; }
        if (*p == ',') ++p;
        skipWS(p);
    }
}

static JVal parseObj(const char*& p, int depth) {
    JVal v; v.t = JType::Obj;
    if (*p != '{') return v;
    ++p;
    skipWS(p);
    if (*p == '}') { ++p; return v; }
    while (true) {
        if (!*p) return v; // end of input: stop (prevents infinite loop)
        skipWS(p);
        std::string key = parseStr(p);
        skipWS(p);
        if (*p == ':') ++p;
        skipWS(p);
        v.o[key] = parseVal(p, depth + 1);
        skipWS(p);
        if (*p == '}') { ++p; return v; }
        if (*p == ',') ++p;
    }
}

static JVal parseVal(const char*& p, int depth) {
    skipWS(p);
    if (!*p) return JVal();
    if (depth > kMaxJSONDepth) { skipValue(p); return JVal(); }
    if (*p == '{') return parseObj(p, depth + 1);
    if (*p == '[') return parseArr(p, depth + 1);
    if (*p == '"') { JVal v; v.t = JType::Str; v.s = parseStr(p); return v; }
    if (*p == 't' || *p == 'f') {
        JVal v; v.t = JType::Bool;
        if (strncmp(p, "true", 4) == 0) { v.b = true; p += 4; }
        else { v.b = false; p += 5; }
        return v;
    }
    if (*p == 'n') {
        p += 4; // null
        return JVal();
    }
    // number
    JVal v; v.t = JType::Num;
    char* end = nullptr;
    v.n = std::strtod(p, &end);
    if (end > p) p = end;
    else if (*p) ++p; // no conversion: skip the offending char so we always make progress
    return v;
}

static JVal parseJSON(const uint8_t* data, size_t size) {
    std::string s((const char*)data, size);
    // Slack NULs so escape-sequence look-ahead (e.g. \uXXXX reads p[1..4]) and
    // true/false/null pointer advances stay inside the allocation instead of
    // reading past the end of the JSON chunk.
    s.append(16, '\0');
    const char* p = s.c_str();
    return parseVal(p);
}

// ─── GLB loading ──────────────────────────────────────────────────

struct GLBAccessor {
    int bufferView = -1;
    int byteOffset = 0;
    int componentType = 0;
    int count = 0;
    std::string type; // "VEC3", "VEC2", "SCALAR", "MAT4"
};

struct GLBBufferView {
    int buffer = 0;
    int byteOffset = 0;
    int byteLength = 0;
    int byteStride = 0;
};

static int componentSize(int ct) {
    switch (ct) {
        case 5120: return 1; // BYTE
        case 5121: return 1; // UNSIGNED_BYTE
        case 5122: return 2; // SHORT
        case 5123: return 2; // UNSIGNED_SHORT
        case 5125: return 4; // UNSIGNED_INT
        case 5126: return 4; // FLOAT
        default: return 0;
    }
}

static int componentCount(const std::string& type) {
    if (type == "SCALAR") return 1;
    if (type == "VEC2") return 2;
    if (type == "VEC3") return 3;
    if (type == "VEC4") return 4;
    if (type == "MAT2") return 4;
    if (type == "MAT3") return 9;
    if (type == "MAT4") return 16;
    return 0;
}

GLBMesh loadGLB(const uint8_t* data, size_t size) {
    GLBMesh result;

    if (!data || size < 12) {
        Console::instance().printf(LogLevel::Error, "GLB: file too small (%zu bytes)", size);
        return result;
    }

    uint32_t magic = data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
    uint32_t version = data[4] | ((uint32_t)data[5] << 8) | ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);
    uint32_t fileLen = data[8] | ((uint32_t)data[9] << 8) | ((uint32_t)data[10] << 16) | ((uint32_t)data[11] << 24);

    if (magic != 0x46546C67) {
        return result;
    }
    if (version != 2) {
        Console::instance().printf(LogLevel::Error, "GLB: unsupported version %u", version);
        return result;
    }

    if (fileLen > size) fileLen = (uint32_t)size;

    size_t offset = 12;
    const uint8_t* binData = nullptr;
    size_t binLen = 0;
    std::string jsonStr;

    while (offset + 8 <= fileLen) {
        uint32_t chunkLen = data[offset] | ((uint32_t)data[offset+1] << 8) | ((uint32_t)data[offset+2] << 16) | ((uint32_t)data[offset+3] << 24);
        uint32_t chunkType = data[offset+4] | ((uint32_t)data[offset+5] << 8) | ((uint32_t)data[offset+6] << 16) | ((uint32_t)data[offset+7] << 24);
        offset += 8;

        if (offset + chunkLen > fileLen) break;

        if (chunkType == 0x4E4F534A) { // JSON
            jsonStr.assign((const char*)data + offset, chunkLen);
        } else if (chunkType == 0x004E4942) { // BIN
            binData = data + offset;
            binLen = chunkLen;
        }
        offset += chunkLen;
    }

    if (jsonStr.empty()) {
        Console::instance().printf(LogLevel::Error, "GLB: no JSON chunk");
        return result;
    }

    JVal root = parseJSON((const uint8_t*)jsonStr.c_str(), jsonStr.size());

    // Parse buffer views
    std::vector<GLBBufferView> bufViews;
    const JVal& bvArr = root["bufferViews"];
    for (size_t i = 0; i < bvArr.size(); i++) {
        GLBBufferView bv;
        bv.buffer = (int)bvArr[i]["buffer"].asInt();
        bv.byteOffset = (int)bvArr[i]["byteOffset"].asInt();
        bv.byteLength = (int)bvArr[i]["byteLength"].asInt();
        bv.byteStride = (int)bvArr[i]["byteStride"].asInt();
        if (bv.buffer < 0 || bv.byteOffset < 0 || bv.byteLength < 0 || bv.byteStride < 0 ||
            (size_t)bv.byteOffset > binLen || (size_t)bv.byteLength > binLen - (size_t)bv.byteOffset)
            return result;
        bufViews.push_back(bv);
    }

    // Parse accessors
    std::vector<GLBAccessor> accessors;
    const JVal& accArr = root["accessors"];
    for (size_t i = 0; i < accArr.size(); i++) {
        GLBAccessor a;
        a.bufferView = (int)accArr[i]["bufferView"].asInt();
        a.byteOffset = (int)accArr[i]["byteOffset"].asInt();
        a.componentType = (int)accArr[i]["componentType"].asInt();
        a.count = (int)accArr[i]["count"].asInt();
        a.type = accArr[i]["type"].asStr();
        if (a.bufferView < 0 || a.byteOffset < 0 || a.count < 0)
            return result;
        accessors.push_back(a);
    }

    if (accessors.empty()) {
        Console::instance().printf(LogLevel::Debug, "GLB: no accessors found");
        return result;
    }

    // ─── Parse images (embedded textures) ────────────────────────────
    struct GLBImage {
        int bufferView = -1;
        int byteOffset = 0;
        std::string mimeType;
    };
    std::vector<GLBImage> glbImages;
    const JVal& imgArr = root["images"];
    for (size_t i = 0; i < imgArr.size(); i++) {
        GLBImage img;
        img.bufferView = (int)imgArr[i]["bufferView"].asInt();
        img.mimeType = imgArr[i]["mimeType"].asStr();
        glbImages.push_back(img);
    }

    // Load textures from embedded images
    // Build a mapping: glTF texture index → loaded Texture
    // glTF texture references an image via its "source" field
    const JVal& texArr = root["textures"];
    std::vector<Texture> loadedTextures; // per texture index
    for (size_t i = 0; i < texArr.size(); i++) {
        int source = (int)texArr[i]["source"].asInt();
        Texture tex;
        if (source >= 0 && source < (int)glbImages.size()) {
            int bv = glbImages[source].bufferView;
            if (bv >= 0 && bv < (int)bufViews.size() && binData) {
                GLBBufferView& imgBV = bufViews[bv];
                size_t imgOffset = (size_t)imgBV.byteOffset;
                size_t imgSize = (size_t)imgBV.byteLength;
                if (imgOffset + imgSize <= binLen) {
                    tex.load(binData + imgOffset, imgSize);
                }
            }
        }
        loadedTextures.push_back(std::move(tex));
    }
    auto reloadTexture = [&](int textureIndex) -> Texture {
        Texture tex;
        if (textureIndex < 0 || textureIndex >= (int)texArr.size() || !binData) return tex;
        const int source = (int)texArr[textureIndex]["source"].asInt();
        if (source < 0 || source >= (int)glbImages.size()) return tex;
        const int bv = glbImages[source].bufferView;
        if (bv < 0 || bv >= (int)bufViews.size()) return tex;
        const auto& imageView = bufViews[bv];
        const size_t imageOffset = (size_t)imageView.byteOffset;
        const size_t imageSize = (size_t)imageView.byteLength;
        if (imageOffset <= binLen && imageSize <= binLen - imageOffset)
            tex.load(binData + imageOffset, imageSize);
        return tex;
    };

    // Build per-material texture index mapping
    const JVal& matArr = root["materials"];
    struct MatInfo { int texIndex = -1; int emissiveIndex = -1; float metallic = 0; float roughness = 0.5f; float baseColorR = 1, baseColorG = 1, baseColorB = 1, baseColorA = 1; };
    std::vector<MatInfo> matInfos;
    const size_t materialCount = std::min((size_t)matArr.size(), (size_t)kMaxGLB);
    result.materials.resize(materialCount);
    matInfos.reserve(materialCount);
    for (size_t i = 0; i < materialCount; i++) {
        MatInfo mi;
        const JVal& pbr = matArr[i]["pbrMetallicRoughness"];
        const JVal& bct = pbr["baseColorTexture"];
        if (bct.t != JType::Null) {
            mi.texIndex = (int)bct["index"].asInt();
        }
        // Parse PBR metallic-roughness parameters
        if (pbr["metallicFactor"].t != JType::Null)
            mi.metallic = (float)pbr["metallicFactor"].asNum();
        if (pbr["roughnessFactor"].t != JType::Null)
            mi.roughness = (float)pbr["roughnessFactor"].asNum();
        if (pbr["baseColorFactor"].t != JType::Null) {
            const JVal& bcf = pbr["baseColorFactor"];
            if (bcf.t == JType::Arr && bcf.size() >= 3) {
                mi.baseColorR = (float)bcf[0].asNum();
                mi.baseColorG = (float)bcf[1].asNum();
                mi.baseColorB = (float)bcf[2].asNum();
                mi.baseColorA = (bcf.size() >= 4) ? (float)bcf[3].asNum() : 1.0f;
            }
        }
        // Also check for emissiveTexture (lightmaps)
        const JVal& emTex = matArr[i]["emissiveTexture"];
        if (emTex.t != JType::Null) {
            mi.emissiveIndex = (int)emTex["index"].asInt();
        }
        matInfos.push_back(mi);
        MaterialInfo& matInfo = result.materials[i];
        matInfo.metallic = mi.metallic;
        matInfo.roughness = mi.roughness;
        matInfo.baseColorFactor = {mi.baseColorR, mi.baseColorG, mi.baseColorB, mi.baseColorA};
        if (matArr[i]["extras"].t != JType::Null) {
            const JVal& ext = matArr[i]["extras"];
            if (ext["resource_path"].t != JType::Null) {
                matInfo.resourcePath = ext["resource_path"].asStr();
                for (auto& c : matInfo.resourcePath) if (c == '\\') c = '/';
            }
            if (ext["treeMaterial"].t == JType::Num) {
                const auto sourceSlot = ext["treeMaterial"].asInt();
                if (sourceSlot >= 0 && sourceSlot <= 65535)
                    matInfo.treeMaterial = (int)sourceSlot;
            }
            // Parse flag_names
            const JVal& fns = ext["flag_names"];
            if (fns.t != JType::Null) {
                for (size_t fi = 0; fi < fns.size(); fi++) {
                    std::string fn = fns[fi].asStr();
                    if (fn == "Translucent")          matInfo.flags |= MatFlag_Translucent;
                    else if (fn == "Additive")        matInfo.flags |= MatFlag_Additive;
                    else if (fn == "SelfIlluminating") matInfo.flags |= MatFlag_SelfIlluminating;
                    else if (fn == "NeverEnvMap")     matInfo.flags |= MatFlag_NeverEnvMap;
                    else if (fn == "SWrap")           matInfo.flags |= MatFlag_SWrap;
                    else if (fn == "TWrap")           matInfo.flags |= MatFlag_TWrap;
                }
            }
            // Also try surface_flag_names (used by interior materials)
            const JVal& sfn = ext["surface_flag_names"];
            if (sfn.t != JType::Null) {
                for (size_t fi = 0; fi < sfn.size(); fi++) {
                    std::string fn = sfn[fi].asStr();
                    if (fn == "SurfaceOutsideVisible") {} // not needed for rendering
                }
            }
        }
    }

    // Collect unique textures referenced by materials
    result.textures.clear();
    result.lightmaps.clear();
    std::vector<int> matToTexIndex(matInfos.size(), -1); // material index → index in result.textures
    for (size_t i = 0; i < matInfos.size(); i++) {
        // Base color texture → result.textures
        int ti = matInfos[i].texIndex;
        if (ti >= 0 && ti < (int)loadedTextures.size() && loadedTextures[ti].loaded) {
            uint32_t tid = loadedTextures[ti].id;
            bool found = false;
            for (size_t j = 0; j < result.textures.size(); j++) {
                if (result.textures[j].id == tid) {
                    matToTexIndex[i] = (int)j; found = true; break;
                }
            }
            if (!found) {
                matToTexIndex[i] = (int)result.textures.size();
                result.textures.push_back(std::move(loadedTextures[ti]));
            }
        }
        // Emissive/lightmap texture → result.lightmaps
        int ei = matInfos[i].emissiveIndex;
        if (ei >= 0 && ei < (int)loadedTextures.size() && loadedTextures[ei].loaded) {
            if (ei != ti) {
                uint32_t eid = loadedTextures[ei].id;
                bool found = false;
                for (size_t j = 0; j < result.lightmaps.size(); j++) {
                    if (result.lightmaps[j].id == eid) {
                        result.materials[i].emissiveTextureIndex = (int)j; found = true; break;
                    }
                }
                if (!found) {
                    result.materials[i].emissiveTextureIndex = (int)result.lightmaps.size();
                    result.lightmaps.push_back(std::move(loadedTextures[ei]));
                }
            } else {
                // Same texture used as both base color and emissive
                Texture lightmap = reloadTexture(ei);
                if (lightmap.loaded) {
                    result.materials[i].emissiveTextureIndex = (int)result.lightmaps.size();
                    result.lightmaps.push_back(std::move(lightmap));
                }
            }
        }
    }

    // ─── Parse meshes ──────────────────────────────────────────────
    const JVal& meshArr = root["meshes"];
    const JVal& nodes = root["nodes"];
    bool treeParts = false;
    for (size_t i = 0; i < nodes.size(); ++i)
        if (nodes[i]["extras"]["treePart"].t == JType::Str) treeParts = true;
    std::vector<std::vector<size_t>> sourceParts(meshArr.size());

    for (size_t m = 0; m < meshArr.size(); m++) {
        const JVal& primArr = meshArr[m]["primitives"];
        if (m == 0 && meshArr[m].o.count("name"))
            result.name = meshArr[m]["name"].asStr();

        for (size_t p = 0; p < primArr.size(); p++) {
            const JVal& prim = primArr[p];
            const JVal& mode = prim["mode"];
            const int primitiveMode = mode.t == JType::Num ? (int)mode.asInt() : 4;

            // MapGenius authors fine vine fibers as glTF point primitives with
            // per-point ribbon data. Expand each point to the same five-vertex
            // ribbon used by its modern tree renderer so Torch can draw it in
            // the normal indexed-triangle path.
            if (primitiveMode == 0) {
                const JVal& attrs = prim["attributes"];
                const int positionIndex = (int)attrs["POSITION"].asInt();
                const int widthIndex = (int)attrs["_FIBERWIDTH"].asInt();
                const int bendIndex = (int)attrs["_FIBERBEND"].asInt();
                const int tipIndex = (int)attrs["_FIBERTIP"].asInt();
                const int normalIndex = (int)attrs["_FIBERNORMAL"].asInt();
                auto validAccessor = [&](int index, int components) {
                    if (index < 0 || index >= (int)accessors.size()) return false;
                    const auto& accessor = accessors[(size_t)index];
                    const char* type = components == 3 ? "VEC3" : "VEC4";
                    return accessor.bufferView >= 0 && accessor.bufferView < (int)bufViews.size() &&
                        accessor.type == type && (accessor.componentType == 5123 || accessor.componentType == 5126);
                };
                if (!validAccessor(positionIndex, 3) || !validAccessor(widthIndex, 4) ||
                    !validAccessor(bendIndex, 4) || !validAccessor(tipIndex, 3) ||
                    !validAccessor(normalIndex, 3)) continue;

                auto readVector = [&](int accessorIndex, int vertex, float* out, int components) {
                    const auto& accessor = accessors[(size_t)accessorIndex];
                    const auto& view = bufViews[(size_t)accessor.bufferView];
                    const int componentBytes = componentSize(accessor.componentType);
                    const int stride = view.byteStride > 0 ? view.byteStride : components * componentBytes;
                    const size_t at = (size_t)view.byteOffset + (size_t)accessor.byteOffset + (size_t)vertex * (size_t)stride;
                    if (vertex < 0 || vertex >= accessor.count || at > binLen ||
                        binLen - at < (size_t)(components * componentBytes)) return false;
                    for (int c = 0; c < components; ++c) {
                        if (accessor.componentType == 5126) std::memcpy(&out[c], binData + at + (size_t)c * 4, 4);
                        else { uint16_t half; std::memcpy(&half, binData + at + (size_t)c * 2, 2); out[c] = glbHalfToFloat(half); }
                    }
                    return true;
                };
                const int fiberCount = std::min({accessors[(size_t)positionIndex].count,
                    accessors[(size_t)widthIndex].count, accessors[(size_t)bendIndex].count,
                    accessors[(size_t)tipIndex].count, accessors[(size_t)normalIndex].count});
                MeshData fibers;
                fibers.vertices.reserve((size_t)fiberCount * 5);
                fibers.indices.reserve((size_t)fiberCount * 9);
                static const uint32_t ribbonIndices[] = {0, 1, 2, 2, 1, 3, 2, 3, 4};
                for (int i = 0; i < fiberCount; ++i) {
                    float root[3], width[4], bend[4], tip[3], normal[3];
                    if (!readVector(positionIndex, i, root, 3) || !readVector(widthIndex, i, width, 4) ||
                        !readVector(bendIndex, i, bend, 4) || !readVector(tipIndex, i, tip, 3) ||
                        !readVector(normalIndex, i, normal, 3)) continue;
                    const uint32_t base = (uint32_t)fibers.vertices.size();
                    for (int corner = 0; corner < 5; ++corner) {
                        float x = root[0], y = root[1], z = root[2];
                        if (corner < 2) {
                            const float side = corner == 0 ? -1.0f : 1.0f;
                            const float extent = width[3] == 1.0f ? 0.0f : 1.0f;
                            x += side * extent * width[0]; y += side * extent * width[1]; z += side * extent * width[2];
                        } else if (corner > 3 || width[3] == 0.0f) {
                            x += tip[0]; y += tip[1]; z += tip[2];
                        } else {
                            const float side = corner == 2 ? -1.0f : 1.0f;
                            const float extent = width[3] == 2.0f ? 0.69f : 0.85f;
                            x += bend[0] + side * extent * width[0];
                            y += bend[1] + side * extent * width[1];
                            z += bend[2] + side * extent * width[2];
                        }
                        const float light = corner < 2 ? 0.70f : (corner > 3 || width[3] == 0.0f ? 1.54f : 1.12f);
                        Vertex vertex;
                        vertex.pos = {x, y, z};
                        vertex.normal = {normal[0], normal[1], normal[2]};
                        vertex.uv = {-1.0f, 0.0f};
                        vertex.color = {1.14f * bend[3] * light, 0.89f * bend[3] * light,
                                        0.70f * bend[3] * light, 1.0f};
                        // Mark fiber ribbons for the shared near-canopy wind
                        // path. Height along the ribbon gives each cross
                        // section a coherent phase while the tip can flex.
                        const float along = corner < 2 ? 0.0f : (corner > 3 || width[3] == 0.0f ? 1.0f : 0.55f);
                        const float phase = std::fmod(std::fabs(root[0] * 12.9898f + root[1] * 78.233f + root[2] * 37.719f), 6.2831853f);
                        vertex.leafDetail = {0.0f, 0.0f, along, 1.0f};
                        vertex.bladeWind = {phase, 0.7f};
                        fibers.vertices.push_back(vertex);
                    }
                    for (uint32_t index : ribbonIndices) fibers.indices.push_back(base + index);
                }
                if (!fibers.vertices.empty()) {
                    sourceParts[m].push_back(result.meshes.size());
                    result.meshes.push_back(std::move(fibers));
                }
                continue;
            }
            if (primitiveMode != 4) continue;

            // Get attribute accessor indices
            const JVal& attrs = prim["attributes"];
            int posAcc = (int)attrs["POSITION"].asInt();
            int nrmAcc = (int)attrs["NORMAL"].asInt();
            int uv0Acc = (int)attrs["TEXCOORD_0"].asInt();
            int idxAcc = (int)prim["indices"].asInt();
            int rawMatIdx = (int)prim["material"].asInt();
            if (posAcc < 0 || posAcc >= (int)accessors.size()) continue;
            if (idxAcc < 0 || idxAcc >= (int)accessors.size()) continue;

            GLBAccessor& posA = accessors[posAcc];
            GLBAccessor& idxA = accessors[idxAcc];

            if (posA.bufferView < 0 || posA.bufferView >= (int)bufViews.size()) continue;
            if (idxA.bufferView < 0 || idxA.bufferView >= (int)bufViews.size()) continue;

            GLBBufferView& posBV = bufViews[posA.bufferView];
            GLBBufferView& idxBV = bufViews[idxA.bufferView];

            int vertexCount = clampGLBCount(posA.count);
            int indexCount = clampGLBCount(idxA.count);
            int vertStride = posBV.byteStride > 0 ? posBV.byteStride : (componentSize(posA.componentType) * componentCount(posA.type));
            int idxStride = componentSize(idxA.componentType);
            int idxCompType = idxA.componentType;

            // Get vertex data pointers
            size_t vertBase = (size_t)posBV.byteOffset + (size_t)posA.byteOffset;
            size_t nrmBase = 0, uv0Base = 0;
            int nrmStride = 0, nrmComponent = 0, uv0Stride = 0;
            bool hasNormals = false, hasUVs = false;
            size_t colorBase = 0;
            int colorStride = 0, colorComponents = 0, colorComponentType = 0;
            bool hasTreeColor = false;
            size_t leafDetailBase = 0, bladeWindBase = 0;
            int leafDetailStride = 0, bladeWindStride = 0;
            bool hasLeafDetail = false, hasBladeWind = false;

            // Resolve normal and UV accessors independently; glTF permits
            // each attribute to use a separate buffer view.
            if (nrmAcc >= 0 && nrmAcc < (int)accessors.size()) {
                GLBAccessor& nrmA = accessors[nrmAcc];
                if (nrmA.bufferView >= 0 && nrmA.bufferView < (int)bufViews.size() &&
                    (nrmA.componentType == 5126 || nrmA.componentType == 5122 || nrmA.componentType == 5120) &&
                    nrmA.type == "VEC3" && nrmA.count >= vertexCount) {
                    const auto& nrmBV = bufViews[nrmA.bufferView];
                    nrmBase = (size_t)nrmBV.byteOffset + (size_t)nrmA.byteOffset;
                    nrmComponent = nrmA.componentType;
                    const int bytesPerNormal = nrmComponent == 5126 ? 12 : nrmComponent == 5122 ? 6 : 3;
                    nrmStride = nrmBV.byteStride > 0 ? nrmBV.byteStride : bytesPerNormal;
                    hasNormals = nrmStride >= bytesPerNormal;
                }
            }
            if (uv0Acc >= 0 && uv0Acc < (int)accessors.size()) {
                GLBAccessor& uv0A = accessors[uv0Acc];
                if (uv0A.bufferView >= 0 && uv0A.bufferView < (int)bufViews.size() &&
                    uv0A.componentType == 5126 && uv0A.type == "VEC2" && uv0A.count >= vertexCount) {
                    const auto& uv0BV = bufViews[uv0A.bufferView];
                    uv0Base = (size_t)uv0BV.byteOffset + (size_t)uv0A.byteOffset;
                    uv0Stride = uv0BV.byteStride > 0 ? uv0BV.byteStride : 8;
                    hasUVs = uv0Stride >= 8;
                }
            }
            int colorAcc = -1;
            if (attrs.o.find("_TREECOLOR") != attrs.o.end())
                colorAcc = (int)attrs["_TREECOLOR"].asInt();
            else if (attrs.o.find("COLOR_0") != attrs.o.end())
                colorAcc = (int)attrs["COLOR_0"].asInt();
            if (colorAcc >= 0 && colorAcc < (int)accessors.size()) {
                const auto& colorA = accessors[colorAcc];
                if (colorA.bufferView >= 0 && colorA.bufferView < (int)bufViews.size() &&
                    (colorA.componentType == 5126 || colorA.componentType == 5123) &&
                    (colorA.type == "VEC3" || colorA.type == "VEC4") && colorA.count >= vertexCount) {
                    const auto& colorBV = bufViews[colorA.bufferView];
                    const int componentSize = colorA.componentType == 5126 ? 4 : 2;
                    colorComponents = colorA.type == "VEC4" ? 4 : 3;
                    colorStride = colorBV.byteStride > 0 ? colorBV.byteStride : componentSize * colorComponents;
                    colorBase = (size_t)colorBV.byteOffset + (size_t)colorA.byteOffset;
                    colorComponentType = colorA.componentType;
                    hasTreeColor = colorStride >= componentSize * colorComponents;
                }
            }
            auto halfAttribute = [&](const char* semantic, int components,
                                     size_t& base, int& stride) {
                const auto found = attrs.o.find(semantic);
                if (found == attrs.o.end()) return false;
                const int accessorIndex = (int)found->second.asInt();
                if (accessorIndex < 0 || accessorIndex >= (int)accessors.size()) return false;
                const auto& accessor = accessors[(size_t)accessorIndex];
                const char* type = components == 4 ? "VEC4" : "VEC2";
                if (accessor.bufferView < 0 || accessor.bufferView >= (int)bufViews.size() ||
                    accessor.componentType != 5123 || accessor.type != type ||
                    accessor.count < vertexCount) return false;
                const auto& view = bufViews[(size_t)accessor.bufferView];
                stride = view.byteStride > 0 ? view.byteStride : components * 2;
                base = (size_t)view.byteOffset + (size_t)accessor.byteOffset;
                return stride >= components * 2;
            };
            hasLeafDetail = halfAttribute("_LEAFDETAIL", 4, leafDetailBase, leafDetailStride);
            hasBladeWind = halfAttribute("_BLADEWIND", 2, bladeWindBase, bladeWindStride);

            // Build vertices
            std::vector<Vertex> verts;
            verts.reserve(vertexCount);

            for (int vi = 0; vi < vertexCount; vi++) {
                Vertex v;
                size_t base = vertBase + (size_t)vi * (size_t)vertStride;

                float px, py, pz, nx, ny, nz, u, vtx;

                // POSITION (always at offset 0 in GLB)
                if (base + 12 <= binLen) {
                    px = *(const float*)(binData + base);
                    py = *(const float*)(binData + base + 4);
                    pz = *(const float*)(binData + base + 8);
                } else { px = py = pz = 0; }

                // NORMAL
                const size_t nrmAt = nrmBase + (size_t)vi * (size_t)nrmStride;
                nx = 0; ny = 1; nz = 0;
                const size_t normalBytes = nrmComponent == 5126 ? 12 : nrmComponent == 5122 ? 6 : 3;
                if (hasNormals && nrmAt <= binLen && binLen - nrmAt >= normalBytes) {
                    float normal[3];
                    for (int c = 0; c < 3; ++c) {
                        if (nrmComponent == 5126) std::memcpy(&normal[c], binData + nrmAt + c * 4, 4);
                        else if (nrmComponent == 5122) {
                            int16_t value;
                            std::memcpy(&value, binData + nrmAt + c * 2, 2);
                            normal[c] = std::max(-1.0f, (float)value / 32767.0f);
                        } else {
                            int8_t value;
                            std::memcpy(&value, binData + nrmAt + c, 1);
                            normal[c] = std::max(-1.0f, (float)value / 127.0f);
                        }
                    }
                    nx = normal[0]; ny = normal[1]; nz = normal[2];
                }

                // TEXCOORD_0
                const size_t uv0At = uv0Base + (size_t)vi * (size_t)uv0Stride;
                if (hasUVs && uv0At <= binLen && binLen - uv0At >= 8) {
                    memcpy(&u, binData + uv0At, 4);
                    memcpy(&vtx, binData + uv0At + 4, 4);
                } else { u = vtx = 0; }

                // Both GLB and engine use Y-up, use directly
                v.pos = { px, py, pz };
                v.normal = { nx, ny, nz };
                v.uv = { u, vtx };
                v.color = { 1.0f, 1.0f, 1.0f, 1.0f };
                if (hasTreeColor) {
                    const size_t colorAt = colorBase + (size_t)vi * (size_t)colorStride;
                    const int componentSize = colorComponentType == 5126 ? 4 : 2;
                    if (colorAt <= binLen && binLen - colorAt >= (size_t)(componentSize * colorComponents)) {
                        float channels[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                        for (int channel = 0; channel < colorComponents; ++channel) {
                            const uint8_t* value = binData + colorAt + (size_t)channel * componentSize;
                            if (colorComponentType == 5126) std::memcpy(&channels[channel], value, sizeof(float));
                            else { uint16_t half; std::memcpy(&half, value, sizeof(half)); channels[channel] = glbHalfToFloat(half); }
                        }
                        v.color = {channels[0], channels[1], channels[2], channels[3]};
                    }
                }
                if (hasLeafDetail) {
                    const size_t at = leafDetailBase + (size_t)vi * (size_t)leafDetailStride;
                    if (at <= binLen && binLen - at >= sizeof(uint16_t) * 4) {
                        uint16_t values[4]; std::memcpy(values, binData + at, sizeof(values));
                        v.leafDetail = {glbHalfToFloat(values[0]), glbHalfToFloat(values[1]),
                                        glbHalfToFloat(values[2]), glbHalfToFloat(values[3])};
                    }
                }
                if (hasBladeWind) {
                    const size_t at = bladeWindBase + (size_t)vi * (size_t)bladeWindStride;
                    if (at <= binLen && binLen - at >= sizeof(uint16_t) * 2) {
                        uint16_t values[2]; std::memcpy(values, binData + at, sizeof(values));
                        v.bladeWind = {glbHalfToFloat(values[0]), glbHalfToFloat(values[1])};
                    }
                }

                verts.push_back(v);
            }

            // Build indices
            std::vector<uint32_t> idxs;
            idxs.reserve(indexCount);
            bool invalidIndex = false;

            size_t idxBase = (size_t)idxBV.byteOffset + (size_t)idxA.byteOffset;

            for (int ii = 0; ii < indexCount; ii++) {
                uint32_t idx = 0;
                size_t ioff = idxBase + (size_t)ii * (size_t)idxStride;
                if (ioff + idxStride <= binLen) {
                    if (idxCompType == 5123) { // UNSIGNED_SHORT
                        idx = *(const uint16_t*)(binData + ioff);
                    } else if (idxCompType == 5125) { // UNSIGNED_INT
                        idx = *(const uint32_t*)(binData + ioff);
                    } else if (idxCompType == 5121) { // UNSIGNED_BYTE
                        idx = binData[ioff];
                    }
                }
                if (idx >= (uint32_t)vertexCount) invalidIndex = true;
                idxs.push_back(idx);
            }

            if (verts.empty() || idxs.empty() || invalidIndex) continue;

            MeshData mesh;
            mesh.vertices = std::move(verts);
            mesh.indices = std::move(idxs);
            // Assign material index (maps to result.textures)
            mesh.materialIdx = rawMatIdx;
            mesh.materialIndex = (rawMatIdx >= 0 && rawMatIdx < (int)matToTexIndex.size()) ? matToTexIndex[rawMatIdx] : -1;
            if (!treeParts) mesh.upload();
            sourceParts[m].push_back(result.meshes.size());
            result.meshes.push_back(std::move(mesh));
        }
    }

    // Tree scenes contain instances of shared meshes in node-local space.
    // Their DetailNN scenes select the parts for each native detail size.
    // The runtime-data scene is excluded from the visible geometry.
    if (treeParts) {
        std::vector<MeshData> instances;
        std::vector<GLBMesh::TreeDetail> details;
        const JVal& scenes = root["scenes"];
        size_t vertexBudget = 0;
        size_t visitBudget = 0;
        bool overBudget = false;
        auto localTransform = [](const JVal& node) {
            MatrixF transform;
            const JVal& matrix = node["matrix"];
            if (matrix.size() == 16) {
                for (int row = 0; row < 4; ++row)
                    for (int col = 0; col < 4; ++col)
                        transform.m[row][col] = (float)matrix[(size_t)(col * 4 + row)].asNum();
            } else {
                const JVal& rotation = node["rotation"];
                if (rotation.size() == 4)
                    transform = QuatF((float)rotation[0u].asNum(), (float)rotation[1u].asNum(),
                        (float)rotation[2u].asNum(), (float)rotation[3u].asNum()).toMatrix();
                const JVal& scale = node["scale"];
                if (scale.size() == 3) {
                    MatrixF scaling;
                    scaling.setScale({(float)scale[0u].asNum(), (float)scale[1u].asNum(), (float)scale[2u].asNum()});
                    transform = transform * scaling;
                }
                const JVal& translation = node["translation"];
                if (translation.size() == 3)
                    transform.setTranslation({(float)translation[0u].asNum(), (float)translation[1u].asNum(),
                                              (float)translation[2u].asNum()});
            }
            return transform;
        };
        for (size_t si = 0; si < scenes.size(); ++si) {
            const std::string& name = scenes[si]["name"].asStr();
            if (!name.starts_with("Detail") || name.size() <= 6) continue;
            const std::string digits = name.substr(6);
            if (digits.find_first_not_of("0123456789") != std::string::npos || digits.size() > 6) continue;
            GLBMesh::TreeDetail detail;
            detail.size = (float)std::stoi(digits);
            std::vector<bool> visiting(nodes.size(), false);
            std::function<void(size_t, const MatrixF&, unsigned)> visit;
            visit = [&](size_t index, const MatrixF& parent, unsigned depth) {
                if (index >= nodes.size() || visiting[index] || depth > 128 || overBudget) return;
                if (++visitBudget > 1000000) { overBudget = true; return; }
                visiting[index] = true;
                const JVal& node = nodes[index];
                const MatrixF transform = parent * localTransform(node);
                if (node["extras"]["treePart"].t == JType::Str && node["mesh"].t == JType::Num) {
                    const int64_t source = node["mesh"].asInt();
                    if (source >= 0 && (size_t)source < sourceParts.size()) {
                        const MatrixF inverse = transform.inverse();
                        for (size_t part : sourceParts[(size_t)source]) {
                            if (part >= result.meshes.size()) continue;
                            vertexBudget += result.meshes[part].vertices.size();
                            if (vertexBudget > 16000000) { overBudget = true; break; }
                            MeshData mesh = result.meshes[part];
                            for (auto& v : mesh.vertices) {
                                v.pos = transform.transform(v.pos);
                                const Point3F n = v.normal;
                                Point3F normal{
                                    inverse.m[0][0]*n.x + inverse.m[1][0]*n.y + inverse.m[2][0]*n.z,
                                    inverse.m[0][1]*n.x + inverse.m[1][1]*n.y + inverse.m[2][1]*n.z,
                                    inverse.m[0][2]*n.x + inverse.m[1][2]*n.y + inverse.m[2][2]*n.z};
                                const float length = std::sqrt(normal.x*normal.x + normal.y*normal.y + normal.z*normal.z);
                                if (length > 1e-8f) v.normal = {normal.x/length, normal.y/length, normal.z/length};
                            }
                            detail.meshIndices.push_back((int32_t)instances.size());
                            instances.push_back(std::move(mesh));
                        }
                    }
                }
                const JVal& children = node["children"];
                for (size_t ci = 0; ci < children.size(); ++ci)
                    if (children[ci].t == JType::Num && children[ci].asInt() >= 0)
                        visit((size_t)children[ci].asInt(), transform, depth + 1);
                visiting[index] = false;
            };
            const JVal& sceneNodes = scenes[si]["nodes"];
            for (size_t ni = 0; ni < sceneNodes.size(); ++ni)
                if (sceneNodes[ni].t == JType::Num && sceneNodes[ni].asInt() >= 0)
                    visit((size_t)sceneNodes[ni].asInt(), MatrixF{}, 0);
            if (!detail.meshIndices.empty()) details.push_back(std::move(detail));
        }
        if (overBudget || details.empty()) return {};
        if (!details.empty()) {
            std::sort(details.begin(), details.end(), [](const auto& a, const auto& b) { return a.size > b.size; });
            result.meshes = std::move(instances);
            result.treeDetails = std::move(details);
        }
    }

    // ─── Parse animations ──────────────────────────────────
    auto readAccessorFloats = [&](int accIdx) -> std::vector<float> {
        if (accIdx < 0 || accIdx >= (int)accessors.size()) return {};
        const auto& acc = accessors[accIdx];
        if (acc.bufferView < 0 || acc.bufferView >= (int)bufViews.size()) return {};
        const auto& bv = bufViews[acc.bufferView];
        int compSz = componentSize(acc.componentType);
        int compCnt = componentCount(acc.type);
        if (compSz <= 0 || compCnt <= 0) return {};
        if (acc.count <= 0 || acc.count > kMaxGLB) return {};
        int stride = bv.byteStride > 0 ? bv.byteStride : compSz * compCnt;
        if (stride <= 0) return {};
        int total = acc.count * compCnt;
        if (total / compCnt != acc.count) return {}; // overflow guard
        std::vector<float> vals(total);
        for (int i = 0; i < acc.count; i++) {
            size_t srcOff = (size_t)bv.byteOffset + (size_t)acc.byteOffset + (size_t)i * stride;
            for (int j = 0; j < compCnt; j++) {
                size_t need = srcOff + (size_t)(j + 1) * compSz;
                if (need > binLen) return vals; // truncated accessor
                uint32_t raw = 0;
                memcpy(&raw, binData + srcOff + (size_t)j * compSz, compSz);
                float f; memcpy(&f, &raw, 4);
                vals[i * compCnt + j] = f;
            }
        }
        return vals;
    };

    const JVal& animArr = root["animations"];
    for (size_t ai = 0; ai < animArr.size(); ai++) {
        DTSShape::Animation anim;
        anim.name = animArr[ai]["name"].asStr();
        anim.looping = true;

        const JVal& samplers = animArr[ai]["samplers"];
        const JVal& channels = animArr[ai]["channels"];

        // Collect per-node channels: key=nodeIndex, value=list of (path, input, output)
        struct NodeChannel { std::string path; int input; int output; };
        std::map<int, std::vector<NodeChannel>> nodeChannels;

        for (size_t ci = 0; ci < channels.size(); ci++) {
            NodeChannel nc;
            nc.path = channels[ci]["target"]["path"].asStr();
            int samplerIdx = (int)channels[ci]["sampler"].asInt();
            if (samplerIdx < 0 || samplerIdx >= (int)samplers.size()) continue;
            nc.input = (int)samplers[samplerIdx]["input"].asInt();
            nc.output = (int)samplers[samplerIdx]["output"].asInt();
            int nodeIdx = (int)channels[ci]["target"]["node"].asInt();
            nodeChannels[nodeIdx].push_back(nc);
        }

        // For each node, build keyframes from its channels
        for (auto& [nodeIdx, chans] : nodeChannels) {
            // Read all input times and output values from the channels
            std::vector<float> times;
            std::vector<float> values[3]; // 0=translation, 1=rotation, 2=scale
            for (auto& c : chans) {
                auto t = readAccessorFloats(c.input);
                auto v = readAccessorFloats(c.output);
                int pathIdx = (c.path == "translation") ? 0 : (c.path == "rotation") ? 1 : 2;
                if (times.empty()) times = t;
                values[pathIdx] = v;
            }
            if (times.empty()) continue;

            // Track max time for duration
            float maxTime = 0;
            for (auto t : times) if (t > maxTime) maxTime = t;
            if (maxTime > anim.duration) anim.duration = maxTime;

                // Create a keyframe for each time
            for (size_t ki = 0; ki < times.size(); ki++) {
                DTSShape::Keyframe kf;
                kf.time = times[ki];
                kf.nodeIndex = nodeIdx;

                // Translation (default 0)
                kf.translation.x = 0; kf.translation.y = 0; kf.translation.z = 0;
                if (!values[0].empty() && (int)(ki * 3 + 2) < (int)values[0].size()) {
                    kf.translation.x = values[0][ki*3];
                    kf.translation.z = values[0][ki*3+1];
                    kf.translation.y = values[0][ki*3+2];
                }
                // Rotation (default identity quaternion)
                kf.rotation.x = 0; kf.rotation.y = 0; kf.rotation.z = 0; kf.rotation.w = 1;
                if (!values[1].empty() && (int)(ki * 4 + 3) < (int)values[1].size()) {
                    kf.rotation.x = values[1][ki*4];
                    kf.rotation.z = values[1][ki*4+1];
                    kf.rotation.y = values[1][ki*4+2];
                    kf.rotation.w = values[1][ki*4+3];
                }
                // Scale (default 1)
                kf.scale.x = 1; kf.scale.y = 1; kf.scale.z = 1;
                if (!values[2].empty() && (int)(ki * 3 + 2) < (int)values[2].size()) {
                    kf.scale.x = values[2][ki*3];
                    kf.scale.z = values[2][ki*3+1];
                    kf.scale.y = values[2][ki*3+2];
                }
                anim.keyframes.push_back(kf);
            }
        }

        if (!anim.keyframes.empty()) {
            result.animations.push_back(std::move(anim));
        }
    }

    return result;
}

GLBMesh loadGLBFromFile(const std::string& path) {
    auto& fs = Engine::instance().fs();
    Console::instance().printf(LogLevel::Debug, "GLB: loading %s", path.c_str());

    auto data = fs.read(path.c_str());
    if (data.empty()) {
        Console::instance().printf(LogLevel::Error, "GLB: file not found: %s", path.c_str());
        return GLBMesh();
    }

    return loadGLB(data.data(), data.size());
}
