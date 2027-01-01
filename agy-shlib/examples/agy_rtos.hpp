#pragma once
/**
 * @file agy_rtos.hpp
 * @brief Portable C++20 RAII wrapper over µOS++ IIIe SMP RTOS primitives
 *        (os::rtos::thread, mutex, condition_variable, semaphore_counting on
 *        RP2350; std::thread/mutex/condition_variable on Linux host tests).
 *
 * Exception-safe: LockGuard<Mutex> automatically unlocks during C++ stack
 * unwinding across single-copy .lib <-> .elf boundaries.
 */

#include <cstdint>
#include <utility>

#ifdef __linux__
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#else
// A module with threads and the standard C++ library: without this folder its
// std::shared_ptr would count wrongly, and nothing would say so.
#if __STDC_HOSTED__ && !__has_include(<agy_gthr.h>)
#error "Add -isystem agy-shlib/libcxx/include (or -ffreestanding, without the C++ library)"
#endif
extern "C" {
void*    agy_mutex_create(const char* name);
void     agy_mutex_destroy(void* mtx);
int      agy_mutex_lock(void* mtx);
int      agy_mutex_try_lock(void* mtx);
int      agy_mutex_unlock(void* mtx);

void*    agy_cond_create(const char* name);
void     agy_cond_destroy(void* cv);
int      agy_cond_wait(void* cv, void* mtx);
int      agy_cond_signal(void* cv);
int      agy_cond_broadcast(void* cv);

void*    agy_sem_create(const char* name, int32_t init_val, int32_t max_val);
void     agy_sem_destroy(void* sem);
int      agy_sem_post(void* sem);
int      agy_sem_wait(void* sem);
int      agy_sem_try_wait(void* sem);

void*    agy_thread_create(const char* name, void* (*fn)(void*), void* arg, uint32_t stack_bytes);
int      agy_thread_join(void* th, void** out_ret);
void     agy_thread_yield(void);
void     agy_sleep_ms(uint32_t ms);
uint32_t agy_ticks_ms(void);
uint32_t agy_core_id(void);
}
#endif

namespace agy::rtos {

/// Exception-safe RAII lock guard template (works with any Lockable mutex).
template <typename M>
class LockGuard {
public:
    explicit LockGuard(M& m) : m_(m) { m_.lock(); }
    ~LockGuard() { m_.unlock(); }
    LockGuard(const LockGuard&) = delete;
    LockGuard& operator=(const LockGuard&) = delete;
private:
    M& m_;
};

#ifdef __linux__

class Mutex {
public:
    explicit Mutex(const char* = nullptr) {}
    void lock()     { m_.lock(); }
    bool try_lock() { return m_.try_lock(); }
    void unlock()   { m_.unlock(); }
    std::mutex& native() { return m_; }
private:
    std::mutex m_;
};

class CondVar {
public:
    explicit CondVar(const char* = nullptr) {}
    void wait(Mutex& m) {
        std::unique_lock<std::mutex> lk(m.native(), std::adopt_lock);
        cv_.wait(lk);
        lk.release();
    }
    void signal()    { cv_.notify_one(); }
    void broadcast() { cv_.notify_all(); }
private:
    std::condition_variable cv_;
};

class Semaphore {
public:
    explicit Semaphore(const char* = nullptr, int32_t init_v = 0, int32_t max_v = 64)
        : count_(init_v), max_(max_v) {}
    void post() {
        std::unique_lock<std::mutex> lk(m_);
        if (count_ < max_) ++count_;
        cv_.notify_one();
    }
    void wait() {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [&] { return count_ > 0; });
        --count_;
    }
    bool try_wait() {
        std::unique_lock<std::mutex> lk(m_);
        if (count_ <= 0) return false;
        --count_;
        return true;
    }
private:
    std::mutex              m_;
    std::condition_variable cv_;
    int32_t                 count_;
    int32_t                 max_;
};

class Thread {
public:
    Thread() = default;
    Thread(const char*, void* (*fn)(void*), void* arg, uint32_t = 4096u)
        : th_([fn, arg, this]() { ret_ = fn(arg); }) {}
    ~Thread() {
        if (th_.joinable()) th_.join();
    }
    Thread(const Thread&) = delete;
    Thread& operator=(const Thread&) = delete;

    void start(const char*, void* (*fn)(void*), void* arg, uint32_t = 4096u) {
        if (th_.joinable()) th_.join();
        th_ = std::thread([fn, arg, this]() { ret_ = fn(arg); });
    }
    void* join() {
        if (th_.joinable()) th_.join();
        return ret_;
    }
private:
    std::thread th_;
    void*       ret_{nullptr};
};

inline void     yield()              { std::this_thread::yield(); }
inline void     sleep_ms(uint32_t m) { std::this_thread::sleep_for(std::chrono::milliseconds(m)); }
inline uint32_t ticks_ms()           { return 0u; }
inline uint32_t core_id()            { return 0u; }

#else // RP2350 µOS++ IIIe SMP backend

class Mutex {
public:
    explicit Mutex(const char* name = "mtx") : h_(agy_mutex_create(name)) {}
    ~Mutex() { if (h_) agy_mutex_destroy(h_); }
    Mutex(const Mutex&) = delete;
    Mutex& operator=(const Mutex&) = delete;

    void lock()     { agy_mutex_lock(h_); }
    bool try_lock() { return agy_mutex_try_lock(h_) == 0; }
    void unlock()   { agy_mutex_unlock(h_); }
    void* native()  { return h_; }
private:
    void* h_;
};

class CondVar {
public:
    explicit CondVar(const char* name = "cv") : h_(agy_cond_create(name)) {}
    ~CondVar() { if (h_) agy_cond_destroy(h_); }
    CondVar(const CondVar&) = delete;
    CondVar& operator=(const CondVar&) = delete;

    void wait(Mutex& m) { agy_cond_wait(h_, m.native()); }
    void signal()       { agy_cond_signal(h_); }
    void broadcast()    { agy_cond_broadcast(h_); }
private:
    void* h_;
};

class Semaphore {
public:
    explicit Semaphore(const char* name = "sem", int32_t init_v = 0, int32_t max_v = 64)
        : h_(agy_sem_create(name, init_v, max_v)) {}
    ~Semaphore() { if (h_) agy_sem_destroy(h_); }
    Semaphore(const Semaphore&) = delete;
    Semaphore& operator=(const Semaphore&) = delete;

    void post()     { agy_sem_post(h_); }
    void wait()     { agy_sem_wait(h_); }
    bool try_wait() { return agy_sem_try_wait(h_) == 0; }
private:
    void* h_;
};

class Thread {
public:
    Thread() = default;
    Thread(const char* name, void* (*fn)(void*), void* arg, uint32_t stack_bytes = 6144u)
        : h_(agy_thread_create(name, fn, arg, stack_bytes)) {}
    ~Thread() {
        if (h_) join();
    }
    Thread(const Thread&) = delete;
    Thread& operator=(const Thread&) = delete;

    void start(const char* name, void* (*fn)(void*), void* arg, uint32_t stack_bytes = 6144u) {
        if (h_) join();
        h_ = agy_thread_create(name, fn, arg, stack_bytes);
    }
    void* join() {
        void* ret = nullptr;
        if (h_) {
            agy_thread_join(h_, &ret);
            h_ = nullptr;
        }
        return ret;
    }
private:
    void* h_{nullptr};
};

inline void     yield()              { agy_thread_yield(); }
inline void     sleep_ms(uint32_t m) { agy_sleep_ms(m); }
inline uint32_t ticks_ms()           { return agy_ticks_ms(); }
inline uint32_t core_id()            { return agy_core_id(); }

#endif

} // namespace agy::rtos
