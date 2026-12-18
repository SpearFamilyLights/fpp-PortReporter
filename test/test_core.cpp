// Unit tests for everything that does not need FPP: the port map, the frame
// ring, the reader's scan and pairing logic (against a fake board) and the
// payload text. Build and run with:  make -C test
//
// The fake board encodes my reading of FPP 10.4's output loop and sensor mux.
// These tests show the plugin is consistent with that reading; they are not a
// substitute for running on a board.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "CurrentReader.h"
#include "FrameSums.h"
#include "Payload.h"
#include "PortMap.h"
#include "SeqFile.h"
#include "SeqFolder.h"

using namespace portreporter;

static int g_fail = 0;
static int g_checks = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        g_checks++;                                                     \
        if (!(cond)) {                                                  \
            g_fail++;                                                   \
            printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);    \
        }                                                               \
    } while (0)

#define CHECK_EQ(a, b)                                                                              \
    do {                                                                                            \
        g_checks++;                                                                                 \
        auto va = (a);                                                                              \
        auto vb = (b);                                                                              \
        if (!(va == vb)) {                                                                          \
            g_fail++;                                                                               \
            printf("  FAIL %s:%d  %s == %s  (%s vs %s)\n", __FILE__, __LINE__, #a, #b,             \
                   std::to_string(va).c_str(), std::to_string(vb).c_str());                         \
        }                                                                                           \
    } while (0)

#define CHECK_NEAR(a, b, tol)                                                                       \
    do {                                                                                            \
        g_checks++;                                                                                 \
        double va = (a);                                                                            \
        double vb = (b);                                                                            \
        if (!(std::fabs(va - vb) <= (tol))) {                                                       \
            g_fail++;                                                                               \
            printf("  FAIL %s:%d  %s ~ %s  (%g vs %g)\n", __FILE__, __LINE__, #a, #b, va, vb);      \
        }                                                                                           \
    } while (0)

// ---------------------------------------------------------------- helpers

static StringCfg str(int start, int px, int brightness = 40, int group = 0, int stride = 3) {
    StringCfg s;
    s.startChannel = start;
    s.pixelCount = px;
    s.brightness = brightness;
    s.groupCount = group;
    s.channelsPerNode = stride;
    return s;
}

static PortCfg port(int n, std::vector<StringCfg> strings) {
    PortCfg p;
    p.port = n;
    p.strings = std::move(strings);
    return p;
}

// The number after "key": inside the object that starts with {"p":<port>,
static bool field(const std::string& json, int portNo, const char* key, double* out) {
    std::string head = "{\"p\":" + std::to_string(portNo) + ",";
    size_t a = json.find(head);
    if (a == std::string::npos) {
        return false;
    }
    size_t end = json.find('}', a);
    std::string k = std::string("\"") + key + "\":";
    size_t f = json.find(k, a);
    if (f == std::string::npos || f > end) {
        return false;
    }
    *out = atof(json.c_str() + f + k.size());
    return true;
}

static bool top(const std::string& json, const char* key, double* out) {
    std::string k = std::string("\"") + key + "\":";
    size_t f = json.find(k);
    if (f == std::string::npos) {
        return false;
    }
    *out = atof(json.c_str() + f + k.size());
    return true;
}

static std::string topStr(const std::string& json, const char* key) {
    std::string k = std::string("\"") + key + "\":\"";
    size_t f = json.find(k);
    if (f == std::string::npos) {
        return "";
    }
    size_t e = json.find('"', f + k.size());
    return json.substr(f + k.size(), e - f - k.size());
}

// The "fseq" object of a ports message, as a reader of the message sees it.
struct SeqSeen {
    bool has = false;
    std::string name;
    std::string id; // empty: not in the message
    long nf = 0, st = 0, f0 = 0, f1 = 0;
    std::vector<std::vector<long>> sf;
};

static SeqSeen seqOf(const std::string& json) {
    SeqSeen r;
    size_t a = json.find("\"fseq\":{");
    if (a == std::string::npos) {
        return r;
    }
    r.has = true;
    std::string o = json.substr(a, json.find("]]}", a) - a + 3);
    r.name = topStr(o, "name");
    r.id = topStr(o, "id");
    double v = 0;
    r.nf = top(o, "nf", &v) ? (long)v : -1;
    r.st = top(o, "st", &v) ? (long)v : -1;
    r.f0 = top(o, "f0", &v) ? (long)v : -1;
    r.f1 = top(o, "f1", &v) ? (long)v : -1;
    size_t p = o.find("\"sf\":[") + 6;
    while (p < o.size() && o[p] == '[') {
        std::vector<long> g;
        p++;
        while (o[p] != ']') {
            char* end = nullptr;
            g.push_back(strtol(o.c_str() + p, &end, 10));
            p = (size_t)(end - o.c_str());
            if (o[p] == ',') {
                p++;
            }
        }
        r.sf.push_back(g);
        p++; // the ]
        if (o[p] == ',') {
            p++;
        }
    }
    return r;
}

// ---------------------------------------------------------------- fake board

struct Pub {
    std::string topic, payload;
    bool retain;
    int qos;
    int64_t at = 0; // the board's clock when it went out
};

class FakeBoard : public BoardIO {
public:
    static constexpr uint32_t CHANNELS = 200000;

    HookSide* hook = nullptr;
    int64_t t = 1000000; // clock, microseconds
    int64_t framePeriodUs = 25000;
    int64_t nextFrameUs = 0; // 0: output idle, no frames
    int64_t frameNo = 0;
    std::function<void(int64_t frame, uint8_t* data)> draw;
    std::vector<uint8_t> data = std::vector<uint8_t>(CHANNELS, 0);

    // what the driver has put on the wire, as FPP's loop does it: on each
    // pass it sends the previous frame, then runs the hooks on the new one
    std::vector<uint8_t> wire = std::vector<uint8_t>(CHANNELS, 0);
    std::vector<uint8_t> pending = std::vector<uint8_t>(CHANNELS, 0);

    StringsFile file;
    uint64_t stamp = 1;
    bool fileOk = true;
    int groups = 1;
    std::vector<SlotInfo> slotList;
    std::vector<PortState> states;
    int locked = -1;
    int test = 0;
    bool conn = true;
    int64_t readCostUs = 2000;
    int64_t lockCostUs = 20000;
    size_t dropValues = 0; // make reads come back short

    // current model: mA = idle * px + kR * (sum of R on the wire for that port)
    //                     + kM * (sum of each pixel's brightest channel)
    double idleMa = 2.0;
    double kR = 0.004;
    double kM = 0.0;
    std::shared_ptr<const PortMap> truth; // maps the wire to per-port sums

    // The sequence FPP says it is playing; an empty name is none. seqPos is
    // the file frame the next output frame carries.
    std::string seqName;
    uint32_t seqFrames = 0;
    uint32_t seqStepMs = 25;
    int64_t seqPos = 0;
    int seqHold = 0;      // repeat the frame this many times
    uint32_t ovFlags = 0; // what else FPP says it mixed in

    // the truth the "fseq" fields are checked against
    struct WireSample {
        int group;
        int64_t frame; // file frame on the wire at the sample, -1: not from a sequence
    };
    int64_t pendingSeq = -1, wireSeq = -1;
    std::vector<WireSample> samples;
    std::vector<size_t> samplesAtPub; // samples taken when each ports message went out

    // The box's sequence folder, for the render id. Empty: this board cannot
    // say where its files are.
    std::string seqDir;
    int seqPathCalls = 0;
    std::string seqFilePath(const std::string& name) override {
        seqPathCalls++;
        return seqDir.empty() ? std::string() : seqDir + "/" + name;
    }

    // The same folder for the "files" message. Empty: this board cannot say,
    // and no such message is sent.
    std::string filesDir;
    std::string hostName;
    bool remote = true;
    bool seqFolder(SeqFolderWhere& out) override {
        if (filesDir.empty()) {
            return false;
        }
        out.dir = filesDir;
        out.host = hostName;
        out.remote = remote;
        return true;
    }

    // FPP's mux as MuxSensorSource (FPP 10.4) runs it. The count of sensor
    // passes starts again only when the group really changes. With a group
    // locked, the pass that brings the count to four gives the values of the
    // pass before it again; with none locked, that pass moves the mux on.
    int muxAt = 0;
    int passCount = 0;
    bool muxLocked = false;
    int staleReads = 0; // reads the reader was given old values for
    std::vector<float> lastVals;
    void wireVals(std::vector<float>& out) {
        std::vector<uint32_t> sums(truth ? truth->values() : 0);
        if (truth) {
            truth->sum(wire.data(), sums.data());
        }
        out.assign(slotList.size(), 0.0f);
        for (size_t i = 0; i < slotList.size(); i++) {
            if (groups > 1 && slotList[i].group != muxAt) {
                out[i] = 0; // FPP gives nothing useful for the other group
                continue;
            }
            int portNo = slotList[i].slot + 1;
            for (size_t p = 0; truth && p < truth->ports().size(); p++) {
                if (truth->ports()[p].port == portNo) {
                    const uint32_t* v = &sums[p * PortMap::PER_PORT];
                    out[i] = (float)(idleMa * truth->ports()[p].px + kR * v[0] + kM * v[3]);
                }
            }
        }
    }
    // One sensor pass, whoever asks for it. False: the values are the old ones.
    bool sensorPass() {
        if (groups < 2) {
            wireVals(lastVals);
            return true;
        }
        if (++passCount == 4) {
            if (muxLocked) {
                return false;
            }
            muxAt = (muxAt + 1) % groups;
            passCount = 0;
        }
        wireVals(lastVals);
        return true;
    }

    std::vector<int> lockCalls;
    int reads = 0;
    int readsSinceLock = 0;
    int maxReadsPerLock = 0;
    std::vector<Pub> pubs;
    std::vector<std::string> logs;

    void advance(int64_t dt) {
        int64_t target = t + dt;
        while (nextFrameUs && nextFrameUs <= target) {
            bool bridge = (ovFlags & kOvBridge) != 0;
            if (!bridge) {
                wire = pending; // the loop sends the previous frame...
                wireSeq = pendingSeq;
            }
            SeqLabel label;
            label.flags = ovFlags;
            if (!seqName.empty() && seqPos >= 0 && seqPos < (int64_t)seqFrames) {
                label.valid = true;
                label.name = seqName.data();
                label.nameLen = seqName.size();
                label.frame = (uint32_t)seqPos;
                label.frames = seqFrames;
                label.stepMs = seqStepMs;
            }
            if (draw) {
                draw(label.valid ? seqPos : frameNo, data.data());
            }
            pending = data;
            pendingSeq = label.valid ? seqPos : -1;
            hook->onFrame(data.data(), nextFrameUs, label); // ...then runs the hooks on the new one
            if (bridge) {
                wire = pending; // with network input FPP runs the hooks, then sends that same frame
                wireSeq = pendingSeq;
            }
            if (label.valid) {
                if (seqHold > 0) {
                    seqHold--;
                } else {
                    seqPos++;
                }
            }
            frameNo++;
            nextFrameUs += framePeriodUs;
        }
        t = target;
    }

    int64_t nowUs() override { return t; }
    int64_t wallMs() override { return 1796850000000LL + t / 1000; }
    uint32_t maxChannels() override { return CHANNELS; }
    bool loadStrings(StringsFile& out) override {
        out = file;
        return fileOk;
    }
    uint64_t stringsStamp() override { return stamp; }
    int groupCount() override { return groups; }
    void slots(std::vector<SlotInfo>& out) override { out = slotList; }
    void lockGroup(int g) override {
        lockCalls.push_back(g);
        locked = g;
        readsSinceLock = 0;
        if (g >= 0 && g < groups) {
            muxLocked = true;
            if (muxAt != g) {
                muxAt = g;
                passCount = 0;
            }
            advance(lockCostUs);
        } else if (muxLocked) {
            muxLocked = false;
            muxAt = (muxAt + 1) % groups;
            passCount = 0;
        }
    }
    void readCurrents(std::vector<float>& out) override {
        reads++;
        readsSinceLock++;
        if (readsSinceLock > maxReadsPerLock) {
            maxReadsPerLock = readsSinceLock;
        }
        advance(readCostUs / 2);
        samples.push_back(WireSample{ groups > 1 ? muxAt : 0, wireSeq });
        if (!sensorPass()) {
            staleReads++;
        }
        out = lastVals;
        if (dropValues && out.size() > dropValues) {
            out.resize(out.size() - dropValues);
        }
        advance(readCostUs - readCostUs / 2);
    }
    // FPP's port status reads the sensors too
    void portStates(std::vector<PortState>& out) override {
        sensorPass();
        out = states;
    }
    int testMode() override { return test; }
    bool connected() override { return conn; }
    bool publish(const std::string& topic, const std::string& payload, bool retain, int qos) override {
        pubs.push_back(Pub{ topic, payload, retain, qos, t });
        if (topic.size() > 6 && topic.compare(topic.size() - 6, 6, "/ports") == 0) {
            samplesAtPub.push_back(samples.size());
        }
        return true;
    }
    std::string fppVersion() override { return "10.4"; }
    void log(int, const std::string& msg) override { logs.push_back(msg); }

    // ---- set-ups
    void addPort(int portNo, int group, std::vector<StringCfg> strings, bool sensor = true) {
        slotList.push_back(SlotInfo{ portNo - 1, group });
        states.push_back(PortState{ portNo, sensor, 1, 1 });
        if (!strings.empty()) {
            file.ports.push_back(port(portNo, std::move(strings)));
        }
        truth = PortMap::build(file.ports, CHANNELS);
    }
    std::vector<Pub> on(const std::string& suffix) const {
        std::vector<Pub> r;
        for (const Pub& p : pubs) {
            if (p.topic.size() >= suffix.size() && p.topic.compare(p.topic.size() - suffix.size(), suffix.size(), suffix) == 0) {
                r.push_back(p);
            }
        }
        return r;
    }
};

static void runFor(FakeBoard& b, CurrentReader& r, int64_t us) {
    int64_t end = b.t + us;
    while (b.t < end) {
        int64_t due = r.step();
        if (due > end) {
            due = end;
        }
        if (due > b.t) {
            b.advance(due - b.t);
        }
    }
}

static void runTo(FakeBoard& b, CurrentReader& r, double sec) {
    int64_t at = (int64_t)(sec * 1000000.0);
    if (at > b.t) {
        runFor(b, r, at - b.t);
    }
}

// The frames that were on the wire at the samples of ports message i, for
// one sensor group, as offsets from f0. ok is false if one was not a
// sequence frame.
static std::vector<long> wireOffsets(const FakeBoard& b, size_t i, int group, long f0, bool* ok) {
    std::vector<long> r;
    size_t from = i ? b.samplesAtPub[i - 1] : 0;
    for (size_t k = from; k < b.samplesAtPub[i]; k++) {
        if (b.samples[k].group != group) {
            continue;
        }
        if (b.samples[k].frame < 0) {
            *ok = false;
        }
        r.push_back((long)b.samples[k].frame - f0);
    }
    return r;
}

static ReaderSettings settings(const std::string& board) {
    ReaderSettings s;
    s.board = board;
    return s;
}

// ---- sequence files, as far as the plugin reads them: the 32-byte header

static std::array<uint8_t, 32> seqHead(uint64_t id, uint32_t frames, uint8_t step, const char* magic = "PSEQ", uint8_t major = 2) {
    std::array<uint8_t, 32> h{};
    memcpy(h.data(), magic, 4);
    h[4] = 32; // channel data offset
    h[6] = 2;  // minor version
    h[7] = major;
    h[8] = 32; // header length
    h[10] = 0xCC; // 48,588 channels
    h[11] = 0xBD;
    for (int i = 0; i < 4; i++) {
        h[14 + i] = (uint8_t)(frames >> (8 * i));
    }
    h[18] = step;
    h[20] = 1; // zstd
    for (int i = 0; i < 8; i++) {
        h[24 + i] = (uint8_t)(id >> (8 * i));
    }
    return h;
}

static bool writeBytes(const std::string& path, const uint8_t* d, size_t n) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        return false;
    }
    bool ok = fwrite(d, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}

static bool writeSeqFile(const std::string& path, uint64_t id, uint32_t frames, uint8_t step, size_t bytes = 96) {
    std::vector<uint8_t> d(bytes < 32 ? 32 : bytes, 0xA5); // something after the header
    std::array<uint8_t, 32> h = seqHead(id, frames, step);
    memcpy(d.data(), h.data(), h.size());
    return writeBytes(path, d.data(), d.size());
}

// A files message without its modification times, which are the test run's own.
static std::string noMt(const std::string& s) {
    std::string o;
    size_t at = 0;
    for (;;) {
        size_t p = s.find(",\"mt\":", at);
        if (p == std::string::npos) {
            break;
        }
        o.append(s, at, p - at);
        at = p + 6;
        while (at < s.size() && s[at] >= '0' && s[at] <= '9') {
            at++;
        }
    }
    o.append(s, at, std::string::npos);
    return o;
}

static bool setMtime(const std::string& path, time_t sec) {
    struct timespec ts[2];
    ts[0].tv_sec = sec;
    ts[0].tv_nsec = 0;
    ts[1] = ts[0];
    return utimensat(AT_FDCWD, path.c_str(), ts, 0) == 0;
}

static bool appendBytes(const std::string& path, size_t n) {
    FILE* f = fopen(path.c_str(), "ab");
    if (!f) {
        return false;
    }
    std::vector<uint8_t> d(n, 0x5A);
    bool ok = fwrite(d.data(), 1, n, f) == n;
    return fclose(f) == 0 && ok;
}

// Empties and removes a folder the tests made (one level, plus empty folders in it).
static void removeAll(const std::string& dir) {
    DIR* d = opendir(dir.c_str());
    if (d) {
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            std::string n = e->d_name;
            if (n != "." && n != "..") {
                std::string p = dir + "/" + n;
                if (unlink(p.c_str()) != 0) {
                    rmdir(p.c_str());
                }
            }
        }
        closedir(d);
    }
    rmdir(dir.c_str());
}

static std::string tempDir() {
    const char* base = getenv("TMPDIR");
    std::string t = std::string(base && *base ? base : "/tmp") + "/portreporter-test-XXXXXX";
    std::vector<char> buf(t.begin(), t.end());
    buf.push_back('\0');
    return mkdtemp(buf.data()) ? std::string(buf.data()) : std::string();
}

// ---------------------------------------------------------------- tests

static void testLut() {
    printf("lut\n");
    std::array<uint8_t, 256> t;
    PortMap::fillLut(40, 1.0, t);
    CHECK_EQ((int)t[0], 0);
    CHECK_EQ((int)t[32], 13);
    CHECK_EQ((int)t[96], 38);
    CHECK_EQ((int)t[128], 51);
    CHECK_EQ((int)t[255], 102);
    PortMap::fillLut(100, 1.0, t);
    for (int x = 0; x < 256; x++) {
        CHECK_EQ((int)t[x], x);
    }
    PortMap::fillLut(100, 2.2, t);
    CHECK_EQ((int)t[255], 255);
    CHECK_EQ((int)t[128], (int)std::round(255.0f * std::pow(128.0f / 255.0f, 2.2f)));
    PortMap::fillLut(250, 1.0, t); // out of range: FPP treats it as 100
    CHECK_EQ((int)t[200], 200);
}

static void testPortMap() {
    printf("port map\n");
    std::vector<uint8_t> d(4000, 0);
    // port 1: two strings, 10 px at channel 0 and 5 px at channel 300, brightness 100
    for (int i = 0; i < 10; i++) {
        d[i * 3] = 10;
        d[i * 3 + 1] = 20;
        d[i * 3 + 2] = 30;
    }
    for (int i = 0; i < 5; i++) {
        d[300 + i * 3] = 1;
        d[300 + i * 3 + 1] = 2;
        d[300 + i * 3 + 2] = 3;
    }
    // port 2: 7 px in groups of 3 at channel 600 -> 3 nodes lighting 3, 3 and 1 pixels
    d[600] = 100;
    d[603] = 50;
    d[606] = 8;
    d[601] = 1;
    d[604] = 1;
    d[607] = 1;
    // port 3: 4 px RGBW at channel 900, white must not be counted
    for (int i = 0; i < 4; i++) {
        d[900 + i * 4] = 5;
        d[900 + i * 4 + 3] = 255;
    }
    // port 4: 6 single channel nodes at 1000
    for (int i = 0; i < 6; i++) {
        d[1000 + i] = 2;
    }
    std::vector<PortCfg> cfg = {
        port(1, { str(0, 10, 100), str(300, 5, 100) }),
        port(2, { str(600, 7, 100, 3) }),
        port(3, { str(900, 4, 100, 0, 4) }),
        port(4, { str(1000, 6, 100, 0, 1) }),
        port(5, { str(0, 0) }),                // no pixels: left out
        port(6, { str(3990, 10, 100) }),       // runs off the end: left out
    };
    std::vector<std::string> notes;
    auto m = PortMap::build(cfg, 4000, &notes);
    CHECK_EQ(m->ports().size(), (size_t)4);
    CHECK_EQ(notes.size(), (size_t)1);
    std::vector<uint32_t> out(m->values());
    m->sum(d.data(), out.data());
    CHECK_EQ(PortMap::PER_PORT, (size_t)4);
    CHECK_EQ(out.size(), (size_t)16);
    auto at = [&](int portIdx, int k) { return out[portIdx * PortMap::PER_PORT + k]; }; // k: 0 r, 1 g, 2 b, 3 mx
    CHECK_EQ(at(0, 0), 10u * 10 + 5 * 1);
    CHECK_EQ(at(0, 1), 10u * 20 + 5 * 2);
    CHECK_EQ(at(0, 2), 10u * 30 + 5 * 3);
    CHECK_EQ(at(0, 3), 10u * 30 + 5 * 3); // blue is the brightest of every pixel
    CHECK_EQ(at(1, 0), 100u * 3 + 50 * 3 + 8 * 1);
    CHECK_EQ(at(1, 1), 1u * 3 + 1 * 3 + 1 * 1);
    CHECK_EQ(at(1, 3), 100u * 3 + 50 * 3 + 8 * 1); // grouped: each node's brightest, times its pixels
    CHECK_EQ(at(2, 0), 4u * 5);
    CHECK_EQ(at(2, 1), 0u);
    CHECK_EQ(at(2, 3), 4u * 5); // the white channel is not a candidate
    CHECK_EQ(at(3, 0), 6u * 2);
    CHECK_EQ(at(3, 3), 6u * 2); // one channel per node: it is its own brightest
    CHECK_EQ(m->ports()[1].px, 7);

    // the brightest channel differs from pixel to pixel, and goes through the table
    {
        std::vector<uint8_t> e(4000, 0);
        const uint8_t px[4][3] = { { 255, 0, 0 }, { 0, 128, 0 }, { 10, 10, 200 }, { 90, 90, 90 } };
        for (int i = 0; i < 4; i++) {
            for (int k = 0; k < 3; k++) {
                e[i * 3 + k] = px[i][k];
            }
        }
        std::array<uint8_t, 256> lut;
        PortMap::fillLut(40, 1.0, lut);
        auto mm = PortMap::build({ port(1, { str(0, 4, 40) }) }, 4000);
        std::vector<uint32_t> o(mm->values());
        mm->sum(e.data(), o.data());
        CHECK_EQ(o[0], (uint32_t)(lut[255] + lut[10] + lut[90]));
        CHECK_EQ(o[1], (uint32_t)(lut[128] + lut[10] + lut[90]));
        CHECK_EQ(o[2], (uint32_t)(lut[200] + lut[90]));
        CHECK_EQ(o[3], (uint32_t)(lut[255] + lut[128] + lut[200] + lut[90]));
    }

    // any data: mx against a plain per-pixel loop, and
    // max(r, g, b) <= mx <= min(r + g + b, 255 * px)
    {
        std::vector<uint8_t> e(4000);
        uint32_t seed = 12345;
        std::vector<PortCfg> rc = {
            port(1, { str(0, 200, 100), str(900, 50, 37) }),
            port(2, { str(1200, 101, 60, 4) }),    // 26 nodes, the last lights 1 pixel
            port(3, { str(1600, 40, 100, 0, 4) }), // RGBW
            port(4, { str(2000, 64, 80, 3, 4) }),  // RGBW in groups of 3
        };
        auto rm = PortMap::build(rc, 4000);
        std::vector<uint32_t> o(rm->values());
        bool same = true, bounded = true;
        for (int round = 0; round < 200; round++) {
            for (uint8_t& x : e) {
                seed = seed * 1664525u + 1013904223u;
                x = (uint8_t)(seed >> 24);
                if (round % 3 == 0) {
                    x = (uint8_t)(x & 0x0F); // some dim rounds, some full range
                }
            }
            rm->sum(e.data(), o.data());
            for (size_t p = 0; p < rc.size(); p++) {
                uint32_t want = 0;
                for (const StringCfg& sc : rc[p].strings) {
                    std::array<uint8_t, 256> lut;
                    PortMap::fillLut(sc.brightness, sc.gamma, lut);
                    int group = sc.groupCount > 1 ? sc.groupCount : 1;
                    for (int i = 0; i < sc.pixelCount; i++) {
                        const uint8_t* c = &e[sc.startChannel + (i / group) * sc.channelsPerNode];
                        want += std::max(lut[c[0]], std::max(lut[c[1]], lut[c[2]]));
                    }
                }
                const uint32_t* v = &o[p * PortMap::PER_PORT];
                same = same && v[3] == want;
                uint32_t hi = std::max(v[0], std::max(v[1], v[2]));
                uint32_t cap = std::min(v[0] + v[1] + v[2], 255u * (uint32_t)rm->ports()[p].px);
                bounded = bounded && hi <= v[3] && v[3] <= cap;
            }
        }
        CHECK(same);
        CHECK(bounded);
    }

    // brightness goes through the table
    auto m40 = PortMap::build({ port(1, { str(0, 10, 40) }) }, 4000);
    std::vector<uint32_t> o40(m40->values());
    for (int i = 0; i < 10; i++) {
        d[i * 3] = 255;
    }
    m40->sum(d.data(), o40.data());
    CHECK_EQ(o40[0], 10u * 102);
    CHECK_EQ(o40[3], 10u * 102);

    // the hash follows the config
    auto a = PortMap::build({ port(1, { str(0, 10, 40) }) }, 4000);
    auto b = PortMap::build({ port(1, { str(0, 10, 40) }) }, 4000);
    auto c = PortMap::build({ port(1, { str(0, 10, 41) }) }, 4000);
    auto e = PortMap::build({ port(1, { str(0, 11, 40) }) }, 4000);
    CHECK(a->hash() == b->hash());
    CHECK(a->hash() != c->hash());
    CHECK(a->hash() != e->hash());
    CHECK_EQ(a->hash().size(), (size_t)8);
}

static void testRing() {
    printf("frame ring\n");
    FrameRing ring(3);
    uint32_t out[3] = { 0, 0, 0 };
    int64_t ft = 0;
    CHECK(!ring.wireAt(1000, out));

    // frames 0..39 at 25 ms, each carrying its own number
    for (uint32_t i = 0; i < 40; i++) {
        uint32_t v[3] = { i, i + 1000, i + 2000 };
        ring.push(1000000 + (int64_t)i * 25000, v);
    }
    // newest hook at or before the sample is frame 38; frames are flowing, so
    // the wire still carries frame 37
    CHECK(ring.wireAt(1000000 + 38 * 25000 + 10000, out, &ft));
    CHECK_EQ(out[0], 37u);
    CHECK_EQ(out[1], 1037u);
    CHECK_EQ(out[2], 2037u);
    CHECK_EQ(ft, (int64_t)(1000000 + 37 * 25000));
    // exactly on a hook
    CHECK(ring.wireAt(1000000 + 30 * 25000, out));
    CHECK_EQ(out[0], 29u);
    // long after the last frame: the output stopped, the last frame is what was sent
    CHECK(ring.wireAt(1000000 + 39 * 25000 + 2000000, out));
    CHECK_EQ(out[0], 39u);
    // just after the last frame: still flowing as far as we can tell
    CHECK(ring.wireAt(1000000 + 39 * 25000 + 5000, out));
    CHECK_EQ(out[0], 38u);
    // older than the ring keeps
    CHECK(!ring.wireAt(1000000 + 5 * 25000, out));
    CHECK_EQ(ring.pushed(), (uint64_t)40);

    // tags travel with their frames
    FrameRing tagged(1);
    FrameTag got;
    CHECK(!tagged.tagAt(0, &got)); // nothing pushed yet
    for (uint32_t i = 0; i < 40; i++) {
        uint32_t val = i;
        FrameTag tg;
        tg.run = 7;
        tg.frame = 500 + i;
        tg.flags = i == 37 ? kOvEffect : 0;
        tagged.push(1000000 + (int64_t)i * 25000, &val, tg);
    }
    CHECK(tagged.tagAt(39, &got) && got.run == 7 && got.frame == 539 && got.flags == 0);
    CHECK(tagged.tagAt(24, &got) && got.frame == 524); // the oldest of the 16 the ring holds
    CHECK(!tagged.tagAt(23, &got));                    // overwritten
    CHECK(!tagged.tagAt(40, &got));                    // not pushed yet
    uint32_t tv = 0;
    CHECK(tagged.wireAt(1000000 + 38 * 25000 + 10000, &tv, nullptr, &got));
    CHECK_EQ(tv, 37u);
    CHECK(got.run == 7 && got.frame == 537 && got.flags == kOvEffect); // the tag of the frame picked
    uint32_t plain = 1;
    tagged.push(1000000 + 40 * 25000, &plain); // a frame pushed without a tag has none
    CHECK(tagged.tagAt(40, &got) && got.run == 0 && got.flags == 0);

    // one frame only
    FrameRing one(1);
    uint32_t v = 7;
    one.push(500, &v);
    uint32_t o = 0;
    CHECK(!one.wireAt(100, &o));
    CHECK(one.wireAt(600, &o));
    CHECK_EQ(o, 7u);
}

static void testRingThreads() {
    printf("frame ring, writer and reader on two threads\n");
    const size_t N = 96;
    FrameRing ring(N);
    std::atomic<bool> stop{ false };
    std::atomic<int64_t> clock{ 1 };
    std::thread writer([&] {
        std::vector<uint32_t> v(N);
        uint32_t i = 0;
        while (!stop.load()) {
            for (size_t k = 0; k < N; k++) {
                v[k] = i;
            }
            ring.push(clock.fetch_add(10), v.data());
            i++;
        }
    });
    std::vector<uint32_t> out(N);
    long good = 0, torn = 0;
    auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (std::chrono::steady_clock::now() < until) {
        if (ring.wireAt(clock.load() - 30, out.data())) {
            good++;
            for (size_t k = 1; k < N; k++) {
                if (out[k] != out[0]) {
                    torn++;
                    break;
                }
            }
        }
    }
    stop.store(true);
    writer.join();
    printf("  %ld reads, %ld torn\n", good, torn);
    CHECK(good > 100);
    CHECK_EQ(torn, 0L);
}

static void testSwapThreads() {
    printf("snapshot swap while the hook runs\n");
    HookSide hook;
    std::vector<uint8_t> data(3000, 9);
    std::atomic<bool> stop{ false };
    std::atomic<long> frames{ 0 };
    std::thread out([&] {
        int64_t t = 0;
        while (!stop.load()) {
            hook.onFrame(data.data(), t += 25000);
            frames++;
        }
    });
    for (int i = 0; i < 2000; i++) {
        auto m = PortMap::build({ port(1, { str(0, 100 + (i % 50), 100) }) }, 3000);
        Snapshot* old = hook.swap(new Snapshot(m));
        delete old; // the hook must not be inside it any more
    }
    Snapshot* last = hook.swap(nullptr);
    uint32_t o[PortMap::PER_PORT]; // one port
    CHECK(last != nullptr);
    if (last) {
        CHECK(last->ring.pushed() > 0 ? last->ring.wireAt(INT64_MAX / 2, o) : true);
    }
    delete last;
    stop.store(true);
    out.join();
    CHECK(frames.load() > 0);
}

// A board with no mux: three ports with pixels out of eight, like the K8-Max.
static void testReaderOneGroup() {
    printf("reader, one sensor group\n");
    HookSide hook;
    FakeBoard b;
    b.hook = &hook;
    b.file.cape = "K8-Max";
    b.addPort(1, 0, { str(0, 750) });
    b.addPort(2, 0, { str(2250, 800) });
    b.addPort(3, 0, {});
    b.addPort(4, 0, {});
    b.addPort(5, 0, { str(4650, 750) });
    b.addPort(9, 0, { str(9000, 100) }, false); // pixels but no current sensor
    b.nextFrameUs = b.t + 5000;
    b.draw = [](int64_t, uint8_t* d) {
        for (int i = 0; i < 750; i++) { // port 1 full red, port 5 half white, port 2 dark
            d[i * 3] = 255;
            d[4650 + i * 3] = 128;
            d[4650 + i * 3 + 1] = 128;
            d[4650 + i * 3 + 2] = 128;
        }
    };
    {
        CurrentReader r(b, hook);
        r.applySettings(settings("lawn-n-1"));
        runFor(b, r, 3200000);

        CHECK_EQ(r.portCount(), (size_t)3);
        CHECK(b.lockCalls.empty());

        auto cfg = b.on("/config");
        CHECK(cfg.size() >= 1);
        if (!cfg.empty()) {
            CHECK(cfg[0].topic == "portreporter/lawn-n-1/config");
            CHECK(cfg[0].retain);
            CHECK_EQ(cfg[0].qos, 1);
            CHECK(cfg[0].payload.find("\"cape\":\"K8-Max\"") != std::string::npos);
            CHECK(cfg[0].payload.find("\"groups\":1") != std::string::npos);
            CHECK(cfg[0].payload.find("{\"p\":2,\"px\":800,\"nul\":0}") != std::string::npos);
            CHECK(cfg[0].payload.find("\"p\":9") == std::string::npos);
            printf("  %s\n", cfg[0].payload.c_str());
        }
        auto msgs = b.on("/ports");
        CHECK_EQ(msgs.size(), (size_t)3);
        if (msgs.size() == 3) {
            const std::string& j = msgs[2].payload;
            printf("  %s\n", j.c_str());
            CHECK(msgs[2].topic == "portreporter/lawn-n-1/ports");
            CHECK(!msgs[2].retain);
            CHECK_EQ(msgs[2].qos, 0);
            double v = 0;
            CHECK(top(j, "seq", &v) && v == 3);
            CHECK(top(j, "frames", &v) && v == 40);
            CHECK(top(j, "win", &v) && std::fabs(v - 1000) <= 60);
            CHECK(top(j, "test", &v) && v == 0);
            CHECK(top(j, "rd", &v) && std::fabs(v - 2.0) < 0.01);
            CHECK(topStr(j, "cfg") == topStr(cfg[0].payload, "cfg"));
            CHECK(field(j, 1, "n", &v) && v >= 19 && v <= 21);
            CHECK(field(j, 1, "r", &v) && v == 750 * 102);
            CHECK(field(j, 1, "g", &v) && v == 0);
            CHECK(field(j, 1, "mx", &v) && v == 750 * 102); // full red: red is the brightest
            CHECK(field(j, 2, "mx", &v) && v == 0);         // dark
            CHECK(field(j, 5, "mx", &v) && v == 750 * 51);  // half white: one channel's worth, not three
            CHECK(j.find("\"b\":0,\"mx\":76500}") != std::string::npos); // mx comes last, after b
            CHECK(field(j, 1, "ma", &v));
            CHECK_NEAR(v, 2.0 * 750 + 0.004 * 750 * 102, 0.06);
            CHECK(field(j, 2, "ma", &v));
            CHECK_NEAR(v, 2.0 * 800, 0.06);
            CHECK(field(j, 5, "b", &v) && v == 750 * 51);
            CHECK(field(j, 5, "on", &v) && v == 1);
            CHECK(field(j, 5, "ok", &v) && v == 1);
            CHECK(!field(j, 9, "n", &v));
            CHECK(j.find("lawn") == std::string::npos); // the id is in the topic only
        }
    }
    CHECK(b.lockCalls.empty()); // nothing to hand back on a board without a mux
}

// Two sensor groups, odd and even ports, like the K32-Max.
static void testReaderTwoGroups() {
    printf("reader, two sensor groups\n");
    HookSide hook;
    FakeBoard b;
    b.hook = &hook;
    b.groups = 2;
    b.readCostUs = 8000;
    b.file.cape = "K32-Max";
    for (int p = 1; p <= 32; p++) {
        if (p <= 28) {
            b.addPort(p, (p - 1) % 2, { str((p - 1) * 1800, 600) });
        } else {
            b.addPort(p, (p - 1) % 2, {});
        }
    }
    b.nextFrameUs = b.t + 5000;
    b.draw = [](int64_t, uint8_t* d) {
        for (int p = 0; p < 28; p++) {
            for (int i = 0; i < 600; i++) {
                d[p * 1800 + i * 3] = (uint8_t)(p * 9); // a different level on every port
            }
        }
    };
    {
        CurrentReader r(b, hook);
        r.applySettings(settings("roof-2"));
        runFor(b, r, 4200000);
        CHECK_EQ(r.portCount(), (size_t)28);

        // The scan alternates groups and never reads a fourth time under one
        // lock. It takes the mux by way of the other group (1, then 0), so
        // FPP's count of passes starts at zero.
        CHECK(b.lockCalls.size() > 10);
        for (size_t i = 0; i < b.lockCalls.size(); i++) {
            CHECK_EQ(b.lockCalls[i], (int)((i + 1) % 2));
        }
        CHECK(b.maxReadsPerLock <= CurrentReader::kReadsPerLock);
        CHECK_EQ(b.staleReads, 0);

        auto msgs = b.on("/ports");
        CHECK_EQ(msgs.size(), (size_t)4);
        auto cfg = b.on("/config");
        CHECK(!cfg.empty() && cfg[0].payload.find("\"groups\":2") != std::string::npos);
        if (msgs.size() == 4) {
            const std::string& j = msgs[3].payload;
            std::array<uint8_t, 256> lut;
            PortMap::fillLut(40, 1.0, lut);
            for (int p = 1; p <= 28; p++) {
                double n = 0, ma = 0, rr = 0;
                CHECK(field(j, p, "n", &n) && n >= 5);
                CHECK(field(j, p, "ma", &ma));
                CHECK(field(j, p, "r", &rr));
                double want = 600.0 * lut[(p - 1) * 9];
                CHECK_NEAR(rr, want, 0.01);
                // never the nothing FPP returns for the group that is not on the mux
                CHECK_NEAR(ma, 2.0 * 600 + 0.004 * want, 0.06);
            }
            double n1 = 0, n2 = 0;
            field(j, 1, "n", &n1);
            field(j, 2, "n", &n2);
            printf("  samples per window: odd ports %g, even ports %g; payload %zu bytes\n", n1, n2, j.size());
        }
    }
    CHECK_EQ(b.lockCalls.back(), -1); // the mux is handed back on the way out
}

// The current follows the wire, the frames change every frame: the window
// means must still satisfy the model exactly.
static void testPairing() {
    printf("pairing with moving frames\n");
    for (int pass = 0; pass < 6; pass++) {
        int groups = pass % 2 + 1;
        bool byBrightest = pass == 2 || pass == 3; // a pixel that draws by its brightest channel
        bool bridge = pass >= 4;                   // network input: FPP hooks a frame, then sends that frame
        HookSide hook;
        FakeBoard b;
        b.hook = &hook;
        if (bridge) {
            b.ovFlags = kOvBridge;
        }
        if (byBrightest) {
            b.kR = 0.0;
            b.kM = 0.004;
        }
        b.groups = groups;
        b.readCostUs = groups == 1 ? 3000 : 9000;
        b.framePeriodUs = groups == 1 ? 25000 : 50000;
        b.addPort(1, 0, { str(0, 500, 100) });
        b.addPort(2, groups == 1 ? 0 : 1, { str(1500, 300, 100) });
        b.nextFrameUs = b.t + 3000;
        b.draw = [](int64_t f, uint8_t* d) {
            uint8_t a = (uint8_t)((f * 37) % 256); // jumps around from frame to frame
            uint8_t c = (uint8_t)((f * 91 + 17) % 256);
            for (int i = 0; i < 500; i++) {
                d[i * 3] = a;
                d[i * 3 + 1] = (uint8_t)((f * 53 + i * 7) % 256); // green and blue move too,
                d[i * 3 + 2] = (uint8_t)((f * 11 + i) % 200);     // differently on every pixel
            }
            for (int i = 0; i < 300; i++) {
                d[1500 + i * 3] = c;
                d[1500 + i * 3 + 1] = (uint8_t)((f * 29 + i * 3) % 256);
            }
        };
        CurrentReader r(b, hook);
        r.applySettings(settings("pair-test"));
        runFor(b, r, 5200000);
        auto msgs = b.on("/ports");
        CHECK(msgs.size() >= 4);
        double worst = 0;
        for (size_t i = 1; i < msgs.size(); i++) {
            for (int p = 1; p <= 2; p++) {
                double ma = 0, rr = 0, gg = 0, bb = 0, mm = 0, n = 0;
                CHECK(field(msgs[i].payload, p, "n", &n) && n > 0);
                CHECK(field(msgs[i].payload, p, "ma", &ma));
                CHECK(field(msgs[i].payload, p, "r", &rr));
                CHECK(field(msgs[i].payload, p, "g", &gg));
                CHECK(field(msgs[i].payload, p, "b", &bb));
                CHECK(field(msgs[i].payload, p, "mx", &mm));
                double px = p == 1 ? 500 : 300;
                double err = std::fabs(ma - (2.0 * px + 0.004 * (byBrightest ? mm : rr)));
                worst = std::max(worst, err);
                // the means keep the bounds each sample has (0.05: one-decimal rounding)
                CHECK(std::max(rr, std::max(gg, bb)) <= mm + 0.11);
                CHECK(mm <= std::min(rr + gg + bb, 255.0 * px) + 0.21);
                if (byBrightest) {
                    CHECK(mm > rr + 1000); // the two sums really differ here
                }
            }
        }
        printf("  %d group(s), current follows %s%s: worst model error %.3f mA\n", groups, byBrightest ? "mx" : "r",
               bridge ? ", network input" : "", worst);
        CHECK(worst < 0.12); // only the one-decimal rounding of the two numbers
        CHECK_EQ(b.staleReads, 0);
    }
}

static void testTestModes() {
    printf("FPP test modes\n");
    HookSide hook;
    FakeBoard b;
    b.hook = &hook;
    b.groups = 2;
    b.addPort(1, 0, { str(0, 100) });
    b.addPort(2, 1, { str(300, 100) });
    b.nextFrameUs = b.t + 5000;
    size_t locksAtEnd = 0;
    {
        CurrentReader r(b, hook);
        r.applySettings(settings("box-a"));
        runFor(b, r, 1100000);
        size_t locksBefore = b.lockCalls.size();
        int readsBefore = b.reads;
        CHECK(readsBefore > 0);

        // a Display Testing pattern: keep sampling, flag it
        b.test = 1;
        runFor(b, r, 1000000);
        CHECK(b.reads > readsBefore);
        double v = 0;
        CHECK(top(b.on("/ports").back().payload, "test", &v) && v == 1);

        // An output-level test: no reads, and the mux goes back to FPP once,
        // so FPP's own readings keep going round both groups.
        b.test = 2;
        runFor(b, r, 100000);
        CHECK_EQ(b.lockCalls.back(), -1);
        CHECK(!b.muxLocked);
        locksBefore = b.lockCalls.size();
        readsBefore = b.reads;
        runFor(b, r, 2000000);
        CHECK_EQ(b.lockCalls.size(), locksBefore);
        CHECK_EQ(b.reads, readsBefore);
        const std::string j = b.on("/ports").back().payload;
        CHECK(top(j, "test", &v) && v == 2);
        CHECK(field(j, 1, "n", &v) && v == 0);
        CHECK(!field(j, 1, "ma", &v));
        // leaving while the test still runs: nothing more to hand back
        locksAtEnd = b.lockCalls.size();
    }
    CHECK_EQ(b.lockCalls.size(), locksAtEnd);
    CHECK_EQ(b.staleReads, 0);

    // FPP's pixel count test drives the mux itself: hands off it, while the
    // test runs and on the way out, and the message still says 2.
    {
        HookSide hook3;
        FakeBoard d;
        d.hook = &hook3;
        d.groups = 2;
        d.addPort(1, 0, { str(0, 100) });
        d.addPort(2, 1, { str(300, 100) });
        d.nextFrameUs = d.t + 5000;
        size_t locksBefore = 0;
        {
            CurrentReader r3(d, hook3);
            r3.applySettings(settings("box-a"));
            runFor(d, r3, 1100000);
            CHECK(d.muxLocked);
            d.test = 3;
            locksBefore = d.lockCalls.size();
            int readsBefore = d.reads;
            runFor(d, r3, 2100000);
            CHECK_EQ(d.lockCalls.size(), locksBefore);
            CHECK_EQ(d.reads, readsBefore);
            double v = 0;
            CHECK(top(d.on("/ports").back().payload, "test", &v) && v == 2);
        }
        CHECK_EQ(d.lockCalls.size(), locksBefore); // left while it ran: still hands off
        // and when it has ended (FPP's tester hands the mux back itself), the scan takes it again
        HookSide hook4;
        FakeBoard e;
        e.hook = &hook4;
        e.groups = 2;
        e.addPort(1, 0, { str(0, 100) });
        e.addPort(2, 1, { str(300, 100) });
        CurrentReader r4(e, hook4);
        r4.applySettings(settings("box-a"));
        runFor(e, r4, 1100000);
        e.test = 3;
        runFor(e, r4, 500000);
        e.lockGroup(1); // the tester's own use of the mux...
        e.sensorPass();
        e.sensorPass();
        e.sensorPass();
        e.lockGroup(-1); // ...and its hand-back at the end
        e.test = 0;
        int readsBefore = e.reads;
        runFor(e, r4, 1500000);
        CHECK(e.reads > readsBefore);
        CHECK(e.muxLocked);
        CHECK_EQ(e.staleReads, 0);
    }

    // and after the test ends the scan picks up again
    HookSide hook2;
    FakeBoard c;
    c.hook = &hook2;
    c.groups = 2;
    c.addPort(1, 0, { str(0, 100) });
    c.addPort(2, 1, { str(300, 100) });
    c.test = 2;
    CurrentReader r2(c, hook2);
    r2.applySettings(settings("box-a"));
    runFor(c, r2, 1500000);
    CHECK_EQ(c.reads, 0);
    c.test = 0;
    runFor(c, r2, 1500000);
    CHECK(c.reads > 0);
    double v = 0;
    // output idle, no frame ever seen: current without colour sums
    const std::string j = c.on("/ports").back().payload;
    CHECK(field(j, 1, "n", &v) && v > 0);
    CHECK(field(j, 1, "ma", &v));
    CHECK(!field(j, 1, "r", &v));
    CHECK(!field(j, 1, "mx", &v));
    CHECK(top(j, "frames", &v) && v == 0);
}

static void testConfigChange() {
    printf("config changes and settings\n");
    HookSide hook;
    FakeBoard b;
    b.hook = &hook;
    b.addPort(1, 0, { str(0, 100) });
    b.addPort(2, 0, {});
    b.nextFrameUs = b.t + 5000;
    CurrentReader r(b, hook);

    // no board id: silent
    ReaderSettings s;
    r.applySettings(s);
    runFor(b, r, 1500000);
    CHECK(b.pubs.empty());
    CHECK_EQ(b.reads, 0);
    // a host name or an address is not a board id
    s.board = "FPP-Box.local";
    r.applySettings(s);
    runFor(b, r, 1500000);
    CHECK(b.pubs.empty());
    s.board = "192.0.2.5";
    r.applySettings(s);
    runFor(b, r, 1500000);
    CHECK(b.pubs.empty());

    s.board = "garage";
    r.applySettings(s);
    runFor(b, r, 2100000);
    auto cfg = b.on("garage/config");
    CHECK_EQ(cfg.size(), (size_t)1);
    std::string hash1 = cfg.empty() ? "" : topStr(cfg[0].payload, "cfg");
    CHECK_EQ(r.portCount(), (size_t)1);

    // port 2 gets pixels in FPP's UI
    b.file.ports.push_back(port(2, { str(300, 50) }));
    b.truth = PortMap::build(b.file.ports, FakeBoard::CHANNELS);
    b.stamp++;
    runFor(b, r, 2100000);
    cfg = b.on("garage/config");
    CHECK_EQ(cfg.size(), (size_t)2);
    CHECK_EQ(r.portCount(), (size_t)2);
    if (cfg.size() == 2) {
        CHECK(topStr(cfg[1].payload, "cfg") != hash1);
        CHECK(topStr(b.on("garage/ports").back().payload, "cfg") == topStr(cfg[1].payload, "cfg"));
        CHECK(cfg[1].payload.find("{\"p\":2,\"px\":50,\"nul\":0}") != std::string::npos);
    }

    // broker drops and comes back: the retained config is sent again
    b.conn = false;
    size_t before = b.pubs.size();
    runFor(b, r, 2000000);
    CHECK_EQ(b.pubs.size(), before);
    b.conn = true;
    runFor(b, r, 1100000);
    CHECK_EQ(b.on("garage/config").size(), (size_t)3);
    // seq kept counting while nothing could be sent, so the gap shows
    double sq = 0, sq0 = 0;
    auto ports = b.on("garage/ports");
    top(ports.back().payload, "seq", &sq);
    top(ports[ports.size() - 2].payload, "seq", &sq0);
    CHECK(sq - sq0 >= 2);

    // a short sensor read: the layout is read again, nothing crashes
    b.dropValues = 1;
    runFor(b, r, 1200000);
    b.dropValues = 0;
    runFor(b, r, 2200000);
    double n = 0;
    CHECK(field(b.on("garage/ports").back().payload, 1, "n", &n) && n > 0);

    // renamed: the old retained config is cleared, the new one appears
    s.board = "garage-2";
    r.applySettings(s);
    runFor(b, r, 1200000);
    auto old = b.on("garage/config");
    CHECK(!old.empty() && old.back().payload.empty() && old.back().retain);
    CHECK_EQ(b.on("garage-2/config").size(), (size_t)1);

    // switched off: cleared and silent
    s.enabled = false;
    r.applySettings(s);
    runFor(b, r, 600000);
    before = b.pubs.size();
    CHECK(b.on("garage-2/config").back().payload.empty());
    runFor(b, r, 2000000);
    CHECK_EQ(b.pubs.size(), before);
}

// FPP's count of sensor passes, wherever it stands when the reader takes the
// mux, must never give the reader the values of an earlier pass.
static void testMuxFreshness() {
    printf("mux: no stale sample\n");
    for (int at = 0; at < 2; at++) {
        for (int count = 0; count < 4; count++) {
            HookSide hook;
            FakeBoard b;
            b.hook = &hook;
            b.groups = 2;
            b.readCostUs = 6000;
            b.muxAt = at; // where FPP's own going round left the mux...
            b.passCount = count; // ...and its count
            b.addPort(1, 0, { str(0, 200, 100) });
            b.addPort(2, 1, { str(600, 200, 100) });
            b.nextFrameUs = b.t + 3000;
            b.draw = [](int64_t f, uint8_t* d) {
                for (int i = 0; i < 200; i++) {
                    d[i * 3] = (uint8_t)((f * 37) % 256);
                    d[600 + i * 3] = (uint8_t)((f * 91 + 17) % 256);
                }
            };
            CurrentReader r(b, hook);
            ReaderSettings s = settings("mux-test");
            r.applySettings(s);
            runFor(b, r, 2300000);
            // the string config is saved again (the same ports): read again, with a sensor pass of FPP's own
            b.stamp++;
            runFor(b, r, 2000000);
            // a setting changes: the same
            s.sampleMs = 40;
            r.applySettings(s);
            runFor(b, r, 2000000);
            // an output test comes and goes
            b.test = 2;
            runFor(b, r, 700000);
            b.test = 0;
            runFor(b, r, 2000000);
            CHECK(b.reads > 100);
            CHECK_EQ(b.staleReads, 0);
            // and so the model holds in every window with samples
            auto msgs = b.on("/ports");
            double worst = 0;
            for (size_t i = 1; i < msgs.size(); i++) {
                for (int p = 1; p <= 2; p++) {
                    double ma = 0, rr = 0;
                    if (field(msgs[i].payload, p, "r", &rr) && field(msgs[i].payload, p, "ma", &ma)) {
                        worst = std::max(worst, std::fabs(ma - (2.0 * 200 + 0.004 * rr)));
                    }
                }
            }
            CHECK(worst < 0.12);
        }
    }
    // Something else on the box reading the sensors (FPP's Port Status page)
    // moves the count too. Then a read can come back old; nothing breaks.
    HookSide hook;
    FakeBoard b;
    b.hook = &hook;
    b.groups = 2;
    b.addPort(1, 0, { str(0, 200, 100) });
    b.addPort(2, 1, { str(600, 200, 100) });
    CurrentReader r(b, hook);
    r.applySettings(settings("mux-test"));
    for (int i = 0; i < 40; i++) {
        runFor(b, r, 130000);
        b.sensorPass();
        b.sensorPass();
    }
    double n = 0;
    CHECK(field(b.on("/ports").back().payload, 1, "n", &n) && n > 0);
    printf("  with a second reader of the sensors: %d of %d reads came back old\n", b.staleReads, b.reads);
}

// Windows end on a fixed beat; a late close never leaves a sliver of a window.
static void testWindowLength() {
    printf("window length after a late pass\n");
    for (int pass = 0; pass < 2; pass++) {
        HookSide hook;
        FakeBoard b;
        b.hook = &hook;
        b.addPort(1, 0, { str(0, 100) });
        b.nextFrameUs = b.t + 5000;
        CurrentReader r(b, hook);
        ReaderSettings s = settings("late");
        s.windowMs = pass == 0 ? 1000 : 250;
        s.sampleMs = pass == 0 ? 50 : 20;
        r.applySettings(s);
        runFor(b, r, 2100000);
        // the reader is held up, for most of a window, a few times
        int64_t holds[] = { 900000, 700000, 240000, 249000, 130000, 3300000 };
        for (int64_t h : holds) {
            b.advance(h);
            runFor(b, r, 2000000);
        }
        auto msgs = b.on("/ports");
        double least = 1e9, most = 0;
        for (const Pub& m : msgs) {
            double v = 0;
            CHECK(top(m.payload, "win", &v));
            least = std::min(least, v);
            most = std::max(most, v);
        }
        printf("  window %d ms: shortest %g, longest %g\n", s.windowMs, least, most);
        CHECK(least >= s.windowMs / 2);
        CHECK(most >= 3300); // the long hold shows as it was
    }
}

// The retained messages in the cases at the edge: the broker away for a
// moment, and a string config that cannot be read.
static void testRetainedEdges() {
    printf("retained messages: broker away for a moment, unreadable string config\n");
    HookSide hook;
    FakeBoard b;
    b.hook = &hook;
    b.addPort(1, 0, { str(0, 100) });
    b.addPort(2, 0, { str(300, 50) });
    b.nextFrameUs = b.t + 5000;
    CurrentReader r(b, hook);
    r.applySettings(settings("edge"));
    runFor(b, r, 2100000);
    CHECK_EQ(b.on("edge/config").size(), (size_t)1);
    CHECK_EQ(r.portCount(), (size_t)2);
    std::string cfg1 = b.on("edge/config")[0].payload;

    // the broker is away for a tenth of a second, inside one window
    runFor(b, r, 300000);
    b.conn = false;
    runFor(b, r, 100000);
    b.conn = true;
    runFor(b, r, 1000000);
    CHECK_EQ(b.on("edge/config").size(), (size_t)2);
    CHECK(b.on("edge/config").back().payload == cfg1);

    // FPP's UI is saving the string config: for a moment it cannot be read
    size_t ports0 = b.on("edge/ports").size();
    b.fileOk = false;
    b.stamp++;
    runFor(b, r, 3000000);
    CHECK_EQ(b.on("edge/config").size(), (size_t)2); // nothing said about "no ports"
    CHECK_EQ(r.portCount(), (size_t)2);
    CHECK(b.on("edge/ports").size() >= ports0 + 2);
    double n = 0;
    CHECK(field(b.on("edge/ports").back().payload, 1, "n", &n) && n > 0);
    CHECK(topStr(b.on("edge/ports").back().payload, "cfg") == topStr(cfg1, "cfg"));
    int warned = 0;
    for (const std::string& l : b.logs) {
        warned += l.find("could not read the string config") != std::string::npos ? 1 : 0;
    }
    CHECK_EQ(warned, 1);
    // readable again, with a port gone
    b.file.ports.pop_back();
    b.truth = PortMap::build(b.file.ports, FakeBoard::CHANNELS);
    b.fileOk = true;
    runFor(b, r, 2100000);
    CHECK_EQ(b.on("edge/config").size(), (size_t)3);
    CHECK_EQ(r.portCount(), (size_t)1);
    CHECK(topStr(b.on("edge/config").back().payload, "cfg") != topStr(cfg1, "cfg"));

    // a box whose string config cannot be read from the start has no ports and says so
    HookSide hook2;
    FakeBoard c;
    c.hook = &hook2;
    c.addPort(1, 0, { str(0, 100) });
    c.fileOk = false;
    CurrentReader r2(c, hook2);
    r2.applySettings(settings("edge-2"));
    runFor(c, r2, 2100000);
    CHECK_EQ(r2.portCount(), (size_t)0);
    CHECK(!c.on("edge-2/config").empty() && c.on("edge-2/config")[0].payload.find("\"ports\":[]") != std::string::npos);
    c.fileOk = true;
    runFor(c, r2, 2100000);
    CHECK_EQ(r2.portCount(), (size_t)1);
}

// The topic prefix is a setting. A saved one replaces the default (a site whose
// broker only lets the boxes write under its own prefix depends on that), a
// change moves the retained messages, and one that is not a valid topic stops
// the reporting instead of going to the broker.
static void testTopicPrefix() {
    printf("topic prefix: saved value, change, not valid\n");
    HookSide hook;
    FakeBoard b;
    b.hook = &hook;
    b.addPort(1, 0, { str(0, 100) });
    b.nextFrameUs = b.t + 5000;
    CurrentReader r(b, hook);
    ReaderSettings s = settings("box-a");
    CHECK(s.prefix == "portreporter"); // the default
    s.prefix = "show/ports";
    r.applySettings(s);
    runFor(b, r, 2100000);
    CHECK_EQ(b.on("show/ports/box-a/config").size(), (size_t)1);
    CHECK(!b.on("show/ports/box-a/ports").empty());
    for (const auto& m : b.pubs) {
        CHECK(m.topic.rfind("show/ports/box-a/", 0) == 0);
    }

    // a new prefix: the old topics' retained messages are removed, the new ones are filled
    size_t before = b.pubs.size();
    s.prefix = "elsewhere";
    r.applySettings(s);
    runFor(b, r, 2100000);
    bool cleared = false;
    bool moved = false;
    for (size_t i = before; i < b.pubs.size(); i++) {
        const auto& m = b.pubs[i];
        if (m.topic.rfind("show/ports/box-a/", 0) == 0) {
            // config and files, each as an empty retained message
            CHECK(m.payload.empty() && m.retain);
            cleared = cleared || m.topic == "show/ports/box-a/config";
        } else {
            CHECK(m.topic.rfind("elsewhere/box-a/", 0) == 0);
            moved = moved || (m.topic == "elsewhere/box-a/config" && !m.payload.empty() && m.retain);
        }
    }
    CHECK(cleared);
    CHECK(moved);

    // not a topic the plugin will use: the retained messages go and nothing more is sent
    before = b.pubs.size();
    s.prefix = "elsewhere/#";
    r.applySettings(s);
    runFor(b, r, 2100000);
    for (size_t i = before; i < b.pubs.size(); i++) {
        CHECK(b.pubs[i].payload.empty() && b.pubs[i].topic.rfind("elsewhere/box-a/", 0) == 0);
    }
    CHECK(b.pubs.size() > before);
    size_t quiet = b.pubs.size();
    runFor(b, r, 2100000);
    CHECK_EQ(b.pubs.size(), quiet);
}

static SeqLabel lab(const std::string& name, uint32_t frame, uint32_t frames = 9381, uint32_t step = 25, uint32_t flags = 0) {
    SeqLabel l;
    l.valid = true;
    l.name = name.data();
    l.nameLen = name.size();
    l.frame = frame;
    l.frames = frames;
    l.stepMs = step;
    l.flags = flags;
    return l;
}

// FPP's label for each frame becomes a run number and a frame index.
static void testSeqTracker() {
    printf("sequence runs\n");
    SeqTracker tr;
    RunInfo info;
    const std::string a = "Carol_of_the_Bells.fseq", c = "Feels Like Joy.fseq";

    SeqLabel none;
    none.flags = kOvOverlay;
    FrameTag t = tr.tag(none);
    CHECK(t.run == 0 && t.flags == kOvOverlay); // no sequence: no position, flags kept
    CHECK(!tr.info(0, info));

    t = tr.tag(lab(a, 100));
    CHECK_EQ(t.run, 0u); // the first frame of a run gets no position
    t = tr.tag(lab(a, 101, 9381, 25, kOvEffect));
    uint32_t run1 = t.run;
    CHECK(run1 != 0 && t.frame == 101 && t.flags == kOvEffect);
    CHECK(tr.info(run1, info) && info.name == a && info.frames == 9381 && info.stepMs == 25 && info.run == run1);
    t = tr.tag(lab(a, 101)); // a repeated frame
    CHECK(t.run == run1 && t.frame == 101);
    t = tr.tag(lab(a, 140)); // frames skipped
    CHECK(t.run == run1 && t.frame == 140);

    t = tr.tag(lab(a, 20)); // back: a seek, or the same file started again
    CHECK_EQ(t.run, 0u);
    t = tr.tag(lab(a, 21));
    uint32_t run2 = t.run;
    CHECK(run2 != 0 && run2 != run1 && t.frame == 21);
    CHECK(!tr.info(run1, info)); // only the newest run can be looked up
    CHECK(tr.info(run2, info) && info.name == a);

    t = tr.tag(lab(c, 22, 6888)); // another file, even at the next frame number
    CHECK_EQ(t.run, 0u);
    t = tr.tag(lab(c, 23, 6888));
    uint32_t run3 = t.run;
    CHECK(run3 != 0 && run3 != run2);
    CHECK(tr.info(run3, info) && info.name == c && info.frames == 6888);

    t = tr.tag(lab(c, 24, 7000)); // same name, another length: another file
    CHECK_EQ(t.run, 0u);
    t = tr.tag(lab(c, 25, 7000));
    uint32_t run4 = t.run;
    CHECK(run4 != 0 && run4 != run3);
    t = tr.tag(lab(c, 26, 7000, 50)); // and another step time
    CHECK_EQ(t.run, 0u);
    t = tr.tag(lab(c, 27, 7000, 50));
    uint32_t run5 = t.run;
    CHECK(run5 != 0 && run5 != run4);

    t = tr.tag(none); // the sequence stopped
    CHECK_EQ(t.run, 0u);
    t = tr.tag(lab(c, 28, 7000, 50)); // and came back at the next frame: still a new run
    CHECK_EQ(t.run, 0u);
    t = tr.tag(lab(c, 29, 7000, 50));
    CHECK(t.run != 0 && t.run != run5 && t.frame == 29);

    SeqLabel bad = lab(a, 5);
    bad.nameLen = 0; // a label without a name is no label
    CHECK_EQ(tr.tag(bad).run, 0u);
}

// The run table is the one thing the output thread and the reader share
// under a lock. The output thread only ever tries it.
static void testSeqThreads() {
    printf("sequence runs, hook and reader on two threads\n");
    SeqTracker tr;
    std::atomic<bool> stop{ false };
    std::atomic<uint32_t> newest{ 0 };
    std::mutex m;
    std::map<uint32_t, std::string> truth; // what the hook thread named each run
    long tagged = 0, starts = 0;
    std::thread hookThread([&] {
        const std::string names[3] = { "one.fseq", "a much longer sequence file name than fits inline.fseq", "three.fseq" };
        uint32_t frame = 0;
        int which = 0;
        uint32_t last = 0;
        while (!stop.load()) {
            if (frame % 11 == 10) {
                which = (which + 1) % 3; // a new file every few frames
            }
            FrameTag t = tr.tag(lab(names[which], frame++));
            if (t.run != 0) {
                tagged++;
                if (t.run != last) {
                    starts++;
                    last = t.run;
                    std::lock_guard<std::mutex> lk(m);
                    truth[t.run] = names[which];
                }
                newest.store(t.run);
            }
        }
    });
    long found = 0, wrong = 0;
    RunInfo info;
    auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (std::chrono::steady_clock::now() < until) {
        uint32_t run = newest.load();
        if (run != 0 && tr.info(run, info)) {
            found++;
            std::lock_guard<std::mutex> lk(m);
            auto it = truth.find(run);
            if (info.run != run || (it != truth.end() && it->second != info.name)) {
                wrong++;
            }
        }
    }
    stop.store(true);
    hookThread.join();
    printf("  %ld tagged frames in %ld runs, %ld look-ups\n", tagged, starts, found);
    CHECK(tagged > 100);
    CHECK(starts > 10);
    CHECK(found > 10);
    CHECK_EQ(wrong, 0L);
}

// Which frames of which file a window covers, against what the fake board
// really had on the wire at each sample.
static void testSeqWindows() {
    printf("sequence position per window\n");
    HookSide hook;
    FakeBoard b;
    b.hook = &hook;
    b.addPort(1, 0, { str(0, 500, 100) });
    b.addPort(2, 0, { str(1500, 300, 100) });
    // port 1's red depends on the file frame alone, so it can be worked out
    // again from the frame numbers a message gives
    auto redOf = [](int64_t f) { return (uint32_t)((f * 37) % 256); };
    b.draw = [&](int64_t f, uint8_t* d) {
        for (int i = 0; i < 500; i++) {
            d[i * 3] = (uint8_t)redOf(f);
        }
        for (int i = 0; i < 300; i++) {
            d[1500 + i * 3 + 1] = (uint8_t)((f * 91 + 17) % 256);
        }
    };
    const std::string A = "Carol_of_the_Bells.fseq", B = "Feels Like Joy.fseq";
    b.seqName = A;
    b.seqFrames = 9381;
    b.seqPos = 100;
    b.nextFrameUs = b.t + 5000;

    CurrentReader r(b, hook);
    r.applySettings(settings("seq-test"));
    // The reader starts at 1.0 s; windows close at 2.0, 3.0, ... Everything
    // below happens in the middle of a window.
    runTo(b, r, 3.5);
    b.seqPos += 5; // five frames skipped
    runTo(b, r, 4.5);
    b.seqHold = 3; // one frame sent four times
    runTo(b, r, 5.5);
    b.seqPos -= 150; // a seek back
    runTo(b, r, 7.5);
    b.seqName = B; // the next song
    b.seqFrames = 6888;
    b.seqPos = 0;
    runTo(b, r, 9.5);
    b.seqPos = 0; // the same song started again
    runTo(b, r, 11.5);
    b.ovFlags = kOvEffect | kOvOverlay; // an effect and an overlay model for a moment
    runTo(b, r, 11.6);
    b.ovFlags = 0;
    runTo(b, r, 12.5);
    b.test = 1; // a test pattern for a moment
    b.ovFlags = kOvTest;
    runTo(b, r, 12.7);
    b.test = 0;
    b.ovFlags = 0;
    runTo(b, r, 14.5);
    b.seqName.clear(); // the sequence ends, the output keeps running
    runTo(b, r, 16.5);
    b.nextFrameUs = 0; // the output goes idle
    runTo(b, r, 18.2);

    auto msgs = b.on("/ports");
    CHECK_EQ(msgs.size(), (size_t)17);
    CHECK_EQ(b.samplesAtPub.size(), msgs.size());
    if (msgs.size() != 17 || b.samplesAtPub.size() != 17) {
        return;
    }
    // window (closing second): what it should say
    //  0 (2)  the run starts in it                 none
    //  1 (3)  plain                                 A, every frame once
    //  2 (4)  five frames skipped                   A, f1 - f0 + 1 = frames + 5
    //  3 (5)  one frame three times more            A, f1 - f0 + 1 = frames - 3
    //  4 (6)  a seek back                           none
    //  5 (7)  plain                                 A
    //  6 (8)  the song changes                      none
    //  7 (9)  plain                                 B
    //  8 (10) B starts again                        none
    //  9 (11) plain                                 B
    // 10 (12) effect and overlay for 0.1 s          B, ov = 3
    // 11 (13) test pattern for 0.2 s                none, ov = 8
    // 12 (14) plain                                 B
    // 13 (15) the sequence ends in it               none
    // 14 (16) frames but no sequence                none
    // 15 (17) the output stops in it                none
    // 16 (18) idle                                  none, frames = 0
    const int want[17] = { 0, 1, 1, 1, 0, 1, 0, 2, 0, 2, 2, 0, 2, 0, 0, 0, 0 }; // 1: A, 2: B
    const int extra[17] = { 0, 0, 5, -3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    const int ovWant[17] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 8, 0, 0, 0, 0, 0 };
    long lastF1 = -1;
    for (size_t i = 0; i < 17; i++) {
        const std::string& j = msgs[i].payload;
        SeqSeen s = seqOf(j);
        double frames = 0, ov = -1, n = 0, red = 0;
        CHECK(top(j, "frames", &frames));
        CHECK(top(j, "ov", &ov));
        CHECK_EQ((int)ov, ovWant[i]);
        CHECK_EQ(s.has ? 1 : 0, want[i] ? 1 : 0);
        if (!s.has) {
            if (want[i]) {
                printf("  window %zu: %s\n", i, j.substr(0, 200).c_str());
            }
            lastF1 = -1;
            continue;
        }
        CHECK(s.name == (want[i] == 1 ? A : B));
        CHECK(s.id.empty()); // this board cannot say where its files are
        CHECK_EQ(s.nf, want[i] == 1 ? 9381L : 6888L);
        CHECK_EQ(s.st, 25L);
        CHECK(s.f0 >= 0 && s.f0 <= s.f1 && s.f1 < s.nf);
        CHECK_EQ(s.f1 - s.f0 + 1, (long)frames + extra[i]);
        if (lastF1 >= 0) {
            CHECK_EQ(s.f0, lastF1 + 1); // windows follow on from each other
        }
        lastF1 = s.f1;
        // the frames the samples were paired with are the ones that were on the wire
        bool ok = true;
        std::vector<long> truth = wireOffsets(b, i, 0, s.f0, &ok);
        CHECK(ok);
        CHECK_EQ(s.sf.size(), (size_t)1);
        CHECK(!s.sf.empty() && s.sf[0] == truth);
        CHECK(field(j, 1, "n", &n) && !s.sf.empty() && (size_t)n == s.sf[0].size());
        // and port 1's red, worked out again from those frame numbers alone, is what the message carries
        double sum = 0;
        for (size_t k = 0; !s.sf.empty() && k < s.sf[0].size(); k++) {
            CHECK(s.sf[0][k] >= -2 && s.sf[0][k] <= s.f1 - s.f0);
            sum += 500.0 * redOf(s.f0 + s.sf[0][k]);
        }
        CHECK(field(j, 1, "r", &red));
        CHECK_NEAR(red, sum / (n > 0 ? n : 1), 0.051);
    }
    double v = 0;
    CHECK(top(msgs[16].payload, "frames", &v) && v == 0);
    CHECK(top(msgs[11].payload, "test", &v) && v == 1);
    // the file is asked for once per run: A, A after the seek, B, B again
    CHECK_EQ(b.seqPathCalls, 4);
    printf("  %s\n", msgs[1].payload.substr(0, msgs[1].payload.find(",\"ports\"")).c_str());
    // a one-group board's config says nothing about groups per port
    auto cfg = b.on("/config");
    CHECK(!cfg.empty() && cfg[0].payload.find("\"g\":") == std::string::npos);
}

// Two sensor groups: one list of frames per group, and the config says which
// group each port is in.
static void testSeqTwoGroups() {
    printf("sequence position per window, two sensor groups\n");
    HookSide hook;
    FakeBoard b;
    b.hook = &hook;
    b.groups = 2;
    b.readCostUs = 9000;
    b.framePeriodUs = 50000;
    b.seqStepMs = 50;
    b.addPort(1, 0, { str(0, 500, 100) });
    b.addPort(2, 1, { str(1500, 300, 100) });
    b.addPort(3, 0, { str(3000, 100, 100) });
    auto level = [](int64_t f, int p) { return (uint32_t)((f * (37 + 54 * p) + 17 * p) % 256); };
    b.draw = [&](int64_t f, uint8_t* d) {
        for (int i = 0; i < 500; i++) {
            d[i * 3] = (uint8_t)level(f, 0);
        }
        for (int i = 0; i < 300; i++) {
            d[1500 + i * 3] = (uint8_t)level(f, 1);
        }
    };
    b.seqName = "sub/dir/Show \"2026\".fseq"; // FPP has no folders here, but a path must never go out
    b.seqFrames = 4000;
    b.seqPos = 0;
    b.nextFrameUs = b.t + 3000;
    CurrentReader r(b, hook);
    r.applySettings(settings("seq-two"));
    runTo(b, r, 5.2);

    auto cfg = b.on("/config");
    CHECK(!cfg.empty());
    if (!cfg.empty()) {
        printf("  %s\n", cfg[0].payload.c_str());
        CHECK(cfg[0].payload.find("{\"p\":1,\"px\":500,\"nul\":0,\"g\":0}") != std::string::npos);
        CHECK(cfg[0].payload.find("{\"p\":2,\"px\":300,\"nul\":0,\"g\":1}") != std::string::npos);
        CHECK(cfg[0].payload.find("{\"p\":3,\"px\":100,\"nul\":0,\"g\":0}") != std::string::npos);
    }
    auto msgs = b.on("/ports");
    CHECK_EQ(msgs.size(), (size_t)4);
    long lowest = 0;
    for (size_t i = 1; i < msgs.size() && i < b.samplesAtPub.size(); i++) {
        const std::string& j = msgs[i].payload;
        SeqSeen s = seqOf(j);
        CHECK(s.has);
        if (!s.has) {
            continue;
        }
        for (const std::vector<long>& g : s.sf) {
            for (long off : g) {
                lowest = std::min(lowest, off);
            }
        }
        CHECK(j.find("\"name\":\"Show \\\"2026\\\".fseq\"") != std::string::npos); // no path, the quotes escaped
        CHECK_EQ(s.nf, 4000L);
        CHECK_EQ(s.st, 50L);
        CHECK_EQ(s.sf.size(), (size_t)2);
        for (int g = 0; g < 2 && s.sf.size() == 2; g++) {
            bool ok = true;
            std::vector<long> truth = wireOffsets(b, i, g, s.f0, &ok);
            CHECK(ok);
            CHECK(s.sf[(size_t)g] == truth);
            int portNo = g + 1;
            double n = 0, red = 0, sum = 0;
            CHECK(field(j, portNo, "n", &n) && (size_t)n == s.sf[(size_t)g].size());
            for (long off : s.sf[(size_t)g]) {
                sum += (g == 0 ? 500.0 : 300.0) * level(s.f0 + off, g);
            }
            CHECK(field(j, portNo, "r", &red));
            CHECK_NEAR(red, sum / (n > 0 ? n : 1), 0.051); // each group's sums come from its own list
        }
        if (i == 1) {
            printf("  %s\n", j.substr(0, j.find(",\"ports\"")).c_str());
        }
    }
    // a sample early in a window sees the frame handed over just before the window began
    CHECK_EQ(lowest, -1L);
    // a name with a folder in it is never turned into a path
    CHECK_EQ(b.seqPathCalls, 0);
}

// The render id: the 32-byte header, and what the reader does with it.
static void testSeqFile() {
    printf("sequence file header\n");
    CHECK(plainFileName("Carol_of_the_Bells.fseq"));
    CHECK(plainFileName("Feels Like Joy.fseq"));
    CHECK(!plainFileName(""));
    CHECK(!plainFileName("../config/settings"));
    CHECK(!plainFileName("a/b.fseq"));
    CHECK(!plainFileName("a\\b.fseq"));
    CHECK(!plainFileName("a..b.fseq"));
    CHECK(!plainFileName(std::string("a\0b.fseq", 8)));

    const uint64_t id = 1797025432191000ULL;
    CHECK(seqIdFromHead(seqHead(id, 9381, 25).data(), 9381, 25) == "1797025432191000");
    CHECK(seqIdFromHead(seqHead(0xFFFFFFFFFFFFFFFFULL, 9381, 25).data(), 9381, 25) == "18446744073709551615");
    CHECK(seqIdFromHead(seqHead(0, 9381, 25).data(), 9381, 25) == "0");
    CHECK(seqIdFromHead(seqHead(0x0102030405060708ULL, 0x01020304, 255).data(), 0x01020304, 255) == "72623859790382856"); // byte order
    CHECK(seqIdFromHead(seqHead(id, 9381, 25).data(), 9380, 25).empty()); // not the file FPP says it is playing
    CHECK(seqIdFromHead(seqHead(id, 9381, 25).data(), 9381, 50).empty());
    CHECK(seqIdFromHead(seqHead(id, 9381, 25, "FSEQ").data(), 9381, 25).empty());
    CHECK(seqIdFromHead(seqHead(id, 9381, 25, "ESEQ").data(), 9381, 25).empty());
    CHECK(seqIdFromHead(seqHead(id, 9381, 25, "PSEQ", 1).data(), 9381, 25).empty()); // version 1 has no id in the header
    CHECK(seqIdFromHead(seqHead(id, 9381, 25, "PSEQ", 3).data(), 9381, 25).empty());

    std::string dir = tempDir();
    CHECK(!dir.empty());
    if (dir.empty()) {
        return;
    }
    const std::string good = dir + "/Good One.fseq", exact = dir + "/exact.fseq", cut = dir + "/cut.fseq", pipe = dir + "/pipe.fseq";
    std::array<uint8_t, 32> h = seqHead(id, 9381, 25);
    CHECK(writeSeqFile(good, id, 9381, 25));
    CHECK(writeBytes(exact, h.data(), 32));
    CHECK(writeBytes(cut, h.data(), 31));
    uint8_t got[kSeqHeadBytes];
    memset(got, 0, sizeof(got));
    CHECK(readSeqFileHead(good, got) && memcmp(got, h.data(), 32) == 0);
    memset(got, 0, sizeof(got));
    CHECK(readSeqFileHead(exact, got) && memcmp(got, h.data(), 32) == 0);
    CHECK(!readSeqFileHead(cut, got));
    CHECK(!readSeqFileHead(dir + "/none.fseq", got));
    CHECK(!readSeqFileHead(dir, got)); // a folder
    CHECK(!readSeqFileHead("", got));
    if (mkfifo(pipe.c_str(), 0600) == 0) {
        CHECK(!readSeqFileHead(pipe, got)); // and it comes back, though nothing ever writes to the pipe
        unlink(pipe.c_str());
    }
    unlink(good.c_str());
    unlink(exact.c_str());
    unlink(cut.c_str());
    rmdir(dir.c_str());
}

static void testSeqId() {
    printf("render id per run\n");
    std::string dir = tempDir();
    CHECK(!dir.empty());
    if (dir.empty()) {
        return;
    }
    const std::string A = "Carol_of_the_Bells.fseq", B = "Feels Like Joy.fseq", C = "Not On The Box.fseq", D = "a..b.fseq";
    const uint64_t id1 = 1797025432191000ULL, id2 = 1797206890495000ULL;
    CHECK(writeSeqFile(dir + "/" + A, id1, 9381, 25));
    CHECK(writeSeqFile(dir + "/" + B, 1797025465607000ULL, 7000, 25)); // not the 6888 frames FPP will say it plays
    CHECK(writeSeqFile(dir + "/" + D, 5, 9381, 25));                   // FPP would never open a name like this

    HookSide hook;
    FakeBoard b;
    b.hook = &hook;
    b.seqDir = dir;
    b.addPort(1, 0, { str(0, 100, 100) });
    b.seqName = A;
    b.seqFrames = 9381;
    b.seqPos = 100;
    b.nextFrameUs = b.t + 5000;
    CurrentReader r(b, hook);
    r.applySettings(settings("seq-id"));
    // the reader starts at 1.0 s; windows close at 2.0, 3.0, ...
    runTo(b, r, 2.5);
    CHECK_EQ(b.seqPathCalls, 0); // the first window of a run carries no "fseq", and nothing is read for it
    runTo(b, r, 4.5);
    CHECK_EQ(b.seqPathCalls, 1);
    CHECK(writeSeqFile(dir + "/" + A, id2, 9381, 25)); // a new render lands on the box while the old one plays
    runTo(b, r, 6.5);
    CHECK_EQ(b.seqPathCalls, 1); // read once: not per window
    b.seqPos = 0;                // A starts again: a new run, read again
    runTo(b, r, 8.5);
    CHECK_EQ(b.seqPathCalls, 2);
    b.seqName = B; // a file whose header does not match what FPP plays
    b.seqFrames = 6888;
    b.seqPos = 0;
    runTo(b, r, 10.5);
    CHECK_EQ(b.seqPathCalls, 3);
    b.seqName = C; // no such file
    b.seqPos = 0;
    runTo(b, r, 12.5);
    CHECK_EQ(b.seqPathCalls, 4);
    b.seqName = D; // not a plain file name: never turned into a path
    b.seqFrames = 9381;
    b.seqPos = 0;
    runTo(b, r, 14.5);
    CHECK_EQ(b.seqPathCalls, 4);
    b.seqName = A; // the board cannot say where its files are
    b.seqPos = 0;
    b.seqDir.clear();
    runTo(b, r, 16.2);
    CHECK_EQ(b.seqPathCalls, 5);

    auto msgs = b.on("/ports");
    CHECK_EQ(msgs.size(), (size_t)15);
    // window (closing second): "fseq" and its id
    const char* const none = "-";
    const std::string s1 = std::to_string(id1), s2 = std::to_string(id2);
    const char* want[15] = {
        none,        //  0 (2)  A starts in it
        s1.c_str(),  //  1 (3)
        s1.c_str(),  //  2 (4)
        s1.c_str(),  //  3 (5)  the file on the box was replaced; FPP still plays the old one
        s1.c_str(),  //  4 (6)
        none,        //  5 (7)  A starts again
        s2.c_str(),  //  6 (8)
        none,        //  7 (9)  B starts
        "",          //  8 (10) header says 7000 frames, FPP plays 6888: no id
        none,        //  9 (11) C starts
        "",          // 10 (12) no file
        none,        // 11 (13) D starts
        "",          // 12 (14) not a plain name
        none,        // 13 (15) A starts
        "",          // 14 (16) no folder
    };
    for (size_t i = 0; i < msgs.size() && i < 15; i++) {
        SeqSeen s = seqOf(msgs[i].payload);
        CHECK_EQ(s.has ? 1 : 0, want[i] == none ? 0 : 1);
        if (s.has && want[i] != none) {
            CHECK(s.id == want[i]);
            // with no id the key is not there at all
            CHECK_EQ(msgs[i].payload.find("\"id\":") != std::string::npos ? 1 : 0, *want[i] ? 1 : 0);
        }
    }
    if (msgs.size() > 6) {
        printf("  %s\n", msgs[6].payload.substr(0, msgs[6].payload.find(",\"ports\"")).c_str());
    }
    unlink((dir + "/" + A).c_str());
    unlink((dir + "/" + B).c_str());
    unlink((dir + "/" + D).c_str());
    rmdir(dir.c_str());
}

// What keeps the fields out even though a sequence plays without a break.
static void testSeqLeftOut() {
    printf("sequence position left out\n");
    for (int pass = 0; pass < 5; pass++) {
        HookSide hook;
        FakeBoard b;
        b.hook = &hook;
        b.addPort(1, 0, { str(0, 100, 100) });
        b.seqName = "Song.fseq";
        b.seqFrames = 9000;
        b.nextFrameUs = b.t + 5000;
        ReaderSettings s = settings("seq-out");
        bool expect = false;
        const char* what = "";
        if (pass == 0) {
            what = "sampling every 250 ms: every frame is still seen";
            s.sampleMs = 250;
            expect = true;
        } else if (pass == 1) {
            what = "sampling every 1000 ms: frames go by unseen";
            s.sampleMs = 1000;
        } else if (pass == 2) {
            what = "a name that is not UTF-8";
            b.seqName = "Feliz Navida\xF1.fseq";
        } else if (pass == 3) {
            what = "a name of 201 bytes";
            b.seqName = std::string(196, 'x') + ".fseq";
        } else {
            what = "a name of 200 bytes";
            b.seqName = std::string(195, 'x') + ".fseq";
            expect = true;
        }
        CurrentReader r(b, hook);
        r.applySettings(s);
        runTo(b, r, 5.2);
        auto msgs = b.on("/ports");
        CHECK(msgs.size() >= 3);
        int with = 0;
        for (size_t i = 1; i < msgs.size(); i++) {
            with += seqOf(msgs[i].payload).has ? 1 : 0;
            double ov = -1;
            CHECK(top(msgs[i].payload, "ov", &ov) && ov == 0);
        }
        printf("  %s: %d of %zu windows carry it\n", what, with, msgs.size() - 1);
        CHECK_EQ(with, expect ? (int)msgs.size() - 1 : 0);
    }
    CHECK(sendableSeqName("Carol_of_the_Bells.fseq") == "Carol_of_the_Bells.fseq");
    CHECK(sendableSeqName("/home/fpp/media/sequences/a.fseq") == "a.fseq");
    CHECK(sendableSeqName("No\xC3\xABl \xE2\x9D\x84 \xF0\x9F\x8E\x84.fseq") == "No\xC3\xABl \xE2\x9D\x84 \xF0\x9F\x8E\x84.fseq"); // 2, 3 and 4 byte characters
    CHECK(sendableSeqName("").empty());
    CHECK(sendableSeqName("folder/").empty());
    CHECK(sendableSeqName("a\tb.fseq").empty());         // a control character
    CHECK(sendableSeqName("a\x7F.fseq").empty());
    CHECK(sendableSeqName("a\xC3.fseq").empty());        // cut short
    CHECK(sendableSeqName("a\xC0\xAF.fseq").empty());    // overlong
    CHECK(sendableSeqName("a\xED\xA0\x80.fseq").empty()); // a surrogate
    CHECK(sendableSeqName("a\xF4\x90\x80\x80.fseq").empty()); // above U+10FFFF
    CHECK(sendableSeqName("a\x80.fseq").empty());        // a stray continuation byte
}

// The look at the box's sequence folder behind the "files" message.
static void testSeqFolder() {
    printf("sequence folder\n");
    std::string dir = tempDir();
    CHECK(!dir.empty());
    if (dir.empty()) {
        return;
    }
    const uint64_t idA = 1797025465607000ULL, idB = 1797025432191000ULL, idB2 = 1797206890495000ULL;
    // what belongs in the list
    CHECK(writeSeqFile(dir + "/B.fseq", idB, 9381, 25, 96));
    CHECK(writeSeqFile(dir + "/A Song.fseq", idA, 6888, 25, 200));
    CHECK(writeSeqFile(dir + "/Carol.fseq", 7, 100, 50, 64));
    std::array<uint8_t, 32> v1 = seqHead(9, 500, 50, "PSEQ", 1);
    CHECK(writeBytes(dir + "/old.fseq", v1.data(), 32)); // a version 1 header: listed with its size only
    CHECK(writeBytes(dir + "/tiny.fseq", v1.data(), 10)); // too short to have a header
    // what does not
    CHECK(writeBytes(dir + "/notes.txt", v1.data(), 10));
    CHECK(writeSeqFile(dir + "/UPPER.FSEQ", 1, 1, 25));
    CHECK(writeSeqFile(dir + "/B.fseq.replace", idB2, 9381, 25));  // FPP's upload, set aside while B plays
    CHECK(writeSeqFile(dir + "/Z.fseq.patch.0", 2, 2, 25));        // FPP's upload, a chunk
    CHECK(writeSeqFile(dir + "/.fseq", 3, 3, 25));                 // no name before the extension
    CHECK(writeSeqFile(dir + "/.hidden.fseq", 3, 3, 25));          // FPP's own list has no name that starts with a dot
    // "*.fseq" names that are counted but not listed
    CHECK(mkdir((dir + "/Folder.fseq").c_str(), 0700) == 0);
    CHECK(symlink("B.fseq", (dir + "/Link.fseq").c_str()) == 0);   // links are not followed
    CHECK(writeSeqFile(dir + "/Carol-box7.fseq", 8, 100, 50));     // this box's own copy of Carol: its name holds the host name
    CHECK(writeSeqFile(dir + "/a..b.fseq", 4, 4, 25));
    CHECK(writeSeqFile(dir + "/Navida\xF1.fseq", 5, 5, 25)); // not UTF-8
    uint8_t linkHead[kSeqHeadBytes];
    CHECK(readSeqFileHead(dir + "/B.fseq", linkHead));
    CHECK(!readSeqFileHead(dir + "/Link.fseq", linkHead)); // nor is a link opened

    SeqFolderWhere w;
    w.dir = dir;
    w.host = "box7";
    w.remote = true;
    SeqFolder f;
    FilesMsg m;
    CHECK(f.scan(w)); // the first look is always a change
    CHECK_EQ(f.count(), (size_t)5);
    f.fill(m);
    CHECK_EQ(m.cut, 5u);
    CHECK(m.files.size() == 5 && m.files[0].name == "A Song.fseq" && m.files[1].name == "B.fseq" && m.files[2].name == "Carol.fseq" &&
          m.files[3].name == "old.fseq" && m.files[4].name == "tiny.fseq"); // by name
    CHECK(m.files.size() == 5 && !m.files[0].head && m.files[0].bytes == 200); // a look reads no file
    int reads = 0;
    while (f.readNext()) {
        reads++;
        f.fill(m);
        int have = 0;
        for (const FileItem& it : m.files) {
            have += it.head ? 1 : 0;
        }
        CHECK(have <= reads); // one header per call
    }
    CHECK_EQ(reads, 5);
    f.fill(m);
    std::string j = filesJson(m);
    printf("  %s\n", j.c_str());
    {
        // every entry has the file's time, and it is this run's
        size_t mts = 0;
        long long now = (long long)time(nullptr);
        for (size_t p = j.find("\"mt\":"); p != std::string::npos; p = j.find("\"mt\":", p + 1)) {
            long long mt = atoll(j.c_str() + p + 5);
            CHECK(mt > now - 120 && mt <= now + 2);
            mts++;
        }
        CHECK_EQ(mts, (size_t)5);
    }
    j = noMt(j);
    CHECK(j == "{\"v\":1,\"cut\":5,\"files\":["
               "{\"name\":\"A Song.fseq\",\"id\":\"1797025465607000\",\"nf\":6888,\"st\":25,\"bytes\":200},"
               "{\"name\":\"B.fseq\",\"id\":\"1797025432191000\",\"nf\":9381,\"st\":25,\"bytes\":96},"
               "{\"name\":\"Carol.fseq\",\"id\":\"7\",\"nf\":100,\"st\":50,\"bytes\":64,\"alt\":1},"
               "{\"name\":\"old.fseq\",\"bytes\":32},"
               "{\"name\":\"tiny.fseq\",\"bytes\":10}]}");
    CHECK(j.find("box7") == std::string::npos); // the host name goes nowhere

    CHECK(!f.scan(w)); // nothing changed
    CHECK(!f.readNext());

    // FPP swaps the file it had set aside in: the same name, another file
    CHECK(rename((dir + "/B.fseq.replace").c_str(), (dir + "/B.fseq").c_str()) == 0);
    CHECK(f.scan(w));
    CHECK(f.readNext());  // B again
    CHECK(!f.readNext()); // and only B
    f.fill(m);
    CHECK(m.files.size() == 5 && m.files[1].id == std::to_string(idB2));
    CHECK(m.files.size() == 5 && m.files[0].head && m.files[0].id == std::to_string(idA)); // the others keep what was read

    // written again in place: a new size
    CHECK(writeSeqFile(dir + "/A Song.fseq", idA + 1, 7000, 25, 300));
    CHECK(f.scan(w));
    f.fill(m);
    CHECK(m.files.size() == 5 && m.files[0].bytes == 300 && !m.files[0].head); // its old header is not kept
    CHECK(f.readNext() && !f.readNext());
    f.fill(m);
    CHECK(m.files.size() == 5 && m.files[0].id == std::to_string(idA + 1) && m.files[0].frames == 7000);

    // touched: a new time and nothing else. The header is read again and the time is sent.
    CHECK(setMtime(dir + "/Carol.fseq", 1700000000));
    CHECK(f.scan(w));
    CHECK(f.readNext() && !f.readNext());
    f.fill(m);
    CHECK(filesJson(m).find("{\"name\":\"Carol.fseq\",\"id\":\"7\",\"nf\":100,\"st\":50,\"bytes\":64,\"mt\":1700000000,\"alt\":1}") != std::string::npos);
    CHECK(!f.scan(w));

    // renamed, removed, added
    CHECK(rename((dir + "/old.fseq").c_str(), (dir + "/older.fseq").c_str()) == 0);
    CHECK(f.scan(w));
    CHECK(unlink((dir + "/tiny.fseq").c_str()) == 0);
    CHECK(f.scan(w));
    CHECK_EQ(f.count(), (size_t)4);
    CHECK(writeSeqFile(dir + "/New.fseq", 11, 10, 25));
    CHECK(f.scan(w));
    CHECK(!f.scan(w));
    while (f.readNext()) {
    }

    // not a remote: FPP does not look for the host-specific copy, so Carol is
    // the file it plays. The copy is still not listed.
    w.remote = false;
    CHECK(f.scan(w));
    f.fill(m);
    j = filesJson(m);
    CHECK(j.find("\"alt\"") == std::string::npos && j.find("box7") == std::string::npos);
    CHECK(!f.readNext()); // a flag alone needs no file read
    f.fill(m);
    CHECK_EQ(m.cut, 5u);
    // another host name: the copy is an ordinary file of that name now
    w.host = "box8";
    CHECK(f.scan(w));
    CHECK_EQ(f.count(), (size_t)6);
    f.fill(m);
    CHECK_EQ(m.cut, 4u);
    // a file named for the host and nothing else is not listed either
    CHECK(writeSeqFile(dir + "/-box8.fseq", 12, 10, 25));
    CHECK(writeSeqFile(dir + "/_box8.fseq", 12, 10, 25));
    CHECK(f.scan(w));
    CHECK_EQ(f.count(), (size_t)6);
    f.fill(m);
    CHECK_EQ(m.cut, 6u);
    CHECK(filesJson(m).find("box8") == std::string::npos);

    // A folder that cannot be opened is not an empty one: the look says so,
    // and what was known stays as it was.
    CHECK(f.opened());
    SeqFolderWhere gone;
    gone.dir = dir + "/nowhere";
    CHECK(!f.scan(gone));
    CHECK(!f.opened());
    CHECK_EQ(f.count(), (size_t)6);
    CHECK(!f.scan(w)); // back again, nothing different
    CHECK(f.opened());
    CHECK_EQ(f.count(), (size_t)6);
    SeqFolder never;
    CHECK(!never.scan(gone));
    CHECK(!never.opened());
    CHECK_EQ(never.count(), (size_t)0);
    removeAll(dir + "/Folder.fseq");
    removeAll(dir);

    // more files than are followed
    dir = tempDir();
    CHECK(!dir.empty());
    if (dir.empty()) {
        return;
    }
    std::array<uint8_t, 32> h = seqHead(1, 2, 25);
    bool made = true;
    for (int i = 0; i < (int)SeqFolder::kMaxFiles + 7; i++) {
        char name[32];
        snprintf(name, sizeof(name), "/s%04d.fseq", i);
        made = made && writeBytes(dir + name, h.data(), 32);
    }
    CHECK(made);
    SeqFolder big;
    w = SeqFolderWhere();
    w.dir = dir;
    CHECK(big.scan(w));
    CHECK_EQ(big.count(), SeqFolder::kMaxFiles);
    big.fill(m);
    CHECK_EQ(m.cut, 7u);
    while (big.readNext()) {
    }
    big.fill(m);
    j = filesJson(m);
    CHECK(j.size() <= kFilesMaxBytes);
    // 1000 followed, as many listed as fit, the rest counted
    double cut = 0;
    CHECK(top(j, "cut", &cut));
    size_t listed = 0;
    for (size_t p = j.find("{\"name\""); p != std::string::npos; p = j.find("{\"name\"", p + 1)) {
        listed++;
    }
    printf("  %d files in the folder: %zu listed in %zu bytes, cut %d\n", (int)SeqFolder::kMaxFiles + 7, listed, j.size(), (int)cut);
    CHECK(listed > 100 && listed + (size_t)cut == SeqFolder::kMaxFiles + 7);
    CHECK(j.compare(j.size() - 3, 3, "}]}") == 0);
    // the first by name, whatever order the folder gave them in
    char nameAt[40];
    snprintf(nameAt, sizeof(nameAt), "\"s%04d.fseq\"", (int)listed - 1);
    CHECK(j.find("\"s0000.fseq\"") != std::string::npos && j.find(nameAt) != std::string::npos);
    snprintf(nameAt, sizeof(nameAt), "\"s%04d.fseq\"", (int)listed);
    CHECK(j.find(nameAt) == std::string::npos);
    CHECK(m.files.size() == SeqFolder::kMaxFiles && m.files.front().name == "s0000.fseq" && m.files.back().name == "s0999.fseq");
    removeAll(dir);
}

// The "files" message as the reader sends it.
static void testFilesMessage() {
    printf("files message\n");
    std::string dir = tempDir();
    CHECK(!dir.empty());
    if (dir.empty()) {
        return;
    }
    CHECK(writeSeqFile(dir + "/Carol_of_the_Bells.fseq", 1797025432191000ULL, 9381, 25, 4096));
    CHECK(writeSeqFile(dir + "/Feels Like Joy.fseq", 1797025465607000ULL, 6888, 25, 2048));
    CHECK(writeSeqFile(dir + "/BarsTest.fseq", 1795676583645000ULL, 1200, 25, 512));
    auto sec = [](const Pub& p) { return (double)p.at / 1e6; };
    {
        HookSide hook;
        FakeBoard b;
        b.hook = &hook;
        b.filesDir = dir;
        b.addPort(1, 0, { str(0, 100, 100) });
        CurrentReader r(b, hook);
        r.applySettings(settings("files-test"));
        // The reader starts at 1.0 s and looks at the folder at once. The
        // folder has to be still for 3 s; then one header per pass.
        runTo(b, r, 3.9);
        CHECK(b.on("/files").empty());
        runTo(b, r, 4.6);
        auto fs = b.on("/files");
        CHECK_EQ(fs.size(), (size_t)1);
        if (fs.size() == 1) {
            printf("  at %.2f s: %s\n", sec(fs[0]), fs[0].payload.c_str());
            CHECK(fs[0].topic == "portreporter/files-test/files");
            CHECK(fs[0].retain && fs[0].qos == 1);
            CHECK(sec(fs[0]) >= 4.0 + 3 * 0.045 && sec(fs[0]) < 4.4); // three headers, one per pass
            CHECK(noMt(fs[0].payload) == "{\"v\":1,\"files\":["
                                   "{\"name\":\"BarsTest.fseq\",\"id\":\"1795676583645000\",\"nf\":1200,\"st\":25,\"bytes\":512},"
                                   "{\"name\":\"Carol_of_the_Bells.fseq\",\"id\":\"1797025432191000\",\"nf\":9381,\"st\":25,\"bytes\":4096},"
                                   "{\"name\":\"Feels Like Joy.fseq\",\"id\":\"1797025465607000\",\"nf\":6888,\"st\":25,\"bytes\":2048}]}");
        }
        runTo(b, r, 10.2);
        CHECK_EQ(b.on("/files").size(), (size_t)1); // nothing changed, nothing sent

        // a new file lands
        CHECK(writeSeqFile(dir + "/New Song.fseq", 42, 4000, 25, 1000));
        runTo(b, r, 13.1);
        CHECK_EQ(b.on("/files").size(), (size_t)1); // not before it has been still for 3 s
        runTo(b, r, 15.0);
        fs = b.on("/files");
        CHECK_EQ(fs.size(), (size_t)2);
        if (fs.size() == 2) {
            printf("  a file added at 10.2 s is announced at %.2f s\n", sec(fs[1]));
            CHECK(sec(fs[1]) > 13.2 && sec(fs[1]) < 14.5);
            CHECK(noMt(fs[1].payload).find("{\"name\":\"New Song.fseq\",\"id\":\"42\",\"nf\":4000,\"st\":25,\"bytes\":1000}") != std::string::npos);
        }

        // an upload that takes 6 s: the file grows, with its header already in place
        CHECK(writeSeqFile(dir + "/Upload.fseq", 77, 3000, 25, 1000));
        for (int i = 0; i < 12; i++) {
            runTo(b, r, 16.0 + 0.5 * i);
            CHECK(appendBytes(dir + "/Upload.fseq", 1000));
        }
        runTo(b, r, 24.4); // last write at 21.5 s
        CHECK_EQ(b.on("/files").size(), (size_t)2); // not announced while it grows, nor in the 3 s after
        runTo(b, r, 26.5);
        fs = b.on("/files");
        CHECK_EQ(fs.size(), (size_t)3);
        if (fs.size() == 3) {
            printf("  a file written until 21.5 s is announced at %.2f s\n", sec(fs[2]));
            CHECK(noMt(fs[2].payload).find("{\"name\":\"Upload.fseq\",\"id\":\"77\",\"nf\":3000,\"st\":25,\"bytes\":13000}") != std::string::npos);
        }

        // removed and renamed
        CHECK(unlink((dir + "/New Song.fseq").c_str()) == 0);
        CHECK(rename((dir + "/Upload.fseq").c_str(), (dir + "/Renamed.fseq").c_str()) == 0);
        runTo(b, r, 32.0);
        fs = b.on("/files");
        CHECK_EQ(fs.size(), (size_t)4);
        if (fs.size() == 4) {
            CHECK(fs[3].payload.find("New Song") == std::string::npos && fs[3].payload.find("Upload") == std::string::npos);
            CHECK(noMt(fs[3].payload).find("{\"name\":\"Renamed.fseq\",\"id\":\"77\",\"nf\":3000,\"st\":25,\"bytes\":13000}") != std::string::npos);
        }

        // sent again every five minutes, the same text
        runTo(b, r, 340.0);
        fs = b.on("/files");
        CHECK_EQ(fs.size(), (size_t)5);
        CHECK(fs.size() == 5 && fs[4].payload == fs[3].payload && sec(fs[4]) > 329.0 && sec(fs[4]) < 334.0);

        // and when the broker connection comes back
        b.conn = false;
        runTo(b, r, 345.0);
        b.conn = true;
        runTo(b, r, 347.0);
        fs = b.on("/files");
        CHECK_EQ(fs.size(), (size_t)6);
        CHECK(fs.size() == 6 && fs[5].payload == fs[3].payload);

        // a change while the broker is away goes out when it is back
        b.conn = false;
        CHECK(writeSeqFile(dir + "/While Away.fseq", 5, 50, 25, 100));
        runTo(b, r, 360.0);
        CHECK_EQ(b.on("/files").size(), (size_t)6);
        b.conn = true;
        runTo(b, r, 362.0);
        fs = b.on("/files");
        CHECK_EQ(fs.size(), (size_t)7);
        CHECK(fs.size() == 7 && fs[6].payload.find("While Away.fseq") != std::string::npos);

        // a new board id: the old topic's retained list is removed, the new one gets the list
        r.applySettings(settings("files-moved"));
        runTo(b, r, 370.0);
        fs = b.on("/files");
        CHECK_EQ(fs.size(), (size_t)9);
        if (fs.size() == 9) {
            CHECK(fs[7].topic == "portreporter/files-test/files" && fs[7].payload.empty() && fs[7].retain);
            CHECK(fs[8].topic == "portreporter/files-moved/files" && fs[8].payload == fs[6].payload && fs[8].retain);
        }
        // the ports and config messages are as they were
        CHECK(!b.on("/ports").empty() && b.on("/ports").back().payload.find("\"files\"") == std::string::npos);

        // The folder cannot be opened for a while (media not mounted): that
        // is not "no files". Nothing is said, and the list that went out stays.
        std::string off = dir + ".off";
        CHECK(rename(dir.c_str(), off.c_str()) == 0);
        runTo(b, r, 380.0);
        CHECK_EQ(b.on("/files").size(), (size_t)9);
        // back as it was: still nothing new to say
        CHECK(rename(off.c_str(), dir.c_str()) == 0);
        runTo(b, r, 390.0);
        CHECK_EQ(b.on("/files").size(), (size_t)9);
        // away again, and back with one more file: that is announced
        CHECK(rename(dir.c_str(), off.c_str()) == 0);
        runTo(b, r, 395.0);
        CHECK(writeSeqFile(off + "/After.fseq", 6, 60, 25, 100));
        CHECK(rename(off.c_str(), dir.c_str()) == 0);
        runTo(b, r, 402.0);
        fs = b.on("/files");
        CHECK_EQ(fs.size(), (size_t)10);
        CHECK(fs.size() == 10 && fs[9].payload.find("After.fseq") != std::string::npos && fs[9].payload.find("While Away.fseq") != std::string::npos);
    }
    removeAll(dir);

    // a box whose folder cannot be opened from the start sends no list at all
    {
        HookSide hook;
        FakeBoard b;
        b.hook = &hook;
        b.filesDir = dir + "/nowhere";
        b.addPort(1, 0, { str(0, 100, 100) });
        CurrentReader r(b, hook);
        r.applySettings(settings("files-none"));
        runTo(b, r, 12.0);
        CHECK(b.on("/files").empty());
        CHECK(!b.on("/ports").empty());
    }

    // 40 files: one header per pass, so the list is 40 passes later
    dir = tempDir();
    CHECK(!dir.empty());
    if (dir.empty()) {
        return;
    }
    for (int i = 0; i < 40; i++) {
        char name[32];
        snprintf(name, sizeof(name), "/Song %02d.fseq", i);
        CHECK(writeSeqFile(dir + name, 1000 + (uint64_t)i, 100, 25));
    }
    for (int pass = 0; pass < 2; pass++) {
        HookSide hook;
        FakeBoard b;
        b.hook = &hook;
        b.filesDir = dir;
        b.addPort(1, 0, { str(0, 100, 100) });
        CurrentReader r(b, hook);
        ReaderSettings s = settings("files-many");
        if (pass == 1) {
            s.sampleMs = 1000; // one pass a second: the look and one header share a pass
        }
        r.applySettings(s);
        runTo(b, r, pass == 0 ? 7.0 : 50.0);
        auto fs = b.on("/files");
        CHECK_EQ(fs.size(), (size_t)1);
        if (fs.size() == 1) {
            printf("  40 files, a sample every %d ms: listed at %.2f s, %zu bytes\n", s.sampleMs, sec(fs[0]), fs[0].payload.size());
            if (pass == 0) {
                CHECK(sec(fs[0]) >= 4.0 + 40 * 0.045 && sec(fs[0]) < 6.6);
            } else {
                CHECK(sec(fs[0]) >= 4.0 + 39 && sec(fs[0]) < 47.0);
            }
            CHECK(noMt(fs[0].payload).find("{\"name\":\"Song 39.fseq\",\"id\":\"1039\",\"nf\":100,\"st\":25,\"bytes\":96}]}") != std::string::npos);
        }
    }
    removeAll(dir);

    // a board that cannot say where its folder is sends no such message
    {
        HookSide hook;
        FakeBoard b;
        b.hook = &hook;
        b.addPort(1, 0, { str(0, 100, 100) });
        CurrentReader r(b, hook);
        r.applySettings(settings("files-none"));
        runTo(b, r, 320.0);
        CHECK(b.on("/files").empty());
        CHECK(!b.on("/config").empty());
    }
}

static void testThread() {
    printf("reader as a real thread\n");
    // the real clock here, so only that it starts, publishes and stops
    struct Live : FakeBoard {
        std::mutex m;
        int64_t nowUs() override {
            return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
        void readCurrents(std::vector<float>& out) override { out.assign(slotList.size(), 123.0f); }
        void lockGroup(int) override {}
        bool publish(const std::string& topic, const std::string& payload, bool retain, int qos) override {
            std::lock_guard<std::mutex> lk(m);
            return FakeBoard::publish(topic, payload, retain, qos);
        }
        void log(int, const std::string&) override {}
    };
    HookSide hook;
    Live b;
    b.hook = &hook;
    b.addPort(1, 0, { str(0, 50) });
    std::vector<uint8_t> data(1000, 200);
    {
        CurrentReader r(b, hook);
        ReaderSettings s = settings("thread-test");
        s.windowMs = 250;
        s.sampleMs = 20;
        r.applySettings(s);
        r.start();
        const std::string names[2] = { "first.fseq", "a second sequence with a longer name.fseq" };
        for (int i = 0; i < 40; i++) {
            hook.onFrame(data.data(), b.nowUs(), lab(names[i / 20], (uint32_t)(i % 20), 20));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        r.requestStop();
        for (int i = 0; i < 200 && !r.finished(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(r.finished());
        r.join();
    }
    hook.onFrame(data.data(), 1); // harmless after the reader is gone
    std::lock_guard<std::mutex> lk(b.m);
    auto msgs = b.on("/ports");
    CHECK(msgs.size() >= 2);
    if (!msgs.empty()) {
        double v = 0;
        CHECK(field(msgs.back().payload, 1, "ma", &v) && v == 123);
        CHECK(field(msgs.back().payload, 1, "r", &v) && v == 50 * 80);
        CHECK(field(msgs.back().payload, 1, "mx", &v) && v == 50 * 80);
        int with = 0;
        for (const Pub& p : msgs) {
            SeqSeen s = seqOf(p.payload);
            with += s.has ? 1 : 0;
            CHECK(!s.has || s.name == "first.fseq" || s.name == "a second sequence with a longer name.fseq");
            CHECK(!s.has || (s.nf == 20 && s.f0 <= s.f1 && s.f1 < 20));
        }
        printf("  %d of %zu windows carry a sequence position\n", with, msgs.size());
    }
}

static void testPayload() {
    printf("payload text\n");
    CHECK(validBoardId("lawn-n-1"));
    CHECK(validBoardId("a"));
    CHECK(!validBoardId(""));
    CHECK(!validBoardId("Lawn"));
    CHECK(!validBoardId("lawn_n"));
    CHECK(!validBoardId("-lawn"));
    CHECK(!validBoardId("lawn-"));
    CHECK(!validBoardId("lawn--n"));
    CHECK(!validBoardId("fpp.local"));
    CHECK(!validBoardId("a/b"));
    CHECK(!validBoardId("a#"));
    CHECK(!validBoardId(std::string(49, 'a')));
    CHECK(validTopicPrefix("show/ports"));
    CHECK(validTopicPrefix("portreporter"));
    CHECK(!validTopicPrefix("show/"));
    CHECK(!validTopicPrefix("/show"));
    CHECK(!validTopicPrefix("show/+/x"));
    CHECK(!validTopicPrefix("show/#"));
    CHECK(!validTopicPrefix(""));

    WindowMsg m;
    m.seq = 18342;
    m.tsMs = 1796850000123LL;
    m.winMs = 1000;
    m.cfg = "9f3a1c2e";
    m.frames = 40;
    m.readMs = 6.24;
    PortWindow a;
    a.port = 1;
    a.on = 1;
    a.ok = 1;
    a.n = 20;
    a.ma = 1568.249;
    a.rgb = true;
    a.r = 41250;
    a.g = 38811.04;
    a.b = 20164.96;
    a.mx = 58730.44;
    PortWindow c;
    c.port = 2;
    c.on = 0;
    c.n = 0;
    PortWindow d;
    d.port = 3;
    d.n = 4;
    d.ma = -0.04;
    m.ports = { a, c, d };
    std::string j = portsJson(m);
    printf("  %s\n", j.c_str());
    CHECK(j == "{\"v\":1,\"seq\":18342,\"ts\":1796850000123,\"win\":1000,\"cfg\":\"9f3a1c2e\",\"frames\":40,\"test\":0,\"rd\":6.2,"
               "\"ports\":[{\"p\":1,\"on\":1,\"ok\":1,\"n\":20,\"ma\":1568.2,\"r\":41250,\"g\":38811,\"b\":20165,\"mx\":58730.4},"
               "{\"p\":2,\"on\":0,\"n\":0},{\"p\":3,\"n\":4,\"ma\":0}]}");

    // the same window with the optional fields
    m.ov = 2;
    m.hasSeq = true;
    m.seqName = "Carol \"of\" the Bells.fseq";
    m.seqFrames = 9381;
    m.seqStepMs = 25;
    m.f0 = 1200;
    m.f1 = 1239;
    m.sf = { { -1, 1, 3 }, { 0, 2 } };
    j = portsJson(m);
    printf("  %s\n", j.c_str());
    CHECK(j == "{\"v\":1,\"seq\":18342,\"ts\":1796850000123,\"win\":1000,\"cfg\":\"9f3a1c2e\",\"frames\":40,\"test\":0,\"rd\":6.2,\"ov\":2,"
               "\"fseq\":{\"name\":\"Carol \\\"of\\\" the Bells.fseq\",\"nf\":9381,\"st\":25,\"f0\":1200,\"f1\":1239,\"sf\":[[-1,1,3],[0,2]]},"
               "\"ports\":[{\"p\":1,\"on\":1,\"ok\":1,\"n\":20,\"ma\":1568.2,\"r\":41250,\"g\":38811,\"b\":20165,\"mx\":58730.4},"
               "{\"p\":2,\"on\":0,\"n\":0},{\"p\":3,\"n\":4,\"ma\":0}]}");
    m.sf = { {} }; // a group with no samples this window
    CHECK(portsJson(m).find("\"sf\":[[]]},\"ports\"") != std::string::npos);
    m.seqId = "18446744073709551615"; // the render id is a string: it does not fit a JSON number
    CHECK(portsJson(m).find("\"fseq\":{\"name\":\"Carol \\\"of\\\" the Bells.fseq\",\"id\":\"18446744073709551615\",\"nf\":9381,\"st\":25,") != std::string::npos);

    ConfigMsg cm;
    cm.cfg = "9f3a1c2e";
    cm.fpp = "10.4";
    cm.cape = "K32-\"Max\"\n";
    cm.groups = 2;
    cm.winMs = 1000;
    cm.sampleMs = 50;
    cm.ports = { ConfigPort{ 1, 600, 0 } };
    std::string cj = configJson(cm);
    printf("  %s\n", cj.c_str());
    // the cape's name and FPP's version: printable ASCII only, 64 characters at most
    CHECK(cj == "{\"v\":1,\"cfg\":\"9f3a1c2e\",\"fpp\":\"10.4\",\"cape\":\"K32-\\\"Max\\\"\",\"groups\":2,\"win\":1000,\"sample\":50,\"proc\":0,"
                "\"ports\":[{\"p\":1,\"px\":600,\"nul\":0}]}");
    {
        ConfigMsg odd = cm;
        odd.fpp = std::string(300, 'v');
        odd.cape = "K8\xC3\xA9\x01-Max\x7F";
        std::string oj = configJson(odd);
        CHECK(oj.find("\"fpp\":\"" + std::string(64, 'v') + "\",") != std::string::npos);
        CHECK(oj.find("\"cape\":\"K8-Max\",") != std::string::npos);
    }
    cm.ports[0].group = 1;
    CHECK(configJson(cm).find("\"ports\":[{\"p\":1,\"px\":600,\"nul\":0,\"g\":1}]}") != std::string::npos);

    // the files message
    FilesMsg fm;
    CHECK(filesJson(fm) == "{\"v\":1,\"files\":[]}");
    FileItem f1;
    f1.name = "Carol \"of\" the Bells.fseq";
    f1.bytes = 70512345;
    f1.head = true;
    f1.id = "18446744073709551615";
    f1.frames = 4294967295u;
    f1.stepMs = 255;
    f1.mtime = 1797206890;
    FileItem f2;
    f2.name = "plain.fseq";
    f2.bytes = 5000000000ULL; // more than 32 bits
    f2.mtime = -5;            // a time before 1970 is sent as 0
    f2.alt = true;
    fm.files = { f1, f2 };
    fm.cut = 3;
    std::string fj = filesJson(fm);
    printf("  %s\n", fj.c_str());
    CHECK(fj == "{\"v\":1,\"cut\":3,\"files\":["
                "{\"name\":\"Carol \\\"of\\\" the Bells.fseq\",\"id\":\"18446744073709551615\",\"nf\":4294967295,\"st\":255,\"bytes\":70512345,\"mt\":1797206890},"
                "{\"name\":\"plain.fseq\",\"bytes\":5000000000,\"mt\":0,\"alt\":1}]}");
    // never longer than the cap: the names that do not fit are left off the end and counted
    // (room is kept for the longest "cut" there can be: 9 bytes more than this one's)
    CHECK(filesJson(fm, fj.size() + 9) == fj);
    std::string cutOne = filesJson(fm, fj.size() + 8);
    CHECK(cutOne.size() < fj.size() && cutOne.find("plain.fseq") == std::string::npos && cutOne.find("\"cut\":4,") != std::string::npos);
    CHECK(filesJson(fm, 40) == "{\"v\":1,\"cut\":5,\"files\":[]}");
    // the longest name there can be, every byte of it needing an escape
    FileItem worst = f1;
    worst.name = std::string(195, '"') + ".fseq";
    worst.alt = true;
    fm.files.assign(200, worst);
    fm.cut = 0;
    fj = filesJson(fm);
    double cut = 0;
    CHECK(fj.size() <= kFilesMaxBytes && top(fj, "cut", &cut) && cut > 150 && cut < 175);
    printf("  the worst entry is %zu bytes: %d of them fit\n", (fj.size() - 40) / (200 - (size_t)cut), 200 - (int)cut);
}

// Rough cost of the per-frame work for a full K32-Max (not a pass/fail check).
static void benchSum() {
    std::vector<PortCfg> cfg;
    for (int p = 0; p < 28; p++) {
        cfg.push_back(port(p + 1, { str(p * 1800, 600) }));
    }
    auto m = PortMap::build(cfg, 200000);
    std::vector<uint8_t> d(200000, 77);
    std::vector<uint32_t> out(m->values());
    auto t0 = std::chrono::steady_clock::now();
    uint64_t sink = 0;
    const int rounds = 2000;
    for (int i = 0; i < rounds; i++) {
        d[i % 1000] = (uint8_t)i;
        m->sum(d.data(), out.data());
        sink += out[0];
    }
    double us = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count() / 1000.0 / rounds;
    printf("per-frame sums, %zu channels: %.1f us on this machine (%llu)\n", m->channelsPerFrame(), us, (unsigned long long)sink);
}

int main() {
    testLut();
    testPortMap();
    testRing();
    testRingThreads();
    testSwapThreads();
    testPayload();
    testReaderOneGroup();
    testReaderTwoGroups();
    testPairing();
    testTestModes();
    testMuxFreshness();
    testWindowLength();
    testConfigChange();
    testRetainedEdges();
    testTopicPrefix();
    testSeqTracker();
    testSeqThreads();
    testSeqWindows();
    testSeqTwoGroups();
    testSeqLeftOut();
    testSeqFile();
    testSeqId();
    testSeqFolder();
    testFilesMessage();
    testThread();
    benchSum();
    printf("\n%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
