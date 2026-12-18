#pragma once
// The three MQTT messages as text. See docs/MQTT-CONTRACT.md.
// No FPP headers here: this file is unit-tested off the board.

#include <cstdint>
#include <string>
#include <vector>

namespace portreporter {

struct PortWindow {
    int port = 0;
    int on = -1; // -1: the board has no enable pin to read
    int ok = -1; // -1: the board has no fuse pin to read
    uint32_t n = 0;
    double ma = 0; // mean over the n samples
    bool rgb = false;
    double r = 0, g = 0, b = 0; // mean over the same n samples
    double mx = 0;              // the same for the sum of each pixel's brightest channel
};

struct WindowMsg {
    uint32_t seq = 0;
    int64_t tsMs = 0;
    int winMs = 0;
    std::string cfg;
    uint32_t frames = 0;
    int test = 0;
    double readMs = -1; // mean time of one sensor read; < 0: none this window
    int ov = -1;        // kOv* bits seen on the window's frames; < 0: left out

    // Which frames of which sequence file the window covers. Sent only for a
    // window that is one unbroken run of one sequence.
    bool hasSeq = false;
    std::string seqName;     // file name as FPP has it, no path
    std::string seqId;       // the render id from the box's copy of the file, decimal; empty: left out
    uint32_t seqFrames = 0;  // frames in the file
    uint32_t seqStepMs = 0;
    uint32_t f0 = 0, f1 = 0; // first and last frame handed to the plugin in the window
    // Per sensor group, the frame each current sample was paired with, as an
    // offset from f0. The first ones can be negative.
    std::vector<std::vector<int32_t>> sf;

    std::vector<PortWindow> ports;
};

struct ConfigPort {
    int port = 0;
    int px = 0;
    int nul = 0;
    int group = -1; // sensor group; < 0: left out (a board with one group)
};

struct ConfigMsg {
    std::string cfg;
    std::string fpp;
    std::string cape;
    int groups = 1;
    int winMs = 0;
    int sampleMs = 0;
    int procs = 0;
    std::vector<ConfigPort> ports;
};

// One sequence file in the box's own sequence folder.
struct FileItem {
    std::string name;    // plain file name, fit to send
    uint64_t bytes = 0;  // size
    int64_t mtime = 0;   // modification time, seconds since 1970
    bool head = false;   // a version 2 header was read: id, frames and stepMs are set
    std::string id;      // render id, decimal
    uint32_t frames = 0;
    uint32_t stepMs = 0;
    bool alt = false;    // on this box FPP plays its host-specific copy in place of this file
};

struct FilesMsg {
    std::vector<FileItem> files; // by name
    uint32_t cut = 0;            // "*.fseq" names in the folder that are not in the list
};

const size_t kFilesMaxBytes = 16384;

std::string portsJson(const WindowMsg& m);
std::string configJson(const ConfigMsg& m);
// Never longer than maxBytes: files that do not fit are left off the end and
// counted in "cut".
std::string filesJson(const FilesMsg& m, size_t maxBytes = kFilesMaxBytes);

// The board id is the only identity in a topic or payload. It is the
// collector's label slug: lower case letters, digits and single hyphens.
bool validBoardId(const std::string& s);

// One or more of those same words joined by '/', such as "portreporter" or "show/ports".
bool validTopicPrefix(const std::string& s);

// A sequence file name fit to send: what follows the last '/', 1 to 200 bytes
// of valid UTF-8 with no control characters. Empty if it is not.
std::string sendableSeqName(const std::string& asFppHasIt);

} // namespace portreporter
