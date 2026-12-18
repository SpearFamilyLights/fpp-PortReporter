#include "Payload.h"

#include <cmath>
#include <cstdio>

namespace portreporter {

namespace {

void addInt(std::string& o, long long v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", v);
    o += buf;
}

// One decimal, written by hand: printf's "%.1f" follows the process locale
// and a comma would break the JSON.
void addFixed1(std::string& o, double v) {
    if (!std::isfinite(v)) {
        o += "0";
        return;
    }
    long long t = std::llround(v * 10.0);
    if (t < 0) {
        o += "-";
        t = -t;
    }
    addInt(o, t / 10);
    if (t % 10) {
        o += ".";
        o += (char)('0' + (t % 10));
    }
}

void addString(std::string& o, const std::string& s) {
    o += '"';
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            o += '\\';
            o += (char)c;
        } else if (c < 0x20) {
            char buf[8];
            snprintf(buf, sizeof(buf), "\\u%04x", c);
            o += buf;
        } else {
            o += (char)c;
        }
    }
    o += '"';
}

// A short text that FPP gives (its version, the cape's name), made fit to
// send: printable ASCII only, at most 64 characters.
std::string shortText(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (o.size() >= 64) {
            break;
        }
        if (c >= 0x20 && c < 0x7F) {
            o += (char)c;
        }
    }
    return o;
}

bool slugWord(const std::string& s, size_t from, size_t to) {
    if (to <= from) {
        return false;
    }
    bool lastHyphen = true; // no leading hyphen
    for (size_t i = from; i < to; i++) {
        char c = s[i];
        if (c == '-') {
            if (lastHyphen) {
                return false;
            }
            lastHyphen = true;
        } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            lastHyphen = false;
        } else {
            return false;
        }
    }
    return !lastHyphen; // no trailing hyphen
}

} // namespace

bool validBoardId(const std::string& s) {
    return s.size() <= 48 && slugWord(s, 0, s.size());
}

bool validTopicPrefix(const std::string& s) {
    if (s.empty() || s.size() > 64) {
        return false;
    }
    size_t from = 0;
    while (true) {
        size_t slash = s.find('/', from);
        size_t to = slash == std::string::npos ? s.size() : slash;
        if (!slugWord(s, from, to)) {
            return false;
        }
        if (slash == std::string::npos) {
            return true;
        }
        from = slash + 1;
    }
}

std::string sendableSeqName(const std::string& asFppHasIt) {
    size_t slash = asFppHasIt.rfind('/');
    std::string s = slash == std::string::npos ? asFppHasIt : asFppHasIt.substr(slash + 1);
    if (s.empty() || s.size() > 200) {
        return std::string();
    }
    const unsigned char* p = (const unsigned char*)s.data();
    size_t n = s.size();
    for (size_t i = 0; i < n;) {
        unsigned char c = p[i];
        if (c < 0x20 || c == 0x7F) {
            return std::string();
        }
        size_t len = c < 0x80 ? 1 : (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3 : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
        if (len == 0 || i + len > n) {
            return std::string();
        }
        for (size_t k = 1; k < len; k++) {
            if ((p[i + k] & 0xC0) != 0x80) {
                return std::string();
            }
        }
        // no overlong forms, no surrogates, nothing above U+10FFFF
        if ((c == 0xE0 && p[i + 1] < 0xA0) || (c == 0xED && p[i + 1] > 0x9F) ||
            (c == 0xF0 && p[i + 1] < 0x90) || (c == 0xF4 && p[i + 1] > 0x8F)) {
            return std::string();
        }
        i += len;
    }
    return s;
}

std::string portsJson(const WindowMsg& m) {
    std::string o;
    size_t extra = 0;
    if (m.hasSeq) {
        extra = 104 + m.seqName.size() + m.seqId.size();
        for (const std::vector<int32_t>& g : m.sf) {
            extra += 4 + g.size() * 4;
        }
    }
    o.reserve(112 + extra + m.ports.size() * 88);
    o += "{\"v\":1,\"seq\":";
    addInt(o, m.seq);
    o += ",\"ts\":";
    addInt(o, m.tsMs);
    o += ",\"win\":";
    addInt(o, m.winMs);
    o += ",\"cfg\":";
    addString(o, m.cfg);
    o += ",\"frames\":";
    addInt(o, m.frames);
    o += ",\"test\":";
    addInt(o, m.test);
    if (m.readMs >= 0) {
        o += ",\"rd\":";
        addFixed1(o, m.readMs);
    }
    if (m.ov >= 0) {
        o += ",\"ov\":";
        addInt(o, m.ov);
    }
    if (m.hasSeq) {
        o += ",\"fseq\":{\"name\":";
        addString(o, m.seqName);
        if (!m.seqId.empty()) {
            o += ",\"id\":";
            addString(o, m.seqId);
        }
        o += ",\"nf\":";
        addInt(o, m.seqFrames);
        o += ",\"st\":";
        addInt(o, m.seqStepMs);
        o += ",\"f0\":";
        addInt(o, m.f0);
        o += ",\"f1\":";
        addInt(o, m.f1);
        o += ",\"sf\":[";
        for (size_t g = 0; g < m.sf.size(); g++) {
            o += g ? ",[" : "[";
            for (size_t i = 0; i < m.sf[g].size(); i++) {
                if (i) {
                    o += ",";
                }
                addInt(o, m.sf[g][i]);
            }
            o += "]";
        }
        o += "]}";
    }
    o += ",\"ports\":[";
    bool first = true;
    for (const PortWindow& p : m.ports) {
        if (!first) {
            o += ",";
        }
        first = false;
        o += "{\"p\":";
        addInt(o, p.port);
        if (p.on >= 0) {
            o += ",\"on\":";
            addInt(o, p.on ? 1 : 0);
        }
        if (p.ok >= 0) {
            o += ",\"ok\":";
            addInt(o, p.ok ? 1 : 0);
        }
        o += ",\"n\":";
        addInt(o, p.n);
        if (p.n > 0) {
            o += ",\"ma\":";
            addFixed1(o, p.ma);
            if (p.rgb) {
                o += ",\"r\":";
                addFixed1(o, p.r);
                o += ",\"g\":";
                addFixed1(o, p.g);
                o += ",\"b\":";
                addFixed1(o, p.b);
                o += ",\"mx\":";
                addFixed1(o, p.mx);
            }
        }
        o += "}";
    }
    o += "]}";
    return o;
}

std::string configJson(const ConfigMsg& m) {
    std::string o;
    o.reserve(128 + m.ports.size() * 32);
    o += "{\"v\":1,\"cfg\":";
    addString(o, m.cfg);
    o += ",\"fpp\":";
    addString(o, shortText(m.fpp));
    o += ",\"cape\":";
    addString(o, shortText(m.cape));
    o += ",\"groups\":";
    addInt(o, m.groups);
    o += ",\"win\":";
    addInt(o, m.winMs);
    o += ",\"sample\":";
    addInt(o, m.sampleMs);
    o += ",\"proc\":";
    addInt(o, m.procs);
    o += ",\"ports\":[";
    bool first = true;
    for (const ConfigPort& p : m.ports) {
        if (!first) {
            o += ",";
        }
        first = false;
        o += "{\"p\":";
        addInt(o, p.port);
        o += ",\"px\":";
        addInt(o, p.px);
        o += ",\"nul\":";
        addInt(o, p.nul);
        if (p.group >= 0) {
            o += ",\"g\":";
            addInt(o, p.group);
        }
        o += "}";
    }
    o += "]}";
    return o;
}

std::string filesJson(const FilesMsg& m, size_t maxBytes) {
    // {"v":1,"cut":4294967295,"files":[]} is 35 bytes
    const size_t around = 35;
    std::string list;
    size_t listed = 0;
    for (const FileItem& f : m.files) {
        std::string e = "{\"name\":";
        addString(e, f.name);
        if (f.head) {
            e += ",\"id\":";
            addString(e, f.id);
            e += ",\"nf\":";
            addInt(e, f.frames);
            e += ",\"st\":";
            addInt(e, f.stepMs);
        }
        e += ",\"bytes\":";
        addInt(e, (long long)f.bytes);
        e += ",\"mt\":";
        addInt(e, (long long)(f.mtime > 0 ? f.mtime : 0));
        if (f.alt) {
            e += ",\"alt\":1";
        }
        e += "}";
        if (around + list.size() + (list.empty() ? 0 : 1) + e.size() > maxBytes) {
            break; // this one and every later name is left out
        }
        if (!list.empty()) {
            list += ",";
        }
        list += e;
        listed++;
    }
    uint64_t cut = (uint64_t)m.cut + (m.files.size() - listed);
    if (cut > 0xFFFFFFFFULL) {
        cut = 0xFFFFFFFFULL;
    }
    std::string o;
    o.reserve(around + list.size());
    o += "{\"v\":1";
    if (cut) {
        o += ",\"cut\":";
        addInt(o, (long long)cut);
    }
    o += ",\"files\":[";
    o += list;
    o += "]}";
    return o;
}

} // namespace portreporter
