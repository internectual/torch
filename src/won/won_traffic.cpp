#include "won/won_traffic.h"

#include "won/hash.h"

#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace won {

void TrafficLog::open(const std::string& path) {
    std::lock_guard<std::mutex> lock(mu_);
    if (file_) { fclose(file_); file_ = nullptr; }
    if (path.empty()) return;
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos && slash > 0) {
        const std::string dir = path.substr(0, slash);
        mkdir(dir.c_str(), 0700);
        chmod(dir.c_str(), 0700);
    }
    struct stat st;
    if (stat(path.c_str(), &st) == 0 && (size_t)st.st_size > kMaxBytes) rename(path.c_str(), (path + ".1").c_str());
    int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0600);
    if (fd < 0) return;
    fchmod(fd, 0600);
    file_ = fdopen(fd, "a");
    if (file_) setvbuf(file_, nullptr, _IOLBF, 0);
}

void TrafficLog::close() {
    std::lock_guard<std::mutex> lock(mu_);
    if (file_) { fclose(file_); file_ = nullptr; }
}

void TrafficLog::event(const std::string& name, Json fields) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!file_) return;
    char stamp[48];
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    tm t;
    gmtime_r(&ts.tv_sec, &t);
    snprintf(stamp, sizeof stamp, "%04d-%02d-%02dT%02d:%02d:%02d.%06ld+00:00", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
             t.tm_hour, t.tm_min, t.tm_sec, ts.tv_nsec / 1000);
    Json record = Json::object();
    record.set("time", stamp);
    record.set("event", name);
    if (fields.isObject())
        for (const auto& m : fields.members()) record.set(m.first, m.second);
    const std::string line = record.dump() + "\n";
    fwrite(line.data(), 1, line.size(), file_);
}

Json frameDigest(const Bytes& data) {
    Json j = Json::object();
    j.set("bytes", (int64_t)data.size());
    j.set("sha256", hexEncode(sha256(data)));
    return j;
}

}  // namespace won
