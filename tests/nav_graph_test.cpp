// The run-time AI navigation graph on a shipped mission: BeggarsRun.nav
// loaded through the file system with its terrain, the node graph built,
// a Dijkstra / A* path found and checked for continuity, a NavigationPath
// driven to a path, and the console API. Skips when the Tribes 2 install is
// not present.
#include "ai/graph.h"
#include "core/console.h"
#include "core/engine.h"
#include "fs/file_system.h"
#include "fs/vl2_archive.h"
#include "script/script_engine.h"
#include "script/torquescript.h"
#include "sim/nav_graph.h"
#include "sim/force_field.h"
#include "sim/shape_base.h"
#include "sim/sim_state.h"
#include "sim/torque_math.h"
#include <algorithm>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstdlib>

using namespace NavMath;

int main() {
    LOSHashTable emptyLos;
    assert(emptyLos.setEntries(1, {}));
    assert(emptyLos.value(0, 0) == LOSTable::FullLOS);
    LOSHashTable los;
    assert(los.setEntries(3, {{0, 1, LOSTable::FullLOS}, {0, 2, LOSTable::MinorLOS}}));
    assert(los.value(0, 1) == LOSTable::FullLOS);
    assert(los.value(2, 0) == LOSTable::MinorLOS);
    assert(los.value(1, 2) == LOSTable::Hidden);

    const char* data = std::getenv("TORCH_TEST_DATA");
    const char* home = std::getenv("HOME");
    const auto dataRoot = data && *data ? std::filesystem::path(data)
        : home && *home ? std::filesystem::path(home) / ".torch" : std::filesystem::path{};
    const auto base = dataRoot / "base";
    if (dataRoot.empty() || !std::filesystem::is_directory(base)) {
        std::puts("nav_graph_test: set TORCH_TEST_DATA to an extracted Tribes 2 installation");
        return 77;
    }

    ScriptEngine engine;
    assert(engine.init());
    auto* fs = new FileSystem;
    assert(fs->init({base.string()}));
    // The stock install's base archives (terrains/*.nav, *.spn, *.ter).
    std::vector<std::string> archives;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(base, error))
        if (entry.path().extension() == ".vl2") archives.push_back(entry.path().string());
    std::sort(archives.begin(), archives.end());
    for (const auto& path : archives) {
        auto* vl2 = new Vl2Archive;
        if (vl2->open(path.c_str())) fs->addArchive(vl2);
        else delete vl2;
    }
    Engine::instance().filesys = fs;
    Engine::instance().scr = &engine;
    if (!fs->fileExists("terrains/BeggarsRun.nav") || !fs->fileExists("terrains/BeggarsRun.ter") ||
        !fs->fileExists("interiors/pbunk2.dif")) {
        std::puts("nav_graph_test: BeggarsRun or the stock interior fixture is missing");
        return 77;
    }
    {
        const auto retail=Nav::readFile("terrains/BeggarsRun.ter");
        TerrainBlock terrain;
        assert(terrain.load(retail.data(),retail.size(),false));
        assert(terrain.saveToFile("BeggarsRun-roundtrip.ter"));
        std::ifstream file("BeggarsRun-roundtrip.ter",std::ios::binary);
        const std::vector<uint8_t> output((std::istreambuf_iterator<char>(file)),{});
        assert(output==retail);
        file.close();
        std::filesystem::remove("BeggarsRun-roundtrip.ter");
        assert(!terrain.splatPixels0.empty());
        terrain.heights[0]+=0.25f;
        terrain.splatPixels0[0]=123;
        terrain.splatMap.loadRaw(terrain.splatPixels0.data(),terrain.size,terrain.size,4);
        assert(terrain.saveToFile("BeggarsRun-edited-roundtrip.ter"));
        std::ifstream editedFile("BeggarsRun-edited-roundtrip.ter",std::ios::binary);
        const std::vector<uint8_t> editedBytes((std::istreambuf_iterator<char>(editedFile)),{});
        TerrainBlock editedReload;
        assert(editedReload.load(editedBytes.data(),editedBytes.size(),false));
        assert(std::fabs(editedReload.heights[0]-terrain.heights[0])<1e-6f);
        assert(editedReload.splatPixels0[0]==123);
        editedFile.close();
        std::filesystem::remove("BeggarsRun-edited-roundtrip.ter");
    }
    // This stock interior contains collision-only null surfaces. Do not use
    // the first DIF returned by listFiles: archive enumeration order is not a
    // contract, and several DIFs have no collision-only surfaces.
    const std::string difPath="interiors/pbunk2.dif";
    std::vector<uint8_t> difBytes;
    assert(fs->readFile(difPath.c_str(),difBytes)&&!difBytes.empty());
    DTSShape loadedDIFShape;
    loadedDIFShape.name=difPath;
    loadedDIFShape.isInterior=true;
    assert(!Engine::instance().hasRenderer());
    assert(loadedDIFShape.load(difBytes.data(),difBytes.size()));
    assert(loadedDIFShape.loaded&&loadedDIFShape.isInterior&&!loadedDIFShape.interiorSurfaces.empty());
    assert(!loadedDIFShape.collisionVerts.empty()&&!loadedDIFShape.collisionIndices.empty());
    assert(std::any_of(loadedDIFShape.interiorSurfaces.begin(),loadedDIFShape.interiorSurfaces.end(),[](const auto& surface) {
        return surface.vertices.size()>=3;
    }));
    assert(std::any_of(loadedDIFShape.interiorSurfaces.begin(),loadedDIFShape.interiorSurfaces.end(),[](const auto& surface) {
        return surface.collisionOnly&&surface.vertices.size()>=3;
    }));
    TorqueScript* ts = engine.ts();
    ts->execute(
        "$CurrentMission = \"BeggarsRun\"; $CurrentMissionType = \"CTF\"; $HostGameBotCount = 1;"
        "new TerrainBlock(Terrain) { terrainFile = \"BeggarsRun.ter\"; squareSize = \"8\";"
        "  emptySquares = \"87960 88216 88472 107946 108202 108458\"; position = \"-1024 -1024 0\"; };"
        "new NavigationGraph(NavGraph) { conjoinAngleDev = \"45\"; };");

    assert(gNavGraph && NavigationGraph::gotOneWeCanUse());
    assert(!gNavGraph->isSpawnGraph() && gNavGraph->haveTerrain());
    assert(gNavGraph->possibleToJet({0,0,0},{45,0,0}));
    assert(gNavGraph->possibleToJet({0,0,0},{46,0,0}));
    assert(gNavGraph->possibleToJet({0,0,0},{35,0,35}));
    assert(!gNavGraph->possibleToJet({0,0,0},{60,0,0}));
    const int32_t outdoor = gNavGraph->numOutdoor(), indoor = gNavGraph->numIndoor();
    std::printf("BeggarsRun: %d outdoor + %d indoor nodes, %d edges, %d islands (largest %d), %d bridges, LOS %d\n",
                outdoor, indoor, NavigationGraph::sTotalEdgeCount, gNavGraph->numIslands(), gNavGraph->largestIsland(),
                gNavGraph->numBridges(), gNavGraph->validLOSXref());
    assert(outdoor > 0 && indoor > 0 && gNavGraph->numNodes() == outdoor + indoor);
    assert(NavigationGraph::sTotalEdgeCount > gNavGraph->numNodes());
    assert(gNavGraph->validLOSXref());
    assert(gNavGraph->numSpawns() > 0);   // the .spn loaded into the NAV graph
    // Two far-apart nodes of the largest island.
    GraphNode* from = nullptr;
    GraphNode* to = nullptr;
    float farthest = -1;
    for (int32_t i = 0; i < gNavGraph->numNodes(); i++) {
        GraphNode* n = gNavGraph->lookupNode(i);
        if (n->island() != gNavGraph->largestIsland()) continue;
        if (!from) from = n;
        const float d = len(n->location() - from->location());
        if (d > farthest) farthest = d, to = n;
    }
    assert(from && to && from != to);

    // Force-field edge occlusion is evaluated in object space, not against
    // the rotated field's enclosing world AABB.
    ts->execute("new ForceFieldBare(NavRotatedFieldProbe) { scale = \"10 2 2\"; };");
    ForceFieldBareObject* rotatedField = EngineObjects::get<ForceFieldBareObject>("NavRotatedFieldProbe");
    assert(rotatedField);
    float fieldOrigin[3] = {0,0,0};
    rotatedField->transform = TorqueMath::matrix(fieldOrigin, {0,0,1,0});
    NavigationGraph* previousGraph = gNavGraph;
    NavigationGraph forceFieldGraph;
    NodeInfoList forceFieldNodes(2);
    forceFieldNodes[0].pos = {6.5f,0,0};
    forceFieldNodes[1].pos = {6.5f,0,2};
    GraphEdgeInfo forceFieldEdge;
    forceFieldEdge.to[0].dest = 0;
    forceFieldEdge.to[1].dest = 1;
    forceFieldGraph.setAlgorithmic({forceFieldEdge},forceFieldNodes);
    gNavGraph = &forceFieldGraph;
    assert(forceFieldGraph.makeGraph());
    assert(!forceFieldGraph.getBlockedEdges("NavRotatedFieldProbe").empty());
    rotatedField->transform = TorqueMath::matrix(fieldOrigin, {0,0,1,0.7853981633974483f});
    assert(forceFieldGraph.getBlockedEdges("NavRotatedFieldProbe").empty());
    gNavGraph = previousGraph;
    assert(engine.deleteScriptObject("NavRotatedFieldProbe"));

    GraphSearch* search = gNavGraph->getMainSearcher();
    search->setAStar(true);
    search->performSearch(from, to);
    std::vector<int32_t> path;
    assert(search->getPathIndices(path));
    assert(path.front() == from->getIndex() && path.back() == to->getIndex());
    float walked = 0;
    for (size_t i = 1; i < path.size(); i++) {
        GraphNode* a = gNavGraph->lookupNode(path[i - 1]);
        GraphNode* b = gNavGraph->lookupNode(path[i]);
        assert(a->getEdgeTo(b));     // continuous: every hop is a graph edge
        walked += len(b->location() - a->location());
    }
    std::printf("A* %d -> %d: %zu nodes, search dist %.1f, walked %.1f (straight %.1f)\n", from->getIndex(),
                to->getIndex(), path.size(), search->searchDist(), walked, farthest);
    assert(walked >= farthest - 0.01f);

    // A NavigationPath between the two locations (as a bot drives it).
    {
        NavigationPath navPath;
        JetManager::Ability ability;
        ability.acc = ability.dur = ability.v0 = 0;   // aiConnection's setPathCapabilities
        navPath.setJetAbility(ability);
        const Point3F src = from->location(), dst = to->location();
        bool valid = navPath.updateLocations(src, dst);
        std::vector<int32_t> last;
        navPath.getLastPath(last);
        std::printf("NavigationPath: valid %d, %zu nodes, dist %.1f, remaining %.1f, indoors %d\n", valid,
                    last.size(), navPath.searchDist(), navPath.distRemaining(), navPath.weAreIndoors());
        assert(valid && last.size() >= 2 && navPath.searchDist() > 0);
        assert(navPath.isPathCurrent() && navPath.distRemaining() > 0);
        assert(navPath.canReachLoc(dst));
        const Point3F seek = navPath.getSeekLoc({0, 0, 0});
        assert(std::isfinite(seek.x) && std::isfinite(seek.y) && std::isfinite(seek.z));
        navPath.missionCycleCleanup();
    }

    // LOS table queries.
    std::vector<Point3F> chokes;
    NavigationGraph::getChokePoints(from->location(), chokes, 10, 65);
    const Point3F losPoint =
        NavigationGraph::findLOSLocation(from->location(), to->location(), 0, SphereF(to->location(), 1e6f), 1e11f);
    std::printf("choke points from %d: %zu; LOS location toward %d: %.1f %.1f %.1f\n", from->getIndex(),
                chokes.size(), to->getIndex(), losPoint.x, losPoint.y, losPoint.z);

    // The console API.
    assert(ts->execute("navGraphExists();").toInt() == 1);
    assert(ts->execute("NavGraph.numNodes();").toInt() == gNavGraph->numNodes());
    assert(gNavGraph->numNodes()==gNavGraph->numIndoor()+gNavGraph->numOutdoor());
    assert(ts->execute("NavGraph.numNodes();").toInt()==gNavGraph->numIndoor()+gNavGraph->numOutdoor());
    const int loadedNodeCount=gNavGraph->numNodes();
    assert(ts->execute("NavGraph.loadGraph();").toInt()==1);
    assert(gNavGraph->numNodes()==loadedNodeCount);
    std::vector<uint8_t> nativeNavRoundTrip;
    assert(gNavGraph->serializeGraph(nativeNavRoundTrip,false));
    assert(nativeNavRoundTrip==Nav::readFile("terrains/BeggarsRun.nav"));
    assert(ts->execute("NavGraph.numSpawns();").toInt() == gNavGraph->numSpawns());
    assert(gNavGraph->numSpawns() > 0);
    assert(ts->execute("NavGraph.getSpawn(0);").toString() != "");
    assert(ts->execute("NavGraph.getSpawn(-1);").toString().empty());
    assert(ts->execute(("NavGraph.getSpawn("+std::to_string(gNavGraph->numSpawns())+");").c_str()).toString().empty());
    const Point3F* firstSpawnLocation=gNavGraph->getSpawnLoc(0);
    assert(firstSpawnLocation);
    char expectedSpawnLocation[100];
    std::snprintf(expectedSpawnLocation,sizeof(expectedSpawnLocation),"%f %f %f",
                  firstSpawnLocation->x,firstSpawnLocation->y,firstSpawnLocation->z);
    assert(ts->execute("NavGraph.nodeLoc(0);").toString()==expectedSpawnLocation);
    assert(ts->execute(("NavGraph.nodeLoc("+std::to_string(gNavGraph->numSpawns())+");").c_str()).toString()=="0 0 500");
    assert(ts->execute("NavGraph.nodeLoc(0);").toString() != "0 0 500");
    const Point3F* randomSpawnLocation=gNavGraph->getRandSpawnLoc(0);
    assert(randomSpawnLocation);
    Point3F adjustedSpawnLocation=*randomSpawnLocation;
    NavigationGraph::adjustSpawnLoc(adjustedSpawnLocation);
    char expectedRandomSpawnLocation[100];
    std::snprintf(expectedRandomSpawnLocation,sizeof(expectedRandomSpawnLocation),"%f %f %f",
                  adjustedSpawnLocation.x,adjustedSpawnLocation.y,adjustedSpawnLocation.z);
    assert(ts->execute("NavGraph.randNodeLoc(0);").toString()==expectedRandomSpawnLocation);
    assert(ts->execute(("NavGraph.randNodeLoc("+std::to_string(gNavGraph->numSpawns())+");").c_str())
               .toString()=="0 0 500");
    ts->execute("NavGraph.setGenMode(\"spawn\");");
    assert(gNavGraph->isSpawnGraph());
    ts->execute("NavGraph.setGenMode(\"nav\");");
    assert(!gNavGraph->isSpawnGraph());
    const size_t spawnLogSize = Console::instance().getLog().size();
    ts->execute("NavGraph.spawnInfo();");
    assert(Console::instance().getLog().size() > spawnLogSize);
    assert(Console::instance().getLog()[spawnLogSize].find("Spheres were generated") != std::string::npos);
    const auto retailRoamRadii=gNavGraph->terrainInfo().roamRadii;
    assert(ts->execute("NavGraph.makeTables();").toInt() == 1);
    assert(gNavGraph->terrainInfo().roamRadii==retailRoamRadii);
    const int randomNode=ts->execute("NavGraph.randNode(\"0 0 0\", 2000, true, true);").toInt();
    assert(randomNode>=0&&gNavGraph->getSpawnLoc(randomNode));
    char checkCommand[192];
    std::snprintf(checkCommand, sizeof(checkCommand), "NavGraph.check(\"%f %f %f\");",
                  from->location().x, from->location().y, from->location().z);
    const size_t checkLogStart=Console::instance().getLog().size();
    assert(ts->execute(checkCommand).toInt() == 1);
    assert(Console::instance().getLog().size()>=checkLogStart+4);
    assert(Console::instance().getLog()[checkLogStart].find("Containment")!=std::string::npos&&
           Console::instance().getLog()[checkLogStart+1].find("Supplied loc")!=std::string::npos&&
           Console::instance().getLog()[checkLogStart+2].find("Node location")!=std::string::npos&&
           Console::instance().getLog()[checkLogStart+3].find("Prox")!=std::string::npos);
    char losCommand[256];
    std::snprintf(losCommand, sizeof(losCommand), "NavGraph.getLOSPoint(\"%f %f %f\", \"%f %f %f\");",
                  from->location().x, from->location().y, from->location().z,
                  to->location().x, to->location().y, to->location().z);
    assert(ts->execute(losCommand).type != VMValue::None);
    char losView[128];
    std::snprintf(losView,sizeof(losView),"NavGraph.prepLOS(\"%f %f %f\");",
                  from->location().x,from->location().y,from->location().z);
    assert(ts->execute(losView).toInt() == 1);
    assert(!gNavGraph->prepLOSTableWork({std::numeric_limits<float>::quiet_NaN(),0,0}));
    assert(ts->execute("NavGraph.makeLOS();").toInt() == 1);
    GraphNode* fullLOSProbe = nullptr;
    GraphNode* nonFullLOSProbe = nullptr;
    for (int32_t i = 0; i < gNavGraph->numNodesAll(); ++i) {
        GraphNode* node = gNavGraph->lookupNode(i);
        if (!node || node == from) continue;
        const uint32_t losCode = gNavGraph->getLOSXref()->value(from->getIndex(), node->getIndex());
        if (!fullLOSProbe && losCode == LOSTable::FullLOS) fullLOSProbe = node;
        if (!nonFullLOSProbe && losCode != LOSTable::FullLOS) nonFullLOSProbe = node;
    }
    assert(fullLOSProbe && nonFullLOSProbe);
    from->set(GraphNode::Render0);
    fullLOSProbe->clear(GraphNode::Render0);
    nonFullLOSProbe->set(GraphNode::Render0);
    char infoCommand[192];
    std::snprintf(infoCommand, sizeof(infoCommand), "NavGraph.info(\"%f %f %f\", 0, 1000000000, 3);",
                  from->location().x, from->location().y, from->location().z);
    assert(ts->execute(infoCommand).toInt() == 1);
    assert(!from->test(GraphNode::Render0));
    assert(fullLOSProbe->test(GraphNode::Render0));
    assert(!nonFullLOSProbe->test(GraphNode::Render0));
    GraphNode* defaultRadiusProbe = nullptr;
    for (int32_t i = 0; i < gNavGraph->numNodesAll(); ++i) {
        GraphNode* node = gNavGraph->lookupNode(i);
        if (!node || node == from ||
            gNavGraph->getLOSXref()->value(from->getIndex(), node->getIndex()) != LOSTable::FullLOS)
            continue;
        const Point3F& point = node->location();
        const float dx = point.x - from->location().x;
        const float dy = point.y - from->location().y;
        const float dz = point.z - from->location().z;
        if (dx * dx + dy * dy + dz * dz >= 2500.0f) {
            defaultRadiusProbe = node;
            break;
        }
    }
    assert(defaultRadiusProbe);
    defaultRadiusProbe->clear(GraphNode::Render0);
    char defaultInfoCommand[160];
    std::snprintf(defaultInfoCommand, sizeof(defaultInfoCommand), "NavGraph.info(\"%f %f %f\");",
                  from->location().x, from->location().y, from->location().z);
    assert(ts->execute(defaultInfoCommand).toInt() == 1);
    assert(defaultRadiusProbe->test(GraphNode::Render0));
    const size_t summaryLogStart=Console::instance().getLog().size();
    assert(ts->execute("NavGraph.info();").toInt() == 1);
    const auto& summaryLog=Console::instance().getLog();
    bool sawStats=false,sawIslands=false,sawBridges=false,sawEdges=false,sawMemory=false,sawAlloc=false,sawStructure=false;
    for (size_t i=summaryLogStart;i<summaryLog.size();++i) {
        const std::string& line=summaryLog[i];
        sawStats|=line.find("Graph Stats:")!=std::string::npos;
        sawIslands|=line.find("islands")!=std::string::npos;
        sawBridges|=line.find("bridges")!=std::string::npos;
        sawEdges|=line.find("edges")!=std::string::npos;
        sawMemory|=line.find("Graph load memory used:")!=std::string::npos;
        sawAlloc|=line.find("Edge alloc =")!=std::string::npos;
        sawStructure|=line.find("NavGraph structure =")!=std::string::npos;
    }
    assert(sawStats&&sawIslands&&sawBridges&&sawEdges&&sawMemory&&sawAlloc&&sawStructure);
    assert(ts->execute("NavGraph.timeTest(1, false);").toInt()==1);
    assert(ts->execute("NavGraph.timeTest(1, true);").toInt()==1);
    assert(ts->execute("NavGraph.timeTest(0);").toInt()==0);
    const size_t preloadedBefore=gNavGraph->numPreloadedTextures();
    assert(ts->execute("NavGraph.preload(\"unused_texture_probe\", true);").toInt() == 1);
    assert(gNavGraph->numPreloadedTextures()==preloadedBefore+1);
    assert(ts->execute("NavGraph.cullIslands();").toInt() == 1);
    ts->execute("NavDetectForceFields();");
    ts->execute("new GroundPlan(GroundPlanParity) {};");
    assert(ts->execute("GroundPlanParity.inspect(\"0 0\", \"64 64\");").toInt() == 1);
    const TerrainGraphInfo previousGround=gNavGraph->terrainInfo();
    ts->execute("new GroundPlan(GroundPlanBoundsProbe) {};");
    assert(ts->execute("GroundPlanBoundsProbe.inspect(\"-128 -128\", \"128 128\");").toInt()==1);
    assert(gNavGraph->terrainInfo().gridDimensions.x==16&&gNavGraph->terrainInfo().gridDimensions.y==16);
    assert(gNavGraph->setGround(previousGround));
    assert(engine.deleteScriptObject("GroundPlanBoundsProbe"));
    const Point2I boundsBeforeFailure=gNavGraph->terrainInfo().gridDimensions;
    ts->execute("new GroundPlan(GroundPlanInvalidBoundsProbe) {};");
    assert(ts->execute("GroundPlanInvalidBoundsProbe.inspect(\"128 128\", \"-128 -128\");").toInt()==0);
    assert(gNavGraph->terrainInfo().gridDimensions.x==boundsBeforeFailure.x&&
           gNavGraph->terrainInfo().gridDimensions.y==boundsBeforeFailure.y);
    assert(engine.deleteScriptObject("GroundPlanInvalidBoundsProbe"));
    std::vector<uint8_t> savedNav, savedSpawn;
    assert(gNavGraph->serializeGraph(savedNav, false) && !savedNav.empty());
    assert(gNavGraph->serializeGraph(savedSpawn, true) && !savedSpawn.empty());
    {
        NavigationGraph* previousGlobal=gNavGraph;
        gNavGraph=nullptr;
        {
            NavigationGraph bridgeProbe;
            assert(bridgeProbe.load(savedNav,false));
            assert(bridgeProbe.makeGraph());
            assert(bridgeProbe.findBridges());
            assert(bridgeProbe.numBridges()>0);
            const int32_t islandsBefore=bridgeProbe.numIslands();
            assert(bridgeProbe.pushBridges()==nullptr);
            assert(bridgeProbe.numIslands()<=islandsBefore);
            assert(bridgeProbe.pushBridges()!=nullptr);
        }
        gNavGraph=previousGlobal;
    }
    NavigationGraph navRoundTrip, spawnRoundTrip;
    assert(navRoundTrip.load(savedNav, false));
    assert(spawnRoundTrip.load(savedSpawn, true));
    const auto outputDir = std::filesystem::current_path() / "nav_graph_save_test";
    std::filesystem::remove_all(outputDir);
    Console::instance().setVariable("outputDir", outputDir.string().c_str());
    Console::instance().setVariable("modPath", "base");
    ts->execute("NavGraph.dumpInfo2File();");
    std::ifstream metricsFile(outputDir / "base" / "NavMetrics.log");
    const std::string metrics((std::istreambuf_iterator<char>(metricsFile)), std::istreambuf_iterator<char>());
    assert(metrics.find("Graph Stats:") != std::string::npos&&
           metrics.find("--> ") != std::string::npos&&
           metrics.find("bridges") != std::string::npos&&
           metrics.find("edges") != std::string::npos&&
           metrics.find("Graph load memory used:") != std::string::npos);
    assert(ts->execute("NavGraph.saveGraph();").toInt() == 1);
    assert(ts->execute("NavGraph.genDebug(\"0 0 0\", 1);").toInt() == 1);
    const auto& primaryDebugFilter = navigationGraphDebugFilter();
    assert(primaryDebugFilter.active && primaryDebugFilter.radius == 1.0f);
    assert(primaryDebugFilter.contains({0.5f, 0, 0}) && !primaryDebugFilter.contains({1.1f, 0, 0}));
    assert(ts->execute("NavGraph.genDebug(\"0 0 0\", 10, \"1 2 3\", \"4 5 6\", 0.25, 1.5);").toInt() == 1);
    const auto& endpointDebugFilter = navigationGraphDebugFilter();
    assert(endpointDebugFilter.haveEndpointFocus && endpointDebugFilter.endpointXY == 0.25f &&
           endpointDebugFilter.endpointZ == 1.5f);
    assert(endpointDebugFilter.containsBridge({1.1f, 2.1f, 4.0f}, {4.1f, 5.1f, 7.0f}));
    assert(!endpointDebugFilter.containsBridge({1.3f, 2.1f, 4.0f}, {4.1f, 5.1f, 7.0f}));
    setNavigationGraphDebugFilter({});
    const auto savedPath = outputDir / "base" / "terrains" / "BeggarsRun.nav";
    std::ifstream savedFile(savedPath, std::ios::binary);
    assert(savedFile);
    const std::vector<uint8_t> written((std::istreambuf_iterator<char>(savedFile)), std::istreambuf_iterator<char>());
    assert(written == savedNav);
    savedFile.close();
    std::filesystem::remove_all(outputDir);
    assert(ts->execute("NavGraph.setGround(GroundPlanParity);").toInt() == 1);
    assert(ts->execute("NavGraph.makeTables();").toInt() == 1);
    {
        Game floorPlanGame;
        Game* previousGame=Engine::instance().g;
        Engine::instance().g=&floorPlanGame;
        DTSShape interiorShape;
        interiorShape.isInterior=true;
        interiorShape.loaded=true;
        DTSShape::InteriorSurface floor;
        floor.vertices={{-5,-5,0},{5,-5,0},{5,5,0},{-5,5,0}};
        interiorShape.interiorSurfaces.push_back(floor);
        DTSShape::InteriorSurface adjacentFloor;
        adjacentFloor.vertices={{5,-5,0},{15,-5,0},{15,0,0},{5,0,0}};
        interiorShape.interiorSurfaces.push_back(adjacentFloor);
        DTSShape::InteriorSurface upperFloor;
        upperFloor.vertices={{5,0,0},{15,0,0},{15,5,0},{5,5,0}};
        interiorShape.interiorSurfaces.push_back(upperFloor);
        DTSShape::InteriorSurface upperDeck;
        upperDeck.vertices={{-5,-5,5},{5,-5,5},{5,5,5},{-5,5,5}};
        interiorShape.interiorSurfaces.push_back(upperDeck);
        DTSShape::InteriorSurface invalidSurface;
        invalidSurface.vertices={{std::numeric_limits<float>::quiet_NaN(),0,0},{1,0,0},{0,1,0}};
        interiorShape.interiorSurfaces.push_back(invalidSurface);
        World::WorldObject interior;
        interior.className="InteriorInstance";
        interior.objectName="FloorPlanInteriorProbe";
        interior.shape=&interiorShape;
        floorPlanGame.world().addObject(interior);
        ts->execute("new FloorPlan(FloorPlanInteriorProbe) {};");
        ScriptObject* navScript=engine.findObject("NavGraph");
        auto* navObject=navScript?dynamic_cast<NavigationGraph*>(navScript->engine.get()):nullptr;
        assert(navObject);
        auto graphCounts=[](const std::vector<uint8_t>& bytes) {
            GraphStream stream(bytes);
            int32_t header=0;
            for (int i=0;i<5;++i) assert(stream.read(&header));
            SpawnLocations spawns;
            assert(spawns.read(stream));
            EdgeInfoList edges;
            NodeInfoList nodes;
            assert(readVector1(stream,edges,60));
            assert(readVector1(stream,nodes,20));
            return std::pair<size_t,size_t>{nodes.size(),edges.size()};
        };
        auto graphNodes=[](const std::vector<uint8_t>& bytes) {
            GraphStream stream(bytes);
            int32_t header=0;
            for (int i=0;i<5;++i) assert(stream.read(&header));
            SpawnLocations spawns;
            assert(spawns.read(stream));
            EdgeInfoList edges;
            NodeInfoList nodes;
            assert(readVector1(stream,edges,60));
            assert(readVector1(stream,nodes,20));
            return nodes;
        };
        auto graphEdges=[](const std::vector<uint8_t>& bytes) {
            GraphStream stream(bytes);
            int32_t header=0;
            for (int i=0;i<5;++i) assert(stream.read(&header));
            SpawnLocations spawns;
            assert(spawns.read(stream));
            EdgeInfoList edges;
            NodeInfoList nodes;
            assert(readVector1(stream,edges,60));
            assert(readVector1(stream,nodes,20));
            return edges;
        };
        auto graphVolumes=[](const std::vector<uint8_t>& bytes) {
            GraphStream stream(bytes);
            int32_t header=0;
            for (int i=0;i<5;++i) assert(stream.read(&header));
            SpawnLocations spawns;
            assert(spawns.read(stream));
            EdgeInfoList edges;
            NodeInfoList nodes;
            assert(readVector1(stream,edges,60));
            assert(readVector1(stream,nodes,20));
            GraphVolumeList volumes;
            assert(volumes.read(stream));
            return volumes;
        };
        DTSShape realInteriorShape;
        realInteriorShape.isInterior=true;
        realInteriorShape.loaded=true;
        bool copiedRealFloor=false;
        for (const auto& sourceSurface:loadedDIFShape.interiorSurfaces) {
            if (sourceSurface.vertices.size()<3) continue;
            for (size_t i=1;i+1<sourceSurface.vertices.size();++i) {
                const Point3F& p0=sourceSurface.vertices[0];
                const Point3F& p1=sourceSurface.vertices[i];
                const Point3F& p2=sourceSurface.vertices[i+1];
                const Point3F a{p1.x-p0.x,p1.y-p0.y,p1.z-p0.z};
                const Point3F b{p2.x-p0.x,p2.y-p0.y,p2.z-p0.z};
                const Point3F normal{a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};
                const float length=std::sqrt(normal.x*normal.x+normal.y*normal.y+normal.z*normal.z);
                if (length<1e-5f||std::fabs(normal.z)/length<0.7f) continue;
                realInteriorShape.interiorSurfaces.push_back({sourceSurface.planeIndex,sourceSurface.textureIndex,
                    sourceSurface.flags,sourceSurface.zones,sourceSurface.vertices});
                copiedRealFloor=true;
                break;
            }
            if (copiedRealFloor) break;
        }
        assert(copiedRealFloor);
        World::WorldObject realInterior;
        realInterior.className="InteriorInstance";
        realInterior.objectName="FloorPlanRealDIFProbe";
        realInterior.pos={100,0,0};
        realInterior.shape=&realInteriorShape;
        floorPlanGame.world().addObject(realInterior);
        ts->execute("new FloorPlan(FloorPlanRealDIFProbe) {};");
        NavigationGraph* previousGlobalGraph=gNavGraph;
        gNavGraph=navObject;
        assert(ts->execute("FloorPlanRealDIFProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanRealDIFProbe.upload();").toInt()==1);
        std::vector<uint8_t> realDIFGraph;
        assert(navObject->serializeGraph(realDIFGraph,false));
        const auto realDIFCounts=graphCounts(realDIFGraph);
        assert(realDIFCounts.first==5&&realDIFCounts.second==3);
        assert(graphVolumes(realDIFGraph).size()==5);
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanRealDIFProbe"));
        assert(engine.deleteScriptObject("FloorPlanRealDIFProbe"));
        gNavGraph=navObject;
        DTSShape transformedInteriorShape;
        transformedInteriorShape.isInterior=true;
        transformedInteriorShape.loaded=true;
        DTSShape::InteriorSurface transformedFloor;
        transformedFloor.vertices={{0,0,0},{2,0,0},{0,4,0}};
        transformedInteriorShape.interiorSurfaces.push_back(transformedFloor);
        World::WorldObject transformedInterior;
        transformedInterior.className="InteriorInstance";
        transformedInterior.objectName="FloorPlanTransformProbe";
        transformedInterior.pos={100,0,0};
        transformedInterior.rot={0,0,1};
        transformedInterior.rotAngleDeg=90.0f;
        transformedInterior.scale={2,1,1};
        transformedInterior.shape=&transformedInteriorShape;
        floorPlanGame.world().addObject(transformedInterior);
        ts->execute("new FloorPlan(FloorPlanTransformProbe) {};");
        assert(ts->execute("FloorPlanTransformProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanTransformProbe.upload();").toInt()==1);
        std::vector<uint8_t> transformedGraph;
        assert(navObject->serializeGraph(transformedGraph,false));
        const auto transformedCounts=graphCounts(transformedGraph);
        assert(transformedCounts.first==5&&transformedCounts.second==3);
        const auto transformedNodes=graphNodes(transformedGraph);
        assert(std::fabs(transformedNodes[4].pos.x-101.3333f)<0.01f);
        assert(std::fabs(transformedNodes[4].pos.y+1.3333f)<0.01f);
        assert(std::fabs(transformedNodes[4].pos.z-1.0f)<0.01f);
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanTransformProbe"));
        assert(engine.deleteScriptObject("FloorPlanTransformProbe"));
        DTSShape arbitraryTransformShape;
        arbitraryTransformShape.isInterior=true;
        arbitraryTransformShape.loaded=true;
        arbitraryTransformShape.interiorSurfaces.push_back(transformedFloor);
        World::WorldObject arbitraryTransformInterior;
        arbitraryTransformInterior.className="InteriorInstance";
        arbitraryTransformInterior.objectName="FloorPlanArbitraryTransformProbe";
        arbitraryTransformInterior.pos={200,0,0};
        arbitraryTransformInterior.rot={0,1,0};
        arbitraryTransformInterior.rotAngleDeg=30.0f;
        arbitraryTransformInterior.scale={2,1,1};
        arbitraryTransformInterior.shape=&arbitraryTransformShape;
        floorPlanGame.world().addObject(arbitraryTransformInterior);
        ts->execute("new FloorPlan(FloorPlanArbitraryTransformProbe) {};");
        assert(ts->execute("FloorPlanArbitraryTransformProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanArbitraryTransformProbe.upload();").toInt()==1);
        std::vector<uint8_t> arbitraryTransformGraph;
        assert(navObject->serializeGraph(arbitraryTransformGraph,false));
        const auto arbitraryTransformNodes=graphNodes(arbitraryTransformGraph);
        assert(arbitraryTransformNodes.size()==5);
        assert(std::fabs(arbitraryTransformNodes[4].pos.x-201.1547f)<0.01f);
        assert(std::fabs(arbitraryTransformNodes[4].pos.y-1.3333f)<0.01f);
        assert(std::fabs(arbitraryTransformNodes[4].pos.z-1.6667f)<0.01f);
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanArbitraryTransformProbe"));
        assert(engine.deleteScriptObject("FloorPlanArbitraryTransformProbe"));
        DTSShape& fullDIFShape=loadedDIFShape;
        World::WorldObject fullDIFInterior;
        fullDIFInterior.className="InteriorInstance";
        fullDIFInterior.objectName="FloorPlanFullDIFProbe";
        fullDIFInterior.pos={1000,0,0};
        fullDIFInterior.shape=&fullDIFShape;
        floorPlanGame.world().addObject(fullDIFInterior);
        ts->execute("new FloorPlan(FloorPlanFullDIFProbe) {};");
        assert(ts->execute("FloorPlanFullDIFProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanFullDIFProbe.upload();").toInt()==1);
        std::vector<uint8_t> fullDIFGraph;
        assert(navObject->serializeGraph(fullDIFGraph,false));
        const auto fullDIFCounts=graphCounts(fullDIFGraph);
        assert(fullDIFCounts.first>4);
        const auto fullDIFEdges=graphEdges(fullDIFGraph);
        const auto fullDIFNodes=graphNodes(fullDIFGraph);
        assert(fullDIFNodes.size()==fullDIFCounts.first);
        assert(!fullDIFEdges.empty());
        for (const GraphEdgeInfo& edge:fullDIFEdges) {
            assert(edge.to[0].dest>=0&&edge.to[1].dest>=0);
            assert((size_t)edge.to[0].dest<fullDIFCounts.first&&
                   (size_t)edge.to[1].dest<fullDIFCounts.first&&edge.to[0].dest!=edge.to[1].dest);
            const float normalLength=std::sqrt(edge.segNormal.x*edge.segNormal.x+
                edge.segNormal.y*edge.segNormal.y+edge.segNormal.z*edge.segNormal.z);
            assert(std::isfinite(normalLength)&&normalLength>0.9f&&normalLength<1.1f);
            const Point3F& first=fullDIFNodes[(size_t)edge.to[0].dest].pos;
            const Point3F& second=fullDIFNodes[(size_t)edge.to[1].dest].pos;
            const float normalTowardSecond=edge.segNormal.x*(second.x-first.x)+
                edge.segNormal.y*(second.y-first.y)+edge.segNormal.z*(second.z-first.z);
            assert(normalTowardSecond>=-1e-3f);
            for (const Point3F& point:edge.segPoints)
                assert(std::isfinite(point.x)&&std::isfinite(point.y)&&std::isfinite(point.z));
        }
        const auto fullDIFVolumes=graphVolumes(fullDIFGraph);
        assert(fullDIFVolumes.size()==fullDIFCounts.first);
        for (const GraphVolInfo& volume:fullDIFVolumes)
            assert(volume.mPlaneCount>=5&&volume.mPlaneIndex>=0&&
                   (size_t)volume.mPlaneIndex+(size_t)volume.mPlaneCount<=fullDIFVolumes.mPlanes.size());
        NavigationGraph fullDIFRoundTrip;
        assert(fullDIFRoundTrip.load(fullDIFGraph,false));
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanFullDIFProbe"));
        assert(engine.deleteScriptObject("FloorPlanFullDIFProbe"));
        DTSShape collisionOnlyShape;
        collisionOnlyShape.isInterior=true;
        collisionOnlyShape.loaded=true;
        collisionOnlyShape.collisionVerts={
            0,-5,0, 10,-5,0, 10,5,0, 0,5,0,
            20,-5,0, 20,5,0, 10,-5,3, 10,5,3};
        collisionOnlyShape.collisionIndices={
            0,1,2, 0,2,3, 1,4,5, 1,5,2, 1,2,7, 1,7,6};
        World::WorldObject collisionOnlyInterior;
        collisionOnlyInterior.className="InteriorInstance";
        collisionOnlyInterior.objectName="FloorPlanCollisionProbe";
        collisionOnlyInterior.pos={100,0,0};
        collisionOnlyInterior.shape=&collisionOnlyShape;
        floorPlanGame.world().addObject(collisionOnlyInterior);
        ts->execute("new FloorPlan(FloorPlanCollisionProbe) {};");
        assert(ts->execute("FloorPlanCollisionProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanCollisionProbe.upload();").toInt()==1);
        std::vector<uint8_t> collisionGraph;
        assert(navObject->serializeGraph(collisionGraph,false));
        const auto collisionCounts=graphCounts(collisionGraph);
        assert(collisionCounts.first==8&&collisionCounts.second==5);
        assert(graphVolumes(collisionGraph).size()==8);
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanCollisionProbe"));
        assert(engine.deleteScriptObject("FloorPlanCollisionProbe"));
        DTSShape portalShape;
        portalShape.isInterior=true;
        portalShape.loaded=true;
        DTSShape::InteriorSurface frontRoom;
        frontRoom.vertices={{0,-5,0},{100,-5,0},{100,5,0},{0,5,0}};
        frontRoom.zones={0};
        DTSShape::InteriorSurface backRoom;
        backRoom.vertices={{102,-5,0},{202,-5,0},{202,5,0},{102,5,0}};
        backRoom.zones={1};
        portalShape.interiorSurfaces={frontRoom,backRoom};
        DTSShape::InteriorPortal doorway;
        doorway.zoneFront=0;
        doorway.zoneBack=1;
        doorway.vertices={{101,-1,0},{101,1,0},{101,1,3},{101,-1,3}};
        portalShape.interiorPortals.push_back(doorway);
        DTSShape::InteriorPortal widerDoorway=doorway;
        widerDoorway.vertices={{101,-2,0},{101,2,0},{101,2,3},{101,-2,3}};
        portalShape.interiorPortals.push_back(widerDoorway);
        World::WorldObject portalInterior;
        portalInterior.className="InteriorInstance";
        portalInterior.objectName="FloorPlanPortalProbe";
        portalInterior.pos={5000,0,0};
        portalInterior.rot={0,0,1};
        portalInterior.rotAngleDeg=90.0f;
        portalInterior.scale={2,1,1};
        portalInterior.shape=&portalShape;
        floorPlanGame.world().addObject(portalInterior);
        ts->execute("new FloorPlan(FloorPlanPortalProbe) {};");
        assert(ts->execute("FloorPlanPortalProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanPortalProbe.upload();").toInt()==1);
        std::vector<uint8_t> portalGraph;
        assert(navObject->serializeGraph(portalGraph,false));
        const auto portalCounts=graphCounts(portalGraph);
        assert(portalCounts.first==6&&portalCounts.second==4);
        const auto portalEdges=graphEdges(portalGraph);
        const auto portalNodes=graphNodes(portalGraph);
        const auto portalEdge=std::find_if(portalEdges.begin(),portalEdges.end(),[](const GraphEdgeInfo& edge) {
            return (edge.to[0].dest==4&&edge.to[1].dest==5)||(edge.to[0].dest==5&&edge.to[1].dest==4);
        });
        assert(portalEdge!=portalEdges.end());
        assert(std::fabs((portalEdge->segPoints[0].x+portalEdge->segPoints[1].x)*0.5f-5000.0f)<0.01f);
        assert(std::fabs(portalEdge->segPoints[0].y+202.0f)<0.01f&&
               std::fabs(portalEdge->segPoints[1].y+202.0f)<0.01f);
        assert(std::fabs(std::fabs(portalEdge->segPoints[1].x-portalEdge->segPoints[0].x)-4.0f)<0.01f);
        const Point3F portalNodeDelta{portalNodes[5].pos.x-portalNodes[4].pos.x,
                                      portalNodes[5].pos.y-portalNodes[4].pos.y,
                                      portalNodes[5].pos.z-portalNodes[4].pos.z};
        assert(portalEdge->segNormal.x*portalNodeDelta.x+
               portalEdge->segNormal.y*portalNodeDelta.y+portalEdge->segNormal.z*portalNodeDelta.z>=-1e-3f);
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanPortalProbe"));
        assert(engine.deleteScriptObject("FloorPlanPortalProbe"));
        DTSShape staticWallShape;
        staticWallShape.loaded=true;
        MeshData staticWallMesh;
        for (const Point3F point : {Point3F{5,-5,0},Point3F{5,5,0},Point3F{5,5,3},Point3F{5,-5,3}}) {
            Vertex vertex; vertex.pos=point; staticWallMesh.vertices.push_back(vertex);
        }
        staticWallMesh.indices={0,1,2,0,2,3};
        staticWallShape.meshes.push_back(std::move(staticWallMesh));
        World::WorldObject staticWall;
        staticWall.className="StaticShape";
        staticWall.objectName="FloorPlanStaticWallProbe";
        staticWall.shape=&staticWallShape;
        floorPlanGame.world().addObject(staticWall);
        ts->execute("new FloorPlan(FloorPlanStaticWallProbe) {}; FloorPlanStaticWallProbe.addStaticGeom(\"FloorPlanStaticWallProbe\");");
        assert(ts->execute("FloorPlanStaticWallProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanStaticWallProbe.upload();").toInt()==1);
        std::vector<uint8_t> staticWallGraph;
        assert(navObject->serializeGraph(staticWallGraph,false));
        const auto staticWallCounts=graphCounts(staticWallGraph);
        assert(staticWallCounts.first==5&&staticWallCounts.second==2);
        const auto staticWallEdges=graphEdges(staticWallGraph);
        assert(std::any_of(staticWallEdges.begin(),staticWallEdges.end(),[](const GraphEdgeInfo& edge) {
            return (edge.to[0].dest==1&&edge.to[1].dest==2)||(edge.to[0].dest==2&&edge.to[1].dest==1);
        }));
        assert(std::none_of(staticWallEdges.begin(),staticWallEdges.end(),[](const GraphEdgeInfo& edge) {
            return (edge.to[0].dest==0&&edge.to[1].dest==1)||(edge.to[0].dest==1&&edge.to[1].dest==0)||
                   (edge.to[0].dest==0&&edge.to[1].dest==2)||(edge.to[0].dest==2&&edge.to[1].dest==0);
        }));
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanStaticWallProbe"));
        assert(engine.deleteScriptObject("FloorPlanStaticWallProbe"));
        DTSShape::InteriorSurface blockingWall;
        blockingWall.vertices={{5,-5,0},{5,5,0},{5,5,3},{5,-5,3}};
        interiorShape.interiorSurfaces.push_back(blockingWall);
        ts->execute("new FloorPlan(FloorPlanWallProbe) {};");
        assert(ts->execute("FloorPlanWallProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanWallProbe.upload();").toInt()==1);
        std::vector<uint8_t> wallGraph;
        assert(navObject->serializeGraph(wallGraph,false));
        const auto wallCounts=graphCounts(wallGraph);
        assert(wallCounts.first==4&&wallCounts.second==1);
        assert(engine.deleteScriptObject("FloorPlanWallProbe"));
        interiorShape.interiorSurfaces.pop_back();
        DTSShape::InteriorSurface leftDoorWall;
        leftDoorWall.vertices={{5,-5,0},{5,-1,0},{5,-1,3},{5,-5,3}};
        DTSShape::InteriorSurface rightDoorWall;
        rightDoorWall.vertices={{5,1,0},{5,5,0},{5,5,3},{5,1,3}};
        interiorShape.interiorSurfaces.push_back(leftDoorWall);
        interiorShape.interiorSurfaces.push_back(rightDoorWall);
        ts->execute("new FloorPlan(FloorPlanDoorProbe) {};");
        assert(ts->execute("FloorPlanDoorProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanDoorProbe.upload();").toInt()==1);
        std::vector<uint8_t> doorGraph;
        assert(navObject->serializeGraph(doorGraph,false));
        const auto doorCounts=graphCounts(doorGraph);
        assert(doorCounts.first==4&&doorCounts.second==3);
        const auto doorEdges=graphEdges(doorGraph);
        auto gateLength=[&](int first,int second) {
            const auto found=std::find_if(doorEdges.begin(),doorEdges.end(),[&](const GraphEdgeInfo& edge) {
                return (edge.to[0].dest==first&&edge.to[1].dest==second)||
                       (edge.to[0].dest==second&&edge.to[1].dest==first);
            });
            assert(found!=doorEdges.end());
            const Point3F delta=found->segPoints[1]-found->segPoints[0];
            return std::sqrt(delta.x*delta.x+delta.y*delta.y+delta.z*delta.z);
        };
        assert(std::fabs(gateLength(0,1)-1.0f)<0.3f);
        assert(std::fabs(gateLength(0,2)-1.0f)<0.3f);
        assert(std::fabs(gateLength(1,2)-10.0f)<0.3f);
        assert(engine.deleteScriptObject("FloorPlanDoorProbe"));
        interiorShape.interiorSurfaces.pop_back();
        interiorShape.interiorSurfaces.pop_back();
        assert(ts->execute("FloorPlanInteriorProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanInteriorProbe.upload();").toInt()==1);
        std::vector<uint8_t> interiorGraph;
        assert(navObject->serializeGraph(interiorGraph,false));
        const auto interiorCounts=graphCounts(interiorGraph);
        assert(interiorCounts.first==4&&interiorCounts.second==3);
        const auto interiorVolumes=graphVolumes(interiorGraph);
        assert(interiorVolumes.size()==4);
        for (const GraphVolInfo& volume:interiorVolumes)
            assert(volume.mPlaneCount>=5&&volume.mPlaneIndex>=0&&
                   (size_t)volume.mPlaneIndex+(size_t)volume.mPlaneCount<=interiorVolumes.mPlanes.size());

        DTSShape staticShape;
        staticShape.nativeDTS=true;
        staticShape.loaded=true;
        MeshData padMesh;
        for (const Point3F point : {Point3F{-5,0,5},Point3F{5,0,5},Point3F{5,0,-5},Point3F{-5,0,-5}}) {
            Vertex vertex; vertex.pos=point; padMesh.vertices.push_back(vertex);
        }
        // Include a reversed duplicate face: it must not add another node.
        padMesh.indices={0,1,2,0,2,3,2,1,0};
        staticShape.meshes.push_back(std::move(padMesh));
        MeshData lowerDetailMesh;
        for (const Point3F point : {Point3F{0,0,20},Point3F{10,0,20},Point3F{0,0,30}}) {
            Vertex vertex; vertex.pos=point; lowerDetailMesh.vertices.push_back(vertex);
        }
        lowerDetailMesh.indices={0,1,2};
        staticShape.meshes.push_back(std::move(lowerDetailMesh));
        staticShape.details.push_back({1000.0f,0,{}});
        staticShape.details.push_back({500.0f,1,{}});
        World::WorldObject pad;
        pad.className="StaticShape";
        pad.objectName="FloorPlanStaticProbe";
        pad.pos={50,0,0};
        pad.rot={0,0,1};
        pad.rotAngleDeg=90.0f;
        pad.shape=&staticShape;
        floorPlanGame.world().addObject(pad);
        DTSShape::InteriorSurface coveredPadFloor;
        coveredPadFloor.vertices={{45,5,0},{55,5,0},{55,-5,0},{45,-5,0}};
        interiorShape.interiorSurfaces.push_back(coveredPadFloor);
        DTSShape duplicateShape;
        duplicateShape.nativeDTS=true;
        duplicateShape.loaded=true;
        MeshData duplicateMesh;
        duplicateMesh.vertices=staticShape.meshes[0].vertices;
        duplicateMesh.indices={0,1,2};
        duplicateShape.meshes.push_back(std::move(duplicateMesh));
        World::WorldObject duplicatePad;
        duplicatePad.className="StaticShape";
        duplicatePad.objectName="FloorPlanDuplicateStaticProbe";
        duplicatePad.pos=pad.pos;
        duplicatePad.rot=pad.rot;
        duplicatePad.rotAngleDeg=pad.rotAngleDeg;
        duplicatePad.shape=&duplicateShape;
        floorPlanGame.world().addObject(duplicatePad);
        World::WorldObject newPad=pad;
        newPad.objectName="FloorPlanNewStaticProbe";
        newPad.pos={80,0,0};
        floorPlanGame.world().addObject(newPad);
        DTSShape yUpShape;
        yUpShape.loaded=true;
        yUpShape.upConvert=false;
        MeshData yUpMesh;
        for (const Point3F point : {Point3F{-5,0,5},Point3F{5,0,5},Point3F{5,0,-5}}) {
            Vertex vertex; vertex.pos=point; yUpMesh.vertices.push_back(vertex);
        }
        yUpMesh.indices={0,1,2};
        yUpShape.meshes.push_back(std::move(yUpMesh));
        World::WorldObject yUpPad;
        yUpPad.className="StaticShape";
        yUpPad.objectName="FloorPlanYUpStaticProbe";
        yUpPad.pos={120,0,0};
        yUpPad.shape=&yUpShape;
        floorPlanGame.world().addObject(yUpPad);
        DTSShape torqueShape;
        torqueShape.loaded=true;
        torqueShape.upConvert=true;
        MeshData torqueMesh;
        for (const Point3F point : {Point3F{-5,-5,0},Point3F{5,-5,0},Point3F{5,5,0}}) {
            Vertex vertex; vertex.pos=point; torqueMesh.vertices.push_back(vertex);
        }
        torqueMesh.indices={0,1,2};
        torqueShape.meshes.push_back(std::move(torqueMesh));
        World::WorldObject torquePad;
        torquePad.className="StaticShape";
        torquePad.objectName="FloorPlanTorqueStaticProbe";
        torquePad.pos={140,0,0};
        torquePad.shape=&torqueShape;
        floorPlanGame.world().addObject(torquePad);
        DTSShape nodeTransformShape;
        nodeTransformShape.nativeDTS=true;
        nodeTransformShape.loaded=true;
        MatrixF nodeTransform;
        nodeTransform.setTranslation({20,0,0});
        nodeTransformShape.defaultTransforms.push_back(nodeTransform);
        MeshData nodeTransformMesh;
        nodeTransformMesh.nodeIndex=0;
        for (const Point3F point : {Point3F{-5,0,5},Point3F{5,0,5},Point3F{5,0,-5}}) {
            Vertex vertex; vertex.pos=point; nodeTransformMesh.vertices.push_back(vertex);
        }
        nodeTransformMesh.indices={0,1,2};
        nodeTransformShape.meshes.push_back(std::move(nodeTransformMesh));
        World::WorldObject nodeTransformedPad;
        nodeTransformedPad.className="StaticShape";
        nodeTransformedPad.objectName="FloorPlanNodeTransformProbe";
        nodeTransformedPad.pos={160,0,0};
        nodeTransformedPad.shape=&nodeTransformShape;
        floorPlanGame.world().addObject(nodeTransformedPad);
        ts->execute("function FloorPlanStaticProbe::staticShapeListConstruct(%this) { %this.addStaticGeom(\"FloorPlanStaticProbe\"); %this.addStaticGeom(\"FloorPlanDuplicateStaticProbe\"); %this.addStaticGeom(\"FloorPlanNewStaticProbe\"); %this.addStaticGeom(\"FloorPlanYUpStaticProbe\"); %this.addStaticGeom(\"FloorPlanTorqueStaticProbe\"); %this.addStaticGeom(\"FloorPlanNodeTransformProbe\"); } new FloorPlan(FloorPlanStaticProbe) {};");
        gNavGraph=navObject;
        assert(ts->execute("FloorPlanStaticProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanStaticProbe.upload();").toInt()==1);
        std::vector<uint8_t> staticGraph;
        assert(navObject->serializeGraph(staticGraph,false));
        const auto staticCounts=graphCounts(staticGraph);
        assert(staticCounts.first==10&&staticCounts.second==4);
        assert(graphVolumes(staticGraph).size()==10);
        const auto staticNodes=graphNodes(staticGraph);
        assert(staticNodes.size()==10);
        assert(std::fabs(staticNodes[4].pos.x-50.0f)<0.1f);
        assert(staticNodes[5].pos.x>81.0f&&staticNodes[5].pos.x<82.0f);
        assert(staticNodes[6].pos.x>78.0f&&staticNodes[6].pos.x<79.0f);
        assert(std::fabs(staticNodes[7].pos.x-121.6667f)<0.01f);
        assert(std::fabs(staticNodes[7].pos.y+1.6667f)<0.01f);
        assert(std::fabs(staticNodes[8].pos.x-141.6667f)<0.01f);
        assert(std::fabs(staticNodes[8].pos.y+1.6667f)<0.01f);
        assert(std::fabs(staticNodes[9].pos.x-181.6667f)<0.01f);
        assert(std::none_of(staticNodes.begin(),staticNodes.end(),[](const IndoorNodeInfo& node) {
            return node.isInventory();
        }));
        interiorShape.interiorSurfaces.pop_back();
        World::WorldObject centerObject;
        centerObject.className="StaticShape";
        centerObject.objectName="FloorPlanCenterObject";
        centerObject.pos={2,0,0};
        floorPlanGame.world().addObject(centerObject);
        ts->execute("function FloorPlanHintProbe::gameBaseListConstruct(%this) { %this.addHintPoint(\"0 0 0\"); %this.addStaticCenter(\"FloorPlanCenterObject\"); } new FloorPlan(FloorPlanHintProbe) {};");
        assert(ts->execute("FloorPlanHintProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanHintProbe.upload();").toInt()==1);
        std::vector<uint8_t> hintGraph;
        assert(navObject->serializeGraph(hintGraph,false));
        const auto hintCounts=graphCounts(hintGraph);
        assert(hintCounts.first==6&&hintCounts.second==5);
        assert(graphVolumes(hintGraph).size()==6);
        const auto hintNodes=graphNodes(hintGraph);
        assert(hintNodes.size()==6&&hintNodes[4].isInventory()&&hintNodes[5].isInventory());
        assert(ts->execute("NavGraph.makeGraph();").toInt()==1);
        assert(navObject->numIndoor()==6);
        GraphNode* centerNode=navObject->lookupNode(navObject->numOutdoor()+4);
        GraphNode* hintNode=navObject->lookupNode(navObject->numOutdoor()+5);
        GraphNode* hintFloor=navObject->lookupNode(navObject->numOutdoor());
        assert(hintNode&&centerNode&&hintFloor);
        assert(hintNode->getEdgeTo(hintFloor)&&hintFloor->getEdgeTo(hintNode));
        assert(centerNode->getEdgeTo(hintFloor)&&hintFloor->getEdgeTo(centerNode));
        assert(hintNode->containment({0,0,1}).inside());
        assert(ts->execute("FloorPlanInteriorProbe.upload();").toInt()==1);
        assert(engine.deleteScriptObject("FloorPlanHintProbe"));
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanCenterObject"));
        assert(ts->execute("NavGraph.makeGraph();").toInt()==1);
        assert(navObject->numIndoor()==4);
        GraphNode* floorA=navObject->lookupNode(navObject->numOutdoor());
        GraphNode* floorB=navObject->lookupNode(navObject->numOutdoor()+1);
        GraphNode* floorC=navObject->lookupNode(navObject->numOutdoor()+2);
        GraphNode* upperDeckNode=navObject->lookupNode(navObject->numOutdoor()+3);
        assert(floorA&&floorB&&floorC&&upperDeckNode);
        assert(floorA->getEdgeTo(floorB)&&floorB->getEdgeTo(floorA));
        assert(floorA->getEdgeTo(floorC)&&floorC->getEdgeTo(floorA));
        assert(floorB->getEdgeTo(floorC)&&floorC->getEdgeTo(floorB));
        assert(!upperDeckNode->getEdgeTo(floorA)&&!upperDeckNode->getEdgeTo(floorB)&&
               !upperDeckNode->getEdgeTo(floorC));
        char debugCenter[128],debugFilterCommand[192];
        std::snprintf(debugCenter,sizeof(debugCenter),"%f %f %f",floorA->location().x,
                      floorA->location().y,floorA->location().z);
        std::snprintf(debugFilterCommand,sizeof(debugFilterCommand),"NavGraph.genDebug(\"%s\", 1);",
                      debugCenter);
        assert(ts->execute(debugFilterCommand).toInt()==1);
        assert(ts->execute("NavGraph.makeGraph();").toInt()==1);
        assert(navObject->numIndoor()==1);
        assert(navObject->numOutdoor()<37);
        GraphNode* focusedFloor = navObject->lookupNode(navObject->numOutdoor());
        assert(focusedFloor && focusedFloor->containment(focusedFloor->location()).inside());
        assert(navObject->inNodeVolume(focusedFloor,focusedFloor->location()));
        assert(navObject->fetchVolume(focusedFloor,true).mCorners.size()>=6);
        assert(ts->execute("NavGraph.pushBridges();").toInt()==0);
        assert(ts->execute("NavGraph.genDebug();").toInt()==0);
        assert(!navigationGraphDebugFilter().active);
        assert(ts->execute("NavGraph.makeGraph();").toInt()==1);
        assert(navObject->numIndoor()==4);
        floorA=navObject->lookupNode(navObject->numOutdoor());
        floorB=navObject->lookupNode(navObject->numOutdoor()+1);
        floorC=navObject->lookupNode(navObject->numOutdoor()+2);
        upperDeckNode=navObject->lookupNode(navObject->numOutdoor()+3);
        assert(floorA&&floorB&&floorC&&upperDeckNode);
        const Point3F insideFloor{0,0,1};
        assert(floorA->containment(insideFloor).inside());
        assert(navObject->inNodeVolume(floorA,insideFloor));
        assert(navObject->closestNode(insideFloor)==floorA);
        const Point3F insideUpperDeck{0,0,6};
        assert(upperDeckNode->containment(insideUpperDeck).inside());
        assert(!floorA->containment(insideUpperDeck).inside());
        assert(navObject->closestNode(insideUpperDeck)==upperDeckNode);
        NavigationPath indoorPath;
        JetManager::Ability noJet;
        noJet.acc=noJet.dur=noJet.v0=0;
        indoorPath.setJetAbility(noJet);
        assert(indoorPath.updateLocations(floorA->location(),floorC->location()));
        std::vector<int32_t> indoorRoute;
        indoorPath.getLastPath(indoorRoute);
        assert(indoorRoute.size()>=2);
        assert(indoorPath.weAreIndoors()&&indoorPath.isPathCurrent());
        assert(indoorPath.canReachLoc(floorC->location()));
        indoorPath.missionCycleCleanup();
        interiorShape.interiorSurfaces.push_back(leftDoorWall);
        interiorShape.interiorSurfaces.push_back(rightDoorWall);
        ts->execute("new FloorPlan(FloorPlanDoorPathProbe) {};");
        assert(ts->execute("FloorPlanDoorPathProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanDoorPathProbe.upload();").toInt()==1);
        assert(ts->execute("NavGraph.makeGraph();").toInt()==1);
        GraphNode* doorFloorA=navObject->lookupNode(navObject->numOutdoor());
        GraphNode* doorFloorB=navObject->lookupNode(navObject->numOutdoor()+1);
        assert(doorFloorA&&doorFloorB);
        NavigationPath doorwayPath;
        doorwayPath.setJetAbility(noJet);
        assert(doorwayPath.updateLocations(doorFloorA->location(),doorFloorB->location()));
        assert(doorwayPath.weAreIndoors());
        assert(doorwayPath.canReachLoc(doorFloorB->location()));
        doorwayPath.missionCycleCleanup();
        assert(engine.deleteScriptObject("FloorPlanDoorPathProbe"));
        interiorShape.interiorSurfaces.pop_back();
        interiorShape.interiorSurfaces.pop_back();
        assert(ts->execute("FloorPlanInteriorProbe.upload();").toInt()==1);
        assert(ts->execute("NavGraph.makeGraph();").toInt()==1);
        floorPlanGame.world().addObject(portalInterior);
        ts->execute("new FloorPlan(FloorPlanPortalRuntimeProbe) {};");
        assert(ts->execute("FloorPlanPortalRuntimeProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanPortalRuntimeProbe.upload();").toInt()==1);
        assert(ts->execute("NavGraph.makeGraph();").toInt()==1);
        assert(navObject->numIndoor()==6);
        GraphNode* runtimePortalA=navObject->lookupNode(navObject->numOutdoor()+4);
        GraphNode* runtimePortalB=navObject->lookupNode(navObject->numOutdoor()+5);
        assert(runtimePortalA&&runtimePortalB&&runtimePortalA->getEdgeTo(runtimePortalB)&&
               runtimePortalB->getEdgeTo(runtimePortalA));
        NavigationPath portalRuntimePath;
        portalRuntimePath.setJetAbility(noJet);
        assert(portalRuntimePath.updateLocations(runtimePortalA->location(),runtimePortalB->location()));
        assert(portalRuntimePath.canReachLoc(runtimePortalB->location()));
        portalRuntimePath.missionCycleCleanup();
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanPortalProbe"));
        assert(engine.deleteScriptObject("FloorPlanPortalRuntimeProbe"));
        assert(ts->execute("FloorPlanInteriorProbe.upload();").toInt()==1);
        assert(ts->execute("NavGraph.makeGraph();").toInt()==1);
        floorPlanGame.world().addObject(fullDIFInterior);
        ts->execute("new FloorPlan(FloorPlanFullDIFProbe) {};");
        assert(ts->execute("FloorPlanFullDIFProbe.generate();").toInt()==1);
        assert(ts->execute("FloorPlanFullDIFProbe.upload();").toInt()==1);
        assert(ts->execute("NavGraph.makeGraph();").toInt()==1);
        assert(navObject->numIndoor()==(int)fullDIFCounts.first);
        for (int32_t i=0;i<navObject->numIndoor();++i) {
            GraphNode* node=navObject->lookupNode(navObject->numOutdoor()+i);
            assert(node);
            const NodeProximity proximity=node->containment(node->location());
            if (!proximity.inside()) {
                std::fprintf(stderr,"indoor %d at %.3f %.3f %.3f: lateral %.3f above %.3f height %.3f\n",
                    i,node->location().x,node->location().y,node->location().z,
                    proximity.mLateral,proximity.mAboveC,proximity.mHeight);
                assert(proximity.inside());
            }
        }
        for (const GraphEdgeInfo& edge:fullDIFEdges) {
            GraphNode* first=navObject->lookupNode(navObject->numOutdoor()+edge.to[0].dest);
            GraphNode* second=navObject->lookupNode(navObject->numOutdoor()+edge.to[1].dest);
            assert(first&&second&&first->getEdgeTo(second)&&second->getEdgeTo(first));
        }
        const GraphEdgeInfo& firstInteriorEdge=fullDIFEdges.front();
        GraphNode* realFloorA=navObject->lookupNode(navObject->numOutdoor()+firstInteriorEdge.to[0].dest);
        GraphNode* realFloorB=navObject->lookupNode(navObject->numOutdoor()+firstInteriorEdge.to[1].dest);
        assert(realFloorA&&realFloorB);
        NavigationPath realInteriorPath;
        realInteriorPath.setJetAbility(noJet);
        assert(realInteriorPath.updateLocations(realFloorA->location(),realFloorB->location()));
        assert(realInteriorPath.canReachLoc(realFloorB->location()));
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanFullDIFProbe"));
        assert(engine.deleteScriptObject("FloorPlanFullDIFProbe"));
        interiorShape.interiorSurfaces.clear();
        DTSShape::InteriorSurface wall;
        wall.vertices={{0,-5,0},{0,5,0},{0,5,10},{0,-5,10}};
        interiorShape.interiorSurfaces.push_back(wall);
        gNavGraph=navObject;
        assert(ts->execute("FloorPlanInteriorProbe.generate();").toInt()==0);
        assert(ts->execute("FloorPlanInteriorProbe.upload();").toInt()==0);
        gNavGraph=previousGlobalGraph;
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanInteriorProbe"));
        assert(engine.deleteScriptObject("FloorPlanInteriorProbe"));
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanStaticProbe"));
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanDuplicateStaticProbe"));
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanNewStaticProbe"));
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanYUpStaticProbe"));
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanTorqueStaticProbe"));
        assert(floorPlanGame.world().deleteMissionObject("FloorPlanNodeTransformProbe"));
        assert(engine.deleteScriptObject("FloorPlanStaticProbe"));
        GraphNode* threatAnchor=navObject->lookupNode(0);
        assert(threatAnchor);
        char threatCreate[192];
        std::snprintf(threatCreate,sizeof(threatCreate),
            "new ShapeBase(NavThreatProbe) { position = \"%.3f %.3f %.3f\"; };",
            threatAnchor->location().x,threatAnchor->location().y,threatAnchor->location().z);
        ts->execute(threatCreate);
        assert(EngineObjects::get<ShapeBase>("NavThreatProbe"));
        gNavGraph=navObject;
        const int32_t threatCountBefore=navObject->threats()->numThreats();
        assert(ts->execute("NavGraph.installThreat(\"NavThreatProbe\", 1, 50);").toInt()==1);
        assert(navObject->threats()->numThreats()==threatCountBefore+1);
        assert(ts->execute("NavGraph.installThreat(\"NavThreatProbe\", 2);").toInt()==1);
        assert(navObject->threats()->numThreats()==threatCountBefore+2);
        assert(ts->execute("NavGraph.installThreat(\"MissingThreatProbe\", 2);").toInt()==0);
        assert(navObject->threats()->numThreats()==threatCountBefore+2);
        bool foundThreatenedNode=false;
        for (int32_t i=0;i<navObject->numNodes();++i)
            if (navObject->lookupNode(i)->threats()!=0) { foundThreatenedNode=true; break; }
        assert(foundThreatenedNode);
        assert(engine.deleteScriptObject("NavThreatProbe"));

        TerrainGraphInfo emptyGround;
        emptyGround.haveGraph=true;
        emptyGround.originWorld={0,0,0};
        emptyGround.originGrid={0,0};
        emptyGround.gridDimensions={1,1};
        emptyGround.gridTopRight={0,0};
        emptyGround.nodeCount=0;
        emptyGround.numShadows=0;
        emptyGround.navigableFlags={0};
        emptyGround.neighborFlags={0};
        emptyGround.shadowHeights={0};
        emptyGround.doFinalDataSetup();
        assert(navObject->setGround(emptyGround));
        NodeInfoList inventoryNodes(2);
        inventoryNodes[0].pos={8,0,1};
        inventoryNodes[0].flags.set(IndoorNodeInfo::Inventory);
        inventoryNodes[1].pos={18,0,1};
        inventoryNodes[1].flags.set(IndoorNodeInfo::Inventory);
        GraphVolumeList inventoryVolumes;
        inventoryVolumes.addVolume({8,0,0},5,2);
        inventoryVolumes.addVolume({18,0,0},5,2);
        assert(navObject->setNodesAndEdges({},inventoryNodes)==2);
        assert(navObject->setNodeVolumes(inventoryVolumes)==2);
        assert(ts->execute("NavGraph.makeGraph();").toInt()==1);
        std::vector<Point3F> crossings;
        assert(navObject->crossNearbyVolumes({8,0,1},crossings)==1);
        assert(navObject->crossNearbyVolumes({18,0,1},crossings)==1);
        assert(ts->execute("NavGraph.findBridges();").toInt()==1);
        assert(ts->execute("NavGraph.assemble();").toInt()==0);
        assert(navObject->numIndoor()==4);
        int potentialSeeds=0;
        for (int i=0;i<navObject->numIndoor();++i)
            if (navObject->lookupNode(navObject->numOutdoor()+i)->potentialSeed()) ++potentialSeeds;
        assert(potentialSeeds==2);
        gNavGraph=previousGlobalGraph;
        Engine::instance().g=previousGame;
    }
    return 0;
}
