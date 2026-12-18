#pragma once
// Which channels feed which string port, and the per-frame sums: R, G, B and
// each pixel's brightest channel.
// No FPP headers here: this file is unit-tested off the board.

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace portreporter {

// One virtual string as FPP has it in co-bbbStrings.json.
struct StringCfg {
    int startChannel = 0; // 0-based, absolute in FPP's channel buffer
    int pixelCount = 0;
    int groupCount = 0; // 0 or 1: every pixel has its own channels
    int startNulls = 0;
    int endNulls = 0;
    int brightness = 100; // percent
    double gamma = 1.0;
    int channelsPerNode = 3; // 1, 3 or 4 (the white of a 4 channel node is not summed)
};

struct PortCfg {
    int port = 0; // FPP port number, 1-based
    std::vector<StringCfg> strings;
};

struct Run {
    uint32_t start = 0;      // first channel
    uint32_t nodes = 0;      // channel groups in the run
    uint32_t stride = 3;     // channels per node
    uint32_t weight = 1;     // pixels lit by one node
    uint32_t lastWeight = 1; // pixels lit by the last node
    const uint8_t* lut = nullptr;
};

struct MappedPort {
    int port = 0;
    int px = 0;  // pixels that get data
    int nul = 0; // null pixels: on the wire, always dark
    std::vector<Run> runs;
};

class PortMap {
public:
    // Strings that would read past maxChannels are left out and named in notes.
    static std::shared_ptr<const PortMap> build(const std::vector<PortCfg>& cfg, uint32_t maxChannels,
                                                std::vector<std::string>* notes = nullptr);

    const std::vector<MappedPort>& ports() const { return ports_; }
    const std::string& hash() const { return hash_; } // 8 hex digits
    static constexpr size_t PER_PORT = 4; // r, g, b, mx
    size_t values() const { return ports_.size() * PER_PORT; }
    size_t channelsPerFrame() const { return channels_; }

    // out[port * PER_PORT + 0..2] = sum over the port's pixels of the R, G and
    // B values that go on the wire (after FPP's brightness and gamma table).
    // out[port * PER_PORT + 3] = sum over the same pixels of the largest of
    // each pixel's three wire values: some pixels draw by their brightest
    // channel, not by the three added up.
    // This is the whole per-frame cost: table lookups, adds and two compares.
    void sum(const uint8_t* data, uint32_t* out) const;

    // FPP's table: round(brightness * 2.55 * (x / 255) ^ gamma), capped at 255.
    static void fillLut(int brightness, double gamma, std::array<uint8_t, 256>& out);

private:
    const uint8_t* lutFor(int brightness, double gamma);

    std::vector<MappedPort> ports_;
    std::map<std::pair<int, int>, std::unique_ptr<std::array<uint8_t, 256>>> luts_;
    std::string hash_;
    size_t channels_ = 0;
};

} // namespace portreporter
