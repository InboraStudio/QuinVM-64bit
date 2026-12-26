#include "files.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <strings.h>
#include <thread>

namespace qv {
namespace {
template <class T> T get(const uint8_t *p) { T v; memcpy(&v, p, sizeof v); return v; }

std::vector<std::string> split(const std::string &path)
{
    std::vector<std::string> out;
    for (size_t i = 0; i < path.size();) {
        size_t e = std::min(path.find('/', i), path.size());
        if (e > i) out.push_back(path.substr(i, e - i));
        i = e + 1;
    }
    return out;
}
} // namespace

int FileMap::read(Disk &d, void *to) const
{
    struct Job { uint64_t disk, len; uint8_t *at; };
    std::vector<Job> jobs;
    auto *p = static_cast<uint8_t *>(to);
    for (auto &x : pieces) {
        for (uint64_t o = 0; o < x.len; o += 4u << 20) {
            uint64_t n = std::min<uint64_t>(x.len - o, 4u << 20);
            jobs.push_back({x.disk == kHole ? kHole : x.disk + o, n, p + o});
        }
        p += x.len;
    }
    std::atomic<size_t> next{0};
    std::atomic<int> bad{0};
    auto work = [&] {
        for (size_t i; (i = next++) < jobs.size() && !bad;) {
            auto &j = jobs[i];
            if (j.disk == kHole) memset(j.at, 0, j.len);
            else if (int r = d.readBuf(j.disk, j.at, j.len)) bad = r;
        }
    };
    std::vector<std::thread> t;
    size_t helpers = std::min<size_t>({jobs.size() / 2, 7, std::max(1u, std::thread::hardware_concurrency()) - 1});
    for (size_t i = 0; i < helpers; i++) t.emplace_back(work);
    work();
    for (auto &x : t) x.join();
    return bad;
}

std::string FileMap::text(Disk &d, uint64_t limit) const
{
    if (size > limit) return {};
    std::string s(size, 0);
    return read(d, s.data()) ? std::string() : s;
}

// ── ISO 9660, with the Rock Ridge names grub-mkrescue writes ────────────────

std::optional<FileMap> IsoReader::find(const std::string &path)
{
    uint8_t pvd[2048];
    if (d_.size() < 17 * 2048 || d_.readBuf(16 * 2048, pvd, 2048) || memcmp(pvd, "\1CD001", 6)) return {};
    uint32_t at = get<uint32_t>(pvd + 156 + 2), len = get<uint32_t>(pvd + 156 + 10);
    bool dir = true;
    for (auto &want : split(path)) {
        if (!dir || len > (16u << 20) || static_cast<uint64_t>(at) * 2048 + len > d_.size()) return {};
        std::vector<uint8_t> b(len);
        if (d_.readBuf(static_cast<uint64_t>(at) * 2048, b.data(), len)) return {};
        bool hit = false;
        for (size_t o = 0; o + 33 < len && !hit;) {
            uint8_t rl = b[o];
            if (!rl) { o = (o / 2048 + 1) * 2048; continue; }       // records do not cross sectors
            uint8_t nl = b[o + 32];
            if (rl < 34 || o + rl > len || 33u + nl > rl) return {};
            std::string name(reinterpret_cast<char *>(&b[o + 33]), nl);
            if (auto semi = name.find(';'); semi != std::string::npos) name.resize(semi);
            if (!name.empty() && name.back() == '.') name.pop_back();
            std::string rock;
            for (size_t s = 33u + nl + !(nl & 1); s + 4 <= rl;) {
                uint8_t sl = b[o + s + 2];
                if (sl < 4 || s + sl > rl) break;
                if (b[o + s] == 'N' && b[o + s + 1] == 'M' && sl > 5) rock.append(reinterpret_cast<char *>(&b[o + s + 5]), sl - 5u);
                s += sl;
            }
            if (rock.empty() ? !strcasecmp(name.c_str(), want.c_str()) : rock == want) {
                at = get<uint32_t>(&b[o + 2]);
                len = get<uint32_t>(&b[o + 10]);
                dir = b[o + 25] & 2;
                hit = true;
            }
            o += rl;
        }
        if (!hit) return {};
    }
    if (dir || static_cast<uint64_t>(at) * 2048 + len > d_.size()) return {};
    FileMap m;
    m.size = len;
    m.pieces.push_back({static_cast<uint64_t>(at) * 2048, len});
    return m;
}

// ── ext2, and the extents ext4 uses ─────────────────────────────────────────

bool Ext2Reader::open()
{
    uint8_t s[1024];
    if (d_.size() < 4096 || d_.readBuf(1024, s, sizeof s) || get<uint16_t>(s + 56) != 0xEF53) return false;
    uint32_t log = get<uint32_t>(s + 24);
    if (log > 6) return false;
    block_ = 1024u << log;
    inodes_ = get<uint32_t>(s);
    firstData_ = get<uint32_t>(s + 20);
    inodesPerGroup_ = get<uint32_t>(s + 40);
    inodeSize_ = get<uint32_t>(s + 76) ? get<uint16_t>(s + 88) : 128;
    uint32_t incompat = get<uint32_t>(s + 96);
    descSize_ = (incompat & 0x80) ? std::max<uint16_t>(32, get<uint16_t>(s + 254)) : 32;
    label_.assign(reinterpret_cast<char *>(s + 120), strnlen(reinterpret_cast<char *>(s + 120), 16));
    return inodesPerGroup_ && inodeSize_ >= 128 && inodeSize_ <= block_ && descSize_ <= block_;
}

bool Ext2Reader::inode(uint32_t n, Inode &i)
{
    if (!n || n > inodes_) return false;
    uint32_t g = (n - 1) / inodesPerGroup_, k = (n - 1) % inodesPerGroup_;
    uint8_t d[64] = {}, b[128];
    uint64_t at = static_cast<uint64_t>(firstData_ + 1) * block_ + static_cast<uint64_t>(g) * descSize_;
    if (d_.readBuf(at, d, std::min<uint32_t>(descSize_, 64))) return false;
    uint64_t table = get<uint32_t>(d + 8);
    if (descSize_ >= 64) table |= static_cast<uint64_t>(get<uint32_t>(d + 40)) << 32;
    if (!table || d_.readBuf(table * block_ + static_cast<uint64_t>(k) * inodeSize_, b, sizeof b)) return false;
    i.mode = get<uint16_t>(b);
    i.size = get<uint32_t>(b + 4) | (static_cast<uint64_t>(get<uint32_t>(b + 108)) << 32);
    i.flags = get<uint32_t>(b + 32);
    memcpy(i.block, b + 40, sizeof i.block);
    return true;
}

void Ext2Reader::add(FileMap &m, uint64_t disk, uint64_t len)
{
    len = std::min(len, budget_);
    budget_ -= len;
    if (!len) return;
    if (!m.pieces.empty()) {
        auto &l = m.pieces.back();
        if (disk == FileMap::kHole ? l.disk == FileMap::kHole : l.disk != FileMap::kHole && l.disk + l.len == disk) {
            l.len += len;
            return;
        }
    }
    m.pieces.push_back({disk, len});
}

bool Ext2Reader::indirect(uint32_t block, int level, uint64_t &left, FileMap &m)
{
    if (!left) return true;
    uint64_t span = 1;
    for (int i = 0; i < level; i++) span *= block_ / 4;
    if (level == 0 || !block) {
        uint64_t n = std::min(span, left);
        add(m, block ? static_cast<uint64_t>(block) * block_ : FileMap::kHole, n * block_);
        left -= n;
        return true;
    }
    std::vector<uint32_t> t(block_ / 4);
    if (d_.readBuf(static_cast<uint64_t>(block) * block_, t.data(), block_)) return false;
    for (uint32_t b : t) {
        if (!left) break;
        if (!indirect(b, level - 1, left, m)) return false;
    }
    return true;
}

bool Ext2Reader::extents(const uint8_t *node, size_t len, int depth, uint64_t &next, uint64_t blocks, FileMap &m)
{
    if (get<uint16_t>(node) != 0xF30A || depth > 5) return false;
    uint16_t n = get<uint16_t>(node + 2), level = get<uint16_t>(node + 6);
    if (12u + n * 12u > len) return false;
    for (uint16_t i = 0; i < n; i++) {
        const uint8_t *e = node + 12 + i * 12;
        if (level) {
            uint64_t child = get<uint32_t>(e + 4) | (static_cast<uint64_t>(get<uint16_t>(e + 8)) << 32);
            std::vector<uint8_t> b(block_);
            if (d_.readBuf(child * block_, b.data(), block_) || !extents(b.data(), block_, depth + 1, next, blocks, m)) return false;
            continue;
        }
        uint64_t first = get<uint32_t>(e), count = get<uint16_t>(e + 4);
        uint64_t start = get<uint32_t>(e + 8) | (static_cast<uint64_t>(get<uint16_t>(e + 6)) << 32);
        bool unwritten = count > 32768;
        if (unwritten) count -= 32768;
        if (first < next) return false;
        if (first > next) add(m, FileMap::kHole, (first - next) * block_);
        add(m, unwritten ? FileMap::kHole : start * block_, count * block_);
        next = first + count;
    }
    return true;
}

bool Ext2Reader::map(const Inode &i, FileMap &m)
{
    if (i.size > d_.size()) return false;
    m.size = budget_ = i.size;
    uint64_t blocks = (i.size + block_ - 1) / block_;
    if (i.flags & 0x80000) {
        uint64_t next = 0;
        if (!extents(reinterpret_cast<const uint8_t *>(i.block), 60, 0, next, blocks, m)) return false;
        add(m, FileMap::kHole, budget_);
        return true;
    }
    uint64_t left = blocks;
    for (int k = 0; k < 12; k++) if (!indirect(i.block[k], 0, left, m)) return false;
    for (int k = 0; k < 3; k++) if (!indirect(i.block[12 + k], k + 1, left, m)) return false;
    return left == 0;
}

std::optional<FileMap> Ext2Reader::find(const std::string &path)
{
    Inode i{};
    if (!inode(2, i)) return {};
    for (auto &want : split(path)) {
        if ((i.mode & 0xF000) != 0x4000) return {};
        FileMap m;
        if (!map(i, m)) return {};
        std::string b = m.text(d_, 16 << 20);
        auto *p = reinterpret_cast<const uint8_t *>(b.data());
        uint32_t hit = 0;
        for (size_t o = 0; o + 8 <= b.size();) {
            uint16_t rl = get<uint16_t>(p + o + 4);
            uint8_t nl = p[o + 6];
            if (rl < 8 || o + rl > b.size() || 8u + nl > rl) return {};
            if (uint32_t n = get<uint32_t>(p + o); n && nl == want.size() && !memcmp(p + o + 8, want.data(), nl)) { hit = n; break; }
            o += rl;
        }
        if (!hit || !inode(hit, i)) return {};
    }
    if ((i.mode & 0xF000) != 0x8000) return {};
    FileMap m;
    if (!map(i, m)) return {};
    return m;
}

} // namespace qv
