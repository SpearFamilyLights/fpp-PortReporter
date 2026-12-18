#include "CurrentReader.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>

#include "SeqFile.h"

namespace portreporter {

namespace {

const int64_t kConfigRepeatUs = 300LL * 1000 * 1000; // the retained config and files messages are sent again this often
const int64_t kIdlePollUs = 500 * 1000;
const int64_t kFolderScanUs = 1000 * 1000;       // a look at the sequence folder: names and stat only
const int64_t kFolderSettleUs = 3 * 1000 * 1000; // the folder must have been still this long before its list goes out
const int64_t kFolderRetryUs = 60LL * 1000 * 1000;

int clampInt(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

std::string stateSignature(const std::vector<PortState>& st) {
    std::string s;
    for (const PortState& p : st) {
        s += std::to_string(p.port);
        s += p.sensor ? "s;" : "-;";
    }
    return s;
}

} // namespace

CurrentReader::CurrentReader(BoardIO& io, HookSide& hook) :
    io_(io),
    hook_(hook) {
}

CurrentReader::~CurrentReader() {
    requestStop();
    join();
    if (snap_ || muxOurs_) {
        teardown(false); // only when the thread never ran (unit tests)
    }
}

void CurrentReader::applySettings(const ReaderSettings& s) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        pending_ = s;
        dirty_.store(true);
    }
    cv_.notify_all();
}

void CurrentReader::start() {
    if (!thread_.joinable()) {
        thread_ = std::thread([this] { threadMain(); });
    }
}

void CurrentReader::requestStop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_.store(true);
    }
    cv_.notify_all();
}

void CurrentReader::join() {
    if (thread_.joinable()) {
        thread_.join();
    }
}

void CurrentReader::threadMain() {
    io_.onReaderThread();
    while (!stop_.load()) {
        int64_t wait = kIdlePollUs;
        try {
            wait = step() - io_.nowUs();
        } catch (const std::exception& e) {
            // nothing in here may take fppd down
            io_.log(0, std::string("reader pass failed: ") + e.what());
            wait = 1000 * 1000;
        } catch (...) {
            io_.log(0, "reader pass failed");
            wait = 1000 * 1000;
        }
        if (wait > 0) {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait_for(lk, std::chrono::microseconds(wait), [this] { return stop_.load() || dirty_.load(); });
        }
    }
    try {
        teardown(false);
    } catch (...) {
    }
    finished_.store(true);
}

std::string CurrentReader::topic(const char* leaf) const {
    return set_.prefix + "/" + set_.board + "/" + leaf;
}

void CurrentReader::takeSettings(int64_t now) {
    ReaderSettings s;
    {
        std::lock_guard<std::mutex> lk(mu_);
        s = pending_;
        dirty_.store(false);
    }
    s.windowMs = clampInt(s.windowMs, 250, 10000);
    s.sampleMs = clampInt(s.sampleMs, 20, 1000);
    if (s == set_ && (active_ || !s.enabled)) {
        return;
    }

    bool want = s.enabled && validBoardId(s.board) && validTopicPrefix(s.prefix);
    bool moved = s.board != set_.board || s.prefix != set_.prefix;
    if (active_ && (!want || moved)) {
        teardown(true); // uses the old board id and prefix
        active_ = false;
    }
    if (s.enabled && !want) {
        io_.log(1, validBoardId(s.board) ? "not reporting: the topic prefix is not valid"
                                         : "not reporting: set the board id (lower case letters, digits, hyphens) on the plugin page");
    }
    set_ = s;
    if (!want) {
        return;
    }
    if (!active_) {
        active_ = true;
        windowStartUs_ = now;
        windowEndUs_ = now + (int64_t)set_.windowMs * 1000;
        due_ = now;
        wasConnected_ = false;
        testMax_ = 0;
        readUsSum_ = 0;
        reads_ = 0;
        resetFiles();
        folderScanDue_ = now;
    }
    needConfigure_ = true; // also refreshes the config message after a window or sample change
}

// Hands the current-sensor mux back to FPP if this plugin has it. Not while
// FPP's pixel count test runs: that test drives the mux itself and hands it
// back when it ends, and a release from here would move the mux under it.
void CurrentReader::handBackMux() {
    if (muxOurs_ && io_.testMode() != 3) {
        io_.lockGroup(-1);
    }
    muxOurs_ = false;
    lockHeld_ = false;
}

void CurrentReader::teardown(bool clearRetained) {
    handBackMux();
    Snapshot* old = hook_.swap(nullptr);
    delete old;
    snap_ = nullptr;
    scanned_ = 0;
    sf_.clear();
    resetSeqWindow();
    ports_.clear();
    acc_.clear();
    sig_.clear();
    stateSig_.clear();
    cfg_.clear();
    cfgJson_.clear();
    emptyRetries_ = 0;
    readFails_ = 0;
    resetFiles();
    if (clearRetained && validBoardId(set_.board) && validTopicPrefix(set_.prefix) && io_.connected()) {
        io_.publish(topic("config"), "", true, 1); // an empty retained message removes the old one
        io_.publish(topic("files"), "", true, 1);
    }
}

void CurrentReader::resetFiles() {
    folder_.reset();
    haveFolder_ = false;
    folderDirty_ = false;
    folderScanDue_ = 0;
    folderChangedUs_ = 0;
    filesJson_.clear();
    filesDue_ = false;
    lastFilesUs_ = 0;
}

// The list of the box's own sequence files. Little work per pass, so a pass
// is never held up: a look at the folder (names and stat) once a second, and
// the 32 header bytes of at most one file. The list goes out once the folder
// has been still for kFolderSettleUs and every header is read, so a file that
// is still being written is not announced.
void CurrentReader::filesStep(int64_t now) {
    if (now >= folderScanDue_) {
        folderScanDue_ = now + kFolderScanUs;
        SeqFolderWhere w;
        if (!io_.seqFolder(w) || w.dir.empty()) {
            haveFolder_ = false;
            return;
        }
        bool changed = folder_.scan(w) || !haveFolder_;
        if (!folder_.opened()) {
            // The folder is not there or cannot be read (media not mounted?).
            // That is not "no files": say nothing, the list that last went
            // out stays, and the next look starts over.
            haveFolder_ = false;
            folderDirty_ = false;
            return;
        }
        haveFolder_ = true;
        if (changed) {
            folderChangedUs_ = now;
            folderDirty_ = true;
            return;
        }
    }
    if (!haveFolder_ || !folderDirty_ || now - folderChangedUs_ < kFolderSettleUs) {
        return;
    }
    if (folder_.readNext()) {
        return;
    }
    folderDirty_ = false;
    FilesMsg m;
    folder_.fill(m);
    std::string j = filesJson(m);
    if (j != filesJson_) {
        filesJson_ = j;
        filesDue_ = true;
        io_.log(2, "sequence folder: " + std::to_string(m.files.size()) + " file(s) listed, " + std::to_string(j.size()) + " bytes");
        if (io_.connected()) {
            publishFiles(now); // at once; if it fails, the next window tries again
        }
    }
}

void CurrentReader::publishFiles(int64_t now) {
    if (filesJson_.empty()) {
        return;
    }
    if (io_.publish(topic("files"), filesJson_, true, 1)) {
        filesDue_ = false;
        lastFilesUs_ = now;
    }
}

void CurrentReader::configure() {
    needConfigure_ = false;
    windowsSinceConfigure_ = 0;

    // the stamp first: a change that lands while we read is then seen next window
    uint64_t stamp = io_.stringsStamp();
    StringsFile f;
    bool haveFile = io_.loadStrings(f);
    if (!haveFile && !ports_.empty()) {
        // The file is there and could not be read: most likely caught in the
        // middle of a save. Keep reporting the ports as they are and look
        // again (closeWindow: at the next window, later every 30), and do not
        // tell the collector for a moment that the box has no ports.
        if (readFails_++ == 0) {
            io_.log(1, "could not read the string config; keeping the ports as they are and trying again");
        }
        stamp_ = stamp;
        return;
    }
    readFails_ = 0;
    std::vector<SlotInfo> sl;
    io_.slots(sl);
    io_.portStates(states_);
    // That was a sensor pass of FPP's own, which moves FPP's count toward the
    // stale fourth pass: change group before the next read (see closeWindow).
    if (groups_ > 1) {
        readsThisLock_ = kReadsPerLock;
    }
    int groups = io_.groupCount();
    if (groups < 1) {
        groups = 1;
    }

    // A port is reported when it has pixels, FPP's monitor knows it, and it
    // has a current sensor.
    std::vector<PortCfg> chosen;
    if (haveFile) {
        for (const PortCfg& pc : f.ports) {
            bool hasSlot = false;
            for (const SlotInfo& s : sl) {
                hasSlot = hasSlot || (s.slot == pc.port - 1);
            }
            bool hasSensor = false;
            for (const PortState& st : states_) {
                hasSensor = hasSensor || (st.port == pc.port && st.sensor);
            }
            if (hasSlot && hasSensor) {
                chosen.push_back(pc);
            }
        }
    }
    std::vector<std::string> notes;
    std::shared_ptr<const PortMap> map = PortMap::build(chosen, io_.maxChannels(), &notes);

    std::vector<RPort> rp;
    std::string sig = map->hash() + "/" + std::to_string(groups) + "/" + std::to_string(sl.size());
    for (const MappedPort& mp : map->ports()) {
        RPort r;
        r.port = mp.port;
        for (size_t i = 0; i < sl.size(); i++) {
            if (sl[i].slot == mp.port - 1) {
                r.valIdx = i;
                r.group = sl[i].group;
                break;
            }
        }
        for (const PortState& st : states_) {
            if (st.port == mp.port) {
                r.on = st.on;
                r.ok = st.ok;
            }
        }
        sig += ";" + std::to_string(r.port) + ":" + std::to_string(r.valIdx) + ":" + std::to_string(r.group);
        rp.push_back(r);
    }
    stateSig_ = stateSignature(states_);
    stamp_ = stamp;
    slotCount_ = sl.size();

    if (sig != sig_) {
        handBackMux();
        curGroup_ = 0;
        readsThisLock_ = 0;

        Snapshot* next = rp.empty() ? nullptr : new Snapshot(map);
        Snapshot* old = hook_.swap(next);
        delete old;
        snap_ = next;
        ports_ = rp;
        acc_.assign(rp.size(), Acc());
        rgb_.assign(rp.size() * PortMap::PER_PORT + 1, 0);
        groups_ = groups;
        sig_ = sig;
        framesAtStart_ = 0;
        scanned_ = 0;
        sf_.assign((size_t)groups, std::vector<uint32_t>());
        resetSeqWindow();
        winBroken_ = true; // this window straddles two string configs
        warnedSlots_ = false;

        for (const std::string& n : notes) {
            io_.log(1, n);
        }
        io_.log(2, "reporting " + std::to_string(rp.size()) + " ports as " + set_.board + ", " +
                       std::to_string(groups) + " sensor group(s), " + std::to_string(map->channelsPerFrame()) +
                       " channels summed per frame, config " + map->hash());
        if (f.procs > 0) {
            io_.log(1, std::to_string(f.procs) + " output processor(s) are active: they change channel data after this plugin sees it, so r/g/b/mx may not match the wire");
        }
    } else {
        for (size_t i = 0; i < ports_.size() && i < rp.size(); i++) {
            ports_[i].on = rp[i].on;
            ports_[i].ok = rp[i].ok;
        }
    }
    emptyRetries_ = ports_.empty() ? emptyRetries_ + 1 : 0;

    ConfigMsg c;
    c.cfg = map->hash();
    c.fpp = io_.fppVersion();
    c.cape = f.cape;
    c.groups = groups;
    c.winMs = set_.windowMs;
    c.sampleMs = set_.sampleMs;
    c.procs = f.procs;
    for (size_t i = 0; i < map->ports().size(); i++) {
        const MappedPort& mp = map->ports()[i];
        ConfigPort cp;
        cp.port = mp.port;
        cp.px = mp.px;
        cp.nul = mp.nul;
        if (groups > 1 && i < rp.size() && rp[i].group >= 0) {
            cp.group = rp[i].group;
        }
        c.ports.push_back(cp);
    }
    std::string j = configJson(c);
    if (j != cfgJson_) {
        cfgJson_ = j;
        configDue_ = true;
    }
    cfg_ = c.cfg;
}

void CurrentReader::sample() {
    if (groups_ > 1 && (!lockHeld_ || readsThisLock_ >= kReadsPerLock)) {
        if (lockHeld_) {
            curGroup_ = (curGroup_ + 1) % groups_;
        } else {
            // Taking the mux, not moving on. FPP starts its count of passes
            // again only when the group really changes, and the mux may be on
            // this group already: go by way of the next group, so the count
            // is at zero whatever FPP did before.
            io_.lockGroup((curGroup_ + 1) % groups_);
        }
        io_.lockGroup(curGroup_); // FPP switches the mux, waits for it to settle and reads once
        lockHeld_ = true;
        muxOurs_ = true;
        readsThisLock_ = 0;
    }

    int64_t t0 = io_.nowUs();
    io_.readCurrents(vals_);
    int64_t t1 = io_.nowUs();
    int64_t took = t1 - t0;
    readUsSum_ += took;
    reads_++;
    emaReadUs_ = emaReadUs_ ? (emaReadUs_ * 7 + took) / 8 : took;
    readsThisLock_++;

    if (vals_.size() != slotCount_) {
        if (!warnedSlots_) {
            io_.log(1, "sensor read returned " + std::to_string(vals_.size()) + " values for " + std::to_string(slotCount_) + " ports; reading the port layout again");
            warnedSlots_ = true;
        }
        needConfigure_ = true;
        return;
    }

    FrameTag tag;
    bool paired = snap_ && snap_->ring.wireAt((t0 + t1) / 2, rgb_.data(), nullptr, &tag);
    if (paired) {
        noteTag(tag);
        size_t g = groups_ > 1 ? (size_t)curGroup_ : 0;
        if (g < sf_.size()) {
            sf_[g].push_back(tag.frame);
        }
    }
    for (size_t i = 0; i < ports_.size(); i++) {
        const RPort& p = ports_[i];
        if (groups_ > 1 && p.group != curGroup_) {
            continue; // not on the mux right now
        }
        float ma = vals_[p.valIdx];
        if (!std::isfinite(ma)) {
            continue;
        }
        Acc& a = acc_[i];
        a.n++;
        a.ma += ma;
        if (paired) {
            a.np++;
            a.maP += ma;
            const uint32_t* v = &rgb_[i * PortMap::PER_PORT];
            a.r += v[0];
            a.g += v[1];
            a.b += v[2];
            a.mx += v[3];
        }
    }
}

void CurrentReader::noteTag(const FrameTag& t) {
    winFlags_ |= t.flags;
    if (t.run == 0) {
        winBroken_ = true;
    } else if (winRun_ == 0) {
        winRun_ = t.run;
    } else if (t.run != winRun_) {
        winBroken_ = true;
    }
}

// Looks at every frame handed over since the last call. The ring keeps the
// last 15 readable, so this has to run more often than that many frames take.
void CurrentReader::scanFrames(uint64_t upTo) {
    if (!snap_ || upTo <= scanned_) {
        return;
    }
    const uint64_t keep = FrameRing::SLOTS - 1;
    if (upTo - scanned_ > keep) {
        winBroken_ = true; // frames went by unseen
        winHanded_ = true;
        scanned_ = upTo - keep;
    }
    for (; scanned_ < upTo; scanned_++) {
        FrameTag t;
        if (!snap_->ring.tagAt(scanned_, &t)) {
            winBroken_ = true;
            winHanded_ = true;
            continue;
        }
        noteTag(t);
        if (!winHanded_) {
            winHanded_ = true;
            winF0_ = t.frame;
        }
        winF1_ = t.frame;
    }
}

void CurrentReader::resetSeqWindow() {
    winHanded_ = false;
    winBroken_ = false;
    winRun_ = 0;
    winF0_ = 0;
    winF1_ = 0;
    winFlags_ = 0;
    for (std::vector<uint32_t>& g : sf_) {
        g.clear();
    }
}

// The render id of the file behind run_. Called once per run, when the first
// window that can carry "fseq" closes: a second or two after the start, on
// this thread, never from the frame hook. The only file access is the 32
// header bytes of the box's own copy.
std::string CurrentReader::readRunId() {
    // Only for a name that goes out exactly as FPP has it: one file in the
    // box's sequence folder.
    if (runName_.empty() || runName_ != run_.name || !plainFileName(run_.name)) {
        return std::string();
    }
    try {
        std::string path = io_.seqFilePath(run_.name);
        uint8_t head[kSeqHeadBytes];
        if (!path.empty() && readSeqFileHead(path, head)) {
            return seqIdFromHead(head, run_.frames, run_.stepMs);
        }
    } catch (...) {
        // no id is a normal answer
    }
    return std::string();
}

void CurrentReader::closeWindow(int64_t now) {
    io_.portStates(states_);
    for (RPort& p : ports_) {
        p.on = -1;
        p.ok = -1;
        for (const PortState& st : states_) {
            if (st.port == p.port) {
                p.on = st.on;
                p.ok = st.ok;
            }
        }
    }
    windowsSinceConfigure_++;
    if (stateSignature(states_) != stateSig_ || io_.stringsStamp() != stamp_) {
        needConfigure_ = true;
    }
    // Nothing to report yet (outputs not up, or no monitored port has pixels):
    // look again every window for the first half minute, then every 30.
    if (ports_.empty() && windowsSinceConfigure_ >= (emptyRetries_ < 30 ? 1 : 30)) {
        needConfigure_ = true;
    }
    // The same pace for a string config that could not be read.
    if (readFails_ > 0 && windowsSinceConfigure_ >= (readFails_ < 30 ? 1 : 30)) {
        needConfigure_ = true;
    }

    WindowMsg m;
    m.seq = seq_++;
    m.tsMs = io_.wallMs();
    m.winMs = (int)((now - windowStartUs_ + 500) / 1000);
    m.cfg = cfg_;
    uint64_t pushed = snap_ ? snap_->ring.pushed() : 0;
    scanFrames(pushed); // up to the same frame "frames" counts to
    m.frames = (uint32_t)(pushed - framesAtStart_);
    framesAtStart_ = pushed;
    m.test = testMax_;
    m.ov = (int)winFlags_;
    if (m.frames > 0 && winHanded_ && !winBroken_ && winRun_ != 0 && testMax_ == 0 && !(winFlags_ & kOvTest)) {
        if (run_.run != winRun_) {
            runName_.clear();
            runId_.clear();
            if (hook_.seqInfo(winRun_, run_)) {
                runName_ = sendableSeqName(run_.name);
                runId_ = readRunId();
            } else {
                run_ = RunInfo(); // that run is over already
            }
        }
        bool ok = !runName_.empty() && run_.stepMs > 0 && winF0_ <= winF1_ && winF1_ < run_.frames;
        for (size_t g = 0; ok && g < sf_.size(); g++) {
            for (uint32_t f : sf_[g]) {
                ok = ok && f <= winF1_;
            }
        }
        if (ok) {
            m.hasSeq = true;
            m.seqName = runName_;
            m.seqId = runId_;
            m.seqFrames = run_.frames;
            m.seqStepMs = run_.stepMs;
            m.f0 = winF0_;
            m.f1 = winF1_;
            m.sf.resize(sf_.size());
            for (size_t g = 0; g < sf_.size(); g++) {
                m.sf[g].reserve(sf_[g].size());
                for (uint32_t f : sf_[g]) {
                    m.sf[g].push_back((int32_t)((int64_t)f - (int64_t)winF0_));
                }
            }
        }
    }
    m.readMs = reads_ ? (double)readUsSum_ / reads_ / 1000.0 : -1;
    m.ports.reserve(ports_.size());
    for (size_t i = 0; i < ports_.size(); i++) {
        const Acc& a = acc_[i];
        PortWindow w;
        w.port = ports_[i].port;
        w.on = ports_[i].on;
        w.ok = ports_[i].ok;
        if (a.np > 0) {
            w.n = a.np;
            w.ma = a.maP / a.np;
            w.rgb = true;
            w.r = (double)a.r / a.np;
            w.g = (double)a.g / a.np;
            w.b = (double)a.b / a.np;
            w.mx = (double)a.mx / a.np;
        } else if (a.n > 0) {
            w.n = a.n; // no frame seen yet: current only
            w.ma = a.ma / a.n;
        }
        m.ports.push_back(w);
    }

    bool conn = io_.connected();
    if (conn && !wasConnected_) {
        configDue_ = true;
        filesDue_ = true;
    }
    wasConnected_ = conn;
    if (conn) {
        if (configDue_ || now - lastConfigUs_ >= kConfigRepeatUs) {
            publishConfig(now);
        }
        if (filesDue_ || now - lastFilesUs_ >= kConfigRepeatUs) {
            publishFiles(now);
        }
        io_.publish(topic("ports"), portsJson(m), false, 0);
    }

    for (Acc& a : acc_) {
        a = Acc();
    }
    resetSeqWindow();
    testMax_ = 0;
    readUsSum_ = 0;
    reads_ = 0;
    // Windows end on a fixed beat. A close that ran late leaves less than a
    // whole window to the next mark: with under half a window left that mark
    // is skipped, so a window is never a sliver with a sample or two in it.
    int64_t windowUs = (int64_t)set_.windowMs * 1000;
    windowStartUs_ = now;
    windowEndUs_ += windowUs;
    if (windowEndUs_ <= now) {
        windowEndUs_ = now + windowUs;
    } else if (windowEndUs_ - now < windowUs / 2) {
        windowEndUs_ += windowUs;
    }
    // portStates() ran a sensor pass of its own, which moves FPP's counter
    // toward the stale fourth pass. Switching group resets it.
    if (groups_ > 1) {
        readsThisLock_ = kReadsPerLock;
    }
}

void CurrentReader::publishConfig(int64_t now) {
    if (cfgJson_.empty()) {
        return;
    }
    if (io_.publish(topic("config"), cfgJson_, true, 1)) {
        configDue_ = false;
        lastConfigUs_ = now;
    }
}

int64_t CurrentReader::step() {
    int64_t now = io_.nowUs();
    if (dirty_.load()) {
        takeSettings(now);
    }
    if (!active_) {
        return now + kIdlePollUs;
    }
    if (needConfigure_) {
        configure();
    }
    // The broker seen away, even for a moment inside a window: the retained
    // messages go out again when it is back (closeWindow).
    if (wasConnected_ && !io_.connected()) {
        wasConnected_ = false;
    }

    if (snap_) {
        scanFrames(snap_->ring.pushed());
    }

    int test = io_.testMode();
    int shown = test > 2 ? 2 : test; // the message knows 0, 1 and 2
    if (shown > testMax_) {
        testMax_ = shown;
    }
    if (test >= 2) {
        // FPP's own output-level test is running: no reads, and the mux goes
        // back to FPP for the length of it, so FPP's own readings (its Port
        // Status page) keep going round every group. Not for the pixel count
        // test, which drives the mux itself (handBackMux).
        handBackMux();
    } else if (!ports_.empty()) {
        sample();
    }

    now = io_.nowUs();
    if (now >= windowEndUs_) {
        closeWindow(now);
        now = io_.nowUs();
    }

    try {
        filesStep(now);
    } catch (...) {
        // The file list must never cost a current sample: leave it for a
        // minute, then look at the folder as if for the first time. The list
        // that last went out stays.
        folder_.reset();
        haveFolder_ = false;
        folderDirty_ = false;
        folderScanDue_ = now + kFolderRetryUs;
    }
    now = io_.nowUs();

    // Never spend more than a quarter of the time inside sensor reads.
    int64_t interval = std::max<int64_t>((int64_t)set_.sampleMs * 1000, 4 * emaReadUs_);
    due_ += interval;
    if (due_ < now + 1000) {
        due_ = now + 1000;
    }
    return due_;
}

} // namespace portreporter
