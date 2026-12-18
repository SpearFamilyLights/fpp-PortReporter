#pragma once
// Everything the reader needs from FPP, behind one interface, so the reader's
// logic can be run against a fake board in the unit tests.
// The real one is FppBoard in PortReporterPlugin.cpp.

#include <cstdint>
#include <string>
#include <vector>

#include "PortMap.h"
#include "SeqFolder.h"

namespace portreporter {

// A port FPP's output monitor knows. Sensor reads come back as one value per
// SlotInfo, in this order.
struct SlotInfo {
    int slot = 0;  // FPP port number - 1
    int group = 0; // current-sensor mux group
};

struct PortState {
    int port = 0;        // FPP port number, 1-based
    bool sensor = false; // has a current sensor
    int on = -1;         // enable pin: 1, 0, or -1 if there is none
    int ok = -1;         // fuse: 1 good, 0 tripped, or -1 if there is none
};

struct StringsFile {
    std::vector<PortCfg> ports;
    std::string cape; // FPP's subType, such as "K32-Max"
    int procs = 0;    // active output processors (they change data after the plugin sees it)
};

class BoardIO {
public:
    virtual ~BoardIO() {}

    virtual int64_t nowUs() = 0; // monotonic
    virtual int64_t wallMs() = 0;
    virtual uint32_t maxChannels() = 0;

    // False only when the string config is there and could not be read. A
    // board without one answers true, with no ports.
    virtual bool loadStrings(StringsFile& out) = 0;
    virtual uint64_t stringsStamp() = 0; // changes when the string config changes

    virtual int groupCount() = 0;
    virtual void slots(std::vector<SlotInfo>& out) = 0;
    virtual void lockGroup(int group) = 0; // -1 hands the mux back to FPP
    virtual void readCurrents(std::vector<float>& out) = 0;
    virtual void portStates(std::vector<PortState>& out) = 0;

    // 0 none, 1 a Display Testing pattern (it is in the frame data, so the
    // sums are right), 2 an output-level test (drawn by the driver: the sums
    // do not describe the wire), 3 the output-level test that also drives the
    // current-sensor mux itself (FPP's pixel count), or a test that cannot be
    // told apart from it. The ports message says 2 for both.
    virtual int testMode() = 0;

    // Where this box keeps its own copy of the sequence file FPP is playing
    // under this name. Empty: not known. The reader opens it read only for
    // the 32 header bytes that hold the render id, once per start (SeqFile.h).
    virtual std::string seqFilePath(const std::string& name) {
        (void)name;
        return std::string();
    }

    // The box's own sequence folder, for the "files" message. False: this
    // board cannot say, and no such message is sent.
    virtual bool seqFolder(SeqFolderWhere& out) {
        (void)out;
        return false;
    }

    virtual bool connected() = 0;
    virtual bool publish(const std::string& topic, const std::string& payload, bool retain, int qos) = 0;

    virtual std::string fppVersion() = 0;
    virtual void log(int level, const std::string& msg) = 0; // 0 error, 1 warning, 2 info
    virtual void onReaderThread() {}
};

} // namespace portreporter
