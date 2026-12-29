// WASAPI audio: one MMCSS thread per stream.
#define INITGUID
#include "audio_win.h"
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <avrt.h>
#include <atomic>
#include <future>
#include <thread>
#include <vector>

template <class T> struct Com { // minimal COM smart pointer
    T *p = nullptr;
    ~Com() { if (p) p->Release(); }
    T *operator->() const { return p; }
    void **vv() { return reinterpret_cast<void **>(&p); }
};
struct ComInit {
    HRESULT h = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComInit() { if (SUCCEEDED(h)) CoUninitialize(); }
};
static std::atomic<int> g_errors{0};
static std::atomic<bool> g_mute{true};
void set_mute_local(bool on) { g_mute = on; }

static bool enumerator(Com<IMMDeviceEnumerator> &e) {
    return SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), e.vv()));
}
static bool default_device(EDataFlow flow, Com<IMMDevice> &d) {
    Com<IMMDeviceEnumerator> e;
    return enumerator(e) && SUCCEEDED(e->GetDefaultAudioEndpoint(flow, eConsole, &d.p));
}
// VB-CABLE's playback side is "CABLE Input"; audio written there shows up on the recording side, "CABLE Output"
static bool cable_device(Com<IMMDevice> &out) {
    Com<IMMDeviceEnumerator> e; Com<IMMDeviceCollection> c; UINT n = 0;
    if (!enumerator(e) || FAILED(e->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &c.p)) || FAILED(c->GetCount(&n))) return false;
    for (UINT i = 0; i < n; i++) {
        Com<IMMDevice> d; Com<IPropertyStore> s;
        if (FAILED(c->Item(i, &d.p)) || FAILED(d->OpenPropertyStore(STGM_READ, &s.p))) continue;
        PROPVARIANT v; PropVariantInit(&v);
        bool hit = SUCCEEDED(s->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR && wcsstr(v.pwszVal, L"CABLE Input");
        PropVariantClear(&v);
        if (hit) { out.p = d.p; d.p = nullptr; return true; }
    }
    return false;
}
bool has_virtual_cable() { ComInit ci; Com<IMMDevice> d; return cable_device(d); }
std::wstring default_device_ids() {
    ComInit ci; std::wstring r = std::to_wstring(g_errors.load());
    for (auto f : {eRender, eCapture}) {
        Com<IMMDevice> d; LPWSTR id = nullptr;
        r += L"|";
        if (default_device(f, d) && SUCCEEDED(d->GetId(&id))) { r += id; CoTaskMemFree(id); }
    }
    return r;
}

static bool is_float(const WAVEFORMATEX *f) {
    if (f->wBitsPerSample != 32) return false;
    if (f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    // the first field of the subformat GUID is the format tag
    return f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(f)->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT;
}

struct Stream {
    std::thread th; std::atomic<bool> stop{false};
    ~Stream() { stop = true; if (th.joinable()) th.join(); }
};
struct Format { bool ok = false; uint32_t rate = 0; };

static HANDLE pro_audio() { DWORD i = 0; return AvSetMmThreadCharacteristicsW(L"Pro Audio", &i); }

struct PlayStream : Stream {
    af_stream *core = nullptr;
    ~PlayStream() { stop = true; if (th.joinable()) th.join(); af_stream_free(core); }
    void run(bool cable, int channels, uint32_t in_rate, std::promise<bool> &ready) {
        ComInit ci; Com<IMMDevice> d; Com<IAudioClient> c; Com<IAudioRenderClient> r; WAVEFORMATEX *f = nullptr;
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr); UINT32 size = 0;
        bool ok = (cable ? cable_device(d) : default_device(eRender, d)) &&
            SUCCEEDED(d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, c.vv())) && SUCCEEDED(c->GetMixFormat(&f)) && is_float(f) &&
            SUCCEEDED(c->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 200000 /* 20 ms */, 0, f, nullptr)) &&
            SUCCEEDED(c->SetEventHandle(ev)) && SUCCEEDED(c->GetBufferSize(&size)) && SUCCEEDED(c->GetService(__uuidof(IAudioRenderClient), r.vv())) &&
            (core = af_stream_create(channels, in_rate, f->nSamplesPerSec)) != nullptr && SUCCEEDED(c->Start());
        int ch = ok ? f->nChannels : 0;
        ready.set_value(ok);
        HANDLE mm = ok ? pro_audio() : nullptr;
        std::vector<float> l(size), rr(size);
        while (ok && !stop) {
            if (WaitForSingleObject(ev, 200) != WAIT_OBJECT_0) continue;
            UINT32 pad = 0; BYTE *b = nullptr;
            if (FAILED(c->GetCurrentPadding(&pad))) { g_errors++; break; } // device unplugged; the UI layer reopens it
            UINT32 n = size - pad;
            if (!n) continue;
            if (FAILED(r->GetBuffer(n, &b))) { g_errors++; break; }
            af_stream_pull(core, l.data(), rr.data(), (int)n);
            auto o = reinterpret_cast<float *>(b);
            for (UINT32 i = 0; i < n; i++) for (int k = 0; k < ch; k++)
                o[i * ch + k] = ch == 1 ? 0.5f * (l[i] + rr[i]) : k == 0 ? l[i] : k == 1 ? rr[i] : 0;
            r->ReleaseBuffer(n, 0);
        }
        if (ok) c->Stop();
        if (mm) AvRevertMmThreadCharacteristics(mm);
        if (f) CoTaskMemFree(f);
        CloseHandle(ev);
    }
};

struct CapStream : Stream {
    af_capture *core = nullptr; uint32_t rate = 0;
    ~CapStream() { stop = true; if (th.joinable()) th.join(); af_capture_free(core); }
    void run(bool mic, std::promise<bool> &ready) {
        ComInit ci; Com<IMMDevice> d; Com<IAudioClient> c; Com<IAudioCaptureClient> r; Com<IAudioEndpointVolume> vol; WAVEFORMATEX *f = nullptr;
        core = af_capture_create(mic ? 1 : 2);
        bool ok = core && default_device(mic ? eCapture : eRender, d) &&
            SUCCEEDED(d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, c.vv())) && SUCCEEDED(c->GetMixFormat(&f)) && is_float(f) &&
            SUCCEEDED(c->Initialize(AUDCLNT_SHAREMODE_SHARED, mic ? 0 : AUDCLNT_STREAMFLAGS_LOOPBACK, 1000000 /* 100 ms */, 0, f, nullptr)) &&
            SUCCEEDED(c->GetService(__uuidof(IAudioCaptureClient), r.vv())) && SUCCEEDED(c->Start());
        int ch = ok ? f->nChannels : 0;
        if (ok) rate = f->nSamplesPerSec;
        // loopback is captured before the endpoint mute, so local output can be muted; restored on exit
        BOOL was = TRUE; bool muted = false;
        if (ok && !mic && SUCCEEDED(d->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, vol.vv()))) vol->GetMute(&was);
        ready.set_value(ok);
        HANDLE mm = ok ? pro_audio() : nullptr;
        std::vector<float> zero;
        while (ok && !stop) {
            if (vol.p && !was && g_mute != muted) { muted = g_mute; vol->SetMute(muted, nullptr); }
            UINT32 n = 0; HRESULT h;
            while (SUCCEEDED(h = r->GetNextPacketSize(&n)) && n) {
                BYTE *b; DWORD fl; UINT32 got;
                if (FAILED(h = r->GetBuffer(&b, &got, &fl, nullptr, nullptr))) break;
                if (fl & AUDCLNT_BUFFERFLAGS_SILENT) { zero.assign((size_t)got * ch, 0); af_capture_write_n(core, zero.data(), ch, (int)got); }
                else af_capture_write_n(core, reinterpret_cast<float *>(b), ch, (int)got);
                r->ReleaseBuffer(got);
            }
            if (FAILED(h)) { g_errors++; break; }
            Sleep(3);
        }
        if (muted) vol->SetMute(FALSE, nullptr);
        if (ok) c->Stop();
        if (mm) AvRevertMmThreadCharacteristics(mm);
        if (f) CoTaskMemFree(f);
    }
};

static bool open_capture(void *, int kind, fc_capture *o) {
    auto s = new CapStream(); std::promise<bool> p; auto w = p.get_future();
    s->th = std::thread([s, kind, &p] { s->run(kind == FC_MIC, p); });
    if (!w.get()) { delete s; return false; }
    o->core = s->core; o->rate = s->rate; o->channels = kind == FC_MIC ? 1 : 2; o->handle = s;
    return true;
}
static void close_capture(void *, fc_capture *c) { delete static_cast<CapStream *>(c->handle); }
static bool open_player(void *, int kind, int ch, uint32_t rate, fc_player *o) {
    auto s = new PlayStream(); std::promise<bool> p; auto w = p.get_future();
    s->th = std::thread([=, &p] { s->run(kind == FC_MIC, ch, rate, p); });
    if (!w.get()) { delete s; return false; }
    o->core = s->core; o->handle = s;
    return true;
}
static void close_player(void *, fc_player *p) { delete static_cast<PlayStream *>(p->handle); }
void fill_audio(fc_platform *p) { p->open_capture = open_capture; p->close_capture = close_capture; p->open_player = open_player; p->close_player = close_player; }
