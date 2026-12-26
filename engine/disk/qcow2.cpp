// qcow2.cpp -- QEMU's disk format, from its published specification (docs/interop/qcow2.txt), so images move freely
// between QuinVM and QEMU.
//
// What the guest wrote since its last flush may be lost in a power cut, like on a real drive, but the image itself must
// always stay readable. So new clusters are written first, then the tables that point to them, with a sync in between.
#include "disk.h"
#include "../os.h"
#include "../pc.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <endian.h>
#include <fcntl.h>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <zlib.h>

namespace qv {
namespace {

constexpr uint64_t kCopied = 1ull << 63, kCompressed = 1ull << 62, kZero = 1;
constexpr uint64_t kOffset = 0x00FFFFFFFFFFFE00ull;

struct Header {                                        // big endian on disk
    uint32_t magic, version;
    uint64_t backingOff;
    uint32_t backingLen, clusterBits;
    uint64_t size;
    uint32_t crypt, l1Size;
    uint64_t l1Off, refOff;
    uint32_t refClusters, snapshots;
    uint64_t snapOff;
    uint64_t incompatible, compatible, autoclear;      // version 3
    uint32_t refOrder, headerLen;
} __attribute__((packed));
static_assert(sizeof(Header) == 104);

int preadFull(int fd, void *p, size_t n, uint64_t off) { return preadvAll(fd, {{p, n}}, off, false); }
int pwriteFull(int fd, const void *p, size_t n, uint64_t off) { return pwritevAll(fd, {{const_cast<void *>(p), n}}, off); }

class Qcow2 final : public Disk {
public:
    Qcow2(int fd, bool writable) : fd_(fd), writable_(writable) {}
    ~Qcow2() override { if (writable_) flush(); close(fd_); }

    bool load(const std::string &path, std::string &err)
    {
        Header h{};
        if (preadFull(fd_, &h, sizeof h, 0) < 0) return fail(err, path, "cannot be read");
        uint32_t version = be32toh(h.version);
        bits_ = be32toh(h.clusterBits);
        size_ = be64toh(h.size);
        uint64_t incompatible = version >= 3 ? be64toh(h.incompatible) : 0;
        uint32_t order = version >= 3 ? be32toh(h.refOrder) : 4;
        if (version < 2 || version > 3 || bits_ < 9 || bits_ > 21) return fail(err, path, "is not a qcow2 version QuinVM knows");
        if (h.crypt) return fail(err, path, "is encrypted");
        if (incompatible & 3) return fail(err, path, "was not closed properly. Run: qemu-img check -r all on it");
        if (incompatible) return fail(err, path, "uses qcow2 features QuinVM does not have");
        if (order != 4) return fail(err, path, "has an unusual refcount size");
        if (writable_ && be32toh(h.snapshots)) return fail(err, path, "contains QEMU snapshots; QuinVM will not write to it");
        cluster_ = 1ull << bits_;
        l2Entries_ = cluster_ / 8;
        struct stat st{};
        fstat(fd_, &st);
        auto fileSize = static_cast<uint64_t>(st.st_size);
        uint64_t l1n = be32toh(h.l1Size), need = (size_ + cluster_ * l2Entries_ - 1) / (cluster_ * l2Entries_);
        l1Off_ = be64toh(h.l1Off);
        uint64_t refOff = be64toh(h.refOff), refN = static_cast<uint64_t>(be32toh(h.refClusters)) << bits_;
        if (l1n < need || l1n > (32u << 20) / 8 || l1Off_ > fileSize || l1n * 8 > fileSize - l1Off_ ||
            refOff > fileSize || refN > fileSize - refOff || refN > (64u << 20) || (l1Off_ | refOff) & (cluster_ - 1))
            return fail(err, path, "is damaged");
        l1_.resize(l1n);
        refTable_.resize(refN / 8);
        refOff_ = refOff;
        if (preadFull(fd_, l1_.data(), l1n * 8, l1Off_) < 0 || preadFull(fd_, refTable_.data(), refN, refOff) < 0)
            return fail(err, path, "cannot be read");
        for (auto &e : l1_) e = be64toh(e);
        for (auto &e : refTable_) e = be64toh(e);
        end_ = (fileSize + cluster_ - 1) & ~(cluster_ - 1);

        uint32_t blen = be32toh(h.backingLen);
        if (be64toh(h.backingOff) && blen) {
            if (blen > 1023) return fail(err, path, "is damaged");
            std::string b(blen, 0);
            if (preadFull(fd_, b.data(), blen, be64toh(h.backingOff)) < 0) return fail(err, path, "cannot be read");
            if (!absolute(b)) {
                auto slash = path.rfind('/');
                if (slash != std::string::npos) b = path.substr(0, slash + 1) + b;
            }
            static thread_local int depth = 0;
            if (depth > 32) return fail(err, path, "has too long a chain of backing files");
            depth++;
            backing_ = Disk::open(b, false, err);
            depth--;
            if (!backing_) return false;
        }
        return true;
    }

    uint64_t size() const override { return size_; }

    int read(uint64_t off, const IoVec &v, bool nowait) override
    {
        size_t total = iovLen(v), pos = 0;
        if (off > size_ || total > size_ - off) return -EINVAL;
        std::shared_lock lk(m_, std::defer_lock);
        if (nowait) { if (!lk.try_lock()) return -EAGAIN; }
        else lk.lock();
        while (pos < total) {
            Map m{};
            if (int r = lookup(off + pos, total - pos, m, nowait)) {
                if (r != 1) return r;
                lk.unlock();                           // the table that covers this is not loaded yet
                { std::unique_lock w(m_); if (int e = loadL2(l1Index(off + pos))) return e; }
                lk.lock();
                continue;
            }
            IoVec part = iovSlice(v, pos, m.len);
            int r = 0;
            switch (m.kind) {
            case Map::Data: r = preadvAll(fd_, part, m.host, nowait); break;
            case Map::Zero: zero(part); break;
            case Map::Backing: r = readBacking(off + pos, part, nowait); break;
            case Map::Packed: r = nowait ? -EAGAIN : readPacked(m, off + pos, part); break;
            }
            if (r) return r;
            pos += m.len;
        }
        return 0;
    }

    int write(uint64_t off, const IoVec &v) override
    {
        size_t total = iovLen(v), pos = 0;
        if (!writable_) return -EROFS;
        if (off > size_ || total > size_ - off) return -EINVAL;
        while (pos < total) {
            {
                std::shared_lock lk(m_);               // already allocated: several writers at once
                Map m{};
                int r = lookup(off + pos, total - pos, m, false);
                if (r < 0) return r;
                if (r == 0 && m.kind == Map::Data && m.owned) {
                    if ((r = pwritevAll(fd_, iovSlice(v, pos, m.len), m.host))) return r;
                    pos += m.len;
                    continue;
                }
            }
            std::unique_lock lk(m_);
            size_t n = 0;
            if (int r = writeNew(off + pos, iovSlice(v, pos, total - pos), n)) return r;
            pos += n;
        }
        return 0;
    }

    int flush() override
    {
        if (!writable_) return 0;
        std::unique_lock lk(m_);
        if (!dirtyL2_.empty()) {
            if (fdatasync(fd_) < 0) return -errno;     // data and refcounts, before anything points to them
            for (uint64_t i : dirtyL2_) {
                auto &t = l2_.at(i);
                std::vector<uint64_t> be(t.size());
                std::transform(t.begin(), t.end(), be.begin(), [](uint64_t x) { return htobe64(x); });
                if (int r = pwriteFull(fd_, be.data(), cluster_, l1_[i] & kOffset)) return r;
            }
        }
        if (!dirtyL1_.empty()) {
            if (fdatasync(fd_) < 0) return -errno;
            for (uint64_t i : dirtyL1_) {
                uint64_t e = htobe64(l1_[i]);
                if (int r = pwriteFull(fd_, &e, 8, l1Off_ + i * 8)) return r;
            }
        }
        dirtyL2_.clear();
        dirtyL1_.clear();
        return fdatasync(fd_) < 0 ? -errno : 0;
    }

private:
    struct Map {
        enum Kind { Data, Zero, Backing, Packed } kind;
        uint64_t host;
        size_t len;
        bool owned;                                    // ours alone, so it may be written in place
    };

    static bool fail(std::string &err, const std::string &path, const char *what) { err = path + " " + what; return false; }
    uint64_t l1Index(uint64_t off) const { return off / (cluster_ * l2Entries_); }
    uint64_t l2Index(uint64_t off) const { return (off >> bits_) % l2Entries_; }
    static void zero(const IoVec &v) { for (auto &i : v) memset(i.iov_base, 0, i.iov_len); }

    // Where `off` lives, and for how long that goes on in one piece. 1: its L2 table must be loaded first.
    int lookup(uint64_t off, size_t want, Map &m, bool)
    {
        uint64_t in = off & (cluster_ - 1);
        uint64_t i1 = l1Index(off);
        if (!(l1_[i1] & kOffset)) {
            uint64_t span = cluster_ * l2Entries_;
            m = {Map::Backing, 0, static_cast<size_t>(std::min<uint64_t>(want, span - off % span)), false};
            return 0;
        }
        auto it = l2_.find(i1);
        if (it == l2_.end()) return 1;
        auto &t = it->second;
        uint64_t i2 = l2Index(off);
        m = classify(t[i2]);
        m.len = static_cast<size_t>(std::min<uint64_t>(want, cluster_ - in));
        if (m.kind == Map::Packed) return 0;
        for (uint64_t k = i2 + 1; m.len < want && k < l2Entries_; k++) {       // neighbours that continue it
            Map n = classify(t[k]);
            if (n.kind != m.kind || n.owned != m.owned || (m.kind == Map::Data && n.host != m.host + ((k - i2) << bits_))) break;
            m.len = static_cast<size_t>(std::min<uint64_t>(want, m.len + cluster_));
        }
        if (m.kind == Map::Data) m.host += in;
        return 0;
    }

    Map classify(uint64_t e) const
    {
        if (e & kCompressed) return {Map::Packed, e, 0, false};
        if (e & kZero) return {Map::Zero, 0, 0, false};
        if (!(e & kOffset)) return {Map::Backing, 0, 0, false};
        return {Map::Data, e & kOffset, 0, (e & kCopied) != 0};
    }

    int loadL2(uint64_t i1)
    {
        if (l2_.count(i1) || !(l1_[i1] & kOffset)) return 0;
        uint64_t at = l1_[i1] & kOffset;
        if (at & (cluster_ - 1) || at + cluster_ > end_) return -EIO;
        std::vector<uint64_t> t(l2Entries_);
        if (int r = preadFull(fd_, t.data(), cluster_, at)) return r;
        for (auto &e : t) e = be64toh(e);
        for (auto &e : t)                              // a damaged table must not send us outside the file
            if (!(e & kCompressed) && (e & kOffset) && ((e & kOffset & (cluster_ - 1)) || (e & kOffset) >= end_)) return -EIO;
        l2_.emplace(i1, std::move(t));
        return 0;
    }

    int readBacking(uint64_t off, const IoVec &v, bool nowait)
    {
        if (!backing_ || off >= backing_->size()) { zero(v); return 0; }
        size_t n = iovLen(v), have = static_cast<size_t>(std::min<uint64_t>(n, backing_->size() - off));
        if (have < n) zero(iovSlice(v, have, n - have));
        return backing_->read(off, iovSlice(v, 0, have), nowait);
    }

    int readPacked(const Map &m, uint64_t off, const IoVec &v)
    {
        uint32_t x = 62 - (bits_ - 8);
        uint64_t at = m.host & ((1ull << x) - 1);
        uint64_t sectors = ((m.host >> x) & ((1ull << (bits_ - 8)) - 1)) + 1;
        std::vector<uint8_t> in(sectors * 512 - (at & 511)), out(cluster_);
        if (int r = preadFull(fd_, in.data(), in.size(), at)) return r;
        z_stream z{};
        if (inflateInit2(&z, -12) != Z_OK) return -ENOMEM;
        z.next_in = in.data(); z.avail_in = static_cast<uInt>(in.size());
        z.next_out = out.data(); z.avail_out = static_cast<uInt>(out.size());
        int r = inflate(&z, Z_FINISH);
        inflateEnd(&z);
        if ((r != Z_STREAM_END && r != Z_BUF_ERROR) || z.avail_out) return -EIO;
        const uint8_t *p = out.data() + (off & (cluster_ - 1));
        for (auto &i : v) { memcpy(i.iov_base, p, i.iov_len); p += i.iov_len; }
        return 0;
    }

    // Takes a run of clusters at the end of the file and counts them as used.
    int allocate(uint64_t n, uint64_t &at)
    {
        uint64_t perBlock = cluster_ / 2;
        for (;;) {                                     // the counters for the run have to exist first
            uint64_t first = end_ >> bits_, last = first + n - 1;
            bool grew = false;
            for (uint64_t b = first / perBlock; b <= last / perBlock; b++) {
                if (b >= refTable_.size()) return -ENOSPC;
                if (refTable_[b]) continue;
                uint64_t blockAt = end_;
                std::vector<uint8_t> z(cluster_);
                if (int r = pwriteFull(fd_, z.data(), cluster_, blockAt)) return r;
                end_ += cluster_;
                refTable_[b] = blockAt;
                uint64_t self = blockAt >> bits_;
                if (self / perBlock != b && !refTable_[self / perBlock]) return -EIO;
                if (int r = setRef(self, 1)) return r;
                if (fdatasync(fd_) < 0) return -errno;
                uint64_t e = htobe64(blockAt);
                if (int r = pwriteFull(fd_, &e, 8, refOff_ + b * 8)) return r;
                grew = true;
                break;
            }
            if (!grew) break;
        }
        at = end_;
        for (uint64_t i = 0; i < n;) {
            uint64_t c = (at >> bits_) + i, k = std::min(n - i, perBlock - c % perBlock);
            std::vector<uint16_t> ones(k, htobe16(1));
            if (int r = pwriteFull(fd_, ones.data(), k * 2, (refTable_[c / perBlock] & kOffset) + (c % perBlock) * 2)) return r;
            i += k;
        }
        end_ += n << bits_;
        return 0;
    }

    int setRef(uint64_t clusterNo, uint16_t v)
    {
        uint64_t perBlock = cluster_ / 2;
        v = htobe16(v);
        return pwriteFull(fd_, &v, 2, (refTable_[clusterNo / perBlock] & kOffset) + (clusterNo % perBlock) * 2);
    }

    // Writes into clusters this image does not have yet (or has packed), filling up partial ones with the old contents.
    int writeNew(uint64_t off, const IoVec &v, size_t &done)
    {
        uint64_t i1 = l1Index(off);
        if (!(l1_[i1] & kOffset)) {
            uint64_t at = 0;
            if (int r = allocate(1, at)) return r;
            std::vector<uint8_t> z(cluster_);
            if (int r = pwriteFull(fd_, z.data(), cluster_, at)) return r;
            l1_[i1] = at | kCopied;
            l2_.emplace(i1, std::vector<uint64_t>(l2Entries_));
            dirtyL1_.insert(i1);
            dirtyL2_.insert(i1);
        } else if (int r = loadL2(i1)) return r;
        auto &t = l2_.at(i1);

        uint64_t in = off & (cluster_ - 1), i2 = l2Index(off);
        Map first = classify(t[i2]);
        if (first.kind == Map::Data && first.owned) { done = 0; return 0; }     // another writer was quicker
        size_t total = iovLen(v);
        uint64_t n = 1;
        while (i2 + n < l2Entries_ && (n << bits_) < in + total) {
            Map m = classify(t[i2 + n]);
            if (m.kind == Map::Data && m.owned) break;
            n++;
        }
        size_t len = static_cast<size_t>(std::min<uint64_t>(total, (n << bits_) - in));
        uint64_t at = 0;
        if (int r = allocate(n, at)) return r;

        uint64_t start = off - in, tail = in + len, tailEnd = (tail + cluster_ - 1) & ~(cluster_ - 1);
        std::vector<uint8_t> head(in), rest(tailEnd - tail);
        if (!head.empty()) if (int r = oldContents(t, start, head)) return r;
        if (!rest.empty()) if (int r = oldContents(t, start + tail, rest)) return r;
        IoVec w;
        if (!head.empty()) w.push_back({head.data(), head.size()});
        for (auto &i : iovSlice(v, 0, len)) w.push_back(i);
        if (!rest.empty()) w.push_back({rest.data(), rest.size()});
        if (int r = pwritevAll(fd_, w, at)) return r;
        for (uint64_t k = 0; k < n; k++) t[i2 + k] = (at + (k << bits_)) | kCopied;
        dirtyL2_.insert(i1);
        done = len;
        return 0;
    }

    int oldContents(const std::vector<uint64_t> &t, uint64_t off, std::vector<uint8_t> &out)
    {
        IoVec v{{out.data(), out.size()}};
        if (off >= size_) { zero(v); return 0; }
        Map m = classify(t[l2Index(off)]);
        switch (m.kind) {
        case Map::Data: return preadvAll(fd_, v, m.host + (off & (cluster_ - 1)), false);
        case Map::Zero: zero(v); return 0;
        case Map::Packed: return readPacked(m, off, v);
        default: return readBacking(off, v, false);
        }
    }

    int fd_;
    bool writable_;
    uint32_t bits_ = 16;
    uint64_t size_ = 0, cluster_ = 0, l2Entries_ = 0, l1Off_ = 0, refOff_ = 0, end_ = 0;
    std::vector<uint64_t> l1_, refTable_;
    std::unordered_map<uint64_t, std::vector<uint64_t>> l2_;
    std::set<uint64_t> dirtyL1_, dirtyL2_;
    std::unique_ptr<Disk> backing_;
    std::shared_mutex m_;
};

bool makeImage(const std::string &path, uint64_t size, const std::string &backing, const char *format, std::string &err)
{
    constexpr uint64_t C = 65536;
    if (backing.size() > 1023) { err = "The path of the original disk is too long"; return false; }
    uint64_t l1n = std::max<uint64_t>(1, (size + C * (C / 8) - 1) / (C * (C / 8)));
    uint64_t l1c = (l1n * 8 + C - 1) / C, used = 3 + l1c;            // header, refcount table, one block, L1
    std::vector<uint8_t> img(used * C);
    Header h{};
    h.magic = htobe32(0x514649FB); h.version = htobe32(3); h.clusterBits = htobe32(16); h.size = htobe64(size);
    h.l1Size = htobe32(static_cast<uint32_t>(l1n)); h.l1Off = htobe64(3 * C);
    h.refOff = htobe64(C); h.refClusters = htobe32(1); h.refOrder = htobe32(4); h.headerLen = htobe32(104);
    size_t p = 104;
    if (!backing.empty()) {
        uint32_t ext[2] = {htobe32(0xE2792ACA), htobe32(static_cast<uint32_t>(strlen(format)))};
        memcpy(&img[p], ext, 8);
        memcpy(&img[p + 8], format, strlen(format));
        p += 8 + ((strlen(format) + 7) & ~size_t{7});
    }
    p += 8;                                            // end of the extensions
    if (!backing.empty()) {
        h.backingOff = htobe64(p);
        h.backingLen = htobe32(static_cast<uint32_t>(backing.size()));
        memcpy(&img[p], backing.data(), backing.size());
    }
    memcpy(img.data(), &h, sizeof h);
    uint64_t block = htobe64(2 * C);
    memcpy(&img[C], &block, 8);
    for (uint64_t i = 0; i < used; i++) img[2 * C + i * 2 + 1] = 1;
    int fd = qv::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_PARALLEL, 0644);
    if (fd < 0) { err = path + ": " + strerror(errno); return false; }
    int r = pwriteFull(fd, img.data(), img.size(), 0);
    if (!r && fsync(fd) < 0) r = -errno;
    close(fd);
    if (r) { err = path + ": " + strerror(-r); unlink(path.c_str()); return false; }
    return true;
}

} // namespace

std::unique_ptr<Disk> openQcow2(int fd, const std::string &path, bool writable, std::string &err)
{
    auto q = std::make_unique<Qcow2>(fd, writable);
    if (!q->load(path, err)) return nullptr;
    return q;
}

bool Disk::createOverlay(const std::string &path, const std::string &backing, std::string &err)
{
    std::string full = fullPath(backing);
    if (full.empty()) { err = backing + ": " + strerror(errno); return false; }
    auto d = Disk::open(full, false, err);
    if (!d) return false;
    char magic[4] = {};
    int fd = qv::open(full.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { if (pread(fd, magic, 4, 0) != 4) magic[0] = 0; close(fd); }
    return makeImage(path, d->size(), full, memcmp(magic, "QFI\xfb", 4) ? "raw" : "qcow2", err);
}

std::string Disk::backingOf(const std::string &path)
{
    Header h{};
    std::string b;
    int fd = qv::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return b;
    if (pread(fd, &h, sizeof h, 0) == sizeof h && be32toh(h.magic) == 0x514649FB && h.backingOff && be32toh(h.backingLen) < 1024) {
        b.resize(be32toh(h.backingLen));
        if (pread(fd, b.data(), b.size(), static_cast<off_t>(be64toh(h.backingOff))) != static_cast<ssize_t>(b.size())) b.clear();
    }
    close(fd);
    if (!b.empty() && !absolute(b)) b = path.substr(0, path.rfind('/') + 1) + b;
    return b;
}

bool Disk::setBacking(const std::string &path, const std::string &backing, std::string &err)
{
    Header h{};
    int fd = qv::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) { err = path + ": " + strerror(errno); return false; }
    bool ok = pread(fd, &h, sizeof h, 0) == sizeof h && be32toh(h.magic) == 0x514649FB && h.backingOff;
    uint64_t at = be64toh(h.backingOff), old = be32toh(h.backingLen);
    // It has to stay in the first cluster, and what follows the old name there has to be free.
    std::vector<char> after(backing.size() > old ? backing.size() - old : 0);
    ok = ok && backing.size() < 1024 && old < 1024 && at + backing.size() <= 1ull << be32toh(h.clusterBits);
    ok = ok && (after.empty() || pread(fd, after.data(), after.size(), static_cast<off_t>(at + old)) == static_cast<ssize_t>(after.size()));
    ok = ok && std::all_of(after.begin(), after.end(), [](char c) { return !c; });
    if (!ok) err = path + ": the name of the disk below it cannot be changed";
    else {
        std::string name = backing;
        name.resize(std::max<size_t>(name.size(), old));
        h.backingLen = htobe32(static_cast<uint32_t>(backing.size()));
        ok = pwriteFull(fd, name.data(), name.size(), at) == 0 && pwriteFull(fd, &h, sizeof h, 0) == 0 && !fsync(fd);
        if (!ok) err = path + ": it cannot be written";
    }
    close(fd);
    return ok;
}

bool Disk::create(const std::string &path, uint64_t bytes, std::string &err) { return makeImage(path, bytes, "", "", err); }

} // namespace qv
