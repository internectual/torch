#include "vision/snapshot_texture_cache.h"
#include <cassert>
#include <string>

int main() {
    GLS::SnapshotTextureCache cache(12);
    const auto a = cache.findOrStore(1, "red");
    assert(a.stored && !a.clear && a.key);
    const auto b = cache.findOrStore(1, "tan"); // Force a hash collision.
    assert(b.stored && b.key && b.key != a.key);
    const auto hit = cache.findOrStore(1, "red");
    assert(hit.key == a.key && !hit.stored && !hit.clear);
    const auto other = cache.findOrStore(1, "tan");
    assert(other.key == b.key && !other.stored && !other.clear);
    assert(!cache.findOrStore(3, std::string(13, 'x')).key);
    assert(cache.findOrStore(1, "red").key == a.key);
    const auto fresh = cache.findOrStore(2, "yellow!");
    assert(fresh.stored && fresh.clear && fresh.key != a.key && fresh.key != b.key);
    const auto old = cache.findOrStore(1, "red");
    assert(old.stored && !old.clear && old.key != a.key);
    assert(cache.findOrStore(2, "yellow!").key == fresh.key);
    assert(!cache.findOrStore(4, "").key);

    GLS::SnapshotTextureCache lru(12, GLS::SnapshotTextureCache::Policy::EvictOldest);
    const auto warm = lru.findOrStore(1, "warm");
    const auto cold = lru.findOrStore(1, "cold");
    const auto idle = lru.findOrStore(1, "idle");
    assert(lru.findOrStore(1, "warm").key == warm.key);
    const auto new1 = lru.findOrStore(1, "new1");
    assert(new1.stored && !new1.clear && new1.evicted == std::vector<uint32_t>{cold.key});
    assert(lru.findOrStore(1, "warm").key == warm.key);
    const auto bigger = lru.findOrStore(2, "large!!");
    assert(bigger.stored && !bigger.clear);
    assert((bigger.evicted == std::vector<uint32_t>{idle.key, new1.key}));
    assert(lru.findOrStore(1, "warm").key == warm.key);
    assert(!lru.findOrStore(3, std::string(13, 'x')).key);
    assert(lru.findOrStore(2, "large!!").key == bigger.key);
}
