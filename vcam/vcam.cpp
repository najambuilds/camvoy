// CamvoyCamera.dll - the Windows 11 virtual camera behind Camvoy.
//
// A user-mode Media Foundation media source. The Windows Camera Frame Server
// service loads it when a call app opens "Camvoy Camera". It is not a driver
// and not a service. It asks the Camvoy app for pictures over a local named
// pipe, and shows a waiting card when the app has nothing to send.
//
// The COM structure follows two MIT-licensed samples: Microsoft Windows-Camera
// and BlackCamera by Jop3r. See THIRD-PARTY-NOTICES.txt.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <objbase.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <winsvc.h>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <chrono>
#include <deque>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>
#include "protocol.h"
#include "card.h"

// ---- definitions newer than the build headers (values from the Windows SDK metadata)
#define CB_GUID(n, a, b, c, ...) static const GUID n = {a, b, c, {__VA_ARGS__}}
CB_GUID(kIID_IMFMediaStream2, 0xc5bc37d6, 0x75c7, 0x46a1, 0xa1, 0x32, 0x81, 0xb5, 0xf7, 0x23, 0xc2, 0x0f);
CB_GUID(kIID_IMFMediaSourceEx, 0x3c9b2eb9, 0x86d5, 0x4514, 0xa3, 0x94, 0xf5, 0x66, 0x64, 0xf9, 0xf0, 0xd8);
CB_GUID(kIID_IMF2DBuffer2, 0x33ae5ea6, 0x4316, 0x436f, 0x8d, 0xdd, 0xd7, 0x3d, 0x22, 0xf8, 0x29, 0xec);
CB_GUID(kIID_IKsControl, 0x28f54685, 0x06fd, 0x11d2, 0xb2, 0x7a, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96);
CB_GUID(kStreamCategory, 0x2939e7b8, 0xa62e, 0x4579, 0xb6, 0x74, 0xd4, 0x07, 0x3d, 0xfa, 0xbb, 0xba);
CB_GUID(kStreamIdAttr, 0x11bd5120, 0xd124, 0x446b, 0x88, 0xe6, 0x17, 0x06, 0x02, 0x57, 0xff, 0xf9);
CB_GUID(kFrameServerShared, 0x1cb378e9, 0xb279, 0x41d4, 0xaf, 0x97, 0x34, 0xa2, 0x43, 0xe6, 0x83, 0x20);
CB_GUID(kFrameSourceTypes, 0x17145fd1, 0x1b2b, 0x423c, 0x80, 0x01, 0x2b, 0x68, 0x33, 0xed, 0x35, 0x88);
CB_GUID(kSensorProfiles, 0x36ebdc44, 0xb12c, 0x441b, 0x89, 0xf4, 0x08, 0xb2, 0xf4, 0x1a, 0x9c, 0xfc);
CB_GUID(kProfileLegacy, 0xb4894d81, 0x62b7, 0x4eec, 0x87, 0x40, 0x80, 0x65, 0x8c, 0x4a, 0x9d, 0x3e);
CB_GUID(kPinVideoCapture, 0xfb6c4281, 0x0353, 0x11d1, 0x90, 0x5f, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba);

enum CbStreamState { kStopped = 0, kPaused = 1, kRunning = 2 };
struct IMediaStream2 : public IMFMediaStream {
    virtual HRESULT STDMETHODCALLTYPE SetStreamState(CbStreamState) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetStreamState(CbStreamState*) = 0;
};
struct ISensorProfile : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetProfileId(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE AddProfileFilter(UINT32, LPCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsMediaTypeSupported(UINT32, IMFMediaType*, BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE AddBlockedControl(LPCWSTR) = 0;
};
struct ISensorProfileCollection : public IUnknown {
    virtual DWORD STDMETHODCALLTYPE GetProfileCount() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProfile(DWORD, ISensorProfile**) = 0;
    virtual HRESULT STDMETHODCALLTYPE AddProfile(ISensorProfile*) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindProfile(void*, ISensorProfile**) = 0;
    virtual void STDMETHODCALLTYPE RemoveProfileByIndex(DWORD) = 0;
    virtual void STDMETHODCALLTYPE RemoveProfile(void*) = 0;
};

namespace {

std::atomic<long> g_refs{0};
HMODULE g_module = nullptr;

template <class T> class Ptr { // tiny COM smart pointer
public:
    Ptr() = default;
    Ptr(T* p) : p_(p) { if (p_) p_->AddRef(); }
    Ptr(const Ptr& o) : p_(o.p_) { if (p_) p_->AddRef(); }
    Ptr(Ptr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    ~Ptr() { reset(); }
    Ptr& operator=(Ptr o) { std::swap(p_, o.p_); return *this; }
    void reset() { if (p_) { T* t = p_; p_ = nullptr; t->Release(); } }
    T** out() { reset(); return &p_; }
    T* get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    T* detach() { T* t = p_; p_ = nullptr; return t; }
private:
    T* p_ = nullptr;
};

class Counted {
public:
    Counted() { ++g_refs; }
    virtual ~Counted() { --g_refs; }
protected:
    ULONG add() { return ++n_; }
    ULONG sub() { ULONG n = --n_; if (!n) delete this; return n; }
private:
    std::atomic<ULONG> n_{1};
};
#define COUNTED STDMETHODIMP_(ULONG) AddRef() override { return add(); } STDMETHODIMP_(ULONG) Release() override { return sub(); }

#define ATTRS(s)                                                                                                   \
    STDMETHODIMP GetItem(REFGUID k, PROPVARIANT* v) override { return (s)->GetItem(k, v); }                         \
    STDMETHODIMP GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE* t) override { return (s)->GetItemType(k, t); }           \
    STDMETHODIMP CompareItem(REFGUID k, REFPROPVARIANT v, BOOL* r) override { return (s)->CompareItem(k, v, r); }   \
    STDMETHODIMP Compare(IMFAttributes* a, MF_ATTRIBUTES_MATCH_TYPE m, BOOL* r) override { return (s)->Compare(a, m, r); } \
    STDMETHODIMP GetUINT32(REFGUID k, UINT32* v) override { return (s)->GetUINT32(k, v); }                          \
    STDMETHODIMP GetUINT64(REFGUID k, UINT64* v) override { return (s)->GetUINT64(k, v); }                          \
    STDMETHODIMP GetDouble(REFGUID k, double* v) override { return (s)->GetDouble(k, v); }                          \
    STDMETHODIMP GetGUID(REFGUID k, GUID* v) override { return (s)->GetGUID(k, v); }                                \
    STDMETHODIMP GetStringLength(REFGUID k, UINT32* n) override { return (s)->GetStringLength(k, n); }              \
    STDMETHODIMP GetString(REFGUID k, LPWSTR b, UINT32 c, UINT32* n) override { return (s)->GetString(k, b, c, n); } \
    STDMETHODIMP GetAllocatedString(REFGUID k, LPWSTR* b, UINT32* n) override { return (s)->GetAllocatedString(k, b, n); } \
    STDMETHODIMP GetBlobSize(REFGUID k, UINT32* n) override { return (s)->GetBlobSize(k, n); }                      \
    STDMETHODIMP GetBlob(REFGUID k, UINT8* b, UINT32 c, UINT32* n) override { return (s)->GetBlob(k, b, c, n); }    \
    STDMETHODIMP GetAllocatedBlob(REFGUID k, UINT8** b, UINT32* n) override { return (s)->GetAllocatedBlob(k, b, n); } \
    STDMETHODIMP GetUnknown(REFGUID k, REFIID i, LPVOID* p) override { return (s)->GetUnknown(k, i, p); }           \
    STDMETHODIMP SetItem(REFGUID k, REFPROPVARIANT v) override { return (s)->SetItem(k, v); }                       \
    STDMETHODIMP DeleteItem(REFGUID k) override { return (s)->DeleteItem(k); }                                      \
    STDMETHODIMP DeleteAllItems() override { return (s)->DeleteAllItems(); }                                        \
    STDMETHODIMP SetUINT32(REFGUID k, UINT32 v) override { return (s)->SetUINT32(k, v); }                           \
    STDMETHODIMP SetUINT64(REFGUID k, UINT64 v) override { return (s)->SetUINT64(k, v); }                           \
    STDMETHODIMP SetDouble(REFGUID k, double v) override { return (s)->SetDouble(k, v); }                           \
    STDMETHODIMP SetGUID(REFGUID k, REFGUID v) override { return (s)->SetGUID(k, v); }                              \
    STDMETHODIMP SetString(REFGUID k, LPCWSTR v) override { return (s)->SetString(k, v); }                          \
    STDMETHODIMP SetBlob(REFGUID k, const UINT8* b, UINT32 n) override { return (s)->SetBlob(k, b, n); }            \
    STDMETHODIMP SetUnknown(REFGUID k, IUnknown* u) override { return (s)->SetUnknown(k, u); }                      \
    STDMETHODIMP LockStore() override { return (s)->LockStore(); }                                                  \
    STDMETHODIMP UnlockStore() override { return (s)->UnlockStore(); }                                              \
    STDMETHODIMP GetCount(UINT32* n) override { return (s)->GetCount(n); }                                          \
    STDMETHODIMP GetItemByIndex(UINT32 i, GUID* k, PROPVARIANT* v) override { return (s)->GetItemByIndex(i, k, v); } \
    STDMETHODIMP CopyAllItems(IMFAttributes* d) override { return (s)->CopyAllItems(d); }

#define NO_CONTROLS                                                                                                \
    STDMETHODIMP_(NTSTATUS) KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG* n) override { if (n) *n = 0; return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); } \
    STDMETHODIMP_(NTSTATUS) KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG* n) override { if (n) *n = 0; return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); } \
    STDMETHODIMP_(NTSTATUS) KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG* n) override { if (n) *n = 0; return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); }

struct Size { UINT32 w, h; };
constexpr Size kSizes[] = {{1920, 1080}, {1280, 720}, {960, 540}, {640, 360}};
constexpr UINT32 kFps = 30;
size_t nv12Bytes(UINT32 w, UINT32 h) { return (size_t)w * h * 3 / 2; }

void drawCard(std::vector<uint8_t>& f, UINT32 w, UINT32 h) {
    f.resize(nv12Bytes(w, h));
    memset(f.data(), 26, (size_t)w * h);
    memset(f.data() + (size_t)w * h, 128, (size_t)w * h / 2);
    const int cw = kCardW * (int)w / 1920, ch = kCardH * (int)w / 1920;
    const int x0 = ((int)w - cw) / 2, y0 = ((int)h - ch) / 2, stride = (kCardW + 7) / 8;
    for (int y = 0; y < ch; ++y) for (int x = 0; x < cw; ++x) {
        const int sx0 = x * kCardW / cw, sx1 = (x + 1) * kCardW / cw, sy0 = y * kCardH / ch, sy1 = (y + 1) * kCardH / ch;
        int on = 0, all = 0;
        for (int sy = sy0; sy < sy1; ++sy) for (int sx = sx0; sx < sx1; ++sx) { ++all; on += (kCard[sy * stride + sx / 8] >> (7 - sx % 8)) & 1; }
        if (all) f[(size_t)(y0 + y) * w + x0 + x] = (uint8_t)(26 + 190 * on / all);
    }
}

// Pulls pictures from the Camvoy app while a call app is using the camera.
class PipeReader {
public:
    void start(UINT32 w, UINT32 h) {
        stop();
        w_ = w; h_ = h; bytes_ = nv12Bytes(w, h);
        { std::lock_guard<std::mutex> l(m_); have_ = false; front_.assign(bytes_, 0); }
        drawCard(card_, w, h);
        quit_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (quit_) t_ = std::thread(&PipeReader::run, this);
    }
    void stop() {
        if (quit_) SetEvent(quit_);
        if (t_.joinable()) t_.join();
        if (quit_) { CloseHandle(quit_); quit_ = nullptr; }
    }
    ~PipeReader() { stop(); }
    template <class F> void withFrame(F f) { // newest picture, or the waiting card
        std::lock_guard<std::mutex> l(m_);
        const bool fresh = have_ && GetTickCount64() - when_ < 2000;
        f(fresh ? front_.data() : card_.data());
    }
private:
    bool io(HANDLE p, void* buf, DWORD n, bool write) {
        auto* b = static_cast<uint8_t*>(buf);
        while (n) {
            OVERLAPPED o{};
            o.hEvent = ev_;
            ResetEvent(ev_);
            DWORD got = 0;
            BOOL ok = write ? WriteFile(p, b, n, nullptr, &o) : ReadFile(p, b, n, nullptr, &o);
            if (!ok && GetLastError() != ERROR_IO_PENDING) return false;
            HANDLE hs[2] = {quit_, ev_};
            if (WaitForMultipleObjects(2, hs, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) {
                CancelIoEx(p, &o);
                GetOverlappedResult(p, &o, &got, TRUE);
                return false;
            }
            if (!GetOverlappedResult(p, &o, &got, FALSE) || !got) return false;
            b += got; n -= got;
        }
        return true;
    }
    void run() {
        ev_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ev_) return;
        std::vector<uint8_t> back(bytes_);
        while (WaitForSingleObject(quit_, 0) != WAIT_OBJECT_0) {
            // Anonymous: whoever owns the pipe can never act with this service's rights.
            HANDLE p = CreateFileW(CB_PIPE_NAME, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, nullptr);
            if (p != INVALID_HANDLE_VALUE) {
                PipeHeader req{kReqMagic, w_, h_, kFps};
                bool ok = io(p, &req, sizeof req, true);
                while (ok) {
                    PipeHeader f{};
                    ok = io(p, &f, sizeof f, false) && f.magic == kFrameMagic && f.width == w_ && f.height == h_ && f.extra == bytes_ &&
                         io(p, back.data(), (DWORD)bytes_, false);
                    if (!ok) break;
                    std::lock_guard<std::mutex> l(m_);
                    front_.swap(back);
                    have_ = true;
                    when_ = GetTickCount64();
                }
                CloseHandle(p);
            }
            if (WaitForSingleObject(quit_, 300) == WAIT_OBJECT_0) break;
        }
        CloseHandle(ev_);
        ev_ = nullptr;
    }
    std::mutex m_;
    std::vector<uint8_t> front_, card_;
    bool have_ = false;
    ULONGLONG when_ = 0;
    UINT32 w_ = 0, h_ = 0;
    size_t bytes_ = 0;
    HANDLE quit_ = nullptr, ev_ = nullptr;
    std::thread t_;
};

HRESULT makeType(REFGUID sub, Size z, IMFMediaType** out) {
    Ptr<IMFMediaType> t;
    HRESULT hr = MFCreateMediaType(t.out());
    if (FAILED(hr)) return hr;
    const bool nv12 = IsEqualGUID(sub, MFVideoFormat_NV12);
    const UINT32 stride = nv12 ? z.w : z.w * 2, bytes = nv12 ? (UINT32)nv12Bytes(z.w, z.h) : z.w * z.h * 2;
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, sub);
    t->SetUINT64(MF_MT_FRAME_SIZE, ((UINT64)z.w << 32) | z.h);
    t->SetUINT64(MF_MT_FRAME_RATE, ((UINT64)kFps << 32) | 1);
    t->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, (1ULL << 32) | 1);
    t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    t->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    t->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
    t->SetUINT32(MF_MT_DEFAULT_STRIDE, stride);
    t->SetUINT32(MF_MT_SAMPLE_SIZE, bytes);
    t->SetUINT32(MF_MT_AVG_BITRATE, bytes * 8 * kFps);
    t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    *out = t.detach();
    return S_OK;
}

class Stream final : public Counted, public IMediaStream2, public IKsControl, public IMFAttributes {
public:
    HRESULT init(IMFMediaSource* src) {
        source_ = Ptr<IMFMediaSource>(src);
        HRESULT hr = MFCreateAttributes(attrs_.out(), 4);
        if (FAILED(hr)) return hr;
        attrs_->SetGUID(kStreamCategory, kPinVideoCapture);
        attrs_->SetUINT32(kStreamIdAttr, 0);
        attrs_->SetUINT32(kFrameServerShared, 1);
        attrs_->SetUINT32(kFrameSourceTypes, 1); // colour
        if (FAILED(hr = MFCreateEventQueue(queue_.out()))) return hr;
        std::vector<Ptr<IMFMediaType>> types;
        for (const GUID* sub : {&MFVideoFormat_NV12, &MFVideoFormat_YUY2})
            for (Size z : kSizes) {
                Ptr<IMFMediaType> t;
                if (FAILED(hr = makeType(*sub, z, t.out()))) return hr;
                types.push_back(t);
            }
        std::vector<IMFMediaType*> raw;
        for (auto& t : types) raw.push_back(t.get());
        if (FAILED(hr = MFCreateStreamDescriptor(0, (DWORD)raw.size(), raw.data(), desc_.out()))) return hr;
        Ptr<IMFMediaTypeHandler> h;
        if (FAILED(hr = desc_->GetMediaTypeHandler(h.out()))) return hr;
        if (FAILED(hr = h->SetCurrentMediaType(raw[0]))) return hr;
        worker_ = std::thread(&Stream::loop, this);
        return S_OK;
    }
    ~Stream() override { shutdown(); }
    IMFStreamDescriptor* descriptor() const { return desc_.get(); }

    HRESULT start(IMFMediaType* type) {
        std::lock_guard<std::mutex> c(control_);
        GUID sub = sub_; Size z = size_;
        if (type) {
            UINT64 fs = 0;
            if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &sub)) || FAILED(type->GetUINT64(MF_MT_FRAME_SIZE, &fs))) return MF_E_INVALIDMEDIATYPE;
            z = {(UINT32)(fs >> 32), (UINT32)fs};
            bool known = IsEqualGUID(sub, MFVideoFormat_NV12) || IsEqualGUID(sub, MFVideoFormat_YUY2);
            bool sized = false;
            for (Size k : kSizes) sized = sized || (k.w == z.w && k.h == z.h);
            if (!known || !sized) return MF_E_INVALIDMEDIATYPE;
        }
        { // stop deliveries before the reader changes size
            std::unique_lock<std::mutex> l(m_);
            if (!queue_) return MF_E_SHUTDOWN;
            state_ = kStopped;
            idle_.wait(l, [&] { return !building_; });
        }
        reader_.start(z.w, z.h);
        std::lock_guard<std::mutex> l(m_);
        if (!queue_) return MF_E_SHUTDOWN;
        sub_ = sub; size_ = z; state_ = kRunning;
        wake_.notify_all();
        return event(MEStreamStarted);
    }
    HRESULT stop() {
        std::lock_guard<std::mutex> c(control_);
        {
            std::unique_lock<std::mutex> l(m_);
            if (!queue_) return MF_E_SHUTDOWN;
            state_ = kStopped;
            pending_.clear();
            idle_.wait(l, [&] { return !building_; });
        }
        reader_.stop();
        std::lock_guard<std::mutex> l(m_);
        return queue_ ? queue_->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr) : MF_E_SHUTDOWN;
    }
    void shutdown() {
        std::lock_guard<std::mutex> c(control_);
        { std::lock_guard<std::mutex> l(m_); quit_ = true; state_ = kStopped; pending_.clear(); }
        wake_.notify_all();
        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) worker_.join();
        reader_.stop();
        Ptr<IMFMediaSource> src;
        {
            std::lock_guard<std::mutex> l(m_);
            if (queue_) { queue_->Shutdown(); queue_.reset(); }
            src = std::move(source_);
        }
    }

    STDMETHODIMP QueryInterface(REFIID i, void** p) override {
        if (!p) return E_POINTER;
        if (IsEqualIID(i, IID_IUnknown) || IsEqualIID(i, IID_IMFMediaEventGenerator) || IsEqualIID(i, IID_IMFMediaStream) || IsEqualIID(i, kIID_IMFMediaStream2)) *p = static_cast<IMediaStream2*>(this);
        else if (IsEqualIID(i, kIID_IKsControl)) *p = static_cast<IKsControl*>(this);
        else if (IsEqualIID(i, IID_IMFAttributes)) *p = static_cast<IMFAttributes*>(this);
        else { *p = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    COUNTED
    ATTRS(attrs_.get())
    NO_CONTROLS

    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* s) override { auto q = queue(); return q ? q->BeginGetEvent(cb, s) : MF_E_SHUTDOWN; }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** e) override { auto q = queue(); return q ? q->EndGetEvent(r, e) : MF_E_SHUTDOWN; }
    STDMETHODIMP GetEvent(DWORD f, IMFMediaEvent** e) override { auto q = queue(); return q ? q->GetEvent(f, e) : MF_E_SHUTDOWN; }
    STDMETHODIMP QueueEvent(MediaEventType t, REFGUID x, HRESULT hr, const PROPVARIANT* v) override { auto q = queue(); return q ? q->QueueEventParamVar(t, x, hr, v) : MF_E_SHUTDOWN; }

    STDMETHODIMP GetMediaSource(IMFMediaSource** s) override {
        if (!s) return E_POINTER;
        std::lock_guard<std::mutex> l(m_);
        *s = source_.get();
        if (!*s) return MF_E_SHUTDOWN;
        (*s)->AddRef();
        return S_OK;
    }
    STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** d) override {
        if (!d) return E_POINTER;
        std::lock_guard<std::mutex> l(m_);
        *d = nullptr;
        if (!queue_) return MF_E_SHUTDOWN;
        *d = desc_.get(); (*d)->AddRef();
        return S_OK;
    }
    STDMETHODIMP RequestSample(IUnknown* token) override {
        std::lock_guard<std::mutex> l(m_);
        if (!queue_) return MF_E_SHUTDOWN;
        if (state_ == kStopped) return MF_E_MEDIA_SOURCE_WRONGSTATE;
        if (pending_.size() >= 64) return MF_E_NOTACCEPTING;
        pending_.emplace_back(token);
        wake_.notify_all();
        return S_OK;
    }
    STDMETHODIMP SetStreamState(CbStreamState s) override {
        CbStreamState now;
        { std::lock_guard<std::mutex> l(m_); if (!queue_) return MF_E_SHUTDOWN; now = state_; }
        if (s == now) return S_OK;
        if (s == kRunning) {
            if (now == kPaused) { std::lock_guard<std::mutex> l(m_); state_ = kRunning; wake_.notify_all(); return S_OK; }
            return start(nullptr);
        }
        if (s == kStopped) return stop();
        if (s == kPaused && now == kRunning) { std::lock_guard<std::mutex> l(m_); state_ = kPaused; return S_OK; }
        return MF_E_INVALID_STATE_TRANSITION;
    }
    STDMETHODIMP GetStreamState(CbStreamState* s) override {
        if (!s) return E_POINTER;
        std::lock_guard<std::mutex> l(m_);
        *s = state_;
        return S_OK;
    }

private:
    Ptr<IMFMediaEventQueue> queue() { std::lock_guard<std::mutex> l(m_); return queue_; }
    HRESULT event(MediaEventType t) {
        PROPVARIANT v{}; v.vt = VT_I8; v.hVal.QuadPart = MFGetSystemTime();
        return queue_->QueueEventParamVar(t, GUID_NULL, S_OK, &v);
    }
    void loop() {
        using Clock = std::chrono::steady_clock;
        const auto step = std::chrono::nanoseconds(1000000000LL / kFps);
        auto next = Clock::now();
        std::unique_lock<std::mutex> l(m_);
        while (!quit_) {
            if (state_ != kRunning || pending_.empty()) { wake_.wait(l); continue; }
            if (Clock::now() < next) { wake_.wait_until(l, next); continue; }
            next += step;
            if (Clock::now() > next + step) next = Clock::now() + step;
            Ptr<IUnknown> token = std::move(pending_.front());
            pending_.pop_front();
            const GUID sub = sub_; const Size z = size_;
            building_ = true;
            l.unlock();
            Ptr<IMFSample> sample;
            HRESULT hr = build(sub, z, sample.out());
            if (SUCCEEDED(hr) && token) hr = sample->SetUnknown(MFSampleExtension_Token, token.get());
            l.lock();
            building_ = false;
            idle_.notify_all();
            if (!queue_ || state_ == kStopped) continue;
            if (FAILED(hr)) queue_->QueueEventParamVar(MEError, GUID_NULL, hr, nullptr);
            else queue_->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.get());
        }
    }
    HRESULT build(REFGUID sub, Size z, IMFSample** out) {
        Ptr<IMFSample> sample; Ptr<IMFMediaBuffer> buf; Ptr<IMF2DBuffer> two;
        HRESULT hr = MFCreateSample(sample.out());
        if (FAILED(hr)) return hr;
        const bool nv12 = IsEqualGUID(sub, MFVideoFormat_NV12);
        if (FAILED(hr = MFCreate2DMediaBuffer(z.w, z.h, sub.Data1, FALSE, buf.out()))) return hr;
        if (FAILED(hr = buf->QueryInterface(IID_IMF2DBuffer, (void**)two.out()))) return hr;
        BYTE* dst = nullptr; LONG pitch = 0;
        if (FAILED(hr = two->Lock2D(&dst, &pitch))) return hr;
        const int w = (int)z.w, h = (int)z.h;
        reader_.withFrame([&](const uint8_t* src) {
            const uint8_t* uv = src + (size_t)w * h;
            if (nv12) {
                for (int y = 0; y < h; ++y) memcpy(dst + (ptrdiff_t)y * pitch, src + (size_t)y * w, w);
                for (int y = 0; y < h / 2; ++y) memcpy(dst + (ptrdiff_t)(h + y) * pitch, uv + (size_t)y * w, w);
            } else {
                for (int y = 0; y < h; ++y) {
                    const uint8_t *l = src + (size_t)y * w, *c = uv + (size_t)(y / 2) * w;
                    uint8_t* o = dst + (ptrdiff_t)y * pitch;
                    for (int x = 0; x < w; x += 2, o += 4) { o[0] = l[x]; o[1] = c[x]; o[2] = l[x + 1]; o[3] = c[x + 1]; }
                }
            }
        });
        two->Unlock2D();
        buf->SetCurrentLength((DWORD)(nv12 ? nv12Bytes(z.w, z.h) : (size_t)z.w * z.h * 2));
        if (FAILED(hr = sample->AddBuffer(buf.get()))) return hr;
        sample->SetSampleTime(MFGetSystemTime());
        sample->SetSampleDuration(10000000LL / kFps);
        *out = sample.detach();
        return S_OK;
    }

    std::mutex control_;  // start / stop / shutdown, one at a time
    std::mutex m_;        // everything below
    std::condition_variable wake_, idle_;
    Ptr<IMFMediaEventQueue> queue_;
    Ptr<IMFStreamDescriptor> desc_;
    Ptr<IMFAttributes> attrs_;
    Ptr<IMFMediaSource> source_;
    CbStreamState state_ = kStopped;
    GUID sub_ = MFVideoFormat_NV12;
    Size size_ = kSizes[0];
    std::deque<Ptr<IUnknown>> pending_;
    bool quit_ = false, building_ = false;
    std::thread worker_;
    PipeReader reader_;
};

class Source final : public Counted, public IMFMediaSourceEx, public IMFGetService, public IKsControl, public IMFAttributes {
public:
    HRESULT init(IMFAttributes* from) {
        HRESULT hr = MFCreateAttributes(attrs_.out(), 4);
        if (FAILED(hr)) return hr;
        if (from && FAILED(hr = from->CopyAllItems(attrs_.get()))) return hr;
        addProfile();
        if (FAILED(hr = MFCreateEventQueue(queue_.out()))) return hr;
        Stream* s = new (std::nothrow) Stream();
        if (!s) return E_OUTOFMEMORY;
        *stream_.out() = s;
        if (FAILED(hr = s->init(static_cast<IMFMediaSourceEx*>(this)))) { s->shutdown(); return hr; }
        IMFStreamDescriptor* d[] = {s->descriptor()};
        if (FAILED(hr = MFCreatePresentationDescriptor(1, d, desc_.out()))) { s->shutdown(); return hr; }
        return desc_->SelectStream(0);
    }
    bool dead() { std::lock_guard<std::mutex> l(m_); return !queue_; }

    STDMETHODIMP QueryInterface(REFIID i, void** p) override {
        if (!p) return E_POINTER;
        if (IsEqualIID(i, IID_IUnknown) || IsEqualIID(i, IID_IMFMediaEventGenerator) || IsEqualIID(i, IID_IMFMediaSource) || IsEqualIID(i, kIID_IMFMediaSourceEx)) *p = static_cast<IMFMediaSourceEx*>(this);
        else if (IsEqualIID(i, IID_IMFGetService)) *p = static_cast<IMFGetService*>(this);
        else if (IsEqualIID(i, kIID_IKsControl)) *p = static_cast<IKsControl*>(this);
        else if (IsEqualIID(i, IID_IMFAttributes)) *p = static_cast<IMFAttributes*>(this);
        else { *p = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    COUNTED
    ATTRS(attrs_.get())
    NO_CONTROLS

    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* s) override { auto q = queue(); return q ? q->BeginGetEvent(cb, s) : MF_E_SHUTDOWN; }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** e) override { auto q = queue(); return q ? q->EndGetEvent(r, e) : MF_E_SHUTDOWN; }
    STDMETHODIMP GetEvent(DWORD f, IMFMediaEvent** e) override { auto q = queue(); return q ? q->GetEvent(f, e) : MF_E_SHUTDOWN; }
    STDMETHODIMP QueueEvent(MediaEventType t, REFGUID x, HRESULT hr, const PROPVARIANT* v) override { auto q = queue(); return q ? q->QueueEventParamVar(t, x, hr, v) : MF_E_SHUTDOWN; }

    STDMETHODIMP GetCharacteristics(DWORD* c) override { if (!c) return E_POINTER; if (dead()) return MF_E_SHUTDOWN; *c = MFMEDIASOURCE_IS_LIVE; return S_OK; }
    STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** d) override {
        if (!d) return E_POINTER;
        std::lock_guard<std::mutex> l(m_);
        *d = nullptr;
        return queue_ ? desc_->Clone(d) : MF_E_SHUTDOWN;
    }
    STDMETHODIMP Pause() override { return dead() ? MF_E_SHUTDOWN : MF_E_INVALID_STATE_TRANSITION; }
    STDMETHODIMP Start(IMFPresentationDescriptor* pd, const GUID* fmt, const PROPVARIANT* pos) override {
        if (!pd || !pos) return E_INVALIDARG;
        if (fmt && !IsEqualGUID(*fmt, GUID_NULL)) return MF_E_UNSUPPORTED_TIME_FORMAT;
        std::lock_guard<std::mutex> l(m_);
        if (!queue_) return MF_E_SHUTDOWN;
        DWORD n = 0;
        HRESULT hr = pd->GetStreamDescriptorCount(&n);
        if (FAILED(hr)) return hr;
        if (n != 1) return E_INVALIDARG;
        BOOL sel = FALSE;
        Ptr<IMFStreamDescriptor> sd;
        if (FAILED(hr = pd->GetStreamDescriptorByIndex(0, &sel, sd.out()))) return hr;
        if (sel) {
            Ptr<IMFMediaTypeHandler> h; Ptr<IMFMediaType> t;
            if (SUCCEEDED(sd->GetMediaTypeHandler(h.out()))) h->GetCurrentMediaType(t.out());
            desc_->SelectStream(0);
            if (FAILED(hr = queue_->QueueEventParamUnk(used_ ? MEUpdatedStream : MENewStream, GUID_NULL, S_OK, static_cast<IMediaStream2*>(stream_.get())))) return hr;
            if (FAILED(hr = stream_->start(t.get()))) return hr;
            used_ = true;
        } else {
            desc_->DeselectStream(0);
            stream_->stop();
        }
        return event(MESourceStarted);
    }
    STDMETHODIMP Stop() override {
        std::lock_guard<std::mutex> l(m_);
        if (!queue_) return MF_E_SHUTDOWN;
        stream_->stop();
        return event(MESourceStopped);
    }
    STDMETHODIMP Shutdown() override {
        Ptr<Stream> s;
        {
            std::lock_guard<std::mutex> l(m_);
            if (!queue_) return MF_E_SHUTDOWN;
            s = std::move(stream_);
            queue_->Shutdown();
            queue_.reset();
            desc_.reset();
        }
        if (s) s->shutdown();
        return S_OK;
    }
    STDMETHODIMP GetSourceAttributes(IMFAttributes** a) override {
        if (!a) return E_POINTER;
        *a = nullptr;
        if (dead()) return MF_E_SHUTDOWN;
        *a = attrs_.get(); (*a)->AddRef();
        return S_OK;
    }
    STDMETHODIMP GetStreamAttributes(DWORD id, IMFAttributes** a) override {
        if (!a) return E_POINTER;
        std::lock_guard<std::mutex> l(m_);
        *a = nullptr;
        if (!queue_) return MF_E_SHUTDOWN;
        if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
        return stream_->QueryInterface(IID_IMFAttributes, (void**)a);
    }
    STDMETHODIMP SetD3DManager(IUnknown*) override { return dead() ? MF_E_SHUTDOWN : S_OK; }
    STDMETHODIMP GetService(REFGUID, REFIID, LPVOID* p) override { if (!p) return E_POINTER; *p = nullptr; return MF_E_UNSUPPORTED_SERVICE; }

private:
    void addProfile() { // the basic profile that profile-aware apps look for; optional
        HMODULE m = LoadLibraryExW(L"mfsensorgroup.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) return;
        auto mkCol = (HRESULT(WINAPI*)(ISensorProfileCollection**))(void*)GetProcAddress(m, "MFCreateSensorProfileCollection");
        auto mk = (HRESULT(WINAPI*)(REFGUID, UINT32, LPCWSTR, ISensorProfile**))(void*)GetProcAddress(m, "MFCreateSensorProfile");
        Ptr<ISensorProfileCollection> col; Ptr<ISensorProfile> p;
        if (mkCol && mk && SUCCEEDED(mkCol(col.out())) && SUCCEEDED(mk(kProfileLegacy, 0, nullptr, p.out())) &&
            SUCCEEDED(p->AddProfileFilter(0, L"((RES==;FRT<=30,1;SUT==))")) && SUCCEEDED(col->AddProfile(p.get())))
            attrs_->SetUnknown(kSensorProfiles, col.get());
        // mfsensorgroup.dll stays loaded: the objects above live in it
    }
    Ptr<IMFMediaEventQueue> queue() { std::lock_guard<std::mutex> l(m_); return queue_; }
    HRESULT event(MediaEventType t) {
        PROPVARIANT v{}; v.vt = VT_I8; v.hVal.QuadPart = MFGetSystemTime();
        return queue_->QueueEventParamVar(t, GUID_NULL, S_OK, &v);
    }
    std::mutex m_;
    Ptr<IMFMediaEventQueue> queue_;
    Ptr<IMFPresentationDescriptor> desc_;
    Ptr<IMFAttributes> attrs_;
    Ptr<Stream> stream_;
    bool used_ = false;
};

class Activator final : public Counted, public IMFActivate {
public:
    HRESULT init() { return MFCreateAttributes(attrs_.out(), 4); }
    STDMETHODIMP QueryInterface(REFIID i, void** p) override {
        if (!p) return E_POINTER;
        if (IsEqualIID(i, IID_IUnknown) || IsEqualIID(i, IID_IMFAttributes) || IsEqualIID(i, IID_IMFActivate)) { *p = static_cast<IMFActivate*>(this); AddRef(); return S_OK; }
        *p = nullptr;
        return E_NOINTERFACE;
    }
    COUNTED
    ATTRS(attrs_.get())
    STDMETHODIMP ActivateObject(REFIID i, void** p) override {
        if (!p) return E_POINTER;
        *p = nullptr;
        std::lock_guard<std::mutex> l(m_);
        if (!src_ || src_->dead()) {
            Ptr<Source> s;
            *s.out() = new (std::nothrow) Source();
            if (!s) return E_OUTOFMEMORY;
            const HRESULT hr = s->init(attrs_.get());
            if (FAILED(hr)) { s->Shutdown(); return hr; }
            src_ = s;
        }
        return src_->QueryInterface(i, p);
    }
    // The Frame Server shuts the source down itself and expects these two answers.
    STDMETHODIMP ShutdownObject() override { return E_NOTIMPL; }
    STDMETHODIMP DetachObject() override { return E_NOTIMPL; }
private:
    std::mutex m_;
    Ptr<IMFAttributes> attrs_;
    Ptr<Source> src_;
};

class Factory final : public IClassFactory {
public:
    STDMETHODIMP QueryInterface(REFIID i, void** p) override {
        if (!p) return E_POINTER;
        if (IsEqualIID(i, IID_IUnknown) || IsEqualIID(i, IID_IClassFactory)) { *p = this; AddRef(); return S_OK; }
        *p = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)++g_refs; }
    STDMETHODIMP_(ULONG) Release() override { return (ULONG)--g_refs; }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID i, void** p) override {
        if (!p) return E_POINTER;
        *p = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        Ptr<Activator> a;
        *a.out() = new (std::nothrow) Activator();
        if (!a) return E_OUTOFMEMORY;
        const HRESULT hr = a->init();
        return FAILED(hr) ? hr : a->QueryInterface(i, p);
    }
    STDMETHODIMP LockServer(BOOL on) override { if (on) ++g_refs; else --g_refs; return S_OK; }
};
Factory g_factory;

LSTATUS setText(HKEY k, const wchar_t* name, const std::wstring& v) {
    return RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
}
LSTATUS writeKey(const std::wstring& path, const std::wstring& def, bool threading) {
    HKEY k = nullptr;
    LSTATUS st = RegCreateKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, nullptr, 0, KEY_WRITE | KEY_WOW64_64KEY, nullptr, &k, nullptr);
    if (st != ERROR_SUCCESS) return st;
    st = setText(k, nullptr, def);
    if (st == ERROR_SUCCESS && threading) st = setText(k, L"ThreadingModel", L"Both");
    RegCloseKey(k);
    return st;
}

} // namespace

extern "C" BOOL WINAPI DllMain(HINSTANCE m, DWORD why, LPVOID) {
    if (why == DLL_PROCESS_ATTACH) { g_module = m; DisableThreadLibraryCalls(m); }
    return TRUE;
}
STDAPI DllCanUnloadNow() { return g_refs.load() == 0 ? S_OK : S_FALSE; }
STDAPI DllGetClassObject(REFCLSID c, REFIID i, LPVOID* p) {
    if (!p) return E_POINTER;
    *p = nullptr;
    CLSID own{};
    CLSIDFromString(CB_CLSID_STR, &own);
    return IsEqualCLSID(c, own) ? g_factory.QueryInterface(i, p) : CLASS_E_CLASSNOTAVAILABLE;
}
// The camera service only reads machine-wide registrations, so this needs one admin approval.
STDAPI DllRegisterServer() {
    std::wstring path(32768, L'\0');
    const DWORD n = GetModuleFileNameW(g_module, &path[0], (DWORD)path.size());
    if (!n || n >= path.size()) return E_FAIL;
    path.resize(n);
    const std::wstring key = std::wstring(L"Software\\Classes\\CLSID\\") + CB_CLSID_STR;
    LSTATUS st = writeKey(key, L"Camvoy Camera", false);
    if (st == ERROR_SUCCESS) st = writeKey(key + L"\\InprocServer32", path, true);
    return HRESULT_FROM_WIN32(st);
}
STDAPI DllUnregisterServer() {
    HKEY k = nullptr;
    LSTATUS st = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Classes\\CLSID", 0, KEY_ALL_ACCESS | KEY_WOW64_64KEY, &k);
    if (st != ERROR_SUCCESS) return HRESULT_FROM_WIN32(st);
    st = RegDeleteTreeW(k, CB_CLSID_STR);
    RegCloseKey(k);
    return (st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND) ? S_OK : HRESULT_FROM_WIN32(st);
}
