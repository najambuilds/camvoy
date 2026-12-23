// Drives the camera component the way the Windows camera service does.
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <atomic>
#include <vector>
#include "protocol.h"
#define CHECK(x) do { HRESULT _h = (x); if (FAILED(_h)) { printf("FAIL line %d hr=0x%08lx %s\n", __LINE__, (unsigned long)_h, #x); fflush(stdout); return 1; } } while (0)
std::atomic<bool> stopPipe{false};
static void server() { // stands in for the Camvoy app
    while (!stopPipe) {
        HANDLE p = CreateNamedPipeW(CB_PIPE_NAME, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 4, 1 << 20, 4096, 0, nullptr);
        if (!ConnectNamedPipe(p, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) { CloseHandle(p); continue; }
        PipeHeader r{}; DWORD n = 0;
        ReadFile(p, &r, sizeof r, &n, nullptr);
        printf("  app side: component asked for %ux%u at %u fps (magic %s)\n", r.width, r.height, r.extra, r.magic == kReqMagic ? "ok" : "BAD"); fflush(stdout);
        std::vector<uint8_t> f(r.width * r.height * 3 / 2);
        for (int i = 0; !stopPipe; ++i) {
            memset(f.data(), 60 + i % 100, r.width * r.height); memset(f.data() + r.width * r.height, 90, r.width * r.height / 2);
            PipeHeader h{kFrameMagic, r.width, r.height, (uint32_t)f.size()};
            if (!WriteFile(p, &h, sizeof h, &n, nullptr) || !WriteFile(p, f.data(), (DWORD)f.size(), &n, nullptr)) break;
            Sleep(33);
        }
        DisconnectNamedPipe(p); CloseHandle(p);
    }
}
static int session(IMFMediaSource* src, DWORD typeIndex, int frames, bool expectLive) {
    IMFPresentationDescriptor* pd; CHECK(src->CreatePresentationDescriptor(&pd));
    BOOL sel; IMFStreamDescriptor* sd; CHECK(pd->GetStreamDescriptorByIndex(0, &sel, &sd));
    IMFMediaTypeHandler* th; CHECK(sd->GetMediaTypeHandler(&th));
    DWORD count; CHECK(th->GetMediaTypeCount(&count));
    IMFMediaType* mt; CHECK(th->GetMediaTypeByIndex(typeIndex, &mt)); CHECK(th->SetCurrentMediaType(mt));
    UINT64 fs; CHECK(mt->GetUINT64(MF_MT_FRAME_SIZE, &fs)); GUID sub; mt->GetGUID(MF_MT_SUBTYPE, &sub);
    printf("format %lu of %lu: %ux%u %c%c%c%c\n", typeIndex, count, (UINT32)(fs >> 32), (UINT32)fs, (int)(sub.Data1 & 255), (int)(sub.Data1 >> 8 & 255), (int)(sub.Data1 >> 16 & 255), (int)(sub.Data1 >> 24));
    PROPVARIANT v; PropVariantInit(&v); CHECK(src->Start(pd, nullptr, &v));
    IMFMediaStream* st = nullptr; bool started = false;
    while (!started) {
        IMFMediaEvent* e; CHECK(src->GetEvent(0, &e)); MediaEventType t; e->GetType(&t);
        if (t == MENewStream || t == MEUpdatedStream) { PROPVARIANT s; e->GetValue(&s); s.punkVal->QueryInterface(IID_IMFMediaStream, (void**)&st); PropVariantClear(&s); }
        if (t == MESourceStarted) started = true;
        e->Release();
    }
    if (!st) { printf("FAIL no stream\n"); return 1; }
    if (expectLive) Sleep(500);
    ULONGLONG t0 = GetTickCount64(); int got = 0, live = 0, first = -1, last = -1;
    while (got < frames) {
        CHECK(st->RequestSample(nullptr));
        for (;;) {
            IMFMediaEvent* e; CHECK(st->GetEvent(0, &e)); MediaEventType t; e->GetType(&t);
            if (t == MEError) { HRESULT h; e->GetStatus(&h); printf("FAIL stream error 0x%08lx\n", (unsigned long)h); return 1; }
            if (t != MEMediaSample) { e->Release(); continue; }
            PROPVARIANT s; e->GetValue(&s); IMFSample* sm; s.punkVal->QueryInterface(IID_IMFSample, (void**)&sm);
            IMFMediaBuffer* b; CHECK(sm->ConvertToContiguousBuffer(&b)); BYTE* d; DWORD len; CHECK(b->Lock(&d, nullptr, &len));
            const DWORD want = (UINT32)(fs >> 32) * (UINT32)fs * (sub.Data1 == '21VN' ? 3 : 4) / 2;
            if (len != want) { printf("FAIL size %lu want %lu\n", len, want); return 1; }
            int c = getenv("REALAPP") ? d[0] == 180 || d[1] == 128 && d[0] != 26 : d[1] == 90 || d[(UINT32)(fs >> 32) * (UINT32)fs + 1] == 90; live += c; if (first < 0) first = d[0]; last = d[0];
            if (got == frames - 1) { char n[64]; sprintf(n, "out_%lu.raw", typeIndex); FILE* f = fopen(n, "wb"); fwrite(d, 1, len, f); fclose(f); }
            b->Unlock(); b->Release(); sm->Release(); PropVariantClear(&s); e->Release(); break;
        }
        ++got;
    }
    ULONGLONG ms = GetTickCount64() - t0;
    printf("  %d pictures in %llu ms (%.1f a second), %d live, first %d last %d -> %s\n", got, ms, got * 1000.0 / ms, live, first, last, (live > 0) == expectLive ? "ok" : "FAIL"); fflush(stdout);
    CHECK(src->Stop()); st->Release(); mt->Release(); th->Release(); sd->Release(); pd->Release();
    return (live > 0) == expectLive ? 0 : 1;
}
int main() {
    CHECK(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); CHECK(MFStartup(MF_VERSION, MFSTARTUP_FULL));
    HMODULE m = LoadLibraryW(L"CamvoyCamera.dll"); if (!m) { printf("FAIL load %lu\n", GetLastError()); return 1; }
    auto get = (HRESULT(WINAPI*)(REFCLSID, REFIID, void**))(void*)GetProcAddress(m, "DllGetClassObject");
    auto can = (HRESULT(WINAPI*)())(void*)GetProcAddress(m, "DllCanUnloadNow");
    CLSID c; CLSIDFromString(CB_CLSID_STR, &c); IClassFactory* f; CHECK(get(c, IID_IClassFactory, (void**)&f));
    IMFActivate* a; CHECK(f->CreateInstance(nullptr, IID_IMFActivate, (void**)&a));
    IMFMediaSource* s; CHECK(a->ActivateObject(IID_IMFMediaSource, (void**)&s));
    int bad = 0;
    if (!getenv("REALAPP")) bad += session(s, 0, 20, false); // app closed: waiting card
    std::thread t; if (!getenv("REALAPP")) t = std::thread(server);
    bad += session(s, 0, 60, true);
    bad += session(s, 1, 45, true);
    bad += session(s, 3, 30, true);
    bad += session(s, 5, 30, true);            // YUY2 720p
    for (int i = 0; i < 8; ++i) bad += session(s, i % 3, 2, true) ; // rapid open and close
    CHECK(s->Shutdown()); s->Release();
    IMFMediaSource* s2; CHECK(a->ActivateObject(IID_IMFMediaSource, (void**)&s2)); // opened again by the next call
    bad += session(s2, 1, 10, true); s2->Shutdown(); s2->Release(); a->Release(); f->Release();
    printf("can unload: %s\n", can() == S_OK ? "yes" : "no (leak)"); if (can() != S_OK) ++bad;
    printf(bad ? "RESULT: %d problems\n" : "RESULT: all good\n", bad); fflush(stdout); stopPipe = true; ExitProcess(bad);
}
