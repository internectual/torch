// Vision host: static files, path safety, map provider, SSE replay and live
// messages. Plain sockets, no engine.
#include "vision/vision_host.h"
#include "vision/vision_json.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static int connectTo(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (sockaddr*)&a, sizeof a) < 0) { close(fd); return -1; }
    timeval tv{2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return fd;
}

// One request, read until the server closes.
static std::string get(uint16_t port, const std::string& path, const char* method = "GET") {
    int fd = connectTo(port);
    if (fd < 0) return "";
    std::string req = std::string(method) + " " + path + " HTTP/1.1\r\nHost: x\r\n\r\n";
    (void)!write(fd, req.data(), req.size());
    std::string out; char buf[4096]; ssize_t r;
    while ((r = read(fd, buf, sizeof buf)) > 0) out.append(buf, (size_t)r);
    close(fd);
    return out;
}

static std::string readFor(int fd, int ms, const std::string& until = "") {
    std::string out; char buf[4096];
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    timeval tv{0, 100000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    while (std::chrono::steady_clock::now() < end) {
        ssize_t r = read(fd, buf, sizeof buf);
        if (r > 0) out.append(buf, (size_t)r);
        else if (r == 0) break;
        if (!until.empty() && out.find(until) != std::string::npos) break;
    }
    return out;
}

int main() {
    namespace fs = std::filesystem;
    fs::path root = fs::temp_directory_path() / ("vision_host_test_" + std::to_string(getpid()));
    fs::create_directories(root / "web" / "vendor");
    { std::ofstream(root / "web" / "index.html") << "<html>vision</html>"; }
    { std::ofstream(root / "web" / "vendor" / "a.js") << "export const a=1;"; }
    { std::ofstream(root / "secret.txt") << "secret"; }

    Vision::Host host;
    Vision::Host::Options opt;
    opt.port = 0;
    opt.webRoot = (root / "web").string();
    opt.playEnabled = true;
    opt.playTokenRequired = true;
    std::string err;
    CHECK(host.start(opt, &err));
    const uint16_t port = host.port();
    CHECK(port != 0);
    host.setMapProvider([](const std::string& map, const std::string& what, std::string& body, std::string& mime) {
        if (map != "Katabatic") return false;
        if (what == "info.json") { body = "{\"name\":\"Katabatic\"}"; mime = "application/json"; return true; }
        if (what == "terrain.bin") { body = std::string("\x01\x02\x03", 3); mime = "application/octet-stream"; return true; }
        return false;
    });

    // Static files and their types.
    std::string r = get(port, "/");
    CHECK(r.find("200 OK") != std::string::npos && r.find("<html>vision</html>") != std::string::npos);
    CHECK(r.find("text/html") != std::string::npos);
    r = get(port, "/play-status");
    CHECK(r.find("application/json") != std::string::npos &&
          r.ends_with("{\"enabled\":true,\"tokenRequired\":true}"));
    r = get(port, "/vendor/a.js");
    CHECK(r.find("text/javascript") != std::string::npos && r.find("export const a=1;") != std::string::npos);
    // Path safety: traversal, encoded traversal, backslash, missing.
    CHECK(get(port, "/../secret.txt").find("404") != std::string::npos);
    CHECK(get(port, "/%2e%2e/secret.txt").find("404") != std::string::npos);
    CHECK(get(port, "/..%5csecret.txt").find("404") != std::string::npos);
    CHECK(get(port, "/nope.js").find("404") != std::string::npos);
    CHECK(get(port, "/vendor").find("404") != std::string::npos);
    // View-only: no POST.
    CHECK(get(port, "/order", "POST").find("405") != std::string::npos);
    // Maps.
    r = get(port, "/map/Katabatic/info.json");
    CHECK(r.find("200 OK") != std::string::npos && r.find("{\"name\":\"Katabatic\"}") != std::string::npos);
    r = get(port, "/map/Katabatic/terrain.bin");
    CHECK(r.size() >= 3 && r.compare(r.size() - 3, 3, std::string("\x01\x02\x03", 3)) == 0);
    CHECK(get(port, "/map/Katabatic/objects.json").find("404") != std::string::npos);
    CHECK(get(port, "/map/Other/info.json").find("404") != std::string::npos);
    CHECK(get(port, "/map/../info.json").find("404") != std::string::npos);

    // Late page: hello, latest state and chat are replayed, then live messages stream.
    using Vision::Json;
    Json hello; hello.beginObject().key("v").integer(1).key("src").str("torch").key("id").str("a")
        .key("kind").str("hello").key("map").str("Katabatic").endObject();
    host.publish("torch", "a", "hello", hello.text());
    Json st; st.beginObject().key("src").str("torch").key("id").str("a").key("kind").str("state")
        .key("pos").vec3(1, 2, 3).endObject();
    host.publish("torch", "a", "state", st.text());
    host.publish("torch", "a", "chat", "{\"kind\":\"chat\",\"text\":\"he said \\\"gg\\\"\"}");

    int sse = connectTo(port);
    std::string req = "GET /events HTTP/1.1\r\nHost: x\r\n\r\n";
    (void)!write(sse, req.data(), req.size());
    std::string got = readFor(sse, 1500, "gg");
    CHECK(got.find("text/event-stream") != std::string::npos);
    CHECK(got.find("data: " + hello.text()) != std::string::npos);
    CHECK(got.find("data: " + st.text()) != std::string::npos);
    CHECK(got.find("gg") != std::string::npos);
    CHECK(host.clientCount() == 1);

    // Coalescing: a burst of states arrives, the last one is delivered.
    for (int i = 0; i < 50; ++i) {
        Json s; s.beginObject().key("kind").str("state").key("n").integer(i).endObject();
        host.publish("torch", "a", "state", s.text());
    }
    got = readFor(sse, 1000, "\"n\":49");
    CHECK(got.find("\"n\":49") != std::string::npos);
    CHECK(got.find("\"n\":0}") == std::string::npos);
    // Events go out immediately.
    host.publish("torch", "a", "event", "{\"kind\":\"event\",\"event\":\"kill\"}");
    got = readFor(sse, 1000, "kill");
    CHECK(got.find("\"event\":\"kill\"") != std::string::npos);
    r = get(port, "/sources");
    CHECK(r.find("\"hello\":[{") != std::string::npos);

    // Client disconnects are noticed.
    close(sse);
    for (int i = 0; i < 40 && host.clientCount() != 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(host.clientCount() == 0);

    // JSON escaping.
    Json j; j.beginObject().key("t").str("a\"b\\c\n\x01").key("n").num(NAN).endObject();
    CHECK(j.text() == "{\"t\":\"a\\\"b\\\\c\\n\\u0001\",\"n\":null}");


    // ---- WebSocket (the GL stream player's endpoint) ----
    {
        std::mutex mu;
        std::vector<std::string> messages;
        std::vector<uint64_t> opened, closed;
        std::string wantToken = "s3cret";
        Vision::Host::WebSocketHandler h;
        h.authorize = [&](const std::string& q) { return q == "token=" + wantToken; };
        h.onOpen = [&](uint64_t id, const std::string&) { std::lock_guard<std::mutex> l(mu); opened.push_back(id); };
        h.onMessage = [&](uint64_t, const std::string& m, bool bin) { std::lock_guard<std::mutex> l(mu); messages.push_back((bin ? "B:" : "T:") + m); };
        h.onClose = [&](uint64_t id) { std::lock_guard<std::mutex> l(mu); closed.push_back(id); };
        host.setWebSocket("/ws/play", h);
        Vision::Host::WebSocketHandler playControl;
        playControl.authorize = [](const std::string& q) { return q == "token=control"; };
        playControl.onOpen = [&](uint64_t id, const std::string&) { host.wsSend(id, "control-ready", false); };
        host.setWebSocket("/ws/control", std::move(playControl));
        auto upgrade = [&](const std::string& path, const std::string& origin) {
            int fd = connectTo(port);
            std::string rq = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                             "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                             "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n" + (origin.empty() ? "" : "Origin: " + origin + "\r\n") + "\r\n";
            (void)!write(fd, rq.data(), rq.size());
            return fd;
        };
        auto maskedFrame = [](uint8_t opcode, const std::string& payload, bool mask = true) {
            std::string f;
            f.push_back((char)(0x80 | opcode));
            const uint8_t m = mask ? 0x80 : 0;
            if (payload.size() < 126) f.push_back((char)(m | payload.size()));
            else { f.push_back((char)(m | 126)); f.push_back((char)(payload.size() >> 8)); f.push_back((char)(payload.size() & 0xff)); }
            const uint8_t key[4] = {0x37, 0xfa, 0x21, 0x3d};
            if (mask) f.append((const char*)key, 4);
            for (size_t i = 0; i < payload.size(); ++i) f.push_back(mask ? (char)(payload[i] ^ key[i & 3]) : payload[i]);
            return f;
        };
        const std::string origin = "http://127.0.0.1:" + std::to_string(port);
        // Refusals: no token, wrong token, cross-site page, no Origin at all.
        CHECK(readFor(upgrade("/ws/play", origin), 1500, "401").find("401") != std::string::npos);
        CHECK(readFor(upgrade("/ws/play?token=nope", origin), 1500, "401").find("401") != std::string::npos);
        CHECK(readFor(upgrade("/ws/play?token=s3cret", "http://evil.example"), 1500, "403").find("403") != std::string::npos);
        CHECK(readFor(upgrade("/ws/play?token=s3cret", ""), 1500, "403").find("403") != std::string::npos);
        // The game watch and play routes retain separate upgrade handlers.
        int controlFd = upgrade("/ws/control?token=s3cret", origin);
        CHECK(readFor(controlFd, 1500, "401").find("401") != std::string::npos);
        close(controlFd);
        controlFd = upgrade("/ws/control?token=control", origin);
        CHECK(readFor(controlFd, 1500, "control-ready").find("control-ready") != std::string::npos);
        close(controlFd);
        for (int i = 0; i < 40 && host.wsClientCount() != 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        // The RFC 6455 example key/accept pair.
        int fd = upgrade("/ws/play?token=s3cret", origin);
        std::string rsp = readFor(fd, 1500, "\r\n\r\n");
        CHECK(rsp.find("101 Switching Protocols") != std::string::npos);
        CHECK(rsp.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos);
        for (int i = 0; i < 40; ++i) { { std::lock_guard<std::mutex> l(mu); if (!opened.empty()) break; } std::this_thread::sleep_for(std::chrono::milliseconds(25)); }
        uint64_t id = 0;
        { std::lock_guard<std::mutex> l(mu); CHECK(opened.size() == 1); if (!opened.empty()) id = opened[0]; }
        CHECK(host.wsClientCount() == 1);
        // Client -> server: a masked text frame, a masked binary frame, a fragmented message, a 300-byte message.
        std::string wire = maskedFrame(0x1, "hello") + maskedFrame(0x2, std::string("\x00\x01", 2));
        std::string frag1 = maskedFrame(0x1, "ab"); frag1[0] = 0x01;   // FIN clear
        wire += frag1 + maskedFrame(0x0, "cd");
        const std::string big(300, 'x');
        wire += maskedFrame(0x1, big);
        (void)!write(fd, wire.data(), wire.size());
        for (int i = 0; i < 60; ++i) { { std::lock_guard<std::mutex> l(mu); if (messages.size() >= 4) break; } std::this_thread::sleep_for(std::chrono::milliseconds(25)); }
        {
            std::lock_guard<std::mutex> l(mu);
            CHECK(messages.size() == 4);
            if (messages.size() == 4) {
                CHECK(messages[0] == "T:hello");
                CHECK(messages[1] == std::string("B:\x00\x01", 4));
                CHECK(messages[2] == "T:abcd");
                CHECK(messages[3] == "T:" + big);
            }
        }
        // Ping -> pong with the same payload.
        std::string ping = maskedFrame(0x9, "pp");
        (void)!write(fd, ping.data(), ping.size());
        std::string pong = readFor(fd, 1500, "pp");
        CHECK(pong.size() >= 4 && (uint8_t)pong[0] == 0x8A && pong.compare(2, 2, "pp") == 0);
        // Server -> client: small, medium (16-bit length) and large (64-bit length), binary and text.
        CHECK(host.wsSend(id, "hi", false));
        const std::string mid(1000, 'm'), large(70000, 'L');
        CHECK(host.wsSend(id, mid, true));
        CHECK(host.wsSend(id, large, true));
        std::string in;
        for (int i = 0; i < 80 && in.size() < 2 + 2 + 4 + 1000 + 10 + 70000; ++i) in += readFor(fd, 100);
        CHECK(in.size() == 4 + 4 + 1000 + 10 + 70000);
        if (in.size() == 4 + 4 + 1000 + 10 + 70000) {
            CHECK((uint8_t)in[0] == 0x81 && in[1] == 2 && in.substr(2, 2) == "hi");
            CHECK((uint8_t)in[4] == 0x82 && (uint8_t)in[5] == 126 && (((uint8_t)in[6] << 8) | (uint8_t)in[7]) == 1000);
            CHECK((uint8_t)in[1008] == 0x82 && (uint8_t)in[1009] == 127 && in.compare(1018, 70000, large) == 0);
        }
        CHECK(host.wsBacklog(id) == 0);
        // An unmasked client frame is a protocol error: the server closes.
        std::string bad = maskedFrame(0x1, "x", false);
        (void)!write(fd, bad.data(), bad.size());
        std::string closing = readFor(fd, 1500, "\x88");
        CHECK(!closing.empty() && (uint8_t)closing[0] == 0x88);
        close(fd);
        for (int i = 0; i < 60; ++i) { { std::lock_guard<std::mutex> l(mu); if (!closed.empty()) break; } std::this_thread::sleep_for(std::chrono::milliseconds(25)); }
        { std::lock_guard<std::mutex> l(mu); CHECK(closed.size() == 1); }
        CHECK(host.wsClientCount() == 0);
        CHECK(!host.wsSend(id, "gone", true));
        // A normal close frame from the client ends the session politely.
        fd = upgrade("/ws/play?token=s3cret", origin);
        readFor(fd, 1500, "\r\n\r\n");
        std::string closeFrame = maskedFrame(0x8, "");
        (void)!write(fd, closeFrame.data(), closeFrame.size());
        CHECK(!readFor(fd, 1500, "\x88").empty());
        close(fd);

        // A server-requested resync closes the socket using an ordinary
        // Close frame, even for a page that doesn't know the replay protocol.
        size_t previousOpened;
        { std::lock_guard<std::mutex> l(mu); previousOpened = opened.size(); }
        fd = upgrade("/ws/play?token=s3cret", origin);
        readFor(fd, 1500, "\r\n\r\n");
        uint64_t serverClosed = 0;
        for (int i = 0; i < 60 && !serverClosed; ++i) {
            { std::lock_guard<std::mutex> l(mu); if (opened.size() > previousOpened) serverClosed = opened.back(); }
            if (!serverClosed) std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        CHECK(serverClosed != 0);
        CHECK(host.wsSend(serverClosed, "tail", true));
        CHECK(host.wsClose(serverClosed));
        CHECK(!host.wsSend(serverClosed, "too late", true));
        const auto finalMessages = readFor(fd, 1500, std::string("\x88\x00", 2));
        CHECK(finalMessages == std::string("\x82\x04tail\x88\x00", 8));
        close(fd);

        // Input ownership must be revoked as soon as Close is read, even
        // while a slow browser still has a game snapshot queued for output.
        auto closingId = std::make_shared<std::atomic<uint64_t>>(0);
        auto disconnected = std::make_shared<std::atomic<bool>>(false);
        Vision::Host::WebSocketHandler closingHandler;
        closingHandler.onOpen = [&host, closingId](uint64_t id, const std::string&) {
            host.wsSend(id, std::string(8 * 1024 * 1024, 'S'), true);
            *closingId = id;
        };
        closingHandler.onClose = [disconnected](uint64_t) { *disconnected = true; };
        host.setWebSocket("/ws/close-with-backlog", std::move(closingHandler));
        fd = upgrade("/ws/close-with-backlog", origin);
        int window = 1024;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &window, sizeof(window));
        for (int i = 0; i < 50 && !closingId->load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(closingId->load() != 0 && host.wsBacklog(closingId->load()) > 0);
        (void)!write(fd, closeFrame.data(), closeFrame.size());
        for (int i = 0; i < 50 && !disconnected->load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(disconnected->load());
        CHECK(host.wsBacklog(closingId->load()) > 0);
        close(fd);
    }

    host.stop();
    CHECK(!host.running());
    fs::remove_all(root);
    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    puts("vision_host_test: ok");
    return 0;
}
