#include "symbols.h"
#include "../pc.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <map>
#include <unistd.h>
#ifndef _WIN32
#include <sys/mman.h>
#endif

namespace qv {

// ── one ELF file ────────────────────────────────────────────────────────────

#ifdef _WIN32
std::shared_ptr<Symbols> Symbols::make(const std::string &elf)
{
    auto s = std::make_shared<Symbols>();
    if (elf.size() < sizeof(Elf64_Ehdr) || !(s->p_ = static_cast<uint8_t *>(newPages(elf.size())))) return nullptr;
    memcpy(const_cast<uint8_t *>(s->p_), elf.data(), elf.size());
    s->n_ = elf.size();
    return s->parse() ? s : nullptr;
}

Symbols::~Symbols() { freePages(const_cast<uint8_t *>(p_), n_); }
std::string Symbols::path() const { return {}; }       // no other program there could do anything with it
#else
std::shared_ptr<Symbols> Symbols::make(const std::string &elf)
{
    auto s = std::make_shared<Symbols>();
    if (elf.size() < sizeof(Elf64_Ehdr) || (s->fd_ = memfd_create("quin-symbols", MFD_CLOEXEC)) < 0) return nullptr;
    for (size_t at = 0; at < elf.size();) {
        ssize_t n = write(s->fd_, elf.data() + at, elf.size() - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return nullptr;
        at += static_cast<size_t>(n);
    }
    void *p = mmap(nullptr, elf.size(), PROT_READ, MAP_SHARED, s->fd_, 0);
    if (p == MAP_FAILED) return nullptr;
    s->p_ = static_cast<const uint8_t *>(p);
    s->n_ = elf.size();
    return s->parse() ? s : nullptr;
}

Symbols::~Symbols()
{
    if (p_) munmap(const_cast<uint8_t *>(p_), n_);
    if (fd_ >= 0) close(fd_);
}

std::string Symbols::path() const { return "/proc/" + std::to_string(getpid()) + "/fd/" + std::to_string(fd_); }
#endif

bool Symbols::parse()
{
    auto in = [&](uint64_t off, uint64_t len) { return off <= n_ && len <= n_ - off; };
    Elf64_Ehdr h;
    memcpy(&h, p_, sizeof h);
    if (memcmp(h.e_ident, ELFMAG, 4) || h.e_ident[EI_CLASS] != ELFCLASS64 || h.e_machine != EM_X86_64) return false;
    fixed_ = h.e_type != ET_DYN;
    for (unsigned i = 0; i < h.e_phnum; i++) {
        Elf64_Phdr p;
        if (h.e_phentsize < sizeof p || !in(h.e_phoff + uint64_t{i} * h.e_phentsize, sizeof p)) break;
        memcpy(&p, p_ + h.e_phoff + uint64_t{i} * h.e_phentsize, sizeof p);
        if (p.p_type == PT_LOAD && p.p_flags & PF_X && in(p.p_offset, p.p_filesz)) code_.push_back({p.p_vaddr, p.p_filesz, p.p_offset});
    }
    auto section = [&](unsigned i, Elf64_Shdr &s) {
        uint64_t at = h.e_shoff + uint64_t{i} * h.e_shentsize;
        if (h.e_shentsize < sizeof s || i >= h.e_shnum || !in(at, sizeof s)) return false;
        memcpy(&s, p_ + at, sizeof s);
        return s.sh_type != SHT_NOBITS && in(s.sh_offset, s.sh_size);
    };
    for (unsigned i = 0; i < h.e_shnum; i++) {
        Elf64_Shdr s, t;
        if (!section(i, s) || s.sh_type != SHT_SYMTAB || !section(s.sh_link, t) || !t.sh_size || p_[t.sh_offset + t.sh_size - 1]) continue;
        for (uint64_t k = 0; k + sizeof(Elf64_Sym) <= s.sh_size; k += sizeof(Elf64_Sym)) {
            Elf64_Sym y;
            memcpy(&y, p_ + s.sh_offset + k, sizeof y);
            int type = ELF64_ST_TYPE(y.st_info);       // assembly code often has no type
            if ((type != STT_FUNC && type != STT_NOTYPE) || y.st_shndx == SHN_UNDEF || !y.st_name || y.st_name >= t.sh_size || !code(y.st_value)) continue;
            fns_.push_back({y.st_value, y.st_size, reinterpret_cast<const char *>(p_ + t.sh_offset + y.st_name)});
        }
    }
    std::stable_sort(fns_.begin(), fns_.end(), [](auto &a, auto &b) { return a.at != b.at ? a.at < b.at : a.size < b.size; });
    return !code_.empty();
}

bool Symbols::code(uint64_t a) const
{
    for (auto &r : code_) if (a >= r.at && a - r.at < r.size) return true;
    return false;
}

bool Symbols::isIn(const GuestMemory &mem) const
{
    int same = 0, all = 0;                             // a few pages may have been changed since: breakpoints, for one
    for (auto &r : code_)
        for (uint64_t o = 0, step = std::max<uint64_t>(r.size / 64 & ~4095ull, 4096); o + 4096 <= r.size; o += step, all++)
            if (auto *g = mem.at(r.at + o, 4096)) same += !memcmp(g, p_ + r.offset + o, 4096);
    return all && same * 10 >= all * 9;
}

// Asks addr2line, which knows the line tables. Empty when it is not installed or has nothing to say.
static std::vector<std::pair<std::string, std::string>> askLines(const std::string &elf, uint64_t a)
{
    char hex[32], b[4096];
    snprintf(hex, sizeof hex, "0x%llx", static_cast<unsigned long long>(a));
    Process p;
    std::string out, err;
    if (elf.empty() || !p.start({.args = {"addr2line", "-f", "-i", "-C", "-e", elf, hex}, .with = true, .output = Process::How::Heard, .errors = Process::How::Nowhere, .seconds = 0, .environment = {}}, err)) return {};
    for (int64_t n; (n = p.hear(b, sizeof b, true)) > 0;) out.append(b, static_cast<size_t>(n));
    p.wait();
    std::vector<std::pair<std::string, std::string>> r;
    for (size_t i = 0; i < out.size();) {
        size_t e = out.find('\n', i), f = e == std::string::npos ? e : out.find('\n', e + 1);
        if (f == std::string::npos) break;
        r.emplace_back(out.substr(i, e - i), out.substr(e + 1, f - e - 1));
        i = f + 1;
    }
    return r;
}

// The path as one knows it from Quin's folder, not from where on this PC that is.
static std::string shortPath(std::string f)
{
    if (size_t i = f.find(" (discriminator"); i != std::string::npos) f.resize(i);
    if (size_t i = f.rfind("//"); i != std::string::npos) f.erase(0, i + 1);           // the assembler names its folder twice
    size_t at = std::string::npos;
    for (const char *top : {"/kernel/", "/drivers/", "/gui/", "/apps/", "/userspace/", "/third_party/", "/packages/"}) at = std::min(at, f.find(top));
    return at == std::string::npos ? f : f.substr(at + 1);
}

std::vector<std::string> Symbols::where(uint64_t a, bool call) const
{
    uint64_t look = call && a ? a - 1 : a;
    if (!code(look)) return {};
    std::vector<std::string> r;
    for (auto &[fn, line] : askLines(path(), look)) {
        size_t c = line.rfind(':');
        if (fn == "??" || line.rfind("??", 0) == 0 || c == std::string::npos || line[c + 1] == '?' || line[c + 1] == '0') break;
        r.push_back(fn + " at " + shortPath(line));
    }
    if (!r.empty()) return r;
    auto i = std::upper_bound(fns_.begin(), fns_.end(), look, [](uint64_t v, auto &f) { return v < f.at; });
    if (i == fns_.begin()) return {};
    --i;
    if (i->size && look - i->at >= i->size) return {};  // between two functions
    char b[32];
    snprintf(b, sizeof b, "+0x%llx", static_cast<unsigned long long>(a - i->at));
    return {i->name + std::string(b)};
}

// ── finding the right file ──────────────────────────────────────────────────

static std::shared_ptr<Symbols> readElf(Disk &d, const FileMap &f)
{
    constexpr uint64_t kMost = 256ull << 20;
    if (f.size < sizeof(Elf64_Ehdr) || f.size > kMost) return nullptr;
    std::string s(f.size, 0);
    return f.read(d, s.data()) ? nullptr : Symbols::make(s);
}

std::shared_ptr<Symbols> findKernel(const BootSource &s, const GuestMemory &mem)
{
    std::string err;
    auto fits = [&](std::shared_ptr<Symbols> k) { return k && k->isIn(mem) ? k : nullptr; };
    if (!s.kernelFile.empty())
        if (auto d = Disk::open(s.kernelFile, false, err))
            if (auto k = fits(readElf(*d, {d->size(), {{0, d->size()}}}))) return k;
    if (s.iso)
        if (auto f = IsoReader(*s.iso).find("/boot/quin_kernel.elf"))
            if (auto k = fits(readElf(*s.iso, *f))) return k;
    if (s.system) {
        Ext2Reader fs(*s.system);
        if (fs.open())
            for (const char *slot : {"a", "b", "c"})
                if (auto f = fs.find(std::string("/boot/quin/") + slot + "/kernel.elf"))
                    if (auto k = fits(readElf(*s.system, *f))) return k;
    }
    return nullptr;
}

std::shared_ptr<Symbols> findProgram(Disk &system, const std::string &name)
{
    if (name.empty() || name.find('/') != std::string::npos || name[0] == '.') return nullptr;
    Ext2Reader fs(system);
    if (!fs.open()) return nullptr;
    for (const char *dir : {"/bin/", "/home/user/", "/home/user/Downloads/"})
        for (const char *end : {".elf", ""})
            if (auto f = fs.find(dir + name + end))
                if (auto s = readElf(system, *f); s && s->fixed()) return s;
    return nullptr;
}

// ── the log ─────────────────────────────────────────────────────────────────

CrashLines::CrashLines(std::function<void(const std::string &)> say, Kernel k, Program p) : say_(std::move(say)), kernel_(std::move(k)), program_(std::move(p))
{
    thread_ = std::thread([this] { work(); });
}

CrashLines::~CrashLines()
{
    { std::lock_guard g(m_); quit_ = true; }
    cv_.notify_all();
    thread_.join();
}

// The forms Quin's kernel writes (idt.c, kpanic.c, vmm.c, pmm.c). stackLines: how many bare numbers of a stack are still to come.
bool CrashLines::read(const std::string &l, int &stackLines, Found &f)
{
    f = {};
    auto number = [&](size_t at, uint64_t &v) {
        while (at < l.size() && (l[at] == ' ' || l[at] == ':' || l[at] == '=')) at++;
        if (l.compare(at, 2, "0x") == 0) at += 2;
        size_t e = at;
        while (e < l.size() && isxdigit(static_cast<unsigned char>(l[e]))) e++;
        if (e == at || e - at > 16) return std::string::npos;
        v = strtoull(l.substr(at, e - at).c_str(), nullptr, 16);
        return e;
    };
    uint64_t v = 0;
    if (stackLines > 0) {
        size_t e = l.size();
        while (e && isspace(static_cast<unsigned char>(l[e - 1]))) e--;
        if (e && number(0, v) == e) { stackLines--; f.at.push_back({v, true}); return true; }
        stackLines = 0;
    }
    if (l.find("Stack Trace (from RSP)") != std::string::npos) { stackLines = 8; return false; }
    if (size_t t = l.find("thread='"); t != std::string::npos) f.name = l.substr(t + 8, l.find('\'', t + 8) - t - 8);
    f.program = l.find("[FAULT]") != std::string::npos || l.find("[PF] bt:") != std::string::npos || l.find("user fault") != std::string::npos;
    for (const char *list : {"Trace  :", "[FAULT] stack:", "[PF] bt:"})
        if (size_t at = l.find(list); at != std::string::npos) {
            at += strlen(list);
            f.calls = list[1] == 'P';
            for (int i = 0; i < 16 && (at = number(at, v)) != std::string::npos; i++) f.at.push_back({v, true});
            return !f.at.empty();
        }
    for (const char *one : {"rip=", "RIP=", "RIP:", "RIP    :"})
        if (size_t at = l.find(one); at != std::string::npos && number(at + strlen(one), v) != std::string::npos) { f.at.push_back({v, false}); return true; }
    if (size_t at = l.find("caller=0x"); at != std::string::npos && number(at + 7, v) != std::string::npos) { f.at.push_back({v, true}); return true; }
    return false;
}

void CrashLines::line(const char *s, size_t n)
{
    std::lock_guard g(m_);
    Found f;
    if (!read(std::string(s, std::min<size_t>(n, 1024)), stackLines_, f) || todo_.size() >= 64) return;
    todo_.push_back(std::move(f));
    cv_.notify_all();
}

void CrashLines::work()
{
    using Clock = std::chrono::steady_clock;
    std::map<std::pair<std::string, uint64_t>, Clock::time_point> said;        // the kernel gives most addresses twice
    std::string last;                                  // the program the stack lines belong to
    int budget = 60;                                   // a kernel that faults all the time must not fill the disk
    auto since = Clock::now();
    std::unique_lock g(m_);
    for (;;) {
        cv_.wait(g, [this] { return quit_ || !todo_.empty(); });
        if (todo_.empty()) return;                     // what is left is still said when the machine ends
        Found f = std::move(todo_.front());
        todo_.pop_front();
        g.unlock();
        auto now = Clock::now();
        if (now - since > std::chrono::seconds(10)) { since = now; budget = 60; }
        std::shared_ptr<Symbols> kernel = kernel_(), program;
        if (f.program && !f.name.empty()) last = f.name;
        for (auto &[a, stack] : f.at) {
            bool inKernel = kernel && kernel->code(a);
            std::string who = inKernel ? "" : f.program ? last : f.name;
            if (!inKernel && !program && !who.empty()) program = program_(who);
            Symbols *s = inKernel ? kernel.get() : program.get();
            if (!s || budget <= 0) continue;
            auto &t = said[{who, a}];
            if (now - t < std::chrono::seconds(3)) { t = now; continue; }
            t = now;
            bool first = true;
            for (auto &w : s->where(a, stack)) {
                say_((stack ? f.calls ? "  called by " : "  on the stack: " : first ? "crash in " : "  built into ") + (who.empty() ? "" : who + ": ") + w);
                budget--;
                first = false;
            }
        }
        if (said.size() > 1000) said.clear();
        g.lock();
    }
}

} // namespace qv
