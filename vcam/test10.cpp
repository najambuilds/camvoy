// Uses the Windows 10 webcam the way call apps do: find it by name, choose a size, read pictures.
// Run it with Camvoy's "Test picture" on, or with --card when Camvoy is closed.
#include <windows.h>
#include <cguid.h>
#include <dshow.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#define CHECK(x) do { HRESULT _h = (x); if (FAILED(_h)) { printf("FAIL line %d hr=0x%08lx %s\n", __LINE__, (unsigned long)_h, #x); fflush(stdout); return 1; } } while (0)

struct __declspec(uuid("0579154A-2B53-4994-B0D0-E773148EFF85")) ISampleGrabberCB : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SampleCB(double, IMediaSample*) = 0;
    virtual HRESULT STDMETHODCALLTYPE BufferCB(double, BYTE*, long) = 0;
};
struct ISampleGrabber : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetOneShot(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMediaType(const AM_MEDIA_TYPE*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConnectedMediaType(AM_MEDIA_TYPE*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBufferSamples(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentBuffer(long*, long*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentSample(IMediaSample**) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCallback(ISampleGrabberCB*, long) = 0;
};
static const GUID kGrabber = {0xC1F400A0, 0x3F08, 0x11d3, {0x9F, 0x0B, 0x00, 0x60, 0x08, 0x03, 0x9E, 0x37}};
static const GUID kNull = {0xC1F400A4, 0x3F08, 0x11d3, {0x9F, 0x0B, 0x00, 0x60, 0x08, 0x03, 0x9E, 0x37}};
static const GUID kIGrabber = {0x6B652FFF, 0x11FE, 0x4fce, {0x92, 0xAD, 0x02, 0x66, 0xB5, 0xD7, 0xC7, 0x8F}};
static const GUID kCatCapture = {0xfb6c4281, 0x0353, 0x11d1, {0x90, 0x5f, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba}};

struct Counter : ISampleGrabberCB {
    std::atomic<int> n{0}, live{0}, bad{0}; std::atomic<long> size{0}, want{0}; double last = -1;
    STDMETHODIMP QueryInterface(REFIID, void** p) override { *p = this; return S_OK; }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP SampleCB(double t, IMediaSample* s) override {
        BYTE* b; s->GetPointer(&b); size = s->GetActualDataLength(); ++n;
        if (size != want || t < last) ++bad;
        last = t;
        if (b[0] != 26) ++live; // 26 is the grey of the waiting card
        return S_OK;
    }
    STDMETHODIMP BufferCB(double, BYTE*, long) override { return S_OK; }
};
static IBaseFilter* find() {
    ICreateDevEnum* de; IEnumMoniker* em = nullptr; IBaseFilter* f = nullptr;
    if (FAILED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, IID_ICreateDevEnum, (void**)&de))) return nullptr;
    if (de->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &em, 0) == S_OK) {
        IMoniker* m;
        while (!f && em->Next(1, &m, nullptr) == S_OK) {
            IPropertyBag* b; VARIANT v; VariantInit(&v);
            if (SUCCEEDED(m->BindToStorage(nullptr, nullptr, IID_IPropertyBag, (void**)&b))) {
                if (SUCCEEDED(b->Read(L"FriendlyName", &v, nullptr)) && !wcscmp(v.bstrVal, L"Camvoy Camera")) m->BindToObject(nullptr, nullptr, IID_IBaseFilter, (void**)&f);
                VariantClear(&v); b->Release();
            }
            m->Release();
        }
        em->Release();
    }
    de->Release();
    return f;
}
static int session(int format, bool expectLive, int ms, int cycles) {
    IBaseFilter* cam = find(); if (!cam) { printf("FAIL camera not found\n"); return 1; }
    IGraphBuilder* g; ICaptureGraphBuilder2* cb; IBaseFilter *grab, *sink; ISampleGrabber* sg; IMediaControl* mc; IAMStreamConfig* sc;
    CHECK(CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER, IID_IGraphBuilder, (void**)&g));
    CHECK(CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER, IID_ICaptureGraphBuilder2, (void**)&cb));
    CHECK(CoCreateInstance(kGrabber, nullptr, CLSCTX_INPROC_SERVER, IID_IBaseFilter, (void**)&grab));
    CHECK(CoCreateInstance(kNull, nullptr, CLSCTX_INPROC_SERVER, IID_IBaseFilter, (void**)&sink));
    CHECK(cb->SetFiltergraph(g)); CHECK(g->AddFilter(cam, L"cam")); CHECK(g->AddFilter(grab, L"grab")); CHECK(g->AddFilter(sink, L"sink"));
    CHECK(cb->FindInterface(&kCatCapture, &MEDIATYPE_Video, cam, IID_IAMStreamConfig, (void**)&sc));
    int count, bytes; CHECK(sc->GetNumberOfCapabilities(&count, &bytes));
    AM_MEDIA_TYPE* t; BYTE caps[256]; CHECK(sc->GetStreamCaps(format, &t, caps)); CHECK(sc->SetFormat(t));
    Counter c; c.want = (long)t->lSampleSize;
    const auto* v = (VIDEOINFOHEADER*)t->pbFormat; printf("format %d of %d: %ldx%ld %.4s  ", format, count, v->bmiHeader.biWidth, v->bmiHeader.biHeight, (char*)&v->bmiHeader.biCompression);
    CHECK(grab->QueryInterface(kIGrabber, (void**)&sg)); CHECK(sg->SetCallback(&c, 0));
    AM_MEDIA_TYPE any{}; any.majortype = MEDIATYPE_Video; CHECK(sg->SetMediaType(&any));
    CHECK(cb->RenderStream(&kCatCapture, &MEDIATYPE_Video, cam, grab, sink));
    CHECK(g->QueryInterface(IID_IMediaControl, (void**)&mc));
    for (int i = 0; i < cycles; ++i) {
        CHECK(mc->Run()); Sleep(ms); CHECK(mc->Pause()); Sleep(20); CHECK(mc->Run()); Sleep(ms / 4); CHECK(mc->Stop());
        c.last = -1;
    }
    const double secs = cycles * ms * 1.25 / 1000;
    const bool ok = c.n > 0 && !c.bad && (c.live > 0) == expectLive;
    printf("%d pictures, %.1f a second, %d live, %d bad -> %s\n", c.n.load(), c.n / secs, c.live.load(), c.bad.load(), ok ? "ok" : "FAIL"); fflush(stdout);
    CoTaskMemFree(t->pbFormat); CoTaskMemFree(t);
    sg->SetCallback(nullptr, 0); mc->Release(); sg->Release(); sc->Release();
    g->RemoveFilter(sink); g->RemoveFilter(grab); g->RemoveFilter(cam); cb->Release(); g->Release(); sink->Release(); grab->Release();
    const ULONG left = cam->Release(); if (left) { printf("FAIL %lu references left\n", left); return 1; }
    return ok ? 0 : 1;
}
int main(int argc, char** argv) {
    const bool live = !(argc > 1 && !strcmp(argv[1], "--card"));
    CHECK(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    int bad = 0;
    for (int f = 0; f < 8; ++f) bad += session(f, live, 1500, 1);
    for (int i = 0; i < 6; ++i) bad += session(i % 3, live, 400, 3); // quick open and close, start and stop
    HMODULE m = GetModuleHandleW(sizeof(void*) == 8 ? L"CamvoyCamera10.dll" : L"CamvoyCamera10x86.dll");
    if (m) { auto can = (HRESULT(WINAPI*)())(void*)GetProcAddress(m, "DllCanUnloadNow"); const bool yes = can() == S_OK; printf("can unload: %s\n", yes ? "yes" : "no (leak)"); bad += !yes; }
    printf(bad ? "RESULT: %d problems\n" : "RESULT: all good\n", bad);
    return bad;
}
