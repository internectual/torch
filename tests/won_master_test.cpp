// WON master service: Torque master packets, the heartbeat flow, filters, the
// TribesNext HTTP source (with a fake fetcher), and the UDP proxy end to end.
#include "won/won_master.h"

#include <cstdio>
#include <mutex>

using namespace won;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

static GameInfo sample(const char* game, const char* mission, uint32_t players) {
    GameInfo i;
    i.gameType = game; i.missionType = mission; i.playerCount = players; i.maxPlayers = 32;
    i.regions = 1; i.version = 25034; i.infoFlags = 0x10; i.numBots = 2; i.cpuSpeed = 2400;
    for (uint32_t p = 0; p < players; ++p) i.players.push_back(1000 + p);
    return i;
}

// A server heartbeating into the service: type 22, then the type 12 info.
static void register_(MasterService& m, const char* ip, int port, const GameInfo& info, bool loki = false) {
    Bytes hb;
    put8(hb, 22); put8(hb, 0); putLE16(hb, 0); putLE16(hb, 0);
    auto r = m.handleDatagram(hb, ip, port);
    if (r.size() != 1 || r[0][0] != 10) abort();
    m.handleDatagram(encodeGameInfo(getLE16(r[0], 2), getLE16(r[0], 4), info, loki), ip, port);
}

static ListQuery any() { return ListQuery{}; }

int main() {
    // ---- packet formats ----
    for (bool loki : {false, true}) {
        GameInfo i = sample("CTFGame", "Katabatic", 3);
        GameInfo p = parseGameInfo(encodeGameInfo(1, 2, i, loki));
        CHECK(p.gameType == "CTFGame" && p.missionType == "Katabatic" && p.playerCount == 3 && p.maxPlayers == 32);
        CHECK(p.regions == 1 && p.version == 25034 && p.infoFlags == 0x10 && p.numBots == 2 && p.cpuSpeed == 2400);
        CHECK(p.players.size() == 3 && p.players[2] == 1002);
    }
    ListQuery q;
    q.session = 5; q.key = 6; q.gameType = "CTFGame"; q.missionType = "any"; q.minPlayers = 1; q.maxPlayers = 64;
    q.regions = 3; q.infoFlags = 0x90; q.maxBots = 4; q.minCpu = 500; q.buddies = {7, 8};
    ListQuery r = parseListRequest(encodeListRequest(q));
    CHECK(r.session == 5 && r.key == 6 && r.gameType == "CTFGame" && r.minPlayers == 1 && r.maxPlayers == 64);
    CHECK(r.regions == 3 && r.infoFlags == 0x90 && r.maxBots == 4 && r.minCpu == 500 && r.buddies.size() == 2);

    // ---- sources ----
    auto srcs = parseMasterSources("tribesnext, lan,torque=10.0.0.5:28002,lan");
    CHECK(srcs.size() == 3 && srcs[0].address == kTribesNextMasterUrl && srcs[2].address == "10.0.0.5:28002");
    CHECK(formatMasterSources(srcs) == "tribesnext=http://master.tribesnext.com,lan,torque=10.0.0.5:28002");
    bool threw = false;
    try { parseMasterSources("bogus"); } catch (const WonError&) { threw = true; }
    CHECK(threw);
    threw = false;
    try { parseMasterSources("tribesnext=ftp://x"); } catch (const WonError&) { threw = true; }
    CHECK(threw);

    // ---- TribesNext helpers ----
    CHECK(tribesNextListPath(any()) == "/list");
    ListQuery f;
    f.gameType = "capture the flag"; f.minPlayers = 2; f.maxPlayers = 16; f.maxBots = 4; f.infoFlags = 0x80 | 12;
    f.buddies = {13};
    CHECK(tribesNextListPath(f) == "/list/capture%20the%20flag/Any/2/16/4/12%2013");
    f.gameType = "ANY";
    CHECK(tribesNextListPath(f).rfind("/list/Any/Any/", 0) == 0);
    auto lines = parseServerLines("1.2.3.4:28000\r\nbad\n 5.6.7.8:99999 \n9.9.9.9:28001\n");
    CHECK(lines.size() == 2 && lines[0].toString() == "1.2.3.4:28000" && lines[1].port == 28001);
    std::vector<std::string> g, m;
    parseTribesNextTypes("0 CTFGame\n1 Katabatic\n0 DMGame\n0 CTFGame\nnoise\n", g, m);
    CHECK(g.size() == 2 && g[0] == "CTFGame" && m.size() == 1 && m[0] == "Katabatic");
    CHECK(tribesNextHeartbeatPath("192.168.1.2", 28000) == "/add/28000");
    CHECK(tribesNextHeartbeatPath("127.0.0.1", 28000) == "/add/28000");
    CHECK(tribesNextHeartbeatPath("100.64.1.1", 28000) == "/add/28000");
    CHECK(tribesNextHeartbeatPath("8.8.8.8", 28000) == "/add/28000/8.8.8.8");
    CHECK(tribesNextHeartbeatPath("172.32.0.1", 1) == "/add/1/172.32.0.1");

    // ---- local table: heartbeat flow and filters ----
    MasterService svc;
    svc.setSources(parseMasterSources("lan"));
    // A stray info response without a heartbeat is ignored.
    svc.handleDatagram(encodeGameInfo(1, 1, sample("CTFGame", "A", 1)), "1.1.1.1", 28000);
    CHECK(svc.list(any()).empty());
    register_(svc, "10.0.0.1", 28000, sample("CTFGame", "Katabatic", 5));
    register_(svc, "10.0.0.2", 28000, sample("DMGame", "Raindance", 0), true);  // Loki layout
    CHECK(svc.list(any()).size() == 2);
    ListQuery ctf; ctf.gameType = "ctfgame";
    CHECK(svc.list(ctf).size() == 1 && svc.list(ctf)[0].toString() == "10.0.0.1:28000");
    ListQuery minp; minp.minPlayers = 1;
    CHECK(svc.list(minp).size() == 1);
    ListQuery bud; bud.buddies = {1003};
    CHECK(svc.list(bud).size() == 1);
    bud.buddies = {5};
    CHECK(svc.list(bud).empty());
    ListQuery cpu; cpu.minCpu = 3000;
    CHECK(svc.list(cpu).empty());
    ListQuery flags; flags.infoFlags = 0x80 | 0x10;  // 0x80 (version match) is ignored
    CHECK(svc.list(flags).size() == 2);
    std::vector<std::string> gt, mt;
    svc.gameTypes(gt, mt);
    CHECK(gt.size() == 2 && mt.size() == 2);

    // A list request over the datagram interface.
    Bytes req = encodeListRequest(ListQuery{});
    req[2] = 0x34; req[3] = 0x12; req[4] = 0x78; req[5] = 0x56;
    auto replies = svc.handleDatagram(req, "10.0.0.9", 5000);
    CHECK(replies.size() == 1 && replies[0][0] == 8 && getLE16(replies[0], 2) == 0x1234 && getLE16(replies[0], 4) == 0x5678);
    CHECK(replies[0][6] == 0 && replies[0][7] == 1 && getLE16(replies[0], 8) == 2 && replies[0].size() == 10 + 12);
    Bytes info24{24, 0, 1, 0, 2, 0};
    auto mi = svc.handleDatagram(info24, "10.0.0.9", 5000);
    CHECK(mi.size() == 1 && mi[0][0] == 26);

    // Many servers split across packets.
    MasterService big;
    big.setSources(parseMasterSources("lan"));
    for (int i = 0; i < 300; ++i) register_(big, ("10.1." + std::to_string(i / 250) + "." + std::to_string(i % 250 + 1)).c_str(), 28000, sample("CTFGame", "X", 0));
    auto pages = big.handleDatagram(req, "10.0.0.9", 5000);
    CHECK(pages.size() == 2 && pages[0][7] == 2 && getLE16(pages[0], 8) == kTorqueMasterMaxServers && getLE16(pages[1], 8) == 300 - kTorqueMasterMaxServers);

    // Expiry.
    svc.setHeartbeatTimeoutSeconds(0);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(svc.list(any()).empty());

    // ---- TribesNext source via a fake fetcher, merged with the local table ----
    std::mutex mu;
    std::vector<std::string> urls;
    MasterService tn([&](const std::string& url) -> std::string {
        std::lock_guard<std::mutex> lock(mu);
        urls.push_back(url);
        if (url.find("/listtypes") != std::string::npos) return "0 TNGame\n1 TNMission\n";
        if (url.find("/add/") != std::string::npos) return "2\n";
        if (url.find("/list") != std::string::npos) return "20.0.0.1:28000\n10.0.0.1:28000\n";
        throw WonError("unexpected " + url);
    });
    tn.setSources(parseMasterSources("tribesnext=http://tn.example/,lan"));
    register_(tn, "8.8.4.4", 28000, sample("CTFGame", "Katabatic", 1));
    tn.waitForPublishes();
    auto merged = tn.list(any());
    CHECK(merged.size() == 3 && merged[0].toString() == "20.0.0.1:28000" && merged[2].toString() == "8.8.4.4:28000");
    tn.gameTypes(gt, mt);
    CHECK(gt.size() == 2 && gt[0] == "CTFGame" && gt[1] == "TNGame" && mt.size() == 2);
    {
        std::lock_guard<std::mutex> lock(mu);
        bool published = false;
        for (auto& u : urls) published = published || u == "http://tn.example/add/28000/8.8.4.4";
        CHECK(published);
    }
    // An upstream that throws contributes nothing.
    MasterService down([](const std::string&) -> std::string { throw WonError("down"); });
    down.setSources(parseMasterSources("tribesnext,lan"));
    CHECK(down.list(any()).empty());

    // ---- UDP end to end, with the Torque proxy client ----
    MasterService server;
    server.setSources(parseMasterSources("lan"));
    CHECK(server.start("127.0.0.1", 0));
    register_(server, "30.0.0.1", 28000, sample("CTFGame", "Katabatic", 2));
    register_(server, "30.0.0.2", 28001, sample("DMGame", "Raindance", 0));
    const std::string addr = "127.0.0.1:" + std::to_string(server.port());
    auto fetched = torqueMasterServers(ListQuery{}, addr);
    CHECK(fetched.size() == 2);
    ListQuery onlyCtf; onlyCtf.gameType = "CTFGame";
    fetched = torqueMasterServers(onlyCtf, addr);
    CHECK(fetched.size() == 1 && fetched[0].toString() == "30.0.0.1:28000");
    torqueMasterTypes(addr, gt, mt);
    CHECK(gt.size() == 2 && gt[0] == "CTFGame");
    // A proxy master chains to it.
    MasterService proxy;
    proxy.setSources(parseMasterSources("torque=" + addr));
    CHECK(proxy.list(ListQuery{}).size() == 2);
    server.stop();

    puts("won master ok");
    return 0;
}
