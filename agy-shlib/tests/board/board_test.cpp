/**
 * @file board_test.cpp
 * @brief Test of the real firmware on a board (cmake -DAGY_BOARD_TEST=ON).
 *        The results are in memory, so that no serial port is needed.
 */
#include "board_test.hpp"
#include "../modules/flash_copies.hpp"
#include "core/agy_shm.hpp"
#include "core/cpp_runtime.hpp"
#include "core/atomic_rt.hpp"
#include "core/app_print.hpp"
#include "core/mem_mgr.hpp"
#include "tests/lines_check.hpp"
#include "core/tlb_tables.hpp"
#include "core/sd_fat_cache.hpp"
#include "core/wait_list.hpp"
#include "fat32.h"

#include <cmsis-plus/rtos/os.h>
#include <tlb_smmu/backend.h>
#include <tlb_smmu/port.h>
#include <tlb_smmu/posix.h>
#include <tlb_smmu/uos_smp.h>

#include <atomic>
#include <cstdio>
#include <cstring>

extern "C" {
uint64_t agy_time_us();
void* agy_thread_create(const char* name, void* (*fn)(void*), void* arg, uint32_t stack_bytes);
int   agy_thread_join(void* handle, void** out_ret);
volatile uint32_t agy_bt_pass = 0u;
volatile uint32_t agy_bt_fail = 0u;
volatile uint32_t agy_bt_done = 0u;
volatile uint32_t agy_bt_stack_left = 0u; // of the main thread, the least seen
char agy_bt_current[64] = "";             // the last check that ended
char agy_bt_first_fail[64] = "";
char agy_bt_fails[6][64] = {};             // the first ones, by name
volatile int agy_bt_sram_lost = 0;         // bytes, at the end
volatile int agy_bt_rc = 0;               // what the last app returned
volatile int agy_bt_fail_rc = 0;          // the same, at the first failure
struct agy_module { const char* name; const uint8_t* begin; const uint8_t* end; };
extern const agy_module agy_modules[];
extern const uint32_t agy_module_count;
extern char __agy_arena_start[], __agy_arena_end[];
}

namespace agy {
namespace {

void check(bool ok, const char* what) noexcept {
    std::snprintf(agy_bt_current, sizeof(agy_bt_current), "%s", what);
    if (ok) {
        agy_bt_pass = agy_bt_pass + 1u;
    } else {
        if (!agy_bt_first_fail[0]) {
            agy_bt_fail_rc = agy_bt_rc;
            std::snprintf(agy_bt_first_fail, sizeof(agy_bt_first_fail), "%s", what);
        }
        if (agy_bt_fail < 6u) std::snprintf(agy_bt_fails[agy_bt_fail], sizeof(agy_bt_fails[0]), "%s", what);
        agy_bt_fail = agy_bt_fail + 1u;
    }
    std::printf("[test] %s %s\n", ok ? "PASS" : "FAIL", what);
}

const agy_module* module(const char* name) noexcept {
    for (uint32_t i = 0u; i < agy_module_count; ++i) {
        if (std::strcmp(agy_modules[i].name, name) == 0) return &agy_modules[i];
    }
    return nullptr;
}

// 0 = not there, 1 = the same, 2 = another content.
int on_card(const fat32_vol_t* vol, const agy_module& m) noexcept {
    struct cmp { const uint8_t* p; const uint8_t* end; } c{m.begin, m.end};
    uint32_t got = 0u;
    const int rc = fat32_read_chunks(vol, m.name, [](const uint8_t* d, uint32_t n, void* u) -> int {
        auto* x = static_cast<cmp*>(u);
        if (static_cast<uint32_t>(x->end - x->p) < n || std::memcmp(x->p, d, n) != 0) return 1;
        x->p += n;
        return 0;
    }, &c, &got);
    if (rc < 0) return 0;
    return (rc == 0 && c.p == c.end) ? 1 : 2;
}

// The clock of the apps, read all the time on one core while core 0 counts ticks.
bool clock_never_back(uint32_t core) noexcept {
    os::rtos::thread::attributes a;
    a.th_cpu_affinity     = 1u << core;
    a.th_stack_size_bytes = 2048u;
    bool             ok = false;
    os::rtos::thread t{"clock", [](void* q) -> void* {
        const uint64_t t0 = agy_time_us();
        for (uint64_t last = t0; last < t0 + 1000000u;) {
            const uint64_t now = agy_time_us();
            if (now < last) return nullptr;
            last = now;
        }
        *static_cast<bool*>(q) = true;
        return nullptr;
    }, &ok, a};
    (void)t.join();
    return ok;
}

// The counters of std::shared_ptr: both cores change the same ones at the same
// time, in the SRAM, in virtual memory and (if there is one) in the PSRAM.
bool counters(volatile int* c) noexcept {
    if (!c) return false;
    c[0] = 0;
    c[1] = 0;
    static std::atomic<int> ready;
    ready = 0;
    auto work = [](void* q) -> void* {
        auto* w = static_cast<volatile int*>(q);
        ++ready;
        while (ready < 2) os::rtos::this_thread::yield();
        for (int i = 0; i < 20000; ++i) {
            (void)agy_count_add(&w[0], 2);
            (void)agy_count_add(&w[0], -1);
            int old = w[1];
            while (!agy_count_cas(&w[1], &old, old + 1)) {}
        }
        return nullptr;
    };
    os::rtos::thread::attributes a0, a1;
    a0.th_cpu_affinity     = 1u;
    a1.th_cpu_affinity     = 2u;
    a0.th_stack_size_bytes = a1.th_stack_size_bytes = 2048u;
    {
        os::rtos::thread t0{"count0", work, const_cast<int*>(c), a0}, t1{"count1", work, const_cast<int*>(c), a1};
        (void)t0.join();
        (void)t1.join();
    }
    return c[0] == 40000 && c[1] == 40000;
}
bool counters_all() noexcept {
    static int in_sram[2];
    auto*      in_vm = static_cast<int*>(tlb_vmalloc_global(64u));
    bool       ok    = counters(in_sram) && counters(in_vm);
    tlb_vfree(in_vm);
#if AGY_BT_PSRAM
    auto* in_psram = static_cast<int*>(global_mem().alloc(64u, 8u, mem_tier::ext_pref));
    ok = ok && reinterpret_cast<uintptr_t>(in_psram) >> 24 == 0x11u && counters(in_psram);
    global_mem().free(in_psram);
#endif
    return ok;
}

// Two threads, one on each core, wake each other 2000 times. A wake-up that is
// lost costs 2 s here, and the check fails.
bool wake_both(volatile int* turn) noexcept {
    if (!turn) return false;
    *turn = 0;
    struct side { volatile int* turn; int me; bool ok; } s[2] = {{turn, 0, false}, {turn, 1, false}};
    auto work = [](void* q) -> void* {
        auto&       x = *static_cast<side*>(q);
        const void* p = const_cast<int*>(x.turn);
        for (int i = x.me; i < 4000; i += 2) {
            const uint64_t t0 = agy_time_us();
            while (*x.turn != i) {
                const uint32_t key = agy_wait_begin(p);
                if (*x.turn == i) agy_wait_cancel(p);
                else              agy_wait_sleep(p, key, 2000u);
                if (agy_time_us() - t0 > 1000000u) return nullptr;
            }
            (void)agy_count_add(x.turn, 1);
            agy_wake(p);
        }
        x.ok = true;
        return nullptr;
    };
    os::rtos::thread::attributes a0, a1;
    a0.th_cpu_affinity     = 1u;
    a1.th_cpu_affinity     = 2u;
    a0.th_stack_size_bytes = a1.th_stack_size_bytes = 2048u;
    {
        os::rtos::thread t0{"wake0", work, &s[0], a0}, t1{"wake1", work, &s[1], a1};
        (void)t0.join();
        (void)t1.join();
    }
    return s[0].ok && s[1].ok && *turn == 4000;
}
bool wake_all() noexcept {
    static int in_sram;
    bool       ok = wake_both(&in_sram);
#if AGY_BT_PSRAM
    auto* in_psram = static_cast<int*>(global_mem().alloc(64u, 8u, mem_tier::ext_pref));
    ok = ok && reinterpret_cast<uintptr_t>(in_psram) >> 24 == 0x11u && wake_both(in_psram);
    global_mem().free(in_psram);
#endif
    return ok;
}

#if defined(__arm__)
uint32_t load_ex(volatile uint32_t* p) { uint32_t v; __asm__ volatile("ldrex %0, [%1]" : "=r"(v) : "r"(p) : "memory"); return v; }
bool store_ex(volatile uint32_t* p, uint32_t v) { uint32_t r; __asm__ volatile("strex %0, %2, [%1]" : "=&r"(r) : "r"(p), "r"(v) : "memory"); return r == 0u; }

// (RISC-V: an app has no such instructions, the firmware does it for it.)
// Two threads on one core, one variable in virtual memory: between the load and
// the store of this thread the other one changes it, and reserves it again.
bool reservation_of_thread() noexcept {
    auto* p = static_cast<volatile uint32_t*>(tlb_vmalloc_global(64u));
    if (!p) return false;
    auto&          me  = os::rtos::this_thread::thread();
    const uint32_t old = me.cpu_affinity();
    me.cpu_affinity(1u);
    os::rtos::this_thread::yield();
    *p = 0u;
    bool alone = false; // another thread in between cancels it: try again
    for (int i = 0; i < 100 && !alone; ++i) alone = store_ex(p, load_ex(p) + 1u);
    const uint32_t v = load_ex(p);
    os::rtos::thread::attributes a;
    a.th_cpu_affinity     = 1u;
    a.th_stack_size_bytes = 2048u;
    bool lost = false;
    {
        os::rtos::thread t{"excl", [](void* q) -> void* {
            auto* w = static_cast<volatile uint32_t*>(q);
            while (!store_ex(w, load_ex(w) + 1u)) {}
            (void)load_ex(w);
            return nullptr;
        }, const_cast<uint32_t*>(p), a};
        (void)t.join();
        lost = store_ex(p, v + 1u);
    }
    const bool ok = alone && v == 1u && !lost && *p == 2u;
    me.cpu_affinity(old);
    tlb_vfree(const_cast<uint32_t*>(p));
    return ok;
}
#endif

// 16 apps loaded at the same time; one more is refused. Without PSRAM the page tables end
// before: then an app is refused while it is loaded. Each one that was loaded runs.
bool crowd(reloc::loader_engine& eng, const char* a, const char* b) noexcept {
    using namespace reloc;
    app_instance* all[kMaxActiveApps]{};
    app_instance* more = nullptr;
    bool          ok   = true;
    for (uint32_t i = 0u; i < kMaxActiveApps; ++i) {
        const auto st = eng.load_app(i % 2u ? b : a, all[i], 1024u, 0u);
        if (st != status::ok) std::printf("[test] app %lu: %s\n", static_cast<unsigned long>(i), status_name(st));
        if (st != status::ok) {
            ok = !AGY_BT_PSRAM && st == status::out_of_memory && i > 8u;
            break;
        }
    }
    if (all[kMaxActiveApps - 1u]) ok = eng.load_app(a, more, 1024u, 0u) == status::too_many_apps;
    auto* me = &os::rtos::this_thread::thread();
    for (auto* app : all) {
        if (!app || !ok) continue;
        auto* sp = static_cast<tlb_space_t*>(app->tlb_space);
        ok       = tlb_uos_bind_thread(me, sp) == TLB_OK;
        tlb_activate(sp);
        char* av[2] = {app->name, nullptr};
        agy_bt_rc   = ok ? run_loaded_app(*app, 1, av) : -1;
        ok          = ok && agy_bt_rc == 0;
        tlb_activate(tlb_global_space());
        tlb_uos_unbind_thread(me);
    }
    for (auto* app : all) if (app) eng.unload_app(app);
    return ok;
}

// What option -p prints: each real address is in the SRAM for apps, and has the bytes of the virtual one.
bool report_is_right(shell_env& env, const char* name) noexcept {
    static uint32_t in_sram, bad;
    in_sram = bad = 0u;
    reloc::app_instance* app = nullptr;
    if (env.loader->load_app(name, app, 1024u, 0u) != reloc::status::ok) return false;
    load_report_env re{};
    re.write   = [](void*, const char* s) noexcept { std::printf("%s", s); };
    re.page_of = [](void* space, uint32_t va) noexcept {
        const page_place p = tlb_page_place(space, va);
        if (p.where == page_place::unmapped) ++bad;
        if (p.where != page_place::sram) return p;
        ++in_sram;
        uint8_t b[64]{};
        if (p.real < reinterpret_cast<uintptr_t>(__agy_arena_start) ||
            p.real >= reinterpret_cast<uintptr_t>(__agy_arena_end) ||
            tlb_read(static_cast<tlb_space_t*>(space), va, b, sizeof(b)) != TLB_OK ||
            std::memcmp(b, reinterpret_cast<const void*>(p.real), sizeof(b)) != 0) {
            ++bad;
        }
        return p;
    };
    re.tlb_entries  = TLB_ENTRIES_PER_CPU;
    re.xip_cache_kb = 16u;
    print_load_report(*env.flash, *app, env.loader->last_load(), re);
    env.loader->unload_app(app);
    return in_sram > 0u && bad == 0u;
}

// Threads of apps: 48, or fewer if the SRAM ends first. Then one more is refused and nothing is lost.
bool many_threads() noexcept {
    static std::atomic<uint32_t> ran;
    static std::atomic<bool>     go;
    ran = 0u;
    go  = false;
    void*    th[64]{};
    uint32_t n = 0u;
    while (n < 64u && (th[n] = agy_thread_create("many", [](void*) -> void* {
        while (!go) os::rtos::sysclock.sleep_for(2u);
        ++ran;
        return nullptr;
    }, nullptr, 4096u)) != nullptr) ++n;
    go = true;
    for (uint32_t i = 0u; i < n; ++i) (void)agy_thread_join(th[i], nullptr);
    std::printf("[test] %lu threads\n", static_cast<unsigned long>(n));
    return n > 16u && n <= 48u && ran == n;
}

// Core 1 calls an import slot without a pause, while this core loads and ends another app that
// defines the same function: the slot changes between Mode A and Mode B each time. (QEMU has one
// core and cannot show what happens there.)
bool slots_while_running(reloc::loader_engine& eng, const char* a, const char* b) noexcept {
    using namespace reloc;
    app_instance* mine = nullptr;
    if (eng.load_app(a, mine, 1024u, 0u) != status::ok) return false;
    uint32_t    exec = 0u;
    veneer_info vi{};
    for (uint32_t k = 0u; k < kMaxVeneerSlots && exec == 0u; ++k) {
        if (eng.get_veneer_info(k, vi) && std::strstr(vi.name, "app_bias")) exec = vi.exec_addr;
    }
    static std::atomic<uint32_t> calls, wrong;
    static std::atomic<bool>     stop;
    struct ctx { tlb_space_t* sp; uint32_t exec; } c{static_cast<tlb_space_t*>(mine->tlb_space), exec};
    calls = wrong = 0u;
    stop  = false;
    uint32_t to_b = 0u, to_a = 0u;
    if (exec != 0u) {
        os::rtos::thread::attributes at;
        at.th_cpu_affinity     = 2u; // core 1
        at.th_stack_size_bytes = 2048u;
        os::rtos::thread t{"slots", [](void* p) -> void* {
            const auto& x  = *static_cast<const ctx*>(p);
            auto*       me = &os::rtos::this_thread::thread();
            if (tlb_uos_bind_thread(me, x.sp) != TLB_OK) { ++wrong; return nullptr; }
            tlb_activate(x.sp);
            const auto bias = reinterpret_cast<float (*)(const void*)>(static_cast<uintptr_t>(x.exec));
            uint32_t   n = 0u, bad = 0u;
            while (!stop) {
                for (int i = 0; i < 64; ++i) bad += bias(nullptr) != 1.5f; // the value of app_alpha
                calls = n += 64u;
            }
            wrong += bad;
            tlb_activate(tlb_global_space());
            tlb_uos_unbind_thread(me);
            return nullptr;
        }, &c, at};
        for (int i = 0; i < 20; ++i) {
            app_instance*  other = nullptr;
            const uint32_t n0    = calls;
            if (eng.load_app(b, other, 1024u, 0u) != status::ok) break;
            to_b += eng.stats().veneers_mode_b != 0u;
            while (calls == n0) os::rtos::sysclock.sleep_for(1u);
            eng.unload_app(other);
            to_a += eng.stats().veneers_mode_b == 0u;
        }
        stop = true;
        (void)t.join();
    }
    eng.unload_app(mine);
    std::printf("[test] slots: %lu calls on core 1, %lu wrong, %lu times to Mode B, %lu back\n",
                static_cast<unsigned long>(calls.load()), static_cast<unsigned long>(wrong.load()),
                static_cast<unsigned long>(to_b), static_cast<unsigned long>(to_a));
    return calls > 0u && wrong == 0u && to_b == 20u && to_a == 20u;
}

} // namespace

void board_test(shell_env& env, const void* fat_vol) noexcept {
    const auto* vol = static_cast<const fat32_vol_t*>(fat_vol);
    const char* suf = (env.machine == reloc::kMachineArm) ? "arm" : "riscv";
    char        nm[40], nm2[40];
    auto        app = [&](const char* base, char (&out)[40]) { std::snprintf(out, sizeof(out), "%s-%s.elf", base, suf); return out; };
    auto        lib = [&](const char* base, char (&out)[40]) { std::snprintf(out, sizeof(out), "%s-%s.lib", base, suf); return out; };
    auto        run = [&](const char* base) {
        const int rc = env.run_app(env.ctx, app(base, nm), 0, nullptr, 0, nullptr);
        agy_bt_rc    = rc;
        return rc;
    };
    auto        run2 = [&](const char* a, const char* b) {
        const int rc = env.run_concurrent(env.ctx, app(a, nm), app(b, nm2));
        agy_bt_rc    = rc;
        return rc;
    };
    auto&       stk = os::rtos::this_thread::thread().stack();

    std::printf("\n=== Agy-ShLib board test (%s) ===\n", suf);
    check(vol->mounted, "card mounted");
    check(tlb_uos_psram_ok() == (AGY_BT_PSRAM != 0), "PSRAM as expected for this board");
    check(agy_shm_base() != nullptr &&
          agy_shm_size() == (AGY_BT_PSRAM ? (512u * 1024u) : 2048u),
          "direct SHM size (2 KB SRAM / 512 KB PSRAM)");
    if (!vol->mounted) { agy_bt_done = 1u; return; }

    // The flash keeps the modules linked at the end of an earlier run of this firmware.
    const bool warm = env.flash->find_by_name(flash_kind::app, env.machine, app("app_alpha", nm)) != nullptr &&
                      env.flash->find_by_name(flash_kind::app, env.machine, nm)->build_id == env.flash->build_id();
    bool seeded = true;
    for (uint32_t i = 0u; i < agy_module_count; ++i) {
        const auto& m = agy_modules[i];
        if (on_card(vol, m) == 1) continue;
        seeded = fat32_write_file(vol, m.name, m.begin, static_cast<uint32_t>(m.end - m.begin)) == 0 &&
                 on_card(vol, m) == 1 && seeded;
    }
    check(seeded, "modules on the card");
    if (env.sym_db && env.sym_db->ready()) {
        check(env.sym_db->sync_sd(false) && env.sym_db->complete(), "sym_db synced with seeded card");
        const auto dbs = env.sym_db->stats();
        check(dbs.lib_count >= 10u && dbs.app_count >= 10u && dbs.base_symbols > 200u,
              "sym_db indexed libs and apps on card");
    }

    check(clock_never_back(0u), "clock never goes back, core 0");
    check(clock_never_back(1u), "clock never goes back, core 1");

    check(counters_all(), "the counters of shared_ptr, changed by both cores");
    check(wake_all(), "two cores wake each other, no wake-up lost");

    const auto s0 = env.loader->stats();
    const auto m0 = global_mem().stats();
    const uint32_t table0 = env.sym_db ? env.sym_db->table_bytes() : 0u;
    // As the guide says (readme-agy-shared.md, 7.3): alpha, beta, gamma, alpha again.
    check(run("app_alpha") == 0, "app_alpha");
    if (warm) check(env.loader->stats().app_links == s0.app_links && env.loader->stats().shlib_links == s0.shlib_links,
                    "after a restart: app_alpha from the flash, nothing linked");
    check(run("app_beta") == 0, "app_beta");
    check(run("app_gamma") == 0, "app_gamma");
    const auto f1 = env.flash->stats();
    check(run("app_alpha") == 0 && env.flash->stats().sector_erases == f1.sector_erases, "app_alpha again, no flash write");
    if (env.print_mem) env.print_mem(env.ctx);
    check(run("app_mt_cpp") == 0, "app_mt_cpp: two libraries, exceptions, threads");
    check(run("app_mt_cpp2") == 0, "app_mt_cpp2");

    check(run2("app_alpha", "app_beta") == 0, "app_alpha and app_beta together");
    check(run2("app_mt_cpp", "app_mt_cpp2") == 0, "app_mt_cpp and app_mt_cpp2 together");
    check(slots_while_running(*env.loader, app("app_alpha", nm), app("app_beta", nm2)),
          "import slots change while the other core uses them");

    // Fault 3: another libbroker on the card: libcompute must be linked again too.
    const auto* br = module(lib("libbroker", nm));
    const uint32_t br_n = br ? static_cast<uint32_t>(br->end - br->begin) : 0u;
    auto* longer = br ? static_cast<uint8_t*>(global_mem().alloc(br_n + 4u, 8u, mem_tier::any)) : nullptr;
    if (longer) {
        std::memcpy(longer, br->begin, br_n);
        std::memset(longer + br_n, 0, 4u);
        const auto s1 = env.loader->stats();
        check(fat32_write_file(vol, nm, longer, br_n + 4u) == 0, "write a changed libbroker");
        if (env.sym_db && env.sym_db->ready()) (void)env.sym_db->on_file_saved(nm);
        check(run("app_mt_cpp") == 0, "app_mt_cpp with the changed libbroker");
        check(env.loader->stats().shlib_links == s1.shlib_links + 2u, "changed libbroker: libcompute linked again");
        lib("libbroker", nm);
        check(fat32_write_file(vol, nm, br->begin, br_n) == 0, "write the first libbroker back");
        if (env.sym_db && env.sym_db->ready()) (void)env.sym_db->on_file_saved(nm);
        check(run("app_mt_cpp") == 0, "app_mt_cpp with the first libbroker");
        global_mem().free(longer);
    } else {
        check(false, "no libbroker, or no memory");
    }

    // Lib -> App mutable variables & App RTTI via per-ASID tlb-smmu data pages!
    check(run("app_var") == 0, "variable of the app: read and written by single-copy lib");
    check(run("app_var2") == 0, "second app using the same libvar");
    check(run2("app_var", "app_var2") == 0,
          "app_var and app_var2 together (per-ASID variable isolation)");
    check(run("app_var_big") == 0, "variable of the app with 3 pages");
    check(run2("app_var", "app_var_big") == 0, "app_var and app_var_big together");
    check(report_is_right(env, app("app_var_big", nm)) && report_is_right(env, app("app_var", nm)),
          "option -p: real addresses hold the virtual data");
    check(agy::shell_exec_line(env, "run -p app_var") == 0 && agy::shell_exec_line(env, "demo -p app_var app_var2") == 0 &&
          agy::shell_exec_line(env, "spawn -w -p app_var app_var2") == 0, "option -p with run, demo and spawn");
    check(run("app_var_sec") != 0 && std::strcmp(env.loader->last_symbol(), "app_var") == 0,
          "variable of the app inside a section with others: refused");
    // The same app twice: two copies, each with its own variables; both stay for the next time.
    check(run2("app_var", "app_var") == 0, "app_var twice together");
    check(run2("app_alpha", "app_alpha") == 0, "app_alpha twice together");
    const auto tw = env.loader->stats();
    check(run("app_alpha") == 0 && run2("app_alpha", "app_alpha") == 0 &&
          run("app_alpha") == 0 && env.loader->stats().app_links == tw.app_links, "app_alpha alone, twice, alone: nothing linked");
    check(run("app_rtti") == 0, "type information of the app: dynamic_cast and catch both ways");
    // Fault 6.
    check(run("app_static") == 0, "static objects inside one another, and in three threads");
    check(run("app_vram") == 0, "1 MB of virtual memory");

    // "[pid name] " in front of each line when several apps run at a time, and only then.
    {
        static lines_check lc;
        auto lines = [&](const char* cmd) {
            lc = lines_check{};
            app_print_set_tap([](const char* s, uint32_t n) { lc.feed(s, n); });
            agy_bt_rc = agy::shell_exec_line(env, cmd);
            app_print_set_tap(nullptr);
            return agy_bt_rc == 0;
        };
        check(lines("run app_lines") && lc.total() == 0u, "one app alone: its lines are not marked");
        check(lines("demo app_lines app_lines") && lc.good(2u), "two apps: [pid name] in front of each line");
        check(lines("spawn -w app_lines app_lines app_lines app_lines") && lc.good(4u), "four apps on two cores: no line mixed or lost");
    }

    // After a fault in a card transfer the next transfer starts the card again.
    {
        static uint8_t before[1024], after[1024];
        auto fault_in_transfer = []() {
            const uint32_t s = tlb_port_sd_lock();
            tlb_port_sd_recover(); // As the fault handler does
            tlb_port_sd_unlock(s); // Only for the interrupts: the lock is free
        };
        bool ok = tlb_sd_read_sectors(0u, 2u, before) == 0;
        fault_in_transfer();
        ok = ok && tlb_sd_reset_req != 0u && tlb_sd_read_sectors(0u, 2u, after) == 0;
        check(ok && tlb_sd_reset_req == 0u && std::memcmp(before, after, sizeof(before)) == 0,
              "the card starts again after a fault in a transfer");
        for (uint32_t i = 0u; i < sizeof(before); ++i) before[i] = static_cast<uint8_t>(i * 7u + (i >> 8));
        std::memset(after, 0, sizeof(after));
        uint32_t n = 0u;
        fault_in_transfer();
        ok = fat32_write_file(vol, "RESTART.TMP", before, sizeof(before)) == 0;
        fault_in_transfer();
        ok = ok && fat32_read_file(vol, "RESTART.TMP", after, sizeof(after), &n) == 0 && n == sizeof(after);
        (void)fat32_remove_file(vol, "RESTART.TMP");
        check(ok && std::memcmp(before, after, sizeof(before)) == 0, "a file written and read after such restarts");
    }

    agy_bt_rc = agy::shell_exec_line(env, "run app_work (libwork)");
    check(agy_bt_rc == 0, "app_work, with (libwork) and argc==1");
    agy_bt_rc = agy::shell_exec_line(env, "app_work --expect p1 p2 (libwork)");
    check(agy_bt_rc == 0, "app_work --expect p1 p2 (libwork): params vs libs");
    check(run("app_work") == 0, "app_work: virtual calls, exception, threads, 1 MB");

#if defined(__arm__)
    check(reservation_of_thread(), "atomic in virtual memory: only the thread that reserved it");
#endif

    // Three libraries that need each other: variables, classes, exceptions in all directions.
    const auto pr0 = env.loader->stats();
    check(agy::shell_exec_line(env, "app_pair (libpair_c, libpair_a)") == 0,
          "app_pair (libpair_c, libpair_a): three libraries that need each other");
    check(run("app_pair2") == 0, "app_pair2: the same three, with a larger variable of the app");
    check(run2("app_pair", "app_pair2") == 0, "app_pair and app_pair2 together");
    check(env.loader->stats().shlib_links <= pr0.shlib_links + 6u, "the three libraries: linked once, and once more for the larger variable");

    // Three apps at once on two libraries: each library is linked once, and is in the Flash once.
    {
        char       l1[48], l2[48];
        std::snprintf(l1, sizeof(l1), "libkinds-%s.lib", suf);
        std::snprintf(l2, sizeof(l2), "libkinds2-%s.lib", suf);
        const auto copies = [&](const char* lib) { return flash_copies(*env.flash, flash_kind::shlib, env.machine, lib); };
        const uint32_t missing = (copies(l1) == 0u ? 1u : 0u) + (copies(l2) == 0u ? 1u : 0u);
        const uint32_t links   = env.loader->stats().shlib_links;
        check(agy::shell_exec_line(env, "spawn app_kinds ; app_kinds2 ; app_kinds3") == 0 && env.loader->active_app_count() == 3u,
              "three apps with two libraries are loaded at the same time");
        agy_bt_rc = agy::shell_exec_line(env, "wait all");
        check(agy_bt_rc == 0, "three apps with two libraries: each has its own values");
        std::printf("  libraries linked: %lu, copies in the Flash: %lu and %lu\n", static_cast<unsigned long>(env.loader->stats().shlib_links - links),
                    static_cast<unsigned long>(copies(l1)), static_cast<unsigned long>(copies(l2)));
        check(env.loader->stats().shlib_links - links <= 2u && env.loader->stats().shlib_links - links >= missing &&
              copies(l1) == 1u && copies(l2) == 1u, "each of the two libraries is in the Flash once");
        const uint32_t w0 = env.flash->stats().page_programs;
        agy_bt_rc         = agy::shell_exec_line(env, "spawn -w app_kinds ; app_kinds2 ; app_kinds3");
        check(agy_bt_rc == 0 && env.flash->stats().page_programs == w0, "the three apps again: nothing is written to the Flash");
        // In another order an app may get another address for its variables, and is linked again. A library never.
        const uint32_t links1 = env.loader->stats().shlib_links;
        agy_bt_rc             = agy::shell_exec_line(env, "spawn -w app_kinds3 ; app_kinds ; app_kinds2");
        check(agy_bt_rc == 0 && env.loader->stats().shlib_links == links1 && copies(l1) == 1u && copies(l2) == 1u,
              "the three apps in another order: the libraries are not linked again");
    }

    // Every kind of symbol, both ways: two apps and two libraries, alone and together.
    agy_bt_rc = agy::shell_exec_line(env, "run app_kinds");
    check(agy_bt_rc == 0, "app_kinds: every kind of symbol, app <-> two libraries");
    agy_bt_rc = agy::shell_exec_line(env, "run app_kinds2 (libkinds, libkinds2)");
    check(agy_bt_rc == 0, "app_kinds2: the same names, other values");
    check(run2("app_kinds", "app_kinds2") == 0, "app_kinds and app_kinds2 together, with the same two libraries");

    // The same name in two libraries: the one in ( ) is used, loaded already or not.
    agy_bt_rc = agy::shell_exec_line(env, "run app_dup");
    check(agy_bt_rc == 1 || agy_bt_rc == 2, "app_dup: two libraries have the name");
    check(agy::shell_exec_line(env, "run app_dup (libdup_a)") == 1 && agy::shell_exec_line(env, "run app_dup (libdup_b)") == 2 &&
          agy::shell_exec_line(env, "run app_dup (libdup_a)") == 1, "app_dup: the library in ( ) is used");
    check(agy::shell_exec_line(env, "run app_dup_ab (libdup_b)") == 2 && agy::shell_exec_line(env, "run app_dup_ab (libdup_a)") == 1,
          "app_dup_ab: needs both, the one in ( ) is used");
    agy_bt_rc = agy::shell_exec_line(env, "run app_dup_c");
    check(agy_bt_rc == 1 || agy_bt_rc == 2, "app_dup_c: through a third library");

    // The tables of the loader: 32 libraries (16 of them in a ring), 320 functions, 32 variables; 16 apps.
    check(run("app_many") == 0, "app_many: 32 libraries");
    check(run2("app_many", "app_many") == 0, "app_many twice together");
    check(crowd(*env.loader, app("app_var", nm), app("app_var2", nm2)), "16 apps together, or as many as page tables");
    check(many_threads(), "more than 16 threads, one too many is refused");

    // The standard C++ library (libcxx), one copy for two apps and for libwords.
    const auto cxx0 = env.loader->stats();
    check(run("app_cxx1") == 0, "app_cxx1: vector, string, map, atomic, threads, libwords");
    check(run("app_cxx2") == 0, "app_cxx2: the same library");
    check(run("app_stdcpp") == 0, "app_stdcpp: future, async, thread_local");
    check(run2("app_stdcpp", "app_cxx1") == 0, "app_stdcpp and app_cxx1 together");
    check(run2("app_cxx1", "app_cxx2") == 0, "app_cxx1 and app_cxx2 together");
    check(run2("app_cxx1", "app_cxx1") == 0, "app_cxx1 twice together");
    check(env.loader->stats().shlib_links <= cxx0.shlib_links + 2u, "libcxx and libwords linked once");

    // Live SMP `spawn`, `wait`, `kill`, `ps`, `shm` + Direct Shared RAM & Virtual `tlb_shm` IPC!
    {
        const auto m_ipc0 = global_mem().stats();
        agy_bt_rc = agy::shell_exec_line(env, "spawn app_prod --count 64 ; app_cons --count 64 --unlink");
        if (agy_bt_rc == 0) agy_bt_rc = agy::shell_exec_line(env, "wait");
        check(agy_bt_rc == 0 && agy::shm::region_info().seg_count == 0u,
              "spawn bg app_prod + app_cons IPC via Direct SHM");

        agy_bt_rc = agy::shell_exec_line(env, "spawn -w app_prod --count 64 --seg r2 ; app_cons --count 64 --seg r2 --unlink");
        check(agy_bt_rc == 0 && agy::shm::region_info().seg_count == 0u,
              "spawn -w app_prod + app_cons IPC (64 msgs)");

        bool again = true;
        for (int i = 0; i < 10; ++i) again = agy::shell_exec_line(env, "spawn -w app_prod app_cons") == 0 && again;
        again = agy::shell_exec_line(env, "spawn -w app_cons app_prod") == 0 && again;
        const int ring_rm = agy::shell_exec_line(env, "shm rm ipc_ring");
        check(again && ring_rm == 0 && agy::shm::region_info().seg_count == 0u,
              "spawn -w app_prod app_cons again and again, without --unlink");

        agy_bt_rc = agy::shell_exec_line(env, "spawn app_prod --forever --seg held");
        os::rtos::sysclock.sleep_for(40u);
        const int  held_rm = agy::shell_exec_line(env, "shm rm held");
        const bool kept    = agy::shm::region_info().seg_count == 1u;
        const int  held_w  = agy::shell_exec_line(env, "kill app_prod") + agy::shell_exec_line(env, "wait");
        check(agy_bt_rc == 0 && held_rm == 0 && kept && held_w == 0 && agy::shm::region_info().seg_count == 0u,
              "shm rm while the app uses the segment: freed when the app ends");

        agy_bt_rc = agy::shell_exec_line(env, "spawn app_prod --forever --seg live_r");
        os::rtos::sysclock.sleep_for(40u);
        const int ps_rc   = agy::shell_exec_line(env, "ps");
        const int shm_rc  = agy::shell_exec_line(env, "shm");
        const int kill_rc = agy::shell_exec_line(env, "kill app_prod");
        const int wait_rc = agy::shell_exec_line(env, "wait");
        const int rm_rc   = agy::shell_exec_line(env, "shm rm live_r");
        check(agy_bt_rc == 0 && ps_rc == 0 && shm_rc == 0 && kill_rc == 0 &&
              wait_rc == 0 && rm_rc == 0 && agy::shm::region_info().seg_count == 0u,
              "spawn --forever + ps + shm + kill + wait + shm rm");

        agy_bt_rc = agy::shell_exec_line(env, "spawn -w app_alpha (libdsp) app_beta (libdsp)");
        check(agy_bt_rc == 0, "spawn -w shorthand app_alpha (libdsp) app_beta (libdsp)");

        auto* vp = static_cast<uint32_t*>(tlb_shm_open("bt_vseg", 4096u, TLB_SHM_CREAT));
        bool v_ok = (vp != nullptr);
        if (vp) {
            vp[0] = 0x12345678u;
            v_ok  = (vp[0] == 0x12345678u) && (tlb_shm_close("bt_vseg") == TLB_OK) &&
                    (agy::shell_exec_line(env, "shm rm bt_vseg") == 0);
        }
        check(v_ok && agy::shell_exec_line(env, "shm clear") == 0,
              "virtual tlb_shm open/rw/close/unlink + shm clear");
        check(global_mem().stats().sram_used_bytes == m_ipc0.sram_used_bytes,
              "spawn + SHM IPC leaks 0 SRAM");
    }

    // Fault 1.
    agy_bt_stack_left = static_cast<uint32_t>(stk.available());
    check(stk.check_bottom_magic() && agy_bt_stack_left >= 1024u, "main stack: 1 KB or more never used");
    agy_bt_sram_lost = static_cast<int>(global_mem().stats().sram_used_bytes) - static_cast<int>(m0.sram_used_bytes);
    // The symbol database keeps one block more if there are more modules now (without PSRAM: in the SRAM).
    const int table = env.sym_db ? static_cast<int>(env.sym_db->table_bytes() - table0) : 0;
    std::printf("  SRAM in use: %d B more than at the start, table of the symbol database: %d B more\n", static_cast<int>(agy_bt_sram_lost), table);
    if (table > 0 && agy_bt_sram_lost == table) agy_bt_sram_lost = 0;
    check(agy_bt_sram_lost == 0, "no SRAM lost");

    // The test's own modules leave the card; the examples stay.
    for (const char* b : {"app_kinds", "app_kinds2", "app_kinds3", "app_dup", "app_dup_ab", "app_dup_c", "app_var", "app_var2", "app_var_big", "app_var_sec", "app_rtti", "app_lines", "app_static", "app_vram", "app_work", "app_pair", "app_pair2", "app_many", "app_cxx1", "app_cxx2", "app_stdcpp"}) (void)fat32_remove_file(vol, app(b, nm));
    for (const char* b : {"libkinds", "libkinds2", "libdup_a", "libdup_b", "libdup_c", "libvar", "librtti", "libwork", "libpair_a", "libpair_b", "libpair_c", "libwords"}) (void)fat32_remove_file(vol, lib(b, nm));
    for (uint32_t i = 0u; i < agy_module_count; ++i) {
        if (std::strncmp(agy_modules[i].name, "libmany_", 8u) == 0) (void)fat32_remove_file(vol, agy_modules[i].name);
    }
    if (env.sym_db && env.sym_db->ready()) (void)env.sym_db->sync_sd(false);
    std::printf("=== Agy-ShLib board test: %lu passed, %lu failed, %lu bytes of main stack never used ===\n",
                static_cast<unsigned long>(agy_bt_pass), static_cast<unsigned long>(agy_bt_fail),
                static_cast<unsigned long>(agy_bt_stack_left));
    agy_bt_done = 1u;
}

} // namespace agy
