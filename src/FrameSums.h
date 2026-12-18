#pragma once
// The output-thread side: per-frame sums into a small lock-free ring, and the
// lookup the reader thread uses to pair a current sample with a frame.
// No FPP headers here: this file is unit-tested off the board.

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "PortMap.h"

namespace portreporter {

// What else FPP had put into a frame's data besides the sequence (FrameTag::flags,
// and "ov" in the ports message).
constexpr uint32_t kOvEffect = 1;  // an FPP effect was running
constexpr uint32_t kOvOverlay = 2; // a pixel overlay model was active
constexpr uint32_t kOvBridge = 4;  // channel data was coming in over the network
constexpr uint32_t kOvTest = 8;    // FPP's channel tester was on

// Where a frame came from, kept with its sums.
struct FrameTag {
    uint32_t run = 0;   // 0: no sequence position is known for this frame
    uint32_t frame = 0; // 0-based index into the sequence file, when run is not 0
    uint32_t flags = 0; // kOv* bits
};

// What FPP says about the frame it is handing over. Filled in by the plugin
// file on the output thread; name points at storage that lives for the call.
struct SeqLabel {
    bool valid = false; // a sequence is playing and this frame's position in it is known
    const char* name = nullptr;
    size_t nameLen = 0;
    uint32_t frame = 0;  // 0-based index of this frame in the file
    uint32_t frames = 0; // frames in the file
    uint32_t stepMs = 0;
    uint32_t flags = 0; // kOv* bits; valid or not
};

// One unbroken stretch of one sequence file.
struct RunInfo {
    uint32_t run = 0;
    std::string name; // as FPP names the file
    uint32_t frames = 0;
    uint32_t stepMs = 0;
};

// Turns FPP's per-frame label into a run number and a frame index.
//
// A run ends when no sequence is playing, when the file (its name, length or
// step) changes, and when the position goes back. So inside a run the frame
// index never goes down: it stands still for a repeated frame and jumps
// forward over skipped ones.
//
// The first frame of a run gets no position. FPP's label is read after the
// frame's data, so across a start or a change of file the data can be one
// frame older than the label says. From the second frame on they agree.
class SeqTracker {
public:
    // The thread that hands frames over. Never waits: the one lock is tried,
    // when a run starts, and the run starts a frame later if the reader holds
    // it.
    FrameTag tag(const SeqLabel& l);

    // Any thread. False when that run is no longer the newest one.
    bool info(uint32_t run, RunInfo& out);

private:
    // the thread that hands frames over, only
    bool active_ = false;
    uint32_t run_ = 0; // the newest run's number; never 0 once there has been one
    uint32_t last_ = 0;
    uint32_t frames_ = 0;
    uint32_t step_ = 0;
    std::string name_;

    std::mutex mu_;
    RunInfo slot_; // the newest run; under mu_
};

// One writer at a time, any number of readers. The writer is whichever thread
// FPP hands frames over on: its output thread, or another one when FPP sends
// a blank frame itself, and FPP never runs two hand-overs at once. A reader
// never blocks the writer: each slot is a seqlock and a torn read is thrown
// away.
class FrameRing {
public:
    static constexpr uint64_t SLOTS = 16;

    explicit FrameRing(size_t valuesPerFrame);

    // The one writer only. tUs is when FPP handed the frame to the plugins.
    void push(int64_t tUs, const uint32_t* v, const FrameTag& tag = FrameTag());

    // The frame that was on the wire at sampleUs.
    //
    // FPP's output loop sends frame k-1, reads frame k, runs the plugin hooks
    // on frame k, then sleeps. So while frames keep coming, the wire carries
    // the frame before the newest hook. If the hooks have stopped (output
    // idle) the newest frame is the last one sent. With channel data coming
    // in over the network (the frame's kOvBridge flag) the order is another:
    // hooks on frame k, then frame k is sent, so the newest hook is the wire.
    //
    // false: no frame yet, or the sample is older than the ring keeps.
    bool wireAt(int64_t sampleUs, uint32_t* out, int64_t* frameUs = nullptr, FrameTag* tag = nullptr) const;

    // The tag of push number idx (0 is the first push). False if it has not
    // been pushed yet or has been overwritten since.
    bool tagAt(uint64_t idx, FrameTag* tag) const;

    uint64_t pushed() const { return head_.load(std::memory_order_acquire); }

private:
    struct Meta {
        std::atomic<uint32_t> seq{ 0 };
        std::atomic<uint64_t> idx{ 0 };
        std::atomic<int64_t> t{ 0 };
        std::atomic<uint32_t> run{ 0 };
        std::atomic<uint32_t> frame{ 0 };
        std::atomic<uint32_t> flags{ 0 };
    };

    bool read(uint64_t idx, uint32_t* out, int64_t* t, FrameTag* tag = nullptr) const;

    size_t n_;
    std::atomic<uint64_t> head_{ 0 }; // frames pushed so far
    std::array<Meta, SLOTS> meta_;
    std::unique_ptr<std::atomic<uint32_t>[]> vals_;
};

// Everything the hook needs, replaced as a whole when the string config changes.
struct Snapshot {
    std::shared_ptr<const PortMap> map;
    FrameRing ring;
    std::vector<uint32_t> scratch; // written by the output thread only

    explicit Snapshot(std::shared_ptr<const PortMap> m) :
        map(std::move(m)),
        ring(map->values()),
        scratch(map->values() ? map->values() : 1) {}
};

class HookSide {
public:
    // FPP's frame hand-over, once per frame. No I/O and no waiting. It
    // allocates only when a sequence starts (the run's name), and nothing it
    // calls can leave it early: the count below must always come back even.
    void onFrame(const uint8_t* data, int64_t nowUs, const SeqLabel& label = SeqLabel()) {
        epoch_.fetch_add(1);
        Snapshot* s = cur_.load();
        if (s) {
            FrameTag tag;
            tag.flags = label.flags;
            try {
                tag = seq_.tag(label);
            } catch (...) {
                // no memory for a new run's name: this frame has no position
            }
            s->map->sum(data, s->scratch.data());
            s->ring.push(nowUs, s->scratch.data(), tag);
        }
        epoch_.fetch_add(1);
    }

    // Before onFrame: false while nothing is being reported, so the caller
    // can skip working out the label.
    bool active() const { return cur_.load(std::memory_order_relaxed) != nullptr; }

    // Reader thread. Installs next (may be null) and returns the previous
    // snapshot once the output thread can no longer be inside it; the caller
    // then owns it.
    Snapshot* swap(Snapshot* next);

    // Reader thread: the name, length and step of a run seen in a frame's tag.
    bool seqInfo(uint32_t run, RunInfo& out) { return seq_.info(run, out); }

private:
    std::atomic<Snapshot*> cur_{ nullptr };
    std::atomic<uint32_t> epoch_{ 0 }; // odd while onFrame() is running
    SeqTracker seq_;
};

} // namespace portreporter
