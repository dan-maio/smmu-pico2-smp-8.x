#pragma once
// The same checks for app_cxx1 and app_cxx2, with other data in each, so that
// one app would see it if it got something of the other.
#include "words_iface.hpp"
#include "../../examples/agy_rt.h"
#include "../../examples/agy_rtos.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <functional>
#include <list>
#include <memory>
#include <numeric>
#include <set>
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
    return 0;
}
