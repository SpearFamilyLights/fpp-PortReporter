#include "SeqFile.h"

#include <cerrno>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace portreporter {

bool plainFileName(const std::string& name) {
    if (name.empty() || name.find("..") != std::string::npos) {
        return false;
    }
    for (char c : name) {
        if (c == '/' || c == '\\' || c == '\0') {
            return false;
        }
    }
    return true;
}

bool readSeqFileHead(const std::string& path, uint8_t out[kSeqHeadBytes]) {
    if (path.empty() || path.find('\0') != std::string::npos) {
        return false;
    }
    // O_NONBLOCK so that opening a pipe cannot hang the reader thread; it
    // changes nothing for a regular file, which is all that is read.
    // O_NOFOLLOW: a link could lead off the box.
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY | O_NOFOLLOW);
    if (fd < 0) {
        return false;
    }
    bool ok = false;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= (off_t)kSeqHeadBytes) {
        size_t got = 0;
        while (got < kSeqHeadBytes) {
            ssize_t n = pread(fd, out + got, kSeqHeadBytes - got, (off_t)got);
            if (n > 0) {
                got += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        ok = got == kSeqHeadBytes;
    }
    close(fd);
    return ok;
}

bool parseSeqHead(const uint8_t head[kSeqHeadBytes], SeqHead& out) {
    // "PSEQ", major version 2 (byte 7). Version 1 files have no id in the
    // header: FPP reports their modification time instead.
    if (head[0] != 'P' || head[1] != 'S' || head[2] != 'E' || head[3] != 'Q' || head[7] != 2) {
        return false;
    }
    out.frames = (uint32_t)head[14] | ((uint32_t)head[15] << 8) | ((uint32_t)head[16] << 16) | ((uint32_t)head[17] << 24);
    out.stepMs = head[18];
    uint64_t id = 0;
    for (int i = 7; i >= 0; i--) {
        id = (id << 8) | head[24 + i];
    }
    char buf[24]; // 20 digits at most
    size_t p = sizeof(buf);
    buf[--p] = '\0';
    do {
        buf[--p] = (char)('0' + (int)(id % 10));
        id /= 10;
    } while (id);
    out.id.assign(buf + p);
    return true;
}

std::string seqIdFromHead(const uint8_t head[kSeqHeadBytes], uint32_t frames, uint32_t stepMs) {
    SeqHead h;
    if (!parseSeqHead(head, h) || h.frames != frames || h.stepMs != stepMs) {
        return std::string();
    }
    return h.id;
}

} // namespace portreporter
