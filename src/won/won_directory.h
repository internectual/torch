#pragma once
// WON directory service (wonemu.py DirectoryHandler, decode_getdir,
// encode_entity, getdir_response, directory_records). Answers GetDir for the
// paths the Tribes 2 client asks about.
#include "won/won_wire.h"

#include <map>
#include <string>
#include <vector>

namespace won {

struct ServiceEntity {
    std::string name;
    std::string displayName = "0";
    int port = 0;
    std::string address = "127.0.0.1";
};

struct GetDirRequest {
    std::string path;
    uint32_t flags = 0;
    uint32_t entitiesPerReply = 0;
    std::vector<std::string> dataTypes;  // hex
};

struct ServicePorts {
    int directory = 15104, auth = 15105, dbproxy = 15106, irc = 15107, master = 15108;
};

using DirectoryRecords = std::map<std::string, std::vector<ServiceEntity>>;

DirectoryRecords directoryRecords(const ServicePorts& ports, const std::string& address);
GetDirRequest decodeGetDir(const Bytes& payload);
Bytes encodeGetDir(const GetDirRequest& request);
// All reply frames, already framed, for the request.
Bytes getDirResponse(const GetDirRequest& request, const DirectoryRecords& records);

// Directory flag bits.
constexpr uint32_t kDirFlagS = 0x10, kDirFlagName = 0x02000000, kDirFlagAddress = 0x04000000,
                   kDirFlagDisplay = 0x20;

// Client: ask a directory server for `path` and return its entries.
std::vector<ServiceEntity> directoryLookup(const std::string& host, int port, const std::string& path,
                                           int timeoutMs = 5000);

}  // namespace won
