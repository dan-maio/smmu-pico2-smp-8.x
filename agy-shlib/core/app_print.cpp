#include "app_print.hpp"
#include "mem_mgr.hpp"

#include <cstdio>
#include <cstring>

#if defined(__arm__) || defined(__riscv)
extern "C" int _write(int fd, const char* buf, int len); // Not through stdout: the threads share that one
#endif

namespace agy {

namespace {

using reloc::app_instance;

app_instance* volatile s_apps[reloc::kMaxActiveApps]{};
const app_instance*    s_open = nullptr; ///< Its last line has no end yet
void (*s_lock)()   = nullptr;
void (*s_unlock)() = nullptr;
void (*s_tap)(const char*, uint32_t) = nullptr;

struct guard {
    guard() noexcept { if (s_lock) s_lock(); }
    ~guard() noexcept { if (s_unlock) s_unlock(); }
    guard(const guard&) = delete;
};

void out(const char* s, uint32_t n) noexcept {
    if (s_tap) s_tap(s, n);
#if defined(__arm__) || defined(__riscv)
    while (n > 0u) {
        const int done = ::_write(1, s, static_cast<int>(n));
        if (done <= 0) return;
        s += done;
        n -= static_cast<uint32_t>(done);
    }
#else
    (void)std::fwrite(s, 1u, n, stdout);
#endif
}

/// "app_work-arm.elf": without what all names have.
uint32_t short_length(const char* name) noexcept {
    const size_t n = std::strlen(name);
    for (const char* end : {"-arm.elf", "-riscv.elf"}) {
        const size_t e = std::strlen(end);
        if (n > e && std::strcmp(name + n - e, end) == 0) return static_cast<uint32_t>(n - e);
    }
    return static_cast<uint32_t>(n);
}

void put(const app_instance& app, const char* s, uint32_t n) noexcept {
    if (n == 0u) return;
    if (s_open && s_open != &app) {
        out("\n", 1u);
        s_open = nullptr;
    }
    while (n > 0u) {
        if (!s_open) {
            char      pid[16];
            const int k = std::snprintf(pid, sizeof(pid), "[%lu ", static_cast<unsigned long>(app.pid));
            out(pid, static_cast<uint32_t>(k));
            out(app.name, short_length(app.name));
            out("] ", 2u);
        }
        const auto*    end = static_cast<const char*>(std::memchr(s, '\n', n));
        const uint32_t m   = end ? static_cast<uint32_t>(end - s) + 1u : n;
        out(s, m);
        s_open = end ? nullptr : &app;
        s += m;
        n -= m;
    }
}

} // namespace

void app_print_set_lock(void (*lock)(), void (*unlock)()) noexcept {
    s_lock   = lock;
    s_unlock = unlock;
}
void app_print_set_tap(void (*tap)(const char*, uint32_t)) noexcept {
    guard g;
    s_tap = tap;
}

void app_print_open(app_instance& app, uint32_t pid) noexcept {
    guard                   g;
    app_instance* volatile* slot   = nullptr;
    bool                    others = false;
    for (auto& a : s_apps) {
        if (!a) {
            if (!slot) slot = &a;
        } else if (a != &app) {
            a->marked = true;
            others    = true;
        }
    }
    if (!slot) return;
    app.pid    = pid;
    app.marked = others;
    *slot      = &app;
}

void app_print_close(const app_instance& app) noexcept {
    guard g;
    for (auto& a : s_apps) {
        if (a != &app) continue;
        a = nullptr;
        if (s_open == &app) {
            out("\n", 1u);
            s_open = nullptr;
        }
    }
}

const app_instance* app_print_marked(const void* space) noexcept {
    for (const auto& slot : s_apps) {
        const app_instance* a = slot;
        if (a && a->tlb_space == space) return a->marked ? a : nullptr;
    }
    return nullptr;
}

int app_vprintf(const app_instance& app, const char* fmt, va_list ap) noexcept {
    // The text is made before the lock is taken: what it reads may have to be fetched first.
    char    small[128];
    va_list again;
    va_copy(again, ap);
    const int n = std::vsnprintf(small, sizeof(small), fmt, ap);
    if (n > 0) {
        const auto len   = static_cast<uint32_t>(n);
        char*      large = len < sizeof(small) ? nullptr
                                               : static_cast<char*>(global_mem().alloc(len + 1u, 8u, mem_tier::any));
        if (large) (void)std::vsnprintf(large, len + 1u, fmt, again);
        {
            guard g;
            if (large || len < sizeof(small)) {
                put(app, large ? large : small, len);
            } else { // No memory: what there is
                put(app, small, sizeof(small) - 1u);
                put(app, "...\n", 4u);
            }
        }
        if (large) global_mem().free(large);
    }
    va_end(again);
    return n;
}

int app_puts(const app_instance& app, const char* s) noexcept {
    const auto n = static_cast<uint32_t>(std::strlen(s));
    guard      g;
    put(app, s, n);
    put(app, "\n", 1u);
    return static_cast<int>(n) + 1;
}

} // namespace agy
