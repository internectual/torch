#include "sim/nav_graph.h"
#include "ai/graph.h"
#include "core/console.h"
#include "core/engine.h"
#include "core/timer.h"
#include "script/script_engine.h"
#include "script/torquescript.h"
#include "sim/shape_base.h"
#include "sim/containers.h"
#include "sim/server_container.h"
#include "render/renderer.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <fstream>
#include <filesystem>
#include <map>
#include <set>
#include <tuple>
#include <strings.h>

namespace Nav {

// ---------------------------------------------------------------------------
// math/mRandom.cc

static uint32_t msSeed = 1376312589;

uint32_t RandomLCG::generateSeed() {
    // "A very, VERY crude LCG but good enough to generate a nice range of seed values"
    msSeed = (msSeed * 0x015a4e35u) + 1;
    msSeed = (msSeed >> 16) & 0x7fff;
    return msSeed;
}

RandomLCG::RandomLCG() : mSeed((int32_t)generateSeed()) {}

static constexpr int32_t S32Max = 0x7fffffff;
static constexpr int32_t msQuotient = S32Max / 16807;
static constexpr int32_t msRemainder = S32Max % 16807;

uint32_t RandomLCG::randI() {
    if (mSeed <= msQuotient)
        mSeed = (mSeed * 16807) % S32Max;
    else {
        const int32_t highPart = mSeed / msQuotient;
        const int32_t lowPart = mSeed % msQuotient;
        const int32_t test = (16807 * lowPart) - (msRemainder * highPart);
        mSeed = test > 0 ? test : test + S32Max;
    }
    return (uint32_t)mSeed;
}

// i + randI() % (n - i + 1); the span is taken in 64 bits so a full-range
// request does not divide by the wrapped zero.
int32_t RandomLCG::randI(int32_t i, int32_t n) {
    const int64_t span = (int64_t)n - (int64_t)i + 1;
    if (span <= 0) return i;
    return (int32_t)((int64_t)i + (int64_t)(randI() % (uint64_t)span));
}

float RandomLCG::randF() {
    return float(randI()) * float(1.0 / 2147483647.0);
}

float RandomLCG::randF(float i, float n) {
    return i + (n - i) * randF();
}

RandomLCG& gRandGen() {
    static RandomLCG generator;
    return generator;
}

void setGlobalRandSeed(uint32_t seed) {
    gRandGen().setSeed((int32_t)seed);
}

// ---------------------------------------------------------------------------
// Hooks

static RayCastFn& rayCaster() {
    static RayCastFn cast;
    return cast;
}

void setRayCaster(RayCastFn cast) { rayCaster() = std::move(cast); }

bool castRay(const Point3& start, const Point3& end, uint32_t mask, RayHit& hit) {
    return rayCaster() && rayCaster()(start, end, mask, hit);
}

static FileReadFn& fileReader() {
    static FileReadFn read;
    return read;
}

void setFileReader(FileReadFn read) { fileReader() = std::move(read); }

std::vector<uint8_t> readFile(const std::string& path) {
    if (fileReader()) return fileReader()(path);
    return Engine::instance().fs().read(path.c_str());
}

} // namespace Nav

namespace {

float dAtof(const std::string& text) { return (float)std::atof(text.c_str()); }
int32_t dAtoi(const std::string& text) { return (int32_t)std::atoi(text.c_str()); }
bool dAtob(const std::string& text) {
    return strcasecmp(text.c_str(), "true") == 0 || dAtof(text) != 0.0f;
}

void conPrint(const char* text) { Console::instance().printf(LogLevel::Info, "%s", text); }

// graph.cc TrackPatch: script functions routed through here so the profiler
// sees them, with timing kept in $patchNAvg / Total / Last / Calls.
struct TrackPatch {
    enum { MaxDepth = 12 };
    uint32_t recursed[MaxDepth + 1] = {};
    uint32_t totalMS = 0, numCalls = 0, depth = 0, maxDepth = 0, lastMS = 0;
    float average = 0.0f;

    VMValue patch(TorqueScript& ts, const std::vector<VMValue>& args, const char* prefix) {
        if (depth <= MaxDepth) recursed[depth]++;
        if (++depth > maxDepth) maxDepth = depth;
        // Con::execute(argc - 1, argv + 1): the named function with the rest.
        const double saveMS = Timer::now() * 1000.0;
        const std::vector<VMValue> callArgs(args.begin() + 1, args.end());
        const VMValue result = ts.callFunction(args[0].toString(), callArgs);
        lastMS = (uint32_t)(Timer::now() * 1000.0 - saveMS);
        totalMS += lastMS;
        average = float(totalMS) / float(++numCalls);
        depth--;
        const std::string p = std::string("$") + prefix;
        ts.setGlobal(p + "Avg", VMValue(average));
        ts.setGlobal(p + "Total", VMValue((int)totalMS));
        ts.setGlobal(p + "Last", VMValue((int)lastMS));
        ts.setGlobal(p + "Calls", VMValue((int)numCalls));
        return result;
    }
};
TrackPatch gTrackProfPatch1, gTrackProfPatch2;

} // namespace

namespace {

class GroundPlanData final : public EngineObject {
public:
    TerrainGraphInfo terrain;

    bool inspect(Point2I areaPoint, Point2I areaExtent) {
        const TerrainBlock* block = ServerContainer::terrainBlockData();
        if (!block || !block->loaded || block->heights.empty() || block->size < 2 || areaExtent.x <= 0 || areaExtent.y <= 0)
            return false;
        Point3F origin;
        float squareSize = 0.0f;
        if (!ServerContainer::terrainBlock(origin, squareSize) || squareSize <= 0.0f) return false;
        const int shift = (int)std::lround(std::log2(squareSize));
        if (shift < 1 || shift > 15 || std::abs((float)(1 << shift) - squareSize) > 0.001f) return false;
        gNavGlobs.setTerrNumbers(shift);

        Point2I offset{(int)std::floor(origin.x), (int)std::floor(origin.y)};
        Point2I adjust{areaPoint.x - offset.x, areaPoint.y - offset.y};
        adjust.x &= 31;
        adjust.y &= 31;
        areaExtent.x = (areaExtent.x + adjust.x + 31) & ~31;
        areaExtent.y = (areaExtent.y + adjust.y + 31) & ~31;
        areaPoint.x -= adjust.x;
        areaPoint.y -= adjust.y;
        const Point2I gridOrigin{(int)std::floor((areaPoint.x - origin.x) / squareSize),
                                 (int)std::floor((areaPoint.y - origin.y) / squareSize)};
        const Point2I dims{areaExtent.x >> shift, areaExtent.y >> shift};
        const int64_t count64 = (int64_t)dims.x * dims.y;
        if (dims.x <= 0 || dims.y <= 0 || count64 <= 0 || count64 > 1'000'000) return false;
        const size_t count = (size_t)count64;
        terrain = TerrainGraphInfo{};
        terrain.haveGraph = true;
        terrain.originWorld = origin;
        terrain.originGrid = gridOrigin;
        terrain.gridDimensions = dims;
        terrain.gridTopRight = {gridOrigin.x + dims.x - 1, gridOrigin.y + dims.y - 1};
        terrain.nodeCount = (int32_t)count;
        terrain.navigableFlags.assign(count, GraphNodeObstructed);
        terrain.neighborFlags.assign(count, 0);
        terrain.shadowHeights.assign(count, -1.0f);
        terrain.roamRadii.assign(count, 0);
        terrain.consolidated.clear();

        const int mask = block->size - 1;
        const uint32_t collisionMask = SimContainer::InteriorObjectType | SimContainer::TurretObjectType;
        std::vector<std::array<Point3F, 2>> cellNormals(count);
        std::vector<uint8_t> split45s(count, 0);
        auto heightAt = [&](int x, int y, float& height) {
            const size_t index = (size_t)(y & mask) * block->size + (x & mask);
            if (index >= block->heights.size()) return false;
            height = block->heights[index] * block->heightScale;
            return true;
        };
        auto worldPoint = [&](int x, int y, float z) {
            return Point3F{origin.x + (float)x * squareSize, origin.y + (float)y * squareSize, z};
        };
        std::vector<std::array<uint8_t, 2>> triKinds(count, {GraphNodeObstructed, GraphNodeObstructed});
        std::vector<std::array<float, 2>> triShadows(count, {-1.0f, -1.0f});
        auto dot = [](const Point3F& a, const Point3F& b) { return a.x*b.x + a.y*b.y + a.z*b.z; };
        auto sub = [](const Point3F& a, const Point3F& b) { return Point3F{a.x-b.x,a.y-b.y,a.z-b.z}; };
        auto add = [](const Point3F& a, const Point3F& b) { return Point3F{a.x+b.x,a.y+b.y,a.z+b.z}; };
        auto scale = [](const Point3F& a, float s) { return Point3F{a.x*s,a.y*s,a.z*s}; };
        auto cross = [](const Point3F& a, const Point3F& b) {
            return Point3F{a.y*b.z-a.z*b.y, a.z*b.x-a.x*b.z, a.x*b.y-a.y*b.x};
        };
        struct Plane { Point3F point, normal; };
        auto clearanceAbove = [&](const Point3F& minimum, const Point3F& middle, const Point3F& maximum,
                                  const Point3F& n1, const Point3F& n2, const Point3F& n3) {
            const float highest = std::max({minimum.z, middle.z, maximum.z});
            const Point3F boxMin{std::min({minimum.x,middle.x,maximum.x})-1,
                                 std::min({minimum.y,middle.y,maximum.y})-1,
                                 std::min({minimum.z,middle.z,maximum.z})};
            const Point3F boxMax{std::max({minimum.x,middle.x,maximum.x})+1,
                                 std::max({minimum.y,middle.y,maximum.y})+1,
                                 std::max({minimum.z,middle.z,maximum.z})+1000};
            Point3F bottom=cross(sub(middle,maximum),sub(middle,minimum));
            if (bottom.z>0) bottom.z=-bottom.z;
            const Plane planes[5]={{add(minimum,scale(n1,.8f)),n1},{add(middle,scale(n2,.8f)),n2},
                                   {add(maximum,scale(n3,.8f)),n3},{minimum,bottom},{boxMax,{0,0,1}}};
            std::vector<PlayerPrediction::Triangle> geometry;
            ServerContainer::gatherGeometry(boxMin,boxMax,false,true,geometry);
            float lowest=std::numeric_limits<float>::max(); bool found=false;
            for (const auto& obstacle:geometry) {
                std::vector<Point3F> polygon{obstacle.a,obstacle.b,obstacle.c};
                for (const auto& plane:planes) {
                    if (polygon.empty()) break;
                    std::vector<Point3F> clipped;
                    Point3F previous=polygon.back();
                    float prev=dot(plane.normal,sub(previous,plane.point));
                    for (const auto& current:polygon) {
                        const float cur=dot(plane.normal,sub(current,plane.point));
                        const bool inPrev=prev<=0, inCur=cur<=0;
                        if (inPrev!=inCur && std::abs(prev-cur)>1e-12f)
                            clipped.push_back(add(previous,scale(sub(current,previous),prev/(prev-cur))));
                        if (inCur) clipped.push_back(current);
                        previous=current; prev=cur;
                    }
                    polygon=std::move(clipped);
                }
                for (const auto& vertex:polygon) { found=true; lowest=std::min(lowest,vertex.z); }
            }
            return found ? lowest-highest : -1.0f;
        };
        for (int y = 0; y < dims.y; ++y) for (int x = 0; x < dims.x; ++x) {
            const size_t index = (size_t)y * dims.x + x;
            const int gx = gridOrigin.x + x, gy = gridOrigin.y + y;
            const size_t empty = (size_t)(gy & mask) * block->size + (gx & mask);
            if (!block->emptySquares.empty() && empty < block->emptySquares.size() && block->emptySquares[empty])
                continue;
            float h[4];
            if (!heightAt(gx, gy, h[0]) || !heightAt(gx, gy+1, h[1]) ||
                !heightAt(gx+1, gy, h[2]) || !heightAt(gx+1, gy+1, h[3])) continue;
            const Point3F p00=worldPoint(gx,gy,h[0]), p01=worldPoint(gx,gy+1,h[1]);
            const Point3F p10=worldPoint(gx+1,gy,h[2]), p11=worldPoint(gx+1,gy+1,h[3]);
            const bool split45 = (((gx & mask) ^ (gy & mask)) & 1) == 0;
            split45s[index] = split45 ? 1 : 0;
            const Point3F* triangles[2][3] = {};
            if (split45) {
                triangles[0][0]=&p00; triangles[0][1]=&p01; triangles[0][2]=&p11;
                triangles[1][0]=&p00; triangles[1][1]=&p11; triangles[1][2]=&p10;
            } else {
                triangles[0][0]=&p00; triangles[0][1]=&p01; triangles[0][2]=&p10;
                triangles[1][0]=&p01; triangles[1][1]=&p11; triangles[1][2]=&p10;
            }
            for (int triangle=0; triangle<2; ++triangle) {
                Point3F normal = PlayerPrediction::cross(
                    PlayerPrediction::sub(*triangles[triangle][1], *triangles[triangle][0]),
                    PlayerPrediction::sub(*triangles[triangle][2], *triangles[triangle][0]));
                const float length = PlayerPrediction::length(normal);
                if (length > 1e-12f) normal = PlayerPrediction::mul(normal, 1.0f / length);
                if (normal.z < 0.0f) normal = PlayerPrediction::mul(normal, -1.0f);
                cellNormals[index][triangle] = normal;
            }
            bool openTriangle[2] = {true, true};
            for (int t=0;t<2;++t) for (int e=0;e<3;++e) {
                NavRayInfo hit;
                if (navCastRay(*triangles[t][e], *triangles[t][(e+1)%3], collisionMask, hit))
                    openTriangle[t]=false;
            }
            for (int t=0;t<2;++t) {
                if (!openTriangle[t]) continue;
                Point3F minimum{}, middle{}, maximum{}, n1{}, n2{}, n3{};
                if (split45 && t==0) {
                    minimum=p00; middle=p01; maximum=p11; n1={-1,0,0}; n2={0,1,0}; n3={.7071f,-.7071f,0};
                } else if (split45) {
                    minimum=p00; middle=p11; maximum=p10; n1={-.7071f,.7071f,0}; n2={1,0,0}; n3={0,-1,0};
                } else if (t==0) {
                    minimum=p00; middle=p01; maximum=p10; n1={-1,0,0}; n2={.7071f,.7071f,0}; n3={0,-1,0};
                } else {
                    minimum=p01; middle=p11; maximum=p10; n1={0,1,0}; n2={1,0,0}; n3={-.7071f,-.7071f,0};
                }
                const float clearance=clearanceAbove(minimum,middle,maximum,n1,n2,n3);
                triShadows[index][t]=clearance;
                triKinds[index][t]=clearance<0 ? GraphNodeClear :
                    (clearance>2.2f ? GraphNodeShadowed : GraphNodeObstructed);
            }
        }

        auto packBits = [&](int index, uint8_t type) {
            uint8_t bits = 0;
            const int x = index % dims.x, y = index / dims.x;
            const int cellsX[4] = {x-1, x, x-1, x};
            const int cellsY[4] = {y-1, y-1, y, y};
            for (int quadrant=0; quadrant<4; ++quadrant) {
                const int cx=cellsX[quadrant], cy=cellsY[quadrant];
                const int bit=quadrant*2;
                if (cx<0||cy<0||cx>=dims.x||cy>=dims.y) {
                    if (type==GraphNodeObstructed) bits |= (uint8_t)(3u<<bit);
                    continue;
                }
                const auto& kinds=triKinds[(size_t)cy*dims.x+cx];
                if (kinds[0]==type) bits |= (uint8_t)(1u<<bit);
                if (kinds[1]==type) bits |= (uint8_t)(1u<<(bit+1));
            }
            const auto& current=triKinds[(size_t)index];
            if (current[0]==type) bits |= 1u<<6;
            if (current[1]==type) bits |= 1u<<7;
            return bits;
        };
        for (size_t i=0;i<count;++i) {
            const uint8_t obstacles=packBits((int)i,GraphNodeObstructed);
            const bool split45=split45s[i]!=0;
            const bool fullyBlocked=split45 ? obstacles==0xff :
                (obstacles&(1u<<1)) && (obstacles&(1u<<2)) && (obstacles&(1u<<5)) && (obstacles&(1u<<6));
            if (fullyBlocked) {
                terrain.navigableFlags[i]=GraphNodeObstructed;
                continue;
            }
            const uint8_t shadows=packBits((int)i,GraphNodeShadowed);
            if (shadows) {
                terrain.navigableFlags[i]=GraphNodeShadowed;
                const int cellX=(int)(i%dims.x), cellY=(int)(i/dims.x);
                const int x[4]={cellX-1,cellX,cellX-1,cellX};
                const int y[4]={cellY-1,cellY-1,cellY,cellY};
                float minimum=std::numeric_limits<float>::max();
                for (int q=0;q<4;++q) {
                    if (x[q]<0||y[q]<0||x[q]>=dims.x||y[q]>=dims.y) continue;
                    const auto& values=triShadows[(size_t)y[q]*dims.x+x[q]];
                    for (int t=0;t<2;++t) if (shadows&(1u<<(q*2+t))) minimum=std::min(minimum,values[t]);
                }
                terrain.shadowHeights[i]=minimum;
            } else terrain.navigableFlags[i]=GraphNodeClear;
            const int x=(int)(i%dims.x), y=(int)(i/dims.x);
            const int gx=gridOrigin.x+x, gy=gridOrigin.y+y;
            float z=0;
            if (heightAt(gx,gy,z)) {
                const Point3F p=worldPoint(gx,gy,z);
                const float water=ServerContainer::waterSurfaceAt(p.x,p.y);
                if (std::isfinite(water) && water>p.z) terrain.navigableFlags[i]=GraphNodeSubmerged;
            }
        }
        for (int y=0;y<dims.y;++y) for (int x=0;x<dims.x;++x) {
            const size_t i=(size_t)y*dims.x+x;
            if ((terrain.navigableFlags[i]&7u)==GraphNodeObstructed) continue;
            const int gx=gridOrigin.x+x,gy=gridOrigin.y+y;
            bool steep=false;
            for (float angle=15.0f*3.14159265358979323846f/8.0f;angle>0.0f;
                 angle-=3.14159265358979323846f/4.0f) {
                const Point2F sample{gx*squareSize+std::cos(angle)*0.2f,
                                     gy*squareSize+std::sin(angle)*0.2f};
                Point3F normal{};
                if (ServerContainer::terrainHeight(sample,nullptr,&normal,true)&&normal.z<gNavGlobs.mWalkableDot) {
                    steep=true;
                    break;
                }
            }
            if (steep) terrain.navigableFlags[i] |= GroundNodeSteep;
        }
        for (int y=0;y<dims.y;++y) for (int x=0;x<dims.x;++x) {
            const size_t index=(size_t)y*dims.x+x;
            if (terrain.navigableFlags[index]==GraphNodeObstructed) continue;
            const uint8_t obstacles=packBits((int)index,GraphNodeObstructed);
            uint8_t neighbors=0;
            if (split45s[index]) {
                if (!(obstacles&(1u<<0)) || !(obstacles&(1u<<1))) neighbors|=1u<<0;
                if (!(obstacles&(1u<<1)) || !(obstacles&(1u<<2))) neighbors|=1u<<1;
                if (!(obstacles&(1u<<4)) || !(obstacles&(1u<<0))) neighbors|=1u<<2;
                if (!(obstacles&(1u<<2)) || !(obstacles&(1u<<3))) neighbors|=1u<<3;
                if (!(obstacles&(1u<<4)) || !(obstacles&(1u<<5))) neighbors|=1u<<4;
                if (!(obstacles&(1u<<3)) || !(obstacles&(1u<<7))) neighbors|=1u<<5;
                if (!(obstacles&(1u<<5)) || !(obstacles&(1u<<6))) neighbors|=1u<<6;
                if (!(obstacles&(1u<<6)) || !(obstacles&(1u<<7))) neighbors|=1u<<7;
            } else {
                if (!(obstacles&(1u<<0)) && !(obstacles&(1u<<1))) neighbors|=1u<<0;
                if (!(obstacles&(1u<<1)) || !(obstacles&(1u<<2))) neighbors|=1u<<1;
                if (!(obstacles&(1u<<1)) || !(obstacles&(1u<<5))) neighbors|=1u<<2;
                if (!(obstacles&(1u<<2)) && !(obstacles&(1u<<3))) neighbors|=1u<<3;
                if (!(obstacles&(1u<<4)) && !(obstacles&(1u<<5))) neighbors|=1u<<4;
                if (!(obstacles&(1u<<6)) || !(obstacles&(1u<<2))) neighbors|=1u<<5;
                if (!(obstacles&(1u<<5)) || !(obstacles&(1u<<6))) neighbors|=1u<<6;
                if (!(obstacles&(1u<<6)) && !(obstacles&(1u<<7))) neighbors|=1u<<7;
            }
            terrain.neighborFlags[index]=neighbors;
        }
        std::vector<uint8_t> nodeTypes(count, 0);
        std::vector<int8_t> levels(count, -1);
        auto expectedNeighbors = [&](int x, int y) {
            uint8_t expected=0;
            for (int dir=0;dir<8;++dir) {
                const Point2I off=TerrainGraphInfo::gridOffs[dir];
                if (x+off.x>=0&&y+off.y>=0&&x+off.x<dims.x&&y+off.y<dims.y)
                    expected |= (uint8_t)(1u<<dir);
            }
            return expected;
        };
        for (int y=0;y<dims.y;++y) for (int x=0;x<dims.x;++x) {
            const size_t i=(size_t)y*dims.x+x;
            const uint8_t kind=terrain.navigableFlags[i]&7u;
            if (kind==GraphNodeObstructed) continue;
            nodeTypes[i]=kind==GraphNodeShadowed ? 2 : kind==GraphNodeSubmerged ? 3 : 1;
            if (kind==GraphNodeSubmerged || kind==GraphNodeShadowed ||
                terrain.neighborFlags[i]==expectedNeighbors(x,y)) levels[i]=0;
        }
        const ScriptObject* graphObject=ScriptEngine::instance().findObject("NavGraph");
        float maxAngle=45.0f;
        if (graphObject) {
            const auto angle=graphObject->fields.find("conjoinAngleDev");
            if (angle!=graphObject->fields.end()) maxAngle=(float)std::atof(angle->second.toString().c_str());
        }
        const float dotLimit=std::cos(maxAngle*3.14159265358979323846f/180.0f);
        for (int level=1;level<=6;++level) {
            const int side=1<<level;
            for (int y=0;y+side<=dims.y;++y) for (int x=0;x+side<=dims.x;++x) {
                const int gx=gridOrigin.x+x, gy=gridOrigin.y+y;
                if ((gx&(side-1))||(gy&(side-1))) continue;
                const uint8_t type=nodeTypes[(size_t)y*dims.x+x];
                if (!type || type==2) continue;
                bool same=true, flat=true;
                Point3F normalSum{0,0,0};
                for (int by=0;by<side&&same;++by) for (int bx=0;bx<side;++bx) {
                    const size_t i=(size_t)(y+by)*dims.x+x+bx;
                    if (nodeTypes[i]!=type || levels[i]!=level-1) { same=false; break; }
                    normalSum.x += cellNormals[i][0].x + cellNormals[i][1].x;
                    normalSum.y += cellNormals[i][0].y + cellNormals[i][1].y;
                    normalSum.z += cellNormals[i][0].z + cellNormals[i][1].z;
                }
                if (!same) continue;
                if (type!=3) {
                    const float nlen=std::sqrt(normalSum.x*normalSum.x+normalSum.y*normalSum.y+normalSum.z*normalSum.z);
                    if (nlen<1e-8f) continue;
                    const Point3F median{normalSum.x/nlen,normalSum.y/nlen,normalSum.z/nlen};
                    for (int by=0;by<side&&flat;++by) for (int bx=0;bx<side;++bx) {
                        const auto& ns=cellNormals[(size_t)(y+by)*dims.x+x+bx];
                        for (const auto& n:ns)
                            if (n.x*median.x+n.y*median.y+n.z*median.z<=dotLimit) { flat=false; break; }
                    }
                }
                if (flat) for (int by=0;by<side;++by) for (int bx=0;bx<side;++bx)
                    levels[(size_t)(y+by)*dims.x+x+bx]=(int8_t)level;
            }
        }
        bool changed=true;
        while (changed) {
            changed=false;
            for (int y=0;y<dims.y&&!changed;++y) for (int x=0;x<dims.x&&!changed;++x) {
                const size_t i=(size_t)y*dims.x+x;
                const int level=levels[i];
                if (level<2) continue;
                bool cap=false;
                for (int dir=0;dir<8&&!cap;++dir) {
                    const Point2I off=TerrainGraphInfo::gridOffs[dir];
                    const int nx=x+off.x,ny=y+off.y;
                    if (nx<0||ny<0||nx>=dims.x||ny>=dims.y) continue;
                    const int adjacent=levels[(size_t)ny*dims.x+nx];
                    if (level>adjacent+1) cap=true;
                }
                if (!cap) continue;
                const int side=1<<level;
                const int gx=gridOrigin.x+x,gy=gridOrigin.y+y;
                const int startX=(gx&~(side-1))-gridOrigin.x;
                const int startY=(gy&~(side-1))-gridOrigin.y;
                for (int by=0;by<side;++by) for (int bx=0;bx<side;++bx) {
                    const int cx=startX+bx,cy=startY+by;
                    if (cx>=0&&cy>=0&&cx<dims.x&&cy<dims.y)
                        levels[(size_t)cy*dims.x+cx]=(int8_t)(level-1);
                }
                changed=true;
            }
        }
        std::vector<uint8_t> emitted(count,0);
        for (int level=6;level>=0;--level) {
            const int side=1<<level;
            for (int y=0;y+side<=dims.y;++y) for (int x=0;x+side<=dims.x;++x) {
                const int gx=gridOrigin.x+x, gy=gridOrigin.y+y;
                if ((gx&(side-1))||(gy&(side-1))) continue;
                const size_t first=(size_t)y*dims.x+x;
                const uint8_t type=nodeTypes[first];
                if (!type||levels[first]!=level||emitted[first]) continue;
                bool uniform=true;
                for (int by=0;by<side&&uniform;++by) for (int bx=0;bx<side;++bx) {
                    const size_t i=(size_t)(y+by)*dims.x+x+bx;
                    if (nodeTypes[i]!=type||levels[i]!=level||emitted[i]) { uniform=false; break; }
                }
                if (!uniform) continue;
                OutdoorNodeInfo node;
                node.level=(int8_t)level;
                node.x=(int16_t)gx;
                node.y=(int16_t)gy;
                terrain.consolidated.push_back(node);
                for (int by=0;by<side;++by) for (int bx=0;bx<side;++bx)
                    emitted[(size_t)(y+by)*dims.x+x+bx]=1;
            }
        }
        for (int y=0;y<dims.y;++y) for (int x=0;x<dims.x;++x) {
            const size_t i=(size_t)y*dims.x+x;
            if (!nodeTypes[i] || emitted[i]) continue;
            OutdoorNodeInfo node;
            node.level=0;
            node.x=(int16_t)(gridOrigin.x+x);
            node.y=(int16_t)(gridOrigin.y+y);
            terrain.consolidated.push_back(node);
        }
        terrain.doFinalDataSetup();
        return terrain.consolidated.size() <= 32767;
    }
};

class FloorPlanData final : public EngineObject {
public:
    std::vector<std::string> staticCenters;
    std::vector<std::string> staticGeometry;
    std::vector<Point3F> hints;
    EdgeInfoList edges;
    NodeInfoList nodes;
    GraphVolumeList volumes;
    std::vector<Point3F> chutes;
    std::set<std::vector<std::array<int64_t,3>>> surfaceKeys;
    bool generated = false;

    void addInventoryNode(Point3F position) {
        if (nodes.size() >= 32767) return;
        position.z += 1.0f;
        IndoorNodeInfo node;
        node.pos = position;
        node.flags.set(IndoorNodeInfo::Inventory);
        nodes.push_back(node);

        GraphVolInfo volume;
        volume.mPlaneIndex = (int32_t)volumes.mPlanes.size();
        volume.mPlaneCount = 6;
        const Point3F p[6] = {
            {position.x-0.8f,position.y,position.z}, {position.x,position.y+0.8f,position.z},
            {position.x+0.8f,position.y,position.z}, {position.x,position.y-0.8f,position.z},
            {position.x,position.y,position.z-1.0f}, {position.x,position.y,position.z+2.0f}};
        const Point3F n[6] = {{-1,0,0},{0,1,0},{1,0,0},{0,-1,0},{0,0,-1},{0,0,1}};
        for (int i=0;i<6;++i)
            volumes.mPlanes.push_back({n[i].x,n[i].y,n[i].z,-(n[i].x*p[i].x+n[i].y*p[i].y+n[i].z*p[i].z)});
        volumes.push_back(volume);
    }

    struct WalkSurface {
        int node = -1;
        std::vector<Point3F> vertices;
        const World::WorldObject* owner = nullptr;
        std::vector<uint16_t> zones;
    };
    struct BlockingSurface {
        std::vector<Point3F> vertices;
        Point3F normal;
        Point3F min, max;
    };

    int addWalkSurface(std::vector<Point3F> vertices) {
        if (vertices.size() < 3 || nodes.size() >= 32767) return -1;
        for (size_t i=0;i<vertices.size();++i) {
            const auto& a=vertices[i];
            const auto& b=vertices[(i+1)%vertices.size()];
            if (!std::isfinite(a.x)||!std::isfinite(a.y)||!std::isfinite(a.z)) return -1;
            if (std::hypot(b.x-a.x,b.y-a.y)<1e-5f) return -1;
        }
        Point3F normal{};
        for (size_t i = 1; i + 1 < vertices.size(); ++i) {
            const Point3F a{vertices[i].x-vertices[0].x,vertices[i].y-vertices[0].y,vertices[i].z-vertices[0].z};
            const Point3F b{vertices[i+1].x-vertices[0].x,vertices[i+1].y-vertices[0].y,vertices[i+1].z-vertices[0].z};
            normal = {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};
            const float length=std::sqrt(normal.x*normal.x+normal.y*normal.y+normal.z*normal.z);
            if (length > 1e-5f) {
                normal={normal.x/length,normal.y/length,normal.z/length};
                break;
            }
        }
        if (normal.z < 0.0f) {
            std::reverse(vertices.begin(),vertices.end());
            normal={-normal.x,-normal.y,-normal.z};
        }
        if (normal.z < gNavGlobs.mWalkableDot) return -1;
        std::vector<std::array<int64_t,3>> key;
        key.reserve(vertices.size());
        for (const auto& vertex:vertices)
            key.push_back({std::llround(vertex.x*1000.0),std::llround(vertex.y*1000.0),std::llround(vertex.z*1000.0)});
        std::sort(key.begin(),key.end());
        if (!surfaceKeys.insert(std::move(key)).second) return -2;
        Point3F center{};
        for (const auto& vertex:vertices) {
            center.x+=vertex.x; center.y+=vertex.y; center.z+=vertex.z;
        }
        const float inverseCount=1.0f/(float)vertices.size();
        center={center.x*inverseCount,center.y*inverseCount,center.z*inverseCount};

        const int nodeIndex=(int)nodes.size();
        IndoorNodeInfo node;
        // Keep the node over the polygon centroid in XY. Offsetting along a
        // sloped surface normal can push narrow floor polygons outside their
        // projected wall planes.
        node.pos={center.x,center.y,center.z+1.0f};
        node.flags.set(IndoorNodeInfo::Algorithmic);
        nodes.push_back(node);

        GraphVolInfo volume;
        volume.mPlaneIndex=(int32_t)volumes.mPlanes.size();
        volume.mPlaneCount=(int32_t)vertices.size()+2;
        for (size_t i=0;i<vertices.size();++i) {
            const Point3F& a=vertices[i];
            const Point3F& b=vertices[(i+1)%vertices.size()];
            Point3F wall{b.y-a.y,a.x-b.x,0};
            const float length=std::sqrt(wall.x*wall.x+wall.y*wall.y);
            if (length<1e-5f) return -1;
            wall={wall.x/length,wall.y/length,0};
            if (wall.x*(center.x-a.x)+wall.y*(center.y-a.y)>0.0f)
                wall={-wall.x,-wall.y,0};
            volumes.mPlanes.push_back({wall.x,wall.y,wall.z,-(wall.x*a.x+wall.y*a.y+wall.z*a.z)});
        }
        const Point3F floorNormal{-normal.x,-normal.y,-normal.z};
        volumes.mPlanes.push_back({floorNormal.x,floorNormal.y,floorNormal.z,
            -(floorNormal.x*vertices[0].x+floorNormal.y*vertices[0].y+floorNormal.z*vertices[0].z)});
        const Point3F ceiling{vertices[0].x+normal.x*2.5f,vertices[0].y+normal.y*2.5f,
                              vertices[0].z+normal.z*2.5f};
        volumes.mPlanes.push_back({normal.x,normal.y,normal.z,
            -(normal.x*ceiling.x+normal.y*ceiling.y+normal.z*ceiling.z)});
        volumes.push_back(volume);
        return nodeIndex;
    }

    enum class ShapeCoordinateFrame { TorqueZUp, NativeDTS, RendererYUp };

    static Point3F transformPoint(const World::WorldObject& object, Point3F point,
                                  ShapeCoordinateFrame frame) {
        if (frame==ShapeCoordinateFrame::NativeDTS)
            point={point.x,point.z,point.y}; // Invert the renderer's native-DTS frame into Torque space.
        else if (frame==ShapeCoordinateFrame::RendererYUp)
            point={point.x,-point.z,point.y}; // Inverse of the Torque Z-up to renderer Y-up basis.
        point={point.x*object.scale.x,point.y*object.scale.y,point.z*object.scale.z};
        const float axisLength=std::sqrt(object.rot.x*object.rot.x+object.rot.y*object.rot.y+object.rot.z*object.rot.z);
        if (axisLength>1e-6f&&std::fabs(object.rotAngleDeg)>1e-6f) {
            const Point3F axis{object.rot.x/axisLength,object.rot.y/axisLength,object.rot.z/axisLength};
            const float angle=-Math::DEG2RAD(object.rotAngleDeg),c=std::cos(angle),s=std::sin(angle);
            const Point3F cross{axis.y*point.z-axis.z*point.y,axis.z*point.x-axis.x*point.z,
                                axis.x*point.y-axis.y*point.x};
            const float dot=axis.x*point.x+axis.y*point.y+axis.z*point.z;
            point={point.x*c+cross.x*s+axis.x*dot*(1-c),point.y*c+cross.y*s+axis.y*dot*(1-c),
                   point.z*c+cross.z*s+axis.z*dot*(1-c)};
        }
        return {point.x+object.pos.x,point.y+object.pos.y,point.z+object.pos.z};
    }

    void addSurfaceEdges(const std::vector<WalkSurface>& surfaces,
                         const std::vector<BlockingSurface>& blockers) {
        using LineKey=std::array<int64_t,3>;
        struct EdgeUse { int node; Point3F a,b; float start,end; };
        std::map<LineKey,std::vector<EdgeUse>> uses;
        for (const auto& surface:surfaces) {
            if (surface.node<0) continue;
            for (size_t i=0;i<surface.vertices.size();++i) {
                const Point3F a=surface.vertices[i],b=surface.vertices[(i+1)%surface.vertices.size()];
                const float dx=b.x-a.x,dy=b.y-a.y,length=std::hypot(dx,dy);
                if (length<1e-5f) continue;
                float ux=dx/length,uy=dy/length;
                if (ux<-1e-6f||(std::fabs(ux)<=1e-6f&&uy<0.0f)) ux=-ux,uy=-uy;
                const float nx=-uy,ny=ux;
                const float offset=nx*a.x+ny*a.y;
                const LineKey key{std::llround(ux*100000.0),std::llround(uy*100000.0),
                                  std::llround(offset*100.0)};
                const float start=a.x*ux+a.y*uy,end=b.x*ux+b.y*uy;
                uses[key].push_back({surface.node,a,b,std::min(start,end),std::max(start,end)});
            }
        }
        std::set<std::pair<int,int>> connected;
        for (auto& [key,edgeUses]:uses) {
            std::sort(edgeUses.begin(),edgeUses.end(),[](const EdgeUse& a,const EdgeUse& b) {
                return a.start<b.start;
            });
            float ux=(float)key[0]/100000.0f,uy=(float)key[1]/100000.0f;
            const float directionLength=std::hypot(ux,uy);
            if (directionLength<1e-5f) continue;
            ux/=directionLength; uy/=directionLength;
            const float nx=-uy,ny=ux,lineOffset=(float)key[2]/100.0f;
            auto pointAt=[&](const EdgeUse& use,float parameter) {
                const float ta=use.a.x*ux+use.a.y*uy,tb=use.b.x*ux+use.b.y*uy;
                const float fraction=std::fabs(tb-ta)>1e-6f?(parameter-ta)/(tb-ta):0.0f;
                return Point3F{use.a.x+(use.b.x-use.a.x)*fraction,
                               use.a.y+(use.b.y-use.a.y)*fraction,
                               use.a.z+(use.b.z-use.a.z)*fraction};
            };
            auto blockedAt=[&](const Point3F& point) {
                for (const auto& blocker:blockers) {
                    if (blocker.vertices.size()<3) continue;
                    if (point.x<blocker.min.x-0.05f||point.x>blocker.max.x+0.05f||
                        point.y<blocker.min.y-0.05f||point.y>blocker.max.y+0.05f||
                        point.z<blocker.min.z-0.05f||point.z>blocker.max.z+0.05f) continue;
                    const Point3F& origin=blocker.vertices[0];
                    const float planeDistance=blocker.normal.x*(point.x-origin.x)+
                        blocker.normal.y*(point.y-origin.y)+blocker.normal.z*(point.z-origin.z);
                    if (std::fabs(planeDistance)>0.05f) continue;
                    const float ax=std::fabs(blocker.normal.x),ay=std::fabs(blocker.normal.y),
                                az=std::fabs(blocker.normal.z);
                    auto project=[&](const Point3F& p) -> Point2F {
                        if (ax>=ay&&ax>=az) return {p.y,p.z};
                        if (ay>=az) return {p.x,p.z};
                        return {p.x,p.y};
                    };
                    const Point2F test=project(point);
                    float winding=0.0f;
                    bool inside=true;
                    for (size_t i=0;i<blocker.vertices.size();++i) {
                        const Point2F p0=project(blocker.vertices[i]);
                        const Point2F p1=project(blocker.vertices[(i+1)%blocker.vertices.size()]);
                        const float dx=p1.x-p0.x,dy=p1.y-p0.y;
                        const float cross=dx*(test.y-p0.y)-dy*(test.x-p0.x);
                        if (std::fabs(cross)<=0.025f*std::hypot(dx,dy)) continue;
                        if (winding==0.0f) winding=cross;
                        else if ((winding<0.0f)!=(cross<0.0f)) { inside=false; break; }
                    }
                    if (inside) return true;
                }
                return false;
            };
            std::array<uint8_t,257> open{};
            for (size_t i=0;i<edgeUses.size();++i) {
                const EdgeUse& first=edgeUses[i];
                if (std::fabs(nx*first.a.x+ny*first.a.y-lineOffset)>0.025f||
                    std::fabs(nx*first.b.x+ny*first.b.y-lineOffset)>0.025f) continue;
                for (size_t j=i+1;j<edgeUses.size()&&edgeUses[j].start<first.end-0.025f;++j) {
                    const EdgeUse& second=edgeUses[j];
                    if (first.node==second.node||
                        std::fabs(nx*second.a.x+ny*second.a.y-lineOffset)>0.025f||
                        std::fabs(nx*second.b.x+ny*second.b.y-lineOffset)>0.025f) continue;
                    int a=first.node,b=second.node;
                    if (a>b) std::swap(a,b);
                    if (connected.count({a,b})) continue;
                    const float overlapStart=std::max(first.start,second.start);
                    const float overlapEnd=std::min(first.end,second.end);
                    if (overlapEnd-overlapStart<0.05f) continue;
                    const Point3F a0=pointAt(first,overlapStart),b0=pointAt(second,overlapStart);
                    const Point3F a1=pointAt(first,overlapEnd),b1=pointAt(second,overlapEnd);
                    if (std::fabs(a0.z-b0.z)>0.25f||std::fabs(a1.z-b1.z)>0.25f) continue;
                    const float overlapLength=overlapEnd-overlapStart;
                    const int samples=std::clamp((int)std::ceil(overlapLength/0.5f),20,256);
                    std::fill(open.begin(),open.begin()+samples+1,0);
                    for (int sample=0;sample<=samples;++sample) {
                        const float fraction=(float)sample/(float)samples;
                        const float parameter=overlapStart+(overlapEnd-overlapStart)*fraction;
                        const Point3F p0=pointAt(first,parameter),p1=pointAt(second,parameter);
                        const Point3F position{(p0.x+p1.x)*0.5f,(p0.y+p1.y)*0.5f,
                                               (p0.z+p1.z)*0.5f+1.0f};
                        open[sample]=!blockedAt(position);
                    }
                    int longestStart=-1,longestEnd=-1;
                    for (int sample=0;sample<=samples;) {
                        if (!open[sample]) { ++sample; continue; }
                        const int start=sample;
                        while (sample+1<=samples&&open[sample+1]) ++sample;
                        if (longestStart<0||sample-start>longestEnd-longestStart)
                            longestStart=start,longestEnd=sample;
                        ++sample;
                    }
                    if (longestStart<0||longestEnd==longestStart||
                        overlapLength*(float)(longestEnd-longestStart)/(float)samples<0.5f)
                        continue;
                    const float gateStartParam=overlapStart+(overlapEnd-overlapStart)*
                        (float)longestStart/(float)samples;
                    const float gateEndParam=overlapStart+(overlapEnd-overlapStart)*
                        (float)longestEnd/(float)samples;
                    const Point3F gateA0=pointAt(first,gateStartParam),gateB0=pointAt(second,gateStartParam);
                    const Point3F gateA1=pointAt(first,gateEndParam),gateB1=pointAt(second,gateEndParam);
                    GraphEdgeInfo edge;
                    edge.to[0].dest=a; edge.to[1].dest=b;
                    edge.segPoints[0]={(gateA0.x+gateB0.x)*0.5f,(gateA0.y+gateB0.y)*0.5f,
                                       (gateA0.z+gateB0.z)*0.5f};
                    edge.segPoints[1]={(gateA1.x+gateB1.x)*0.5f,(gateA1.y+gateB1.y)*0.5f,
                                       (gateA1.z+gateB1.z)*0.5f};
                    edge.segNormal={uy,-ux,0};
                    const Point3F nodeDelta{nodes[(size_t)b].pos.x-nodes[(size_t)a].pos.x,
                                            nodes[(size_t)b].pos.y-nodes[(size_t)a].pos.y,0};
                    if (edge.segNormal.x*nodeDelta.x+edge.segNormal.y*nodeDelta.y<0.0f)
                        edge.segNormal={-edge.segNormal.x,-edge.segNormal.y,0};
                    edges.push_back(edge);
                    connected.insert({a,b});
                }
            }
        }
    }

    void addPortalEdges(const std::vector<WalkSurface>& surfaces) {
        std::map<std::pair<int,int>,size_t> connected;
        for (size_t i=0;i<edges.size();++i) {
            const auto& edge=edges[i];
            int a=edge.to[0].dest,b=edge.to[1].dest;
            if (a>b) std::swap(a,b);
            connected[{a,b}]=i;
        }
        std::set<const World::WorldObject*> processed;
        for (const WalkSurface& surface:surfaces) {
            const World::WorldObject* object=surface.owner;
            if (!object||!object->shape||!processed.insert(object).second) continue;
            for (const auto& portal:object->shape->interiorPortals) {
                if (portal.vertices.size()<3) continue;
                float minZ=std::numeric_limits<float>::max();
                for (const Point3F& point:portal.vertices) minZ=std::min(minZ,point.z);
                std::vector<size_t> lower;
                for (size_t i=0;i<portal.vertices.size();++i)
                    if (portal.vertices[i].z<=minZ+0.05f) lower.push_back(i);
                if (lower.size()<2) continue;
                size_t lowerA=lower[0],lowerB=lower[1];
                float widest=-1.0f;
                for (size_t i=0;i<lower.size();++i) for (size_t j=i+1;j<lower.size();++j) {
                    const Point3F delta{portal.vertices[lower[j]].x-portal.vertices[lower[i]].x,
                                        portal.vertices[lower[j]].y-portal.vertices[lower[i]].y,
                                        portal.vertices[lower[j]].z-portal.vertices[lower[i]].z};
                    const float width=delta.x*delta.x+delta.y*delta.y;
                    if (width>widest) widest=width,lowerA=lower[i],lowerB=lower[j];
                }
                if (widest<0.25f) continue;
                const Point3F gate0=transformPoint(*object,portal.vertices[lowerA],
                                                    ShapeCoordinateFrame::TorqueZUp);
                const Point3F gate1=transformPoint(*object,portal.vertices[lowerB],
                                                    ShapeCoordinateFrame::TorqueZUp);
                const Point3F gateCenter{(gate0.x+gate1.x)*0.5f,(gate0.y+gate1.y)*0.5f,
                                         (gate0.z+gate1.z)*0.5f};
                auto nearestInZone=[&](uint16_t zone) {
                    int nearest=-1;
                    float nearestDistance=std::numeric_limits<float>::max();
                    for (const WalkSurface& candidate:surfaces) {
                        if (candidate.owner!=object||candidate.node<0||
                            std::find(candidate.zones.begin(),candidate.zones.end(),zone)==candidate.zones.end()) continue;
                        const Point3F delta{nodes[(size_t)candidate.node].pos.x-gateCenter.x,
                                            nodes[(size_t)candidate.node].pos.y-gateCenter.y,
                                            nodes[(size_t)candidate.node].pos.z-gateCenter.z};
                        const float distance=std::sqrt(delta.x*delta.x+delta.y*delta.y+delta.z*delta.z);
                        if (distance<nearestDistance) nearestDistance=distance,nearest=candidate.node;
                    }
                    return std::pair<int,float>{nearest,nearestDistance};
                };
                const auto front=nearestInZone(portal.zoneFront),back=nearestInZone(portal.zoneBack);
                if (front.first<0||back.first<0||front.first==back.first) continue;
                int a=front.first,b=back.first;
                if (a>b) std::swap(a,b);
                GraphEdgeInfo edge;
                edge.to[0].dest=a; edge.to[1].dest=b;
                edge.segPoints[0]=gate0; edge.segPoints[1]=gate1;
                const Point3F delta{nodes[(size_t)b].pos.x-nodes[(size_t)a].pos.x,
                                    nodes[(size_t)b].pos.y-nodes[(size_t)a].pos.y,0};
                const float length=std::hypot(delta.x,delta.y);
                if (length>1e-5f) edge.segNormal={delta.x/length,delta.y/length,0};
                else {
                    const float gateLength=std::hypot(gate1.x-gate0.x,gate1.y-gate0.y);
                    if (gateLength<1e-5f) continue;
                    edge.segNormal={(gate1.y-gate0.y)/gateLength,(gate0.x-gate1.x)/gateLength,0};
                }
                const auto existing=connected.find({a,b});
                if (existing==connected.end()) {
                    connected[{a,b}]=edges.size();
                    edges.push_back(edge);
                } else {
                    const GraphEdgeInfo& previous=edges[existing->second];
                    const Point3F previousDelta{previous.segPoints[1].x-previous.segPoints[0].x,
                                                previous.segPoints[1].y-previous.segPoints[0].y,
                                                previous.segPoints[1].z-previous.segPoints[0].z};
                    const Point3F gateDelta{gate1.x-gate0.x,gate1.y-gate0.y,gate1.z-gate0.z};
                    if (gateDelta.x*gateDelta.x+gateDelta.y*gateDelta.y+gateDelta.z*gateDelta.z>
                        previousDelta.x*previousDelta.x+previousDelta.y*previousDelta.y+
                        previousDelta.z*previousDelta.z)
                        edges[existing->second]=edge;
                }
            }
        }
    }

    void addConnectorEdge(int first,int second) {
        if (first<0||second<0||first>=(int)nodes.size()||second>=(int)nodes.size()) return;
        const Point3F a=nodes[(size_t)first].pos,b=nodes[(size_t)second].pos;
        const float dx=b.x-a.x,dy=b.y-a.y,length=std::sqrt(dx*dx+dy*dy);
        const Point3F midpoint{(a.x+b.x)*0.5f,(a.y+b.y)*0.5f,(a.z+b.z)*0.5f};
        const Point3F tangent=length<1e-5f?Point3F{0,0.5f,0}:
            Point3F{-dy/length*0.5f,dx/length*0.5f,0};
        GraphEdgeInfo edge;
        edge.to[0].dest=first; edge.to[1].dest=second;
        edge.segPoints[0]={midpoint.x+tangent.x,midpoint.y+tangent.y,midpoint.z};
        edge.segPoints[1]={midpoint.x-tangent.x,midpoint.y-tangent.y,midpoint.z};
        edge.segNormal=length<1e-5f?Point3F{1,0,0}:Point3F{dx/length,dy/length,0};
        edges.push_back(edge);
    }

    void addStaticCenter(const std::string& name) {
        if (std::find(staticCenters.begin(),staticCenters.end(),name)==staticCenters.end())
            staticCenters.push_back(name);
    }
    void addStaticGeom(const std::string& name) {
        if (std::find(staticGeometry.begin(),staticGeometry.end(),name)==staticGeometry.end())
            staticGeometry.push_back(name);
    }
    void addHint(const Point3F& point) {
        if (std::none_of(hints.begin(),hints.end(),[&point](const Point3F& existing) {
                return std::fabs(existing.x-point.x)<1e-5f&&std::fabs(existing.y-point.y)<1e-5f&&
                       std::fabs(existing.z-point.z)<1e-5f;
            })) hints.push_back(point);
    }

    bool generate() {
        generated=false;
        nodes.clear(); edges.clear(); volumes.clear(); chutes.clear();
        surfaceKeys.clear();
        auto* ts=ScriptEngine::instance().ts();
        if (ts&&script&&!script->name.empty()) {
            if (ts->hasFunction(script->name+"::staticShapeListConstruct"))
                ts->callObjectMethod(script->name,"staticShapeListConstruct",{});
            if (ts->hasFunction(script->name+"::gameBaseListConstruct"))
                ts->callObjectMethod(script->name,"gameBaseListConstruct",{});
        }
        auto positionOf = [](const std::string& name, Point3F& position) {
            if (Engine::instance().hasGame()&&Engine::instance().game().world().getMissionObjectPosition(name,position)) return true;
            ScriptObject* object=ScriptEngine::instance().findObject(name.c_str());
            if (!object) return false;
            const std::string text=object->fields["position"].toString();
            return std::sscanf(text.c_str(),"%f %f %f",&position.x,&position.y,&position.z)==3;
        };
        std::vector<WalkSurface> walkSurfaces;
        std::vector<BlockingSurface> blockingSurfaces;
        bool hasInterior=false;
        std::set<std::string> staticGeometrySurfaces;
        if (Engine::instance().hasGame()) {
            const auto& worldObjects=Engine::instance().game().world().objects();
            auto addBlockingSurfaceWorld=[&](std::vector<Point3F> world) {
                if (world.size()<3) return;
                const Point3F& origin=world[0];
                Point3F minimum=origin,maximum=origin;
                for (const Point3F& point:world) {
                    minimum.x=std::min(minimum.x,point.x); minimum.y=std::min(minimum.y,point.y);
                    minimum.z=std::min(minimum.z,point.z); maximum.x=std::max(maximum.x,point.x);
                    maximum.y=std::max(maximum.y,point.y); maximum.z=std::max(maximum.z,point.z);
                }
                Point3F normal{};
                for (size_t i=1;i+1<world.size();++i) {
                    const Point3F a{world[i].x-origin.x,world[i].y-origin.y,world[i].z-origin.z};
                    const Point3F b{world[i+1].x-origin.x,world[i+1].y-origin.y,world[i+1].z-origin.z};
                    normal={a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};
                    const float length=std::sqrt(normal.x*normal.x+normal.y*normal.y+normal.z*normal.z);
                    if (length>1e-5f) {
                        normal={normal.x/length,normal.y/length,normal.z/length};
                        break;
                    }
                }
                const float normalLength=std::sqrt(normal.x*normal.x+normal.y*normal.y+normal.z*normal.z);
                if (!std::isfinite(normalLength)||normalLength<0.99f) return;
                if (std::fabs(normal.z)<gNavGlobs.mWalkableDot)
                    blockingSurfaces.push_back({std::move(world),normal,minimum,maximum});
            };
            auto addBlockingSurface=[&](const World::WorldObject& object,const std::vector<Point3F>& local,
                                        ShapeCoordinateFrame frame) {
                std::vector<Point3F> world;
                world.reserve(local.size());
                for (const Point3F& point:local) world.push_back(transformPoint(object,point,frame));
                addBlockingSurfaceWorld(std::move(world));
            };
            auto addSurface=[&](const World::WorldObject& object,const std::vector<Point3F>& local,
                                ShapeCoordinateFrame frame,const std::vector<uint16_t>& zones) {
                std::vector<Point3F> world;
                world.reserve(local.size());
                for (const auto& point:local) world.push_back(transformPoint(object,point,frame));
                const int node=addWalkSurface(world);
                if (node>=0) walkSurfaces.push_back({node,std::move(world),&object,zones});
                return node>=0||node==-2;
            };
            // A mesh triangle fully covered by an existing coplanar floor is
            // not a second walk surface (notably, static pads placed on DIF
            // floors). Leave partially protruding geometry available to add.
            auto coveredByWalkSurface=[&](const std::vector<Point3F>& triangle) {
                for (const auto& surface:walkSurfaces) {
                    if (surface.vertices.size()<3) continue;
                    const Point3F& origin=surface.vertices[0];
                    Point3F normal{};
                    for (size_t i=1;i+1<surface.vertices.size();++i) {
                        const Point3F a{surface.vertices[i].x-origin.x,surface.vertices[i].y-origin.y,
                                        surface.vertices[i].z-origin.z};
                        const Point3F b{surface.vertices[i+1].x-origin.x,surface.vertices[i+1].y-origin.y,
                                        surface.vertices[i+1].z-origin.z};
                        normal={a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};
                        const float length=std::sqrt(normal.x*normal.x+normal.y*normal.y+normal.z*normal.z);
                        if (length>1e-5f) {
                            normal={normal.x/length,normal.y/length,normal.z/length};
                            break;
                        }
                    }
                    if (normal.z<0.0f) normal={-normal.x,-normal.y,-normal.z};
                    if (normal.z<gNavGlobs.mWalkableDot) continue;
                    bool covered=true;
                    for (const Point3F& point:triangle) {
                        const float planeDistance=normal.x*(point.x-origin.x)+normal.y*(point.y-origin.y)+
                                                  normal.z*(point.z-origin.z);
                        if (std::fabs(planeDistance)>0.025f) { covered=false; break; }
                        float winding=0.0f;
                        for (size_t i=0;i<surface.vertices.size();++i) {
                            const Point3F& a=surface.vertices[i];
                            const Point3F& b=surface.vertices[(i+1)%surface.vertices.size()];
                            const float ex=b.x-a.x,ey=b.y-a.y;
                            const float cross=ex*(point.y-a.y)-ey*(point.x-a.x);
                            const float tolerance=0.025f*std::hypot(ex,ey);
                            if (std::fabs(cross)<=tolerance) continue;
                            if (winding==0.0f) winding=cross;
                            else if ((winding<0.0f)!=(cross<0.0f)) { covered=false; break; }
                        }
                        if (!covered) break;
                    }
                    if (covered) return true;
                }
                return false;
            };
            for (const auto& object:worldObjects) {
                if (!strcasecmp(object.className.c_str(),"InteriorInstance")) {
                    hasInterior=true;
                    if (!object.shape) continue;
                    bool foundWalkSurface=false;
                    for (const auto& surface:object.shape->interiorSurfaces) {
                        addBlockingSurface(object,surface.vertices,ShapeCoordinateFrame::TorqueZUp);
                        if (addSurface(object,surface.vertices,ShapeCoordinateFrame::TorqueZUp,surface.zones))
                            foundWalkSurface=true;
                    }
                    // Some DIFs keep walkable collision faces in the hull mesh
                    // without a corresponding render surface (for example,
                    // textureless/null faces). Use the hull as a fallback only
                    // when this interior yielded no walkable retained surface.
                    if (!foundWalkSurface) {
                        const auto& collisionVerts=object.shape->collisionVerts;
                        const auto& collisionIndices=object.shape->collisionIndices;
                        for (size_t i=0;i+2<collisionIndices.size();i+=3) {
                            std::vector<Point3F> triangle;
                            triangle.reserve(3);
                            for (size_t j=0;j<3;++j) {
                                const size_t offset=(size_t)collisionIndices[i+j]*3;
                                if (offset>collisionVerts.size()||collisionVerts.size()-offset<3) {
                                    triangle.clear();
                                    break;
                                }
                                triangle.push_back({collisionVerts[offset],collisionVerts[offset+1],
                                                    collisionVerts[offset+2]});
                            }
                            if (triangle.size()==3) {
                                addBlockingSurface(object,triangle,ShapeCoordinateFrame::TorqueZUp);
                                addSurface(object,triangle,ShapeCoordinateFrame::TorqueZUp,{});
                            }
                        }
                    }
                }
            }
            // Static geometry explicitly included by GameBase::findStaticShapes
            // can contribute walkable mesh faces (e.g. vehicle pads).
            for (const auto& name:staticGeometry) {
                const auto it=std::find_if(worldObjects.begin(),worldObjects.end(),[&](const World::WorldObject& object) {
                    return object.objectName==name;
                });
                if (it==worldObjects.end()||!it->shape||it->shape->isInterior) continue;
                const DTSShape& shape=*it->shape;
                const ShapeCoordinateFrame frame=shape.nativeDTS?ShapeCoordinateFrame::NativeDTS:
                    (shape.upConvert?ShapeCoordinateFrame::TorqueZUp:ShapeCoordinateFrame::RendererYUp);
                bool foundWalkSurface=false;
                std::vector<int32_t> meshIndices;
                if (!shape.details.empty()&&!shape.details[0].meshIndices.empty())
                    meshIndices=shape.details[0].meshIndices;
                else if (!shape.details.empty()&&shape.details[0].meshIndex>=0&&
                        shape.details[0].meshIndex<(int32_t)shape.meshes.size())
                    meshIndices.push_back(shape.details[0].meshIndex);
                else {
                    meshIndices.reserve(shape.meshes.size());
                    for (size_t i=0;i<shape.meshes.size();++i) meshIndices.push_back((int32_t)i);
                }
                for (int32_t meshIndex:meshIndices) {
                    if (meshIndex<0||meshIndex>=(int32_t)shape.meshes.size()) continue;
                    const auto& mesh=shape.meshes[(size_t)meshIndex];
                    for (size_t i=0;i+2<mesh.indices.size();i+=3) {
                        std::vector<Point3F> triangle;
                        triangle.reserve(3);
                        for (size_t j=0;j<3;++j) {
                            const uint32_t index=mesh.indices[i+j];
                            if (index>=mesh.vertices.size()) { triangle.clear(); break; }
                            Point3F point=mesh.vertices[index].pos;
                            if (mesh.nodeIndex>=0&&mesh.nodeIndex<(int32_t)shape.defaultTransforms.size())
                                point=shape.defaultTransforms[(size_t)mesh.nodeIndex].transform(point);
                            triangle.push_back(point);
                        }
                        if (triangle.size()==3) {
                            std::vector<Point3F> worldTriangle;
                            worldTriangle.reserve(3);
                            for (const Point3F& point:triangle)
                                worldTriangle.push_back(transformPoint(*it,point,frame));
                            addBlockingSurfaceWorld(worldTriangle);
                            if (coveredByWalkSurface(worldTriangle)) {
                                foundWalkSurface=true;
                                continue;
                            }
                            if (addSurface(*it,triangle,frame,{})) foundWalkSurface=true;
                        }
                    }
                }
                if (foundWalkSurface) staticGeometrySurfaces.insert(name);
            }
            addSurfaceEdges(walkSurfaces,blockingSurfaces);
            addPortalEdges(walkSurfaces);
        }
        if (hasInterior&&walkSurfaces.empty()) {
            if (auto* graph=EngineObjects::get<NavigationGraph>("NavGraph")) graph->invalidateGenerationOutput();
            Console::instance().printf(LogLevel::Error,"FloorPlan::generate: no walkable interior surfaces found");
            generated=false;
            return false;
        }
        const size_t floorNodeCount=nodes.size();
        for (const auto& name:staticCenters) {
            Point3F position{};
            if (positionOf(name,position)) addInventoryNode(position);
        }
        for (const auto& name:staticGeometry) {
            if (staticGeometrySurfaces.count(name)) continue;
            Point3F position{};
            if (positionOf(name,position)) addInventoryNode(position);
        }
        for (const auto& hint:hints) addInventoryNode(hint);
        // Join authored inventory/hint nodes to the nearest generated floor
        // node so the editor's special targets can be reached by paths.
        for (size_t node=floorNodeCount;node<nodes.size()&&floorNodeCount>0;++node) {
            int nearest=-1;
            float nearestDistance=std::numeric_limits<float>::max();
            for (size_t floor=0;floor<floorNodeCount;++floor) {
                const float dx=nodes[floor].pos.x-nodes[node].pos.x;
                const float dy=nodes[floor].pos.y-nodes[node].pos.y;
                const float dz=nodes[floor].pos.z-nodes[node].pos.z;
                const float distance=std::sqrt(dx*dx+dy*dy+dz*dz);
                if (distance<nearestDistance) nearestDistance=distance,nearest=(int)floor;
            }
            if (nearest<0||nearestDistance>50.0f) continue;
            addConnectorEdge(nearest,(int)node);
        }
        generated=!nodes.empty();
        if (!generated&&hasInterior) {
            if (auto* graph=EngineObjects::get<NavigationGraph>("NavGraph")) graph->invalidateGenerationOutput();
            return false;
        }
        return generated;
    }
};

} // namespace

// ---------------------------------------------------------------------------
// Console functions (graph.cc consoleInit): runtime queries, graph serialization,
// terrain inspection, roam-radius tables, offline generation, and diagnostics.

void registerNavGraphNatives(TorqueScript& ts) {
    EngineObjects::registerClass("NavigationGraph", [] {
        auto graph = std::make_shared<NavigationGraph>();
        graph->onAdd();
        return graph;
    });
    EngineObjects::registerClass("GroundPlan", [] { return std::make_shared<GroundPlanData>(); });
    EngineObjects::registerClass("FloorPlan", [] { return std::make_shared<FloorPlanData>(); });
    using Args = std::vector<VMValue>;
    auto graphOf = [](const Args& args) -> NavigationGraph* {
        return args.empty() ? nullptr : EngineObjects::get<NavigationGraph>(args[0].toString());
    };
    // Con::addCommand argument limits: argc counts the name (and the object
    // for methods), so argc = args.size() + 1 either way.
    auto argcOk = [](const Args& args, int minArgs, int maxArgs, const char* usage) {
        const int argc = (int)args.size() + 1;
        if (argc >= minArgs && argc <= maxArgs) return true;
        Console::instance().printf(LogLevel::Warn, "usage: %s", usage);
        return false;
    };
    auto vec3 = [](const std::string& text) {
        Point3F p{0, 0, 0};
        std::sscanf(text.c_str(), "%f %f %f", &p.x, &p.y, &p.z);
        return p;
    };
    auto format3 = [](const Point3F& p) {
        char buffer[100];
        std::snprintf(buffer, sizeof(buffer), "%f %f %f", p.x, p.y, p.z);
        return std::string(buffer);
    };
    static const char bogusLocation[] = "0 0 500";

    ts.registerNative("NavigationGraph::randNode", [graphOf, argcOk, vec3](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 6, "navGraph.randNode(pt, rad, indoor, outdoor);")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (!graph) return VMValue(-1);
        const int argc = (int)args.size() + 1;
        if (argc >= 4) {
            const Point3F pt = vec3(args[1].toString());
            const float radius = (float)dAtoi(args[2].toString());
            const bool inside = argc > 4 ? dAtob(args[3].toString()) : false;
            const bool outside = argc > 5 ? dAtob(args[4].toString()) : false;
            return VMValue(graph->randNode(pt, radius, inside, outside));
        }
        conPrint("Given a point, radius, and flags for indoor or outdoor");
        conPrint("inclusion, randNode returns a node index (-1 if not found).");
        conPrint("Note use navGraph.nodeLoc() to get location from index");
        return VMValue(-1);
    });

    ts.registerNative("NavigationGraph::nodeLoc", [graphOf, argcOk, format3](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 3, "navGraph.nodeLoc(nodeIndex);")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (graph && args.size() == 2) {
            const int32_t index = dAtoi(args[1].toString());
            if (const Point3F* pt = graph->getSpawnLoc(index)) return VMValue(format3(*pt));
            Console::instance().printf(LogLevel::Info, "Invalid index (%d) passed to nodeLoc()", index);
        } else {
            conPrint("Gets the location of the specified node or spawn index");
        }
        return VMValue(bogusLocation);
    });

    ts.registerNative("NavigationGraph::randNodeLoc", [graphOf, argcOk, format3](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 3, "navGraph.randNodeLoc(nodeIndex);")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (graph && args.size() == 2) {
            const int32_t index = dAtoi(args[1].toString());
            if (const Point3F* pt = graph->getRandSpawnLoc(index)) {
                Point3F point = *pt;
                NavigationGraph::adjustSpawnLoc(point);
                return VMValue(format3(point));
            }
            Console::instance().printf(LogLevel::Info, "Invalid index (%d) passed to %s()", index, "randNodeLoc");
        } else {
            conPrint("Finds a random location within the space of the given node");
        }
        return VMValue(bogusLocation);
    });

    ts.registerNative("NavigationGraph::numNodes", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.numNodes();")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        return VMValue(graph ? graph->numNodes() : 0);
    });

    ts.registerNative("NavigationGraph::numSpawns", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.numSpawns()")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        return VMValue(graph ? graph->numSpawns() : 0);
    });

    ts.registerNative("NavigationGraph::getSpawn", [graphOf, argcOk, format3](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 3, "navGraph.getSpawn(which)")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (graph && args.size() == 2) {
            const int32_t which = dAtoi(args[1].toString());
            if (which >= 0 && which < graph->numSpawns()) {
                Point3F point = graph->getSpawn(which);
                NavigationGraph::adjustSpawnLoc(point);
                return VMValue(format3(point));
            }
            Console::instance().printf(LogLevel::Info, "Spawn index %d out of range!", which);
        }
        return VMValue("");
    });

    ts.registerNative("NavigationGraph::spawnInfo", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.spawnInfo();")) return VMValue("");
        if (NavigationGraph* graph = graphOf(args)) graph->printSpawnInfo();
        return VMValue("");
    });

    ts.registerNative("NavigationGraph::loadGraph", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.loadGraph();")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        return VMValue(graph && graph->loadGraph() ? 1 : 0);
    });
    ts.registerNative("NavigationGraph::setGround", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 3, 3, "navGraph.setGround(GroundPlan);")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        GroundPlanData* plan = args.size() > 1 ? EngineObjects::get<GroundPlanData>(args[1].toString()) : nullptr;
        return VMValue(graph && plan && graph->setGroundData(plan->terrain) ? 1 : 0);
    });
    ts.registerNative("NavigationGraph::findBridges", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.findBridges();")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (!graph) return VMValue(0);
        if (graph->findBridges()) return VMValue(1);
        if (!graph->numIslands()) conPrint("Error: islands haven't been marked in graph");
        return VMValue(0);
    });
    ts.registerNative("GroundPlan::inspect", [argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 4, 4, "gp.inspect(min, max);") || args.size() < 3) return VMValue(0);
        GroundPlanData* plan = EngineObjects::get<GroundPlanData>(args[0].toString());
        Point2I minimum{},extent{};
        if (!plan || std::sscanf(args[1].toString().c_str(), "%d %d", &minimum.x, &minimum.y) != 2 ||
            std::sscanf(args[2].toString().c_str(), "%d %d", &extent.x, &extent.y) != 2) return VMValue(0);
        const int64_t width=extent.x,height=extent.y;
        if (width<=0||height<=0||width>INT32_MAX||height>INT32_MAX) return VMValue(0);
        extent={ (int32_t)width, (int32_t)height };
        if (!plan->inspect(minimum, extent)) return VMValue(0);
        NavigationGraph* graph = EngineObjects::get<NavigationGraph>("NavGraph");
        return VMValue(graph && graph->setGroundData(plan->terrain) ? 1 : 0);
    });
    ts.registerNative("FloorPlan::addStaticCenter", [](const Args& args) -> VMValue {
        if (args.size()<2) return VMValue(0);
        if (auto* plan=EngineObjects::get<FloorPlanData>(args[0].toString())) {
            plan->addStaticCenter(args[1].toString());
            return VMValue(1);
        }
        return VMValue(0);
    });
    ts.registerNative("FloorPlan::addStaticGeom", [](const Args& args) -> VMValue {
        if (args.size()<2) return VMValue(0);
        if (auto* plan=EngineObjects::get<FloorPlanData>(args[0].toString())) {
            plan->addStaticGeom(args[1].toString());
            return VMValue(1);
        }
        return VMValue(0);
    });
    ts.registerNative("FloorPlan::addHintPoint", [](const Args& args) -> VMValue {
        if (args.size()<2) return VMValue(0);
        if (auto* plan=EngineObjects::get<FloorPlanData>(args[0].toString())) {
            Point3F point{};
            const std::string text=args[1].toString();
            if (std::sscanf(text.c_str(),"%f %f %f",&point.x,&point.y,&point.z)!=3) return VMValue(0);
            plan->addHint(point);
            return VMValue(1);
        }
        return VMValue(0);
    });
    ts.registerNative("FloorPlan::generate", [](const Args& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* plan=EngineObjects::get<FloorPlanData>(args[0].toString());
        return VMValue(plan&&plan->generate()?1:0);
    });
    ts.registerNative("FloorPlan::upload", [](const Args& args) -> VMValue {
        if (args.empty()) return VMValue(0);
        auto* plan=EngineObjects::get<FloorPlanData>(args[0].toString());
        auto* graph=EngineObjects::get<NavigationGraph>("NavGraph");
        if (!plan||!graph||!plan->generated) return VMValue(0);
        graph->setAlgorithmic(plan->edges,plan->nodes);
        graph->appendNodeVolumes(plan->volumes);
        graph->setChuteHints(plan->chutes);
        Console::instance().printf(LogLevel::Debug,"FloorPlan upload: graph metadata now %zu nodes %zu edges",
            plan->nodes.size(),plan->edges.size());
        return VMValue(1);
    });

    ts.registerNative("NavigationGraph::saveGraph", [&ts, graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.saveGraph();")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (!graph) return VMValue(0);
        if (graph->runtimeGraphFiltered() && graph->bridgeListMatchesRuntimeGraph()) {
            Console::instance().printf(LogLevel::Error,
                "NavigationGraph::saveGraph: cannot save bridge indices from a focused debug graph");
            return VMValue(0);
        }
        if (!graph->generationReady()) {
            Console::instance().printf(LogLevel::Error, "NavigationGraph::saveGraph: generation was incomplete");
            return VMValue(0);
        }
        const std::string mission = ts.getGlobal("$CurrentMission").toString();
        if (mission.empty()) return VMValue(0);
        const std::string fileName = "terrains/" + mission + (graph->isSpawnGraph() ? ".spn" : ".nav");
        std::filesystem::path path(fileName);
        const std::string outputDir = Console::instance().getStringVariable("outputDir", "");
        const std::string modPath = Console::instance().getStringVariable("modPath", "base");
        if (!outputDir.empty()) path = std::filesystem::path(outputDir) / modPath / path;
        std::error_code ec;
        if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
        std::vector<uint8_t> bytes;
        if (!graph->serializeGraph(bytes, graph->isSpawnGraph())) return VMValue(0);
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (!file || (!bytes.empty() && !file.write((const char*)bytes.data(), (std::streamsize)bytes.size())))
            return VMValue(0);
        ts.callObjectMethod(args[0].toString(), "navBuildComplete", {});
        return VMValue(1);
    });

    ts.registerNative("NavigationGraph::makeGraph", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.makeGraph();")) return VMValue("");
        if (NavigationGraph* graph = graphOf(args)) graph->makeGraph();
        return VMValue(1);
    });
    ts.registerNative("NavigationGraph::assemble", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.assemble();")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (graph) graph->assemble();
        return VMValue(0);
    });
    ts.registerNative("NavigationGraph::cullIslands", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.cullIslands();")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (!graph) return VMValue(0);
        graph->cullIslands();
        return VMValue(1);
    });
    ts.registerNative("NavigationGraph::makeTables", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.makeTables();")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        return VMValue(graph && graph->makeTables() ? 1 : 0);
    });
    ts.registerNative("NavigationGraph::prepLOS", [graphOf, argcOk, vec3](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 3, "navGraph.prepLOS([viewLoc]);")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        const Point3F view = args.size() > 1 ? vec3(args[1].toString()) : Point3F{0,0,100};
        return VMValue(graph && graph->prepLOSTableWork(view) ? 1 : 0);
    });
    ts.registerNative("NavigationGraph::makeLOS", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.makeLOS();")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        return VMValue(graph && graph->makeLOSTableEntries() ? 1 : 0);
    });

    // Installs the bridge edges onto a made graph.
    ts.registerNative("NavigationGraph::pushBridges", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.pushBridges();")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (!graph) return VMValue(0);
        if (const int32_t islandsBefore = graph->numIslands()) {
            if (const char* errorText = graph->pushBridges()) {
                conPrint(errorText);
            } else {
                if (const int32_t islandsBridged = islandsBefore - graph->numIslands())
                    Console::instance().printf(LogLevel::Info, "%d islands have been bridged", islandsBridged);
                return VMValue(1);
            }
        } else {
            conPrint("Graph hasn't been made");
        }
        return VMValue(0);
    });

    ts.registerNative("NavigationGraph::setGenMode", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 3, "navGraph.setGenMode(nav|spawn);")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (graph && args.size() == 2)
            graph->setGenMode(!strcasecmp(args[1].toString().c_str(), "spawn"));
        else
            conPrint("Set graph generation mode to Nav (default) or Spawn");
        return VMValue(1);
    });

    ts.registerNative("NavigationGraph::info", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 7, "navGraph.info([loc], [rad]);")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (!graph) return VMValue(0);
        const int32_t bridges = graph->numBridges();
        const int32_t edges = NavigationGraph::sTotalEdgeCount;
        const int32_t totalNodes = graph->numNodes();
        auto& con = Console::instance();
        con.printf(LogLevel::Info, "Graph Stats: %d nodes (%d outdoor)", totalNodes, graph->numOutdoor());
        con.printf(LogLevel::Info, "--> %d islands", graph->numIslands());
        con.printf(LogLevel::Info, "--> %d bridges", bridges);
        con.printf(LogLevel::Info, "--> %d edges", edges);
        con.printf(LogLevel::Info, "Graph load memory used:  %d", (int)NavigationGraph::sLoadMemUsed);
        con.printf(LogLevel::Info, "Edge alloc = (%d + %d + 2 x %d) x %d == %d", bridges, edges, totalNodes,
                   (int)sizeof(GraphEdge), (bridges + edges + 2 * totalNodes) * (int)sizeof(GraphEdge));
        con.printf(LogLevel::Info, "NavGraph structure = %d bytes", (int)sizeof(NavigationGraph));
        if (args.size() > 1) {
            const std::string text = args[1].toString();
            Point3F location{};
            if (std::sscanf(text.c_str(), "%f %f %f", &location.x, &location.y, &location.z) != 3) {
                conPrint("navGraph.info location must be three coordinates");
                return VMValue(0);
            }
            constexpr float DefaultMinRadius = 50.0f;
            constexpr float DefaultMaxRadius = 1'000'000'000.0f;
            constexpr int32_t DefaultLOS = LOSTable::FullLOS;
            const float minRadius = args.size() > 2 ? args[2].toFloat() : DefaultMinRadius;
            const float maxRadius = args.size() > 3 ? args[3].toFloat() : DefaultMaxRadius;
            const int32_t losCode = args.size() > 4 ? args[4].toInt() : DefaultLOS;
            GraphNode* source = graph->closestNode(location);
            if (!source) {
                conPrint("Couldn't find a closest node to this location");
                return VMValue(1);
            }
            const LOSTable* los = graph->getLOSXref();
            if (!los) {
                conPrint("NavigationGraph::info needs a valid LOS table");
                return VMValue(1);
            }
            for (int32_t i = 0; i < graph->numNodesAll(); ++i) {
                GraphNode* node = graph->lookupNode(i);
                if (!node) continue;
                const Point3F& point = node->location();
                const Point3F delta{point.x - location.x, point.y - location.y, point.z - location.z};
                const float distance = std::sqrt(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
                const bool inRange = distance >= minRadius && distance < maxRadius;
                const bool matchesLOS = node != source && inRange &&
                    los->value(source->getIndex(), node->getIndex()) == (uint32_t)losCode;
                if (matchesLOS) node->set(GraphNode::Render0);
                else node->clear(GraphNode::Render0);
            }
            conPrint(source->indoor() ? "Found indoor node" : "Found outdoor node");
        }
        return VMValue(1);
    });

    ts.registerNative("NavigationGraph::genDebug", [graphOf, argcOk, vec3](const Args& args) -> VMValue {
        if (!argcOk(args,2,8,"navGraph.genDebug([location [, radius]]);") ) return VMValue(0);
        if (args.size() < 2) {
            setNavigationGraphDebugFilter({});
            conPrint("This function is for testing graph generation by focusing on a smaller area.");
            conPrint("Pass a location and optional radius to set the magnification sphere.");
            return VMValue(0);
        }
        NavigationGraphDebugFilter filter;
        filter.active = true;
        filter.center = vec3(args[1].toString());
        filter.radius = args.size() > 2 ? args[2].toFloat() : 40.0f;
        if (!(filter.radius > 0.0f)) filter.radius = 0.0f;
        filter.haveEndpointFocus = args.size() > 4;
        if (filter.haveEndpointFocus) {
            filter.endpointA = vec3(args[3].toString());
            filter.endpointB = vec3(args[4].toString());
        }
        if (args.size() > 5) filter.endpointXY = args[5].toFloat();
        if (args.size() > 6) filter.endpointZ = args[6].toFloat();
        setNavigationGraphDebugFilter(filter);
        return VMValue(1);
    });

    ts.registerNative("NavigationGraph::check", [graphOf, argcOk, vec3](const Args& args) -> VMValue {
        if (!argcOk(args, 3, 3, "navGraph.check(loc);")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (!graph) return VMValue(0);
        const Point3F center = vec3(args[1].toString());
        float containment = 0.0f;
        GraphNode* best = graph->closestNode(center, &containment);
        if (!best) {
            conPrint("Nothing found");
            return VMValue(1);
        }
        const Point3F point = best->location();
        const NodeProximity proximity = best->containment(center);
        auto& console = Console::instance();
        console.printf(LogLevel::Info, "********** Containment = %f **********", containment);
        console.printf(LogLevel::Info, "Supplied loc = (%f, %f, %f)", center.x, center.y, center.z);
        console.printf(LogLevel::Info, "Node location = (%f, %f, %f)", point.x, point.y, point.z);
        console.printf(LogLevel::Info, "Prox = (%f, %f, %f)", proximity.mLateral,
                       proximity.mHeight, proximity.mAboveC);
        return VMValue(1);
    });

    ts.registerNative("NavigationGraph::getLOSPoint", [argcOk, vec3](const Args& args) -> VMValue {
        if (!argcOk(args, 4, 5, "navGraph.getLOSPoint(from, to [,N]);")) return VMValue("");
        const Point3F from = vec3(args[1].toString());
        const Point3F to = vec3(args[2].toString());
        const int iterations = args.size() > 3 ? dAtoi(args[3].toString()) : 1;
        Nav::RayHit hit;
        for (int i = 0; i < iterations; ++i) {
            if (Nav::castRay({from.x, from.y, from.z}, {to.x, to.y, to.z}, UINT32_MAX, hit) &&
                i + 1 == iterations) {
                Console::instance().printf(LogLevel::Info, "Found solution = (%f, %f, %f)",
                                           hit.point.x, hit.point.y, hit.point.z);
            }
        }
        return VMValue("");
    });

    ts.registerNative("NavigationGraph::dumpInfo2File", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "navGraph.dumpInfo2File();")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        if (!graph) return VMValue(0);
        std::filesystem::path path("NavMetrics.log");
        const std::string outputDir = Console::instance().getStringVariable("outputDir", "");
        const std::string modPath = Console::instance().getStringVariable("modPath", "base");
        if (!outputDir.empty()) path = std::filesystem::path(outputDir) / modPath / path;
        std::error_code ec;
        if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
        std::ofstream file(path, std::ios::app);
        if (!file) return VMValue(0);
        file << "\r\n\r\n---------------------------\r\n"
             << "Graph Stats: " << graph->numNodes() << " nodes (" << graph->numOutdoor() << " outdoor)\r\n"
             << "--> " << graph->numBridges() << " bridges\r\n"
             << "--> " << NavigationGraph::sTotalEdgeCount << " edges\r\n"
             << "Graph load memory used: " << NavigationGraph::sLoadMemUsed << "\r\n";
        return VMValue("");
    });
    ts.registerNative("NavigationGraph::timeTest", [graphOf, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 4, "navGraph.timeTest(iterations[, doAStar]);")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        const int iterations = args.size() > 1 ? dAtoi(args[1].toString()) : 0;
        if (!graph || iterations <= 0 || graph->numNodes() < 2) return VMValue(0);
        const bool useAStar = args.size() > 2 && dAtob(args[2].toString());
        GraphSearch* search = graph->getMainSearcher();
        if (!search) return VMValue(0);
        search->setAStar(useAStar);
        const double started = Timer::now();
        int64_t totalExtracted = 0;
        int completed = 0;
        for (int i = 0; i < iterations; ++i) {
            GraphNode* source = nullptr;
            GraphNode* target = nullptr;
            for (int attempt = 0; attempt < 16 && !target; ++attempt) {
                source = graph->lookupNode(Nav::gRandGen().randI(0, graph->numNodes() - 1));
                GraphNode* candidate = graph->lookupNode(Nav::gRandGen().randI(0, graph->numNodes() - 1));
                if (source && candidate && source->island() == candidate->island() && source != candidate)
                    target = candidate;
            }
            if (!source || !target) continue;
            const int extracted = search->performSearch(source, target);
            if (extracted >= 0) totalExtracted += extracted, ++completed;
        }
        const float average = completed ? (float)totalExtracted / (float)completed : 0.0f;
        const double elapsedMS = (Timer::now() - started) * 1000.0;
        Console::instance().printf(LogLevel::Info, "Average number of Q extractions in search = %f", (double)average);
        Console::instance().printf(LogLevel::Info, "Elapsed time = %f seconds", elapsedMS * 0.001);
        return VMValue(completed > 0 ? 1 : 0);
    });

    // The retail graph stores a texture handle for every preload request, in
    // addition to making the texture available to the renderer.
    ts.registerNative("NavigationGraph::preload", [argcOk, graphOf](const Args& args) -> VMValue {
        if (!argcOk(args, 4, 4, "navGraph.preload(name,clamp);")) return VMValue("");
        NavigationGraph* graph = graphOf(args);
        const std::string name = args[1].toString();
        Texture* texture = nullptr;
        if (!name.empty() && Engine::instance().hasRenderer() && Engine::instance().renderer().isInitialized()) {
            const std::string path = "textures/" + name;
            texture = Engine::instance().renderer().loadTexture(path.c_str(), dAtob(args[2].toString()));
        }
        if (graph) graph->retainPreloadedTexture(texture);
        return VMValue(1);
    });

    // Script registers the (static) turret threats with this.
    ts.registerNative("NavigationGraph::installThreat", [argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 5, "navGraph.installThreat(id, team [,R]);")) return VMValue("");
        const int argc = (int)args.size() + 1;
        // fetchThreatInfo
        if (NavigationGraph::gotOneWeCanUse() && argc >= 4) {
            if (ShapeBase* threat = EngineObjects::get<ShapeBase>(args[1].toString())) {
                const int32_t team = dAtoi(args[2].toString());
                const float rad = argc > 4 ? dAtof(args[3].toString()) : 50.0f;
                return VMValue(gNavGraph->installThreat(threat->handle(), team, rad) ? 1 : 0);
            }
        }
        conPrint("installThreat(): register permanent (static object) threat on the graph");
        return VMValue(0);
    });

    ts.registerNative("NavDetectForceFields", [argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 1, 1, "NavDetectForceFields();")) return VMValue("");
        if (NavigationGraph::gotOneWeCanUse()) gNavGraph->detectForceFields();
        return VMValue(0);
    });

    ts.registerNative("ProfilePatch1", [&ts, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 20, "ProfilePatch1(func, args...);")) return VMValue("");
        return gTrackProfPatch1.patch(ts, args, "patch1");
    });
    ts.registerNative("ProfilePatch2", [&ts, argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 20, "ProfilePatch2(func, args...);")) return VMValue("");
        return gTrackProfPatch2.patch(ts, args, "patch2");
    });

    ts.registerNative("WhereToLook", [argcOk, vec3](const Args& args) -> VMValue {
        if (!argcOk(args, 2, 2, "WhereToLook(playerLoc);")) return VMValue("");
        const Point3F point = vec3(args[0].toString());
        // We get a Z rotation back; the string is for setTransform().
        const float angle = -NavigationGraph::whereToLook(point);
        char buffer[120];
        std::snprintf(buffer, sizeof(buffer), "%f %f %f 0 0 1 %f", point.x, point.y, point.z, angle);
        return VMValue(buffer);
    });

    ts.registerNative("navGraphExists", [argcOk](const Args& args) -> VMValue {
        if (!argcOk(args, 1, 1, "navGraphExists();")) return VMValue("");
        return VMValue(NavigationGraph::gotOneWeCanUse() || NavigationGraph::hasSpawnLocs() ? 1 : 0);
    });
}
