#include "fresh.h"
#include "../boot/files.h"
#include "../os.h"
#include <algorithm>
#include <cstring>
#include <ctime>
#include <map>
#include <random>
#include <unistd.h>

namespace qv {
namespace {

constexpr uint32_t kBlock = 4096, kPerGroup = 32768, kInodes = 2048, kInodeSize = 128, kTable = kInodes * kInodeSize / kBlock;
enum : uint16_t { kDir = 0040000, kFile = 0100000, kLink = 0120000 };

void put16(uint8_t *p, uint32_t v) { p[0] = static_cast<uint8_t>(v); p[1] = static_cast<uint8_t>(v >> 8); }
void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }

struct Node {
    uint16_t mode = 0;                                 // with its kind
    uint32_t uid = 0, gid = 0, time = 0;
    uint64_t at = 0, size = 0;                         // its contents, on the disc
    std::string link;
    uint32_t number = 0;
};
using Nodes = std::map<std::string, Node>;             // by path, without a slash in front; "" is the root. Parents come first

uint64_t octal(const uint8_t *p, size_t n)
{
    uint64_t v = 0;
    for (size_t i = 0; i < n && p[i]; i++) if (p[i] >= '0' && p[i] < '8') v = v * 8 + (p[i] - '0');
    return v;
}

std::string text(const uint8_t *p, size_t n) { return {reinterpret_cast<const char *>(p), strnlen(reinterpret_cast<const char *>(p), n)}; }
const char *const kOnlyStart = "This disc has only the part that starts Quin, not its programs. Use the complete one, which has about 2 GB.";
std::string parent(const std::string &p) { size_t i = p.rfind('/'); return i == std::string::npos ? "" : p.substr(0, i); }

// The files on the disc, without reading what is in them. Owners and rights are already as on a disk of Quin.
bool readTar(Disk &disc, const FileMap::Piece &tar, Nodes &nodes, std::string &err)
{
    std::string longName, longLink;
    uint8_t h[512];
    for (uint64_t at = 0; at + 512 <= tar.len;) {
        if (disc.readBuf(tar.disk + at, h, 512)) { err = "The disc cannot be read"; return false; }
        if (!h[0]) break;
        uint64_t size = octal(h + 124, 12), data = tar.disk + at + 512;
        if (size > tar.len - at - 512) { err = "The files on the disc are cut off"; return false; }
        at += 512 + ((size + 511) & ~511ull);
        if (h[156] == 'L' || h[156] == 'K') {
            std::vector<uint8_t> t(std::min<uint64_t>(size, 4096));
            if (disc.readBuf(data, t.data(), t.size())) { err = "The disc cannot be read"; return false; }
            (h[156] == 'L' ? longName : longLink) = text(t.data(), t.size());
            continue;
        }
        std::string name = text(h, 100), link = text(h + 157, 100);
        if (!memcmp(h + 257, "ustar\0", 6) && h[345]) name = text(h + 345, 155) + "/" + name;
        if (!longName.empty()) name = longName;
        if (!longLink.empty()) link = longLink;
        longName.clear();
        longLink.clear();
        while (name.rfind("./", 0) == 0) name.erase(0, 2);
        while (!name.empty() && name.back() == '/') name.pop_back();
        if (name.empty() || name == "." || ("/" + name + "/").find("/../") != std::string::npos || name[0] == '/') continue;
        Node n;
        n.time = static_cast<uint32_t>(octal(h + 136, 12));
        uint32_t mode = static_cast<uint32_t>(octal(h + 100, 8)) & 07777;
        n.uid = static_cast<uint32_t>(octal(h + 108, 8));
        n.gid = static_cast<uint32_t>(octal(h + 116, 8));
        if (h[156] == '5') n.mode = static_cast<uint16_t>(kDir | mode);
        else if (h[156] == '2') { n.mode = kLink | 0777; n.link = link; }
        else if (h[156] == '0' || !h[156]) {
            n.mode = static_cast<uint16_t>(kFile | mode);
            n.at = data;
            n.size = size;
        } else continue;
        nodes[name] = n;
    }
    if (nodes.empty()) err = "There are no files on the disc";
    return !nodes.empty();
}

class Builder {
public:
    Builder(Disk &d, uint64_t bytes, Disk &disc) : d_(d), disc_(disc), blocks_(static_cast<uint32_t>(bytes / kBlock)), groups_(blocks_ / kPerGroup),
        table_((groups_ * 32 + kBlock - 1) / kBlock), used_(groups_, std::vector<uint8_t>(kBlock)), dirs_(groups_), inodes_(11) {}

    bool build(Nodes &nodes, std::string &err, const std::function<bool(double)> &progress)
    {
        for (uint32_t g = 0; g < groups_; g++) for (uint32_t b = 0; b < first(g); b++) take(g * kPerGroup + b);
        nodes[""].number = 2;
        nodes["lost+found"].number = 11;               // where every ext2 has it
        for (auto &[p, n] : nodes) if (!n.number) n.number = ++inodes_;
        if (inodes_ > groups_ * kInodes) { err = "This disk is too small for Quin"; return false; }
        std::map<std::string, std::vector<const std::pair<const std::string, Node> *>> in;
        uint64_t all = 0, done = 0;
        for (auto &x : nodes) { if (!x.first.empty()) in[parent(x.first)].push_back(&x); all += x.second.size; }
        for (auto &[p, n] : nodes) {
            std::vector<uint8_t> inode(kInodeSize), list;
            uint32_t links = 1;
            const uint8_t *data = nullptr;             // of a file: it comes from the disc, a piece at a time
            uint64_t size = n.size;
            bool dir = (n.mode & 0170000) == kDir;
            if (dir) {
                links = 2;
                size_t last = 0;
                auto entry = [&](const std::string &name, uint32_t number, uint16_t mode) {
                    size_t need = (8 + name.size() + 3) & ~size_t{3}, at = list.size();
                    if (at % kBlock + need > kBlock || !at) {
                        if (at) { size_t end = (at + kBlock - 1) / kBlock * kBlock; put16(&list[last + 4], static_cast<uint32_t>(end - last)); at = end; }
                    }
                    list.resize(at + need);
                    put32(&list[at], number);
                    put16(&list[at + 4], static_cast<uint32_t>(need));
                    list[at + 6] = static_cast<uint8_t>(name.size());
                    list[at + 7] = (mode & 0170000) == kDir ? 2 : (mode & 0170000) == kLink ? 7 : 1;
                    memcpy(&list[at + 8], name.data(), name.size());
                    last = at;
                };
                entry(".", n.number, kDir);
                entry("..", p.empty() ? 2 : nodes[parent(p)].number, kDir);
                for (auto *x : in[p]) {
                    std::string name = x->first.substr(p.empty() ? 0 : p.size() + 1);
                    if (name.size() > 255) { err = "A name on the disc is too long: " + x->first; return false; }
                    entry(name, x->second.number, x->second.mode);
                    if ((x->second.mode & 0170000) == kDir) links++;
                }
                size_t end = (list.size() + kBlock - 1) / kBlock * kBlock;
                put16(&list[last + 4], static_cast<uint32_t>(end - last));
                list.resize(end);
                data = list.data();
                size = list.size();
                dirs_[(n.number - 1) / kInodes]++;
            }
            if (!n.link.empty()) { data = reinterpret_cast<const uint8_t *>(n.link.data()); size = n.link.size(); }
            put16(&inode[0], n.mode);
            put16(&inode[2], n.uid);
            put32(&inode[4], static_cast<uint32_t>(size));
            for (int i : {8, 12, 16}) put32(&inode[static_cast<size_t>(i)], n.time);
            put16(&inode[24], n.gid);
            put16(&inode[26], links);
            if (!n.link.empty() && size < 60) memcpy(&inode[40], data, size);
            else if (!store(data, n.at, size, &inode[40], &inode[28], err)) return false;
            if (!write(inodeAt(n.number), inode.data(), inode.size(), err)) return false;
            done += n.size;
            if (progress && !progress(all ? static_cast<double>(done) / static_cast<double>(all) : 1)) { err = "Stopped"; return false; }
        }
        return finish(err);
    }

private:
    // Copies of the superblock and the table of groups are in group 0, 1 and those that are a power of 3, 5 or 7.
    static bool copy(uint32_t g)
    {
        if (g < 2) return true;
        for (uint32_t b : {3u, 5u, 7u}) { uint32_t x = g; while (!(x % b)) x /= b; if (x == 1) return true; }
        return false;
    }
    uint32_t maps(uint32_t g) const { return copy(g) ? 1 + table_ : 0; }
    uint32_t first(uint32_t g) const { return maps(g) + 2 + kTable; }           // the first block for files
    uint64_t inodeAt(uint32_t n) const { uint32_t g = (n - 1) / kInodes; return (uint64_t{g} * kPerGroup + maps(g) + 2) * kBlock + uint64_t{(n - 1) % kInodes} * kInodeSize; }
    void take(uint32_t b) { used_[b / kPerGroup][b % kPerGroup / 8] |= static_cast<uint8_t>(1 << (b % 8)); }

    bool write(uint64_t at, const void *p, size_t n, std::string &err)
    {
        int r = d_.writeBuf(at, p, n);
        if (r) err = std::string("The new disk cannot be written: ") + strerror(-r);
        return !r;
    }

    uint32_t next()
    {
        while (next_ < groups_ * kPerGroup && used_[next_ / kPerGroup][next_ % kPerGroup / 8] >> (next_ % 8) & 1) next_++;
        if (next_ >= groups_ * kPerGroup) return 0;
        take(next_);
        return next_++;
    }

    // The contents, and the numbers of their blocks in `map` as an inode has them. count: in units of 512 bytes.
    bool store(const uint8_t *data, uint64_t from, uint64_t size, uint8_t *map, uint8_t *count, std::string &err)
    {
        std::vector<uint32_t> at;
        uint32_t metas = 0;
        uint64_t todo = 0;                             // what is not written yet, blocks that follow each other
        auto flush = [&](uint64_t upTo) {
            if (todo == upTo) return true;
            uint64_t off = todo * kBlock, n = std::min(size, upTo * kBlock) - off;
            std::vector<uint8_t> whole((n + kBlock - 1) / kBlock * kBlock);
            if (data) memcpy(whole.data(), data + off, n);
            else if (disc_.readBuf(from + off, whole.data(), n)) { err = "The disc cannot be read"; return false; }
            bool ok = write(uint64_t{at[todo]} * kBlock, whole.data(), whole.size(), err);
            todo = upTo;
            return ok;
        };
        for (uint64_t i = 0; i * kBlock < size; i++) {
            uint32_t b = next();
            if (!b) { err = "This disk is too small for Quin"; return false; }
            if (i && (b != at.back() + 1 || i - todo >= 256) && !flush(i)) return false;
            at.push_back(b);
        }
        if (!flush(at.size())) return false;
        size_t used = 0;
        for (; used < 12 && used < at.size(); used++) put32(map + used * 4, at[used]);
        // One block of numbers, or one of such blocks, and so on.
        std::function<uint32_t(int)> tree = [&](int level) -> uint32_t {
            uint32_t me = next();
            if (!me) return 0;
            metas++;
            std::vector<uint8_t> b(kBlock);
            for (size_t i = 0; i < 1024 && used < at.size(); i++) {
                uint32_t x = level == 1 ? at[used++] : tree(level - 1);
                if (!x) return 0;
                put32(&b[i * 4], x);
            }
            return write(uint64_t{me} * kBlock, b.data(), b.size(), err) ? me : 0;
        };
        for (int level = 1; level <= 3 && used < at.size(); level++) {
            uint32_t b = tree(level);
            if (!b) { if (err.empty()) err = "This disk is too small for Quin"; return false; }
            put32(map + (11 + level) * 4, b);
        }
        put32(count, static_cast<uint32_t>((at.size() + metas) * (kBlock / 512)));
        return true;
    }

    bool finish(std::string &err)
    {
        std::vector<uint8_t> table(size_t{table_} * kBlock), sb(1024);
        uint32_t freeBlocks = 0, freeInodes = 0;
        for (uint32_t g = 0; g < groups_; g++) {
            std::vector<uint8_t> inodes(kBlock, 0xff);
            uint32_t have = std::min(kInodes, inodes_ > g * kInodes ? inodes_ - g * kInodes : 0), free = 0;
            for (uint32_t i = have; i < kInodes; i++) inodes[i / 8] &= static_cast<uint8_t>(~(1 << (i % 8)));
            for (uint8_t b : used_[g]) free += 8 - static_cast<uint32_t>(__builtin_popcount(b));
            uint32_t at = g * kPerGroup + maps(g);
            uint8_t *d = &table[size_t{g} * 32];
            put32(d, at);
            put32(d + 4, at + 1);
            put32(d + 8, at + 2);
            put16(d + 12, free);
            put16(d + 14, kInodes - have);
            put16(d + 16, dirs_[g]);
            freeBlocks += free;
            freeInodes += kInodes - have;
            if (!write(uint64_t{at} * kBlock, used_[g].data(), kBlock, err) || !write(uint64_t{at + 1} * kBlock, inodes.data(), kBlock, err)) return false;
        }
        uint32_t now = static_cast<uint32_t>(time(nullptr));
        put32(&sb[0], groups_ * kInodes);
        put32(&sb[4], groups_ * kPerGroup);
        put32(&sb[8], groups_ * kPerGroup / 20);       // kept for the system
        put32(&sb[12], freeBlocks);
        put32(&sb[16], freeInodes);
        put32(&sb[24], 2);                             // blocks of 4096
        put32(&sb[28], 2);
        put32(&sb[32], kPerGroup);
        put32(&sb[36], kPerGroup);
        put32(&sb[40], kInodes);
        put32(&sb[48], now);
        put16(&sb[54], 0xffff);
        put16(&sb[56], 0xef53);
        put16(&sb[58], 1);                             // clean
        put16(&sb[60], 1);
        put32(&sb[64], now);
        put32(&sb[76], 1);
        put32(&sb[84], 11);
        put16(&sb[88], kInodeSize);
        put32(&sb[96], 2);                             // entries say what they are
        put32(&sb[100], 3);                            // few copies of the superblock, large files
        std::random_device random;
        for (size_t i = 0; i < 4; i++) put32(&sb[104 + i * 4], random());
        sb[110] = (sb[110] & 0x0f) | 0x40;
        sb[112] = (sb[112] & 0x3f) | 0x80;
        memcpy(&sb[120], "QUINOS_DISK", 11);
        put32(&sb[264], now);
        for (uint32_t g = groups_; g--;) {             // the first one last: until then it is no file system
            if (!copy(g)) continue;
            put16(&sb[90], g);
            uint64_t at = uint64_t{g} * kPerGroup * kBlock;
            if (!write(at + kBlock, table.data(), table.size(), err) || !write(at + (g ? 0 : 1024), sb.data(), sb.size(), err)) return false;
        }
        if (int r = d_.flush()) { err = std::string("The new disk cannot be written: ") + strerror(-r); return false; }
        return true;
    }

    Disk &d_, &disc_;
    uint32_t blocks_, groups_, table_;
    std::vector<std::vector<uint8_t>> used_;
    std::vector<uint32_t> dirs_;
    uint32_t inodes_, next_ = 0;
};

std::unique_ptr<Disk> openDisc(const std::string &iso, std::string &err)
{
    auto d = Disk::open(iso, false, err);
    if (!d) return nullptr;
    IsoReader r(*d);
    auto kernel = r.find("/boot/quin_kernel.elf"), files = r.find("/boot/initrd.tar");
    if (!kernel || !files) { err = iso.substr(iso.rfind('/') + 1) + " is not a Quin disc: it has no " + (kernel ? "/boot/initrd.tar" : "/boot/quin_kernel.elf"); return nullptr; }
    return d;
}

} // namespace

bool isQuinDisc(const std::string &iso, std::string &err) { return static_cast<bool>(openDisc(iso, err)); }

bool lacksPrograms(Disk &disk)
{
    Ext2Reader fs(disk);
    return fs.open() && fs.find("/bin/r3_filemanager.elf") && !fs.find("/opt/ladybird/bin/ladybird") &&
           !fs.find("/usr/lib/tcc/libtcc1.a");       // the Browser is a package now: a whole Quin may come without its engine
}

bool isWholeQuin(const std::string &iso)
{
    std::string err;
    auto d = openDisc(iso, err);
    return d && IsoReader(*d).find("/quin/system.tar");
}

bool makeQuinDisk(const std::string &path, uint64_t bytes, const std::string &iso, std::string &err, const std::function<bool(double)> &progress)
{
    if (bytes < kSmallestDisk << 30 || bytes > kLargestDisk << 30) { err = "A disk can have from " + std::to_string(kSmallestDisk) + " to " + std::to_string(kLargestDisk) + " GB"; return false; }
    bytes = bytes >> 27 << 27;                         // whole groups
    auto disc = openDisc(iso, err);
    if (!disc) return false;
    auto all = IsoReader(*disc).find("/quin/system.tar");
    // The start files alone make a disk that starts, but with the old Browser and no updates. That is worse than none.
    if (!all || all->pieces.size() != 1) { err = kOnlyStart; return false; }
    Nodes nodes;
    if (!readTar(*disc, all->pieces[0], nodes, err)) return false;
    auto &lost = nodes["lost+found"];
    lost.mode = kDir | 0700;
    auto &root = nodes[""];
    root.mode = kDir | 0755;
    root.time = lost.time = static_cast<uint32_t>(time(nullptr));
    if (!Disk::create(path, bytes, err)) return false;
    auto d = Disk::open(path, true, err);
    bool ok = d && Builder(*d, bytes, *disc).build(nodes, err, progress);
    d.reset();
    if (!ok) unlink(path.c_str());
    return ok;
}

} // namespace qv
