#pragma once
// The reader thread: samples port currents, pairs each sample with the frame
// that was on the wire, and publishes one message per window.
// No FPP headers here: this file is unit-tested off the board.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "BoardIO.h"
#include "FrameSums.h"
#include "Payload.h"

namespace portreporter {

struct ReaderSettings {
    bool enabled = true;
    std::string board;                   // this box's name for the receiver, such as "roof-north"
    std::string prefix = "portreporter"; // topic prefix
    int windowMs = 1000;
    int sampleMs = 50;

    bool operator==(const ReaderSettings& o) const {
        return enabled == o.enabled && board == o.board && prefix == o.prefix && windowMs == o.windowMs && sampleMs == o.sampleMs;
    }
};

class CurrentReader {
public:
    // With a group locked, the fourth sensor pass after FPP last changed
    // group returns the third pass's values again (MuxSensorSource::update,
    // FPP 10.4). So the reader changes group after three reads, and after
    // every pass it causes itself besides (the port states, once a window).
    // That keeps its own samples fresh. Passes that something else on the box
    // makes meanwhile also count (FPP's Port Status page, when open, asks
    // every second or so): one of ours can then repeat the values of the pass
    // before it, which was at most one sample earlier.
    static constexpr int kReadsPerLock = 3;

    CurrentReader(BoardIO& io, HookSide& hook);
    ~CurrentReader();

    void applySettings(const ReaderSettings& s); // any thread

    void start();
    void requestStop(); // returns at once
    bool finished() const { return finished_.load(); }
    void join();

    // One pass of the loop. Returns when the next pass is due (BoardIO clock).
    // Public for the unit tests; the thread is the only caller on a board.
    int64_t step();
    // What the thread does on its way out. Also for the unit tests.
    void teardown(bool clearRetained);

    size_t portCount() const { return ports_.size(); }

private:
    struct RPort {
        int port = 0;
        size_t valIdx = 0; // index into the sensor read
        int group = 0;
        int on = -1;
        int ok = -1;
    };
    struct Acc {
        uint32_t n = 0; // samples
        double ma = 0;
        uint32_t np = 0; // samples that were paired with a frame
        double maP = 0;
        uint64_t r = 0, g = 0, b = 0, mx = 0;
    };

    void threadMain();
    void takeSettings(int64_t now);
    void configure();
    void handBackMux();
    void sample();
    void scanFrames(uint64_t upTo);
    void noteTag(const FrameTag& t);
    void resetSeqWindow();
    std::string readRunId();
    void closeWindow(int64_t now);
    void publishConfig(int64_t now);
    void filesStep(int64_t now);
    void publishFiles(int64_t now);
    void resetFiles();
    std::string topic(const char* leaf) const;

    BoardIO& io_;
    HookSide& hook_;

    // settings hand-over
    std::mutex mu_;
    std::condition_variable cv_;
    ReaderSettings pending_;
    std::atomic<bool> dirty_{ false };
    std::atomic<bool> stop_{ false };
    std::atomic<bool> finished_{ false };
    std::thread thread_;

    // reader thread only from here on
    ReaderSettings set_;
    bool active_ = false;
    bool needConfigure_ = false;
    int windowsSinceConfigure_ = 0;

    Snapshot* snap_ = nullptr;
    std::vector<RPort> ports_;
    std::vector<Acc> acc_;
    std::string sig_;
    std::string stateSig_;
    std::string cfg_;     // the config hash that goes into every ports message
    std::string cfgJson_; // the config message as last built
    int emptyRetries_ = 0;
    int readFails_ = 0; // times in a row the string config was there but could not be read
    uint64_t stamp_ = 0;
    size_t slotCount_ = 0;

    int groups_ = 1;
    int curGroup_ = 0;
    int readsThisLock_ = 0;
    bool lockHeld_ = false; // the mux is on curGroup_ and we are reading it
    bool muxOurs_ = false;  // we locked the mux and have not handed it back

    int64_t due_ = 0;
    int64_t windowStartUs_ = 0;
    int64_t windowEndUs_ = 0;
    uint32_t seq_ = 1;
    uint64_t framesAtStart_ = 0;
    int testMax_ = 0;
    int64_t readUsSum_ = 0;
    uint32_t reads_ = 0;
    int64_t emaReadUs_ = 0;

    bool wasConnected_ = false;
    bool configDue_ = false;
    int64_t lastConfigUs_ = 0;
    bool warnedSlots_ = false;

    // Which sequence frames this window's numbers come from.
    uint64_t scanned_ = 0;   // ring pushes looked at so far
    bool winHanded_ = false; // a frame was handed over in this window
    bool winBroken_ = false; // not one run, a frame without a position, or a frame the reader missed
    uint32_t winRun_ = 0;
    uint32_t winF0_ = 0, winF1_ = 0;
    uint32_t winFlags_ = 0;
    std::vector<std::vector<uint32_t>> sf_; // per sensor group, the frame each sample was paired with
    RunInfo run_;                           // the run last looked up
    std::string runName_;                   // its name as sent; empty: not fit to send
    std::string runId_;                     // its file's render id, read once; empty: could not be read

    // The box's own sequence files, for the "files" message.
    SeqFolder folder_;
    bool haveFolder_ = false;     // the board said where the folder is
    bool folderDirty_ = false;    // the folder changed since the message text was built
    int64_t folderScanDue_ = 0;
    int64_t folderChangedUs_ = 0; // when a look last found a difference
    std::string filesJson_;
    bool filesDue_ = false;
    int64_t lastFilesUs_ = 0;

    std::vector<float> vals_;
    std::vector<uint32_t> rgb_;
    std::vector<PortState> states_;
};

} // namespace portreporter
