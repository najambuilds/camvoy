// Shared by both webcam components: small COM helpers, the waiting card, and the reader that
// pulls finished pictures from the Camvoy app over its private named pipe.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstring>
#include <utility>
#include <vector>
#include "protocol.h"
#include "card.h"
#ifndef CB_LITE
#include <mutex>
#include <thread>
namespace {
using Mutex = std::mutex;
using Guard = std::lock_guard<std::mutex>;
using Thread = std::thread;
}
#endif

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
        { Guard l(m_); have_ = false; front_.assign(bytes_, 0); }
        drawCard(card_, w, h);
        quit_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (quit_) t_ = Thread([this] { run(); });
    }
    void stop() {
        if (quit_) SetEvent(quit_);
        if (t_.joinable()) t_.join();
        if (quit_) { CloseHandle(quit_); quit_ = nullptr; }
    }
    ~PipeReader() { stop(); }
    template <class F> void withFrame(F f) { // newest picture, or the waiting card
        Guard l(m_);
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
                    Guard l(m_);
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
    Mutex m_;
    std::vector<uint8_t> front_, card_;
    bool have_ = false;
    ULONGLONG when_ = 0;
    UINT32 w_ = 0, h_ = 0;
    size_t bytes_ = 0;
    HANDLE quit_ = nullptr, ev_ = nullptr;
    Thread t_;
};

} // namespace
