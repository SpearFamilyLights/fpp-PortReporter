#include "PortMap.h"

#include <cmath>
#include <cstdio>

namespace portreporter {

namespace {

// Same limits FPP applies when it reads a string (PixelString::ReadVirtualString).
int cleanBrightness(int b) {
    return (b > 100 || b < 0) ? 100 : b;
}

int scaledGamma(double g) {
    if (!std::isfinite(g)) {
        g = 1.0;
    }
    if (g < 0.01) {
        g = 0.01;
    }
    if (g > 50.0) {
        g = 50.0;
    }
    return (int)std::lround(g * 10000.0);
}

inline uint32_t max3(uint32_t a, uint32_t b, uint32_t c) {
    uint32_t m = a > b ? a : b;
    return m > c ? m : c;
}

struct Fnv {
    uint32_t h = 2166136261u;
    void add(uint32_t v) {
        for (int i = 0; i < 4; i++) {
            h ^= (v >> (i * 8)) & 0xFF;
            h *= 16777619u;
        }
    }
};

} // namespace

void PortMap::fillLut(int brightness, double gamma, std::array<uint8_t, 256>& out) {
    // float on purpose: it is what FPP computes with (BrightnessLUTCache::get)
    float maxB = cleanBrightness(brightness) * 2.55f;
    float g = scaledGamma(gamma) / 10000.0f;
    for (int x = 0; x < 256; x++) {
        float f = maxB * std::pow((float)x / 255.0f, g);
        if (f > 255.0f) {
            f = 255.0f;
        }
        if (f < 0.0f) {
            f = 0.0f;
        }
        out[x] = (uint8_t)std::round(f);
    }
}

const uint8_t* PortMap::lutFor(int brightness, double gamma) {
    std::pair<int, int> key(cleanBrightness(brightness), scaledGamma(gamma));
    auto it = luts_.find(key);
    if (it == luts_.end()) {
        std::unique_ptr<std::array<uint8_t, 256>> t(new std::array<uint8_t, 256>());
        fillLut(brightness, gamma, *t);
        it = luts_.emplace(key, std::move(t)).first;
    }
    return it->second->data();
}

std::shared_ptr<const PortMap> PortMap::build(const std::vector<PortCfg>& cfg, uint32_t maxChannels,
                                              std::vector<std::string>* notes) {
    std::shared_ptr<PortMap> m(new PortMap());
    Fnv fnv;
    for (const PortCfg& pc : cfg) {
        MappedPort mp;
        mp.port = pc.port;
        for (const StringCfg& s : pc.strings) {
            if (s.pixelCount <= 0) {
                continue;
            }
            int stride = s.channelsPerNode;
            if (stride != 1 && stride != 3 && stride != 4) {
                stride = 3;
            }
            int group = s.groupCount > 1 ? s.groupCount : 1;
            int64_t nodes = ((int64_t)s.pixelCount + group - 1) / group;
            int64_t end = (int64_t)s.startChannel + nodes * stride;
            if (s.startChannel < 0 || end > (int64_t)maxChannels) {
                if (notes) {
                    notes->push_back("port " + std::to_string(pc.port) + ": a string runs outside the channel buffer and is not counted");
                }
                continue;
            }
            Run r;
            r.start = (uint32_t)s.startChannel;
            r.nodes = (uint32_t)nodes;
            r.stride = (uint32_t)stride;
            r.weight = (uint32_t)group;
            r.lastWeight = (uint32_t)(s.pixelCount - (nodes - 1) * group);
            r.lut = m->lutFor(s.brightness, s.gamma);
            mp.runs.push_back(r);
            mp.px += s.pixelCount;
            mp.nul += (s.startNulls > 0 ? s.startNulls : 0) + (s.endNulls > 0 ? s.endNulls : 0);
            m->channels_ += (size_t)nodes * (size_t)(stride > 3 ? 3 : stride);

            fnv.add((uint32_t)pc.port);
            fnv.add(r.start);
            fnv.add((uint32_t)s.pixelCount);
            fnv.add(r.stride);
            fnv.add(r.weight);
            fnv.add((uint32_t)cleanBrightness(s.brightness));
            fnv.add((uint32_t)scaledGamma(s.gamma));
            fnv.add((uint32_t)mp.nul);
        }
        if (mp.px > 0) {
            m->ports_.push_back(std::move(mp));
        }
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "%08x", (unsigned)fnv.h);
    m->hash_ = buf;
    return m;
}

void PortMap::sum(const uint8_t* data, uint32_t* out) const {
    for (size_t p = 0; p < ports_.size(); p++) {
        uint32_t r = 0, g = 0, b = 0, mx = 0;
        for (const Run& run : ports_[p].runs) {
            const uint8_t* lut = run.lut;
            const uint8_t* c = data + run.start;
            if (run.stride == 1) {
                // one channel per node: counted as red, and as its own brightest
                uint32_t s = 0;
                for (uint32_t i = 0; i + 1 < run.nodes; i++) {
                    s += lut[c[i]];
                }
                uint32_t v = s * run.weight + lut[c[run.nodes - 1]] * run.lastWeight;
                r += v;
                mx += v;
            } else if (run.weight == 1) {
                const uint32_t stride = run.stride;
                for (uint32_t i = 0; i < run.nodes; i++, c += stride) {
                    uint32_t x = lut[c[0]], y = lut[c[1]], z = lut[c[2]];
                    r += x;
                    g += y;
                    b += z;
                    mx += max3(x, y, z);
                }
            } else {
                const uint32_t stride = run.stride;
                uint32_t rr = 0, gg = 0, bb = 0, mm = 0;
                for (uint32_t i = 0; i + 1 < run.nodes; i++, c += stride) {
                    uint32_t x = lut[c[0]], y = lut[c[1]], z = lut[c[2]];
                    rr += x;
                    gg += y;
                    bb += z;
                    mm += max3(x, y, z);
                }
                uint32_t x = lut[c[0]], y = lut[c[1]], z = lut[c[2]];
                r += rr * run.weight + x * run.lastWeight;
                g += gg * run.weight + y * run.lastWeight;
                b += bb * run.weight + z * run.lastWeight;
                mx += mm * run.weight + max3(x, y, z) * run.lastWeight;
            }
        }
        uint32_t* o = out + p * PER_PORT;
        o[0] = r;
        o[1] = g;
        o[2] = b;
        o[3] = mx;
    }
}

} // namespace portreporter
