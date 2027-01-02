#include "work_iface.hpp"
#include "../../examples/agy_rt.h"
#include "../../examples/agy_rtos.hpp"

int32_t work::app_limit() { return 1000; }

class Doubler final : public work::Job {
public:
    int32_t compute(int32_t x) override { return 2 * x; }
};

struct Shared { agy::rtos::Mutex m{"work"}; int32_t total = 0; };

static void* worker(void* p) {
    auto& s = *static_cast<Shared*>(p);
    for (int i = 0; i < 100; ++i) {
        agy::rtos::LockGuard<agy::rtos::Mutex> lock(s.m);
        ++s.total;
    }
    return nullptr;
}

static bool eq_str(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b && *a == *b) { ++a; ++b; }
    return *a == '\0' && *b == '\0';
}

int main(int argc, char** argv) {
    // Verify execution parameters vs parenthesized shared libs:
    // - `app_work --expect p1 p2 (libwork)` must deliver argc==4: [app_work, --expect, p1, p2]
    // - `app_work (libwork)` / `app_work`   must deliver argc==1 (no lib names leaked into argv!)
    if (argc >= 2 && eq_str(argv[1], "--expect")) {
        if (argc != 4 || !eq_str(argv[2], "p1") || !eq_str(argv[3], "p2")) return 7;
    } else if (argc != 1) {
        return 8;
    }

    Doubler d;

    // 1. Normal result.
    const int32_t good[] = {1, 2, 3};
    if (work::run_all(d, good, 3) != 12) return 1;

    // 2. The exception must arrive, with the right value.
    const int32_t bad[] = {1, 600};
    int32_t caught = 0;
    try { work::run_all(d, bad, 2); }
    catch (const work::TooBig& e) { caught = e.value(); }
    if (caught != 1200) return 2;

    // 3. The library's own counter starts at 0 for this app.
    if (work::calls() != 2) return 3;

    // 4. Two threads, one lock, no lost count.
    Shared s;
    {
        agy::rtos::Thread a("w1", worker, &s), b("w2", worker, &s);
    }                                     // both are joined here
    if (s.total != 200) return 4;

    // 5. 1 MB of virtual memory: more than the SRAM.
    constexpr uint32_t n = 262144;
    auto* v = static_cast<uint32_t*>(agy_vmalloc(n * 4));
    if (!v) return 5;
    for (uint32_t i = 0; i < n; i += 64) v[i] = i ^ 0x5A5A5A5Au;
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < n; i += 64) wrong += v[i] != (i ^ 0x5A5A5A5Au);
    agy_vfree(v);
    return wrong ? 6 : 0;
}
