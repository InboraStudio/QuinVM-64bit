#include "state.h"
#include "os.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <lz4.h>
#include <mutex>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <thread>
#include <unistd.h>
#include <zlib.h>

namespace qv {
namespace {

// The file: this, the packed memory, the devices, the list of pieces. Written last, so half a file never looks whole.
struct Header {
    char magic[8];
    uint32_t version, headLen, headSum, devicesSum;
    uint64_t devicesAt, devicesLen, piecesAt, pieces, memory, end;
    uint32_t piecesSum, sum;                           // sum: of everything before it
};
struct Piece { uint64_t at; uint32_t number, packed, sum, pages; uint64_t map[4]; };    // map: which of its 256 pages follow
constexpr char kMagic[8] = {'Q', 'U', 'I', 'N', 'S', 'A', 'V', 'E'};
constexpr uint32_t kVersion = 1;
constexpr size_t kPage = 4096, kPiece = 256 * kPage, kHeadRoom = 1 << 20, kDevicesMax = size_t{1} << 30;

std::string sysErr(const std::string &what) { return what + ": " + strerror(errno); }
uint32_t sum(const void *p, size_t n) { return static_cast<uint32_t>(crc32_z(crc32_z(0, nullptr, 0), static_cast<const Bytef *>(p), n)); }
uint32_t headerSum(const Header &h) { return sum(&h, offsetof(Header, sum)); }

bool put(int fd, const void *p, size_t n, uint64_t at)
{
    for (auto *c = static_cast<const char *>(p); n;) {
        ssize_t k = pwrite(fd, c, n, static_cast<off_t>(at));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { if (!k) errno = EIO; return false; }
        c += k; at += static_cast<uint64_t>(k); n -= static_cast<size_t>(k);
    }
    return true;
}

bool take(int fd, void *p, size_t n, uint64_t at)
{
    for (auto *c = static_cast<char *>(p); n;) {
        ssize_t k = pread(fd, c, n, static_cast<off_t>(at));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { if (!k) errno = 0; return false; }
        c += k; at += static_cast<uint64_t>(k); n -= static_cast<size_t>(k);
    }
    return true;
}

bool empty(const uint8_t *p)
{
    const auto *w = reinterpret_cast<const uint64_t *>(p);
    for (size_t i = 0; i < kPage / 8; i += 8)
        if (w[i] | w[i + 1] | w[i + 2] | w[i + 3] | w[i + 4] | w[i + 5] | w[i + 6] | w[i + 7]) return false;
    return true;
}

// Memory the guest never touched is not there yet, and looking at it would make it so.
void touched(int pagemap, const uint8_t *p, bool *there)
{
    uint64_t e[256];
    size_t n = kPiece / kPage;
    bool ok = pagemap >= 0 && take(pagemap, e, sizeof e, reinterpret_cast<uintptr_t>(p) / kPage * 8);
    for (size_t i = 0; i < n; i++) there[i] = !ok || (e[i] >> 62);      // in memory, or swapped out
}

template <class F> void onAll(F f)
{
    std::vector<std::thread> t;
    unsigned n = std::clamp(std::thread::hardware_concurrency(), 1u, 16u);
    for (unsigned i = 1; i < n; i++) t.emplace_back(f);
    f();
    for (auto &x : t) x.join();
}

} // namespace

void Archive::packed(std::vector<uint32_t> &px)
{
    uint64_t n = px.size();
    std::string z;
    if (!loading) {
        z.resize(static_cast<size_t>(LZ4_compressBound(static_cast<int>(n * 4))));
        z.resize(static_cast<size_t>(std::max(0, LZ4_compress_default(reinterpret_cast<char *>(px.data()), z.data(), static_cast<int>(n * 4), static_cast<int>(z.size())))));
        check(!n || !z.empty());
    }
    *this & n & z;
    if (!loading) return;
    check(n <= LZ4_MAX_INPUT_SIZE / 4);
    if (!bad) { px.resize(n); check(!n || LZ4_decompress_safe(z.data(), reinterpret_cast<char *>(px.data()), static_cast<int>(z.size()), static_cast<int>(n * 4)) == static_cast<int>(n * 4)); }
    if (bad) px.clear();
}

bool writeState(const std::string &file, const SavedState &s, const GuestMemory &mem, uint64_t spare, std::string &err)
{
    std::string part = file + ".part";
    int fd = open(part.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC | O_PARALLEL, 0600);
    if (fd < 0) { err = sysErr(part); return false; }
#ifdef _WIN32
    int pagemap = -1;                                  // Windows does not say: every page is looked at
#else
    int pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
#endif
    const uint8_t *base = mem.lowPtr();
    std::atomic<uint64_t> next{0}, at{kHeadRoom};
    std::atomic<bool> stop{false};
    std::mutex m;
    std::vector<Piece> pieces;
    const uint64_t total = mem.size() / kPiece;
    auto fail = [&](const std::string &why) { std::lock_guard g(m); if (!stop.exchange(true)) err = why; };

    onAll([&] {
        std::vector<char> raw(kPiece), packed(static_cast<size_t>(LZ4_compressBound(kPiece)));
        bool there[256];
        for (uint64_t i; !stop && (i = next++) < total;) {
            const uint8_t *p = base + i * kPiece;
            touched(pagemap, p, there);
            Piece e{};
            e.number = static_cast<uint32_t>(i);
            for (size_t k = 0; k < 256; k++)
                if (there[k] && !empty(p + k * kPage)) { memcpy(&raw[e.pages++ * kPage], p + k * kPage, kPage); e.map[k / 64] |= 1ull << (k % 64); }
            if (!e.pages) continue;
            int n = LZ4_compress_default(raw.data(), packed.data(), static_cast<int>(e.pages * kPage), static_cast<int>(packed.size()));
            if (n <= 0) { fail("The memory could not be packed"); return; }
            e.packed = static_cast<uint32_t>(n);
            e.sum = sum(packed.data(), e.packed);
            e.at = at.fetch_add(e.packed);
            struct statvfs v{};
            if (!(i & 15) && !fstatvfs(fd, &v) && static_cast<uint64_t>(v.f_bavail) * v.f_frsize < spare) { fail("The disk of this PC would be too full"); return; }
            if (!put(fd, packed.data(), e.packed, e.at)) { fail(sysErr(part)); return; }
            std::lock_guard g(m);
            pieces.push_back(e);
        }
    });
    if (pagemap >= 0) close(pagemap);
    std::sort(pieces.begin(), pieces.end(), [](auto &a, auto &b) { return a.number < b.number; });

    Header h{};
    memcpy(h.magic, kMagic, 8);
    h.version = kVersion;
    h.headLen = static_cast<uint32_t>(s.head.size());
    h.headSum = sum(s.head.data(), s.head.size());
    h.devicesAt = at;
    h.devicesLen = s.devices.size();
    h.devicesSum = sum(s.devices.data(), s.devices.size());
    h.piecesAt = h.devicesAt + h.devicesLen;
    h.pieces = pieces.size();
    h.piecesSum = sum(pieces.data(), pieces.size() * sizeof(Piece));
    h.memory = mem.size();
    h.end = h.piecesAt + pieces.size() * sizeof(Piece);
    h.sum = headerSum(h);
    if (!stop && s.head.size() > kHeadRoom - sizeof h) fail("There is too much to save");
    if (!stop && (!put(fd, s.devices.data(), s.devices.size(), h.devicesAt) || !put(fd, pieces.data(), pieces.size() * sizeof(Piece), h.piecesAt) ||
                  !put(fd, s.head.data(), s.head.size(), sizeof h) || !put(fd, &h, sizeof h, 0))) fail(sysErr(part));
    if (close(fd) && !stop) fail(sysErr(part));
    if (stop) unlink(part.c_str());
    return !stop;
}

bool keepState(const std::string &file, std::string &err)
{
    std::string part = file + ".part";
    int fd = open(part.c_str(), O_RDONLY | O_CLOEXEC);
    bool ok = fd >= 0 && !fsync(fd);
    if (fd >= 0) close(fd);
    ok = ok && !rename(part.c_str(), file.c_str());
    if (!ok) { err = sysErr(file); return false; }
    int dir = open(file.substr(0, file.rfind('/') + 1).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir >= 0) { fsync(dir); close(dir); }
    return true;
}

void dropState(const std::string &file)
{
    unlink(file.c_str());
    unlink((file + ".part").c_str());
}

static int openState(const std::string &file, Header &h, std::string &head, std::string &err)
{
    int fd = open(file.c_str(), O_RDONLY | O_CLOEXEC | O_PARALLEL);
    if (fd < 0) { err = sysErr(file); return -1; }
    struct stat st{};
    bool ok = take(fd, &h, sizeof h, 0) && !memcmp(h.magic, kMagic, 8) && h.sum == headerSum(h) && !fstat(fd, &st) && static_cast<uint64_t>(st.st_size) == h.end;
    if (ok && h.version != kVersion) { err = "The saved state was made by another version of QuinVM"; close(fd); return -1; }
    ok = ok && h.headLen <= kHeadRoom - sizeof h;
    if (ok) { head.resize(h.headLen); ok = take(fd, head.data(), h.headLen, sizeof h) && sum(head.data(), h.headLen) == h.headSum; }
    if (!ok) { err = "The saved state is damaged"; close(fd); return -1; }
    return fd;
}

bool readHead(const std::string &file, std::string &head, std::string &err)
{
    Header h;
    int fd = openState(file, h, head, err);
    if (fd >= 0) close(fd);
    return fd >= 0;
}

bool readState(const std::string &file, SavedState &s, GuestMemory &mem, std::string &err)
{
    Header h;
    int fd = openState(file, h, s.head, err);
    if (fd < 0) return false;
    std::vector<Piece> pieces;
    bool ok = h.memory == mem.size() && h.devicesLen <= kDevicesMax && h.pieces <= mem.size() / kPiece && h.devicesAt <= h.end && h.piecesAt <= h.end &&
              h.devicesLen <= h.end - h.devicesAt && h.pieces * sizeof(Piece) <= h.end - h.piecesAt;
    if (ok) {
        s.devices.resize(h.devicesLen);
        pieces.resize(h.pieces);
        ok = take(fd, s.devices.data(), s.devices.size(), h.devicesAt) && sum(s.devices.data(), s.devices.size()) == h.devicesSum &&
             take(fd, pieces.data(), pieces.size() * sizeof(Piece), h.piecesAt) && sum(pieces.data(), pieces.size() * sizeof(Piece)) == h.piecesSum;
    }
    std::atomic<bool> bad{!ok};
    std::atomic<size_t> next{0};
    const uint64_t total = mem.size() / kPiece;
    if (ok) onAll([&] {
        std::vector<char> raw(kPiece), packed;
        for (size_t i; !bad && (i = next++) < pieces.size();) {
            const Piece &e = pieces[i];
            int n = 0;
            for (uint64_t w : e.map) n += __builtin_popcountll(w);
            if (e.number >= total || (i && pieces[i - 1].number >= e.number) || !n || static_cast<uint32_t>(n) != e.pages || e.packed > static_cast<uint32_t>(LZ4_compressBound(kPiece))) { bad = true; return; }
            packed.resize(e.packed);
            if (!take(fd, packed.data(), e.packed, e.at) || sum(packed.data(), e.packed) != e.sum ||
                LZ4_decompress_safe(packed.data(), raw.data(), static_cast<int>(e.packed), static_cast<int>(kPiece)) != static_cast<int>(e.pages * kPage)) { bad = true; return; }
            uint8_t *to = mem.lowPtr() + static_cast<uint64_t>(e.number) * kPiece;
            size_t k = 0;
            for (size_t b = 0; b < 256; b++) if (e.map[b / 64] >> (b % 64) & 1) memcpy(to + b * kPage, &raw[k++ * kPage], kPage);
        }
    });
    close(fd);
    if (bad) err = "The saved state is damaged";
    return !bad;
}

} // namespace qv
