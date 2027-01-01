#pragma once
// The same checks for app_cxx1 and app_cxx2, with other data in each, so that
// one app would see it if it got something of the other.
#include "words_iface.hpp"
#include "../../examples/agy_rt.h"
#include "../../examples/agy_rtos.hpp"

#include <algorithm>
#include <any>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <functional>
#include <latch>
#include <list>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <numeric>
#include <semaphore>
#include <set>
#include <shared_mutex>
#include <stop_token>
#include <system_error>
#include <thread>
#include <unordered_map>

struct Work { agy::rtos::Mutex m{"cxx"}; std::vector<std::string> all; int seed = 0; int bad = 0; };

// Two threads of each app: containers of their own, and one that is shared.
static void* cxx_worker(void* p) {
    auto& w = *static_cast<Work*>(p);
    for (int round = 0; round < 10; ++round) {
        std::map<int, std::string> mine;
        for (int i = 0; i < 20; ++i) mine[(i * 7 + w.seed) % 20] = std::to_string(i + w.seed);
        bool caught = false;
        try { (void)mine.at(1000); } catch (const std::out_of_range&) { caught = true; }
        agy::rtos::LockGuard<agy::rtos::Mutex> lock(w.m);
        if (mine.size() != 20 || !caught) ++w.bad;
        w.all.push_back(mine[w.seed % 20]);
        agy::rtos::yield();
    }
    return nullptr;
}

// QEMU: a STREX in virtual memory fails without a trap, for ever. Arm's rules
// allow that; the RP2350 traps, and tlb_smmu then does the store.
inline bool in_qemu() {
#if defined(__arm__)
    return *reinterpret_cast<volatile const uint32_t*>(0xE000ED00u) == 0x410FD213u; // CPUID; RP2350: 0x411FD210
#else
    return false;
#endif
}

// std::atomic: two threads change the same variables, without a lock.
struct Pair { int a, b, c; bool operator==(const Pair&) const = default; };
struct Atomics {
    std::atomic<int>           i{0};
    std::atomic<unsigned>      bits{0};
    std::atomic<short>         s{0};
    std::atomic<unsigned char> c[4]{};      // neighbours in one word
    std::atomic<long long>     l{0};
    std::atomic<Pair>          p{Pair{0, 0, 0}};
    std::atomic_flag           spin = ATOMIC_FLAG_INIT;
    std::atomic<bool>          busy{false};
    std::atomic<int>           stored{0};
    std::atomic<int>           number{0};
    int                        plain = 0, plain2 = 0;
};
constexpr int kAtomicRounds = 400;         // each bit of "bits" changes 25 times
static void* atomic_worker(void* q) {
    auto&     a  = *static_cast<Atomics*>(q);
    const int me = a.number.fetch_add(1);
    for (int k = 0; k < kAtomicRounds; ++k) {
        ++a.i;
        ++a.s;
        ++a.c[me];
        ++a.c[2];
        a.l += 0x100000001ll;
        a.bits.fetch_xor(1u << (k % 16 + 16 * me));
        Pair old = a.p.load();
        while (!a.p.compare_exchange_weak(old, Pair{old.a + 1, old.b + 2, old.c - 1})) {}
        while (a.spin.test_and_set()) agy::rtos::yield();
        ++a.plain;
        a.spin.clear();
        while (a.busy.exchange(true)) agy::rtos::yield();
        ++a.plain2;
        a.busy.store(false);
        int want = a.stored.load();
        while (!a.stored.compare_exchange_strong(want, want + 2)) {}
        if (k % 8 == 0) {
            (void)words::hit();
            if (!in_qemu()) (void)words::hit32();
        }
    }
    return nullptr;
}
inline bool atomic_checks(Atomics& a) {
    constexpr int n = 2 * kAtomicRounds;
    const long long h0 = words::hit();
    const int       h1 = in_qemu() ? 0 : words::hit32();
    {
        agy::rtos::Thread x("a1", atomic_worker, &a), y("a2", atomic_worker, &a);
    }
    const Pair p = a.p.load();
    return a.i == n && a.s == n && a.c[0] == (n / 2) % 256 && a.c[1] == (n / 2) % 256 && a.c[2] == n % 256 && a.c[3] == 0 &&
           a.l == n * 0x100000001ll && a.bits == 0xFFFFFFFFu && p == Pair{n, 2 * n, -n} && a.plain == n && a.plain2 == n &&
           a.stored == 2 * n && words::hit() == h0 + n / 8 + 1 && (in_qemu() || words::hit32() == h1 + n / 8 + 1) &&
           a.i.is_lock_free() && !a.l.is_lock_free();
}

// Each thread writes and reads its own numbers; printf's part for them is shared.
static void* double_worker(void* p) {
    int&      result = *static_cast<int*>(p);
    const int seed   = result;
    int       bad    = 0;
    char      text[40];
    for (int i = 0; i < 300; ++i) {
        const double x = (seed + i) * 1.0009765625;
        std::snprintf(text, sizeof(text), "%.17g", x);
        bad += std::strtod(text, nullptr) != x;
        if (i % 16 == 0) agy::rtos::yield();
    }
    result = bad;
    return nullptr;
}

// std::shared_ptr: two threads copy, drop and lock the same one. Counted wrongly,
// the object would be destroyed too early, twice or never.
struct Counted {
    static inline std::atomic<int> alive{0}, made{0};
    int a = 7, b = -7;
    Counted() { ++alive; ++made; }
    ~Counted() { a = b = 0; --alive; }
    bool good() const { return a == 7 && b == -7; }
};
struct Shared {
    std::shared_ptr<Counted>              one = std::make_shared<Counted>();
    std::shared_ptr<Counted>              swapped = std::make_shared<Counted>(); // std::atomic_store, atomic_load
    std::atomic<std::shared_ptr<Counted>> box{std::make_shared<Counted>()};
    std::atomic<int>                      bad{0}, ready{0};
};
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations" // atomic_store, atomic_load
static void* shared_worker(void* p) {
    auto& s = *static_cast<Shared*>(p);
    ++s.ready;
    while (s.ready < 2) agy::rtos::yield(); // both at the same time
    int bad = 0;
    std::weak_ptr<Counted> weak = s.one;
    for (int i = 0; i < 20000; ++i) {
        std::shared_ptr<Counted> x = s.one, y = x;
        const auto z = weak.lock();
        bad += !z || !z->good() || y.get() != z.get();
    }
    for (int i = 0; i < 300; ++i) {
        // The two threads drop the last two owners of one object at about the same time.
        s.box.store(std::make_shared<Counted>());
        const auto x = s.box.load();
        bad += !x || !x->good();
        std::atomic_store(&s.swapped, std::make_shared<Counted>());
        const auto y = std::atomic_load(&s.swapped);
        bad += !y || !y->good();
    }
    s.bad += bad;
    return nullptr;
}
#pragma GCC diagnostic pop

// The threads and locks of the C++ library itself. Gives 0 or the number of the check.
static std::once_flag   s_once;
static std::mutex       s_global;       // made before main
static std::atomic<int> s_late{0};
inline int std_thread_checks(int seed) {
    using namespace std::chrono_literals;
    using clock = std::chrono::steady_clock;

    // std::thread and std::mutex: a count without atomics, arguments, a move, the ids
    {
        struct { std::mutex m; long count = 0; } s;
        std::vector<std::thread> all;
        std::set<size_t>         ids;
        for (int t = 1; t <= 3; ++t)
            all.emplace_back([&](int step, const std::string& text) {
                for (int i = 0; i < 2000; ++i) {
                    const std::lock_guard lock(s.m);
                    const long            old = s.count;
                    if (i % 64 == 0) std::this_thread::yield();
                    s.count = old + step;
                }
                const std::scoped_lock two(s.m, s_global);
                ids.insert(std::hash<std::thread::id>()(std::this_thread::get_id()) + text.size());
            }, t, std::string("text"));
        ids.insert(std::hash<std::thread::id>()(std::this_thread::get_id()) + 4);
        const auto        id = all[0].get_id();
        const std::thread none;
        if (id == std::this_thread::get_id() || id == none.get_id() || none.joinable()) return 36;
        for (auto& t : all) t.join();
        if (s.count != 2000 * (1 + 2 + 3) || all[0].joinable()) return 37;
        if (ids.size() != 4) return 38;
    }

    // std::condition_variable: a queue for two threads, and waits that end by the time
    {
        std::mutex              m;
        std::condition_variable not_empty, not_full;
        std::list<int>          queue;
        long                    sum = 0;
        auto take = [&] {
            for (;;) {
                std::unique_lock lock(m);
                not_empty.wait(lock, [&] { return !queue.empty(); });
                const int n = queue.front();
                if (n < 0) return;
                queue.pop_front();
                sum += n;
                not_full.notify_one();
            }
        };
        std::thread a(take), b(take);
        for (int i = 0; i <= 500; ++i) {
            std::unique_lock lock(m);
            not_full.wait(lock, [&] { return queue.size() < 4; });
            queue.push_back(i);
            not_empty.notify_one();
        }
        {
            const std::lock_guard lock(m);
            queue.push_back(-1); // the end, for both
        }
        not_empty.notify_all();
        a.join();
        b.join();
        if (sum != 500 * 501 / 2 || queue.size() != 1) return 39;

        std::unique_lock lock(m);
        const auto       t0 = clock::now();
        if (not_full.wait_for(lock, 20ms, [] { return false; }) || clock::now() - t0 < 20ms || clock::now() - t0 > 2s) return 40;
        if (!lock.owns_lock() || not_full.wait_until(lock, t0) != std::cv_status::timeout) return 41;
    }

    // recursive_mutex, timed_mutex, shared_mutex
    {
        std::recursive_mutex r;
        std::timed_mutex     t;
        std::shared_mutex    s;
        int                  got = 0;
        r.lock();
        if (!r.try_lock()) return 42;
        r.unlock(); // once more to go
        t.lock();
        s.lock_shared();
        std::thread([&] {
            got += r.try_lock() ? 0 : 1;
            const auto t0 = clock::now();
            got += !t.try_lock_for(20ms) && clock::now() - t0 >= 20ms ? 2 : 0;
            got += s.try_lock_shared() ? 4 : 0;
            got += s.try_lock() ? 0 : 8;
            s.unlock_shared();
        }).join();
        r.unlock();
        t.unlock();
        s.unlock_shared();
        std::thread([&] {
            got += r.try_lock() ? 16 : 0;
            got += t.try_lock_for(20ms) ? 32 : 0;
            got += s.try_lock() ? 64 : 0;
            r.unlock();
            t.unlock();
            s.unlock();
        }).join();
        if (got != 127) return 43;
    }

    // std::call_once: the first try fails with an exception, then one thread does it
    {
        std::atomic<int> tries{0}, done{0}, failed{0}, early{0};
        auto work = [&] {
            try {
                std::call_once(s_once, [&](int x) {
                    if (tries++ == 0) throw std::runtime_error("the first one");
                    std::this_thread::sleep_for(5ms);
                    done += x;
                }, seed);
                early += done == seed ? 0 : 1;
            } catch (const std::runtime_error&) { ++failed; }
        };
        std::thread a(work), b(work), c(work);
        a.join();
        b.join();
        c.join();
        if (tries != 2 || done != seed || failed != 1 || early != 0) return 44;
    }

    // Errors, sleep
    try {
        std::thread().join();
        return 45;
    } catch (const std::system_error& e) {
        if (e.code() != std::errc::invalid_argument || std::strstr(e.what(), "nvalid argument") == nullptr) return 46;
    }
    const auto t0 = clock::now();
    std::this_thread::sleep_for(3ms);
    std::this_thread::sleep_until(t0 + 5ms);
    if (clock::now() - t0 < 5ms) return 47;

    // detach: one that ends now, and one that still runs when main ends. The app waits for it.
    std::thread([] { ++s_late; }).detach();
    for (int i = 0; i < 1000 && s_late == 0; ++i) std::this_thread::sleep_for(1ms);
    if (s_late != 1) return 48;
    std::thread([text = std::string("a text longer than fifteen")] {
        std::this_thread::sleep_for(50ms);
        const std::lock_guard lock(s_global); // destroyed only after this
        s_late += static_cast<int>(text.size());
    }).detach();
    return 0;
}

// Semaphores and what else waits without a mutex. Gives 0 or the number of the check.
inline int semaphore_checks() {
    using namespace std::chrono_literals;
    using clock = std::chrono::steady_clock;

    // A queue with 4 places, two threads at each end
    {
        std::counting_semaphore<4> room(4), ready(0);
        std::binary_semaphore      one(1);
        int                        queue[4], in = 0, out = 0;
        std::atomic<int>           inside{0}, bad{0};
        long                       sum = 0;
        auto put = [&](int from) {
            for (int i = 0; i < 500; ++i) {
                room.acquire();
                one.acquire();
                bad += ++inside != 1;
                queue[in++ % 4] = from + i;
                --inside;
                one.release();
                ready.release();
            }
        };
        auto get = [&] {
            for (int i = 0; i < 500; ++i) {
                ready.acquire();
                one.acquire();
                bad += ++inside != 1;
                sum += queue[out++ % 4];
                --inside;
                one.release();
                room.release();
            }
        };
        std::thread a(put, 0), b(put, 500), c(get);
        get();
        a.join();
        b.join();
        c.join();
        if (sum != 999 * 1000 / 2 || bad != 0) return 49;
        if (ready.try_acquire() || !room.try_acquire()) return 50;
    }

    // Waits with a limit: one that ends by the time, one that ends by release
    {
        std::counting_semaphore<8> s(0);
        auto t0 = clock::now();
        if (s.try_acquire_for(20ms) || clock::now() - t0 < 20ms || clock::now() - t0 > 2s) return 51;
        std::thread late([&] {
            std::this_thread::sleep_for(10ms);
            s.release(3);
        });
        t0 = clock::now();
        const bool got = s.try_acquire_until(t0 + 5s) && clock::now() - t0 < 2s;
        late.join();
        if (!got || !s.try_acquire() || !s.try_acquire() || s.try_acquire()) return 52;
    }

    // Between the app and the library, each waking the other, and inside the library
    {
        std::counting_semaphore<8> s(0);
        std::atomic<int>           turn{0};
        std::thread                lib([&] {
            for (int i = 0; i < 100; ++i) {
                words::wait_for(turn, i);
                words::done(s);
            }
        });
        for (int i = 0; i < 100; ++i) {
            ++turn;
            turn.notify_one();
            s.acquire();
        }
        lib.join();
        if (s.try_acquire()) return 53;
        words::pass(0);
        std::thread waits([&] { turn = words::wait_passed(0); });
        std::this_thread::sleep_for(3ms);
        words::pass(7);
        waits.join();
        if (turn != 7) return 54;
    }

    // std::atomic::wait for 1 and 8 bytes, a struct and a shared_ptr: to and fro
    {
        std::atomic<bool>                 b{false};
        std::atomic<long long>            l{0};
        std::atomic<Pair>                 p{Pair{0, 0, 0}};
        std::atomic_flag                  f = ATOMIC_FLAG_INIT;
        std::atomic<std::shared_ptr<int>> sp;
        std::thread                       t([&] {
            for (int i = 0; i < 50; ++i) {
                b.wait(i % 2 != 0);
                l = l + 0x100000000ll; // only the upper half changes
                l.notify_all();
            }
            p.wait(Pair{0, 0, 0});
            f.test_and_set();
            f.notify_one();
            sp.store(std::make_shared<int>(9));
            sp.notify_all();
        });
        for (int i = 0; i < 50; ++i) {
            b = i % 2 == 0;
            b.notify_all();
            l.wait(i * 0x100000000ll);
        }
        p = Pair{0, 0, 1};
        p.notify_one();
        f.wait(false);
        sp.wait(nullptr);
        t.join();
        if (l != 50 * 0x100000000ll || *sp.load() != 9) return 55;
    }

    // std::latch and std::barrier
    {
        std::latch       start(1), ready(3);
        std::atomic<int> ran{0}, early{0};
        int              rounds = 0, in_round = 0;
        auto             end_of_round = [&]() noexcept {
            ++rounds;
            early += in_round != 0; // all have been counted
            in_round = rounds < 61 ? 3 : 2; // c leaves in round 61
        };
        in_round = 3;
        std::atomic_ref<int> here(in_round);
        std::barrier         meet(3, end_of_round);
        auto work = [&](int n) {
            ready.count_down();
            start.wait();
            ++ran;
            for (int i = 0; i < n; ++i) {
                --here;
                meet.arrive_and_wait();
            }
            --here;
            meet.arrive_and_drop();
        };
        std::thread a(work, 100), b(work, 100), c(work, 60);
        ready.wait();
        const bool held = ran == 0;
        start.count_down();
        a.join();
        b.join();
        c.join();
        if (!held || ran != 3) return 56;
        if (rounds != 101 || early != 0) return 57;
    }

    // std::jthread and std::stop_token
    {
        std::atomic<int>      turns{0}, told{0};
        std::binary_semaphore stopped(0);
        {
            std::jthread t([&](std::stop_token st) {
                const std::stop_callback tell(st, [&] { ++told; stopped.release(); });
                while (!st.stop_requested()) {
                    ++turns;
                    std::this_thread::sleep_for(1ms);
                }
                stopped.acquire();
            });
            while (turns < 3) std::this_thread::yield();
        } // asks it to stop, and joins
        if (told != 1 || turns < 3) return 58;
        std::mutex                  m;
        std::condition_variable_any cv;
        bool                        ended = false;
        {
            std::jthread t([&](std::stop_token st) {
                std::unique_lock lock(m);
                ended = !cv.wait(lock, st, [] { return false; });
            });
            std::this_thread::sleep_for(3ms);
        }
        if (!ended) return 59;
    }

    // A wake-up that comes after "I will wait" and before the sleep is not lost
    {
        int            x  = 0;
        const auto     t0 = clock::now();
        const uint32_t key = agy_wait_begin(&x);
        agy_wake(&x);
        agy_wait_sleep(&x, key, 3000);
        if (clock::now() - t0 > 1s) return 60;
    }
    return 0;
}

struct alignas(32) Wide { char b[32]; };
struct alignas(256) Page { char b[4096]; };

inline int cxx_checks(int seed, const char* name) {
    // 1. vector, sort, numeric, function
    std::vector<int> v;
    for (int i = 0; i < 200; ++i) v.push_back((i * 37 + seed) % 200);
    std::sort(v.begin(), v.end());
    const std::function<int(int)> plus = [seed](int x) { return x + seed; };
    if (v.front() != 0 || v.back() != 199 || std::accumulate(v.begin(), v.end(), 0) != 19900) return 1;
    if (plus(1) != seed + 1) return 2;

    // 2. string, set, list, unordered_map, unique_ptr and shared_ptr
    std::string s(name);
    for (int i = 0; i < 30; ++i) s += std::to_string(i);
    if (s.find("2829") == std::string::npos || s.substr(0, 3) != std::string(name).substr(0, 3)) return 3;
    std::set<std::string> set{"b", "a", "b"};
    std::list<int> list{3, 1, 2};
    list.sort();
    std::unordered_map<std::string, int> um;
    for (int i = 0; i < 100; ++i) um["k" + std::to_string(i)] = i * seed;
    if (set.size() != 2 || list.front() != 1 || um.at("k77") != 77 * seed) return 4;
    auto sp = std::make_shared<std::string>(s);
    std::weak_ptr<std::string> wp = sp;
    auto up = std::make_unique<std::vector<std::string>>(5, s);
    if (wp.lock()->size() != s.size() || up->at(4) != s) return 5;
    sp.reset();
    if (!wp.expired()) return 6;

    // 3. Errors from libcxx arrive here with their type and text
    int got = 0;
    try { (void)v.at(1000); } catch (const std::out_of_range& e) { got += std::strlen(e.what()) > 10; }
    try { (void)std::stoi("x"); } catch (const std::invalid_argument&) { got += 2; }
    try { (void)std::stoi("99999999999"); } catch (const std::out_of_range&) { got += 4; }
    try { throw std::runtime_error(s); } catch (const std::exception& e) { got += s == e.what() ? 8 : 0; }
    try { std::function<void()> none; none(); } catch (const std::bad_function_call&) { got += 16; }
    try { std::shared_ptr<std::string> x(wp); } catch (const std::bad_weak_ptr&) { got += 32; }
    if (got != 63) return 7;

    // 4. C functions, mathematics, 64-bit division
    volatile double   x = 2.0 * seed;
    volatile uint64_t big = 1000000007ull * static_cast<unsigned>(seed);
    errno = seed;
    if (std::atoi("123") != 123 || std::strtol("7f", nullptr, 16) != 0x7f) return 8;
    if (std::fabs(std::sqrt(x * x) - x) > 1e-9 || std::fabs(std::pow(x, 2.0) - x * x) > 1e-6) return 9;
    if (big / 1000000007ull != static_cast<unsigned>(seed) || big % 1000ull != (7u * seed) % 1000u) return 10;

    // 5. The other shared library, which uses libcxx too
    for (int i = 0; i < seed; ++i) words::add(name);
    words::add("zz");
    const auto all = words::sorted();
    if (all.size() != 2 || all[0] != name || all[1] != "zz" || words::count(name) != seed) return 11;
    got = 0;
    try { (void)words::count("not there"); } catch (const std::out_of_range&) { got = 1; }
    try { words::add(""); } catch (const std::invalid_argument& e) { got += std::strcmp(e.what(), "empty word") == 0 ? 2 : 0; }
    if (got != 3) return 12;

    // 6. Two threads
    Work w;
    w.seed = seed;
    {
        agy::rtos::Thread a("c1", cxx_worker, &w), b("c2", cxx_worker, &w);
    }
    if (w.bad || w.all.size() != 20 || std::count(w.all.begin(), w.all.end(), w.all[0]) != 20) return 13;

    // 7. Still only this app's words and errno, after the threads (and the other app)
    if (words::count(name) != seed || words::sorted().size() != 2 || errno != seed) return 14;
    words::clear();

    // 8. std::atomic: global, on the stack and from new
    static Atomics in_sram;
    if (!atomic_checks(in_sram)) return 15;
    Atomics on_stack;
    if (!atomic_checks(on_stack)) return 16;
    const auto from_new = std::make_unique<Atomics>();
    const bool psram    = (reinterpret_cast<uintptr_t>(from_new.get()) >> 24) == 0x11u; // no std::atomic there
    if (!psram && !atomic_checks(*from_new)) return 17;

    // 9. Text and floating numbers, both ways; two threads at once
    if (std::to_string(seed + 0.25) != std::to_string(seed) + ".250000" || std::to_string(-1.5f) != "-1.500000") return 18;
    size_t used = 0;
    if (std::stod("  -12.5e1xy", &used) != -125.0 || used != 9 || std::stof("0.1") != 0.1f || std::stod("0x1.8p3") != 12.0) return 19;
    if (std::strtod("1.7976931348623157e308", nullptr) != 1.7976931348623157e308 || std::strtod("5e-324", nullptr) == 0.0 ||
        std::strtod("9007199254740993", nullptr) != 9007199254740992.0 || std::stod("0.3") != 0.3) return 20;
    got = 0;
    try { (void)std::stod("1e999"); } catch (const std::out_of_range&) { got = 1; }
    try { (void)std::stod("no"); } catch (const std::invalid_argument&) { got += 2; }
    if (got != 3) return 21;
    int wrong[2] = {seed, seed + 1000};
    {
        agy::rtos::Thread a("d1", double_worker, &wrong[0]), b("d2", double_worker, &wrong[1]);
    }
    if (wrong[0] || wrong[1]) return 22;

    // 10. Time
    using namespace std::chrono;
    const auto t0 = steady_clock::now();
    agy::rtos::sleep_ms(20);
    const auto took = duration_cast<microseconds>(steady_clock::now() - t0).count();
    if (took < 18000 || took > 2000000 || system_clock::now().time_since_epoch().count() <= 0) return 23;
    for (auto last = steady_clock::now(); last < t0 + 30ms;) { // never back
        const auto now = steady_clock::now();
        if (now < last) return 24;
        last = now;
        agy::rtos::yield();
    }

    // 11. Alignment: small, large, arrays; and the usual one
    {
        std::vector<std::unique_ptr<Wide>> w16;
        for (int i = 0; i < 20; ++i) {
            w16.push_back(std::make_unique<Wide>());
            w16.back()->b[0] = static_cast<char>(i);
            if (reinterpret_cast<uintptr_t>(w16.back().get()) % alignof(Wide) != 0) return 25;
        }
        for (int i = 0; i < 20; ++i) if (w16[i]->b[0] != i) return 26;
        const auto big = std::make_unique<Page[]>(3); // virtual memory
        big[2].b[255]  = 7;
        std::vector<Wide> many(9);
        if (reinterpret_cast<uintptr_t>(big.get()) % alignof(Page) != 0 || reinterpret_cast<uintptr_t>(many.data()) % alignof(Wide) != 0) return 27;
        for (size_t n = 1; n < 60; n += 7) {
            const std::unique_ptr<char[]> c(new char[n]);
            if (reinterpret_cast<uintptr_t>(c.get()) % __STDCPP_DEFAULT_NEW_ALIGNMENT__ != 0) return 28;
        }
    }

    // 12. std::any and std::pmr
    std::any any = seed;
    if (std::any_cast<int>(any) != seed) return 29;
    any = std::string(name);
    got = 0;
    try { (void)std::any_cast<int>(any); } catch (const std::bad_any_cast&) { got = 1; }
    try { (void)std::any_cast<double>(any); } catch (const std::bad_cast& e) { got += std::strlen(e.what()) > 5 ? 2 : 0; }
    if (got != 3 || std::any_cast<std::string>(any) != name || any.type() != typeid(std::string)) return 30;
    {
        std::pmr::vector<int> plain;
        for (int i = 0; i < 100; ++i) plain.push_back(i);
        alignas(8) char                     room[512];
        std::pmr::monotonic_buffer_resource first_room(room, sizeof(room)); // then from new
        std::pmr::list<std::pmr::string>    words_in(&first_room);
        for (int i = 0; i < 40; ++i) words_in.emplace_back("a text longer than fifteen");
        std::pmr::unsynchronized_pool_resource pool;
        std::pmr::map<int, int>                m(&pool);
        for (int i = 0; i < 100; ++i) m[i * 7 % 100] = i;
        const auto* at = reinterpret_cast<const char*>(&words_in.front());
        if (plain[99] != 99 || words_in.size() != 40 || words_in.back().size() != 26 || at < room || at >= room + sizeof(room) ||
            m.size() != 100 || m.at(7) != 1) return 31;
    }

    // 13. std::shared_ptr between two threads
    {
        Shared s;
        {
            agy::rtos::Thread a("s1", shared_worker, &s), b("s2", shared_worker, &s);
        }
        if (s.bad != 0) return 32;
        if (s.one.use_count() != 1 || s.swapped.use_count() != 1 || Counted::alive != 3 || Counted::made != 3 + 4 * 300) return 33;
        std::weak_ptr<Counted> weak = s.one;
        s.one.reset();
        if (Counted::alive != 2 || weak.lock() || !weak.expired()) return 34;
    }
    if (Counted::alive != 0) return 35;

    // 14. Semaphores, std::atomic::wait, latch, barrier, jthread
    if (const int bad = semaphore_checks()) return bad;

    // 15. ... and last, std::thread: it leaves a thread that still runs when main ends
    return std_thread_checks(seed);
}
