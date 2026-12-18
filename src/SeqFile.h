#pragma once
// The fixed header of a sequence file: its render id, frame count and step
// time.
//
// This is the one place the plugin opens a sequence file, and all it does
// with one: a file in the box's own sequence folder, read only, the first 32
// bytes, on the reader thread. Once per start for the file FPP is playing
// (the render id in "fseq"), and once per change for each file in the folder
// (the "files" message, SeqFolder.h). Never a file from the player, another
// box or anywhere else, never frame data, and no symbolic link is followed.
// No FPP headers here: this file is unit-tested off the board.

#include <cstddef>
#include <cstdint>
#include <string>

namespace portreporter {

const size_t kSeqHeadBytes = 32; // the fixed part of a version 2 FSEQ header

// A name that stays inside one folder when a path is built from it: not
// empty, no '/', '\' or NUL, no "..". FPP refuses the same names.
bool plainFileName(const std::string& name);

// The first kSeqHeadBytes bytes of a regular file. False if it is not there,
// is not a regular file (a symbolic link is not followed) or is shorter.
// Does not wait on a pipe or a device.
bool readSeqFileHead(const std::string& path, uint8_t out[kSeqHeadBytes]);

struct SeqHead {
    uint32_t frames = 0; // bytes 14 to 17, little endian
    uint32_t stepMs = 0; // byte 18
    std::string id;      // bytes 24 to 31, little endian, as a decimal number
};

// What a version 2 header ("PSEQ", byte 7 is 2) says. False for anything
// else: a version 1 file has no id in its header.
bool parseSeqHead(const uint8_t head[kSeqHeadBytes], SeqHead& out);

// What FPP's GET /api/sequence/<name>/meta reports as "ID": header bytes 24
// to 31, little endian, as a decimal number. Empty unless the header is a
// version 2 "PSEQ" one whose frame count and step time are the ones FPP says
// it is playing: a file that was swapped after FPP opened it rarely passes.
std::string seqIdFromHead(const uint8_t head[kSeqHeadBytes], uint32_t frames, uint32_t stepMs);

} // namespace portreporter
