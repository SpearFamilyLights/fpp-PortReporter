#pragma once
// The box's own sequence files, for the "files" message: which .fseq files
// are in its sequence folder, how large they are and what their headers say.
//
// Reader thread only. A look at the folder is names and stat() and nothing
// else; of a file's content only the 32 header bytes are read (SeqFile.h),
// once after the file is new or has changed. Nothing is locked, written or
// followed out of the folder.
// No FPP headers here: this file is unit-tested off the board.

#include <cstdint>
#include <string>
#include <vector>

#include "Payload.h"

namespace portreporter {

struct SeqFolderWhere {
    std::string dir;     // the box's sequence folder
    std::string host;    // FPP's host name: only to tell the box's host-specific copies apart, never sent
    bool remote = false; // FPP plays a host-specific copy in place of the plain file only in remote mode
};

class SeqFolder {
public:
    // More files than this are counted, not followed: the first by name are kept.
    static constexpr size_t kMaxFiles = 1000;

    // Looks at the folder: names, sizes and times. True if anything differs
    // from the look before. Looked at: the names FPP's own list of sequences
    // has, "*.fseq" not starting with a dot. Listed: the regular files among
    // them whose name is fit to send. Counted and not listed: every other
    // one, so a link, a folder, a name that cannot be sent, and
    // <name>-<host>.fseq and <name>_<host>.fseq (the name holds the host
    // name); the plain file beside one of those is marked.
    bool scan(const SeqFolderWhere& where);

    // False when the last look could not open the folder. What was known
    // before is then kept as it was, and scan() said "no difference".
    bool opened() const { return opened_; }

    // Reads the header of one file that is new or has changed since its
    // header was last read. False when there is none left.
    bool readNext();

    void fill(FilesMsg& out) const;
    size_t count() const { return files_.size(); }
    void reset();

private:
    struct Tracked {
        FileItem item;
        uint64_t dev = 0, ino = 0;
        int64_t mtimeNs = 0;
        bool needHead = true;
    };

    std::string dir_;
    std::vector<Tracked> files_; // by name
    uint32_t left_ = 0;          // "*.fseq" names in the folder that are not in files_
    bool looked_ = false;
    bool opened_ = false;
};

} // namespace portreporter
