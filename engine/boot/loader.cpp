#include "loader.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <memory>

namespace qv {
namespace {

constexpr uint64_t kModuleAt = 0x2400000;              // above the kernel, its .bss and the page bitmap it puts behind it
constexpr uint32_t kMagic = 0x36D76289;

class Tags {
public:
    explicit Tags(uint8_t *p, size_t cap) : p_(p), cap_(cap) { memset(p, 0, cap); }
    void add(uint32_t type, const std::vector<uint8_t> &body)
    {
        size_t n = 8 + body.size();
        if (at_ + n + 8 > cap_) { ok_ = false; return; }
        put(at_, type);
        put(at_ + 4, static_cast<uint32_t>(n));
        if (!body.empty()) memcpy(p_ + at_ + 8, body.data(), body.size());
        at_ = (at_ + n + 7) & ~size_t{7};
    }
    bool finish() { add(0, {}); put(0, static_cast<uint32_t>(at_)); return ok_; }
private:
    void put(size_t o, uint32_t v) { memcpy(p_ + o, &v, 4); }
    uint8_t *p_;
    size_t cap_, at_ = 8;
    bool ok_ = true;
};

template <class T> void push(std::vector<uint8_t> &b, T v)
{
    auto *p = reinterpret_cast<uint8_t *>(&v);
    b.insert(b.end(), p, p + sizeof v);
}

void pushText(std::vector<uint8_t> &b, const std::string &s) { b.insert(b.end(), s.begin(), s.end()); b.push_back(0); }

uint64_t number(const std::map<std::string, std::string> &m, const char *k)
{
    auto i = m.find(k);
    return i == m.end() ? 0 : strtoull(i->second.c_str(), nullptr, 10);
}

bool loadElf(Disk &d, const FileMap &f, GuestMemory &mem, uint32_t &entry, uint64_t &end, std::string &err)
{
    std::vector<uint8_t> k(f.size);
    if (f.size < sizeof(Elf64_Ehdr) || f.size > (256u << 20) || f.read(d, k.data())) { err = "The kernel cannot be read"; return false; }
    Elf64_Ehdr h;
    memcpy(&h, k.data(), sizeof h);
    if (memcmp(h.e_ident, ELFMAG, 4) || h.e_ident[EI_CLASS] != ELFCLASS64 || h.e_machine != EM_X86_64 ||
        h.e_phentsize != sizeof(Elf64_Phdr) || h.e_phoff > k.size() || h.e_phnum * sizeof(Elf64_Phdr) > k.size() - h.e_phoff) {
        err = "The kernel is not a 64-bit x86 program";
        return false;
    }
    end = 0;
    for (int i = 0; i < h.e_phnum; i++) {
        Elf64_Phdr p;
        memcpy(&p, k.data() + h.e_phoff + static_cast<size_t>(i) * sizeof p, sizeof p);
        if (p.p_type != PT_LOAD || !p.p_memsz) continue;
        void *to = p.p_paddr >= 0x100000 && p.p_paddr < kModuleAt ? mem.at(p.p_paddr, p.p_memsz) : nullptr;
        if (!to || p.p_filesz > p.p_memsz || p.p_offset > k.size() || p.p_filesz > k.size() - p.p_offset ||
            p.p_paddr + p.p_memsz > kModuleAt) {
            err = "The kernel is damaged or too large";
            return false;
        }
        memcpy(to, k.data() + p.p_offset, p.p_filesz);
        memset(static_cast<uint8_t *>(to) + p.p_filesz, 0, p.p_memsz - p.p_filesz);
        end = std::max(end, p.p_paddr + p.p_memsz);
    }
    if (!end || h.e_entry < 0x100000 || h.e_entry >= end) { err = "The kernel has no entry point"; return false; }
    entry = static_cast<uint32_t>(h.e_entry);
    return true;
}

} // namespace

std::map<std::string, std::string> parseGrubenv(const std::string &text)
{
    std::map<std::string, std::string> m;
    for (size_t i = 0; i < text.size();) {
        size_t e = std::min(text.find('\n', i), text.size());
        std::string line = text.substr(i, e - i);
        size_t eq = line.find('=');
        if (!line.empty() && line[0] != '#' && eq != std::string::npos) m[line.substr(0, eq)] = line.substr(eq + 1);
        i = e + 1;
    }
    return m;
}

// The file keeps its size (1024 bytes, padded with '#'), so it can be written back in place.
bool setGrubenv(std::string &text, const std::string &key, const std::string &value)
{
    size_t size = text.size(), at = text.rfind(key + "=", 0) == 0 ? 0 : text.find("\n" + key + "=");
    if (at == std::string::npos) return false;
    if (text[at] == '\n') at++;
    size_t e = text.find('\n', at);
    if (e == std::string::npos) return false;
    text.replace(at, e - at, key + "=" + value);
    if (text.size() < size) text.append(size - text.size(), '#');
    while (text.size() > size) {
        if (text.back() != '#') return false;
        text.pop_back();
    }
    return true;
}

bool putNumber(std::string &json, const std::string &key, uint32_t value)
{
    size_t at = json.find("\"" + key + "\":");
    if (at == std::string::npos) return false;
    at += key.size() + 3;
    size_t e = at;
    while (e < json.size() && json[e] == ' ') e++;
    size_t digits = e;
    while (e < json.size() && json[e] >= '0' && json[e] <= '9') e++;
    std::string v = std::to_string(value);
    if (e == digits || v.size() > e - at) return false;                // a number of one digit more takes the space before it
    json.replace(at, e - at, std::string(e - at - v.size(), ' ') + v);
    return true;
}

bool setQuinScreen(Disk &system, uint32_t width, uint32_t height)
{
    Ext2Reader fs(system);
    if (!fs.open() || fs.label() != "QUINOS_DISK") return false;
    auto f = fs.find("/etc/settings.json");
    if (!f || !f->size || f->size > 65536) return false;
    std::string old = f->text(system, 65536), text = old;
    if (old.size() != f->size || old[0] != '{' || !putNumber(text, "res_w", width) || !putNumber(text, "res_h", height)) return false;
    if (text == old) return true;
    size_t at = 0;
    for (auto &p : f->pieces) {
        size_t n = std::min<size_t>(p.len, text.size() - at);
        if (text.compare(at, n, old, at, n) && (p.disk == FileMap::kHole || system.writeBuf(p.disk, text.data() + at, n))) return false;
        at += n;
    }
    return !system.flush();
}

bool quinScreen(Disk &system, uint32_t &width, uint32_t &height)
{
    Ext2Reader fs(system);
    auto f = fs.open() ? fs.find("/etc/settings.json") : std::nullopt;
    std::string t = f ? f->text(system, 65536) : "";
    size_t a = t.find("\"res_w\":"), b = t.find("\"res_h\":");
    if (a == std::string::npos || b == std::string::npos) return false;
    width = static_cast<uint32_t>(strtoul(t.c_str() + a + 8, nullptr, 10));
    height = static_cast<uint32_t>(strtoul(t.c_str() + b + 8, nullptr, 10));
    return width >= 640 && height >= 480 && width <= 4096 && height <= 2160;
}

std::vector<BootPlan> chooseBoot(const BootSource &s, std::string &err)
{
    std::vector<BootPlan> plans;
    std::optional<FileMap> discKernel, discInitrd;
    uint64_t discBuild = 0;
    if (s.iso) {
        IsoReader iso(*s.iso);
        discKernel = iso.find("/boot/quin_kernel.elf");
        discInitrd = iso.find("/boot/initrd.tar");
        if (auto cfg = iso.find("/boot/grub/grub.cfg")) {
            std::string t = cfg->text(*s.iso);
            if (auto p = t.find("set disc_build="); p != std::string::npos) discBuild = strtoull(t.c_str() + p + 15, nullptr, 10);
        }
    }
    if (s.system && s.pick != BootSource::Pick::Disc) {
        Ext2Reader fs(*s.system);
        std::optional<FileMap> envFile;
        if (fs.open() && fs.label() == "QUINOS_DISK") envFile = fs.find("/boot/quin/grubenv");
        if (envFile) {
            std::string text = envFile->text(*s.system, 65536);
            auto env = parseGrubenv(text);
            auto slot = [&](const std::string &name, const char *args) {
                if (name != "a" && name != "b" && name != "c") return;
                auto k = fs.find("/boot/quin/" + name + "/kernel.elf"), i = fs.find("/boot/quin/" + name + "/initrd.tar");
                if (!k || !i || k->size < 64) return;
                plans.push_back({"the installed update (slot " + name + ")", args, *k, *i, s.system});
            };
            if (s.pick == BootSource::Pick::Previous) {
                slot(env["q_prev"], "");
            } else {
                uint64_t tries = number(env, "q_tries");
                if (!env["q_try"].empty() && tries > 0 && number(env, "q_try_build") > discBuild) {
                    // Counted down before the attempt: a version that cannot start runs out of them.
                    bool counted = envFile->pieces.size() == 1 && envFile->pieces[0].disk != FileMap::kHole &&
                                   setGrubenv(text, "q_tries", tries > 1 ? "1" : "0") &&
                                   !s.system->writeBuf(envFile->pieces[0].disk, text.data(), text.size()) && !s.system->flush();
                    if (counted) slot(env["q_try"], "quin.trial");
                }
                if (number(env, "q_build") > discBuild) slot(env["q_slot"], "");
            }
        }
    }
    if (discKernel && discInitrd) plans.push_back({"the disc (build " + std::to_string(discBuild) + ")", "", *discKernel, *discInitrd, s.iso});
    if (plans.empty()) err = s.iso ? "The Quin disc has no kernel on it" : "There is no Quin to start: choose a Quin disc (quin.iso)";
    return plans;
}

namespace {

bool loadFiles(const BootPlan &plan, Disk &kernelDisk, Disk &initrdDisk, GuestMemory &mem, uint32_t &eip, uint64_t &infoAt, std::string &err)
{
    uint64_t kernelEnd = 0;
    if (!loadElf(kernelDisk, plan.kernel, mem, eip, kernelEnd, err)) return false;
    uint64_t top = mem.highSize() ? GuestMemory::kHighBase + mem.highSize() : mem.lowSize();
    if (kernelEnd + top / 32768 + 8192 > kModuleAt) { err = "This much memory is more than Quin can count"; return false; }
    // Quin's first page tables cover 1 GB, and what it is handed here must lie inside.
    infoAt = (kModuleAt + plan.initrd.size + 4095) & ~4095ull;
    void *module = plan.initrd.size < 0x40000000 && infoAt + 65536 < 0x40000000 ? mem.at(kModuleAt, plan.initrd.size) : nullptr;
    if (!module || !mem.at(infoAt, 65536)) { err = "Quin needs more memory than this machine has"; return false; }
    if (plan.initrd.read(initrdDisk, module)) { err = "The start files (initrd) cannot be read"; return false; }
    return true;
}

} // namespace

bool loadQuin(const BootSource &s, const BootScreen &screen, int cpus, GuestMemory &mem, EntryPoint &entry, std::string &err)
{
    std::unique_ptr<Disk> kd, id;
    std::vector<BootPlan> plans;
    if (!s.kernelFile.empty()) {
        if (!(kd = Disk::open(s.kernelFile, false, err)) || !(id = Disk::open(s.initrdFile, false, err))) return false;
        plans.push_back({s.kernelFile, "", {kd->size(), {{0, kd->size()}}}, {id->size(), {{0, id->size()}}}, nullptr});
    } else {
        plans = chooseBoot(s, err);
    }
    uint64_t infoAt = 0;
    const BootPlan *chosen = nullptr;
    for (auto &p : plans)
        if (loadFiles(p, p.from ? *p.from : *kd, p.from ? *p.from : *id, mem, entry.eip, infoAt, err)) { chosen = &p; break; }
    if (!chosen) return false;
    const BootPlan &plan = *chosen;
    err.clear();
    auto *info = static_cast<uint8_t *>(mem.at(infoAt, 65536));

    uint32_t rsdp = buildAcpi(mem, cpus);
    Tags t(info, 65536);
    std::vector<uint8_t> b;
    pushText(b, plan.cmdline);
    t.add(1, b);
    b.clear();
    pushText(b, "QuinVM");
    t.add(2, b);
    b.clear();
    push(b, static_cast<uint32_t>(kModuleAt));
    push(b, static_cast<uint32_t>(kModuleAt + plan.initrd.size));
    pushText(b, "/initrd");
    t.add(3, b);
    b.clear();
    push(b, uint32_t{24});
    push(b, uint32_t{0});
    auto region = [&](uint64_t at, uint64_t len, uint32_t type) { push(b, at); push(b, len); push(b, type); push(b, uint32_t{0}); };
    region(0, 0x9F000, 1);
    region(0x9F000, 0x61000, 2);
    region(0x100000, mem.lowSize() - 0x100000, 1);
    region(0xFEC00000, 0x01400000, 2);
    if (mem.highSize()) region(GuestMemory::kHighBase, mem.highSize(), 1);
    t.add(6, b);
    b.clear();
    push(b, screen.address);
    push(b, screen.width * 4);
    push(b, screen.width);
    push(b, screen.height);
    for (uint8_t v : {32, 1, 0, 0, 16, 8, 8, 8, 0, 8}) push(b, v);       // 32-bit colour, 0xRRGGBB
    t.add(8, b);
    b.assign(static_cast<uint8_t *>(mem.at(rsdp, 20)), static_cast<uint8_t *>(mem.at(rsdp, 20)) + 20);
    t.add(14, b);
    if (!t.finish()) { err = "The boot information does not fit"; return false; }

    entry.eax = kMagic;
    entry.ebx = static_cast<uint32_t>(infoAt);
    entry.what = plan.what;
    return true;
}

// ── ACPI ────────────────────────────────────────────────────────────────────

uint32_t buildAcpi(GuestMemory &mem, int cpus)
{
    constexpr uint32_t kBase = 0xF0000;                // the BIOS area, where a PC keeps them
    auto *base = static_cast<uint8_t *>(mem.at(kBase, 0x10000));
    memset(base, 0, 0x10000);
    uint32_t at = 0x100;
    auto sum = [](std::vector<uint8_t> &t, size_t field) {
        uint8_t s = 0;
        t[field] = 0;
        for (uint8_t v : t) s = static_cast<uint8_t>(s + v);
        t[field] = static_cast<uint8_t>(-s);
    };
    auto table = [&](const char *sig, uint8_t rev, const std::vector<uint8_t> &body) {
        std::vector<uint8_t> t(sig, sig + 4);
        push(t, static_cast<uint32_t>(36 + body.size()));
        t.push_back(rev);
        t.push_back(0);
        const char *names = "QUINVMQUINVM  ";          // maker (6) and table (8)
        t.insert(t.end(), names, names + 14);
        push(t, uint32_t{1});
        t.insert(t.end(), {'Q', 'N', 'V', 'M'});
        push(t, uint32_t{1});
        t.insert(t.end(), body.begin(), body.end());
        sum(t, 9);
        uint32_t where = at;
        memcpy(base + where, t.data(), t.size());
        at = static_cast<uint32_t>((at + t.size() + 15) & ~size_t{15});
        return kBase + where;
    };
    // Name (\_S5_, Package (4) {0, 0, 0, 0}): the value that switches the machine off
    uint32_t dsdt = table("DSDT", 1, {0x08, '_', 'S', '5', '_', 0x12, 0x06, 0x04, 0x00, 0x00, 0x00, 0x00});
    std::vector<uint8_t> f(116 - 36);
    auto put32 = [&](size_t o, uint32_t v) { memcpy(&f[o - 36], &v, 4); };
    put32(40, dsdt);
    f[46 - 36] = 9;                                    // SCI interrupt
    put32(56, 0x600);                                  // PM1a events, PM1a control
    put32(64, kPm1aControl);
    f[88 - 36] = 4;
    f[89 - 36] = 2;
    put32(112, 1u << 0 | 1u << 4 | 1u << 5);
    uint32_t fadt = table("FACP", 1, f);

    std::vector<uint8_t> m;
    push(m, uint32_t{0xFEE00000});
    push(m, uint32_t{1});                              // there are 8259 controllers too
    for (int i = 0; i < cpus; i++) {
        m.insert(m.end(), {0, 8, static_cast<uint8_t>(i), static_cast<uint8_t>(i)});
        push(m, uint32_t{1});
    }
    m.insert(m.end(), {1, 12, 0, 0});
    push(m, uint32_t{0xFEC00000});
    push(m, uint32_t{0});
    m.insert(m.end(), {2, 10, 0, 0});                  // the timer, IRQ 0, arrives on pin 2
    push(m, uint32_t{2});
    push(m, uint16_t{0});
    uint32_t madt = table("APIC", 1, m);

    std::vector<uint8_t> list;
    push(list, fadt);
    push(list, madt);
    uint32_t rsdt = table("RSDT", 1, list);

    std::vector<uint8_t> r;
    for (char c : std::string("RSD PTR ")) r.push_back(static_cast<uint8_t>(c));
    r.push_back(0);
    for (char c : std::string("QUINVM")) r.push_back(static_cast<uint8_t>(c));
    r.push_back(0);
    push(r, rsdt);
    sum(r, 8);
    memcpy(base, r.data(), r.size());
    return kBase;
}

} // namespace qv
