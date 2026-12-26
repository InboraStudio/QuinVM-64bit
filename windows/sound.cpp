// sound.cpp -- the PC's sound, through WASAPI in shared mode. Windows turns the rate into the device's own.
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include "../engine/sound.h"
#include <algorithm>
#include <cstring>
#include <mutex>

namespace qv {
namespace {

template <class T> class Com {                         // one reference
public:
    Com() = default;
    Com(const Com &) = delete;
    ~Com() { if (p_) p_->Release(); }
    T *operator->() const { return p_; }
    T *get() const { return p_; }
    T **to() { return &p_; }
    void **any() { return reinterpret_cast<void **>(&p_); }
    explicit operator bool() const { return p_; }
private:
    T *p_ = nullptr;
};

// COM is on for as long as the program runs, for every thread that does not ask for something else.
void com() { static std::once_flag once; std::call_once(once, [] { CO_MTA_USAGE_COOKIE c; CoIncrementMTAUsage(&c); }); }
bool enumerator(Com<IMMDeviceEnumerator> &e) { com(); return SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), e.any())); }

class WasapiStream final : public SoundStream {
public:
    ~WasapiStream() override { if (client_) client_->Stop(); if (ready_) CloseHandle(ready_); }

    bool start(IMMDevice *d, bool mic, uint32_t rate)
    {
        WAVEFORMATEX f{WAVE_FORMAT_PCM, 2, rate, rate * 4, 4, 16, 0};
        ready_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (FAILED(d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client_.any()))) return false;
        DWORD how = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        if (FAILED(client_->Initialize(AUDCLNT_SHAREMODE_SHARED, how, mic ? 1000000 : 400000, 0, &f, nullptr)) || FAILED(client_->SetEventHandle(ready_)) ||
            FAILED(client_->GetBufferSize(&size_))) return false;
        atMost_ = std::min(size_, std::max(rate * 30 / 1000, size_ / 2));      // more would be heard as delay
        if (FAILED(mic ? client_->GetService(__uuidof(IAudioCaptureClient), in_.any()) : client_->GetService(__uuidof(IAudioRenderClient), out_.any()))) return false;
        return !mic || SUCCEEDED(client_->Start());
    }

    bool write(const int16_t *f, size_t n) override
    {
        for (int quiet = 0; n;) {
            UINT32 waiting;
            if (!out_ || FAILED(client_->GetCurrentPadding(&waiting))) return false;           // unplugged
            auto k = static_cast<UINT32>(std::min<size_t>(n, atMost_ - std::min(waiting, atMost_)));
            if (!k) {
                if (!playing_ && !play()) return false;
                if (WaitForSingleObject(ready_, 200) == WAIT_TIMEOUT && ++quiet > 10) return false;
                continue;
            }
            BYTE *to;
            if (FAILED(out_->GetBuffer(k, &to))) return false;
            memcpy(to, f, k * size_t{4});
            if (FAILED(out_->ReleaseBuffer(k, 0))) return false;
            f += k * 2;
            n -= k;
            quiet = 0;
            if (!playing_ && waiting + k >= atMost_ / 2 && !play()) return false;
        }
        return true;
    }

    bool read(int16_t *f, size_t n) override
    {
        for (int quiet = 0; n;) {
            if (at_ < had_.size()) {
                size_t k = std::min(n, (had_.size() - at_) / 2);
                memcpy(f, &had_[at_], k * 4);
                f += k * 2;
                n -= k;
                at_ += k * 2;
                continue;
            }
            BYTE *from;
            UINT32 k = 0;
            DWORD flags = 0;
            HRESULT r = in_ ? in_->GetBuffer(&from, &k, &flags, nullptr, nullptr) : E_FAIL;
            if (FAILED(r)) return false;
            if (r == AUDCLNT_S_BUFFER_EMPTY || !k) {
                if (WaitForSingleObject(ready_, 200) == WAIT_TIMEOUT && ++quiet > 10) return false;
                continue;
            }
            auto *s = reinterpret_cast<int16_t *>(from);
            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) had_.assign(k * size_t{2}, 0);
            else had_.assign(s, s + k * size_t{2});
            at_ = 0;
            in_->ReleaseBuffer(k);
        }
        return true;
    }

private:
    bool play() { playing_ = SUCCEEDED(client_->Start()); return playing_; }
    Com<IAudioClient> client_;
    Com<IAudioRenderClient> out_;
    Com<IAudioCaptureClient> in_;
    HANDLE ready_ = nullptr;
    UINT32 size_ = 0, atMost_ = 0;
    bool playing_ = false;
    std::vector<int16_t> had_;
    size_t at_ = 0;
};

class Pc final : public SoundSystem {
public:
    std::unique_ptr<SoundStream> open(const std::string &id, bool mic, uint32_t rate) override
    {
        Com<IMMDeviceEnumerator> e;
        Com<IMMDevice> d;
        if (!enumerator(e) || FAILED(id.empty() ? e->GetDefaultAudioEndpoint(mic ? eCapture : eRender, eConsole, d.to()) : e->GetDevice(wide(id).c_str(), d.to()))) return nullptr;
        auto s = std::make_unique<WasapiStream>();
        return s->start(d.get(), mic, rate) ? std::move(s) : nullptr;
    }

    std::vector<SoundDevice> devices(bool mics) override
    {
        std::vector<SoundDevice> v;
        Com<IMMDeviceEnumerator> e;
        Com<IMMDeviceCollection> all;
        UINT n = 0;
        if (!enumerator(e) || FAILED(e->EnumAudioEndpoints(mics ? eCapture : eRender, DEVICE_STATE_ACTIVE, all.to())) || FAILED(all->GetCount(&n))) return v;
        for (UINT i = 0; i < n; i++) {
            Com<IMMDevice> d;
            Com<IPropertyStore> p;
            LPWSTR id = nullptr;
            if (FAILED(all->Item(i, d.to())) || FAILED(d->GetId(&id))) continue;
            std::string which = wide(std::wstring(id)), name;
            CoTaskMemFree(id);
            PROPVARIANT t, form;
            PropVariantInit(&t);
            PropVariantInit(&form);
            if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, p.to()))) {
                if (SUCCEEDED(p->GetValue(PKEY_Device_FriendlyName, &t)) && t.vt == VT_LPWSTR) name = wide(std::wstring(t.pwszVal));
                p->GetValue(PKEY_AudioEndpoint_FormFactor, &form);
            }
            if (form.vt == VT_UI4 && form.ulVal == DigitalAudioDisplayDevice) name = name.substr(0, 50) + " (monitor)";
            PropVariantClear(&t);
            PropVariantClear(&form);
            if (name = deviceName(name); !name.empty()) v.push_back({which, name});
        }
        return bestFirst(std::move(v));
    }
};

} // namespace

std::unique_ptr<SoundSystem> SoundSystem::pc(const std::string &)
{
    Com<IMMDeviceEnumerator> e;
    return enumerator(e) ? std::make_unique<Pc>() : nullptr;
}

} // namespace qv
