#include "wait_list.hpp"

extern "C" {
void* agy_mutex_create(const char* name);
int   agy_mutex_lock(void* mtx);
int   agy_mutex_unlock(void* mtx);
void* agy_cond_create(const char* name);
int   agy_cond_wait(void* cv, void* mtx);
int   agy_cond_timed_wait(void* cv, void* mtx, uint32_t ms);
int   agy_cond_broadcast(void* cv);
}

namespace {

// Different variables may share a place: then a thread wakes for nothing and looks again.
struct place {
    void*    cv;
    uint32_t waiting; ///< Threads between begin and the end of the sleep
    uint32_t wakes;   ///< Counts the calls of agy_wake: a sleep with an old key ends at once
};
constexpr uintptr_t kPlaces = 8u;
place s_place[kPlaces];
void* s_lock = nullptr;

place& of(const void* p) noexcept {
    const auto a = reinterpret_cast<uintptr_t>(p) >> 2;
    return s_place[(a ^ (a >> 3)) % kPlaces];
}

} // namespace

bool agy::wait_list_init() noexcept {
    s_lock = agy_mutex_create("wait-list");
    bool ok = s_lock != nullptr;
    for (auto& w : s_place) {
        w.cv = agy_cond_create("wait-list");
        ok   = ok && w.cv != nullptr;
    }
    return ok;
}

// The waiting thread first counts itself, then reads the variable. The other one
// first changes the variable, then reads that count. With the two fences at least
// one of them sees what the other did, so no wake-up is lost.
uint32_t agy_wait_begin(const void* p) {
    place& w = of(p);
    (void)agy_mutex_lock(s_lock);
    __atomic_store_n(&w.waiting, w.waiting + 1u, __ATOMIC_RELAXED);
    const uint32_t key = w.wakes;
    (void)agy_mutex_unlock(s_lock);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return key;
}

void agy_wait_cancel(const void* p) {
    place& w = of(p);
    (void)agy_mutex_lock(s_lock);
    __atomic_store_n(&w.waiting, w.waiting - 1u, __ATOMIC_RELAXED);
    (void)agy_mutex_unlock(s_lock);
}

void agy_wait_sleep(const void* p, uint32_t key, uint32_t ms) {
    place& w = of(p);
    (void)agy_mutex_lock(s_lock);
    if (w.wakes == key) {
        if (ms) (void)agy_cond_timed_wait(w.cv, s_lock, ms);
        else    (void)agy_cond_wait(w.cv, s_lock);
    }
    __atomic_store_n(&w.waiting, w.waiting - 1u, __ATOMIC_RELAXED);
    (void)agy_mutex_unlock(s_lock);
}

void agy_wake(const void* p) {
    place& w = of(p);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&w.waiting, __ATOMIC_RELAXED) == 0u) return;
    (void)agy_mutex_lock(s_lock);
    ++w.wakes;
    (void)agy_cond_broadcast(w.cv);
    (void)agy_mutex_unlock(s_lock);
}
