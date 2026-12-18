// Reusable pool of Packet objects (with retained std::vector capacities) to avoid per-frame
// heap allocations in the capture -> encode -> sinks path. Packets are handed out as shared_ptr;
// when the last owner releases a packet it returns to the pool instead of freeing its buffer.
#pragma once

#include "media/Packet.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace sr {

struct PacketPoolStats {
    uint64_t acquired = 0;   // total Acquire() calls
    uint64_t reused = 0;     // acquired objects taken from the pool
    uint64_t released = 0;   // objects returned via shared_ptr deleter
    uint64_t dropped = 0;    // released objects destroyed because the pool limits were reached
    size_t pooled = 0;       // objects currently kept for reuse
    size_t retainedBytes = 0;  // sum of vector capacities of pooled objects
};

class PacketPool {
public:
    static PacketPool& Instance();

    // Returns a reset Packet (empty data vector, retained capacity) managed by shared_ptr.
    std::shared_ptr<Packet> Acquire();

    // Limits for retained objects (defaults: 64 packets / 64 MB of retained vector capacity).
    void Configure(size_t maxPooledPackets, size_t maxRetainedBytes);
    PacketPoolStats Stats() const;
    void Clear();

private:
    PacketPool() = default;
    ~PacketPool() = default;
    void Release(Packet* p);

    mutable std::mutex mu_;
    std::vector<std::unique_ptr<Packet>> free_;
    size_t retainedBytes_ = 0;
    size_t maxPackets_ = 64;
    size_t maxRetainedBytes_ = 64ULL * 1024 * 1024;
    uint64_t acquired_ = 0;
    uint64_t reused_ = 0;
    uint64_t released_ = 0;
    uint64_t dropped_ = 0;
};

}  // namespace sr
