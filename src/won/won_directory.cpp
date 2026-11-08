#include "won/won_directory.h"

#include <arpa/inet.h>

namespace won {

DirectoryRecords directoryRecords(const ServicePorts& ports, const std::string& address) {
    auto svc = [&](const char* name, int port) {
        ServiceEntity e;
        e.name = name;
        e.port = port;
        e.address = address;
        return e;
    };
    return {{"/TitanServers/Auth", {svc("AuthServer", ports.auth)}},
            {"/TitanServers/DBProxy", {svc("DBProxyServer", ports.dbproxy)}},
            {"/Tribes2", {svc("IRCServer", ports.irc), svc("MasterServer", ports.master)}}};
}

GetDirRequest decodeGetDir(const Bytes& payload) {
    Reader r(payload);
    const uint32_t header = r.u8(), service = r.u16(), message = r.u16();
    if (header != 5 || service != 2 || message != 103) throw WonError("Unhandled message header/service/type");
    GetDirRequest q;
    q.flags = r.u32();
    q.entitiesPerReply = r.u16();
    q.path = r.wide();
    const uint32_t n = r.u16();
    for (uint32_t i = 0; i < n; ++i) q.dataTypes.push_back(hexEncode(r.take(r.u8())));
    if (!r.atEnd()) throw WonError("Trailing bytes after GetDir");
    return q;
}

Bytes encodeGetDir(const GetDirRequest& q) {
    Bytes b;
    put8(b, 5);
    putLE16(b, 2);
    putLE16(b, 103);
    putLE32(b, q.flags);
    putLE16(b, q.entitiesPerReply);
    putWide(b, q.path);
    putLE16(b, (uint32_t)q.dataTypes.size());
    for (const std::string& t : q.dataTypes) {
        Bytes raw = hexDecode(t);
        put8(b, (uint32_t)raw.size());
        putBytes(b, raw);
    }
    return b;
}

static Bytes encodeEntity(const ServiceEntity& e, uint32_t flags) {
    Bytes d;
    if (flags & kDirFlagS) d.push_back('S');
    if (flags & kDirFlagName) putWide(d, e.name);
    if (flags & kDirFlagAddress) {
        in_addr a{};
        if (inet_pton(AF_INET, e.address.c_str(), &a) != 1) throw WonError("bad directory address " + e.address);
        d.push_back(6);
        putBE16(d, (uint32_t)e.port);
        const uint8_t* ip = (const uint8_t*)&a;
        d.insert(d.end(), ip, ip + 4);
    }
    if (flags & kDirFlagDisplay) putWide(d, e.displayName);
    return d;
}

Bytes getDirResponse(const GetDirRequest& req, const DirectoryRecords& records) {
    auto it = records.find(req.path);
    if (it == records.end()) {
        Bytes b;
        put8(b, 5);
        putLE16(b, 2);
        putLE16(b, 3);
        putLE16(b, 0xffff);  // status -1
        return frame(b);
    }
    const std::vector<ServiceEntity>& entries = it->second;
    const uint32_t flags = 0x2 | (req.flags & (kDirFlagS | kDirFlagName | kDirFlagAddress | kDirFlagDisplay));
    const size_t limit = req.entitiesPerReply ? req.entitiesPerReply : std::max<size_t>(1, entries.size());
    std::vector<std::vector<ServiceEntity>> batches;
    for (size_t i = 0; i < entries.size(); i += limit)
        batches.emplace_back(entries.begin() + i, entries.begin() + std::min(entries.size(), i + limit));
    if (batches.empty()) batches.emplace_back();
    Bytes out;
    for (size_t i = 0; i < batches.size(); ++i) {
        if (i > 127) throw WonError("Too many directory reply fragments");
        Bytes b;
        put8(b, 5);
        putLE16(b, 2);
        putLE16(b, 3);
        putLE16(b, 0);  // status 0
        put8(b, (uint32_t)(i | (i == batches.size() - 1 ? 0x80 : 0)));
        putLE32(b, flags);
        putLE16(b, (uint32_t)batches[i].size());
        for (const ServiceEntity& e : batches[i]) putBytes(b, encodeEntity(e, flags));
        putBytes(out, frame(b));
    }
    return out;
}

std::vector<ServiceEntity> directoryLookup(const std::string& host, int port, const std::string& path,
                                           int timeoutMs) {
    FrameSocket s = FrameSocket::connectTo(host, port, timeoutMs);
    GetDirRequest q;
    q.path = path;
    q.flags = kDirFlagS | kDirFlagName | kDirFlagAddress | kDirFlagDisplay;
    s.sendFrame(encodeGetDir(q));
    std::vector<ServiceEntity> entries;
    for (;;) {
        Bytes payload;
        if (!s.recvFrame(payload)) throw WonError("directory closed the connection");
        Reader r(payload);
        if (r.u8() != 5 || r.u16() != 2 || r.u16() != 3) throw WonError("unexpected directory reply");
        const int16_t status = (int16_t)r.u16();
        if (status != 0) throw WonError("directory status " + std::to_string(status));
        const uint32_t seq = r.u8();
        const uint32_t flags = r.u32();
        const uint32_t count = r.u16();
        for (uint32_t i = 0; i < count; ++i) {
            ServiceEntity e;
            if (flags & kDirFlagS) r.u8();
            if (flags & kDirFlagName) e.name = r.wide();
            if (flags & kDirFlagAddress) {
                const uint32_t len = r.u8();
                Bytes a = r.take(len);
                if (len != 6) throw WonError("unsupported directory address");
                e.port = (a[0] << 8) | a[1];
                char buf[INET_ADDRSTRLEN];
                inet_ntop(AF_INET, &a[2], buf, sizeof buf);
                e.address = buf;
            }
            if (flags & kDirFlagDisplay) e.displayName = r.wide();
            entries.push_back(e);
        }
        if (seq & 0x80) break;
    }
    return entries;
}

}  // namespace won
