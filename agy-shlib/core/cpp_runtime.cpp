#include "cpp_runtime.hpp"
#include "mem_mgr.hpp"
#include "../loader/agy_reloc.hpp"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(AGY_HW_BUILD)
#include <tlb_smmu/posix.h>
#endif

namespace agy {

namespace {

// ---- Exported wrappers resolved directly by ET_REL apps & single-copy libs ----
extern "C" void* agy_rt_malloc(size_t n) {
    return global_mem().alloc(n ? n : 8u, 8u, mem_tier::any);
}

extern "C" void agy_rt_free(void* p) {
    global_mem().free(p);
}

extern "C" void* agy_rt_calloc(size_t cnt, size_t sz) {
    const size_t total = cnt * sz;
    void* p = agy_rt_malloc(total);
    if (p && total) std::memset(p, 0, total);
    return p;
}

extern "C" void* agy_rt_new(size_t n) {
    // Large allocations (>= 8 KB) can route to VRAM when HW build is active.
#if defined(AGY_HW_BUILD)
    if (n >= 8192u) {
        if (void* vp = tlb_vmalloc(n)) return vp;
    }
#endif
    return agy_rt_malloc(n);
}

extern "C" void agy_rt_delete(void* p) {
    if (!p) return;
#if defined(AGY_HW_BUILD)
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    if (a >= 0x60000000u && a < 0x70000000u) {
        tlb_vfree(p);
        return;
    }
#endif
    agy_rt_free(p);
}

extern "C" void agy_rt_delete_sized(void* p, size_t) {
    agy_rt_delete(p);
}

extern "C" void agy_rt_pure_virtual() {
    std::printf("[agy-rt] FATAL: pure virtual function called!\n");
    for (;;) {}
}

extern "C" void agy_rt_unresolved_trap() {
    std::printf("[agy-rt] FATAL: called unbound external app symbol veneer!\n");
    for (;;) {}
}

extern "C" int agy_rt_cxa_atexit(void (*)(void*), void*, void*) {
    return 0;
}

extern "C" int agy_rt_aeabi_atexit(void*, void (*)(void*), void*) {
    return 0;
}

extern "C" int agy_rt_guard_acquire(uint64_t* g) {
    return (*reinterpret_cast<volatile uint8_t*>(g) == 0u) ? 1 : 0;
}

extern "C" void agy_rt_guard_release(uint64_t* g) {
    *reinterpret_cast<volatile uint8_t*>(g) = 1u;
}

extern "C" void agy_rt_guard_abort(uint64_t*) {}

extern "C" int agy_rt_printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = std::vprintf(fmt, ap);
    va_end(ap);
    return r;
}

extern "C" int agy_rt_puts(const char* s) {
    return std::puts(s);
}

extern "C" int agy_rt_snprintf(char* buf, size_t cap, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = std::vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return r;
}

extern "C" float agy_rt_sinf(float x)  { return std::sin(x); }
extern "C" float agy_rt_cosf(float x)  { return std::cos(x); }
extern "C" float agy_rt_sqrtf(float x) { return std::sqrt(x); }
extern "C" float agy_rt_logf(float x)  { return std::log(x); }

extern "C" void* agy_rt_memcpy(void* d, const void* s, size_t n)  { return std::memcpy(d, s, n); }
extern "C" void* agy_rt_memmove(void* d, const void* s, size_t n) { return std::memmove(d, s, n); }
extern "C" void* agy_rt_memset(void* d, int c, size_t n)          { return std::memset(d, c, n); }
extern "C" int   agy_rt_memcmp(const void* a, const void* b, size_t n) { return std::memcmp(a, b, n); }
extern "C" size_t agy_rt_strlen(const char* s)                    { return std::strlen(s); }
extern "C" int   agy_rt_strcmp(const char* a, const char* b)      { return std::strcmp(a, b); }

#if !defined(AGY_HW_BUILD)
extern "C" void* agy_host_vmalloc(size_t n) { return std::calloc(1, n ? n : 1); }
extern "C" void  agy_host_vfree(void* p)    { std::free(p); }
#endif

struct export_ent {
    const char* name;
    uintptr_t   addr;
};

#define AGY_EXP(sym, fn) { sym, reinterpret_cast<uintptr_t>(&(fn)) }

static const export_ent kRuntimeExports[] = {
    AGY_EXP("malloc",               agy_rt_malloc),
    AGY_EXP("free",                 agy_rt_free),
    AGY_EXP("calloc",               agy_rt_calloc),
    AGY_EXP("_Znwj",                agy_rt_new),
    AGY_EXP("_Znaj",                agy_rt_new),
    AGY_EXP("_ZdlPv",               agy_rt_delete),
    AGY_EXP("_ZdaPv",               agy_rt_delete),
    AGY_EXP("_ZdlPvj",              agy_rt_delete_sized),
    AGY_EXP("_ZdaPvj",              agy_rt_delete_sized),
    AGY_EXP("__cxa_pure_virtual",   agy_rt_pure_virtual),
    AGY_EXP("__cxa_deleted_virtual",agy_rt_pure_virtual),
    AGY_EXP("__cxa_atexit",         agy_rt_cxa_atexit),
    AGY_EXP("__aeabi_atexit",       agy_rt_aeabi_atexit),
    AGY_EXP("__cxa_guard_acquire",  agy_rt_guard_acquire),
    AGY_EXP("__cxa_guard_release",  agy_rt_guard_release),
    AGY_EXP("__cxa_guard_abort",    agy_rt_guard_abort),
    AGY_EXP("printf",               agy_rt_printf),
    AGY_EXP("puts",                 agy_rt_puts),
    AGY_EXP("snprintf",             agy_rt_snprintf),
    AGY_EXP("memcpy",               agy_rt_memcpy),
    AGY_EXP("memmove",              agy_rt_memmove),
    AGY_EXP("memset",               agy_rt_memset),
    AGY_EXP("memcmp",               agy_rt_memcmp),
    AGY_EXP("strlen",               agy_rt_strlen),
    AGY_EXP("strcmp",               agy_rt_strcmp),
    AGY_EXP("sinf",                 agy_rt_sinf),
    AGY_EXP("cosf",                 agy_rt_cosf),
    AGY_EXP("sqrtf",                agy_rt_sqrtf),
    AGY_EXP("logf",                 agy_rt_logf),
#if defined(AGY_HW_BUILD)
    AGY_EXP("tlb_vmalloc",          tlb_vmalloc),
    AGY_EXP("tlb_vmalloc_global",   tlb_vmalloc_global),
    AGY_EXP("tlb_vfree",            tlb_vfree),
    AGY_EXP("tlb_mmap",             tlb_mmap),
    AGY_EXP("tlb_munmap",           tlb_munmap),
    AGY_EXP("tlb_madvise",          tlb_madvise),
#else
    AGY_EXP("tlb_vmalloc",          agy_host_vmalloc),
    AGY_EXP("tlb_vmalloc_global",   agy_host_vmalloc),
    AGY_EXP("tlb_vfree",            agy_host_vfree),
#endif
};

#undef AGY_EXP

void run_array(uint32_t base, uint32_t count, bool reverse) noexcept {
    if (!base || count == 0u) return;
    const auto* arr = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(base));
    if (!reverse) {
        for (uint32_t i = 0u; i < count; ++i) {
            if (arr[i]) reinterpret_cast<void (*)()>(static_cast<uintptr_t>(arr[i]))();
        }
    } else {
        for (uint32_t i = count; i > 0u; --i) {
            if (arr[i - 1u]) reinterpret_cast<void (*)()>(static_cast<uintptr_t>(arr[i - 1u]))();
        }
    }
}

} // namespace

bool runtime_symbol_find(void*, std::string_view name, uint32_t& out_addr) noexcept {
    for (const auto& e : kRuntimeExports) {
        if (name == e.name) {
            out_addr = static_cast<uint32_t>(e.addr);
            return true;
        }
    }
    return false;
}

uint32_t unresolved_trap_addr() noexcept {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&agy_rt_unresolved_trap));
}

int run_loaded_app(const reloc::app_instance& app, int argc, char** argv) noexcept {
    // 1. Run attached shared libraries' .init_array first (dependency order).
    for (uint32_t i = 0u; i < app.nlibs; ++i) {
        if (app.libs[i]) {
            run_array(app.libs[i]->hdr.init_base, app.libs[i]->hdr.init_count, false);
        }
    }
    // 2. Run app's .init_array.
    run_array(app.hdr.init_base, app.hdr.init_count, false);

    // 3. Call app_entry(argc, argv).
    using entry_fn_t = int (*)(int, char**);
    const uint32_t raw_entry = app.hdr.code_run + app.hdr.entry_off;
    const uint32_t exec_entry = (app.machine == reloc::kMachineArm) ? (raw_entry | 1u) : raw_entry;
    const int rc = reinterpret_cast<entry_fn_t>(static_cast<uintptr_t>(exec_entry))(argc, argv);

    // 4. Run app's .fini_array, then shared libraries' .fini_array in reverse order.
    run_array(app.hdr.fini_base, app.hdr.fini_count, true);
    for (uint32_t i = app.nlibs; i > 0u; --i) {
        if (app.libs[i - 1u]) {
            run_array(app.libs[i - 1u]->hdr.fini_base, app.libs[i - 1u]->hdr.fini_count, true);
        }
    }
    return rc;
}

} // namespace agy
