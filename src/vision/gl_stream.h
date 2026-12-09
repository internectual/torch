#pragma once
// The GL mirror: while a Vision player page is connected, every OpenGL call that
// draws torch's canvas is also serialized (gl_proto.h) and streamed to it. Native
// GL still runs everything, so queries never need the browser, and a page that
// joins late is brought up to date by enumerating the driver's own objects.
// Everything here runs on the GL thread except addClient/removeClient.
#include <cstdint>
#include <functional>
#include <string>

namespace GLS {

struct Sink {
    // Sends one binary message to a client; false when the client is gone.
    std::function<bool(uint64_t client, const std::string& message)> send;
    // Bytes queued for a client and not yet on the wire.
    std::function<size_t(uint64_t client)> backlog;
    // Ask an opted-in viewer to reconnect when rebuilding is cheaper than
    // keeping more skipped resource updates in memory.
    std::function<void(uint64_t client)> resync;
};

struct Stats {
    uint64_t packets = 0, bytes = 0, resourceOnly = 0, snapshots = 0, droppedFrames = 0;
    uint64_t lastFrameBytes = 0;
    double bytesPerSecond = 0, framesPerSecond = 0;
    size_t clients = 0;
};

class Stream {
public:
    static Stream& get();
    void setSink(Sink sink);
    // Any thread.
    void addClient(uint64_t id, uint8_t snapshotTextureMode = 0);
    void removeClient(uint64_t id);
    // Cumulative binary packets replayed, zero opts in on a fresh socket.
    void acknowledge(uint64_t id, uint64_t packets);
    size_t clientCount() const;
    // GL thread only. Unlike the client count, this reflects clients adopted
    // at the frame boundary, not mid-frame joins or disconnects.
    bool recordingFrame() const;
    Stats stats() const;
    // The page's size request (CSS pixels); informational for now.
    // GL thread, from Platform::swapBuffers around the dev panel:
    //   frameEnd: the canvas is complete (presentFbo holds it, 0 = the window itself).
    //   frameStart: the buffer swap is done; dispatch the packet and start the next.
    void frameEnd(unsigned presentFbo, int width, int height);
    void frameStart();
    // The JSON "hello" a client receives first (mission-independent facts).
    void setHello(const std::string& json);

private:
    Stream() = default;
};

} // namespace GLS
