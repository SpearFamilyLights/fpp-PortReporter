// fpp-PortReporter: per-port current against per-port colour sums, over MQTT.
//
// This is the only file that touches FPP. It does three things:
//   - the per-frame hook hands the frame to HookSide (sums only, no waiting);
//   - FppBoard answers the reader thread's questions using FPP's own classes;
//   - the plugin class carries settings in and shuts the thread down.
// The logic lives in the other files, which build and test without FPP.
//
// Written against FPP 10.4 (plugin API 6).

#include "fpp-pch.h"

#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "OutputMonitor.h"
#include "Plugin.h"
#include "Sequence.h"
#include "channeltester/ChannelTester.h"
#include "common.h"
#include "effects.h"
#include "fppversion.h"
#include "log.h"
#include "mqtt.h"
#include "overlays/PixelOverlay.h"
#include "settings.h"

#include "BoardIO.h"
#include "CurrentReader.h"
#include "FrameSums.h"

using namespace portreporter;

namespace {

const char* const PLUGIN_NAME = "fpp-PortReporter";

inline int64_t monotonicUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// "Port 12" -> 12. 0 if the name does not end in a number.
int portNumberFromName(const std::string& name) {
    size_t end = name.size();
    size_t start = end;
    while (start > 0 && name[start - 1] >= '0' && name[start - 1] <= '9') {
        start--;
    }
    if (start == end || end - start > 4) {
        return 0;
    }
    return atoi(name.c_str() + start);
}

// Channels per node, as FPP's ColorOrderFromString (FPP 10.4) has it: "W" is
// one, the twelve orders of R, G and B with a W in front or behind are four,
// and every other text, known or not, is three.
int channelsFor(const std::string& colorOrder) {
    if (colorOrder == "W") {
        return 1;
    }
    if (colorOrder.size() == 4 && (colorOrder[0] == 'W' || colorOrder[3] == 'W')) {
        const char* rgb = colorOrder.c_str() + (colorOrder[0] == 'W' ? 1 : 0);
        bool r = false, g = false, b = false;
        for (int i = 0; i < 3; i++) {
            r = r || rgb[i] == 'R';
            g = g || rgb[i] == 'G';
            b = b || rgb[i] == 'B';
        }
        if (r && g && b) {
            return 4;
        }
    }
    return 3;
}

uint64_t fileStamp(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        return 0x9e3779b97f4a7c15ULL;
    }
    uint64_t v = (uint64_t)st.st_mtim.tv_sec * 1000000007ULL;
    v ^= (uint64_t)st.st_mtim.tv_nsec * 31ULL;
    v ^= (uint64_t)st.st_size << 20;
    return v;
}

class FppBoard : public BoardIO {
public:
    FppBoard() :
        stringsPath(FPP_DIR_CONFIG("/co-bbbStrings.json")),
        processorsPath(FPP_DIR_CONFIG("/outputprocessors.json")),
        sequenceDir(FPP_DIR_SEQUENCE("")) {}

    int64_t nowUs() override { return monotonicUs(); }

    int64_t wallMs() override {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    uint32_t maxChannels() override { return FPPD_MAX_CHANNELS; }

    bool loadStrings(StringsFile& out) override {
        out = StringsFile();
        try {
            if (!FileExists(stringsPath)) {
                return true; // no string outputs on this board: no ports, and that is an answer
            }
            Json::Value root;
            if (!LoadJsonFromFile(stringsPath, root) || !root.isObject()) {
                return false;
            }
            const Json::Value& outputs = root["channelOutputs"];
            for (Json::ArrayIndex i = 0; i < outputs.size(); i++) {
                const Json::Value& o = outputs[i];
                if (!o.isObject() || !o["outputs"].isArray()) {
                    continue;
                }
                if (o.isMember("enabled") && o["enabled"].asInt() == 0) {
                    continue;
                }
                if (out.cape.empty() && o.isMember("subType")) {
                    out.cape = o["subType"].asString();
                }
                const Json::Value& ports = o["outputs"];
                for (Json::ArrayIndex p = 0; p < ports.size(); p++) {
                    const Json::Value& pj = ports[p];
                    if (!pj.isObject() || !pj.isMember("portNumber")) {
                        continue;
                    }
                    PortCfg pc;
                    pc.port = pj["portNumber"].asInt() + 1;
                    const Json::Value& vss = pj["virtualStrings"];
                    for (Json::ArrayIndex v = 0; v < vss.size(); v++) {
                        const Json::Value& vj = vss[v];
                        StringCfg s;
                        s.startChannel = vj["startChannel"].asInt();
                        s.pixelCount = vj["pixelCount"].asInt();
                        s.groupCount = vj["groupCount"].asInt();
                        s.startNulls = vj["nullNodes"].asInt();
                        s.endNulls = vj.isMember("endNulls") ? vj["endNulls"].asInt() : 0;
                        s.brightness = vj["brightness"].asInt();
                        s.gamma = atof(vj["gamma"].asString().c_str());
                        s.channelsPerNode = channelsFor(vj["colorOrder"].asString());
                        pc.strings.push_back(s);
                    }
                    if (!pc.strings.empty()) {
                        out.ports.push_back(pc);
                    }
                }
            }
        } catch (const std::exception& e) {
            LogWarn(VB_PLUGIN, "PortReporter: could not read the string config: %s\n", e.what());
            out = StringsFile();
            return false;
        }
        try {
            Json::Value root;
            if (FileExists(processorsPath) && LoadJsonFromFile(processorsPath, root) && root.isObject()) {
                const Json::Value& procs = root["outputProcessors"];
                for (Json::ArrayIndex i = 0; i < procs.size(); i++) {
                    if (procs[i].isObject() && procs[i]["active"].asInt() != 0) {
                        out.procs++;
                    }
                }
            }
        } catch (const std::exception&) {
            // leave the count at what we have
        }
        return true;
    }

    uint64_t stringsStamp() override {
        return fileStamp(stringsPath) * 3 + fileStamp(processorsPath);
    }

    int groupCount() override { return OutputMonitor::INSTANCE.getGroupCount(); }

    // FPP keeps its ports in a list indexed by port number with gaps, and a
    // sensor read returns one value per filled entry, in order. The filled
    // entries are found by asking which group each index belongs to; -1 is
    // the group FPP gives its smart receiver ports.
    void slots(std::vector<SlotInfo>& out) override {
        out.clear();
        int groups = OutputMonitor::INSTANCE.getGroupCount();
        for (int slot = 0; slot < 256; slot++) {
            for (int g = -1; g < groups; g++) {
                if (OutputMonitor::INSTANCE.isPortInGroup(g, slot)) {
                    SlotInfo s;
                    s.slot = slot;
                    s.group = g;
                    out.push_back(s);
                    break;
                }
            }
        }
    }

    void lockGroup(int group) override { OutputMonitor::INSTANCE.lockToGroup(group); }

    void readCurrents(std::vector<float>& out) override { out = OutputMonitor::INSTANCE.GetPortCurrentValues(); }

    void portStates(std::vector<PortState>& out) override {
        out.clear();
        try {
            Json::Value arr(Json::arrayValue);
            OutputMonitor::INSTANCE.GetCurrentPortStatusJson(arr);
            for (Json::ArrayIndex i = 0; i < arr.size(); i++) {
                const Json::Value& v = arr[i];
                PortState st;
                st.port = portNumberFromName(v["name"].asString());
                if (st.port <= 0) {
                    continue;
                }
                bool smart = v.isMember("smartReceivers") && v["smartReceivers"].asBool();
                st.sensor = !smart && v.isMember("ma");
                if (v.isMember("enabled")) {
                    st.on = v["enabled"].asBool() ? 1 : 0;
                }
                if (v.isMember("status")) {
                    st.ok = v["status"].asBool() ? 1 : 0;
                }
                out.push_back(st);
            }
        } catch (const std::exception& e) {
            LogWarn(VB_PLUGIN, "PortReporter: could not read the port status: %s\n", e.what());
            out.clear();
        }
    }

    int testMode() override {
        if (!ChannelTester::INSTANCE.Testing()) {
            return 0;
        }
        try {
            Json::Value v = ChannelTester::INSTANCE.GetStatusJson();
            if (v.isObject() && v["mode"].asString() == "Outputs") {
                // 999 is the pixel count test, the one output test that drives
                // the current-sensor mux itself (PixelCountStringTester.cpp).
                return v.get("type", 0).asInt() == 999 ? 3 : 2;
            }
        } catch (const std::exception&) {
            return 3; // cannot tell which test: keep off the mux
        }
        return 1;
    }

    // The file FPP opened for this name, found the way Sequence::OpenSequenceFile
    // (FPP 10.4) finds it: <media>/sequences/<name>, or on a remote the box's
    // own <name>-<host name>.fseq (or _<host name>) beside it when there is
    // one. The host name is used for that look-up only and goes nowhere.
    // The caller has checked that the name is a plain file name.
    std::string seqFilePath(const std::string& name) override {
        std::string path = sequenceDir + "/" + name;
        if (getFPPmode() == REMOTE_MODE) {
            std::string own = path;
            if (CheckForHostSpecificFile(getSetting("HostName"), own)) {
                // FPP skips this look-up when it falls back to fallback.fseq
                // by itself, and the name cannot say which case this is.
                return name == "fallback.fseq" ? std::string() : own;
            }
        }
        return path;
    }

    // For the list of the box's own sequence files. The host name only tells
    // the box's host-specific copies apart and goes nowhere.
    bool seqFolder(SeqFolderWhere& out) override {
        out.dir = sequenceDir;
        out.host = getSetting("HostName");
        out.remote = getFPPmode() == REMOTE_MODE;
        return true;
    }

    bool connected() override { return mqtt && mqtt->IsConnected(); }

    // An absolute topic, not FPP's own <prefix>/falcon/player/<host name>/...:
    // the host name must not appear anywhere.
    bool publish(const std::string& topic, const std::string& payload, bool retain, int qos) override {
        return mqtt && mqtt->PublishRaw(topic, payload, retain, qos) != 0;
    }

    std::string fppVersion() override { return getFPPVersion(); }

    void log(int level, const std::string& msg) override {
        if (level <= 0) {
            LogErr(VB_PLUGIN, "PortReporter: %s\n", msg.c_str());
        } else if (level == 1) {
            LogWarn(VB_PLUGIN, "PortReporter: %s\n", msg.c_str());
        } else {
            LogInfo(VB_PLUGIN, "PortReporter: %s\n", msg.c_str());
        }
    }

    void onReaderThread() override {
        SetThreadName("FPP-PortReport");
        // below fppd's own threads: reporting must never delay output
        setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
    }

private:
    std::string stringsPath;
    std::string processorsPath;
    std::string sequenceDir;
};

// What FPP knows about the frame it is handing over: which sequence file it
// is playing, which frame of it is in the data, and what else it has mixed
// in. Inside the hook, on the thread FPP hands the frame over on, where FPP
// has just made the same calls.
//
// Everything here comes from FPP's memory; no file is opened. (The reader
// thread opens the playing file's header once per start for the render id:
// FppBoard::seqFilePath and SeqFile.h.) The position is
// Sequence::m_seqMSElapsed, which FPP's output thread sets to frame x step
// right after it reads a frame (and leaves alone when it repeats one), so it
// names the frame in the data even when frames are skipped or repeated. It
// and m_seqMSDuration are public members, not functions: the plugin has to be
// built against the headers of the fppd that loads it, which building on the
// box does.
//
// "Running" is asked before and after: a sequence that stops or changes on
// another thread while this reads cannot leave a mixed answer standing.
void readSeqLabel(SeqLabel& label, std::string& name) {
    uint32_t flags = 0;
    if (IsEffectRunning()) {
        flags |= kOvEffect;
    }
    if (PixelOverlayManager::INSTANCE.hasActiveOverlays()) {
        flags |= kOvOverlay;
    }
    if (ChannelTester::INSTANCE.Testing()) {
        flags |= kOvTest;
    }
    if (!sequence) {
        label.flags = flags;
        return;
    }
    if (sequence->hasBridgeData()) {
        flags |= kOvBridge;
    }
    label.flags = flags;
    if (!sequence->IsSequenceRunning()) {
        return;
    }
    name = sequence->GetSeqFilenameCopy();
    int step = sequence->GetSeqStepTime();
    int elapsed = sequence->m_seqMSElapsed.load(std::memory_order_relaxed);
    int duration = sequence->m_seqMSDuration.load(std::memory_order_relaxed);
    if (!sequence->IsSequenceRunning() || name.empty() || step <= 0 || elapsed < 0 || elapsed >= duration ||
        elapsed % step != 0 || duration % step != 0) {
        return;
    }
    label.valid = true;
    label.name = name.data();
    label.nameLen = name.size();
    label.frame = (uint32_t)(elapsed / step);
    label.frames = (uint32_t)(duration / step);
    label.stepMs = (uint32_t)step;
}

int toInt(const std::string& s, int fallback) {
    if (s.empty()) {
        return fallback;
    }
    char* end = nullptr;
    long v = strtol(s.c_str(), &end, 10);
    if (end == s.c_str()) {
        return fallback;
    }
    return (int)v;
}

} // namespace

class PortReporterPlugin : public FPPPlugins::Plugin, public FPPPlugins::ChannelDataPlugin {
public:
    PortReporterPlugin() :
        FPPPlugins::Plugin(PLUGIN_NAME, true),
        FPPPlugins::ChannelDataPlugin(),
        reader(board, hook) {
        // settings were parsed by the base class, on this thread
        ReaderSettings copy;
        {
            std::lock_guard<std::mutex> lk(settingsLock);
            for (const auto& s : settings) {
                setOne(s.first, s.second);
            }
            copy = current;
        }
        reader.applySettings(copy);
        try {
            reader.start();
        } catch (const std::exception& e) {
            // FPP calls this constructor with nothing to catch what it throws
            LogErr(VB_PLUGIN, "PortReporter: could not start the reader thread, nothing will be reported: %s\n", e.what());
        }
    }

    // No destructor of its own: the reader is the last member, so it is taken
    // down first, and taking it down stops and joins its thread.

    // Once per frame, after test patterns are overlaid and before the frame
    // goes to the string driver. Read only. FPP calls it from its output
    // thread, or from another thread when it sends a blank frame itself;
    // never two at a time (PluginManager::modifyChannelData holds a lock).
    virtual void modifyChannelData(int ms, uint8_t* seqData) override {
        (void)ms; // the frame number through a float frame rate, cut to whole ms: not exact for every step time
        // FPP has nothing around this call to catch what it throws, and the
        // one thing that can throw is the copy of the sequence's name when
        // memory has run out. That frame then goes unreported.
        try {
            SeqLabel label;
            std::string name; // label.name points into it
            if (hook.active()) {
                readSeqLabel(label, name);
            }
            hook.onFrame(seqData, monotonicUs(), label);
        } catch (...) {
        }
    }

    // When config/plugin.fpp-PortReporter changes. FPP 10.4 calls this on its
    // main loop, the thread the constructor ran on; the lock is there for an
    // FPP that calls it from somewhere else.
    virtual void settingChanged(const std::string& key, const std::string& value) override {
        ReaderSettings copy;
        {
            std::lock_guard<std::mutex> lk(settingsLock);
            setOne(key, value);
            copy = current;
        }
        reader.applySettings(copy);
    }

    // The reader stops within one pass; FPP waits on the returned check.
    virtual std::function<bool()> shutdown() override {
        reader.requestStop();
        return [this]() { return reader.finished(); };
    }

private:
    void setOne(const std::string& key, const std::string& value) {
        if (key == "Enabled") {
            current.enabled = toInt(value, 1) != 0;
        } else if (key == "BoardId") {
            current.board = value;
        } else if (key == "TopicPrefix") {
            current.prefix = value.empty() ? "portreporter" : value;
        } else if (key == "WindowMs") {
            current.windowMs = toInt(value, 1000);
        } else if (key == "SampleMs") {
            current.sampleMs = toInt(value, 50);
        }
    }

    // order matters: the reader uses the two above it
    FppBoard board;
    HookSide hook;
    CurrentReader reader;

    std::mutex settingsLock;
    ReaderSettings current;
};

// Nothing of this plugin outlives it: one thread, joined; no commands, routes
// or callbacks registered with FPP.
FPP_PLUGIN_SUPPORTS_UNLOAD()

extern "C" {
FPPPlugins::Plugin* createPlugin() {
    return new PortReporterPlugin();
}
}
