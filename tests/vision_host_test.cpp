// Vision host: static files, path safety, map provider, SSE replay and live
// messages. Plain sockets, no engine.
#include "vision/vision_host.h"
#include "vision/vision_json.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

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

    host.stop();
    CHECK(!host.running());
    fs::remove_all(root);
    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    puts("vision_host_test: ok");
    return 0;
}
