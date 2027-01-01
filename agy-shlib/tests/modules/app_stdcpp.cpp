// The test suites of the stdc++ package, unchanged, and what an app needs besides:
// the library's threads and thread_local, exceptions between threads, the end of
// a thread of agy::rtos, and the end of main.
#include <mtp_board.hpp>
#define wait_flag wait_flag_thread
#include "../../stdcpp/mtp-stdcpp/suite-thread.cpp"
#undef wait_flag
#define wait_flag wait_flag_promise
#include "../../stdcpp/mtp-stdcpp/suite-promise.cpp"
#undef wait_flag
#include "../../stdcpp/mtp-stdcpp/suite-future.cpp"
#define wait_flag wait_flag_mutex
#define g_counter g_counter_mutex
#include "../../stdcpp/mtp-stdcpp/suite-mutex.cpp"
#undef g_counter
#undef wait_flag
#include "../../stdcpp/mtp-stdcpp/suite-sync.cpp"
#include "../../stdcpp/mtp-stdcpp/suite-chrono.cpp"

#include "../../examples/agy_rt.h"
#include "../../examples/agy_rtos.hpp"
#include "words_iface.hpp"
#include <algorithm>
#include <exception>
#include <string>
#include <vector>

namespace {
std::atomic<int>  g_made{0}, g_gone{0}, g_text_ok{0};
std::atomic<bool> g_slow{false};

thread_local std::string t_text = "a text longer than fifteen letters";
struct Tracked {
    int n = 0;
    Tracked() { ++g_made; }
    ~Tracked() {
        if (t_text.size() > 15u) ++g_text_ok; // made before this one: still there
        if (g_slow) std::this_thread::sleep_for(5ms);
        ++g_gone;
    }
};
thread_local Tracked t_tracked;
thread_local int     t_zero;
alignas(32) thread_local char t_wide[40];

int use(int n) {
    t_text += std::to_string(n);
    t_tracked.n += n;
    t_zero += n;
    return t_tracked.n + t_zero;
}
void* agy_worker(void* p) {
    *static_cast<int*>(p) = use(5);
    return nullptr;
}

// After main: the thread_local object of the main thread is gone before this one.
struct AtEnd {
    ~AtEnd() {
        if (g_made != g_gone) {
            std::printf("app_stdcpp: thread_local of main not destroyed\n");
            std::terminate();
        }
    }
} g_at_end;

mt::static_suite suite_agy{"07 - apps and libraries", mtp_board::runner(), [](mt::suite& ts) {
    ts.test("thread_local objects: made and destroyed in each thread", [](auto& t) {
        const int made = g_made, gone = g_gone, ok = g_text_ok;
        int a = 0, b = 0, c = 0;
        {
            std::jthread      x([&] { a = use(1); }), y([&] { b = use(2); });
            agy::rtos::Thread z("tls", agy_worker, &c);
        }
        t.expect(a == 2 && b == 4 && c == 10) << "each thread has its own";
        t.expect(g_made == made + 3 && g_gone == gone + 3) << "three made, three destroyed";
        t.expect(g_text_ok == ok + 3) << "in the right order";
        t.expect(reinterpret_cast<uintptr_t>(t_wide) % 32u == 0u && t_wide[39] == 0) << "aligned, and zero";
    });
    ts.test("the value at thread exit comes after the thread_local destructors", [](auto& t) {
        std::promise<int> p;
        auto              f    = p.get_future();
        const int         gone = g_gone;
        g_slow = true;
        std::thread       th([&] { p.set_value_at_thread_exit(use(1)); });
        t.expect(f.get() == 2 && g_gone == gone + 1) << "destroyed before";
        th.join();
        g_slow = false;
    });
    ts.test("the memory of thread_local variables comes back", [](auto& t) {
        std::vector<const void*> seen; // 200 threads, but only a few places
        for (int i = 0; i < 200; ++i) {
            const void* at = nullptr;
            std::thread([&] { t_wide[0] = 1; at = t_wide; }).join();
            if (std::find(seen.begin(), seen.end(), at) == seen.end()) seen.push_back(at);
        }
        t.expect(seen.size() < 20u) << "the same memory again";
    });
    ts.test("thread_local of a library", [](auto& t) {
        int first = 0, again = 0;
        words::per_thread() = 1;
        std::thread th([&] {
            first = words::per_thread();
            words::per_thread() += 5;
            again = words::per_thread();
        });
        th.join();
        t.expect(first == 100 && again == 105 && words::per_thread() == 1) << "own value in each thread";
    });
    ts.test("an exception goes to get()", [](auto& t) {
        auto f = std::async(std::launch::async, []() -> int { throw std::runtime_error("in the thread"); });
        std::string what;
        try { (void)f.get(); } catch (const std::runtime_error& e) { what = e.what(); }
        t.expect(what == "in the thread") << "the same exception";
        auto g = std::async(std::launch::deferred, []() -> int { throw 7; });
        int  n = 0;
        try { (void)g.get(); } catch (int e) { n = e; }
        t.expect(n == 7) << "deferred";
        std::promise<int> p;
        auto              s = p.get_future().share();
        p.set_exception(std::make_exception_ptr(std::string("twice")));
        for (int i = 0; i < 2; ++i) try { (void)s.get(); } catch (const std::string& e) { n += e == "twice"; }
        t.expect(n == 9) << "a shared_future gives it each time";
    });
    ts.test("two threads copy and drop the same exception", [](auto& t) {
        static std::atomic<int> alive;
        struct Error {
            int n = 42;
            Error() { ++alive; }
            Error(const Error& o) : n(o.n) { ++alive; }
            ~Error() { --alive; n = 0; }
        };
        std::exception_ptr all = std::make_exception_ptr(Error{});
        std::atomic<int>   ready{0}, bad{0};
        auto work = [&] {
            ++ready;
            while (ready < 2) std::this_thread::yield();
            for (int i = 0; i < 10000; ++i) std::exception_ptr one = all, two = one;
            for (int i = 0; i < 50; ++i) try { std::rethrow_exception(all); } catch (const Error& e) { bad += e.n != 42; }
        };
        std::thread a(work), b(work);
        a.join();
        b.join();
        t.expect(bad == 0 && alive == 1) << "still there";
        all = nullptr;
        t.expect(alive == 0) << "and destroyed once, at the end";
    });
    ts.test("std::async in a library", [](auto& t) {
        auto f = words::later("word");
        auto g = words::later("");
        t.expect(f.get() == "word!") << "its value";
        bool got = false;
        try { (void)g.get(); } catch (const std::invalid_argument&) { got = true; }
        t.expect(got) << "its exception";
    });
    ts.test("std::future_error", [](auto& t) {
        std::future<int> f;
        {
            std::promise<int> p;
            f = p.get_future();
            int n = 0;
            try { (void)p.get_future(); } catch (const std::future_error& e) { n = e.code() == std::future_errc::future_already_retrieved; }
            t.expect(n == 1) << "a second get_future()";
        }
        std::string what;
        try { (void)f.get(); } catch (const std::future_error& e) { if (e.code() == std::future_errc::broken_promise) what = e.what(); }
        t.expect(what.find("Broken promise") != std::string::npos) << "a promise that is gone";
        std::promise<void> p;
        p.set_value();
        bool got = false;
        try { p.set_value(); } catch (const std::future_error& e) { got = e.code() == std::future_errc::promise_already_satisfied; }
        t.expect(got) << "a second set_value()";
    });
    ts.test("wait_for() never ends too early", [](auto& t) {
        using clock = std::chrono::steady_clock;
        std::mutex m;
        std::condition_variable cv;
        std::unique_lock<std::mutex> lock(m);
        int early = 0, no_timeout = 0;
        for (int i = 0; i < 50; ++i) { // begin at different moments of a tick
            for (auto go = clock::now() + std::chrono::microseconds(i * 37); clock::now() < go;) {}
            const auto start = clock::now();
            no_timeout += cv.wait_for(lock, 2ms) != std::cv_status::timeout;
            early += clock::now() - start < 2ms;
        }
        t.expect(no_timeout == 0) << "always a timeout";
        t.expect(early == 0) << "always 2 ms or more";
        const auto start = clock::now();
        std::thread th([&] { std::lock_guard<std::mutex> g(m); cv.notify_one(); });
        t.expect(cv.wait_for(lock, 2s) == std::cv_status::no_timeout && clock::now() - start < 1s) << "but a notify ends it";
        lock.unlock();
        th.join();
    });
    ts.test("many std::async, one after the other and together", [](auto& t) {
        int sum = 0;
        for (int i = 0; i < 40; ++i) {
            auto a = std::async(std::launch::async, [i] { return use(i); });
            auto b = std::async(std::launch::async, [i] { return i; });
            sum += a.get() + b.get();
        }
        t.expect(sum == 3 * 780) << "all values";
        t.expect(g_made == g_gone + (t_tracked.n ? 1 : 0)) << "no thread_local left";
    });
}};
}

int main(int, char**) {
    (void)use(1); // the main thread has its own ones too
    for (auto* s = mt::static_suite::first; s; s = s->next) {
        mt::suite ts;
        s->body(ts);
    }
    std::printf("app_stdcpp: %d checks, %d failed\n", mtp_board::checks, mtp_board::failed);
    return mtp_board::first;
}
