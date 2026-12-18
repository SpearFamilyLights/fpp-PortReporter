#include "SeqFolder.h"

#include <algorithm>
#include <cstring>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "SeqFile.h"

namespace portreporter {

namespace {

const char kExt[] = ".fseq"; // lower case only: FPP's own list and its download route know no other
const size_t kExtLen = 5;

bool endsWith(const std::string& s, const std::string& tail) {
    return !tail.empty() && s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

} // namespace

void SeqFolder::reset() {
    dir_.clear();
    files_.clear();
    left_ = 0;
    looked_ = false;
    opened_ = false;
}

bool SeqFolder::scan(const SeqFolderWhere& where) {
    std::vector<Tracked> now;
    std::vector<std::string> ownCopies; // plain names that have a host-specific copy beside them
    uint32_t left = 0;
    std::string tailA, tailB;
    if (!where.host.empty()) {
        tailA = "-" + where.host + kExt;
        tailB = "_" + where.host + kExt;
    }

    auto byName = [](const Tracked& a, const Tracked& b) { return a.item.name < b.item.name; };
    DIR* d = where.dir.empty() ? nullptr : opendir(where.dir.c_str());
    opened_ = d != nullptr;
    if (!d) {
        return false; // not "an empty folder": nothing is known, nothing changes
    }
    {
        int dfd = dirfd(d);
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            const char* n = e->d_name;
            size_t len = strlen(n);
            // Names FPP's own list of sequences has: "*.fseq", not starting
            // with a dot. That leaves out <name>.fseq.replace and
            // <name>.fseq.patch.<offset>, the files of FPP's upload.
            if (n[0] == '.' || len <= kExtLen || memcmp(n + len - kExtLen, kExt, kExtLen) != 0) {
                continue;
            }
            std::string name(n, len);
            struct stat st;
            const std::string* tail = endsWith(name, tailA) ? &tailA : (endsWith(name, tailB) ? &tailB : nullptr);
            if (tail) {
                // FPP asks only whether it exists (CheckForHostSpecificFile)
                if (fstatat(dfd, n, &st, 0) == 0) {
                    ownCopies.push_back(name.substr(0, name.size() - tail->size()) + kExt);
                }
                left++;
                continue;
            }
            // Listed: a regular file (a link could lead off the box) with a
            // name that is fit to send. Every other one is counted.
            if (fstatat(dfd, n, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode) || !plainFileName(name) || sendableSeqName(name) != name) {
                left++;
                continue;
            }
            // Past kMaxFiles the first by name are kept, whatever order the
            // folder gives them in ("now" is a heap, its last name in front).
            if (now.size() >= kMaxFiles) {
                left++;
                if (!(name < now.front().item.name)) {
                    continue;
                }
                std::pop_heap(now.begin(), now.end(), byName);
                now.pop_back();
            }
            Tracked t;
            t.item.name = name;
            t.item.bytes = (uint64_t)st.st_size;
            t.item.mtime = (int64_t)st.st_mtim.tv_sec;
            t.dev = (uint64_t)st.st_dev;
            t.ino = (uint64_t)st.st_ino;
            t.mtimeNs = (int64_t)st.st_mtim.tv_sec * 1000000000LL + (int64_t)st.st_mtim.tv_nsec;
            now.push_back(std::move(t));
            std::push_heap(now.begin(), now.end(), byName);
        }
        closedir(d);
    }
    std::sort(now.begin(), now.end(), byName);

    // Keep what is known about every file that is the same as before.
    bool changed = !looked_ || now.size() != files_.size() || left != left_ || where.dir != dir_;
    size_t i = 0;
    for (Tracked& t : now) {
        t.item.alt = where.remote && std::find(ownCopies.begin(), ownCopies.end(), t.item.name) != ownCopies.end();
        while (i < files_.size() && files_[i].item.name < t.item.name) {
            i++;
        }
        if (where.dir == dir_ && i < files_.size() && files_[i].item.name == t.item.name) {
            const Tracked& o = files_[i];
            if (o.dev == t.dev && o.ino == t.ino && o.mtimeNs == t.mtimeNs && o.item.bytes == t.item.bytes) {
                if (o.item.alt != t.item.alt) {
                    changed = true;
                }
                bool alt = t.item.alt;
                t.item = o.item;
                t.item.alt = alt;
                t.needHead = o.needHead;
                continue;
            }
        }
        changed = true; // a new file, or one whose size, time or identity changed: its header is read again
    }
    files_.swap(now);
    left_ = left;
    dir_ = where.dir;
    looked_ = true;
    return changed;
}

bool SeqFolder::readNext() {
    for (Tracked& t : files_) {
        if (!t.needHead) {
            continue;
        }
        t.needHead = false;
        t.item.head = false;
        t.item.id.clear();
        t.item.frames = 0;
        t.item.stepMs = 0;
        uint8_t head[kSeqHeadBytes];
        SeqHead h;
        if (readSeqFileHead(dir_ + "/" + t.item.name, head) && parseSeqHead(head, h)) {
            t.item.head = true;
            t.item.id = h.id;
            t.item.frames = h.frames;
            t.item.stepMs = h.stepMs;
        }
        return true;
    }
    return false;
}

void SeqFolder::fill(FilesMsg& out) const {
    out.files.clear();
    out.files.reserve(files_.size());
    for (const Tracked& t : files_) {
        out.files.push_back(t.item);
    }
    out.cut = left_;
}

} // namespace portreporter
