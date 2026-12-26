#include "sound.h"
#include "wait.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <tuple>

namespace qv {
namespace {

// Takes as long as real sound would, by the PC's clock.
class Clock {
public:
    void wait(size_t frames, uint32_t rate)
    {
        int64_t t = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (next_ < t - 100000000) next_ = t;          // the first time, or after a long rest
        next_ += static_cast<int64_t>(frames) * 1000000000 / rate;
        nap_.sleep(next_ - t);
    }
private:
    int64_t next_ = 0;
    PreciseWait nap_;
};

class SilentStream final : public SoundStream {
public:
    explicit SilentStream(uint32_t rate) : rate_(rate) {}
    bool write(const int16_t *, size_t n) override { clock_.wait(n, rate_); return true; }
    bool read(int16_t *f, size_t n) override { memset(f, 0, n * 4); clock_.wait(n, rate_); return true; }
private:
    uint32_t rate_;
    Clock clock_;
};

class Silent final : public SoundSystem {
public:
    std::unique_ptr<SoundStream> open(const std::string &, bool, uint32_t rate) override { return std::make_unique<SilentStream>(rate); }
};

// ── files ───────────────────────────────────────────────────────────────────

class FileStream final : public SoundStream {
public:
    FileStream(FILE *f, bool in, uint32_t rate) : f_(f), in_(in), rate_(rate)
    {
        fseek(f_, 0, SEEK_END);
        if (!in_ && ftell(f_) < 44) header();
    }
    ~FileStream() override { if (!in_) header(); fclose(f_); }
    bool write(const int16_t *s, size_t n) override
    {
        clock_.wait(n, rate_);
        fseek(f_, 0, SEEK_END);
        return fwrite(s, 4, n, f_) == n;
    }
    bool read(int16_t *s, size_t n) override
    {
        clock_.wait(n, rate_);
        for (size_t got = 0; got < n;) {
            size_t k = fread(s + got * 2, 4, n - got, f_);
            if (!k && fseek(f_, 44, SEEK_SET)) return false;
            if (!k && (k = fread(s + got * 2, 4, n - got, f_)) == 0) return false;
            got += k;
        }
        return true;
    }
private:
    void header()
    {
        fseek(f_, 0, SEEK_END);
        int64_t end = std::max<int64_t>(ftell(f_), 44);
        struct { char riff[4]; uint32_t size; char wave[8]; uint32_t sixteen; uint16_t pcm, channels; uint32_t rate, bytes; uint16_t frame, bits; char data[4]; uint32_t length; } h{
            {'R', 'I', 'F', 'F'}, static_cast<uint32_t>(end - 8), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '}, 16, 1, 2, rate_, rate_ * 4, 4, 16, {'d', 'a', 't', 'a'}, static_cast<uint32_t>(end - 44)};
        fseek(f_, 0, SEEK_SET);
        fwrite(&h, sizeof h, 1, f_);
        fflush(f_);
    }
    FILE *f_;
    bool in_;
    uint32_t rate_;
    Clock clock_;
};

class Files final : public SoundSystem {
public:
    Files(std::string out, std::string in) : out_(std::move(out)), in_(std::move(in)) { if (!out_.empty()) remove(out_.c_str()); }
    std::unique_ptr<SoundStream> open(const std::string &, bool mic, uint32_t rate) override
    {
        const std::string &p = mic ? in_ : out_;
        FILE *f = p.empty() ? nullptr : fopen(p.c_str(), mic ? "rb" : "rb+");
        if (!f && !mic && !p.empty()) f = fopen(p.c_str(), "wb+");
        if (!f) return std::make_unique<SilentStream>(rate);
        if (mic) fseek(f, 44, SEEK_SET);
        return std::make_unique<FileStream>(f, mic, rate);
    }
private:
    std::string out_, in_;
};

} // namespace

std::string deviceName(const std::string &s)
{
    std::string r;
    for (char c : s) {
        bool space = static_cast<unsigned char>(c) <= ' ' || c == '|' || c == '"' || c == '\\';
        if (!space) r += c;
        else if (!r.empty() && r.back() != ' ') r += ' ';
    }
    if (r.size() > 60) { r.resize(60); while (!r.empty() && (r.back() & 0xC0) == 0x80) r.pop_back(); if (!r.empty() && (r.back() & 0x80)) r.pop_back(); }
    while (!r.empty() && r.back() == ' ') r.pop_back();
    return r;
}

std::vector<SoundDevice> bestFirst(std::vector<SoundDevice> v)
{
    auto rank = [](const SoundDevice &d) { return std::make_tuple(d.name.find("(monitor)") != std::string::npos, d.name.rfind("Built-in", 0) == 0, d.name); };
    std::sort(v.begin(), v.end(), [&](auto &a, auto &b) { return rank(a) < rank(b); });
    std::map<std::string, int> seen;                   // two of the same model: tell them apart
    for (auto &d : v) if (int n = ++seen[d.name]; n > 1) d.name += " " + std::to_string(n);
    return v;
}

std::unique_ptr<SoundSystem> SoundSystem::silent() { return std::make_unique<Silent>(); }
std::unique_ptr<SoundSystem> SoundSystem::files(const std::string &out, const std::string &in) { return std::make_unique<Files>(out, in); }

} // namespace qv
