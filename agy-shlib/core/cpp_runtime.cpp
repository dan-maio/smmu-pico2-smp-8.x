#include "cpp_runtime.hpp"
#include "agy_shm.hpp"
#include "app_heap.hpp"
#include "app_print.hpp"
#include "rt_memory.hpp"
#include "atomic_rt.hpp"
#include "wait_list.hpp"
#include "timed_wait.hpp"
#include "mem_mgr.hpp"
#include "../loader/agy_reloc.hpp"

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#if defined(AGY_HW_BUILD)
#include <cmsis-plus/rtos/os.h>
#include <tlb_smmu/posix.h>
#include <tlb_smmu/tlb_smmu.h>
#include <tlb_smmu/uos_smp.h>
#include <unwind.h>
#endif

// ============================================================================
// Hardware C++ Exception Unwinding (Per-Thread EH Globals + Dynamic Allocator)
// ============================================================================
#if defined(AGY_HW_BUILD)

namespace {

#if defined(__arm__)
struct agy_cxa_header_t {
    int                   reference_count;
    void*                 type;
    void*                 destructor;
    void*                 unexpected_handler;
    void*                 terminate_handler;
    void*                 next_exception;
    int                   handler_count;
    void*                 next_propagating;
    int                   propagation_count;
    _Unwind_Control_Block unwind_header;
};
static_assert(sizeof(agy_cxa_header_t) == 128u, "ARM EHABI __cxa_refcounted_exception size mismatch");
#else
struct agy_cxa_header_t {
    alignas(16) unsigned char raw[96];
};
static_assert(sizeof(agy_cxa_header_t) == 96u, "RV32 Itanium __cxa_refcounted_exception size mismatch");
#endif

// Per-µOS++-thread __cxa_eh_globals table so Core 0 & Core 1 threads can throw concurrently!
/// Threads of all apps together, and with them the main thread of each app. One more
/// is not made: std::thread throws then. main.cpp gives tlb_smmu as many places.
constexpr uint32_t kMaxThreads   = 48u;
constexpr uint32_t kMaxEhThreads = kMaxThreads + agy::reloc::kMaxActiveApps;
#if defined(AGY_HW_BUILD)
static_assert(TLB_MAX_THREAD_BINDS >= kMaxEhThreads && DL_EXIDX_MAX >= agy::reloc::kMaxLinkedImages, "see CMakeLists.txt");
#endif
struct eh_thread_slot {
    void*    th;
    uint32_t globals[4]; // { caughtExceptions, uncaughtExceptions }
    void*    data;       // agy_thread_set_data()
    void (*end)(void*);
};
eh_thread_slot     s_eh_slots[kMaxEhThreads]{};
uint32_t           s_eh_fallback[4]{};
os::rtos::mutex    s_eh_slot_mtx{"eh-slots"};

void eh_release_thread_slot(void* th) noexcept {
    if (!th) return;
    s_eh_slot_mtx.lock();
    for (auto& sl : s_eh_slots) {
        if (sl.th == th) {
            sl = eh_thread_slot{};
            break;
        }
    }
    s_eh_slot_mtx.unlock();
}

void* eh_get_thread_globals() noexcept {
    void* cur = &os::rtos::this_thread::thread();
    for (auto& sl : s_eh_slots) {
        if (sl.th == cur) return sl.globals;
    }
    s_eh_slot_mtx.lock();
    for (auto& sl : s_eh_slots) {
        if (sl.th == cur) {
            s_eh_slot_mtx.unlock();
            return sl.globals;
        }
    }
    for (auto& sl : s_eh_slots) {
        if (!sl.th) {
            sl    = eh_thread_slot{};
            sl.th = cur;
            s_eh_slot_mtx.unlock();
            return sl.globals;
        }
    }
    s_eh_slot_mtx.unlock();
    return s_eh_fallback;
}

/// The place of the running thread, or nullptr.
eh_thread_slot* my_slot() noexcept {
    void* cur = &os::rtos::this_thread::thread();
    for (auto& sl : s_eh_slots) if (sl.th == cur) return &sl;
    return nullptr;
}

// Two cores can count the users of one exception, and the chip can do that only in the
// SRAM. When the SRAM is full, a few places are left here; the PSRAM is the last choice.
struct alignas(16) eh_place { uint8_t bytes[256]; };
eh_place           s_eh_places[4];
std::atomic<bool>  s_eh_taken[4]{};

void* eh_alloc(size_t n) noexcept {
    if (void* p = agy::global_mem().alloc(n, 16u, agy::mem_tier::sram_only)) return p;
    if (n <= sizeof(eh_place)) {
        for (uint32_t i = 0u; i < 4u; ++i) if (!s_eh_taken[i].exchange(true)) return &s_eh_places[i];
    }
    return agy::global_mem().alloc(n, 16u, agy::mem_tier::any);
}
void eh_free(void* p) noexcept {
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (p == &s_eh_places[i]) {
            s_eh_taken[i] = false;
            return;
        }
    }
    agy::global_mem().free(p);
}

[[noreturn]] void agy_terminate_handler() {
    std::printf("[agy-rt] FATAL: uncaught C++ exception (std::terminate)\n");
    for (;;) {}
}

} // namespace

namespace __cxxabiv1 {
void (*__terminate_handler)() = agy_terminate_handler;
}

extern "C" void* __cxa_get_globals(void) {
    return eh_get_thread_globals();
}

extern "C" void* __cxa_get_globals_fast(void) {
    return eh_get_thread_globals();
}

// One pointer for each thread: libcxx.lib keeps its thread_local variables there.
// @p end runs in the thread, after its function (of an app: after main).
extern "C" void* agy_thread_data() {
    const auto* sl = my_slot();
    return sl ? sl->data : nullptr;
}
extern "C" int agy_thread_set_data(void* data, void (*end)(void*)) {
    if (data) (void)eh_get_thread_globals(); // takes a place
    auto* sl = my_slot();
    if (!sl) return data ? -1 : 0;
    sl->data = data;
    sl->end  = end;
    return 0;
}
static void end_thread_data() noexcept {
    const auto* sl = my_slot();
    if (sl && sl->data && sl->end) sl->end(sl->data);
}

extern "C" void* __cxa_allocate_exception(size_t thrown_size) {
    void* p = eh_alloc(sizeof(agy_cxa_header_t) + thrown_size);
    if (!p) agy_terminate_handler();
    std::memset(p, 0, sizeof(agy_cxa_header_t));
    return static_cast<uint8_t*>(p) + sizeof(agy_cxa_header_t);
}

// For std::rethrow_exception: one more header for the same exception, no longer than the first.
extern "C" void* __cxa_allocate_dependent_exception() {
    void* p = eh_alloc(sizeof(agy_cxa_header_t));
    if (!p) agy_terminate_handler();
    return std::memset(p, 0, sizeof(agy_cxa_header_t));
}
extern "C" void __cxa_free_dependent_exception(void* p) { eh_free(p); }

extern "C" void __cxa_free_exception(void* obj) {
    if (!obj) return;
    eh_free(static_cast<uint8_t*>(obj) - sizeof(agy_cxa_header_t));
}

#if defined(__riscv)
extern "C" {
extern const char __eh_frame_start[];
void  __register_frame_info(const void* begin, void* ob);
void* __deregister_frame_info(const void* begin);
struct dwarf_eh_bases;
const void* __real__Unwind_Find_FDE(void* pc, dwarf_eh_bases* bases);
}

namespace {
constexpr uint32_t       kMaxEhFrames = agy::reloc::kMaxLinkedImages;
os::rtos::mutex_recursive s_fde_mtx{"eh-fde"};
struct eh_frame_slot {
    const void* begin;
    uint32_t    ob[8]; // libgcc struct object (24 B)
    bool        used;
};
eh_frame_slot s_eh_frames[kMaxEhFrames]{};
uint32_t      s_fw_eh_ob[8]{};
} // namespace

extern "C" const void* __wrap__Unwind_Find_FDE(void* pc, dwarf_eh_bases* bases) {
    s_fde_mtx.lock();
    const void* f = __real__Unwind_Find_FDE(pc, bases);
    s_fde_mtx.unlock();
    return f;
}

extern "C" void agy_rt_register_frame_info(const void* begin, void* ob) {
    s_fde_mtx.lock();
    __register_frame_info(begin, ob);
    s_fde_mtx.unlock();
}

extern "C" void* agy_rt_deregister_frame_info(const void* begin) {
    s_fde_mtx.lock();
    void* r = __deregister_frame_info(begin);
    s_fde_mtx.unlock();
    return r;
}
#endif // __riscv

#if defined(__arm__)
extern "C" {
void __aeabi_memcpy(void*, const void*, size_t);
void __aeabi_memcpy4(void*, const void*, size_t);
void __aeabi_memcpy8(void*, const void*, size_t);
void __aeabi_memmove(void*, const void*, size_t);
void __aeabi_memmove4(void*, const void*, size_t);
void __aeabi_memmove8(void*, const void*, size_t);
void __aeabi_memset(void*, size_t, int);
void __aeabi_memset4(void*, size_t, int);
void __aeabi_memset8(void*, size_t, int);
void __aeabi_memclr(void*, size_t);
void __aeabi_memclr4(void*, size_t);
void __aeabi_memclr8(void*, size_t);
}
#endif

// Pull full C++ exception & RTTI symbols from libsupc++ / libgcc once into firmware!
#if defined(__arm__)
#define AGY_CXX_ISA_THROW(X) X(__cxa_end_cleanup)
#define AGY_CXX_ISA_PR(X)    X(__aeabi_unwind_cpp_pr0) X(__aeabi_unwind_cpp_pr1) X(__aeabi_unwind_cpp_pr2)
#define AGY_CXX_ISA_RTTI(X)  X(_ZNKSt9type_infoeqERKS_)
#define AGY_LIBGCC_ISA_SYMS(X)                                                 \
    X(__aeabi_d2f) X(__aeabi_f2d)                                              \
    X(__aeabi_dadd) X(__aeabi_dsub) X(__aeabi_dmul) X(__aeabi_ddiv)            \
    X(__aeabi_i2d) X(__aeabi_ui2d) X(__aeabi_i2f) X(__aeabi_ui2f)              \
    X(__aeabi_fadd) X(__aeabi_fsub) X(__aeabi_fmul) X(__aeabi_fdiv)            \
    X(__aeabi_dcmplt) X(__aeabi_dcmpgt) X(__aeabi_dcmple) X(__aeabi_dcmpge)    \
    X(__aeabi_fcmplt) X(__aeabi_fcmpgt) X(__aeabi_fcmple) X(__aeabi_fcmpge)
#else
#define AGY_CXX_ISA_THROW(X)
#define AGY_CXX_ISA_PR(X)
#define AGY_CXX_ISA_RTTI(X)
#define AGY_LIBGCC_ISA_SYMS(X)                                                 \
    X(__extendsfdf2) X(__truncdfsf2)                                           \
    X(__adddf3) X(__subdf3) X(__muldf3) X(__divdf3)                            \
    X(__addsf3) X(__subsf3) X(__mulsf3) X(__divsf3)                            \
    X(__floatsidf) X(__floatunsidf) X(__floatsisf) X(__floatunsisf)            \
    X(__gtsf2) X(__ltsf2) X(__gesf2) X(__lesf2)                                \
    X(__gtdf2) X(__ltdf2) X(__gedf2) X(__ledf2)
#endif

#define AGY_CXX_ABI_SYMS(X)                                                    \
    X(__cxa_allocate_exception) X(__cxa_free_exception) X(__cxa_throw)         \
    X(__cxa_rethrow) X(__cxa_begin_catch) X(__cxa_end_catch)                   \
    AGY_CXX_ISA_THROW(X) X(__cxa_get_exception_ptr)                            \
    X(__cxa_current_exception_type) X(__cxa_call_unexpected)                   \
    X(__cxa_bad_cast) X(__cxa_bad_typeid) X(_ZSt9terminatev)                   \
    X(__cxa_get_globals) X(__cxa_get_globals_fast)                             \
    X(__gxx_personality_v0) AGY_CXX_ISA_PR(X) X(_Unwind_Resume)                \
    X(__dynamic_cast) AGY_CXX_ISA_RTTI(X)                                      \
    X(_ZTVN10__cxxabiv117__class_type_infoE)                                   \
    X(_ZTVN10__cxxabiv120__si_class_type_infoE)                                \
    X(_ZTVN10__cxxabiv121__vmi_class_type_infoE)                               \
    X(_ZTVN10__cxxabiv119__pointer_type_infoE)                                 \
    X(_ZTIa) X(_ZTIb) X(_ZTIc) X(_ZTIh) X(_ZTIs) X(_ZTIt) X(_ZTIi)             \
    X(_ZTIj) X(_ZTIl) X(_ZTIm) X(_ZTIx) X(_ZTIy) X(_ZTIf) X(_ZTId)             \
    X(_ZTIPKc) X(_ZTIPc) X(_ZTIPKv) X(_ZTIPv) X(_ZTIv)                         \
    X(_ZTISt9exception) X(_ZTVSt9exception) X(_ZNKSt9exception4whatEv)         \
    X(_ZNSt9exceptionD0Ev) X(_ZNSt9exceptionD1Ev) X(_ZNSt9exceptionD2Ev)       \
    X(_ZTISt9bad_alloc) X(_ZTVSt9bad_alloc) X(_ZNKSt9bad_alloc4whatEv)         \
    X(_ZNSt9bad_allocD0Ev) X(_ZNSt9bad_allocD1Ev) X(_ZNSt9bad_allocD2Ev)       \
    X(_ZTISt8bad_cast) X(_ZTVSt8bad_cast) X(_ZNKSt8bad_cast4whatEv)            \
    X(_ZNSt8bad_castD0Ev) X(_ZNSt8bad_castD1Ev) X(_ZNSt8bad_castD2Ev)          \
    X(_ZTISt10bad_typeid)                                                      \
    X(_ZNSt15__exception_ptr13exception_ptr9_M_addrefEv) \
    X(_ZNSt15__exception_ptr13exception_ptr10_M_releaseEv) \
    X(_ZNSt15__exception_ptr13exception_ptrC1EPv) \
    X(_ZSt17current_exceptionv) \
    X(_ZSt17rethrow_exceptionNSt15__exception_ptr13exception_ptrE) \
    X(__cxa_init_primary_exception)

#define AGY_CXX_DECL(s) extern "C" const char agy_abi_##s __asm__(#s);
AGY_CXX_ABI_SYMS(AGY_CXX_DECL)
AGY_LIBGCC_ISA_SYMS(AGY_CXX_DECL)
#undef AGY_CXX_DECL

#endif // AGY_HW_BUILD

namespace agy {

namespace {

// ---- Exported C/C++ memory & standard helpers ------------------------------
// Each app has its own heap (app_heap.hpp); the firmware uses mem_mgr.
const void* this_app() noexcept {
#if defined(AGY_HW_BUILD)
    return tlb_current_space();
#else
    return nullptr;
#endif
}

extern "C" void* agy_rt_malloc(size_t n) {
    return app_heap_alloc(this_app(), n);
}

extern "C" void agy_rt_free(void* p) {
    app_heap_free(p);
}

extern "C" void* agy_rt_calloc(size_t cnt, size_t sz) {
    const size_t total = cnt * sz;
    void* p = agy_rt_malloc(total);
    if (p && total) std::memset(p, 0, total);
    return p;
}

extern "C" void* agy_rt_new(size_t n) {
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

extern "C" void* agy_rt_new_aligned(size_t n, size_t align)    { return new_aligned(n, align, agy_rt_new); }
extern "C" void  agy_rt_delete_aligned(void* p, size_t)         { delete_aligned(p, agy_rt_delete); }
extern "C" void  agy_rt_delete_sized_aligned(void* p, size_t, size_t) { delete_aligned(p, agy_rt_delete); }

extern "C" void agy_rt_pure_virtual() {
    std::printf("[agy-rt] FATAL: pure virtual function called!\n");
    for (;;) {}
}

extern "C" void agy_rt_unresolved_trap() {
    std::printf("[agy-rt] FATAL: called unbound external app symbol veneer!\n");
    for (;;) {}
}

// Destructors of static objects: run by run_loaded_app() when the app ends.
extern "C" int agy_rt_cxa_atexit(void (*fn)(void*), void* obj, void*) {
    return app_heap_atexit(this_app(), fn, obj) ? 0 : -1;
}
extern "C" int agy_rt_aeabi_atexit(void* obj, void (*fn)(void*), void*) {
    return app_heap_atexit(this_app(), fn, obj) ? 0 : -1;
}

// Guard of a function's static object: byte 0 = made (the compiler reads it),
// byte 1 = being made. The mutex is held only to look at them, never while the
// constructor runs: that one may have static objects of its own.
#if defined(AGY_HW_BUILD)
os::rtos::mutex              s_guard_mtx{"cxa-guard"};
os::rtos::condition_variable s_guard_cv{"cxa-guard"};
os::rtos::mutex              s_heap_mtx{"app-heap"};
os::rtos::mutex              s_atomic_mtx{"atomic"};
os::rtos::mutex              s_double_mtx{"print-double"};
os::rtos::mutex              s_print_mtx{"app-print"};
#endif

extern "C" int agy_rt_guard_acquire(uint64_t* g) {
    auto* b = reinterpret_cast<volatile uint8_t*>(g);
    if (b[0] != 0u) return 0;
#if defined(AGY_HW_BUILD)
    s_guard_mtx.lock();
    while (b[0] == 0u && b[1] != 0u) {
        s_guard_cv.wait(s_guard_mtx);
    }
    const bool mine = (b[0] == 0u);
    if (mine) b[1] = 1u;
    s_guard_mtx.unlock();
    return mine ? 1 : 0;
#else
    return 1;
#endif
}

static void agy_rt_guard_end(uint64_t* g, bool made) noexcept {
    auto* b = reinterpret_cast<volatile uint8_t*>(g);
#if defined(AGY_HW_BUILD)
    s_guard_mtx.lock();
    b[1] = 0u;
    if (made) b[0] = 1u;
    s_guard_cv.broadcast();
    s_guard_mtx.unlock();
#else
    if (made) b[0] = 1u;
#endif
}

extern "C" void agy_rt_guard_release(uint64_t* g) { agy_rt_guard_end(g, true); }
extern "C" void agy_rt_guard_abort(uint64_t* g)   { agy_rt_guard_end(g, false); }

struct double_guard {
    explicit double_guard(const char* fmt) noexcept : on(prints_double(fmt)) {
#if defined(AGY_HW_BUILD)
        if (on) s_double_mtx.lock();
#endif
    }
    ~double_guard() noexcept {
#if defined(AGY_HW_BUILD)
        if (on) s_double_mtx.unlock();
#endif
    }
    bool on;
};

extern "C" int agy_rt_printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    double_guard g(fmt);
    const auto* app = app_print_marked(this_app());
    int r = app ? app_vprintf(*app, fmt, ap) : std::vprintf(fmt, ap);
    va_end(ap);
    return r;
}

extern "C" int agy_rt_vsnprintf(char* buf, size_t cap, const char* fmt, va_list ap) {
    double_guard g(fmt);
    return std::vsnprintf(buf, cap, fmt, ap);
}

extern "C" int agy_rt_puts(const char* s) {
    const auto* app = app_print_marked(this_app());
    return app ? app_puts(*app, s) : std::puts(s);
}

extern "C" int agy_rt_snprintf(char* buf, size_t cap, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = agy_rt_vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return r;
}

extern "C" float agy_rt_sinf(float x)  { return std::sin(x); }
extern "C" float agy_rt_cosf(float x)  { return std::cos(x); }
extern "C" float agy_rt_sqrtf(float x) { return std::sqrt(x); }
extern "C" float agy_rt_logf(float x)  { return std::log(x); }

extern "C" void* agy_rt_memcpy(void* d, const void* s, size_t n)      { return std::memcpy(d, s, n); }
extern "C" void* agy_rt_memmove(void* d, const void* s, size_t n)     { return std::memmove(d, s, n); }
extern "C" void* agy_rt_memset(void* d, int c, size_t n)              { return std::memset(d, c, n); }
extern "C" int   agy_rt_memcmp(const void* a, const void* b, size_t n){ return std::memcmp(a, b, n); }
extern "C" size_t agy_rt_strlen(const char* s)                        { return std::strlen(s); }
extern "C" int   agy_rt_strcmp(const char* a, const char* b)          { return std::strcmp(a, b); }

// ---- Exported µOS++ IIIe SMP Threading & Sync C ABI ------------------------
#if defined(AGY_HW_BUILD)

struct agy_thread_box {
    alignas(8) uint8_t thread_storage[sizeof(os::rtos::thread)];
    void*              stack_buf;
    void* (*fn)(void*);
    void*              arg;
    tlb_space_t*       space;
    os::rtos::thread*  th;
    agy_thread_box*    next; // In s_detached
    volatile bool      done; // The app's function has ended
};
static_assert(offsetof(agy_thread_box, thread_storage) == 0u, "agy_thread_self");

static void* agy_thread_trampoline(void* raw) {
    auto* box = static_cast<agy_thread_box*>(raw);
    auto* self = &os::rtos::this_thread::thread();
    if (box->space) {
        tlb_uos_bind_thread(self, box->space);
        tlb_activate(box->space);
    }
    void* res = box->fn(box->arg);
    end_thread_data();
    if (box->space) {
        tlb_activate(tlb_global_space());
        tlb_uos_unbind_thread(self);
    }
    eh_release_thread_slot(self);
    box->done = true;
    return res;
}

extern "C" void* agy_mutex_create(const char* name) {
    void* mem = global_mem().alloc(sizeof(os::rtos::mutex), alignof(os::rtos::mutex), mem_tier::sram_only);
    if (!mem) return nullptr;
    return new (mem) os::rtos::mutex(name ? name : "agy-mtx");
}
extern "C" void* agy_mutex_create_recursive(const char* name) {
    void* mem = global_mem().alloc(sizeof(os::rtos::mutex), alignof(os::rtos::mutex), mem_tier::sram_only);
    if (!mem) return nullptr;
    return new (mem) os::rtos::mutex(name ? name : "agy-rmtx", os::rtos::mutex::attributes_recursive{});
}
extern "C" void agy_mutex_destroy(void* p) {
    if (!p) return;
    static_cast<os::rtos::mutex*>(p)->~mutex();
    global_mem().free(p);
}
extern "C" int agy_mutex_lock(void* p) {
    return p ? static_cast<int>(static_cast<os::rtos::mutex*>(p)->lock()) : -1;
}
extern "C" int agy_mutex_try_lock(void* p) {
    return p ? static_cast<int>(static_cast<os::rtos::mutex*>(p)->try_lock()) : -1;
}
extern "C" int agy_mutex_unlock(void* p) {
    return p ? static_cast<int>(static_cast<os::rtos::mutex*>(p)->unlock()) : -1;
}

extern "C" void* agy_cond_create(const char* name) {
    void* mem = global_mem().alloc(sizeof(os::rtos::condition_variable),
                                   alignof(os::rtos::condition_variable), mem_tier::sram_only);
    if (!mem) return nullptr;
    return new (mem) os::rtos::condition_variable(name ? name : "agy-cv");
}
extern "C" void agy_cond_destroy(void* p) {
    if (!p) return;
    static_cast<os::rtos::condition_variable*>(p)->~condition_variable();
    global_mem().free(p);
}
extern "C" int agy_cond_wait(void* cv, void* mtx) {
    if (!cv || !mtx) return -1;
    return static_cast<int>(
        static_cast<os::rtos::condition_variable*>(cv)->wait(*static_cast<os::rtos::mutex*>(mtx)));
}
extern "C" uint64_t agy_time_us();
extern "C" int agy_cond_timed_wait(void* cv, void* mtx, uint32_t ms) {
    if (!cv || !mtx) return -1;
    static_assert(os::rtos::clock_systick::frequency_hz == 1000u, "one tick is 1 ms");
    return agy::wait_at_least_ms(ms, agy_time_us, [&](uint32_t ticks) {
        return static_cast<int>(static_cast<os::rtos::condition_variable*>(cv)->timed_wait(
            *static_cast<os::rtos::mutex*>(mtx), ticks));
    });
}
extern "C" int agy_cond_signal(void* cv) {
    return cv ? static_cast<int>(static_cast<os::rtos::condition_variable*>(cv)->signal()) : -1;
}
extern "C" int agy_cond_broadcast(void* cv) {
    return cv ? static_cast<int>(static_cast<os::rtos::condition_variable*>(cv)->broadcast()) : -1;
}

extern "C" void* agy_sem_create(const char* name, int32_t init_v, int32_t max_v) {
    void* mem = global_mem().alloc(sizeof(os::rtos::semaphore_counting),
                                   alignof(os::rtos::semaphore_counting), mem_tier::sram_only);
    if (!mem) return nullptr;
    return new (mem) os::rtos::semaphore_counting(
        name ? name : "agy-sem",
        static_cast<os::rtos::semaphore::count_t>(max_v > 0 ? max_v : 1),
        static_cast<os::rtos::semaphore::count_t>(init_v >= 0 ? init_v : 0));
}
extern "C" void agy_sem_destroy(void* p) {
    if (!p) return;
    static_cast<os::rtos::semaphore_counting*>(p)->~semaphore_counting();
    global_mem().free(p);
}
extern "C" int agy_sem_post(void* p) {
    return p ? static_cast<int>(static_cast<os::rtos::semaphore_counting*>(p)->post()) : -1;
}
extern "C" int agy_sem_wait(void* p) {
    return p ? static_cast<int>(static_cast<os::rtos::semaphore_counting*>(p)->wait()) : -1;
}
extern "C" int agy_sem_try_wait(void* p) {
    return p ? static_cast<int>(static_cast<os::rtos::semaphore_counting*>(p)->try_wait()) : -1;
}

// Threads that nobody joins. Their memory comes back when the next thread is made,
// and an app ends only after all of its own: they use its code and its data.
namespace {
os::rtos::mutex s_detached_mtx{"detached"};
agy_thread_box* s_detached = nullptr;

/// Take one out of the list: one that has ended, or any one of @p space.
agy_thread_box* take_detached(const tlb_space_t* space) {
    s_detached_mtx.lock();
    agy_thread_box** at = &s_detached;
    while (*at && !(space ? (*at)->space == space : (*at)->done)) at = &(*at)->next;
    agy_thread_box* box = *at;
    if (box) *at = box->next;
    s_detached_mtx.unlock();
    return box;
}
}

extern "C" int agy_thread_join(void* handle, void** out_ret);

/// Wait for the threads of an app that nobody joins.
static void end_detached(const tlb_space_t* space) {
    while (agy_thread_box* box = take_detached(space)) (void)agy_thread_join(box, nullptr);
}

extern "C" int agy_thread_detach(void* handle) {
    if (!handle) return -1;
    auto* box = static_cast<agy_thread_box*>(handle);
    s_detached_mtx.lock();
    box->next  = s_detached;
    s_detached = box;
    s_detached_mtx.unlock();
    return 0;
}

/// The same address as the handle, for a thread of agy_thread_create; its own for any other.
extern "C" void* agy_thread_self() { return &os::rtos::this_thread::thread(); }

static std::atomic<uint32_t> s_threads{0u}; ///< Made by agy_thread_create and not yet joined

static void free_thread_box(agy_thread_box* box) {
    if (box->stack_buf) global_mem().free(box->stack_buf);
    global_mem().free(box);
    s_threads.fetch_sub(1u);
}

extern "C" void* agy_thread_create(const char* name, void* (*fn)(void*), void* arg,
                                   uint32_t stack_bytes) {
    if (!fn) return nullptr;
    end_detached(nullptr);
    if (s_threads.fetch_add(1u) >= kMaxThreads) {
        s_threads.fetch_sub(1u);
        return nullptr;
    }
    if (stack_bytes < 4096u) stack_bytes = 4096u;
    auto* box = static_cast<agy_thread_box*>(
        global_mem().alloc(sizeof(agy_thread_box), alignof(agy_thread_box), mem_tier::sram_only));
    if (!box) {
        s_threads.fetch_sub(1u);
        return nullptr;
    }
    void* stk      = global_mem().alloc(stack_bytes, 8u, mem_tier::sram_only);
    box->stack_buf = stk;
    if (!stk) {
        free_thread_box(box);
        return nullptr;
    }
    box->fn        = fn;
    box->arg       = arg;
    box->space     = tlb_current_space();
    box->next      = nullptr;
    box->done      = false;

    os::rtos::thread::attributes attr{};
    attr.th_stack_address    = stk;
    attr.th_stack_size_bytes = stack_bytes;
    box->th = new (box->thread_storage) os::rtos::thread(
        name ? name : "agy-thr", agy_thread_trampoline, box, attr);
    return box;
}

extern "C" int agy_thread_join(void* handle, void** out_ret) {
    if (!handle) return -1;
    auto* box = static_cast<agy_thread_box*>(handle);
    void* ret = nullptr;
    const int rc = static_cast<int>(box->th->join(&ret));
    if (out_ret) *out_ret = ret;
    box->th->~thread();
    free_thread_box(box);
    return rc;
}

extern "C" void     agy_thread_yield()       { os::rtos::this_thread::yield(); }
extern "C" void     agy_sleep_ms(uint32_t ms){ os::rtos::sysclock.sleep_for(ms); }
extern "C" uint32_t agy_ticks_ms()           { return static_cast<uint32_t>(os::rtos::sysclock.now()); }
// Microseconds since the start, from a counter that both cores read.
extern "C" uint64_t agy_time_us() {
#if defined(__riscv)
    // The counter hrclock reads too, since the port's b3df38b. (Before, hrclock
    // was the ticks plus the time since the last one, and could go back on core 1.)
    const uint64_t n = clint::now();
    const uint64_t f = riscv_board::TIMEBASE_HZ;
#else
    const uint64_t n = os::rtos::hrclock.now();
    const uint64_t f = os::rtos::hrclock.input_clock_frequency_hz();
#endif
    return n / f * 1000000u + n % f * 1000000u / f;
}
extern "C" uint32_t agy_core_id()            { return *reinterpret_cast<const volatile uint32_t*>(0xD0000000u); }

namespace {
std::atomic<uintptr_t> s_stop_spaces[agy::reloc::kMaxActiveApps]{};
} // namespace

extern "C" int agy_should_stop() {
    const uintptr_t cur = reinterpret_cast<uintptr_t>(tlb_current_space());
    if (!cur) return 0;
    for (auto& slot : s_stop_spaces) {
        if (slot.load(std::memory_order_acquire) == cur) return 1;
    }
    return 0;
}

#else
// Host-build placeholders for test_agy_loader (resolves ARM & RISC-V ET_REL imports).
extern "C" void*    agy_host_vmalloc(size_t n) { return std::calloc(1, n ? n : 1); }
extern "C" void     agy_host_vfree(void* p)    { std::free(p); }
extern "C" void     agy_host_stub()            {}
extern "C" int      agy_should_stop()          { return 0; }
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
    AGY_EXP("_ZnwjSt11align_val_t",   agy_rt_new_aligned),
    AGY_EXP("_ZnajSt11align_val_t",   agy_rt_new_aligned),
    AGY_EXP("_ZdlPvSt11align_val_t",  agy_rt_delete_aligned),
    AGY_EXP("_ZdaPvSt11align_val_t",  agy_rt_delete_aligned),
    AGY_EXP("_ZdlPvjSt11align_val_t", agy_rt_delete_sized_aligned),
    AGY_EXP("_ZdaPvjSt11align_val_t", agy_rt_delete_sized_aligned),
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
    AGY_EXP("vsnprintf",            agy_rt_vsnprintf),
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
    // tlb-smmu extended VRAM + Virtual 1 MB SHM
    AGY_EXP("tlb_vmalloc",          tlb_vmalloc),
    AGY_EXP("tlb_vmalloc_global",   tlb_vmalloc_global),
    AGY_EXP("tlb_vfree",            tlb_vfree),
    AGY_EXP("tlb_mmap",             tlb_mmap),
    AGY_EXP("tlb_munmap",           tlb_munmap),
    AGY_EXP("tlb_madvise",          tlb_madvise),
    AGY_EXP("tlb_shm_open",         tlb_shm_open),
    AGY_EXP("tlb_shm_close",        tlb_shm_close),
    AGY_EXP("tlb_shm_unlink",       tlb_shm_unlink),
    // Direct Inter-App Shared RAM (2 KB SRAM on non-PSRAM / 0.5 MB PSRAM on PSRAM)
    AGY_EXP("agy_shm_base",         agy_shm_base),
    AGY_EXP("agy_shm_size",         agy_shm_size),
    AGY_EXP("agy_shm_open",         agy_shm_open),
    AGY_EXP("agy_shm_close",        agy_shm_close),
    AGY_EXP("agy_shm_unlink",       agy_shm_unlink),
    AGY_EXP("agy_should_stop",      agy_should_stop),
    // µOS++ IIIe SMP RTOS C ABI
    AGY_EXP("agy_mutex_create",     agy_mutex_create),
    AGY_EXP("agy_mutex_destroy",    agy_mutex_destroy),
    AGY_EXP("agy_mutex_lock",       agy_mutex_lock),
    AGY_EXP("agy_mutex_try_lock",   agy_mutex_try_lock),
    AGY_EXP("agy_mutex_unlock",     agy_mutex_unlock),
    AGY_EXP("agy_cond_create",      agy_cond_create),
    AGY_EXP("agy_cond_destroy",     agy_cond_destroy),
    AGY_EXP("agy_cond_wait",        agy_cond_wait),
    AGY_EXP("agy_cond_signal",      agy_cond_signal),
    AGY_EXP("agy_cond_broadcast",   agy_cond_broadcast),
    AGY_EXP("agy_sem_create",       agy_sem_create),
    AGY_EXP("agy_sem_destroy",      agy_sem_destroy),
    AGY_EXP("agy_sem_post",         agy_sem_post),
    AGY_EXP("agy_sem_wait",         agy_sem_wait),
    AGY_EXP("agy_sem_try_wait",     agy_sem_try_wait),
    AGY_EXP("agy_thread_create",    agy_thread_create),
    AGY_EXP("agy_thread_join",      agy_thread_join),
    AGY_EXP("agy_thread_detach", agy_thread_detach),
    AGY_EXP("agy_wait_begin", agy_wait_begin),
    AGY_EXP("agy_wait_cancel", agy_wait_cancel),
    AGY_EXP("agy_wait_sleep", agy_wait_sleep),
    AGY_EXP("agy_wake", agy_wake),
    AGY_EXP("agy_thread_self", agy_thread_self),
    AGY_EXP("agy_thread_data", agy_thread_data),
    AGY_EXP("agy_thread_set_data", agy_thread_set_data),
    AGY_EXP("agy_mutex_create_recursive", agy_mutex_create_recursive),
    AGY_EXP("agy_cond_timed_wait", agy_cond_timed_wait),
    AGY_EXP("agy_thread_yield",     agy_thread_yield),
    AGY_EXP("agy_sleep_ms",         agy_sleep_ms),
    AGY_EXP("agy_ticks_ms",         agy_ticks_ms),
    AGY_EXP("agy_time_us",          agy_time_us),
    AGY_EXP("agy_core_id",          agy_core_id),
    // Full C++ Exceptions, RTTI, and libgcc float/double helpers
#define AGY_CXX_EXP(s) { #s, reinterpret_cast<uintptr_t>(&agy_abi_##s) },
    AGY_CXX_ABI_SYMS(AGY_CXX_EXP)
    AGY_LIBGCC_ISA_SYMS(AGY_CXX_EXP)
#undef AGY_CXX_EXP
    // std::atomic: what the compiler does not do inline
#define AGY_ATOMIC_EXP(s) { #s, reinterpret_cast<uintptr_t>(&agy##s) },
    AGY_ATOMIC_SYMS(AGY_ATOMIC_EXP)
#undef AGY_ATOMIC_EXP
#define AGY_COUNT_EXP(s, f) { s, reinterpret_cast<uintptr_t>(&f) },
    AGY_COUNT_SYMS(AGY_COUNT_EXP)
#undef AGY_COUNT_EXP
#if defined(__arm__)
    AGY_EXP("__aeabi_memcpy",       __aeabi_memcpy),
    AGY_EXP("__aeabi_memcpy4",      __aeabi_memcpy4),
    AGY_EXP("__aeabi_memcpy8",      __aeabi_memcpy8),
    AGY_EXP("__aeabi_memmove",      __aeabi_memmove),
    AGY_EXP("__aeabi_memmove4",     __aeabi_memmove4),
    AGY_EXP("__aeabi_memmove8",     __aeabi_memmove8),
    AGY_EXP("__aeabi_memset",       __aeabi_memset),
    AGY_EXP("__aeabi_memset4",      __aeabi_memset4),
    AGY_EXP("__aeabi_memset8",      __aeabi_memset8),
    AGY_EXP("__aeabi_memclr",       __aeabi_memclr),
    AGY_EXP("__aeabi_memclr4",      __aeabi_memclr4),
    AGY_EXP("__aeabi_memclr8",      __aeabi_memclr8),
#endif
#if defined(__riscv)
    AGY_EXP("__register_frame_info",   agy_rt_register_frame_info),
    AGY_EXP("__deregister_frame_info", agy_rt_deregister_frame_info),
#endif
#else
    AGY_EXP("tlb_vmalloc",          agy_host_vmalloc),
    AGY_EXP("tlb_vmalloc_global",   agy_host_vmalloc),
    AGY_EXP("tlb_vfree",            agy_host_vfree),
    AGY_EXP("tlb_shm_open",         agy_host_stub),
    AGY_EXP("tlb_shm_close",        agy_host_stub),
    AGY_EXP("tlb_shm_unlink",       agy_host_stub),
    AGY_EXP("agy_shm_base",         agy_shm_base),
    AGY_EXP("agy_shm_size",         agy_shm_size),
    AGY_EXP("agy_shm_open",         agy_shm_open),
    AGY_EXP("agy_shm_close",        agy_shm_close),
    AGY_EXP("agy_shm_unlink",       agy_shm_unlink),
    AGY_EXP("agy_should_stop",      agy_should_stop),
    AGY_EXP("agy_mutex_create",     agy_host_stub),
    AGY_EXP("agy_mutex_destroy",    agy_host_stub),
    AGY_EXP("agy_mutex_lock",       agy_host_stub),
    AGY_EXP("agy_mutex_try_lock",   agy_host_stub),
    AGY_EXP("agy_mutex_unlock",     agy_host_stub),
    AGY_EXP("agy_cond_create",      agy_host_stub),
    AGY_EXP("agy_cond_destroy",     agy_host_stub),
    AGY_EXP("agy_cond_wait",        agy_host_stub),
    AGY_EXP("agy_cond_signal",      agy_host_stub),
    AGY_EXP("agy_cond_broadcast",   agy_host_stub),
    AGY_EXP("agy_sem_create",       agy_host_stub),
    AGY_EXP("agy_sem_destroy",      agy_host_stub),
    AGY_EXP("agy_sem_post",         agy_host_stub),
    AGY_EXP("agy_sem_wait",         agy_host_stub),
    AGY_EXP("agy_sem_try_wait",     agy_host_stub),
    AGY_EXP("agy_thread_create",    agy_host_stub),
    AGY_EXP("agy_thread_join",      agy_host_stub),
    AGY_EXP("agy_thread_detach", agy_host_stub),
    AGY_EXP("agy_wait_begin", agy_host_stub),
    AGY_EXP("agy_wait_cancel", agy_host_stub),
    AGY_EXP("agy_wait_sleep", agy_host_stub),
    AGY_EXP("agy_wake", agy_host_stub),
    AGY_EXP("agy_thread_self", agy_host_stub),
    AGY_EXP("agy_thread_data", agy_host_stub),
    AGY_EXP("agy_thread_set_data", agy_host_stub),
    AGY_EXP("agy_mutex_create_recursive", agy_host_stub),
    AGY_EXP("agy_cond_timed_wait", agy_host_stub),
    AGY_EXP("agy_thread_yield",     agy_host_stub),
    AGY_EXP("agy_sleep_ms",         agy_host_stub),
    AGY_EXP("agy_ticks_ms",         agy_host_stub),
    AGY_EXP("agy_time_us",          agy_host_stub),
    AGY_EXP("agy_core_id",          agy_host_stub),
    // C++ exception & RTTI host test stubs
    AGY_EXP("__cxa_allocate_exception", agy_host_stub),
    AGY_EXP("__cxa_free_exception",     agy_host_stub),
    AGY_EXP("__cxa_throw",              agy_host_stub),
    AGY_EXP("__cxa_rethrow",            agy_host_stub),
    AGY_EXP("__cxa_begin_catch",        agy_host_stub),
    AGY_EXP("__cxa_end_catch",          agy_host_stub),
    AGY_EXP("__cxa_end_cleanup",        agy_host_stub),
    AGY_EXP("__cxa_get_exception_ptr",  agy_host_stub),
    AGY_EXP("__cxa_current_exception_type", agy_host_stub),
    AGY_EXP("__cxa_call_unexpected",    agy_host_stub),
    AGY_EXP("__cxa_bad_cast",           agy_host_stub),
    AGY_EXP("_ZNSt15__exception_ptr13exception_ptr9_M_addrefEv", agy_host_stub),
    AGY_EXP("_ZNSt15__exception_ptr13exception_ptr10_M_releaseEv", agy_host_stub),
    AGY_EXP("_ZNSt15__exception_ptr13exception_ptrC1EPv", agy_host_stub),
    AGY_EXP("_ZSt17current_exceptionv", agy_host_stub),
    AGY_EXP("_ZSt17rethrow_exceptionNSt15__exception_ptr13exception_ptrE", agy_host_stub),
    AGY_EXP("__cxa_init_primary_exception", agy_host_stub),
    AGY_EXP("__cxa_bad_typeid",         agy_host_stub),
    AGY_EXP("_ZSt9terminatev",          agy_host_stub),
    AGY_EXP("__cxa_get_globals",        agy_host_stub),
    AGY_EXP("__cxa_get_globals_fast",   agy_host_stub),
    AGY_EXP("__gxx_personality_v0",     agy_host_stub),
    AGY_EXP("__aeabi_unwind_cpp_pr0",   agy_host_stub),
    AGY_EXP("__aeabi_unwind_cpp_pr1",   agy_host_stub),
    AGY_EXP("__aeabi_unwind_cpp_pr2",   agy_host_stub),
    AGY_EXP("_Unwind_Resume",           agy_host_stub),
    AGY_EXP("__dynamic_cast",           agy_host_stub),
    AGY_EXP("_ZNKSt9type_infoeqERKS_",  agy_host_stub),
    AGY_EXP("_ZTVN10__cxxabiv117__class_type_infoE",   agy_host_stub),
    AGY_EXP("_ZTVN10__cxxabiv120__si_class_type_infoE",agy_host_stub),
    AGY_EXP("_ZTVN10__cxxabiv121__vmi_class_type_infoE",agy_host_stub),
    AGY_EXP("_ZTVN10__cxxabiv119__pointer_type_infoE", agy_host_stub),
    AGY_EXP("_ZTISt9exception",         agy_host_stub),
    AGY_EXP("_ZTVSt9exception",         agy_host_stub),
    AGY_EXP("_ZNKSt9exception4whatEv",  agy_host_stub),
    AGY_EXP("_ZNSt9exceptionD0Ev",      agy_host_stub),
    AGY_EXP("_ZNSt9exceptionD1Ev",      agy_host_stub),
    AGY_EXP("_ZNSt9exceptionD2Ev",      agy_host_stub),
    AGY_EXP("_ZTISt9bad_alloc",         agy_host_stub),
    AGY_EXP("_ZTVSt9bad_alloc",         agy_host_stub),
    AGY_EXP("_ZNKSt9bad_alloc4whatEv",  agy_host_stub),
    AGY_EXP("_ZNSt9bad_allocD0Ev",      agy_host_stub),
    AGY_EXP("_ZNSt9bad_allocD1Ev",      agy_host_stub),
    AGY_EXP("_ZNSt9bad_allocD2Ev",      agy_host_stub),
    AGY_EXP("_ZTISt8bad_cast",          agy_host_stub),
    AGY_EXP("_ZTVSt8bad_cast",          agy_host_stub),
    AGY_EXP("_ZNKSt8bad_cast4whatEv",   agy_host_stub),
    AGY_EXP("_ZNSt8bad_castD0Ev",       agy_host_stub),
    AGY_EXP("_ZNSt8bad_castD1Ev",       agy_host_stub),
    AGY_EXP("_ZNSt8bad_castD2Ev",       agy_host_stub),
    AGY_EXP("_ZTIv",                    agy_host_stub),
    AGY_EXP("_ZTISt10bad_typeid",       agy_host_stub),
    AGY_EXP("__aeabi_memcpy",           agy_host_stub),
    AGY_EXP("__aeabi_memcpy4",          agy_host_stub),
    AGY_EXP("__aeabi_memcpy8",          agy_host_stub),
    AGY_EXP("__aeabi_memmove",          agy_host_stub),
    AGY_EXP("__aeabi_memmove4",         agy_host_stub),
    AGY_EXP("__aeabi_memmove8",         agy_host_stub),
    AGY_EXP("__aeabi_memset",           agy_host_stub),
    AGY_EXP("__aeabi_memset4",          agy_host_stub),
    AGY_EXP("__aeabi_memset8",          agy_host_stub),
    AGY_EXP("__aeabi_memclr",           agy_host_stub),
    AGY_EXP("__aeabi_memclr4",          agy_host_stub),
    AGY_EXP("__aeabi_memclr8",          agy_host_stub),
    AGY_EXP("__register_frame_info",    agy_host_stub),
    AGY_EXP("__deregister_frame_info",  agy_host_stub),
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

void init_cpp_runtime() noexcept {
#if defined(AGY_HW_BUILD)
    app_heap_set_lock([]() { s_heap_mtx.lock(); }, []() { s_heap_mtx.unlock(); });
    app_print_set_lock([]() { s_print_mtx.lock(); }, []() { s_print_mtx.unlock(); });
    atomic_set_lock([]() { s_atomic_mtx.lock(); }, []() { s_atomic_mtx.unlock(); });
#endif
#if defined(AGY_HW_BUILD) && defined(__riscv)
    __register_frame_info(__eh_frame_start, s_fw_eh_ob);
    (void)_Unwind_Backtrace([](_Unwind_Context*, void*) { return _URC_END_OF_STACK; }, nullptr);
#endif
}

void register_eh_frame(void*, const void* eh_begin) noexcept {
#if defined(AGY_HW_BUILD) && defined(__riscv)
    if (!eh_begin) return;
    s_fde_mtx.lock();
    for (auto& sl : s_eh_frames) {
        if (sl.used && sl.begin == eh_begin) {
            s_fde_mtx.unlock();
            return;
        }
    }
    for (auto& sl : s_eh_frames) {
        if (!sl.used) {
            sl.used  = true;
            sl.begin = eh_begin;
            std::memset(sl.ob, 0, sizeof(sl.ob));
            __register_frame_info(eh_begin, sl.ob);
            break;
        }
    }
    s_fde_mtx.unlock();
#else
    (void)eh_begin;
#endif
}

void unregister_eh_frame(void*, const void* eh_begin) noexcept {
#if defined(AGY_HW_BUILD) && defined(__riscv)
    if (!eh_begin) return;
    s_fde_mtx.lock();
    for (auto& sl : s_eh_frames) {
        if (sl.used && sl.begin == eh_begin) {
            (void)__deregister_frame_info(eh_begin);
            sl.used  = false;
            sl.begin = nullptr;
            break;
        }
    }
    s_fde_mtx.unlock();
#else
    (void)eh_begin;
#endif
}

bool runtime_symbol_find(void*, std::string_view name, uint32_t& out_addr) noexcept {
    for (const auto& e : kRuntimeExports) {
        if (name == e.name) {
            out_addr = static_cast<uint32_t>(e.addr);
            return true;
        }
    }
    return false;
}

uint32_t runtime_abi_id(uint32_t veneer_base) noexcept {
    uint32_t h = 2166136261u;
    auto mix = [&h](const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0u; i < n; ++i) h = (h ^ b[i]) * 16777619u;
    };
    for (const auto& e : kRuntimeExports) {
        const uint32_t addr = static_cast<uint32_t>(e.addr);
        mix(e.name, std::strlen(e.name) + 1u);
        mix(&addr, sizeof(addr));
    }
    const uint32_t trap = unresolved_trap_addr();
    mix(&trap, sizeof(trap));
    mix(&veneer_base, sizeof(veneer_base));
    return h;
}

uint32_t unresolved_trap_addr() noexcept {
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&agy_rt_unresolved_trap));
}

void set_app_stop(const void* tlb_space) noexcept {
#if defined(AGY_HW_BUILD)
    const uintptr_t sp = reinterpret_cast<uintptr_t>(tlb_space);
    if (!sp) return;
    for (auto& slot : s_stop_spaces) {
        if (slot.load(std::memory_order_acquire) == sp) return;
    }
    for (auto& slot : s_stop_spaces) {
        uintptr_t z = 0u;
        if (slot.compare_exchange_strong(z, sp, std::memory_order_acq_rel)) return;
    }
#else
    (void)tlb_space;
#endif
}

void clear_app_stop(const void* tlb_space) noexcept {
#if defined(AGY_HW_BUILD)
    const uintptr_t sp = reinterpret_cast<uintptr_t>(tlb_space);
    if (!sp) return;
    for (auto& slot : s_stop_spaces) {
        if (slot.load(std::memory_order_acquire) == sp) {
            slot.store(0u, std::memory_order_release);
        }
    }
#else
    (void)tlb_space;
#endif
}

int run_loaded_app(const reloc::app_instance& app, int argc, char** argv) noexcept {
    // 1. Run attached shared libraries' .init_array first (topological dependency order).
    for (uint32_t i = 0u; i < app.nlibs; ++i) {
        if (app.libs[i]) {
            run_array(app.libs[i]->hdr->init_base, app.libs[i]->hdr->init_count, false);
        }
    }
    // 2. Run app's .init_array.
    run_array(app.hdr->init_base, app.hdr->init_count, false);

    // 3. Call app_entry(argc, argv).
    using entry_fn_t = int (*)(int, char**);
    const uint32_t raw_entry = app.hdr->code_run + app.hdr->entry_off;
    const uint32_t exec_entry = (app.machine == reloc::kMachineArm) ? (raw_entry | 1u) : raw_entry;
    const int rc = reinterpret_cast<entry_fn_t>(static_cast<uintptr_t>(exec_entry))(argc, argv);

    // 4. End its thread_local objects, wait for its detached threads, destroy static objects, run app's .fini_array, then shared libraries' .fini_array in reverse order.
#if defined(AGY_HW_BUILD)
    end_thread_data();
    if (app.tlb_space) end_detached(static_cast<const tlb_space_t*>(app.tlb_space));
#endif
    app_heap_run_atexit(app.tlb_space);
#if defined(AGY_HW_BUILD)
    (void)agy_thread_set_data(nullptr, nullptr); // This thread goes on without the app
#endif
    run_array(app.hdr->fini_base, app.hdr->fini_count, true);
    for (uint32_t i = app.nlibs; i > 0u; --i) {
        if (app.libs[i - 1u]) {
            run_array(app.libs[i - 1u]->hdr->fini_base, app.libs[i - 1u]->hdr->fini_count, true);
        }
    }
    return rc;
}

} // namespace agy
