#include "media/PacketPool.h"

namespace sr {

namespace {
void ResetPacket(Packet& p) {
    p.track = kTrackVideo;
    p.flags = 0;
    p.reserved = 0;
    p.ptsUs = 0;
    p.dtsUs = 0;
    p.durationUs = 0;
    p.wallUs = 0;
    p.data.clear();  // keeps capacity
}
}  // namespace

PacketPool& PacketPool::Instance() {
    static PacketPool pool;
    return pool;
}

std::shared_ptr<Packet> PacketPool::Acquire() {
    std::unique_ptr<Packet> obj;
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++acquired_;
        if (!free_.empty()) {
            obj = std::move(free_.back());
            free_.pop_back();
            const size_t cap = obj->data.capacity();
            retainedBytes_ = retainedBytes_ > cap ? retainedBytes_ - cap : 0;
            ++reused_;
        }
    }
    if (!obj) obj = std::make_unique<Packet>();
    ResetPacket(*obj);
    Packet* raw = obj.release();
    return std::shared_ptr<Packet>(raw, [](Packet* p) { PacketPool::Instance().Release(p); });
}

void PacketPool::Release(Packet* p) {
    if (!p) return;
    std::unique_ptr<Packet> obj(p);
    std::lock_guard<std::mutex> lk(mu_);
    ++released_;
    obj->data.clear();  // keeps capacity and releases size
    const size_t cap = obj->data.capacity();
    if (free_.size() < maxPackets_ && retainedBytes_ + cap <= maxRetainedBytes_) {
        retainedBytes_ += cap;
        free_.push_back(std::move(obj));
    } else {
        ++dropped_;
    }
}

void PacketPool::Configure(size_t maxPooledPackets, size_t maxRetainedBytes) {
    std::lock_guard<std::mutex> lk(mu_);
    maxPackets_ = maxPooledPackets;
    maxRetainedBytes_ = maxRetainedBytes;
    while (free_.size() > maxPackets_) {
        const size_t cap = free_.back()->data.capacity();
        retainedBytes_ = retainedBytes_ > cap ? retainedBytes_ - cap : 0;
        free_.pop_back();
    }
    while (retainedBytes_ > maxRetainedBytes_ && !free_.empty()) {
        const size_t cap = free_.back()->data.capacity();
        retainedBytes_ = retainedBytes_ > cap ? retainedBytes_ - cap : 0;
        free_.pop_back();
    }
}

PacketPoolStats PacketPool::Stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    PacketPoolStats s;
    s.acquired = acquired_;
    s.reused = reused_;
    s.released = released_;
    s.dropped = dropped_;
    s.pooled = free_.size();
    s.retainedBytes = retainedBytes_;
    return s;
}

void PacketPool::Clear() {
    std::lock_guard<std::mutex> lk(mu_);
    free_.clear();
    retainedBytes_ = 0;
}

}  // namespace sr
