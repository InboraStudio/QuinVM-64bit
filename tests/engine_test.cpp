// engine_test.cpp -- the parts that read files from outside (disks, file systems, the boot rules), and the devices, driven
// the way Quin does and the way a broken or hostile guest would. No KVM needed.
#include "../engine/boot/loader.h"
#include "../engine/debug/gdb.h"
#include "../engine/debug/symbols.h"
#include "../engine/devices/ac97.h"
#include "../engine/devices/console.h"
#include "../engine/devices/gpu.h"
#include "../engine/devices/net.h"
#include "../engine/devices/share.h"
#include "../engine/devices/tablet.h"
#include "../engine/hv/decode.h"
#include "../engine/hv/irqchip.h"
#include "../engine/keys.h"
#include "../engine/os.h"
#include "../machines/develop.h"
#include "../machines/launch.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace qv {

static int g_bad, g_checks;
#define CHECK(x) do { g_checks++; if (!(x)) { g_bad++; printf("%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static std::string g_dir;
static std::string at(const std::string &n) { return g_dir + "/" + n; }
#ifndef _WIN32
static bool sh(const std::string &c) { return system(("cd '" + g_dir + "' && " + c + " >/dev/null 2>&1").c_str()) == 0; }
#else
// These run in Wine on a Linux PC, whose shell makes and checks the files: g_dir is on Z:, which is that PC's whole disk.
static void setenv(const char *n, const char *v, int) { _putenv_s(n, v); }
static bool sh(const std::string &c)
{
    std::string script = g_dir + "/run.sh", said = g_dir + "/said";
    std::ofstream(script, std::ios::binary) << "cd '" + g_dir.substr(2) + "' && { ( " + c + "\n) >/dev/null 2>&1; echo $? > said.part; mv said.part said; }\n";
    std::wstring line = L"\"Z:\\bin\\sh\" " + wide(script.substr(2));
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(L"Z:\\bin\\sh", line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) { printf("no shell: %lu\n", GetLastError()); return false; }
    int r = -1;
    for (int i = 0; i < 6000; i++, Sleep(5)) if (std::ifstream f(said); f >> r) break;
    std::filesystem::remove(said);
    return r == 0;
}
#endif
static void put(const std::string &n, const std::string &d) { std::ofstream(at(n), std::ios::binary) << d; }
static std::string slurp(const std::string &p) { std::ifstream f(p, std::ios::binary); std::stringstream s; s << f.rdbuf(); return s.str(); }
static std::string noise(size_t n, unsigned seed) { std::mt19937 r(seed); std::string s(n, 0); for (auto &c : s) c = static_cast<char>(r()); return s; }

static std::unique_ptr<Disk> openAt(const std::string &n, bool w = false) { std::string e; auto d = Disk::open(at(n), w, e); if (!d) printf("  %s: %s\n", n.c_str(), e.c_str()); return d; }

static std::string content(Disk &d, const FileMap &f) { std::string s(f.size, 1); return f.read(d, s.data()) ? "(error)" : s; }

// ── qcow2 ───────────────────────────────────────────────────────────────────

static void qcow2()
{
    constexpr size_t kSize = 24 << 20;
    std::string model = noise(kSize, 1), err;
    put("base.raw", model);
    CHECK(Disk::createOverlay(at("o.qcow2"), at("base.raw"), err));
    std::mt19937 r(7);
    {
        auto d = openAt("o.qcow2", true);
        CHECK(d && d->size() == kSize);
        if (!d) return;
        CHECK(!Disk::open(at("o.qcow2"), true, err));                  // in use
        CHECK(!sh("qemu-io -c 'write 0 512' o.qcow2"));                // QEMU sees the lock as well
        for (int i = 0; i < 3000; i++) {
            size_t off = r() % kSize / 512 * 512, n = std::min<size_t>((r() % 400 + 1) * 512, kSize - off);
            if (i % 3) {
                std::string w = noise(n, r());
                IoVec v;                                               // cut up unevenly, like guest pages
                for (size_t p = 0; p < n;) { size_t c = std::min<size_t>(r() % 9000 + 1, n - p); v.push_back({w.data() + p, c}); p += c; }
                CHECK(!d->write(off, v));
                model.replace(off, n, w);
            } else {
                std::string got(n, 0);
                CHECK(!d->readBuf(off, got.data(), n));
                CHECK(!memcmp(got.data(), model.data() + off, n));
            }
            if (i % 500 == 0) CHECK(!d->flush());
        }
        char b[512];
        CHECK(d->readBuf(kSize, b, 512) != 0);
        CHECK(d->readBuf(~0ull - 100, b, 512) != 0);
        CHECK(d->writeBuf(kSize - 256, b, 512) != 0);
    }
#ifdef _WIN32
    CHECK(sh("qemu-img rebase -u -F raw -b base.raw o.qcow2"));        // QEMU on Linux takes Z:/ for something else
#endif
    CHECK(sh("qemu-img check o.qcow2"));
    put("model.raw", model);
    CHECK(sh("qemu-img compare o.qcow2 model.raw"));

    // Written by QEMU, read by us: compressed, other cluster sizes, and a chain of three.
    CHECK(sh("qemu-img convert -c -O qcow2 model.raw c.qcow2 && qemu-img convert -O qcow2 -o cluster_size=4k model.raw k.qcow2 && "
             "qemu-img convert -O qcow2 -o compat=0.10 model.raw old.qcow2 && qemu-img create -f qcow2 -b o.qcow2 -F qcow2 top.qcow2 && "
             "qemu-io -c 'write -P 0x5a 1M 200k' -c 'write -z 5M 1M' top.qcow2"));
    for (const char *n : {"c.qcow2", "k.qcow2", "old.qcow2"}) {
        auto d = openAt(n);
        std::string got(kSize, 0);
        CHECK(d && !d->readBuf(0, got.data(), kSize) && got == model);
    }
    std::string top = model;
    top.replace(1 << 20, 200 << 10, std::string(200 << 10, 0x5a));
    top.replace(5 << 20, 1 << 20, std::string(1 << 20, 0));
    {
        auto d = openAt("top.qcow2", true);
        std::string got(kSize, 1);
        CHECK(d && !d->readBuf(0, got.data(), kSize) && got == top);
        // Writers side by side, each on its own stretch.
        std::vector<std::thread> t;
        for (int k = 0; d && k < 4; k++) t.emplace_back([&, k] {
            std::mt19937 q(static_cast<unsigned>(k));
            for (int i = 0; i < 400; i++) {
                size_t off = static_cast<size_t>(k) * (6 << 20) + q() % ((6 << 20) - 40000) / 512 * 512;
                std::string w = noise(33 * 512, q());
                if (d->writeBuf(off, w.data(), w.size())) g_bad++;
                memcpy(top.data() + off, w.data(), w.size());
            }
        });
        for (auto &x : t) x.join();
        if (d) CHECK(!d->flush());
    }
    put("top.raw", top);
    CHECK(sh("qemu-img check top.qcow2 && qemu-img compare top.qcow2 top.raw && qemu-img compare o.qcow2 model.raw"));
    CHECK(Disk::create(at("new.qcow2"), 40ull << 30, err) && sh("qemu-img check new.qcow2"));
    { auto d = openAt("new.qcow2", true); CHECK(d && d->size() == 40ull << 30 && !d->writeBuf((40ull << 30) - 512, model.data(), 512)); }
    CHECK(sh("qemu-img check new.qcow2"));
    // Far behind the first 4 GB, in both kinds of file, and nothing lands in front.
    if (int fd = qv::open(at("far.raw").c_str(), O_RDWR | O_CREAT, 0600); fd >= 0) { CHECK(!ftruncate(fd, int64_t{6} << 30)); qv::close(fd); }
    for (const char *n : {"far.raw", "new.qcow2"}) {
        auto d = openAt(n, true);
        CHECK(d != nullptr);
        for (uint64_t off = 512; d && off < 6ull << 30; off += 1ull << 30) {
            std::string w = noise(40960, static_cast<unsigned>(off >> 30) + 1), got(40960, 0);
            CHECK(!d->writeBuf(off, w.data(), w.size()));
            for (uint64_t back = 512; back <= off; back += 1ull << 30) CHECK(!d->readBuf(back, got.data(), got.size()) && got == noise(40960, static_cast<unsigned>(back >> 30) + 1));
        }
    }
    CHECK(sh("test $(stat -c %s far.raw) = 6442450944 && dd if=far.raw bs=512 skip=$((5 * 2097152 + 1)) count=80 of=far.end && test $(stat -c %s far.end) = 40960"));
    CHECK(slurp(at("far.end")) == noise(40960, 6));
    CHECK(!Disk::createOverlay(at("o2.qcow2"), at("missing.raw"), err));
    CHECK(!Disk::createOverlay(at("model.raw"), at("base.raw"), err));  // never over an existing file

    // Damaged images: any answer but a crash, a hang or a file that grows without end.
    std::string good = slurp(at("top.qcow2"));
    for (int i = 0; i < 400; i++) {
        std::string s = good;
        size_t zone = i % 2 ? 112 : std::min<size_t>(s.size(), 5 * 65536);
        for (int k = r() % 6 + 1; k; k--) s[r() % zone] = static_cast<char>(r());
        if (i % 7 == 0) s.resize(r() % s.size());
        put("bad.qcow2", s);
        auto d = Disk::open(at("bad.qcow2"), true, err);
        if (!d || d->size() > (1ull << 50)) continue;
        std::string b(65536, 0);
        for (int k = 0; k < 20; k++) {
            uint64_t off = d->size() > 65536 ? r() % (d->size() - 65536) / 512 * 512 : 0;
            d->readBuf(off, b.data(), b.size());
            d->writeBuf(off, b.data(), 4096);
        }
        d->flush();
        struct stat st;
        d.reset();
        if (!stat(at("bad.qcow2").c_str(), &st)) g_checks++;
    }
    sh("rm -f *.qcow2 *.raw");
}

// ── file systems ────────────────────────────────────────────────────────────

static void fileSystems()
{
    std::string big = noise(9 << 20, 3), err;                          // past the double-indirect limit with 1 KB blocks
    sh("rm -rf tree; mkdir -p tree/boot/quin/a tree/deep/er");
    put("tree/boot/quin/a/big", big);
    put("tree/small", "hello");
    put("tree/empty", "");
    for (int i = 0; i < 300; i++) put("tree/deep/er/a-long-enough-name-" + std::to_string(i), std::to_string(i));
    sh("truncate -s 3M tree/holes && printf end | dd of=tree/holes bs=1 seek=2000000 conv=notrunc");
    std::string holes = slurp(at("tree/holes"));
    for (std::string opt : {"-t ext2 -b 1024", "-t ext2 -b 4096", "-t ext4 -b 1024", "-t ext4 -b 4096"}) {
        CHECK(sh("rm -f fs && truncate -s 40M fs && /usr/sbin/mke2fs -q -F " + opt + " -L QUINOS_DISK -d tree fs"));
        auto d = openAt("fs");
        Ext2Reader e(*d);
        CHECK(e.open() && e.label() == "QUINOS_DISK");
        auto f = e.find("/boot/quin/a/big");
        CHECK(f && content(*d, *f) == big);
        f = e.find("/holes");
        CHECK(f && content(*d, *f) == holes);
        f = e.find("/deep/er/a-long-enough-name-277");
        CHECK(f && content(*d, *f) == "277");
        f = e.find("/empty");
        CHECK(f && f->size == 0);
        CHECK(!e.find("/deep/none") && !e.find("/small/x"));
    }
    CHECK(sh("xorriso -as mkisofs -quiet -R -J -o disc.iso tree"));
    {
        auto d = openAt("disc.iso");
        IsoReader i(*d);
        auto f = i.find("/boot/quin/a/big");
        CHECK(f && content(*d, *f) == big);
        CHECK(!i.find("/boot/quin/b/big"));
    }
    std::mt19937 r(5);
    for (const char *n : {"fs", "disc.iso"}) {
        std::string good = slurp(at(n));
        for (int k = 0; k < 150; k++) {
            std::string s = good;
            size_t from = n[0] == 'f' ? 1024 : 32768, zone = n[0] == 'f' ? (k % 2 ? 200 : 600000) : 40000;
            for (int j = r() % 12 + 1; j; j--) s[from + r() % zone] = static_cast<char>(r());
            if (k % 9 == 0) s.resize(r() % 3000000);
            put("bad", s);
            auto d = Disk::open(at("bad"), false, err);
            if (!d) continue;
            Ext2Reader e(*d);
            IsoReader i(*d);
            for (const char *p : {"/boot/quin/a/big", "/deep/er/a-long-enough-name-277", "/holes"}) {
                if (e.open()) if (auto f = e.find(p); f && f->size < (64 << 20)) content(*d, *f);
                if (auto f = i.find(p); f && f->size < (64 << 20)) content(*d, *f);
            }
            g_checks++;
        }
    }
}

// ── which Quin is started ───────────────────────────────────────────────────

static std::string elf(char mark, uint64_t at = 0x100000)
{
    Elf64_Ehdr h{};
    memcpy(h.e_ident, ELFMAG, 4);
    h.e_ident[EI_CLASS] = ELFCLASS64;
    h.e_machine = EM_X86_64;
    h.e_phentsize = sizeof(Elf64_Phdr);
    h.e_phnum = 1;
    h.e_phoff = sizeof h;
    h.e_entry = at + 16;
    Elf64_Phdr p{};
    p.p_type = PT_LOAD;
    p.p_offset = 4096;
    p.p_paddr = at;
    p.p_filesz = 4096;
    p.p_memsz = 9000;
    std::string s(8192, mark);
    memcpy(s.data(), &h, sizeof h);
    memcpy(s.data() + sizeof h, &p, sizeof p);
    return s;
}

static std::string env(const std::string &lines) { std::string s = "# GRUB Environment Block\n" + lines; s.resize(1024, '#'); return s; }

struct Started { char kernel = 0; std::string cmdline, tries; };

static Started start(const std::string &e, BootSource::Pick pick = BootSource::Pick::Normal, char broken = 0)
{
    sh("rm -rf t && mkdir -p t/boot/quin/a t/boot/quin/b t/boot/quin/c");
    for (char c : {'a', 'b', 'c'}) {
        put(std::string("t/boot/quin/") + c + "/kernel.elf", c == broken ? "\177ELF" + std::string(8000, 'x') : elf(c));
        put(std::string("t/boot/quin/") + c + "/initrd.tar", std::string(5000, c));
    }
    if (!e.empty()) put("t/boot/quin/grubenv", env(e));
    sh("rm -f sys && truncate -s 8M sys && /usr/sbin/mke2fs -q -F -t ext2 -b 4096 -L QUINOS_DISK -d t sys");
    auto iso = openAt("quin.iso"), sys = openAt("sys", true);
    Started r;
    std::string err;
    GuestMemory mem;
    EntryPoint p;
    if (!iso || !sys || !mem.allocate(1ull << 30, err) || !loadQuin({iso.get(), sys.get(), "", "", pick}, {0xD0000000, 800, 600}, 2, mem, p, err)) return r;
    r.kernel = *mem.ptr<char>(0x100000);
    CHECK(p.eip == 0x100010 && p.eax == 0x36D76289 && p.ebx % 4096 == 0);
    CHECK(*mem.ptr<char>(0x100000 + 4096) == 0 && *mem.ptr<char>(0x2400000) == r.kernel);
    // Walk the tags the way the kernel does.
    uint32_t total = *mem.ptr<uint32_t>(p.ebx), seen = 0;
    for (uint32_t t = p.ebx + 8; t < p.ebx + total;) {
        uint32_t type = *mem.ptr<uint32_t>(t), size = *mem.ptr<uint32_t>(t + 4);
        if (type == 1) r.cmdline = mem.ptr<char>(t + 8);
        if (type == 0) { CHECK(size == 8 && t + 8 == p.ebx + total); break; }
        if (size < 8) { CHECK(false); break; }
        seen |= 1u << type;
        t += (size + 7) & ~7u;
    }
    CHECK(seen == (1u << 1 | 1u << 2 | 1u << 3 | 1u << 6 | 1u << 8 | 1u << 14));
    Ext2Reader fs(*sys);
    fs.open();
    if (auto f = fs.find("/boot/quin/grubenv")) { auto m = parseGrubenv(f->text(*sys)); r.tries = m["q_tries"]; CHECK(f->size == 1024); }
    return r;
}

static void bootRules()
{
    sh("rm -rf d && mkdir -p d/boot/grub");
    put("d/boot/quin_kernel.elf", elf('D'));
    put("d/boot/initrd.tar", std::string(5000, 'D'));
    put("d/boot/grub/grub.cfg", "set timeout=0\nset disc_build=100\n");
    CHECK(sh("xorriso -as mkisofs -quiet -R -o quin.iso d"));
    using P = BootSource::Pick;
    CHECK(start("").kernel == 'D');
    CHECK(start("q_slot=a\nq_build=100\n").kernel == 'D');             // as old as the disc
    CHECK(start("q_slot=a\nq_build=101\n").kernel == 'a');
    CHECK(start("q_slot=a\nq_build=101\n", P::Disc).kernel == 'D');
    CHECK(start("q_slot=x\nq_build=101\n").kernel == 'D');
    std::string trial = "q_slot=a\nq_build=101\nq_try=b\nq_try_build=102\nq_tries=";
    auto s = start(trial + "2\n");
    CHECK(s.kernel == 'b' && s.cmdline == "quin.trial" && s.tries == "1");
    s = start(trial + "1\n");
    CHECK(s.kernel == 'b' && s.tries == "0");
    s = start(trial + "0\n");
    CHECK(s.kernel == 'a' && s.cmdline.empty() && s.tries == "0");
    CHECK(start(trial + "\n").kernel == 'a');
    CHECK(start("q_slot=a\nq_build=101\nq_try=b\nq_try_build=99\nq_tries=2\n").kernel == 'a');
    s = start(trial + "2\n", P::Normal, 'b');                          // the new version is damaged: the one in use starts
    CHECK(s.kernel == 'a' && s.cmdline.empty() && s.tries == "1");
    CHECK(start("q_slot=a\nq_build=101\n", P::Normal, 'a').kernel == 'D');
    CHECK(start("q_slot=a\nq_build=101\nq_prev=c\n", P::Previous).kernel == 'c');
    CHECK(start("q_slot=a\nq_build=101\n", P::Previous).kernel == 'D');

    std::string t = env("q_tries=2\n");
    CHECK(setGrubenv(t, "q_tries", "12345") && t.size() == 1024 && parseGrubenv(t)["q_tries"] == "12345");
    CHECK(!setGrubenv(t, "none", "1"));
}

static void kernels()
{
    std::string err;
    GuestMemory mem;
    CHECK(mem.allocate(1ull << 30, err));
    put("i", "initrd");
    std::mt19937 r(9);
    EntryPoint p;
    auto load = [&](const std::string &k) { put("k", k); BootSource s; s.kernelFile = at("k"); s.initrdFile = at("i"); return loadQuin(s, {0xD0000000, 800, 600}, 1, mem, p, err); };
    CHECK(load(elf('k')));
    CHECK(!load(""));
    CHECK(!load(elf('k').substr(0, 5000)));
    CHECK(!load(elf('k', 0x1000)));                                    // over the first megabyte
    CHECK(!load(elf('k', 0x2400000 - 4096)));                          // into the initrd
    CHECK(!load(elf('k', 0xFFFFFFFFFFFFF000ull)));
    for (int i = 0; i < 2000; i++) { std::string s = elf('k'); for (int n = r() % 5 + 1; n; n--) s[r() % 120] = static_cast<char>(r()); load(s); }
    CHECK(!mem.at((1ull << 30) - 4, 8) && !mem.at(~0ull - 4, 8) && mem.at((1ull << 30) - 8, 8));
    // Every ACPI table must add up to zero, or a careful reader refuses it.
    uint32_t rsdp = buildAcpi(mem, 16);
    auto sum = [&](uint32_t a, uint32_t n) { uint8_t s = 0; for (uint32_t i = 0; i < n; i++) s = static_cast<uint8_t>(s + *mem.ptr<uint8_t>(a + i)); return s == 0; };
    CHECK(!memcmp(mem.at(rsdp, 8), "RSD PTR ", 8) && sum(rsdp, 20));
    uint32_t rsdt = *mem.ptr<uint32_t>(rsdp + 16), len = *mem.ptr<uint32_t>(rsdt + 4);
    CHECK(sum(rsdt, len) && len >= 44);
    for (uint32_t i = 36; i < len; i += 4) { uint32_t t = *mem.ptr<uint32_t>(rsdt + i); CHECK(sum(t, *mem.ptr<uint32_t>(t + 4))); }
    CHECK(!mem.allocate(1ull << 60, err));
}

static void keys()
{
    CHECK((parseChord("ctrl+shift+t") == std::vector<int>{29, 42, 20}));
    CHECK((parseChord("super") == std::vector<int>{125}) && (parseChord("alt+f4") == std::vector<int>{56, 62}) && keyByName("f12") == 88);
    CHECK(parseChord("ctrl++").empty() && parseChord("").empty() && parseChord("nonsense").empty());
    CHECK((keyForChar('A') == std::pair<int, bool>{30, true}) && (keyForChar('/') == std::pair<int, bool>{53, false}) && (keyForChar('0') == std::pair<int, bool>{11, false}));
}

// ── devices ─────────────────────────────────────────────────────────────────

using Bytes = std::string;
template <class... T> static Bytes pack(T... v) { Bytes b; (b.append(reinterpret_cast<const char *>(&v), sizeof v), ...); return b; }

// A guest's side of one modern virtio device: queue 0, one request at a time, a long one in several pieces.
struct Driver {
    static constexpr uint64_t kRing = 0x1000, kOut = 0x100000, kIn = 0x200000, kBuf = 0x300000;
    GuestMemory mem;
    std::string err;
    uint16_t seq = 0;
    bool open(VirtioDevice &d, uint32_t features)
    {
        seq = 0;
        memset(mem.at(kRing, 0x4000), 0, 0x4000);
        d.barWrite(4, 0x14, 1, 0);
        d.barWrite(4, 0x14, 1, 3);
        for (uint32_t i : {0u, 1u}) { d.barWrite(4, 8, 4, i); d.barWrite(4, 12, 4, i ? 1 : features); }
        d.barWrite(4, 0x14, 1, 11);
        if (!(d.barRead(4, 0x14, 1) & 8)) return false;
        d.barWrite(4, 0x16, 2, 0);
        d.barWrite(4, 0x18, 2, 16);
        d.barWrite(4, 0x20, 8, kRing);
        d.barWrite(4, 0x28, 8, kRing + 0x1000);
        d.barWrite(4, 0x30, 8, kRing + 0x2000);
        d.barWrite(4, 0x1C, 2, 1);
        d.barWrite(4, 0x14, 1, 15);
        return true;
    }
    Bytes ask(VirtioDevice &d, const Bytes &req, uint32_t room = 0x10000)
    {
        memcpy(mem.at(kOut, req.size()), req.data(), req.size());
        struct Desc { uint64_t a; uint32_t n; uint16_t f, next; } *t = static_cast<Desc *>(mem.at(kRing, 256));
        auto half = static_cast<uint32_t>(req.size() / 2);
        t[0] = {kOut, half, 1, 1};
        t[1] = {kOut + half, static_cast<uint32_t>(req.size()) - half, 1, 2};
        t[2] = {kIn, room, 2, 0};
        auto *avail = static_cast<uint16_t *>(mem.at(kRing + 0x1000, 64)), *used = static_cast<uint16_t *>(mem.at(kRing + 0x2000, 256));
        avail[2 + seq % 16] = 0;
        __atomic_store_n(&avail[1], static_cast<uint16_t>(seq + 1), __ATOMIC_RELEASE);
        d.barWrite(4, 0x3000, 2, 0);
        for (int i = 0; i < 50000 && __atomic_load_n(&used[1], __ATOMIC_ACQUIRE) == seq; i++) usleep(100);
        if (__atomic_load_n(&used[1], __ATOMIC_ACQUIRE) == seq) return "(no answer)";
        uint32_t n = 0;
        memcpy(&n, reinterpret_cast<char *>(used) + 4 + 8 * (seq % 16) + 4, 4);
        seq++;
        return {static_cast<char *>(mem.at(kIn, room)), std::min(n, room)};
    }
};

// Nothing a guest writes into the registers or rings may bring the device down; afterwards it still works.
static void abuse(PciDevice &d, std::initializer_list<int> bars, uint64_t span, GuestMemory &mem, unsigned seed)
{
    std::mt19937 r(seed);
    for (int i = 0; i < 20000; i++) {
        int bar = bars.begin()[r() % bars.size()], size = 1 << (r() % 3);
        uint64_t off = r() % span & ~static_cast<uint64_t>(size - 1), v = r() & 1 ? r() : r() % 64;
        if (r() & 1) d.barWrite(bar, off, size, v); else d.barRead(bar, off, size);
        if (!(r() % 64)) *mem.ptr<uint32_t>(r() % 0x10000 * 4) = r();
    }
}

static uint32_t u32(const Bytes &b, size_t at) { uint32_t v = 0; if (b.size() >= at + 4) memcpy(&v, b.data() + at, 4); return v; }

static void share()
{
    CHECK(sh("mkdir -p open/deep closed && echo hello > open/a.txt && echo no > closed/b.txt && echo secret > secret.txt && mkfifo open/pipe"));
#ifdef _WIN32
    CreateSymbolicLinkW(wide(at("open/link")).c_str(), L"..\\secret.txt", 2);
    CreateSymbolicLinkW(wide(at("open/up")).c_str(), L"..", 1 | 2);
#else
    CHECK(sh("ln -s ../secret.txt open/link && ln -s .. open/up"));
#endif
    Driver g;
    CHECK(g.mem.allocate(16 << 20, g.err));
    Share dev(g.mem, {{"open", at("open"), false}, {"closed", at("closed"), true}}, false);
    CHECK(g.open(dev, 1));
    auto msg = [&](uint8_t type, const Bytes &body) { return g.ask(dev, pack(static_cast<uint32_t>(7 + body.size()), type, uint16_t{1}) + body); };
    auto str = [](const Bytes &t) { return pack(static_cast<uint16_t>(t.size())) + t; };
    auto type = [](const Bytes &b) { return b.size() > 4 ? static_cast<uint8_t>(b[4]) : 0; };
    auto walk = [&](uint32_t from, uint32_t to, std::vector<Bytes> names) {
        Bytes b = pack(from, to, static_cast<uint16_t>(names.size()));
        for (auto &n : names) b += str(n);
        Bytes a = msg(110, b);
        return type(a) == 111 && a.size() >= 9 && static_cast<uint8_t>(a[7]) == names.size();
    };
    auto hello = [&] {
        CHECK(type(msg(100, pack(uint32_t{65536}) + str("9P2000.L"))) == 101);
        CHECK(type(msg(104, pack(uint32_t{0}, ~0u) + str("root") + str("") + pack(0u))) == 105);
    };
    hello();
    CHECK(walk(0, 1, {"open", "a.txt"}));
    CHECK(type(msg(12, pack(1u, 0u))) == 13);
    Bytes a = msg(116, pack(1u, uint64_t{0}, 100u));
    CHECK(type(a) == 117 && a.substr(11) == "hello\n");
    // Nothing outside can be named.
    for (Bytes n : {"..", ".", "", "a/b", "../secret.txt", "deep/..", "/etc"}) { bool w = walk(0, 2, {"open", n}); CHECK(!w || n == "..") ; if (w) CHECK(!walk(2, 3, {"secret.txt"})); }
    CHECK(!walk(0, 2, {"open", "up", "secret.txt"}));
    CHECK(!walk(0, 2, {"open", "deep", "..", "..", "secret.txt"}));
    if (walk(0, 4, {"open", "link"})) CHECK(type(msg(12, pack(4u, 0u))) == 7);
    if (walk(0, 5, {"open", "pipe"})) CHECK(type(msg(12, pack(5u, 0u))) == 7);
    // Read only means read only.
    CHECK(walk(0, 6, {"closed", "b.txt"}));
    CHECK(type(msg(12, pack(6u, 1u))) == 7 && type(msg(12, pack(6u, 512u))) == 7);
    CHECK(walk(0, 7, {"closed"}));
    CHECK(type(msg(14, pack(7u) + str("new") + pack(1u, 0644u, 0u))) == 7);
    CHECK(type(msg(72, pack(7u) + str("dir") + pack(0755u, 0u))) == 7);
    CHECK(type(msg(76, pack(7u) + str("b.txt") + pack(0u))) == 7);
    CHECK(slurp(at("closed/b.txt")) == "no\n" && sh("test $(ls closed | wc -l) = 1"));
    // Broken messages: any type, any length, any contents.
    std::mt19937 r(5);
    for (int i = 0; i < 4000; i++) {
        Bytes b = noise(r() % 60, r());
        if (r() & 1) b = pack(r() % 9) + b;
        uint8_t t = static_cast<uint8_t>(r() & 1 ? 8 + r() % 120 : r());
        Bytes m = pack(static_cast<uint32_t>(r() % 8 ? 7 + b.size() : r()), t, uint16_t{1}) + b;
        g.ask(dev, m, r() % 16 ? 4096 : 1 + r() % 16);
    }
    CHECK(slurp(at("secret.txt")) == "secret\n" && slurp(at("closed/b.txt")) == "no\n");
    abuse(dev, {4}, 0x4000, g.mem, 6);
    CHECK(g.open(dev, 1));
    hello();
}

static void graphics()
{
    for (bool card : {false, true}) {
        Driver g;
        CHECK(g.mem.allocate(64 << 20, g.err));
        Screen screen;
        std::unique_ptr<Virgl> virgl;
        if (card) {
            virgl = std::make_unique<Virgl>(screen, GlShare{});
            if (!virgl->ready(&g.err)) { printf("  3D not tested: %s\n", g.err.c_str()); break; }
        }
        Gpu dev(g.mem, screen, 640, 480, virgl.get(), nullptr);
        CHECK(dev.barRead(4, 0x2000 + 12, 4) == (card ? 2u : 0u));
        CHECK(g.open(dev, card));
        auto cmd = [&](uint32_t type, uint32_t ctx, const Bytes &body, bool fence = false) { return g.ask(dev, pack(type, fence ? 1u : 0u, uint64_t{77}, ctx, 0u) + body, 0x4000); };
        auto ok = [](const Bytes &b) { return u32(b, 0) == 0x1100; };
        auto picture = [&] {
            CHECK(ok(cmd(0x101, 0, pack(1u, 2u, 64u, 32u))));
            CHECK(!ok(cmd(0x101, 0, pack(1u, 2u, 64u, 32u))));         // the number is taken
            CHECK(ok(cmd(0x106, 0, pack(1u, 2u, uint64_t{Driver::kBuf}, 4096u, 0u, uint64_t{Driver::kBuf + 0x10000}, 4096u, 0u))));
            auto *px = static_cast<uint32_t *>(g.mem.at(Driver::kBuf, 4096)), *px2 = static_cast<uint32_t *>(g.mem.at(Driver::kBuf + 0x10000, 4096));
            for (uint32_t i = 0; i < 1024; i++) { px[i] = i; px2[i] = 1024 + i; }
            CHECK(ok(cmd(0x105, 0, pack(0u, 0u, 64u, 32u, uint64_t{0}, 1u, 0u))));
            CHECK(ok(cmd(0x103, 0, pack(0u, 0u, 64u, 32u, 0u, 1u))));
            CHECK(ok(cmd(0x104, 0, pack(0u, 0u, 64u, 32u, 1u, 0u))));
            CHECK(!ok(cmd(0x105, 0, pack(0u, 0u, 65u, 32u, uint64_t{0}, 1u, 0u))) && !ok(cmd(0x105, 0, pack(0u, 1u, 64u, 32u, uint64_t{0}, 1u, 0u))));
            CHECK(!ok(cmd(0x105, 0, pack(0u, 0u, 64u, 32u, ~uint64_t{0}, 1u, 0u))));
            std::lock_guard l(screen.m);
            CHECK(screen.pixels && screen.width == 64 && screen.height == 32 && screen.pixels[2047] == 2047 && !screen.glShown);
        };
        picture();
        if (card) {
            CHECK(ok(cmd(0x200, 1, pack(4u, 0u) + Bytes(64, 'x'))));
            CHECK(ok(cmd(0x204, 1, pack(50u, 2u, 1u, 1u << 1 | 1u << 3 | 1u << 18, 32u, 16u, 1u, 1u, 0u, 0u, 0u, 0u))));
            CHECK(ok(cmd(0x202, 1, pack(50u, 0u))) && !ok(cmd(0x202, 1, pack(51u, 0u))) && !ok(cmd(0x202, 9, pack(50u, 0u))));
            // a surface on it, chosen as the target, and cleared to red 1.0, green 0.5, blue 0
            Bytes s = pack(1u | 8u << 8 | 5u << 16, 1u, 50u, 1u, 0u, 0u, 5u | 3u << 16, 1u, 0u, 1u, 7u | 8u << 16, 4u, 0x3F800000u, 0x3F000000u, 0u, 0x3F800000u, 0u, 0u, 0u);
            Bytes a = cmd(0x207, 1, pack(static_cast<uint32_t>(s.size()), 0u) + s, true);
            CHECK(ok(a) && u32(a, 4) == 1 && u32(a, 8) == 77);         // answered with its fence
            CHECK(ok(cmd(0x103, 0, pack(0u, 0u, 32u, 16u, 0u, 50u))) && ok(cmd(0x104, 0, pack(0u, 0u, 32u, 16u, 50u, 0u))));
            std::vector<uint32_t> px;
            int w = 0, h = 0;
            CHECK(screen.grab && screen.grab(px, w, h) && w == 32 && h == 16);
            CHECK(!px.empty() && ((px[100] & 0xFFFFFF) == 0xFF8000 || (px[100] & 0xFFFFFF) == 0xFF7F00));
            CHECK(ok(cmd(0x103, 0, pack(0u, 0u, 64u, 32u, 0u, 1u))));  // back to the processor's picture
            { std::lock_guard l(screen.m); CHECK(screen.pixels && !screen.glShown); }
            CHECK(ok(cmd(0x103, 0, pack(0u, 0u, 32u, 16u, 0u, 50u))) && ok(cmd(0x102, 0, pack(50u, 0u))));       // taken away while shown
            { std::lock_guard l(screen.m); CHECK(!screen.glShown); }
        }
        std::mt19937 r(9);
        for (int i = 0; i < 3000; i++) {               // all commands but the 3D stream itself, with numbers near the edges
            uint32_t t = r() % 3 ? 0x100 + r() % 11 : 0x200 + r() % 7;
            Bytes b;
            for (uint32_t k = r() % 14; k; k--) b += pack(r() % 4 ? r() % 70 : r());
            cmd(t, r() % 3, b, r() & 1);
        }
        abuse(dev, {4}, 0x4000, g.mem, 10);
        CHECK(g.open(dev, card));
        picture();                                     // all forgotten, and working again
    }
}

// Plays Quin's end of the link.
struct FakeQuin {
    Link &l;
    Bytes in;
    struct Frame { uint32_t type; Bytes body; };
    static Bytes n32(std::initializer_list<uint32_t> v) { Bytes b; for (uint32_t i : v) b.append(reinterpret_cast<char *>(&i), 4); return b; }
    void say(uint32_t type, const Bytes &body) { Bytes b = n32({Link::kMagic, type, static_cast<uint32_t>(body.size())}) + body; for (size_t i = 0; i < b.size(); i += 777) l.feed(b.data() + i, std::min<size_t>(777, b.size() - i)); }
    // The next message, waiting for it at most two seconds. Type 0: none came.
    Frame next()
    {
        for (int i = 0; i < 2000; i++) {
            char b[5000];
            while (size_t n = l.take(b, sizeof b)) in.append(b, n);
            if (in.size() >= 12 && in.size() >= 12 + u32(in, 8)) {
                CHECK(u32(in, 0) == Link::kMagic && u32(in, 8) <= Link::kMaxFrame);
                Frame f{u32(in, 4), in.substr(12, u32(in, 8))};
                in.erase(0, 12 + f.body.size());
                return f;
            }
            usleep(1000);
        }
        return {0, {}};
    }
    Frame hello() { in.clear(); say(Link::Hello, n32({1})); return next(); }
    Bytes entry(int id, bool folder, uint32_t size, const Bytes &name) { return n32({static_cast<uint32_t>(id), folder, size, 0, 0644, 1000000000, 0}) + name; }
    Link::Progress wait(int id) { Link::Progress p; for (int i = 0; i < 3000 && l.progress(id, p) && !p.done; i++) usleep(1000); return p; }
};

static void link()
{
    std::string err;
    for (auto *bad : {"", "/", "/etc/passwd", "..", "../x", "a/../b", "a//b", "a/", "./a", "a/."}) CHECK(!safeRelative(bad));
    CHECK(!safeRelative(Bytes("a\0b", 3)) && safeRelative("a") && safeRelative("a/.b/c d") && safeRelative("..a"));

    Link l;
    FakeQuin q{l, {}};
    std::vector<std::pair<uint32_t, Bytes>> clips;
    l.onClip = [&](uint32_t k, std::string d) { clips.emplace_back(k, d); };
    // An older Quin: nothing is sent, and what needs an answer says no.
    l.setScreen(1500, 900);
    l.sendClip(Link::Text, "secret");
    char b[64];
    CHECK(!l.take(b, sizeof b) && !l.shutdown(false) && !l.put({g_dir}, 0, 0, "", err) && !l.get("/x", g_dir, err));

    FakeQuin::Frame f = q.hello();
    CHECK(f.type == Link::Welcome && u32(f.body, 8) == 1500 && u32(f.body, 12) == 900);
    l.setScreen(1500, 900);                            // no news
    l.setScreen(1600, 1000);
    f = q.next();
    CHECK(f.type == Link::Screen && f.body == FakeQuin::n32({1600, 1000}));
    Bytes big = noise(200000, 3);
    l.sendClip(Link::Png, big);
    f = q.next();
    CHECK(f.type == Link::ClipOut && f.body == FakeQuin::n32({Link::Png, 200000}));
    Bytes got;
    while (got.size() < big.size() && (f = q.next()).type == Link::ClipOutData) got += f.body;
    CHECK(got == big);
    q.say(Link::ClipIn, FakeQuin::n32({Link::Text, 6}));
    q.say(Link::ClipInData, "ab\n");
    q.say(Link::ClipInData, "cde and more than was said");
    CHECK(clips.size() == 1 && clips[0].second == "ab\ncde");
    for (auto &h : {FakeQuin::n32({Link::Text, 0xFFFFFFFF}), FakeQuin::n32({9, 4}), FakeQuin::n32({Link::Text, 0}), Bytes("x")}) { q.say(Link::ClipIn, h); q.say(Link::ClipInData, "data"); }
    CHECK(clips.size() == 1);

    CHECK(l.shutdown(true) && q.next().body == FakeQuin::n32({1}) && l.answer().empty());
    q.say(Link::ShutdownReply, FakeQuin::n32({1}) + "Notepad\n\x1b[2J");
    CHECK(l.answer().rfind("asking Notepad", 0) == 0 && l.answer().find('\n') == Bytes::npos && l.answer().find('\x1b') == Bytes::npos);
    q.say(Link::ShutdownReply, FakeQuin::n32({2}));
    CHECK(l.answer() == "kept");

    // Into Quin: a folder with a link in it that leads out, which stays behind.
    CHECK(sh("mkdir -p in/sub && ln -s /etc/passwd in/link"));
    put("in/a", noise(70000, 4));
    put("in/sub/empty", "");
    int id = l.put({at("in")}, 5, 6, "", err);
    CHECK(id && q.next().type == Link::PutBegin);
    std::map<Bytes, Bytes> files;
    Bytes at_;
    while ((f = q.next()).type == Link::PutEntry || f.type == Link::PutData) {
        if (f.type == Link::PutEntry) files[at_ = f.body.substr(28)] = {}; else files[at_] += f.body.substr(4);
    }
    CHECK(f.type == Link::PutEnd && files.size() == 4 && files["in/a"] == slurp(at("in/a")) && files.count("in/sub/empty") && !files.count("in/link"));
    q.say(Link::PutDone, FakeQuin::n32({static_cast<uint32_t>(id + 5), 0}));         // another one's
    q.say(Link::GetDone, FakeQuin::n32({static_cast<uint32_t>(id), 0}));
    CHECK(l.progress(id, *std::make_unique<Link::Progress>()));
    q.say(Link::PutDone, FakeQuin::n32({static_cast<uint32_t>(id), 0}) + "/home/user/Downloads");
    Link::Progress p = q.wait(id);
    CHECK(p.done && p.error.empty() && p.bytes == 70000 && p.note.find("left out") != Bytes::npos);

    // Out of Quin.
    CHECK(sh("mkdir out"));
    auto ask = [&](const char *path) { int n = l.get(path, at("out"), err); CHECK(n && q.next().type == Link::Get); return n; };
    id = ask("/home/user/docs");
    q.say(Link::GetEntry, q.entry(id, true, 0, "docs"));
    q.say(Link::GetEntry, q.entry(id, false, 5, "docs/one"));
    q.say(Link::GetData, FakeQuin::n32({static_cast<uint32_t>(id)}) + "hello");
    q.say(Link::GetDone, FakeQuin::n32({static_cast<uint32_t>(id), 0}));
    CHECK(q.wait(id).error.empty() && slurp(at("out/docs/one")) == "hello");
    CHECK(!l.get("/home/user/docs", at("out"), err));  // it is there already: never written over
    // Names that lead somewhere else, and data without a file.
    for (auto *name : {"../../evil", "/tmp/evil", "x/../../evil", ""}) {
        id = ask("/home/user/x");
        q.say(Link::GetData, FakeQuin::n32({static_cast<uint32_t>(id)}) + "stray");
        q.say(Link::GetEntry, q.entry(id, false, 4, name));
        q.say(Link::GetData, FakeQuin::n32({static_cast<uint32_t>(id)}) + "evil");
        q.say(Link::GetDone, FakeQuin::n32({static_cast<uint32_t>(id), 0}));
        CHECK(!q.wait(id).error.empty() && access(at("evil").c_str(), F_OK) && access(at("out/evil").c_str(), F_OK));
    }
    // Pieces missing, or too many: never called done.
    for (uint32_t size : {3u, 9u, 0u}) {
        id = ask("/home/user/part");
        q.say(Link::GetEntry, q.entry(id, false, size, "part"));
        q.say(Link::GetData, FakeQuin::n32({static_cast<uint32_t>(id)}) + "piece");
        q.say(Link::GetDone, FakeQuin::n32({static_cast<uint32_t>(id), 0}));
        CHECK(q.wait(id).error.find("whole") != Bytes::npos && sh("rm out/part"));
    }
    // Quin restarts in the middle of a copy: it ends, and the next one works.
    id = ask("/home/user/y");
    l.reset();
    CHECK(!q.wait(id).error.empty() && !l.connected() && q.hello().type == Link::Welcome);
    id = ask("/home/user/z");
    l.cancel(id);
    CHECK(q.wait(id).error == "Stopped");

    std::mt19937 r(12);                                // nonsense, some of it with a proper head
    for (int i = 0; i < 30000; i++) {
        Bytes x = noise(r() % 60, static_cast<unsigned>(i));
        if (r() & 1) q.say(r() & 1 ? 64 + r() % 10 : r(), r() & 1 ? FakeQuin::n32({static_cast<uint32_t>(r() % 12)}) + x : x);
        else l.feed(x.data(), x.size());
        if (!(r() % 32)) l.take(b, sizeof b);
    }
    l.reset();
    CHECK(q.hello().type == Link::Welcome);
    l.setClipboard(false);
    l.sendClip(Link::Text, "not shared");
    CHECK(!l.take(b, sizeof b));

    // The console that carries it.
    Driver g;
    CHECK(g.mem.allocate(64 << 20, g.err));
    Link l2;
    Console dev(g.mem, l2);
    CHECK(g.open(dev, 0));
    abuse(dev, {4}, 0x4000, g.mem, 13);
    CHECK(g.open(dev, 0));
}

static void sound()
{
    GuestMemory mem;
    std::string err;
    CHECK(mem.allocate(16 << 20, err));
    // 400 ms in the PC's file: a counter, so any sample lost, doubled or moved shows
    std::vector<int16_t> tone(2 * 19200);
    for (size_t i = 0; i < tone.size(); i++) tone[i] = static_cast<int16_t>(i % 30011 - 15000);
    put("in.wav", Bytes(44, 0) + Bytes(reinterpret_cast<char *>(tone.data()), tone.size() * 2));
    {
        auto files = SoundSystem::files(at("out.wav"), at("in.wav"));
        Ac97 card(mem, *files, "", "");
        auto out = [&](uint64_t off, int size, uint32_t v) { card.barWrite(1, off, size, v); };
        auto in = [&](uint64_t off, int size) { return static_cast<uint32_t>(card.barRead(1, off, size)); };
        CHECK(card.barRead(0, 0x28, 2) & 1);
        card.barWrite(0, 2, 2, 0);
        card.barWrite(0, 0x18, 2, 0x0808);
        constexpr uint32_t kList = 0x1000, kData = 0x100000, kMic = 0x200000;
        struct Desc { uint32_t a; uint16_t n, f; };
        for (uint32_t i = 0; i < 32; i++) {
            *mem.ptr<Desc>(kList + i * 8) = {kData + i * 2048, 1024, 0};
            *mem.ptr<Desc>(kList + 0x800 + i * 8) = {kMic + i * 4096, 2048, 0};
        }
        memcpy(mem.at(kData, 37 * 2048), tone.data(), 37 * 2048);
        out(0x0B, 1, 2); out(0x0B, 1, 0); out(0x00, 4, kList + 0x800); out(0x05, 1, 31); out(0x0B, 1, 1);
        out(0x1B, 1, 2); out(0x1B, 1, 0); out(0x10, 4, kList);
        CHECK(in(0x16, 2) & 1);
        // 37 blocks through 32 places: the first five are used twice
        out(0x15, 1, 0); out(0x1B, 1, 1);
        uint32_t put_ = 1;
        for (int guard = 0; put_ < 37 && guard < 20000; guard++) {
            uint32_t civ = in(0x14, 1), ahead = (put_ - civ) & 31;
            if (ahead < 8) {
                uint32_t i = put_ & 31;
                memcpy(mem.at(kData + i * 2048, 2048), reinterpret_cast<char *>(tone.data()) + put_ * 2048, 2048);
                out(0x15, 1, i);
                put_++;
            } else std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        for (int i = 0; i < 2000 && !(in(0x16, 2) & 1); i++) usleep(1000);
        if (put_ != 37 || in(0x18, 2)) printf("  %u put, civ %u, status %x, %u left; mic at %u\n", put_, in(0x14, 1), in(0x16, 2), in(0x18, 2), in(0x04, 1));
        CHECK(put_ == 37 && (in(0x16, 2) & 1) && in(0x18, 2) == 0);     // it ran dry and says so
        CHECK(in(0x04, 1) >= 10);
        Bytes got(static_cast<char *>(mem.at(kMic, 40960)), 40960);
        CHECK(got == Bytes(reinterpret_cast<char *>(tone.data()), 40960));
        abuse(card, {0, 1}, 80, mem, 3);
    }
    CHECK(slurp(at("out.wav")).substr(44, 37 * 2048) == Bytes(reinterpret_cast<char *>(tone.data()), 37 * 2048));
}

static void network()
{
    GuestMemory mem;
    std::string err;
    CHECK(mem.allocate(16 << 20, err));
    Net net(mem, {}, [](const std::string &) {});
    CHECK(net.start(err));
    constexpr uint64_t kRing[2] = {0x10000, 0x20000}, kFrame = 0x40000, kGet = 0x80000;
    struct Desc { uint64_t a; uint32_t n; uint16_t f, next; };
    auto used = [&](int q) { return __atomic_load_n(mem.ptr<uint16_t>((kRing[q] + 16 * 256 + 6 + 512 + 4095) / 4096 * 4096 + 2), __ATOMIC_ACQUIRE); };
    auto setUp = [&] {
        memset(mem.at(kRing[0], 0x20000), 0, 0x20000);
        net.barWrite(0, 0x12, 1, 0);
        net.barWrite(0, 0x12, 1, 3);
        for (int q : {0, 1}) { net.barWrite(0, 0x0E, 2, static_cast<uint64_t>(q)); net.barWrite(0, 0x08, 4, kRing[q] >> 12); }
        for (uint16_t i = 0; i < 16; i++) { *mem.ptr<Desc>(kRing[0] + 16u * i) = {kGet + 2048u * i, 2048, 2, 0}; *mem.ptr<uint16_t>(kRing[0] + 4096 + 4 + 2u * i) = i; }
        __atomic_store_n(mem.ptr<uint16_t>(kRing[0] + 4096 + 2), uint16_t{16}, __ATOMIC_RELEASE);
        net.barWrite(0, 0x12, 1, 7);
    };
    // "Who has 10.0.2.2?" is answered by the network behind the card
    auto arp = [&] {
        setUp();
        Bytes f = Bytes(10, 0) + Bytes(6, '\xFF') + Bytes("\x52\x54\0\x12\x34\x56\x08\x06\0\x01\x08\0\x06\x04\0\x01\x52\x54\0\x12\x34\x56\x0A\0\x02\x0F\0\0\0\0\0\0\x0A\0\x02\x02", 36) + Bytes(18, 0);
        memcpy(mem.at(kFrame, f.size()), f.data(), f.size());
        *mem.ptr<Desc>(kRing[1]) = {kFrame, static_cast<uint32_t>(f.size()), 0, 0};
        __atomic_store_n(mem.ptr<uint16_t>(kRing[1] + 4096 + 2), uint16_t{1}, __ATOMIC_RELEASE);
        net.barWrite(0, 0x10, 2, 1);
        for (int i = 0; i < 2000 && !used(0); i++) usleep(1000);
        auto *b = static_cast<uint8_t *>(mem.at(kGet, 64));
        return used(0) == 1 && b[10 + 12] == 8 && b[10 + 13] == 6 && b[10 + 21] == 2 && b[10 + 31] == 2;
    };
    CHECK(arp());
    std::mt19937 r(4);
    for (int i = 0; i < 300; i++) {                    // frames of nonsense
        Bytes f = noise(r() % 1600, r());
        if (f.size() > 24 && (r() & 1)) memcpy(f.data() + 22, r() & 1 ? "\x08\0\x45" : "\x86\xDD\x60", 3);
        memcpy(mem.at(kFrame, f.size() + 1), f.data(), f.size());
        *mem.ptr<Desc>(kRing[1]) = {r() % 16 ? kFrame : r(), static_cast<uint32_t>(f.size()), 0, 0};
        __atomic_fetch_add(mem.ptr<uint16_t>(kRing[1] + 4096 + 2), uint16_t{1}, __ATOMIC_RELEASE);
        net.barWrite(0, 0x10, 2, 1);
        usleep(50);
    }
    abuse(net, {0}, 32, mem, 8);
    CHECK(arp());
}

static void machines()
{
    setenv("XDG_RUNTIME_DIR", g_dir.c_str(), 1);
    Store s(at("store"));
    std::string err;
    put("sys.raw", noise(3 << 20, 9));
    auto fresh = [](const char *name) { SavedMachine m; m.name = name; m.config.iso = "/none.iso"; return m; };

    SavedMachine a = fresh("My  Quin!");
    CHECK(s.create(a, Store::DiskFrom::Copy, at("sys.raw"), err));
    CHECK(slurp(a.config.disk) == slurp(at("sys.raw")) && a.ownDisk && access((a.config.disk + ".part").c_str(), F_OK));
    SavedMachine same = fresh("my  quin!");
    CHECK(!s.create(same, Store::DiskFrom::Copy, at("sys.raw"), err) && !err.empty());       // the name is taken

    // Every setting survives the file, and nonsense is refused without changing anything.
    for (auto [k, v] : {std::pair{"memory", "6G"}, {"cpus", "3"}, {"graphics", "processor"}, {"screen", "1600x900"}, {"sound", "silent"}, {"network", "off"}, {"fullscreen", "on"}, {"engine", "qemu"}})
        CHECK(a.set(k, v, err));
    CHECK(a.config.memoryMb == 6144 && a.config.cpus == 3 && !a.config.gpu && a.config.width == 1600 && a.config.sound == MachineConfig::Sound::Silent && !a.config.network && a.fullScreen);
    CHECK(s.save(a, err));
    SavedMachine b;
    CHECK(s.find("my  quin!", b, err) && b.text() == a.text() && b.config.disk == a.config.disk);
    std::string before = a.text();
    for (auto [k, v] : {std::pair{"memory", "lots"}, {"memory", "1M"}, {"memory", "99999999G"}, {"cpus", "0"}, {"cpus", "4000000000"}, {"cpus", "-1"}, {"screen", "0x0"}, {"screen", "12"}, {"screen", "99999x99999"},
                        {"engine", "vmware"}, {"sound", "loud"}, {"network", "perhaps"}, {"forward", "99999:80"}, {"forward", "x"}}) {
        err.clear();
        CHECK(!a.set(k, v, err) && !err.empty());
    }
    CHECK(a.text() == before);
    CHECK(a.change("forward", '+', "2222:22", err) && a.config.forwards.back().host == 2222 && a.change("forward", '-', "2222:22", err));

    // Template: the disk moves there, the machine goes on, and nothing under it can be deleted.
    SavedMachine t, c;
    CHECK(s.makeTemplate(a, "Base", t, err) && t.isTemplate && slurp(t.config.disk) == slurp(at("sys.raw")));
    CHECK(s.find(a.id, a, err) && Disk::backingOf(a.config.disk) == t.config.disk);
    CHECK(s.clone(t, "Clone", c, err) && Disk::backingOf(c.config.disk) == t.config.disk);
    { auto d = Disk::open(c.config.disk, true, err); std::string x(4096, 'x'), y(4096, 0); CHECK(d && !d->write(4096, {{x.data(), 4096}}) && !d->read(4096, {{y.data(), 4096}}) && x == y); }
    CHECK(slurp(t.config.disk) == slurp(at("sys.raw")));
    CHECK(s.dependants(t).size() == 2 && !s.mayRemove(t, err) && !s.remove(t, err) && !access(t.config.disk.c_str(), R_OK));
    CHECK(s.remove(c, err) && s.remove(a, err) && s.remove(t, err) && s.list().empty());

    // A disc without all of Quin on it makes no disk, and nothing stays behind.
    SavedMachine f;
    f.name = "Fresh";
    f.config.iso = at("sys.raw");
    CHECK(!s.create(f, Store::DiskFrom::Fresh, "32", err) && !err.empty() && s.list().empty());

    // A disk from elsewhere is never deleted with the machine.
    SavedMachine p = fresh("Path");
    CHECK(s.create(p, Store::DiskFrom::Path, at("sys.raw"), err) && !p.ownDisk && s.remove(p, err) && !access(at("sys.raw").c_str(), R_OK));

    // Stopped and cut-off copies leave nothing, and a finished disk without its settings is left alone.
    SavedMachine h = fresh("Half");
    CHECK(!s.create(h, Store::DiskFrom::Copy, at("sys.raw"), err, [](double) { return false; }) && err == "Stopped" && access(s.folder("half").c_str(), F_OK));
    CHECK(sh("mkdir store/cut store/lost store/new && echo x > store/cut/disk.raw.part && echo x > store/lost/disk.raw && touch -d '1 hour ago' store/lost"));
    s.tidy();
    CHECK(access(at("store/cut/disk.raw.part").c_str(), F_OK) && !access(at("store/lost/disk.raw").c_str(), F_OK) && !access(at("store/new").c_str(), F_OK));
    CHECK(sh("touch -d '1 hour ago' store/cut store/new"));
    s.tidy();
    CHECK(access(at("store/cut").c_str(), F_OK) && access(at("store/new").c_str(), F_OK) && !access(at("store/lost/disk.raw").c_str(), F_OK));

    for (unsigned i = 0; i < 300; i++) {               // settings files full of nonsense
        std::string text = before;
        std::mt19937 r(i);
        for (int k = 0; k < 6; k++) text[r() % text.size()] = static_cast<char>(r());
        sh("mkdir -p store/bad");
        put("store/bad/machine.conf", text);
        for (auto &m : s.list()) CHECK(m.config.cpus >= 1 && m.config.cpus <= 64 && m.config.memoryMb >= 64);
    }

    // The screen size goes into Quin's settings without moving anything else.
    std::string j = "{\"a\": 1, \"res_w\": 2560, \"res_h\": 1440, \"z\": \"res_w\"}";
    size_t n = j.size();
    CHECK(putNumber(j, "res_w", 800) && putNumber(j, "res_h", 600) && j.size() == n && j.find("800") != std::string::npos && j.find("\"z\": \"res_w\"}") != std::string::npos);
    CHECK(!putNumber(j, "none", 5) && j.size() == n);
}

// ── snapshots ───────────────────────────────────────────────────────────────

static void snapshots()
{
    constexpr size_t kSize = (6 << 20) + 5 * 512;      // the last cluster is not a whole one
    std::string err, now = noise(kSize, 11), dir = at("snaps");
    put("s.raw", now);
    std::map<int, std::string> then;                   // what each snapshot has to give back
    std::vector<int> order;
    auto open = [&] { auto d = SnapDisk::open(at("s.raw"), dir, err); if (!d) printf("  %s\n", err.c_str()); return d; };
    auto d = open();
    std::mt19937 r(5);
    auto all = [&](Disk &x) { std::string b(kSize, 0); CHECK(!x.readBuf(0, b.data(), kSize)); return b; };
    for (int step = 0; step < 900 && d; step++) {
        unsigned what = r() % 100;
        if (what < 70) {
            size_t off = r() % kSize / 512 * 512, n = std::min<size_t>((r() % 600 + 1) * 512, kSize - off);
            std::string w = r() % 4 ? noise(n, r()) : std::string(n, 0);
            CHECK(!d->writeBuf(off, w.data(), n));
            now.replace(off, n, w);
        } else if (what < 78 && order.size() < 7) {
            Snapshot s;
            CHECK(d->begin("nr " + std::to_string(step), s, err));
            CHECK(d->finish(s.id, false, err));
            then[s.id] = now;
            order.push_back(s.id);
        } else if (what < 85 && !order.empty()) {
            int id = order[r() % order.size()];
            CHECK(d->revert(id, err));
            now = then[id];
            CHECK(all(*d) == now);
        } else if (what < 91 && !order.empty()) {
            size_t i = r() % order.size();
            CHECK(d->remove(order[i], err));
            then.erase(order[i]);
            order.erase(order.begin() + static_cast<long>(i));
        } else if (what < 96) {
            d.reset();
            if (r() % 3 == 0 && !order.empty()) {      // the PC went down while the last record was written
                std::ofstream f(dir + "/" + std::to_string(order.back()) + ".old", std::ios::binary | std::ios::app);
                std::string part = slurp(dir + "/" + std::to_string(order.back()) + ".old").substr(4096, 4096 + r() % 70000);
                f << part.substr(0, part.size() / 512 * 512);
                f.close();
                std::string x = slurp(dir + "/index");
                x.replace(x.find("open = 0"), 8, "open = 1");
                std::ofstream(dir + "/index", std::ios::binary) << x;
            }
            d = open();
            if (!d) break;
            CHECK(all(*d) == now);
            CHECK(d->list().size() == order.size());
            for (auto &s : d->list()) CHECK(!s.lost);
        }
    }
    CHECK(d && order.size() > 0);
    if (!d) return;
    for (auto &[id, was] : then) { CHECK(d->revert(id, err)); CHECK(all(*d) == was); now = was; }

    // Several of the guest's requests at once.
    Snapshot s;
    CHECK(d->begin("many", s, err) && d->finish(s.id, false, err));
    std::string before = now;
    std::vector<std::thread> t;
    for (unsigned k = 0; k < 8; k++) t.emplace_back([&, k] {
        std::mt19937 q(k);
        for (int i = 0; i < 150; i++) {                // each its own sectors, but often in one cluster
            size_t off = (q() % (kSize / 4096)) * 4096 + k * 512;
            std::string w = noise(512, q());
            if (off + 512 <= kSize) d->writeBuf(off, w.data(), 512);
        }
    });
    for (auto &x : t) x.join();
    t.clear();
    CHECK(all(*d) != before);
    CHECK(d->revert(s.id, err) && all(*d) == before);

    // Cut off in the middle of going back: it is done again.
    std::string junk = noise(2 << 20, 77);
    CHECK(!d->writeBuf(1 << 20, junk.data(), junk.size()));
    d.reset();
    std::string x = slurp(dir + "/index");
    x.replace(x.find("reverting = 0"), 13, "reverting = " + std::to_string(s.id));
    std::ofstream(dir + "/index", std::ios::binary) << x;
    CHECK((d = open()) && all(*d) == before);

    // Put away, and changed by another program meanwhile.
    std::ofstream(SnapDisk::suspendedFile(dir)) << "x";
    CHECK(d && d->suspend(err));
    d.reset();
    CHECK(SnapDisk::isSuspended(dir) && (d = open()) && d->suspended());
    d.reset();                                         // a start that failed leaves it as it was
    CHECK(SnapDisk::isSuspended(dir) && !access(SnapDisk::suspendedFile(dir).c_str(), F_OK));
    CHECK((d = open()) && d->wake(err) && !SnapDisk::isSuspended(dir) && access(SnapDisk::suspendedFile(dir).c_str(), F_OK));
    std::ofstream(SnapDisk::suspendedFile(dir)) << "x";
    CHECK(d->suspend(err));
    d.reset();
    CHECK(sh("sleep 0.05; printf hello | dd of=s.raw conv=notrunc bs=1 seek=100"));
    CHECK(!SnapDisk::open(at("s.raw"), dir, err) && !SnapDisk::open(at("s.raw"), dir, err) && err.find("another program") != std::string::npos);
    SnapDisk::dropSuspended(dir);
    CHECK((d = open()) != nullptr);
    if (!d) return;
    for (auto &k : d->list()) { CHECK(k.lost); CHECK(!d->revert(k.id, err)); }
    CHECK(d->begin("after", s, err) && d->finish(s.id, false, err));   // a new one is fine again
    before = all(*d);
    CHECK(!d->writeBuf(0, junk.data(), junk.size()));
    d.reset();
    CHECK((d = open()) && d->revert(s.id, err) && all(*d) == before);

    // What it has put away is damaged: the disk must not be touched.
    CHECK(!d->writeBuf(0, junk.data(), junk.size()));
    std::string cur = all(*d), file = dir + "/" + std::to_string(s.id) + ".old", good = slurp(file);
    d.reset();
    for (unsigned i = 0; i < 60; i++) {
        std::string bad = good;
        std::mt19937 q(i);
        if (i % 3) for (int k = 0; k < 4; k++) bad[q() % bad.size()] ^= static_cast<char>(1 + q() % 255);
        else bad.resize(q() % bad.size());
        std::ofstream(file, std::ios::binary) << bad;
        std::string idx = slurp(dir + "/index");
        auto e = open();
        CHECK(e != nullptr);
        if (!e) continue;
        bool went = e->revert(s.id, err);
        std::string is = all(*e);
        CHECK(is == (went ? before : cur));
        if (is != (went ? before : cur)) printf("  %u: went %d, before %d, cur %d, log %zu of %zu\n%s", i, went, is == before, is == cur, bad.size(), good.size(), idx.c_str());
        CHECK(!e->writeBuf(0, cur.data(), cur.size()));
        e.reset();
        std::ofstream(dir + "/index", std::ios::binary) << idx;
        struct stat st{};
        stat(at("s.raw").c_str(), &st);
        size_t p = idx.find("disk = "), q2 = idx.find('\n', p);
        idx.replace(p, q2 - p, "disk = " + std::to_string(st.st_ino) + " " + std::to_string(st.st_size) + " " + std::to_string(st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec));
        std::ofstream(dir + "/index", std::ios::binary) << idx;
    }
    SnapDisk::removeAll(dir);
    CHECK(access(dir.c_str(), F_OK));
}

static void states()
{
    std::string err, head;
    GuestMemory a, b;
    CHECK(a.allocate(64 << 20, err) && b.allocate(64 << 20, err));
    std::mt19937 r(3);
    for (int i = 0; i < 2000; i++) { size_t p = r() % (a.size() / 4096) * 4096; for (size_t k = 0; k < 4096; k += i % 3 ? 1 : 64) a.lowPtr()[p + k] = static_cast<uint8_t>(i % 3 ? k / 16 : r()); }
    SavedState s{"the head", noise(300000, 4)}, t;
    std::string f = at("m.state");
    CHECK(writeState(f, s, a, 0, err) && access(f.c_str(), F_OK) && keepState(f, err));
    CHECK(readHead(f, head, err) && head == s.head);
    CHECK((readState(f, t, b, err) || !printf("  %s\n", err.c_str())) && t.devices == s.devices && !memcmp(a.lowPtr(), b.lowPtr(), a.size()));
    CHECK(!writeState(at("full.state"), s, a, ~0ull >> 1, err) && access(at("full.state.part").c_str(), F_OK));
    std::string good = slurp(f);
    CHECK(good.size() < 9 << 20);
    int passed = 0;
    for (unsigned i = 0; i < 150; i++) {
        std::string bad = good;
        std::mt19937 q(i);
        if (i % 5 == 0) bad.resize(q() % bad.size());
        else if (i % 5 == 1) bad += "x";
        else bad[q() % (i % 5 == 2 ? 200 : bad.size())] ^= static_cast<char>(1 + q() % 255);
        put("bad.state", bad);
        GuestMemory c;
        CHECK(c.allocate(64 << 20, err));
        SavedState u;
        if (readState(at("bad.state"), u, c, err)) { passed++; CHECK(u.head == s.head && u.devices == s.devices && !memcmp(a.lowPtr(), c.lowPtr(), a.size())); }       // only where nothing is kept
    }
    printf("  %d of 150 changes were in unused room\n", passed);

    // Devices given nonsense for a state: refused, and still usable.
    GuestMemory mem;
    CHECK(mem.allocate(64 << 20, err));
    std::string kept;
    {
        Tablet tab(mem);
        Share sh2(mem, {{"x", g_dir, false}}, false);
        Net n(mem, {}, [](const std::string &) {});
        auto h = n.hold();
        Archive w;
        tab.state(w); sh2.state(w); n.state(w);
        kept = w.b;
    }
    for (unsigned i = 0; i < 400; i++) {
        std::string bad = kept;
        std::mt19937 q(i);
        for (int k = 0; k < 5; k++) bad[q() % bad.size()] = static_cast<char>(q());
        if (i % 4 == 0) bad.resize(q() % bad.size());
        Archive w(bad);
        Tablet tab(mem);
        Share sh2(mem, {{"x", g_dir, false}}, false);
        Net n(mem, {}, [](const std::string &) {});
        auto h = n.hold();
        tab.state(w); sh2.state(w); n.state(w);
        g_checks++;
    }
}

// ── for whoever works on Quin ───────────────────────────────────────────────

struct StillCpu final : Vcpu {
    Registers r;
    bool enter32(uint32_t, uint32_t, uint32_t) override { return true; }
    RunResult run(ExitHandler &) override { return {}; }
    void kick() override {}
    void clearKick() override {}
    std::string describe() override { return ""; }
    double seconds() override { return 0; }
    RunResult settle(ExitHandler &) override { return {}; }
    void state(Archive &) override {}
    bool registers(Registers &x, bool set) override { if (set) r = x; else x = r; return true; }
    uint64_t physical(uint64_t a) override { return a < (1 << 20) ? a : ~0ull; }
    bool debug(bool, bool, const std::vector<HardwarePoint> &) override { return true; }
    DebugStop stop() override { return {}; }
    void giveBreakpoint() override {}
};
struct StillMachine final : DebugTarget {
    StillCpu cpus[2];
    GuestMemory mem;
    std::atomic<int> held{0}, let{0};
    int cpuCount() override { return 2; }
    Vcpu &cpu(int i) override { return cpus[i]; }
    GuestMemory &memory() override { return mem; }
    void holdAll() override { held++; }
    void letGo(const std::vector<bool> &) override { let++; }
};

static int callTo(const std::string &path)
{
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, path.c_str(), sizeof a.sun_path - 1);
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    timeval t{5, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
    if (connect(c, reinterpret_cast<sockaddr *>(&a), sizeof a) < 0) { close(c); return -1; }
    return c;
}
static std::string gdbAsk(int c, const std::string &body)
{
    unsigned sum = 0;
    for (char x : body) sum += static_cast<uint8_t>(x);
    char e[8];
    snprintf(e, sizeof e, "#%02x", sum & 255);
    std::string m = "$" + body + e, got;
    if (send(c, m.data(), m.size(), MSG_NOSIGNAL) < 0) return "(closed)";
    for (char b; recv(c, &b, 1, 0) == 1;) { got += b; if (got.size() > 3 && got[got.size() - 3] == '#') break; }
    send(c, "+", 1, MSG_NOSIGNAL);
    size_t d = got.find('$');
    return d == std::string::npos ? "(none)" : got.substr(d + 1, got.size() - d - 4);
}

static void develop()
{
    // Which lines of Quin's log tell of a crash.
    CrashLines::Found f;
    int st = 0;
    CHECK(CrashLines::read("[EXC] vector 14 rip=0x0000000000106E95 err=0", st, f) && f.at.size() == 1 && f.at[0].first == 0x106e95 && !f.at[0].second && !f.program);
    CHECK(CrashLines::read("[PF] unresolved user fault: cr2=0x10 rip=0x40001609 err=0x7 thread='trap'", st, f) && f.program && f.name == "trap" && f.at[0].first == 0x40001609);
    CHECK(CrashLines::read("[PF] bt: 0x400015E9 0x400015BD", st, f) && f.calls && f.at.size() == 2 && f.at[1].second);
    CHECK(!CrashLines::read("Stack Trace (from RSP):", st, f) && st == 8);
    CHECK(CrashLines::read("  0x0000000000101235\n", st, f) && f.at[0].second && st == 7);
    CHECK(!CrashLines::read("[FPS] 60", st, f) && st == 0);
    CHECK(!CrashLines::read("[X] thread='never closed", st, f) && !CrashLines::read("rip=", st, f) && !CrashLines::read("", st, f));
    CHECK(!CrashLines::read("rip=0x11112222333344445", st, f));
    for (unsigned i = 0; i < 400; i++) CrashLines::read("[PF] bt:" + noise(i, i) + " rip=" + noise(9, i) + "thread='" + noise(9, i + 1), st, f);

    CHECK(logKind("[QuinVM] crash in kpanic at kernel/src/kpanic.c:1") == LogKind::Problem && logKind("[QuinVM] graphics: a card") == LogKind::Ours);
    CHECK(logKind("[QPRD] Failed to open predict.bin") == LogKind::Problem && logKind("main.c:3:1: error: no") == LogKind::Problem);
    CHECK(logKind("[NET] 0 errors, no error") == LogKind::Plain && logKind("[FPS] 60") == LogKind::Plain && logKind("terrors") == LogKind::Plain && logKind("") == LogKind::Plain);

    // Symbols, with a program made for it.
    put("p.c", "__attribute__((noinline)) int leaf(int a)\n{\n    return a * 3;\n}\nint _start(void)\n{\n    return leaf(4) + 1;\n}\n");
    if (sh("cc -g -O1 -static -nostdlib -no-pie -fno-stack-protector -Wl,-Ttext=0x200000 p.c -o p")) {
        std::string elf = slurp(at("p"));
        auto y = Symbols::make(elf);
        CHECK(y && y->fixed() && y->code(0x200000) && !y->code(0x100) && !y->code(~0ull));
        if (y) {
            auto w = y->where(0x200000);
            CHECK(w.size() == 1 && w[0].rfind("leaf", 0) == 0);
            if (sh("command -v addr2line")) CHECK(!w.empty() && w[0].find("p.c:") != std::string::npos);
            CHECK(!access(y->path().c_str(), R_OK) && slurp(y->path()) == elf);
            GuestMemory m;
            std::string e;
            CHECK(m.allocate(16 << 20, e) && !y->isIn(m));
        }
        std::mt19937 r(5);                             // damaged ones must not bring QuinVM down
        for (int i = 0; i < 300; i++) {
            std::string bad = elf;
            for (int k = 0; k < 6; k++) bad[r() % (k < 3 ? 64 + 56 * 4 : bad.size())] = static_cast<char>(r());
            if (i % 4 == 0) bad.resize(r() % bad.size());
            if (i % 4 == 1) for (size_t k = bad.size() - 64 * (1 + r() % 12), n = 0; n < 64; n++) bad[k + n] = static_cast<char>(r());
            if (auto z = Symbols::make(bad)) { z->code(r()); if (i % 10 == 0) z->where(0x200000 + r() % 64, r() & 1); }
        }
    }
    CHECK(!Symbols::make("") && !Symbols::make(noise(5000, 1)));

    // gdb's language.
    {
        StillMachine m;
        std::string e, path = at("gdb.sock");
        CHECK(m.mem.allocate(2 << 20, e));
        m.cpus[1].r.rip = 0x1234;
        memcpy(m.mem.at(0x1000, 4), "Quin", 4);
        GdbServer g(m);
        CHECK((g.start(path, true, e) || !printf("  %s\n", e.c_str())) && g.waiting());
        int c = callTo(path);
        CHECK(c >= 0);
        CHECK(gdbAsk(c, "qSupported:x").find("PacketSize=") != std::string::npos);
        CHECK(gdbAsk(c, "?") == "T02thread:1;");
        CHECK(gdbAsk(c, "m1000,4") == "5175696e" && gdbAsk(c, "m900000,4").rfind("E", 0) == 0);
        CHECK(gdbAsk(c, "Hg2") == "OK" && gdbAsk(c, "p10") == "3412000000000000" && gdbAsk(c, "T9") == "E01");
        CHECK(gdbAsk(c, "M1000,2:4142") == "OK" && !memcmp(m.mem.at(0x1000, 4), "ABin", 4));
        CHECK(gdbAsk(c, "Z0,1002,1") == "OK" && *m.mem.ptr<uint8_t>(0x1002) == 0xCC && gdbAsk(c, "m1000,4") == "4142696e");        // gdb sees what was there
        CHECK(gdbAsk(c, "z0,1002,1") == "OK" && *m.mem.ptr<uint8_t>(0x1002) == 'i');
        for (int i = 1; i <= 4; i++) CHECK(gdbAsk(c, "Z1," + std::to_string(i) + "000,1") == "OK");
        CHECK(gdbAsk(c, "Z1,9000,1") != "OK");
        CHECK(gdbAsk(c, "Z0,1003,1") == "OK");
        const char *odd[] = {"m", "m,", "mffffffffffffffff,ffffffffffffffff", "m0,ffffffffffffffff", "M", "M1000,ffffffffffffffff:00", "M1000,4:zz", "P", "Pff=1", "P1=", "G", "G00", "p", "pffffffffffffffff",
                             "Z", "Z0", "Z9,1,1", "Z2,1000,ffffffffffffffff", "z0,77777,1", "Hg", "Hgffffffffffff", "T", "q", "qXfer:features:read:target.xml:ffffffffffffffff,ffffffffffffffff", "qXfer:", "Q", "nonsense", "\x01"};
        for (auto *o : odd) CHECK(gdbAsk(c, o) != "(closed)");
        for (unsigned i = 0; i < 300; i++) {
            std::string o = noise(1 + i % 40, i);
            for (char &x : o) if (strchr("$#}*\x03", x)) x = '1';
            if (strchr("cskDvQ", o[0]) || !o[0]) o[0] = 'm';
            gdbAsk(c, o);
        }
        CHECK(gdbAsk(c, "m1000,2") == "4142");
        close(c);                                      // gdb is gone without a word: its breakpoints go too, and Quin runs
        for (int i = 0; i < 300 && g.attached(); i++) usleep(10000);
        CHECK(!g.attached() && *m.mem.ptr<uint8_t>(0x1003) == 'n' && m.let > 0);
        c = callTo(path);
        std::string junk = noise(200000, 7);
        if (send(c, junk.data(), junk.size(), MSG_NOSIGNAL) < 0) {}
        close(c);
        c = callTo(path);
        CHECK(c >= 0 && gdbAsk(c, "?") != "(closed)");
        g.end();
        close(c);
    }

    // Building and starting anew.
    std::string err, home = at("dev");
    sh("mkdir -p dev/src/kernel dev/src/build && printf 'iso:\\n\\t@echo made\\n' > dev/src/Makefile");
    Store s(home + "/machines");
    SavedMachine m;
    m.id = m.name = "devtest";
    m.config.name = m.id;
    m.config.iso = home + "/src/build/quin.iso";
    sh("mkdir -p dev/machines/devtest");
    BuildPlan p;
    CHECK(buildPlan(m, p, err) && p.folder == home + "/src" && p.command.find("make -j") == 0 && p.command.ends_with(" iso"));
    m.config.kernel = home + "/src/build/it's.elf";
    CHECK(buildPlan(m, p, err) && p.command.ends_with(" 'build/it'\\''s.elf'"));
    m.config.kernel.clear();
    m.config.iso = "/quin.iso";
    CHECK(!buildPlan(m, p, err) && err.find("build=") != std::string::npos);
    CHECK(m.set("build", "echo one; echo broken: error; exit 3", err) && m.text().find("build = echo one; echo broken: error; exit 3\n") != std::string::npos);
    CHECK(!building(s, m) && !rebuild(s, m, true, err) && err == "The build failed" && !building(s, m));
    std::string said = slurp(buildLog(s, m));
    CHECK(said.find("one\n") != std::string::npos && said.find("The build failed") != std::string::npos);
    m.build = "sleep 1; false";
    std::thread first([&] { std::string e; rebuild(s, m, true, e); });
    usleep(400000);
    CHECK(building(s, m) && !rebuild(s, m, true, err) && err == "It is being built already");
    first.join();
    CHECK(!building(s, m) && slurp(buildLog(s, m)).find("one") == std::string::npos);
    m.isTemplate = true;
    CHECK(!rebuild(s, m, true, err));

    // What the graphs show.
    Figures a{10, 5, 1000, 0, 0, 0, 0, 100, std::vector<double>(250)}, b{12, 6, 3000, 4e6, 2e6, 500, 100, 220, std::vector<double>(250)};
    b.between[8] = 118;
    b.between[40] = 2;
    Rates r = between(a, b);
    CHECK(r.seconds == 2 && r.processor == 0.5 && r.exits == 1000 && r.read == 2e6 && r.written == 1e6 && r.received == 250 && r.sent == 50 && r.frames == 60 && r.usual == 8.5 && r.longest == 41);
    CHECK(between(b, a).seconds == 0 && between(a, a).seconds == 0);
    b.between.clear();
    CHECK(between(a, b).longest == 0);
    CHECK(perSecond(0) == "0 B/s" && perSecond(1500) == "2 kB/s" && perSecond(2.5e6) == "2.5 MB/s");
}

// ── one instruction for the guest ───────────────────────────────────────────
// Every form is done by this PC's processor and by us, with the same registers and memory, and both have to agree.

#ifdef __linux__
extern "C" {
uint64_t qv_r[16], qv_flags, qv_code;
alignas(16) uint8_t qv_x[16][16];
void qv_native();
}
asm(R"(
.globl qv_native
qv_native:
    push %rbx; push %rbp; push %r12; push %r13; push %r14; push %r15
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movdqu qv_x+16*\n(%rip), %xmm\n
    .endr
    push qv_flags(%rip); popfq
    mov qv_r(%rip), %rax; mov qv_r+8(%rip), %rcx; mov qv_r+16(%rip), %rdx; mov qv_r+24(%rip), %rbx
    mov qv_r+40(%rip), %rbp; mov qv_r+48(%rip), %rsi; mov qv_r+56(%rip), %rdi
    .irp n,8,9,10,11,12,13,14,15
    mov qv_r+8*\n(%rip), %r\n
    .endr
    jmp *qv_code(%rip)
.globl qv_back
qv_back:
    mov %rax, qv_r(%rip); mov %rcx, qv_r+8(%rip); mov %rdx, qv_r+16(%rip); mov %rbx, qv_r+24(%rip)
    mov %rbp, qv_r+40(%rip); mov %rsi, qv_r+48(%rip); mov %rdi, qv_r+56(%rip)
    .irp n,8,9,10,11,12,13,14,15
    mov %r\n, qv_r+8*\n(%rip)
    .endr
    pushfq; pop qv_flags(%rip); cld
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    movdqu %xmm\n, qv_x+16*\n(%rip)
    .endr
    pop %r15; pop %r14; pop %r13; pop %r12; pop %rbp; pop %rbx
    ret
)");
extern "C" void qv_back();

struct CopyBus final : DecodeBus {
    uint8_t *real, *copy;
    uint8_t x[16][16];
    void device(uint64_t a, int n, bool w, void *d) override { auto *p = a - reinterpret_cast<uint64_t>(real) + copy; if (w) memcpy(p, d, static_cast<size_t>(n)); else memcpy(d, p, static_cast<size_t>(n)); }
    bool linear(uint64_t a, int n, bool w, void *d) override { device(a, n, w, d); return true; }
    void xmm(int i, bool w, void *d) override { if (w) memcpy(x[i], d, 16); else memcpy(d, x[i], 16); }
};

static void instructions()
{
    // Prefixes and opcode; how many bytes follow (-1: as many as the operand has); the number in the reg field, -1: a register.
    std::vector<std::pair<std::string, std::array<int, 2>>> forms;
    auto add = [&](std::string c, int imm = 0, int only = -1) { forms.push_back({c, {imm, only}}); };
    for (int op = 0; op < 8; op++) for (int k = 0; k < 4; k++) add(std::string(1, static_cast<char>(op << 3 | k)));
    for (int k = 0; k < 8; k++) { add("\x80", 1, k); add("\x81", -1, k); add("\x83", 1, k); }
    for (const char *c : {"\x63", "\x84", "\x85", "\x86", "\x87", "\x88", "\x89", "\x8A", "\x8B", "\x0F\xB6", "\x0F\xB7", "\x0F\xBE", "\x0F\xBF", "\x0F\xC3", "\x0F\xB0", "\x0F\xB1", "\x0F\xC0", "\x0F\xC1"}) add(c);
    add("\xC6", 1, 0); add("\xC7", -1, 0); add("\xF6", 1, 0); add("\xF7", -1, 0);
    for (int k = 2; k < 4; k++) { add("\xF6", 0, k); add("\xF7", 0, k); }
    for (int k = 0; k < 2; k++) { add("\xFE", 0, k); add("\xFF", 0, k); }
    for (int k = 4; k < 8; k++) add("\x0F\xBA", 1, k);
    size_t sse = forms.size();
    for (const char *c : {"\x0F\x10", "\x0F\x11", "\xF3\x0F\x10", "\xF3\x0F\x11", "\xF2\x0F\x10", "\xF2\x0F\x11", "\x66\x0F\x10", "\x66\x0F\x11", "\x0F\x28", "\x0F\x29", "\x0F\x2B", "\x66\x0F\x6F", "\xF3\x0F\x6F",
                          "\x66\x0F\x7F", "\xF3\x0F\x7F", "\x66\x0F\xE7", "\xF2\x0F\xF0", "\x66\x0F\x6E", "\xF3\x0F\x7E", "\x66\x0F\x7E", "\x66\x0F\xD6"}) add(c);
    size_t strings = forms.size();
    for (const char *c : {"\xA4", "\xA5", "\xAA", "\xAB", "\xAC", "\xAD"}) add(c);

    auto *page = static_cast<uint8_t *>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (page == MAP_FAILED) { printf("  this PC does not let a program write code: left out\n"); return; }
    alignas(64) static uint8_t real[8192], copy[8192];
    std::mt19937_64 rnd(11);
    CopyBus bus;
    bus.real = real;
    bus.copy = copy;
    for (int round = 0; round < 60000; round++) {
        size_t which = rnd() % forms.size();
        auto &[code, about] = forms[which];
        bool isSse = which >= sse && which < strings, isString = which >= strings;
        std::vector<uint8_t> b;
        size_t at = 0;
        bool small = !isSse && rnd() % 4 == 0 && code != "\x63" && code != "\x0F\xC3";
        if (small) b.push_back(0x66);
        while (at < code.size() && (code[at] == '\x66' || code[at] == '\xF2' || code[at] == '\xF3') && isSse) b.push_back(static_cast<uint8_t>(code[at++]));
        if (isString && rnd() % 2) b.push_back(0xF3);
        uint8_t rex = rnd() % 2 ? static_cast<uint8_t>(0x40 | (rnd() & 12)) : 0;
        if (code == "\x63") rex |= 0x48;
        if (rex) b.push_back(rex);
        b.insert(b.end(), code.begin() + static_cast<long>(at), code.end());
        int base = rnd() % 2 ? 7 : 3, reg = about[1] >= 0 ? about[1] : static_cast<int>(rnd() % 8);
        if (!isSse && about[1] < 0 && reg == 4) reg = 5;       // the stack is ours
        int32_t disp = static_cast<int32_t>(rnd() % 200) - 100, index = 0;
        for (int i = 0; i < 16; i++) { qv_r[i] = rnd() % 3 ? rnd() : rnd() % 200; for (auto &x : qv_x[i]) x = static_cast<uint8_t>(rnd()); }
        for (auto &m : real) m = static_cast<uint8_t>(rnd());
        uint64_t target = reinterpret_cast<uint64_t>(real) + 4096 + rnd() % 64 * (isSse ? 16 : 1);
        if (!isString) {
            int how = static_cast<int>(rnd() % 4);
            if (how == 0) { b.push_back(static_cast<uint8_t>(reg << 3 | base)); disp = 0; }
            else if (how == 1) { b.push_back(static_cast<uint8_t>(0x40 | reg << 3 | base)); b.push_back(static_cast<uint8_t>(disp)); }
            else if (how == 2) { b.push_back(static_cast<uint8_t>(0x80 | reg << 3 | base)); disp *= 5; for (int i = 0; i < 4; i++) b.push_back(static_cast<uint8_t>(disp >> i * 8)); }
            else { b.push_back(static_cast<uint8_t>(0x44 | reg << 3)); b.push_back(static_cast<uint8_t>(6 << 3 | base)); b.push_back(static_cast<uint8_t>(disp)); index = static_cast<int32_t>(rnd() % 50); qv_r[6] = static_cast<uint64_t>(index); }
            qv_r[base] = target - static_cast<uint64_t>(static_cast<int64_t>(disp + index));
        } else { qv_r[1] = rnd() % 40; qv_r[6] = target; qv_r[7] = target + 1500; }
        int word = rex & 8 ? 8 : small ? 2 : 4, imm = about[0] < 0 ? std::min(word, 4) : about[0];
        for (int i = 0; i < imm; i++) b.push_back(static_cast<uint8_t>(rnd()));
        qv_flags = 0x202 | (rnd() & 0x8D5) | (isString && rnd() % 2 ? 0x400 : 0);

        memcpy(copy, real, sizeof real);
        memcpy(bus.x, qv_x, sizeof bus.x);
        DecodeCpu c;
        memcpy(c.r, qv_r, sizeof c.r);
        c.flags = qv_flags;
        c.rip = 1000;
        for (size_t i = 1; i < b.size(); i++) if (decode(b.data(), i, c, target, bus) != Decoded::Short) { CHECK(!"an unfinished instruction was done"); break; }
        CHECK(!memcmp(copy, real, sizeof real));       // the unfinished ones must not have touched anything
        Decoded d = decode(b.data(), b.size(), c, target, bus);
        memcpy(page, b.data(), b.size());
        const uint8_t jump[] = {0xFF, 0x25, 0, 0, 0, 0};
        memcpy(page + b.size(), jump, 6);
        auto back = reinterpret_cast<uint64_t>(&qv_back);
        memcpy(page + b.size() + 6, &back, 8);
        qv_code = reinterpret_cast<uint64_t>(page);
        qv_r[4] = c.r[4];
        qv_native();
        bool logic = code.size() == 1 && ((static_cast<uint8_t>(code[0]) < 0x40 && ((code[0] >> 3 & 7) == 1 || (code[0] >> 3 & 7) == 4 || (code[0] >> 3 & 7) == 6)) || code[0] == '\x84' || code[0] == '\x85' || about[1] >= 0);
        uint64_t care = code == "\x0F\xBA" ? 1 : logic ? 0x8C5 : 0x8D5;       // some flags are not defined after some of them
        bool same = d == Decoded::Done && c.rip == 1000 + b.size() && !memcmp(c.r, qv_r, sizeof c.r) && !((c.flags ^ qv_flags) & care) && !memcmp(copy, real, sizeof real) && !memcmp(bus.x, qv_x, sizeof bus.x);
        CHECK(same);
        if (!same) { printf("  "); for (auto x : b) printf("%02x ", x); printf(" result %d flags %llx/%llx\n", static_cast<int>(d), static_cast<unsigned long long>(c.flags), static_cast<unsigned long long>(qv_flags)); if (g_bad > 20) break; }
    }
    // Whatever the guest puts there: it may be refused, but never read past its end.
    for (int i = 0; i < 300000; i++) {
        std::vector<uint8_t> b(rnd() % 16);
        for (auto &x : b) x = static_cast<uint8_t>(rnd());
        DecodeCpu c;
        c.bits = i % 3 == 0 ? 64 : i % 3 == 1 ? 32 : 16;
        struct Nowhere final : DecodeBus {
            void device(uint64_t, int n, bool w, void *d) override { if (!w) memset(d, 0xFF, static_cast<size_t>(n)); }
            bool linear(uint64_t a, int, bool, void *) override { return a & 1; }
            void xmm(int, bool, void *) override {}
        } none;
        decode(b.data(), b.size(), c, 0, none);
    }
    g_checks++;
    munmap(page, 4096);
}
#else
static void instructions() {}
#endif

// ── our own interrupt controllers and timer ─────────────────────────────────

static void chips()
{
    std::mutex m;
    std::vector<IrqChip::Message> got;
    std::atomic<int> olds{0};
    IrqChip c([&](const IrqChip::Message &x) { std::lock_guard g(m); got.push_back(x); }, [&] { olds++; });
    auto count = [&](uint8_t v) { std::lock_guard g(m); return std::count_if(got.begin(), got.end(), [v](auto &x) { return x.vector == v; }); };
    auto reg = [&](uint32_t i, uint32_t v) { c.mmio(IrqChip::kAddress, 4, true, &i); c.mmio(IrqChip::kAddress + 0x10, 4, true, &v); };
    auto read = [&](uint32_t i) { uint32_t v = 0; c.mmio(IrqChip::kAddress, 4, true, &i); c.mmio(IrqChip::kAddress + 0x10, 4, false, &v); return v; };
    auto out = [&](uint16_t p, uint8_t v) { CHECK(c.pio(p, 1, true, &v)); };
    auto in = [&](uint16_t p) { uint8_t v = 0; CHECK(c.pio(p, 1, false, &v)); return v; };
    CHECK((read(1) >> 16 & 0xFF) == 23);
    c.irq(1, true);
    CHECK(got.empty());                                // everything is masked at first
    c.irq(1, false);
    reg(0x10 + 2, 0x21); reg(0x10 + 3, 3u << 24);      // the keyboard, to processor 3
    c.irq(1, true); c.irq(1, true);
    CHECK(count(0x21) == 1 && got[0].target == 3 && !got[0].level && !got[0].logical);         // an edge comes once
    c.irq(1, false); c.irq(1, true);
    CHECK(count(0x21) == 2);
    reg(0x10 + 22, 0x40 | 1 << 15);                    // pin 11, a level
    c.irq(11, true);
    CHECK(count(0x40) == 1);
    c.eoi(0x40);
    CHECK(count(0x40) == 2);                           // still high: again
    c.irq(11, false); c.eoi(0x40);
    CHECK(count(0x40) == 2);
    // The timer as Quin sets it: 100 a second, on pin 2.
    reg(0x10 + 4, 0x20);
    out(0x43, 0x34); out(0x40, 11932 & 0xFF); out(0x40, 11932 >> 8);
    std::this_thread::sleep_for(std::chrono::milliseconds(505));
    auto n = count(0x20);
    CHECK(n >= 45 && n <= 55);
    out(0x43, 0x30);                                   // stopped: one shot that is never given a count
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    n = count(0x20);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(count(0x20) == n);
    // Counter 2 through port 0x61, which is how Quin measures its processor's clock.
    out(0x61, static_cast<uint8_t>((in(0x61) & ~2) | 1));
    out(0x43, 0xB0); out(0x42, 0x9B); out(0x42, 0x2E);         // 10 ms
    auto t = std::chrono::steady_clock::now();
    while (!(in(0x61) & 0x20)) if (std::chrono::steady_clock::now() - t > std::chrono::seconds(1)) break;
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    CHECK(ms > 9 && ms < 14);
    // The old controllers.
    for (int k : {0x20, 0xA0}) { out(static_cast<uint16_t>(k), 0x11); out(static_cast<uint16_t>(k + 1), k == 0x20 ? 0x20 : 0x28); out(static_cast<uint16_t>(k + 1), k == 0x20 ? 4 : 2); out(static_cast<uint16_t>(k + 1), 1); out(static_cast<uint16_t>(k + 1), 0); }
    while (c.take() >= 0) { out(0xA0, 0x20); out(0x20, 0x20); }
    c.irq(12, false); c.irq(1, false);
    c.irq(12, true); c.irq(1, true);
    CHECK(c.waiting() && olds > 0);
    CHECK(c.take() == 0x21);                           // the lower one first
    CHECK(!c.waiting());                               // the other waits until this one is done
    out(0x20, 0x20);
    Archive a;
    c.state(a);
    CHECK(c.take() == 0x2C);
    out(0xA0, 0x20); out(0x20, 0x20);
    CHECK(c.take() < 0);
    Archive b(a.b);
    IrqChip d([](const IrqChip::Message &) {}, [] {});
    d.state(b);
    CHECK(!b.bad && b.ended() && d.waiting() && d.take() == 0x2C);
    Archive cut(a.b.substr(0, a.b.size() / 2));
    d.state(cut);
    CHECK(cut.bad);
    std::mt19937 r(3);
    for (int i = 0; i < 200000; i++) {                 // a guest that writes nonsense
        uint32_t v = r();
        uint16_t ports[] = {0x20, 0x21, 0xA0, 0xA1, 0x40, 0x41, 0x42, 0x43, 0x61, 0x4D0, 0x4D1};
        if (i % 3) d.pio(ports[r() % 11], 1, r() % 2, &v); else d.mmio(IrqChip::kAddress + (r() % 2 ? 0x10 : 0), 4, r() % 4, &v);
        if (i % 7 == 0) d.irq(static_cast<int>(r() % 24), r() % 2);
        if (i % 5 == 0) d.take();
        if (i % 11 == 0) d.eoi(static_cast<uint8_t>(r()));
    }
    // Keys as Windows numbers them.
    for (int k = 1; k < 128; k++) if (int s = scancode(k); s && k != 69) CHECK(keyByScancode(static_cast<unsigned>(s > 0xFF ? (s & 0xFF) | 0x100 : s)) == k);
    CHECK(keyByScancode(0x145) == 69 && keyByScancode(0x45) == 119 && !keyByScancode(0x1FF) && !keyByScancode(0));
}

} // namespace qv

using namespace qv;

int main(int argc, char **argv)
{
#ifdef _WIN32
    const char *own = getenv("QUINVM_TEST_DIR");
    std::string dir = std::string(own ? own : getenv("TEMP")) + "/quinvm-test-" + std::to_string(GetCurrentProcessId());
    for (auto &c : dir) if (c == '\\') c = '/';
    if (qv::mkdir(dir.c_str(), 0700)) { printf("%s cannot be made\n", dir.c_str()); return 1; }
#else
    char t[] = "/tmp/quinvm-test-XXXXXX";
    const char *shm = access("/dev/shm", W_OK) ? nullptr : "/dev/shm/quinvm-test-XXXXXX";
    std::string dir = shm ? shm : t;
    if (!mkdtemp(dir.data())) { perror("mkdtemp"); return 1; }
#endif
    setvbuf(stdout, nullptr, _IONBF, 0);
    g_dir = dir;
    struct { const char *name; void (*run)(); } all[] = {{"keys", keys}, {"instructions", instructions}, {"chips", chips}, {"kernels", kernels}, {"boot rules", bootRules}, {"file systems", fileSystems}, {"qcow2", qcow2},
                                                       {"share", share}, {"sound", sound}, {"machines", machines}, {"link", link}, {"network", network}, {"graphics", graphics}, {"snapshots", snapshots}, {"saved states", states}, {"develop", develop}};
    for (auto &a : all) {
        if (argc > 1 && strcmp(argv[1], a.name)) continue;    // quinvm-test graphics: only that one
        int b = g_bad;
        a.run();
        printf("%-14s %s\n", a.name, g_bad == b ? "ok" : "FAILED");
        fflush(stdout);
    }
    std::error_code gone;
    std::filesystem::remove_all(g_dir, gone);
    printf("%d checks, %d failed\n", g_checks, g_bad);
    return g_bad != 0;
}
