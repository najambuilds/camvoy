// Small stand-ins for the standard thread types, built straight on Windows. The Windows 10
// component is loaded into other people's programs, so it should be small and pull in very little.
#pragma once
#include <windows.h>
#include <cstdlib>
#include <new>
#define CB_LITE

namespace {

class Mutex { // the same thread may take it again
public:
    Mutex() { InitializeCriticalSection(&c_); }
    ~Mutex() { DeleteCriticalSection(&c_); }
    Mutex(const Mutex&) = delete;
    Mutex& operator=(const Mutex&) = delete;
    void lock() { EnterCriticalSection(&c_); }
    void unlock() { LeaveCriticalSection(&c_); }
    CRITICAL_SECTION* raw() { return &c_; }
private:
    CRITICAL_SECTION c_;
};
class Guard {
public:
    explicit Guard(Mutex& m) : m_(m) { m_.lock(); }
    ~Guard() { m_.unlock(); }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
private:
    Mutex& m_;
};
class Signal {
public:
    Signal() { InitializeConditionVariable(&v_); }
    void all() { WakeAllConditionVariable(&v_); }
    void wait(Mutex& m, DWORD ms = INFINITE) { SleepConditionVariableCS(&v_, m.raw(), ms); }
private:
    CONDITION_VARIABLE v_;
};
class Thread {
public:
    Thread() = default;
    template <class F> explicit Thread(F f) {
        F* p = new (std::nothrow) F(static_cast<F&&>(f));
        if (p && !(h_ = CreateThread(nullptr, 0, &go<F>, p, 0, nullptr))) delete p;
    }
    Thread(Thread&& o) noexcept : h_(o.h_) { o.h_ = nullptr; }
    Thread& operator=(Thread&& o) noexcept { HANDLE t = h_; h_ = o.h_; o.h_ = t; return *this; }
    ~Thread() { if (h_) CloseHandle(h_); }
    bool joinable() const { return h_ != nullptr; }
    void join() { WaitForSingleObject(h_, INFINITE); CloseHandle(h_); h_ = nullptr; }
private:
    template <class F> static DWORD WINAPI go(LPVOID p) { F* f = static_cast<F*>(p); (*f)(); delete f; return 0; }
    HANDLE h_ = nullptr;
};

} // namespace
