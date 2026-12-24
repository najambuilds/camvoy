// CamvoyCamera10.dll / CamvoyCamera10x86.dll - the webcam behind Camvoy on Windows 10.
//
// Windows 10 has no MFCreateVirtualCamera, so this is a DirectShow capture source: the older
// webcam system that Chrome, Edge, Zoom, Teams, OBS and most desktop apps still read. It is a
// user-mode COM component, loaded by the call app itself. It is not a driver and not a service.
// It asks the Camvoy app for pictures over the same private pipe as the Windows 11 component,
// and shows the same waiting card when the app is closed.
//
// The 64-bit file sets up both. Apps read the camera from their own process, so both files are
// copied to Program Files\Camvoy, where every program is allowed to load them.
#define WIN32_LEAN_AND_MEAN
#define STRSAFE_NO_DEPRECATE
#include <windows.h>
#include <objbase.h>
#include <cguid.h>
#include <dshow.h>
#include <knownfolders.h>
#include <shlobj.h>
#include <mmsystem.h>
#include "lite.h"
#include "reader.h"

namespace {

#define CB_GUID10(n, a, b, c, ...) const GUID n = {a, b, c, {__VA_ARGS__}}
CB_GUID10(kClsid, 0x2F0B5C1E, 0x6D43, 0x4B0A, 0x9C, 0x57, 0x3A, 0x81, 0xE4, 0x6B, 0x90, 0xD2);
CB_GUID10(kNV12, 0x3231564E, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71);
CB_GUID10(kYUY2, 0x32595559, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71);
CB_GUID10(kPropPin, 0x9b00f101, 0x1567, 0x11d1, 0xb3, 0xf1, 0x00, 0xaa, 0x00, 0x37, 0x61, 0xc5);
CB_GUID10(kPinCapture, 0xfb6c4281, 0x0353, 0x11d1, 0x90, 0x5f, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba);
const wchar_t kName[] = L"Camvoy Camera";
const wchar_t kClsidStr[] = L"{2F0B5C1E-6D43-4B0A-9C57-3A81E46B90D2}";
const wchar_t kCategory[] = L"{860BB310-5D01-11D0-BD3B-00A0C911CE86}";
constexpr REFERENCE_TIME kFrameTime = 10000000LL / kFps;

// ---- picture formats. 720p comes first: simple apps take the first one they are offered.
struct Format { bool nv12; Size z; };
constexpr Format kFormats[] = {
    {true, {1280, 720}}, {true, {1920, 1080}}, {true, {960, 540}}, {true, {640, 360}},
    {false, {1280, 720}}, {false, {1920, 1080}}, {false, {960, 540}}, {false, {640, 360}}};
constexpr int kFormatCount = (int)(sizeof kFormats / sizeof kFormats[0]);
DWORD bytesOf(const Format& f) { return f.nv12 ? (DWORD)nv12Bytes(f.z.w, f.z.h) : f.z.w * f.z.h * 2; }

void freeType(AM_MEDIA_TYPE& t) {
    if (t.cbFormat) CoTaskMemFree(t.pbFormat);
    if (t.pUnk) t.pUnk->Release();
    t.cbFormat = 0; t.pbFormat = nullptr; t.pUnk = nullptr;
}
bool fillType(const Format& f, AM_MEDIA_TYPE* t) {
    ZeroMemory(t, sizeof *t);
    auto* v = (VIDEOINFOHEADER*)CoTaskMemAlloc(sizeof(VIDEOINFOHEADER));
    if (!v) return false;
    ZeroMemory(v, sizeof *v);
    v->rcSource = v->rcTarget = {0, 0, (LONG)f.z.w, (LONG)f.z.h};
    v->AvgTimePerFrame = kFrameTime;
    v->dwBitRate = bytesOf(f) * 8 * kFps;
    v->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    v->bmiHeader.biWidth = (LONG)f.z.w;
    v->bmiHeader.biHeight = (LONG)f.z.h;
    v->bmiHeader.biPlanes = 1;
    v->bmiHeader.biBitCount = f.nv12 ? 12 : 16;
    v->bmiHeader.biCompression = f.nv12 ? kNV12.Data1 : kYUY2.Data1;
    v->bmiHeader.biSizeImage = bytesOf(f);
    t->majortype = MEDIATYPE_Video;
    t->subtype = f.nv12 ? kNV12 : kYUY2;
    t->bFixedSizeSamples = TRUE;
    t->lSampleSize = bytesOf(f);
    t->formattype = FORMAT_VideoInfo;
    t->cbFormat = sizeof(VIDEOINFOHEADER);
    t->pbFormat = (BYTE*)v;
    return true;
}
AM_MEDIA_TYPE* newType(const Format& f) {
    auto* t = (AM_MEDIA_TYPE*)CoTaskMemAlloc(sizeof(AM_MEDIA_TYPE));
    if (t && !fillType(f, t)) { CoTaskMemFree(t); t = nullptr; }
    return t;
}
// Which of our formats a media type asks for; -1 if none. *width is the row length in pixels.
int findFormat(const AM_MEDIA_TYPE* t, LONG* width = nullptr) {
    if (!t || !IsEqualGUID(t->majortype, MEDIATYPE_Video) || !IsEqualGUID(t->formattype, FORMAT_VideoInfo) ||
        t->cbFormat < sizeof(VIDEOINFOHEADER) || !t->pbFormat) return -1;
    const bool nv12 = IsEqualGUID(t->subtype, kNV12);
    if (!nv12 && !IsEqualGUID(t->subtype, kYUY2)) return -1;
    const auto* v = (const VIDEOINFOHEADER*)t->pbFormat;
    const LONG h = labs(v->bmiHeader.biHeight);
    const LONG pic = v->rcSource.right > v->rcSource.left ? v->rcSource.right - v->rcSource.left : v->bmiHeader.biWidth;
    for (int i = 0; i < kFormatCount; ++i)
        if (kFormats[i].nv12 == nv12 && (LONG)kFormats[i].z.h == h &&
            ((LONG)kFormats[i].z.w == v->bmiHeader.biWidth || (width && (LONG)kFormats[i].z.w == pic && v->bmiHeader.biWidth > pic))) {
            if (width) *width = v->bmiHeader.biWidth;
            return i;
        }
    return -1;
}

class Filter;

class Types final : public Counted, public IEnumMediaTypes {
public:
    Types(int only, int at) : only_(only), at_(at) {}
    STDMETHODIMP QueryInterface(REFIID i, void** p) override {
        if (!p) return E_POINTER;
        if (!IsEqualIID(i, IID_IUnknown) && !IsEqualIID(i, IID_IEnumMediaTypes)) { *p = nullptr; return E_NOINTERFACE; }
        *p = static_cast<IEnumMediaTypes*>(this); AddRef(); return S_OK;
    }
    COUNTED
    STDMETHODIMP Next(ULONG n, AM_MEDIA_TYPE** out, ULONG* got) override {
        if (!out || (n > 1 && !got)) return E_POINTER;
        ULONG k = 0;
        for (; k < n && at_ < count(); ++k, ++at_)
            if (!(out[k] = newType(kFormats[only_ >= 0 ? only_ : at_]))) break;
        if (got) *got = k;
        return k == n ? S_OK : S_FALSE;
    }
    STDMETHODIMP Skip(ULONG n) override { at_ += (int)n; if (at_ <= count()) return S_OK; at_ = count(); return S_FALSE; }
    STDMETHODIMP Reset() override { at_ = 0; return S_OK; }
    STDMETHODIMP Clone(IEnumMediaTypes** o) override { if (!o) return E_POINTER; *o = new (std::nothrow) Types(only_, at_); return *o ? S_OK : E_OUTOFMEMORY; }
private:
    int count() const { return only_ >= 0 ? 1 : kFormatCount; }
    int only_, at_;
};

class Pins final : public Counted, public IEnumPins {
public:
    Pins(IPin* p, int at) : pin_(p), at_(at) {}
    STDMETHODIMP QueryInterface(REFIID i, void** p) override {
        if (!p) return E_POINTER;
        if (!IsEqualIID(i, IID_IUnknown) && !IsEqualIID(i, IID_IEnumPins)) { *p = nullptr; return E_NOINTERFACE; }
        *p = static_cast<IEnumPins*>(this); AddRef(); return S_OK;
    }
    COUNTED
    STDMETHODIMP Next(ULONG n, IPin** out, ULONG* got) override {
        if (!out || (n > 1 && !got)) return E_POINTER;
        ULONG k = 0;
        if (n && !at_) { out[0] = pin_.get(); out[0]->AddRef(); at_ = 1; k = 1; }
        if (got) *got = k;
        return k == n ? S_OK : S_FALSE;
    }
    STDMETHODIMP Skip(ULONG n) override { if (!n) return S_OK; const bool ok = n == 1 && !at_; at_ = 1; return ok ? S_OK : S_FALSE; }
    STDMETHODIMP Reset() override { at_ = 0; return S_OK; }
    STDMETHODIMP Clone(IEnumPins** o) override { if (!o) return E_POINTER; *o = new (std::nothrow) Pins(pin_.get(), at_); return *o ? S_OK : E_OUTOFMEMORY; }
private:
    Ptr<IPin> pin_;
    int at_;
};

// The one output of the camera. It lives inside the filter and shares its reference count.
class Pin final : public IPin, public IAMStreamConfig, public IKsPropertySet, public IQualityControl {
public:
    explicit Pin(Filter* f) : filter_(f) {}
    ~Pin() { halt(); }

    STDMETHODIMP QueryInterface(REFIID i, void** p) override {
        if (!p) return E_POINTER;
        if (IsEqualIID(i, IID_IUnknown) || IsEqualIID(i, IID_IPin)) *p = static_cast<IPin*>(this);
        else if (IsEqualIID(i, IID_IAMStreamConfig)) *p = static_cast<IAMStreamConfig*>(this);
        else if (IsEqualIID(i, IID_IKsPropertySet)) *p = static_cast<IKsPropertySet*>(this);
        else if (IsEqualIID(i, IID_IQualityControl)) *p = static_cast<IQualityControl*>(this);
        else { *p = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // ---- IPin
    STDMETHODIMP Connect(IPin* to, const AM_MEDIA_TYPE* want) override;
    STDMETHODIMP ReceiveConnection(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }
    STDMETHODIMP Disconnect() override;
    STDMETHODIMP ConnectedTo(IPin** p) override {
        if (!p) return E_POINTER;
        Guard l(m_);
        *p = peer_.get();
        if (!*p) return VFW_E_NOT_CONNECTED;
        (*p)->AddRef();
        return S_OK;
    }
    STDMETHODIMP ConnectionMediaType(AM_MEDIA_TYPE* t) override {
        if (!t) return E_POINTER;
        Guard l(m_);
        if (!peer_) { ZeroMemory(t, sizeof *t); return VFW_E_NOT_CONNECTED; }
        return fillType(kFormats[format_], t) ? S_OK : E_OUTOFMEMORY;
    }
    STDMETHODIMP QueryPinInfo(PIN_INFO* i) override;
    STDMETHODIMP QueryDirection(PIN_DIRECTION* d) override { if (!d) return E_POINTER; *d = PINDIR_OUTPUT; return S_OK; }
    STDMETHODIMP QueryId(LPWSTR* id) override {
        if (!id) return E_POINTER;
        *id = (LPWSTR)CoTaskMemAlloc(sizeof L"Capture");
        if (!*id) return E_OUTOFMEMORY;
        memcpy(*id, L"Capture", sizeof L"Capture");
        return S_OK;
    }
    STDMETHODIMP QueryAccept(const AM_MEDIA_TYPE* t) override { return findFormat(t) >= 0 ? S_OK : S_FALSE; }
    STDMETHODIMP EnumMediaTypes(IEnumMediaTypes** e) override {
        if (!e) return E_POINTER;
        Guard l(m_);
        *e = new (std::nothrow) Types(chosen_, 0);
        return *e ? S_OK : E_OUTOFMEMORY;
    }
    STDMETHODIMP QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
    STDMETHODIMP EndOfStream() override { return E_UNEXPECTED; }
    STDMETHODIMP BeginFlush() override { return E_UNEXPECTED; }
    STDMETHODIMP EndFlush() override { return E_UNEXPECTED; }
    STDMETHODIMP NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override { return S_OK; }

    // ---- IAMStreamConfig: how apps list and choose the picture size
    STDMETHODIMP SetFormat(AM_MEDIA_TYPE* t) override;
    STDMETHODIMP GetFormat(AM_MEDIA_TYPE** t) override {
        if (!t) return E_POINTER;
        Guard l(m_);
        *t = newType(kFormats[peer_ ? format_ : chosen_ >= 0 ? chosen_ : 0]);
        return *t ? S_OK : E_OUTOFMEMORY;
    }
    STDMETHODIMP GetNumberOfCapabilities(int* n, int* size) override {
        if (!n || !size) return E_POINTER;
        *n = kFormatCount; *size = sizeof(VIDEO_STREAM_CONFIG_CAPS);
        return S_OK;
    }
    STDMETHODIMP GetStreamCaps(int i, AM_MEDIA_TYPE** t, BYTE* caps) override {
        if (!t || !caps) return E_POINTER;
        if (i < 0) return E_INVALIDARG;
        if (i >= kFormatCount) return S_FALSE;
        const Format& f = kFormats[i];
        if (!(*t = newType(f))) return E_OUTOFMEMORY;
        VIDEO_STREAM_CONFIG_CAPS c{};
        const SIZE z = {(LONG)f.z.w, (LONG)f.z.h};
        c.guid = FORMAT_VideoInfo;
        c.InputSize = c.MinCroppingSize = c.MaxCroppingSize = c.MinOutputSize = c.MaxOutputSize = z;
        c.CropGranularityX = c.CropGranularityY = c.CropAlignX = c.CropAlignY = 1;
        c.OutputGranularityX = c.OutputGranularityY = 1;
        c.MinFrameInterval = c.MaxFrameInterval = kFrameTime;
        c.MinBitsPerSecond = c.MaxBitsPerSecond = (LONG)(bytesOf(f) * 8 * kFps);
        memcpy(caps, &c, sizeof c);
        return S_OK;
    }

    // ---- IKsPropertySet: says "this is a capture pin"
    STDMETHODIMP Set(REFGUID, DWORD, void*, DWORD, void*, DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP Get(REFGUID set, DWORD id, void*, DWORD, void* data, DWORD size, DWORD* got) override {
        if (!IsEqualGUID(set, kPropPin)) return E_PROP_SET_UNSUPPORTED;
        if (id != AMPROPERTY_PIN_CATEGORY) return E_PROP_ID_UNSUPPORTED;
        if (!data && !got) return E_POINTER;
        if (got) *got = sizeof(GUID);
        if (!data) return S_OK;
        if (size < sizeof(GUID)) return E_UNEXPECTED;
        *(GUID*)data = kPinCapture;
        return S_OK;
    }
    STDMETHODIMP QuerySupported(REFGUID set, DWORD id, DWORD* s) override {
        if (!IsEqualGUID(set, kPropPin)) return E_PROP_SET_UNSUPPORTED;
        if (id != AMPROPERTY_PIN_CATEGORY) return E_PROP_ID_UNSUPPORTED;
        if (s) *s = KSPROPERTY_SUPPORT_GET;
        return S_OK;
    }
    STDMETHODIMP Notify(IBaseFilter*, Quality) override { return S_OK; } // a live camera cannot slow down
    STDMETHODIMP SetSink(IQualityControl*) override { return S_OK; }

    // ---- called by the filter
    HRESULT ready();            // stopped -> paused
    void run(REFERENCE_TIME t) { { Guard l(w_); begin_ = t; running_ = true; } wake_.all(); }
    void rest() { Guard l(w_); running_ = false; }
    void halt();                // anything -> stopped

private:
    HRESULT tryConnect(IPin* to, int format);
    void loop(Ptr<IMemInputPin> in, Ptr<IMemAllocator> pool, int format);

    Filter* const filter_;
    Mutex m_;    // connection
    Ptr<IPin> peer_;
    Ptr<IMemInputPin> input_;
    Ptr<IMemAllocator> pool_;
    int format_ = 0, chosen_ = -1;
    PipeReader reader_;
    Mutex w_;              // the delivery thread
    Signal wake_;
    bool running_ = false, quit_ = false;
    REFERENCE_TIME begin_ = 0;
    Thread worker_;
};

class Filter final : public Counted, public IBaseFilter, public IAMFilterMiscFlags {
public:
    Filter() : pin_(this) {}
    STDMETHODIMP QueryInterface(REFIID i, void** p) override {
        if (!p) return E_POINTER;
        if (IsEqualIID(i, IID_IUnknown) || IsEqualIID(i, IID_IPersist) || IsEqualIID(i, IID_IMediaFilter) || IsEqualIID(i, IID_IBaseFilter)) *p = static_cast<IBaseFilter*>(this);
        else if (IsEqualIID(i, IID_IAMFilterMiscFlags)) *p = static_cast<IAMFilterMiscFlags*>(this);
        else { *p = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    COUNTED
    STDMETHODIMP GetClassID(CLSID* c) override { if (!c) return E_POINTER; *c = kClsid; return S_OK; }

    STDMETHODIMP Stop() override {
        Guard l(m_);
        if (state_ != State_Stopped) pin_.halt();
        state_ = State_Stopped;
        return S_OK;
    }
    STDMETHODIMP Pause() override {
        Guard l(m_);
        if (state_ == State_Stopped) { HRESULT hr = pin_.ready(); if (FAILED(hr)) return hr; }
        else pin_.rest();
        state_ = State_Paused;
        return S_OK;
    }
    STDMETHODIMP Run(REFERENCE_TIME t) override {
        Guard l(m_);
        if (state_ == State_Stopped) { HRESULT hr = Pause(); if (FAILED(hr)) return hr; }
        pin_.run(t);
        state_ = State_Running;
        return S_OK;
    }
    STDMETHODIMP GetState(DWORD, FILTER_STATE* s) override {
        if (!s) return E_POINTER;
        Guard l(m_);
        *s = state_;
        return state_ == State_Paused ? VFW_S_CANT_CUE : S_OK; // a live camera has no picture while paused
    }
    STDMETHODIMP SetSyncSource(IReferenceClock* c) override { Guard l(c_); clock_ = Ptr<IReferenceClock>(c); return S_OK; }
    STDMETHODIMP GetSyncSource(IReferenceClock** c) override { if (!c) return E_POINTER; *c = clock().detach(); return S_OK; }
    STDMETHODIMP EnumPins(IEnumPins** e) override { if (!e) return E_POINTER; *e = new (std::nothrow) Pins(&pin_, 0); return *e ? S_OK : E_OUTOFMEMORY; }
    STDMETHODIMP FindPin(LPCWSTR id, IPin** p) override {
        if (!p) return E_POINTER;
        *p = nullptr;
        if (!id || wcscmp(id, L"Capture")) return VFW_E_NOT_FOUND;
        *p = &pin_; pin_.AddRef();
        return S_OK;
    }
    STDMETHODIMP QueryFilterInfo(FILTER_INFO* i) override {
        if (!i) return E_POINTER;
        Guard l(m_);
        wcscpy(i->achName, name_);
        if ((i->pGraph = graph_)) graph_->AddRef();
        return S_OK;
    }
    STDMETHODIMP JoinFilterGraph(IFilterGraph* g, LPCWSTR name) override {
        Guard l(m_);
        graph_ = g; // not counted: the graph owns the filter
        lstrcpynW(name_, name ? name : L"", MAX_FILTER_NAME);
        return S_OK;
    }
    STDMETHODIMP QueryVendorInfo(LPWSTR*) override { return E_NOTIMPL; }
    STDMETHODIMP_(ULONG) GetMiscFlags() override { return AM_FILTER_MISC_FLAGS_IS_SOURCE; }

    Ptr<IReferenceClock> clock() { Guard l(c_); return clock_; }
    bool stopped() { Guard l(m_); return state_ == State_Stopped; }
    IFilterGraph* graph() { return graph_; }

private:
    Mutex m_;
    Mutex c_;
    FILTER_STATE state_ = State_Stopped;
    Ptr<IReferenceClock> clock_;
    IFilterGraph* graph_ = nullptr;
    wchar_t name_[MAX_FILTER_NAME] = L"";
    Pin pin_;
};

STDMETHODIMP_(ULONG) Pin::AddRef() { return filter_->AddRef(); }
STDMETHODIMP_(ULONG) Pin::Release() { return filter_->Release(); }

STDMETHODIMP Pin::QueryPinInfo(PIN_INFO* i) {
    if (!i) return E_POINTER;
    i->pFilter = filter_; filter_->AddRef();
    i->dir = PINDIR_OUTPUT;
    wcscpy(i->achName, L"Capture");
    return S_OK;
}

HRESULT Pin::tryConnect(IPin* to, int format) {
    AM_MEDIA_TYPE t;
    if (!fillType(kFormats[format], &t)) return E_OUTOFMEMORY;
    Ptr<IMemInputPin> in;
    HRESULT hr = to->QueryInterface(IID_IMemInputPin, (void**)in.out());
    if (SUCCEEDED(hr)) { peer_ = Ptr<IPin>(to); format_ = format; hr = to->ReceiveConnection(this, &t); }
    freeType(t);
    if (FAILED(hr)) { peer_.reset(); return hr; }
    // Agree on the buffers: the other side's if it has any, otherwise the standard ones.
    ALLOCATOR_PROPERTIES want{}, got{};
    in->GetAllocatorRequirements(&want);
    if (want.cBuffers < 4) want.cBuffers = 4;
    if (want.cbBuffer < (long)bytesOf(kFormats[format])) want.cbBuffer = (long)bytesOf(kFormats[format]);
    if (want.cbAlign < 1) want.cbAlign = 1;
    Ptr<IMemAllocator> pool;
    for (int own = 0; own < 2; ++own) {
        hr = own ? CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER, IID_IMemAllocator, (void**)pool.out()) : in->GetAllocator(pool.out());
        if (FAILED(hr) || !pool) { hr = FAILED(hr) ? hr : E_FAIL; continue; }
        hr = pool->SetProperties(&want, &got);
        if (SUCCEEDED(hr) && got.cbBuffer < want.cbBuffer) hr = VFW_E_BUFFER_OVERFLOW;
        if (SUCCEEDED(hr)) hr = in->NotifyAllocator(pool.get(), FALSE);
        if (SUCCEEDED(hr)) break;
    }
    if (FAILED(hr)) { to->Disconnect(); peer_.reset(); return hr; }
    input_ = in; pool_ = pool;
    return S_OK;
}

STDMETHODIMP Pin::Connect(IPin* to, const AM_MEDIA_TYPE* want) {
    if (!to) return E_POINTER;
    if (!filter_->stopped()) return VFW_E_NOT_STOPPED;
    Guard l(m_);
    if (peer_) return VFW_E_ALREADY_CONNECTED;
    PIN_DIRECTION d;
    if (FAILED(to->QueryDirection(&d)) || d != PINDIR_INPUT) return VFW_E_INVALID_DIRECTION;
    const bool exact = want && !IsEqualGUID(want->formattype, GUID_NULL) && want->cbFormat;
    if (exact) {
        const int f = findFormat(want);
        return f < 0 ? VFW_E_TYPE_NOT_ACCEPTED : tryConnect(to, f);
    }
    HRESULT hr = VFW_E_NO_ACCEPTABLE_TYPES;
    for (int i = 0; i < kFormatCount; ++i) {
        if (chosen_ >= 0 && i != chosen_) continue;
        if (want) { // partly described
            if (!IsEqualGUID(want->majortype, GUID_NULL) && !IsEqualGUID(want->majortype, MEDIATYPE_Video)) return VFW_E_TYPE_NOT_ACCEPTED;
            if (!IsEqualGUID(want->subtype, GUID_NULL) && !IsEqualGUID(want->subtype, kFormats[i].nv12 ? kNV12 : kYUY2)) continue;
        }
        if (SUCCEEDED(tryConnect(to, i))) return S_OK;
    }
    return hr;
}

STDMETHODIMP Pin::Disconnect() {
    if (!filter_->stopped()) return VFW_E_NOT_STOPPED;
    Guard l(m_);
    if (!peer_) return S_FALSE;
    if (pool_) pool_->Decommit();
    pool_.reset(); input_.reset(); peer_.reset();
    return S_OK;
}

STDMETHODIMP Pin::SetFormat(AM_MEDIA_TYPE* t) {
    if (!filter_->stopped()) return VFW_E_NOT_STOPPED;
    Ptr<IPin> peer;
    {
        Guard l(m_);
        if (!t) { chosen_ = -1; return S_OK; }
        const int f = findFormat(t);
        if (f < 0) return VFW_E_INVALIDMEDIATYPE;
        if (peer_ && f != format_) peer = peer_;
        chosen_ = f;
    }
    if (peer && filter_->graph()) return filter_->graph()->Reconnect(this);
    return S_OK;
}

HRESULT Pin::ready() {
    Guard l(m_);
    if (!peer_) return S_OK; // nobody is watching
    HRESULT hr = pool_->Commit();
    if (FAILED(hr)) return hr;
    { Guard w(w_); running_ = quit_ = false; }
    reader_.start(kFormats[format_].z.w, kFormats[format_].z.h);
    Ptr<IMemInputPin> in = input_;
    Ptr<IMemAllocator> pool = pool_;
    const int format = format_;
    worker_ = Thread([this, in, pool, format] { loop(in, pool, format); });
    return S_OK;
}

void Pin::halt() {
    { Guard w(w_); quit_ = true; running_ = false; }
    wake_.all();
    { Guard l(m_); if (pool_) pool_->Decommit(); } // frees a thread waiting for a buffer
    if (worker_.joinable()) worker_.join();
    reader_.stop();
}

void copyPicture(const uint8_t* src, const Format& f, LONG width, BYTE* dst) {
    const size_t w = f.z.w, h = f.z.h;
    const uint8_t* uv = src + w * h;
    if (f.nv12) {
        for (size_t y = 0; y < h; ++y) memcpy(dst + y * width, src + y * w, w);
        for (size_t y = 0; y < h / 2; ++y) memcpy(dst + (h + y) * width, uv + y * w, w);
        return;
    }
    for (size_t y = 0; y < h; ++y) {
        const uint8_t *l = src + y * w, *c = uv + y / 2 * w;
        uint8_t* o = dst + y * width * 2;
        for (size_t x = 0; x < w; x += 2, o += 4) { o[0] = l[x]; o[1] = c[x]; o[2] = l[x + 1]; o[3] = c[x + 1]; }
    }
}

void Pin::loop(Ptr<IMemInputPin> in, Ptr<IMemAllocator> pool, int format) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    LARGE_INTEGER hz, tick;
    QueryPerformanceFrequency(&hz);
    const auto clock = [&] { QueryPerformanceCounter(&tick); return tick.QuadPart; };
    const LONGLONG step = hz.QuadPart / kFps;
    LONGLONG next = clock();
    const Format& f = kFormats[format];
    LONG width = (LONG)f.z.w;
    bool first = true;
    REFERENCE_TIME last = -1;
    LONGLONG count = 0;
    timeBeginPeriod(1);
    w_.lock();
    while (!quit_) {
        if (!running_) { wake_.wait(w_); next = clock(); continue; }
        const LONGLONG early = next - clock();
        if (early > 0) { wake_.wait(w_, (DWORD)(early * 1000 / hz.QuadPart) + 1); continue; }
        next += step;
        if (clock() > next + step) next = clock() + step;
        const REFERENCE_TIME begin = begin_;
        w_.unlock();
        Ptr<IMediaSample> s;
        HRESULT hr = pool->GetBuffer(s.out(), nullptr, nullptr, 0);
        BYTE* dst = nullptr;
        if (SUCCEEDED(hr)) hr = s->GetPointer(&dst);
        if (SUCCEEDED(hr)) {
            AM_MEDIA_TYPE* t = nullptr;
            if (s->GetMediaType(&t) == S_OK && t) { // a video window may ask for wider rows
                LONG w = 0;
                if (findFormat(t, &w) == format) width = w;
                freeType(*t); CoTaskMemFree(t);
            }
            const LONG need = f.nv12 ? width * (LONG)f.z.h * 3 / 2 : width * 2 * (LONG)f.z.h;
            if (s->GetSize() < need) width = (LONG)f.z.w;
            reader_.withFrame([&](const uint8_t* src) { copyPicture(src, f, width, dst); });
            s->SetActualDataLength(f.nv12 ? width * (LONG)f.z.h * 3 / 2 : width * 2 * (LONG)f.z.h);
            REFERENCE_TIME now = 0;
            Ptr<IReferenceClock> c = filter_->clock();
            if (c && SUCCEEDED(c->GetTime(&now))) now -= begin; else now = count * kFrameTime;
            if (now < 0) now = 0;
            if (now <= last) now = last + 1;
            last = now;
            REFERENCE_TIME end = now + kFrameTime;
            LONGLONG from = count, to = ++count;
            s->SetTime(&now, &end);
            s->SetMediaTime(&from, &to);
            s->SetSyncPoint(TRUE);
            s->SetPreroll(FALSE);
            s->SetDiscontinuity(first);
            first = false;
            hr = in->Receive(s.get());
        }
        s.reset();
        w_.lock();
        // Stopping, flushing or an app that is busy: wait a moment and look again.
        if (hr != S_OK && !quit_) wake_.wait(w_, 30);
    }
    w_.unlock();
    timeEndPeriod(1);
    in.reset(); pool.reset();
    CoUninitialize();
}

class Factory final : public Counted, public IClassFactory {
public:
    STDMETHODIMP QueryInterface(REFIID i, void** p) override {
        if (!p) return E_POINTER;
        if (!IsEqualIID(i, IID_IUnknown) && !IsEqualIID(i, IID_IClassFactory)) { *p = nullptr; return E_NOINTERFACE; }
        *p = static_cast<IClassFactory*>(this); AddRef(); return S_OK;
    }
    COUNTED
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID i, void** p) override {
        if (!p) return E_POINTER;
        *p = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        Filter* f = new (std::nothrow) Filter();
        if (!f) return E_OUTOFMEMORY;
        HRESULT hr = f->QueryInterface(i, p);
        f->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL on) override { on ? ++g_refs : --g_refs; return S_OK; }
};

#ifdef _WIN64
// ---------------------------------------------------------------- setup and removal
const wchar_t kFile64[] = L"CamvoyCamera10.dll", kFile32[] = L"CamvoyCamera10x86.dll";

struct Path {
    wchar_t s[1024] = L"";
    Path() = default;
    Path(const wchar_t* a, const wchar_t* b = L"", const wchar_t* c = L"", const wchar_t* d = L"") { for (auto* p : {a, b, c, d}) add(p); }
    void add(const wchar_t* p) {
        const size_t have = wcslen(s), more = wcslen(p);
        if (have + more < 1024) memcpy(s + have, p, (more + 1) * 2); else s[0] = 0;
    }
};
Path homeFolder() {
    PWSTR p = nullptr;
    Path r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &p))) r = Path(p, L"\\Camvoy");
    CoTaskMemFree(p);
    return r;
}
Path moduleFolder() {
    Path r;
    const DWORD n = GetModuleFileNameW(g_module, r.s, 1024);
    wchar_t* cut = n && n < 1024 ? wcsrchr(r.s, L'\\') : r.s;
    if (cut) *cut = 0;
    return r;
}
HRESULT lastError() { const DWORD e = GetLastError(); return HRESULT_FROM_WIN32(e ? e : ERROR_GEN_FAILURE); }

void discard(const Path& path) { // a file in use can still be renamed, and goes at the next restart
    wchar_t tick[32];
    _snwprintf(tick, 32, L".%lu.old", (unsigned long)GetTickCount());
    const Path old(path.s, tick);
    if (!MoveFileExW(path.s, old.s, 0)) return;
    if (!DeleteFileW(old.s)) MoveFileExW(old.s, nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
}
HRESULT place(const Path& from, const Path& to) {
    discard(to);
    return CopyFileW(from.s, to.s, FALSE) ? S_OK : lastError();
}
LONG put(HKEY k, const wchar_t* name, const wchar_t* v) { return RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v, (DWORD)(wcslen(v) + 1) * 2); }
LONG open(const Path& path, REGSAM view, HKEY* k) { return RegCreateKeyExW(HKEY_LOCAL_MACHINE, path.s, 0, nullptr, 0, KEY_WRITE | view, nullptr, k, nullptr); }
const wchar_t kRoot[] = L"Software\\Classes\\CLSID\\";
Path classKey() { return Path(kRoot, kClsidStr); }
Path serverKey() { return Path(kRoot, kClsidStr, L"\\InprocServer32"); }
Path deviceKey() { return Path(kRoot, kCategory, L"\\Instance\\", kClsidStr); }

// What the filter offers, in the layout DirectShow keeps in the registry (one capture pin, two formats).
struct FilterData { DWORD d[18]; GUID g[3]; };
static_assert(sizeof(FilterData) == 120, "layout");
FilterData filterData() {
    return {{2, MERIT_DO_NOT_USE, 1, 0,
             0x33697030, REG_PINFLAG_B_OUTPUT, 0, 2, 0, 0,
             0x33797430, 0, 72, 88, 0x33797431, 0, 72, 104},
            {MEDIATYPE_Video, kNV12, kYUY2}};
}
HRESULT writeKeys(const Path& dll, REGSAM view) {
    HKEY k = nullptr;
    LONG e = open(classKey(), view, &k);
    if (!e) { e = put(k, nullptr, kName); RegCloseKey(k); }
    if (!e && !(e = open(serverKey(), view, &k))) {
        e = put(k, nullptr, dll.s);
        if (!e) e = put(k, L"ThreadingModel", L"Both");
        RegCloseKey(k);
    }
    if (!e && !(e = open(deviceKey(), view, &k))) {
        const FilterData data = filterData();
        e = put(k, L"FriendlyName", kName);
        if (!e) e = put(k, L"CLSID", kClsidStr);
        if (!e) e = RegSetValueExW(k, L"FilterData", 0, REG_BINARY, (const BYTE*)&data, sizeof data);
        RegCloseKey(k);
    }
    return HRESULT_FROM_WIN32(e);
}
void eraseKeys(REGSAM view) {
    RegDeleteKeyExW(HKEY_LOCAL_MACHINE, deviceKey().s, view, 0);
    RegDeleteKeyExW(HKEY_LOCAL_MACHINE, serverKey().s, view, 0);
    RegDeleteKeyExW(HKEY_LOCAL_MACHINE, classKey().s, view, 0);
}
#endif

} // namespace

// Built without exceptions: running out of memory ends the call app's camera, not with a throw
// through somebody else's program. These replace the large standard versions.
void* operator new(size_t n) { void* p = malloc(n ? n : 1); if (!p) abort(); return p; }
void* operator new(size_t n, const std::nothrow_t&) noexcept { return malloc(n ? n : 1); }
void operator delete(void* p) noexcept { free(p); }
void operator delete(void* p, size_t) noexcept { free(p); }
namespace std { void __throw_length_error(const char*) { abort(); } void __throw_bad_alloc() { abort(); } void __throw_bad_array_new_length() { abort(); } }

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID) {
    if (why == DLL_PROCESS_ATTACH) { g_module = h; DisableThreadLibraryCalls(h); }
    return TRUE;
}
STDAPI DllCanUnloadNow() { return g_refs == 0 ? S_OK : S_FALSE; }
STDAPI DllGetClassObject(REFCLSID c, REFIID i, LPVOID* p) {
    if (!p) return E_POINTER;
    *p = nullptr;
    if (!IsEqualCLSID(c, kClsid)) return CLASS_E_CLASSNOTAVAILABLE;
    Factory* f = new (std::nothrow) Factory();
    if (!f) return E_OUTOFMEMORY;
    HRESULT hr = f->QueryInterface(i, p);
    f->Release();
    return hr;
}
#ifdef _WIN64
STDAPI DllUnregisterServer() {
    eraseKeys(KEY_WOW64_64KEY);
    eraseKeys(KEY_WOW64_32KEY);
    const Path to = homeFolder();
    if (!to.s[0]) return E_FAIL;
    discard(Path(to.s, L"\\", kFile64));
    discard(Path(to.s, L"\\", kFile32));
    RemoveDirectoryW(to.s); // only if nothing else is in it
    return S_OK;
}
STDAPI DllRegisterServer() {
    const Path from = moduleFolder(), to = homeFolder();
    if (!from.s[0] || !to.s[0]) return E_FAIL;
    if (_wcsicmp(from.s, to.s)) {
        if (!CreateDirectoryW(to.s, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return lastError();
        HRESULT hr = place(Path(from.s, L"\\", kFile64), Path(to.s, L"\\", kFile64));
        if (SUCCEEDED(hr)) hr = place(Path(from.s, L"\\", kFile32), Path(to.s, L"\\", kFile32));
        if (FAILED(hr)) return hr;
    }
    HRESULT hr = writeKeys(Path(to.s, L"\\", kFile64), KEY_WOW64_64KEY);
    if (SUCCEEDED(hr)) hr = writeKeys(Path(to.s, L"\\", kFile32), KEY_WOW64_32KEY);
    if (FAILED(hr)) DllUnregisterServer();
    return hr;
}
#else
STDAPI DllRegisterServer() { return E_NOTIMPL; } // the 64-bit file sets up both
STDAPI DllUnregisterServer() { return E_NOTIMPL; }
#endif
