// files.h -- just enough of ISO 9660 and ext2 to find a kernel without starting a bootloader.
#pragma once
#include "../disk/disk.h"
#include <functional>
#include <optional>

namespace qv {

// A file inside an image: which stretches of the image hold it, in order. Zero-filled holes have disk == kHole.
struct FileMap {
    static constexpr uint64_t kHole = ~0ull;
    struct Piece { uint64_t disk, len; };
    uint64_t size = 0;
    std::vector<Piece> pieces;
    // Splits the file into large reads spread over a few threads: the initrd is about 150 MB.
    int read(Disk &d, void *to) const;
    std::string text(Disk &d, uint64_t limit = 1 << 20) const;
};

class IsoReader {
public:
    explicit IsoReader(Disk &d) : d_(d) {}
    std::optional<FileMap> find(const std::string &path);
private:
    Disk &d_;
};

class Ext2Reader {
public:
    explicit Ext2Reader(Disk &d) : d_(d) {}
    bool open();                                       // false: not an ext2/3/4 file system
    const std::string &label() const { return label_; }
    std::optional<FileMap> find(const std::string &path);
private:
    struct Inode { uint16_t mode; uint64_t size; uint32_t flags; uint32_t block[15]; };
    bool inode(uint32_t n, Inode &i);
    bool map(const Inode &i, FileMap &m);
    bool indirect(uint32_t block, int level, uint64_t &left, FileMap &m);
    bool extents(const uint8_t *node, size_t len, int depth, uint64_t &next, uint64_t blocks, FileMap &m);
    void add(FileMap &m, uint64_t disk, uint64_t len);
    Disk &d_;
    std::string label_;
    uint32_t block_ = 0, inodesPerGroup_ = 0, inodeSize_ = 128, inodes_ = 0, firstData_ = 0, descSize_ = 32;
    uint64_t budget_ = 0;
};

} // namespace qv
