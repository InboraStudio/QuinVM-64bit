// fresh.h -- a new disk for Quin, made from nothing but its disc.
#pragma once
#include "disk.h"
#include <functional>

namespace qv {

constexpr uint64_t kSmallestDisk = 4, kLargestDisk = 128, kUsualDisk = 32;             // GB

// Is this a disc that Quin starts from? Otherwise err says what is wrong with it.
bool isQuinDisc(const std::string &iso, std::string &err);

// Does it have all of Quin, for a new disk? tools/release/full-disc.sh makes such a disc. The usual quin.iso has only what
// starts Quin, and needs a disk of the same version.
bool isWholeQuin(const std::string &iso);

// Quin's disk, but without most of its programs: QuinVM 0.1 made such ones, even from a complete disc.
bool lacksPrograms(Disk &disk);

// A qcow2 with an ext2 file system, as Quin's own build makes it, and in it all of Quin, from the disc's /quin/system.tar.
// Nobody has used it, so Quin begins with its first setup. path must not be there yet.
bool makeQuinDisk(const std::string &path, uint64_t bytes, const std::string &iso, std::string &err, const std::function<bool(double)> &progress = {});

} // namespace qv
