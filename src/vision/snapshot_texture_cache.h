#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <string>
#include <unordered_map>
#include <vector>

namespace GLS {

// Temporary byte dictionary for a single Vision snapshot. Texture objects
// remain separate on both renderers; this only reuses their upload payloads.
class SnapshotTextureCache {
public:
    enum class Policy { Clear, EvictOldest };

    struct Result {
        uint32_t key = 0; // zero: send the regular inline payload
        bool stored = false;
        bool clear = false;
        std::vector<uint32_t> evicted;
    };

    explicit SnapshotTextureCache(size_t budget = 32u << 20, Policy policy = Policy::Clear)
        : budget(budget), policy(policy) {}

    SnapshotTextureCache(const SnapshotTextureCache&) = delete;
    SnapshotTextureCache& operator=(const SnapshotTextureCache&) = delete;

    // The digest is an index, never proof of equality. Exact comparison also
    // makes a collision benign: both colliding payloads get distinct keys.
    Result findOrStore(uint32_t digest, const std::string& pixels) {
        if (pixels.empty() || pixels.size() > budget) return {};
        const auto hits = index.equal_range(digest);
        for (auto i = hits.first; i != hits.second; ++i) {
            const auto hit = i->second;
            if (hit->bytes != pixels) continue;
            if (policy == Policy::EvictOldest) entries.splice(entries.begin(), entries, hit);
            return {hit->key, false, false, {}};
        }

        Result result{next++, true, false, {}};
        if (pixels.size() > budget - used && policy == Policy::Clear) {
            index.clear();
            entries.clear();
            used = 0;
            result.clear = true;
        } else {
            while (pixels.size() > budget - used) {
                const auto oldest = std::prev(entries.end());
                used -= oldest->bytes.size();
                result.evicted.push_back(oldest->key);
                const auto candidates = index.equal_range(oldest->digest);
                for (auto i = candidates.first; i != candidates.second; ++i) {
                    if (i->second != oldest) continue;
                    index.erase(i);
                    break;
                }
                entries.pop_back();
            }
        }
        used += pixels.size();
        entries.push_front({digest, result.key, pixels});
        index.emplace(digest, entries.begin());
        return result;
    }

private:
    struct Entry { uint32_t digest, key; std::string bytes; };
    size_t budget, used = 0;
    Policy policy;
    uint32_t next = 1;
    std::list<Entry> entries;
    std::unordered_multimap<uint32_t, std::list<Entry>::iterator> index;
};
}
