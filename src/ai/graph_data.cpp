// ai/graphData.cc (the run-time reads and queries) and the run-time parts of
// ai/graphVolume.cc.
#include "ai/graph_data.h"
#include "core/console.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <utility>

using namespace NavMath;

NavGraphGlobals gNavGlobs;

//    4  6  7        How the numbers 0 to 7 translate into
//    2  N  5        the eight surrounding grid locations.
//    0  1  3
const Point2I TerrainGraphInfo::gridOffs[8] = {
    {-1, -1},
    {0, -1}, {-1, 0},
    {1, -1}, {-1, 1},
    {1, 0}, {0, 1},
    {1, 1}};

//-------------------------------------------------------------------------------------

bool GraphEdgeInfo::read(GraphStream& s) {
    for (int i = 0; i < 2; i++) {
        uint32_t mask;
        if (!s.read(&mask)) return false;
        to[i].flags = mask;
        if (!(s.read(&to[i].res) && s.read(&to[i].dest))) return false;
    }
    return s.read(&segPoints[0]) && s.read(&segPoints[1]) && s.read(&segNormal);
}

bool GraphEdgeInfo::write(GraphWriter& s) const {
    for (const auto& way : to)
        if (!s.write((uint32_t)way.flags) || !s.write(way.res) || !s.write(way.dest)) return false;
    return s.write(segPoints[0]) && s.write(segPoints[1]) && s.write(segNormal);
}

bool IndoorNodeInfo::read(GraphStream& s) {
    uint32_t mask;
    if (!s.read(&mask)) return false;
    flags = mask;
    return s.read(&unused) && s.read(&antecedent) && s.read(&pos);
}

bool IndoorNodeInfo::write(GraphWriter& s) const {
    return s.write((uint32_t)flags) && s.write(unused) && s.write(antecedent) && s.write(pos);
}

bool OutdoorNodeInfo::read(GraphStream& s) {
    return s.read(&level) && s.read(&flags) && s.read(&height) && s.read(&x) && s.read(&y);
}

bool OutdoorNodeInfo::write(GraphWriter& s) const {
    return s.write(level) && s.write(flags) && s.write(height) && s.write(x) && s.write(y);
}

//-------------------------------------------------------------------------------------

void SpawnLocations::reset() {
    clear();
    mSpheres.clear();
    mRes0 = 0;
}

bool SpawnLocations::read(GraphStream& s) {
    if (s.read(&mRes0))
        if (readVector2(s, *this)) return readVector1(s, mSpheres, 29);
    return false;
}

bool SpawnLocations::write(GraphWriter& s) const {
    if (!s.write(mRes0) || !writeVector2(s, static_cast<const std::vector<Point3F>&>(*this))) return false;
    return writeVector1(s, mSpheres, [](GraphWriter& stream, const Sphere& sphere) {
        return sphere.write(stream);
    });
}

bool SpawnLocations::Sphere::read(GraphStream& s) {
    return s.read(&mRes0) && s.read(&mSphere.center) && s.read(&mSphere.radius) && s.read(&mInside) &&
           s.read(&mCount) && s.read(&mOffset);
}

bool SpawnLocations::Sphere::write(GraphWriter& s) const {
    return s.write(mRes0) && s.write(mSphere) && s.write(mInside) && s.write(mCount) && s.write(mOffset);
}

// A random location from the pre-computed data: the closest sphere of the
// wanted kind.
int32_t SpawnLocations::getRandom(const SphereF& sphere, bool inside, uint32_t rnd) {
    const Sphere* closest = nullptr;
    float minDist = 1e22f, d;
    for (const Sphere& S : mSpheres)
        if (S.mInside == inside && S.mCount > 0)
            if ((d = lenSquared(S.mSphere.center - sphere.center)) < minDist) {
                closest = &S;
                minDist = d;
            }
    if (closest) {
        const uint32_t count = (uint32_t)closest->mCount;
        return closest->mOffset + (int32_t)((rnd & 0x7FFFFF) % count);
    }
    return -1;
}

void SpawnLocations::printInfo() const {
    Console::instance().printf(LogLevel::Info, "--- %d Spheres were generated", (int)mSpheres.size());
    for (size_t i = 0; i < mSpheres.size(); i++) {
        const Sphere& S = mSpheres[i];
        const Point3F& P = S.mSphere.center;
        Console::instance().printf(LogLevel::Info, "%d : %s at center (%f, %f, %f) - generated %d", (int)i + 1,
                                   S.mInside ? "Inside" : "Outside", P.x, P.y, P.z, S.mCount);
    }
}

//-------------------------------------------------------------------------------------

bool GraphBridgeData::read(GraphStream& s) {
    return s.read(&nodes[0]) && s.read(&nodes[1]) && s.read(&jetClear) && s.read(&howTo);
}

bool GraphBridgeData::write(GraphWriter& s) const {
    return s.write(nodes[0]) && s.write(nodes[1]) && s.write(jetClear) && s.write(howTo);
}

bool BridgeDataList::read(GraphStream& s) {
    if (readVector1(s, *this, 6)) {
        rebuildCounts();
        return true;
    }
    return false;
}

void BridgeDataList::rebuildCounts() {
    mSaveTotal = (int32_t)size();
    mReplaced[0] = mReplaced[1] = 0;
    for (const GraphBridgeData& bridge : *this)
        if (bridge.isReplacement()) mReplaced[bridge.isUnreachable() ? 1 : 0]++;
}

bool BridgeDataList::write(GraphWriter& s) const {
    return writeVector1(s, static_cast<const std::vector<GraphBridgeData>&>(*this),
                        [](GraphWriter& stream, const GraphBridgeData& bridge) { return bridge.write(stream); });
}

//-------------------------------------------------------------------------------------
// Volumes

bool GraphVolumeList::read(GraphStream& s) { return readVector1(s, *this, 8) && readVector2(s, mPlanes); }

bool GraphVolumeList::write(GraphWriter& s) const {
    return writeVector1(s, static_cast<const std::vector<GraphVolInfo>&>(*this),
                        [](GraphWriter& stream, const GraphVolInfo& info) { return info.write(stream); }) &&
           writeVector2(s, mPlanes);
}

bool GraphVolumeList::closestPoint(int32_t ind, const Point3F& point, Point3F& soln) const {
    std::vector<Point3F> corners;
    bool foundIt = false;
    const PlaneF floor = floorPlane(ind);
    if (intersectWalls(ind, floor, corners)) {
        const size_t numCorners = corners.size();
        float minDist = 1e13f;
        corners.push_back(corners[0]);
        for (size_t i = 0; i < numCorners; i++) {
            LineSegment segment(corners[i], corners[i + 1]);
            const float D = segment.distance(point);
            if (D < minDist) {
                foundIt = true;
                minDist = D;
                soln = segment.solution();
                soln.z = point.z;
            }
        }
    }
    return foundIt;
}

bool GraphVolumeList::intersectWalls(int32_t i, const PlaneF& with, std::vector<Point3F>& list) const {
    bool noneWereParallel = true;
    const PlaneF* planes = planeArray(i);
    const int32_t N = planeCount(i) - 2;
    for (int32_t w = 0; w < N; w++) {
        Point3F point;
        if (intersectPlanes(with, planes[w], planes[(w + 1) % N], &point))
            list.push_back(point);
        else
            // Parallel planes occasionally happen; the corners only feed
            // bounding boxes, so continue but return false.
            noneWereParallel = false;
    }
    return noneWereParallel;
}

int32_t GraphVolumeList::getCorners(int32_t ind, std::vector<Point3F>& points, bool justFloor) const {
    points.clear();
    intersectWalls(ind, floorPlane(ind), points);
    if (!justFloor) intersectWalls(ind, abovePlane(ind), points);
    return (int32_t)points.size();
}

void GraphVolumeList::addVolume(Point3F pos,float boxWidth,float boxHeight) {
    GraphVolInfo volume;
    volume.mPlaneCount=6;
    volume.mPlaneIndex=(int32_t)mPlanes.size();
    const Point3F normals[4]={{-1,0,0},{0,1,0},{1,0,0},{0,-1,0}};
    for (const Point3F& normal:normals) {
        const Point3F point{pos.x+normal.x*boxWidth,pos.y+normal.y*boxWidth,pos.z};
        mPlanes.push_back({normal.x,normal.y,normal.z,
                           -(normal.x*point.x+normal.y*point.y+normal.z*point.z)});
    }
    mPlanes.push_back({0,0,-1,pos.z});
    pos.z+=boxHeight;
    mPlanes.push_back({0,0,1,-pos.z});
    push_back(volume);
}

// Minimum over the walls of the maximum distance of the floor corners in
// from that wall.
float GraphVolumeList::getMinExt(int32_t ind, std::vector<Point3F>& ptBuffer) const {
    ptBuffer.clear();
    if (intersectWalls(ind, floorPlane(ind), ptBuffer)) {
        const PlaneF* planes = planeArray(ind);
        const int32_t N = planeCount(ind) - 2;
        float minD = 1e9f;
        for (int32_t w = 0; w < N; w++) {
            float maxD = -10, d;
            for (const Point3F& p : ptBuffer)
                if ((d = -distToPlane(planes[w], p)) > maxD) maxD = d;
            if (maxD < minD) minD = maxD;
        }
        return minD;
    }
    return 0.5f;
}

//-------------------------------------------------------------------------------------
// LOS Hash Table

uint32_t LOSHashTable::value(int32_t i1, int32_t i2) const {
    if (i1 == i2) return FullLOS;
    uint16_t from, to, seg;
    if (i1 < i2) {       // Lookup goes UP
        from = (uint16_t)i1;
        seg = (uint16_t)((to = (uint16_t)i2) >> SegShift);
    } else {
        from = (uint16_t)i2;
        seg = (uint16_t)((to = (uint16_t)i1) >> SegShift);
    }
    Key key;
    key.mNode = from;
    key.mSeg = seg;
    const uint32_t hash = calcHash(key);
    // The bucket "walk" (the U16 table math as the engine does it).
    if (int32_t bucketSize = int32_t(mTable[hash + 1]) - int32_t(mTable[hash])) {
        const Segment* s = &mSegments[mTable[hash]];
        while (--bucketSize >= 0) {
            if (s->mKey.compare() == key.compare()) return s->value(to & SegMask);
            s++;
        }
    }
    return Hidden;
}

uint32_t LOSHashTable::calcHash(Key key) const {
    const uint32_t n = key.mNode;
    const uint32_t s = key.mSeg;
    // (n << 8 + (s & 7)) as the engine parses it: a shift by 8 + (s & 7).
    const uint32_t val = (n << (8 + (s & 7))) ^ (n + (n >> 1)) ^ ((s << 2) | (s & 1));
    return val % mTabSz;
}

// A size relatively prime to the first few primes.
uint32_t LOSHashTable::calcTabSize() {
    static const uint32_t primes[12] = {2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37};
    for (uint32_t nSegs = (uint32_t)mSegments.size();; nSegs++) {
        bool done = true;
        for (uint32_t p : primes)
            if (!(nSegs % p)) done = false;
        if (done) {
            mTabSz = nSegs;
            break;
        }
    }
    return mTabSz;
}

void LOSHashTable::sortByHashVal() {
    if (mSegments.size() < 2) return;
    static thread_local const LOSHashTable* table = nullptr;
    table = this;
    std::qsort(mSegments.data(), mSegments.size(), sizeof(Segment), [](const void* left, const void* right) {
        const auto& a = *static_cast<const Segment*>(left);
        const auto& b = *static_cast<const Segment*>(right);
        const uint32_t hashA = table->calcHash(a.mKey), hashB = table->calcHash(b.mKey);
        return hashA < hashB ? -1 : (hashA > hashB ? 1 : 0);
    });
    table = nullptr;
}

// Given the segments sorted by hash value, make mTable (bucket starts).
uint32_t LOSHashTable::makeTheTable() {
    if (mSegments.empty()) {
        mTabSz = 1;
        mTable.assign(2, 0);
        return (uint32_t)(mTable.size() * sizeof(IndexType));
    }
    uint32_t deepest = 0, depth;
    // Flag as uninitialized; the extra entry is for the bucket size math.
    mTable.assign(mTabSz + 1, IndexType(-1));
    for (uint32_t seg = 0; seg < mSegments.size(); seg++) {
        const uint32_t hash = calcHash(mSegments[seg].mKey);
        if (mTable[hash] == IndexType(-1))
            mTable[hash] = (IndexType)seg;
        else if ((depth = seg - mTable[hash]) > deepest)
            deepest = depth;
    }
    // Fill in empty elements so the bucket size math works.
    IndexType fillValue = (IndexType)mSegments.size();
    uint32_t numFilled = 0;
    for (uint32_t H = mTabSz; H; H--) {
        if (mTable[H] == IndexType(-1)) {
            mTable[H] = fillValue;
        } else {
            fillValue = mTable[H];
            numFilled++;
        }
    }
    Console::instance().printf(LogLevel::Info, "Table size = %d,    Segments = %d,    Filled = %d,  Deepest = %d",
                               (int)mTabSz, (int)mSegments.size(), (int)numFilled, (int)deepest);
    return (mTabSz + 1) * (uint32_t)sizeof(IndexType);
}

bool LOSHashTable::Segment::read(GraphStream& s) {
    return s.read(&mKey.mNode) && s.read(&mKey.mSeg) && s.bytes(mLOS, SegAlloc);
}

void LOSHashTable::clear() {
    mNumNodes = 0;
    mTable.clear();
    mSegments.clear();
}

bool LOSHashTable::read(GraphStream& s) {
    if (s.read(&mNumNodes))
        if (readVector1(s, mSegments, 4 + SegAlloc))
            if (s.read(&mRes0) && s.read(&mRes1)) {
                // Sorted on load since the hash function was still being tweaked.
                calcTabSize();
                sortByHashVal();
                makeTheTable();
                return true;
            }
    return false;
}

bool LOSHashTable::write(GraphWriter& s) const {
    if (!s.write(mNumNodes) || mSegments.size() > (size_t)INT32_MAX) return false;
    const int32_t count = (int32_t)mSegments.size();
    if (!s.write(count)) return false;
    for (const Segment& segment : mSegments)
        if (!s.write(segment.mKey.mNode) || !s.write(segment.mKey.mSeg) ||
            !s.bytes(segment.mLOS, SegAlloc)) return false;
    return s.write(mRes0) && s.write(mRes1);
}

bool LOSHashTable::setEntries(uint32_t nodeCount,
                              const std::vector<std::tuple<uint16_t,uint16_t,uint8_t>>& entries) {
    if (nodeCount > UINT16_MAX) return false;
    std::map<uint32_t, Segment> segments;
    for (const auto& [fromValue, toValue, code] : entries) {
        if (fromValue >= toValue || toValue >= nodeCount || code > FullLOS) return false;
        if (code == Hidden) continue;
        const uint32_t bucketKey = uint32_t(fromValue) | (uint32_t(toValue >> SegShift) << 16);
        Segment& segment = segments[bucketKey];
        segment.mKey.mNode = fromValue;
        segment.mKey.mSeg = uint16_t(toValue >> SegShift);
        const uint32_t offset = toValue & SegMask;
        segment.mLOS[offset >> 2] = uint8_t((segment.mLOS[offset >> 2] & ~(3u << ((offset & 3u) << 1))) |
                                             (uint32_t(code) << ((offset & 3u) << 1)));
    }
    mNumNodes = nodeCount;
    mRes0 = mRes1 = 0;
    mSegments.clear();
    mSegments.reserve(segments.size());
    for (const auto& [key, segment] : segments) {
        (void)key;
        mSegments.push_back(segment);
    }
    calcTabSize();
    sortByHashVal();
    makeTheTable();
    return true;
}

//-------------------------------------------------------------------------------------
// Terrain graph info

bool TerrainGraphInfo::read(GraphStream& s) {
    int32_t version;
    haveGraph = false;
    if (!s.read(&version) || version != smVersion) return false;
    const bool ok = s.read(&nodeCount) && s.read(&originWorld) && s.read(&originGrid) &&
                    s.read(&gridDimensions) && s.read(&gridTopRight) && readVector2(s, navigableFlags) &&
                    readVector2(s, neighborFlags) && readVector2(s, shadowHeights) && readVector2(s, roamRadii) &&
                    readVector1(s, consolidated, 8);
    if (ok) doFinalDataSetup();
    return haveGraph = ok;
}

bool TerrainGraphInfo::write(GraphWriter& s) const {
    return s.write(smVersion) && s.write(nodeCount) && s.write(originWorld) && s.write(originGrid) &&
           s.write(gridDimensions) && s.write(gridTopRight) && writeVector2(s, navigableFlags) &&
           writeVector2(s, neighborFlags) && writeVector2(s, shadowHeights) && writeVector2(s, roamRadii) &&
           writeVector1(s, consolidated, [](GraphWriter& stream, const OutdoorNodeInfo& node) {
               return node.write(stream);
           });
}

void TerrainGraphInfo::computeRoamRadii() {
    const int32_t radius = std::min(std::max(gridDimensions.x, gridDimensions.y), 20);
    std::vector<std::pair<Point2I, float>> offsets;
    for (int32_t y = -radius; y <= radius; ++y)
        for (int32_t x = -radius; x <= radius; ++x) {
            const float distance = std::sqrt((float)(x * x + y * y));
            if (distance <= (float)radius + 0.00001f) offsets.push_back({{x, y}, distance});
        }
    std::stable_sort(offsets.begin(), offsets.end(), [](const auto& a, const auto& b) {
        return a.second < b.second;
    });

    roamRadii.assign((size_t)std::max(0, nodeCount), 0);
    for (int32_t node = 0; node < nodeCount; ++node) {
        if (obstructed(node)) continue;
        const Point2I base = indexToPos(node);
        const uint8_t type = squareType(node);
        float extraAvoid = 0.0f;
        size_t s = 0;
        for (; s < offsets.size(); ++s) {
            const int32_t index = posToIndex(base + offsets[s].first);
            if (index < 0 || index >= nodeCount || obstructed(index)) break;
            if (steep(index)) { extraAvoid = 0.5f; break; }
            if (squareType(index) != type) break;
        }
        float roamDistance = s == offsets.size()
            ? offsets.back().second : std::max(0.0f, offsets[s].second - 1.4f);
        roamDistance = std::max(0.0f, roamDistance - extraAvoid);
        roamRadii[(size_t)node] = (uint16_t)std::clamp(
            (int)(roamDistance * gNavGlobs.mSquareWidth * 32.0f), 0, (int)UINT16_MAX);
    }
}

// The index of the grid location if it's in our region, else -1 (no check
// for obstruction).
int32_t TerrainGraphInfo::posToIndex(Point2I p) const {
    int32_t idx = -1;
    if (haveGraph) {
        p -= originGrid;
        if (validArrayIndex(p.x, gridDimensions.x))
            if (validArrayIndex(p.y, gridDimensions.y)) idx = p.y * gridDimensions.x + p.x;
    }
    return idx;
}

// A straight mapping of the grid location to world space; returns whether
// it's a valid node.
bool TerrainGraphInfo::posToLoc(Point3F& loc, const Point2I& p) const {
    const int32_t index = posToIndex(p);
    const bool isValid = (index >= 0 && !obstructed(index));
    loc.x = float(p.x << gNavGlobs.mSquareShift);
    loc.y = float(p.y << gNavGlobs.mSquareShift);
    loc.z = 0.0f;
    loc += originWorld;
    return isValid;
}

// World coordinate to the graph grid index.
int32_t TerrainGraphInfo::locToIndex(Point3F loc) const {
    loc += gNavGlobs.mHalfSquare;
    loc -= originWorld;
    loc *= gNavGlobs.mInverseWidth;
    return posToIndex({(int32_t)std::floor(loc.x), (int32_t)std::floor(loc.y)});
}

Point3F* TerrainGraphInfo::indexToLoc(Point3F& loc, int32_t index) const {
    const Point2I pos = indexToPos(index);
    loc.x = float(pos.x << gNavGlobs.mSquareShift);
    loc.y = float(pos.y << gNavGlobs.mSquareShift);
    loc.z = 0.0f;
    loc += originWorld;
    return &loc;
}

bool TerrainGraphInfo::obstructed(const Point3F& loc) const {
    const int32_t index = locToIndex(loc);
    return (index < 0) || obstructed(index);
}

Point2I TerrainGraphInfo::indexToPos(int32_t index) const {
    return {originGrid.x + index % gridDimensions.x, originGrid.y + index / gridDimensions.x};
}

int32_t TerrainGraphInfo::locToIndexAndSphere(SphereF& sphereOut, const Point3F& loc) const {
    if (!roamRadii.empty()) {
        const int32_t idx = locToIndex(loc);
        if (validArrayIndex(idx, (int32_t)roamRadii.size()) && !obstructed(idx)) {
            indexToLoc(sphereOut.center, idx);
            sphereOut.radius = fixedToFloat(roamRadii[(size_t)idx]);
            if (sphereOut.isContained(loc)) return idx;
        }
    }
    return -1;
}

// Where to 'inbound' when out of bounds: a location on the graph border.
void TerrainGraphInfo::setSideSegs() {
    const Point2I corners[4] = {
        {originGrid.x + 0, originGrid.y + 0},
        {originGrid.x + gridDimensions.x - 1, originGrid.y + 0},
        {originGrid.x + gridDimensions.x - 1, originGrid.y + gridDimensions.y - 1},
        {originGrid.x + 0, originGrid.y + gridDimensions.y - 1}};
    bool Ok[4];
    int32_t numOk = 0;
    Point3F loc1, loc2;
    for (int32_t p1 = 0; p1 < 4; p1++) {
        const int32_t p2 = (p1 + 1) % 4;
        Ok[p1] = posToLoc(loc1, corners[p1]);
        Ok[p2] = posToLoc(loc2, corners[p2]);
        numOk += Ok[p1];
        boundarySegs[p1] = LineSegment(loc1, loc2);
    }
    if (numOk < 4) Console::instance().printf(LogLevel::Info, "Graph Warning!  Only %d corners of grid are navigable!", numOk);
}

void TerrainGraphInfo::doFinalDataSetup() {
    gridArea.point = originGrid;
    gridArea.extent = gridDimensions;
    // read() sets haveGraph only after this, so posToLoc finds no valid
    // corner here and the engine always reports "Only 0 corners".
    setSideSegs();
    // Offsets for finding neighboring squares when working with indices.
    for (int32_t dir = 0; dir < 8; dir++) {
        const Point2I off = gridOffs[dir];
        indOffs[dir] = off.y * gridDimensions.x + off.x;
    }
}

Point3F TerrainGraphInfo::whereToInbound(const Point3F& loc) {
    int32_t solution = -1;
    float bestDist = 1e9f;
    for (int32_t i = 0; i < 4; i++) {
        const float d = boundarySegs[i].distance(loc);
        if (d < bestDist) bestDist = d, solution = i;
    }
    return boundarySegs[solution].solution();
}

// Whether you can go straight across terrain between the points: the share
// of the way the roam spheres allow. `to` becomes where that stops.
float TerrainGraphInfo::checkOpenTerrain(const Point3F& from, Point3F& to) const {
    SphereF sphere;
    int32_t prevSphere = locToIndexAndSphere(sphere, from);
    if (prevSphere < 0) {
        to = from;
        return 0.0f;
    }
    LineStepper linearPath(from, to);
    while (true) {
        // Outbound intersection on the sphere (we tell linearPath when to step).
        const float dist = linearPath.getOutboundIntersection(sphere);
        if (dist > linearPath.remainingDist()) return 1.0f;
        // No intersection: only from rounding.
        if (dist < 0.0f) break;
        const int32_t nextSphere = locToIndexAndSphere(sphere, linearPath.advanceToSolution());
        if (nextSphere >= 0 && nextSphere != prevSphere)
            prevSphere = nextSphere;
        else
            break;
    }
    to = linearPath.getSolution();
    return linearPath.distSoFar() / linearPath.totalDist();
}
