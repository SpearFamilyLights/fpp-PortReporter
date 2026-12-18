#include "FrameSums.h"

#include <chrono>
#include <cstring>
#include <thread>

namespace portreporter {

FrameTag SeqTracker::tag(const SeqLabel& l) {
    FrameTag t;
    t.flags = l.flags;
    if (!l.valid || !l.name || l.nameLen == 0) {
        active_ = false;
        return t;
    }
    if (active_ && l.frame >= last_ && l.frames == frames_ && l.stepMs == step_ &&
        l.nameLen == name_.size() && memcmp(l.name, name_.data(), l.nameLen) == 0) {
        last_ = l.frame;
        t.run = run_;
        t.frame = l.frame;
        return t;
    }
    // A new run. This frame gets no position (see the class comment).
    active_ = false;
    std::unique_lock<std::mutex> lk(mu_, std::try_to_lock);
    if (lk.owns_lock()) {
        if (++run_ == 0) {
            run_ = 1;
        }
        slot_.run = run_;
        slot_.name.assign(l.name, l.nameLen);
        slot_.frames = l.frames;
        slot_.stepMs = l.stepMs;
        name_ = slot_.name;
        frames_ = l.frames;
        step_ = l.stepMs;
        last_ = l.frame;
        active_ = true;
    }
    return t;
}

bool SeqTracker::info(uint32_t run, RunInfo& out) {
    std::lock_guard<std::mutex> lk(mu_);
    if (run == 0 || slot_.run != run) {
        return false;
    }
    out = slot_;
    return true;
}

FrameRing::FrameRing(size_t valuesPerFrame) :
    n_(valuesPerFrame),
    vals_(new std::atomic<uint32_t>[SLOTS * (valuesPerFrame ? valuesPerFrame : 1)]()) {
}

void FrameRing::push(int64_t tUs, const uint32_t* v, const FrameTag& tag) {
    uint64_t h = head_.load(std::memory_order_relaxed);
    Meta& m = meta_[h % SLOTS];
    uint32_t s = m.seq.load(std::memory_order_relaxed);
    // A seqlock write: the count is odd while the slot is being written. The
    // fence is what makes that hold on the boards' ARM processors, which may
    // let another core see the stores below before an earlier store. With it,
    // a reader that has read any value written below finds the odd count (or
    // a later one) when it looks at the count the second time, and throws the
    // slot away. (An x86 processor keeps stores in order by itself, so the
    // unit tests on a PC cannot show the difference.)
    m.seq.store(s + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    m.idx.store(h, std::memory_order_relaxed);
    m.t.store(tUs, std::memory_order_relaxed);
    m.run.store(tag.run, std::memory_order_relaxed);
    m.frame.store(tag.frame, std::memory_order_relaxed);
    m.flags.store(tag.flags, std::memory_order_relaxed);
    std::atomic<uint32_t>* dst = &vals_[(h % SLOTS) * n_];
    for (size_t i = 0; i < n_; i++) {
        dst[i].store(v[i], std::memory_order_relaxed);
    }
    m.seq.store(s + 2, std::memory_order_release);
    head_.store(h + 1, std::memory_order_release);
}

bool FrameRing::read(uint64_t idx, uint32_t* out, int64_t* t, FrameTag* tag) const {
    const Meta& m = meta_[idx % SLOTS];
    uint32_t s1 = m.seq.load(std::memory_order_acquire);
    if (s1 & 1) {
        return false;
    }
    uint64_t i = m.idx.load(std::memory_order_relaxed);
    int64_t tt = m.t.load(std::memory_order_relaxed);
    FrameTag tg;
    tg.run = m.run.load(std::memory_order_relaxed);
    tg.frame = m.frame.load(std::memory_order_relaxed);
    tg.flags = m.flags.load(std::memory_order_relaxed);
    if (out) {
        const std::atomic<uint32_t>* src = &vals_[(idx % SLOTS) * n_];
        for (size_t k = 0; k < n_; k++) {
            out[k] = src[k].load(std::memory_order_relaxed);
        }
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    uint32_t s2 = m.seq.load(std::memory_order_relaxed);
    if (s1 != s2 || i != idx) {
        return false; // overwritten while we read it
    }
    if (t) {
        *t = tt;
    }
    if (tag) {
        *tag = tg;
    }
    return true;
}

bool FrameRing::tagAt(uint64_t idx, FrameTag* tag) const {
    if (idx >= head_.load(std::memory_order_acquire)) {
        return false;
    }
    return read(idx, nullptr, nullptr, tag);
}

bool FrameRing::wireAt(int64_t sampleUs, uint32_t* out, int64_t* frameUs, FrameTag* tag) const {
    uint64_t h = head_.load(std::memory_order_acquire);
    if (h == 0) {
        return false;
    }
    // slot h % SLOTS may be mid-write, so one slot fewer is safe to read
    uint64_t oldest = h > (SLOTS - 1) ? h - (SLOTS - 1) : 0;

    // newest frame whose hook ran at or before the sample
    bool found = false;
    uint64_t k = 0;
    int64_t tk = 0;
    FrameTag tagK;
    for (uint64_t i = h; i-- > oldest;) {
        int64_t t;
        if (!read(i, nullptr, &t, &tagK)) {
            return false;
        }
        if (t <= sampleUs) {
            k = i;
            tk = t;
            found = true;
            break;
        }
    }
    if (!found) {
        return false;
    }

    uint64_t pick = k;
    int64_t tp;
    if (tagK.flags & kOvBridge) {
        // Channel data coming in over the network: FPP runs the hooks on a
        // frame and sends that same frame straight after, so the newest
        // hooked frame is the one on the wire.
    } else if (k > oldest && read(k - 1, nullptr, &tp)) {
        // Frames still arriving: frame k has not been sent yet, k-1 is out.
        int64_t stall = 2 * (tk - tp);
        if (stall < 20000) {
            stall = 20000;
        }
        if (stall > 500000) {
            stall = 500000;
        }
        if (sampleUs - tk < stall) {
            pick = k - 1;
        }
    }
    int64_t t;
    if (!read(pick, out, &t, tag)) {
        return false;
    }
    if (frameUs) {
        *frameUs = t;
    }
    return true;
}

Snapshot* HookSide::swap(Snapshot* next) {
    Snapshot* old = cur_.exchange(next);
    // An even epoch seen after the exchange means no onFrame() that could have
    // loaded the old pointer is still running: one that starts later loads the
    // new one. Both sides use sequentially consistent operations for this.
    while (epoch_.load() & 1) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    return old;
}

} // namespace portreporter
