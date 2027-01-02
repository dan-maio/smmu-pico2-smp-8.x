---
title: "How to Write a New C++ Test for Agy"
subtitle: "Step by step, in plain English: one library, one app, then the PC, QEMU and the board"
date: "2 January 2027"
---

# 1. The Idea

An agy test is normally **two small C++ programs that need each other**:

- a **library** (`.lib`), kept once in the Flash;
- an **app** (`.elf`), which uses the library and runs the checks.

The app returns **0 if all is well**, or another number that says which check failed.

This guide builds one complete example, `libwork` and `app_work`. **It is already in both projects,** with all the changes of sections 7 and 8, so you can read it, run it, and do the same with new names for your own test. Results on 2 January 2027, with all tests of section 12:

| Where | Result |
|---|---|
| PC (`g++`) | returns 0 (`test_agy_loader`: 1844 passed, 0 failed) |
| QEMU, Arm, without PSRAM | 115 passed, 0 failed |
| QEMU, Arm, 8 MB PSRAM | 117 passed, 0 failed |
| RP2350-PiZero and WeAct, Arm | whole board test: 84 passed, 0 failed; after a restart 85 passed, 0 failed |
| RP2350-PiZero and WeAct, RISC-V | whole board test: 83 passed, 0 failed; after a restart 84 passed, 0 failed |
| Pico 2 | 72 and 71 passed, 0 failed, before the 12 newest checks (`app_kinds`, `app_dup`) |

The same steps work in both projects, `cortex-m33-pico2-smp-8.x` (PSRAM) and `mmu-pico2-smp-8.x` (no PSRAM).

# 2. Choose What to Prove

Write one sentence for each check, before any code. The example has five:

| Return code | What is proven |
|---:|---|
| 1 | The library calls a virtual function of the app, and the result is right |
| 2 | An exception thrown in the library reaches the app, with its value |
| 3 | The app has its own copy of the library's variables |
| 4 | Two threads share one lock and lose no count |
| 5, 6 | 1 MB of virtual memory can be had (5) and keeps its data (6) |

# 3. Write the Three Files

All three go in `agy-shlib/tests/modules/`.

## 3.1 `work_iface.hpp`: What Both Sides Know

```cpp
#pragma once
#include <cstdint>
#include <exception>

namespace work {
// The library owns this class: the app derives from it.
class Job {
public:
    virtual ~Job();
    virtual int32_t compute(int32_t x) = 0;
};
// The library throws this, the app catches it.
class TooBig : public std::exception {
public:
    explicit TooBig(int32_t v) noexcept;
    ~TooBig() noexcept override;
    const char* what() const noexcept override;
    int32_t value() const noexcept { return value_; }
private:
    int32_t value_;
};
int32_t run_all(Job& job, const int32_t* in, uint32_t n);  // in the library
int32_t app_limit();                                       // in the APP
uint32_t calls();                                          // in the library
}
```

## 3.2 `libwork.cpp`: The Library

```cpp
#include "work_iface.hpp"

namespace work {
static uint32_t s_calls = 0;              // every app gets its own copy

Job::~Job() = default;                    // here, not in the header
TooBig::TooBig(int32_t v) noexcept : value_(v) {}
TooBig::~TooBig() noexcept = default;
const char* TooBig::what() const noexcept { return "too big"; }

int32_t run_all(Job& job, const int32_t* in, uint32_t n) {
    ++s_calls;
    int32_t sum = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const int32_t y = job.compute(in[i]);      // library -> app, virtual
        if (y > app_limit()) throw TooBig(y);      // library -> app, function
        sum += y;
    }
    return sum;
}
uint32_t calls() { return s_calls; }
}
```

## 3.3 `app_work.cpp`: The App With the Checks

```cpp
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

int main(int, char**) {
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
```

# 4. Rules to Keep

The reasons are in section 5.

- **A library may call functions of the app AND use its variables or class RTTI** (of any size, up to 1 MB for all together; up to 128 in total, 32 per app), provided the app is built with `-fdata-sections -T agy-shlib/ld/agy_app_rel.ld` (the default for all `.elf` apps). Each such object gets its own per-ASID `tlb-smmu` pages, so two concurrent apps stay isolated even while sharing one Flash copy of the library. Apps built without `-fdata-sections` are still refused cleanly with `data_import` and the symbol's name. (For hot counters, a getter or library-owned class is still faster because virtual memory traps take ~2 µs.)
- **Give every shared virtual class an out-of-line destructor** in its owning `.cpp` file, not in the header. Otherwise the library and the app can emit duplicate weak vtables/RTTI records.
- **Use only functions that somebody gives:** the firmware (the `AGY_EXP` list in `agy-shlib/core/cpp_runtime.cpp`), the C++ library `libcxx` (the list `agy-shlib/libcxx/symbols.txt`), or your own libraries. If an **app** uses another function, the loader refuses it with `symbol_not_found`. If a **library** does, the loader takes it for a function of the app: the app starts, and stops with `called unbound external app symbol veneer` when the function is called.
- **Share a variable between threads with `std::atomic` or a mutex,** never with a plain variable or `volatile`. Section 5.6 has the limits.
- **`std::vector`, `std::string`, `std::map` and many others work,** if the file `libcxx-arm.lib` or `libcxx-riscv.lib` is on the card. Build the module without `-ffreestanding`, as the tests do. Section 5.5 says what is there and what is not.
- **Build with `-isystem agy-shlib/libcxx/include`** if the module uses the C++ library: it gives `std::thread` and `std::mutex`, and makes `std::shared_ptr` safe between threads (section 5.5).
- **For threads and locks use either `std::thread`, `std::mutex` and the others, or `agy::rtos`.** Both are the same threads and locks inside. `agy::rtos` needs no C++ library, and lets you choose the stack (section 5.5).
- **Put big data in `agy_vmalloc()`,** not on the stack. An app has 8 KB of stack, a thread 6 KB unless you ask for more.
- **Free everything.** What an app forgets comes back when it ends, but until then the memory is missing. The board test checks that no SRAM is lost.
- **File names have up to 63 characters,** with the ending (`-arm.lib`, `-riscv.elf`).

# 5. Why These Limits Exist

Almost all of them come from one decision: **there is only one copy of each library, in the Flash, and every app shares it.** The rest come from the small memory.

When a library is linked, the loader writes real addresses into its code: "call the function at address X". The code then goes into the Flash and is not changed again, because Flash is slow to write and wears out, and because other apps may be running the same copy at that moment.

> **A picture to remember:** the library is like a printed book. Many people read the same copy, and nobody can write their own notes in it.

## 5.1 How a Shared Library Uses an App's Variables

App A has its `app_var` at one place, app B has its own at another. The library in Flash has room for only one address.

**For functions** the library calls a small jump in SRAM, a *veneer*, which turns toward A or B (Mode A ~12 ns for one app, Mode B per-ASID when two apps run together).

**For variables** a jump does not work — reading a jump would read machine code instead of the number. Instead, Agy uses **`libtlb_smmu` per-ASID virtual pages**, with zero GOT and zero `-fpic`:

1. Each `.elf` app is compiled with `-fdata-sections` and linked with `agy_app_rel.ld`, so each global variable (`.data.<sym>`, `.bss.<sym>`) sits alone at offset 0 of its own section.
2. When a library imports an app data symbol (`STT_OBJECT`), the loader gives it a fixed place at the top of the shared-library window (`0x61EFF000` downward on 32 MB Pico 2; `0x6FEFF000` downward on 256 MB PSRAM): as many 4 KB pages, one after the other, as the variable needs. There are up to 128 such places (32 per app) and 256 pages (1 MB) for all together.
3. Both the single-copy library and each app relocate that symbol to the **same virtual address `VA_k`**, while each app's `tlb-smmu` address space maps `VA_k` privately to its own pages, with its own first values. Two concurrent apps sharing `libvar` each read and write their own private `app_var` at `VA_k`!
4. If the variable shares its section with others (the app was built without `-fdata-sections`), its page would hold the others too, so the loader refuses it with `data_import` and prints its name.
5. If a later app has a **larger** variable of the same name, the loader gives it a new, larger place and links the library again. It cannot do that while another app uses the library: then the new app is refused with `data_import`. Start it again when the other one has ended.

**Tip:** Accessing a per-ASID `tlb-smmu` page traps into the software MMU (~2 µs), so for hot inner-loop values a getter function (like `int32_t app_limit()`) or passing a pointer is still much faster.

## 5.2 The Same for App Type Information (RTTI)

`catch` and `dynamic_cast` read a small `type_info` record (`_ZTI*`), which is **data, not code** (typically 8–16 bytes). Because `agy_app_rel.ld` keeps `.rodata._ZTI*` in its own section, the exact same per-ASID `tlb-smmu` data-page mechanism lets a single-copy library subclass an **app-owned** base class, run `dynamic_cast`, and `throw`/`catch` across the boundary in **both** directions (ARM and RISC-V). Putting shared base classes in the library is still slightly faster (direct Flash XIP read, 0 µs trap), and remains good practice when convenient.

## 5.3 The Destructor Goes in the `.cpp` File

The compiler must put the function table and the type record of each class somewhere. It puts them where the first virtual function with a body outside the class is, often the destructor.

If everything is in the header, the library and the app **each get their own copy**: two records for one class, and it is not clear which module owns them. With the destructor in the library's `.cpp`, there is exactly one.

## 5.4 Only the Functions That Somebody Gives

On a PC, a program brings the C++ library with it or finds it on the system. An agy module is built without it (`-nostdlib`), to stay small: `app_work-arm.elf` has 3.7 KB. It can use only what the firmware and the libraries on the card offer, like a menu.

**Why a missing function in a library is noticed late:** the loader cannot know whether it was forgotten or whether an app should supply it. An app may leave out functions that it never uses. So the loader accepts it, and the program stops only if the function is really called.

## 5.5 The Standard C++ Library: `libcxx`

`std::vector`, `std::string` and `std::map` are mostly code in headers, which goes into your module. The rest, such as the errors they report and the balancing of a map, must come from somewhere. That is `libcxx-arm.lib` and `libcxx-riscv.lib`: a shared library like any other, made from the compiler's own C++ library.

- **One copy for everybody.** It is linked into the Flash once. All apps and all libraries use that copy, also at the same time.
- **Each app has its own data and its own heap.** What one app stores, another never sees. An app's heap starts with 8 KB of SRAM and grows by itself. When the app ends, all of it comes back, also what the app forgot to free.
- **Nothing to do in your program.** Write `#include <vector>` and use it. The loader finds `libcxx` by itself. An app that does not need it does not load it.

| | Arm | RISC-V |
|---|---:|---:|
| Code in the Flash, one time | 51 KB | 76 KB |
| Variables, for each app | 136 bytes | 144 bytes |

**What works** (the tests use each of these): `vector`, `string`, `map`, `set`, `list`, `unordered_map`, `function`, `unique_ptr`, `shared_ptr`, `sort`, `to_string` (also of a `float` or `double`), `stoi`, `stod`, `stof`, the clocks of `<chrono>`, `std::any`, `std::pmr`, `new` of types with a large alignment (`alignas(32)`, `alignas(256)`), the standard error classes such as `std::out_of_range`, and the usual functions of `<cmath>`, `<cstring>` and `<cstdlib>`. `deque`, `queue`, `variant`, `optional`, `<random>` and simple coroutines also find all they need; no test runs them yet.

**What does not:**

| Not there | Why | Use instead |
|---|---|---|
| `std::cout`, `<iostream>`, `<fstream>`, `<sstream>`, `<filesystem>`, `std::regex`, `std::format` | Very large | `printf`, `snprintf` |
| The date and the time of day | The board does not know them: `steady_clock` and `system_clock` both count from its start | `steady_clock` for measuring |
| C++17 (`-std=gnu++17`) with `std::string` | There, more of `std::string` must come from the library | `-std=gnu++20`, as the tests |

"Not there" means one of two things: the program does not compile, or the loader says `symbol_not_found` at the start.

**If the loader says `symbol_not_found <name>`:** add that name to `agy-shlib/libcxx/symbols.txt`, build, and copy the new `libcxx` to the card. If the compiler's library has the function, this is all.

**Threads and locks.** `std::thread`, `std::mutex`, `std::recursive_mutex`, `std::timed_mutex`, `std::shared_mutex`, `std::condition_variable`, `std::call_once`, `std::lock_guard`, `std::unique_lock`, `std::scoped_lock`, `std::counting_semaphore`, `std::binary_semaphore`, `std::latch`, `std::barrier`, `std::jthread` with `std::stop_token`, and `std::this_thread` (`sleep_for`, `yield`, `get_id`) work as on a PC, on both cores:

```cpp
#include <mutex>
#include <thread>

int sum_of_two() {
    std::mutex m;
    int        sum = 0;
    auto       work = [&](int n) {
        const std::lock_guard lock(m);
        sum += n;
    };
    std::thread a(work, 1), b(work, 2);
    a.join();
    b.join();
    return sum; // 3
}
```

What is different from a PC:

- **A wait with a time limit never ends too early:** `wait_for(lock, 2ms)` takes 2 to 3 ms, because the kernel counts in steps of 1 ms. Only `agy::rtos::sleep_ms(n)` can be up to 1 ms shorter than `n`; `std::this_thread::sleep_for` is not.
- **A `std::thread` has 8 KB of stack,** and C++ has no way to ask for another size. If you need one, use `agy::rtos::Thread`.
- **If there is no memory for a thread or a mutex, you get a `std::system_error`:** from the constructor of `std::thread`, and from `lock()` of a mutex.
- **The app ends only when its detached threads have ended.** They use its code and its data. A detached thread that never ends keeps the app there for ever.
- **`constinit std::mutex` does not compile:** each mutex asks the kernel for its part when it is made. A normal global mutex is fine.
- **An exception that leaves the function of a thread stops the system,** as it stops the program on a PC.

**A semaphore** tells another thread that something is ready. It counts, so nothing is lost if the other thread is late:

```cpp
#include <semaphore>
#include <thread>

int sum_from_other_thread() {
    std::counting_semaphore<8> ready(0);
    int                        box[8], sum = 0;
    std::thread maker([&] {
        for (int i = 0; i < 8; ++i) {
            box[i] = i;
            ready.release(); // one more is ready
        }
    });
    for (int i = 0; i < 8; ++i) {
        ready.acquire();     // sleeps until there is one
        sum += box[i];
    }
    maker.join();
    return sum; // 28
}
```

A thread that waits really sleeps: it takes no time from the others. The app can wait for a library, and a library for the app, because all modules use one list of waiting threads in the firmware. Semaphores, latches, barriers and stop tokens may also be in the PSRAM.

**`std::async` and `std::future`** give work to another thread and bring back its result. An exception comes back too: `get()` throws it in the thread that asks.

```cpp
#include <future>
#include <stdexcept>

int half(int n) {
    if (n % 2) throw std::invalid_argument("odd");
    return n / 2;
}

int two_at_once() {
    std::future<int> a = std::async(std::launch::async, half, 40); // starts a thread
    std::future<int> b = std::async(std::launch::async, half, 7);
    int sum = a.get(); // waits for it: 20
    try {
        sum += b.get();
    } catch (const std::invalid_argument&) {
        sum += 1;
    }
    return sum; // 21
}
```

`std::promise`, `std::packaged_task`, `std::shared_future`, `std::exception_ptr`, `set_value_at_thread_exit` and `std::notify_all_at_thread_exit` work too. A library may start the work and give the `std::future` to the app. Each `std::async` with `std::launch::async` makes a new thread with 8 KB of stack; for many small pieces of work, keep a few threads.

**`thread_local`** gives each thread its own variable, in an app and in a library. It is made when the thread first uses it, and destroyed when the thread ends; those of the main thread when `main` ends. This is also so in an `agy::rtos::Thread`.

- Each use is a function call, so copy the value to a local variable in a fast loop.
- Do not share one between two modules with `extern thread_local`. Let the library give a reference to it from a function, as `words::per_thread()` in `libwords` does.
- Every thread of an app can use `thread_local` and throw exceptions. There are up to 48 threads for all apps together, if there is SRAM for their stacks; one more gets a `std::system_error`.

These parts come from the StateOS stdc++ package for µOS++ III, which is complete in `agy-shlib/stdcpp`; its `README.md` says which files are used.

**`std::shared_ptr` and threads.** Two threads may copy, drop and lock (`weak_ptr::lock`) pointers to the same object at the same moment, on both cores. The object is destroyed once, when the last one is gone. The compiler's own version cannot do this, because the compiler believes that there is only one thread; the folder `agy-shlib/libcxx/include` changes that, and the firmware does the counting, also when the object is in the PSRAM. Three rules stay, as on a PC:

- **One pointer variable that one thread changes while another reads it** needs `std::atomic<std::shared_ptr<T>>`, or a mutex. Two threads with a pointer variable each need nothing.
- **Only the counter is protected, not the object.** If two threads change the object itself, use a mutex.
- **Build every module that hands a `shared_ptr` to another one with `-isystem agy-shlib/libcxx/include`.** The projects do this already. A module with `agy_rtos.hpp` that forgets it stops with an error when it is built. Modules from before 1 January 2027 must be built again.

**Numbers with a point.** `printf`, `snprintf` and `to_string` of a `float` or `double` use memory that all threads share, so the firmware lets only one thread at a time do it. Other texts do not wait. `stod`, `stof` and `strtod` are our own: exact, without any memory from the heap.

**Time.** Both clocks count microseconds from a counter that the two cores share, so time never goes back when a thread moves to the other core.

**Static objects** (`static std::map<...> words;`) work in apps and in libraries. Each app has its own, and their destructors run when the app ends, the last one first.

## 5.6 `std::atomic`: Variables That Threads Share

`std::atomic<int> n;` and `++n` from two threads lose nothing, in an app and in a library. The tests do this with two threads that change the same variables 400 times each, as a global variable, on the stack, from `new`, and in a library.

**What works:** `bool`, `char`, `short`, `int`, pointers, `float`, `double`, `long long`, a small `struct`, `std::atomic_flag` and `std::atomic_ref`. No library is needed: the compiler or the firmware does it.

| Size | How | Where you can use it |
|---|---|---|
| 1, 2 or 4 bytes | The processor's own instructions | Threads |
| 8 bytes and more (`long long`, `double`, `struct`) | A mutex inside the firmware, for loads and stores too | Threads only, **never in an interrupt** |

**The limits:**

- **In a library it is slow.** The variables of a library are in virtual memory, and each access there is a trap of some microseconds. For a counter that changes all the time, let the app own it and give the library a pointer.
- **Each app has its own copy** of a library's variables, also of the atomic ones. Two apps cannot talk through them.
- **Not in the PSRAM** (only on a board that has one). `new` takes the SRAM first, and the PSRAM only when the SRAM is full. In the PSRAM, a change of 1, 2 or 4 bytes is not safe between the two cores: the chip has no such protection there. Make the variable global or `static`, or put it on the stack: those are always in the SRAM, or in virtual memory for a library.
- **To wait for a change, use `wait()` and `notify_one()` or `notify_all()`.** The thread sleeps until then. `notify_one()` wakes all threads that wait for this variable; each one looks again, and sleeps again if nothing changed for it.
- **Each operation is safe, a group of them is not.** If two variables must change together, use an `agy::rtos::Mutex`.
- **A loop that waits for another thread without `wait()` must call `agy::rtos::yield()`.** Without it, it can keep the core from the thread it waits for.

## 5.7 Small Stacks

An app has 8 KB, a thread 6 KB unless it asks for more. Stacks must be in the real SRAM:

- virtual memory is much slower, about 2 µs for each access;
- while the Flash is being written, the PSRAM cannot be read either, and a running thread always needs its stack.

The SRAM has only 520 KB for everything, and large stacks for several apps and threads would use it up.

**What to do:** put big data in `agy_vmalloc()`.

## 5.8 Names and Number of Libraries

A file name has up to 63 characters, the most that the card driver gives. A longer name is shown in its short form (`LIBLON~1.LIB`) and is not found. The other tables of the loader are large, and most of the time the memory ends first. What is over a limit is refused with an error.

| Table | Places |
|---|---:|
| Libraries on the card | no limit |
| Sections in one file | no limit |
| Apps at the same time | 16; without PSRAM about 11, see below |
| Libraries for one app, with those that they need | 32 |
| Libraries in use at the same time, for all apps together | 64 |
| Functions of apps that libraries call, all together | 512 |
| App variables and type information for libraries | 128 (32 for one app), 256 pages of 4 KB for all together |
| A library that needs a library that needs a library ... | 16 deep |
| Libraries that all need each other | 16 |
| Threads of all apps together | 48 |
| Linked apps and libraries that the Flash keeps | 91; the oldest that is not in use makes room |

A place for a function or a variable is used again when no library needs it any more.

**Without PSRAM, the page tables end first.** There are 48 of them in the SRAM, and a small app with a library and a shared variable takes 4, so about 11 such apps fit. One more is refused while it is loaded (`out_of_memory`); the others go on.

**Name the libraries inside `(...)` to separate them from `main()` parameters and start faster.** Execution parameters `p1 p2 ... pn` follow the app name and are passed strictly to `main(argc, argv)`; shared library names are placed inside parentheses `(lib1, lib2, ...)` (comma- or space-separated). When the app exists on the SD card, `run` is optional:

```text
run app_work p1 p2 (libwork)
app_work (libwork)
app_pair (libpair_a, libpair_b, libpair_c)
```

- Any number of libraries inside `(...)`, in any order, with or without the ending `-arm.lib`. The shell takes a line of 200 characters.
- They are searched for the app and for each other: the app uses a library, a library uses the app, and two libraries use each other.
- If something is still missing, the other files on the card are searched too (starting with `sym_db`). A forgotten name costs time only, and the shell tells you its name once: `[agy] 'libpair_c-arm.lib' was not named, found on the card`. Without any name, and for a library that the loader knows already from the Flash, there is no message.
- **A library that you name goes first:** if several libraries have a function, the one in `(...)` is used, also if another one is loaded already. Without a name, the loader takes one and warns you (section 13.7).
- **Name all of them, or none.** If the app and a library that you did not name have a function with the same name, the one of the app is taken, as a linker does. The linked library stays so in the Flash, also for other apps, until `flash-clear`.
- `main(argc, argv)` receives **only** `[app, p1, p2, ...]` — library names inside `(...)` are stripped before entering `main`, and unparenthesized parameters are never treated as libraries by the loader.

`app_work` with 47 files to look at opens 5 of them with the name, and 47 without, if there is no symbol database. With the database, which the firmware always makes, it opens 4 files even without the name. This is for the first start: later ones take the linked copy from the Flash.

**The same app may run more than once at the same time.** Each running copy has its own variables in the SRAM, and its code in the Flash holds their addresses, so the Flash keeps one linked copy for each. Up to two of them stay there when they do not run, and the next start links nothing.

## 5.9 Libraries That Need Each Other

Library A may use B while B uses A, also in a ring of more (A needs B, B needs C, C needs A). They share everything, in all directions: functions, variables, classes, `dynamic_cast`, and exceptions. You do nothing special: put them all on the card.

**How the loader does it.** Code in the Flash holds final addresses, so a library can only be linked when the addresses of the others are known. In a ring, no library can be the first. So the loader works in two steps:

1. It gives each library of the ring its place in the Flash and its place for the variables, and writes the list of its names and addresses.
2. Now all addresses are known, and it links each one against those of the others.

Then it writes the directory once for all of them. If the power goes before that, the old copies are still there, and the next start links again.

**What to know:**

- **They belong together.** If one file changes, all of them are linked again. While an app uses one of them, all stay as they are.
- **The constructors of global objects run one library after the other, and in a ring no order is right for all.** A variable with a fixed first value (`int n = 10;`) is always ready. A global object with a constructor may not be ready when the constructor of another library of the ring uses it. Use it later, from a function.
- **A non-inline function or variable may be defined in one of them only.** If two of them define the same name, the loader refuses them (`duplicate_symbol`). `inline` variables and templates may be in all; there is one copy.
- A ring has up to 16 libraries.

The test is `app_pair`, with `libpair_a`, `libpair_b` and `libpair_c` in `agy-shlib/tests/modules/`.

## 5.10 In Short

**These limits are gone** (all tested on the PiZero, the Pico 2 and the WeAct, Arm and RISC-V, 1 January 2027):

| Before | Now |
|---|---|
| No standard C++ library | `libcxx`, one copy for all apps (section 5.5) |
| A library could not use an app's variables or type information | It can, also variables larger than 4 KB (5.1, 5.2) |
| `std::shared_ptr` was not safe between threads | It is, on both cores |
| No `std::thread`, `std::mutex`, `std::condition_variable` | They work |
| No semaphores, `std::atomic::wait`, latch, barrier, `std::jthread` | They work |
| No `std::async`, `std::future`, `thread_local` | They work, and exceptions go from one thread to another |
| `std::atomic` was not safe between the cores | It is in the SRAM (5.6) |
| The same app could not run twice at the same time | It can (5.8) |
| A large C++ app did not load on a board without PSRAM | It does |
| Two libraries that need each other shared functions only | They share variables, classes and exceptions too (5.9) |
| Names of 23 characters; 8 apps, 16 libraries for an app, 128 functions, 32 variables, 24 threads, 64 libraries on the card | 63 characters; 16 apps, 32 libraries, 512 functions, 128 variables, 48 threads, any number on the card (5.8) |
| The first start read each library again for every function | Each one is read once, and you may name them (5.8) |
| If two libraries had the same name, one was taken without a word | The loader warns, and a library that you name in `(...)` is used (13.7) |

**These can still change:**

| Limit | Reason | What it would take |
|---|---|---|
| About 11 apps at the same time without PSRAM (5.8) | 48 page tables of 2 KB in the SRAM | More tables; each one takes SRAM from the apps |
| App variables and type information for libraries: 128, and 1 MB together; the app needs `-fdata-sections` and `agy_app_rel.ld` | Each one has its own pages of virtual memory | The numbers are constants |
| Only the functions that somebody gives; in a library, a missing one shows only when it is called | Modules stay small | Add the name to `symbols.txt` |
| Stacks of 8 KB and 6 KB | Little SRAM | More SRAM for each thread |
| No date | The board has no such clock | Something must tell it the time |

**These stay:**

| Limit | Reason |
|---|---|
| `std::atomic` is not safe in the PSRAM | The chip has no protection there between the cores |
| `std::atomic` of 8 bytes or more: not in an interrupt | It uses a mutex |
| `std::atomic` is slow in a library | The variable is in virtual memory |
| No `<iostream>`, `<sstream>`, `<filesystem>`, `std::regex`, `std::format` | Too large; use `printf` |
| The destructor of a shared class goes in the `.cpp` | How C++ compilers work |
| RISC-V: no `--gc-sections` for modules with exceptions | The GNU linker damages the table that exceptions need |

# 6. Try It on the PC First

This takes seconds and finds ordinary C++ mistakes:

```sh
cd agy-shlib/tests/modules
g++ -O2 -std=gnu++20 -pthread libwork.cpp app_work.cpp -o /tmp/work
/tmp/work; echo $?
```

It must print `0`. Here the library and the app are one ordinary PC program, so this does not test the loader. QEMU and the board do.

# 7. Add It to QEMU

For `app_work` this is done; for your own test, use its names instead.

**In `agy-shlib/tests/Makefile`**, three changes:

1. In the rule that starts with `$(OUT)/libvar-arm.lib $(OUT)/librtti-arm.lib`, add `$(OUT)/libwork-arm.lib` before the first colon.
2. In the rule that starts with `$(OUT)/app_var-arm.elf $(OUT)/app_var2-arm.elf`, add `$(OUT)/app_work-arm.elf` before the first colon.
3. Add both files at the end of `QEMU_ARM_MODS`. The line before needs a `\` at its end:

```make
                 $(OUT)/libwork-arm.lib $(OUT)/app_work-arm.elf
```

In both rules, also write `modules/work_iface.hpp` next to `modules/rtti_iface.hpp`, so that a change of the header builds the modules again.

**In `agy-shlib/tests/qemu/qemu_main.cpp`**, before the comment `// 6. Live shell libs`:

```cpp
QCHECK(agy::shell_exec_line(sh, "run app_work") == 0, "app_work");
```

Then, from the main folder of the repository:

```sh
make -C agy-shlib/tests qemu-test
```

With all tests of section 12: **101 and 117 passed, 0 failed**. Each new check adds one. QEMU tests Arm only, and with one core, so a fault that is only in RISC-V, or only between two cores, shows first on a board.

# 8. Add It to the Board Test

This too is done for `app_work`.

**In `agy-shlib/CMakeLists.txt`**, in the `AGY_BOARD_TEST` part:

1. Add `libwork` and `app_work` to the list that starts with `libvar librtti app_var`. A name that starts with `lib` becomes a `.lib`, any other an `.elf`.
2. Add `"${BT_DIR}/modules/work_iface.hpp"` next to `"${BT_DIR}/modules/rtti_iface.hpp"`.

**In `agy-shlib/tests/board/board_test.cpp`**, before the comment `// Fault 1.`:

```cpp
check(run("app_work") == 0, "app_work: virtual calls, exception, threads, 1 MB");
```

At the end of the same function, add `"app_work"` to the list of apps and `"libwork"` to the list of libraries that leave the card.

Then build, flash and read the result without the serial port:

```sh
S=.claude/skills/agy-shlib/agy-brd.sh
$S pizero arm            # or: pico2, weact (project without PSRAM)
$S pizero arm reset      # restart only
$S pizero riscv
$S pizero riscv reset
```

With all tests of section 12: **Arm 84 passed, RISC-V 83**, 0 failed. Each new check adds one. There is one check more if `app_alpha` is still in the Flash from the last start.

> **This replaces the firmware on the board,** and the files with the same names on the card.

# 9. Prove That the Test Can Fail

A test that never fails proves nothing. Break something on purpose: in `app_work.cpp`, change the expected `12` to `13` and run it again. It must now return 1. Then put it back. Do the same once for each important check.

# 10. When It Fails

| What you see | What it means |
|---|---|
| The app returns 1 to 6 | The check with this number: see section 2 |
| `data_import <symbol>` | The app was built without `-fdata-sections -T agy_app_rel.ld`, or another app is using the library and it would have to be linked again (a larger variable, or a name that was a function before), or the variables need more than 256 pages together |
| `symbol_not_found` | The library is not on the card, or the app uses a function that nobody gives: the loader prints its name, see section 5.5 |
| `called unbound external app symbol veneer` | The library called a function that neither the app nor the firmware has |
| `This header is not available in freestanding mode` | The module is built with `-ffreestanding`: leave that flag out |
| "no SRAM lost" fails | Something was not freed |
| The app stops for ever at a `std::atomic` in a library, only in QEMU | QEMU cannot do 1, 2 and 4-byte changes in virtual memory; the chip can. See `in_qemu()` in `cxx_checks.hpp` |
| It works on the PC but not in QEMU | Look first at the class rule and the function list in section 4 |

# 11. Make It Harder

- Use the C++ library: `app_cxx1`, `app_cxx2` and `libwords` in `agy-shlib/tests/modules/` are a complete example. Two apps and a library share one `libcxx`, each with its own data.
- Add a second library that uses the first one. Then start the app with the names of both after it (section 5.8).
- Add a second app, `app_work2`, with another `app_limit()`, and run both at the same time with `demo app_work app_work2` in the shell. Each app must get its own limit and its own counter.
- Change the library on the card between two runs: the loader must link it again.

`libbroker`, `libcompute` and `app_mt_cpp` in `agy-shlib/examples/` are a larger example of the same kind. The full rules are in `readme-agy-shared.md`, section 8.1.

# 12. All the Tests: What Each One Brings

The sources are in `agy-shlib/examples/` (*examples*, which stay on the card) and `agy-shlib/tests/modules/` (*tests*). "Gives" means what the other side uses from it.

## 12.1 The Shared Libraries

Each one is linked once into the Flash, for all apps.

| Library | Where | What it gives | What it takes from the app | Used by |
|------------|------------|--------------------------------|--------------------------|--------------------|
| `libdsp` | example | Virtual base classes for filters, a pipeline | A virtual base class, and one function (`app_bias`) | `app_alpha`, `app_beta`, `app_gamma` |
| `libbroker` | example | A job queue from templates, with a mutex and a condition variable; its own exception classes | One function that checks each job, and may throw | `app_mt_cpp`, `app_mt_cpp2`, `libcompute` |
| `libcompute` | example | Tasks and statistics from templates | Nothing; it uses `libbroker` | `app_mt_cpp`, `app_mt_cpp2` |
| `libcxx` | made by the build | The standard C++ library (section 5.5) | Nothing | `app_cxx1`, `app_cxx2`, `app_stdcpp`, `libwords` |
| `libvar` | test | Functions that read and change a variable | The variable `app_var` | The four `app_var...` apps |
| `librtti` | test | A class made from a class of the app | The base class `AppBase` and its type information | `app_rtti` |
| `libwork` | test | The base class `Job`, an exception, a counter | One function (`app_limit`) | `app_work` |
| `libpair_a`, `libpair_b`, `libpair_c` | test | Three libraries that need each other: variables, a class in each one made from that of the one before, an `inline` variable and a template in several of them | The variable `app_seed` | `app_pair`, `app_pair2` |
| `libkinds`, `libkinds2` | test | Every kind of symbol (section 13): functions, variables, tables, classes with and without virtual functions, exceptions, templates; the second uses the first | The same kinds | `app_kinds`, `app_kinds2`, `app_kinds3` |
| `libdup_a`, `libdup_b` | test | The same function in both, and an `inline` template | Nothing | `app_dup`, `app_dup_ab`, `libdup_c` |
| `libdup_c` | test | A function | Nothing; it uses `libdup_a` or `libdup_b` | `app_dup_c`, `app_dup_own` |
| `libmany_00` to `libmany_31` | test | 32 libraries from one source, `libmany.cpp` | 10 functions and a variable each | `app_many` |
| `libwords` | test | A map of words, two atomic counters | Nothing; it uses `libcxx` | `app_cxx1`, `app_cxx2`, `app_stdcpp` |

## 12.2 The Apps

Each app returns 0 if all is well.

| App | Libraries | What it brings: this is proven | PC | QEMU | Board |
|-------------|----------------|---------------------------------------------|:-------:|:------:|:------:|
| `app_alpha` | `libdsp` | Virtual calls in both directions, 16 KB of virtual memory; the second start links nothing and writes nothing | yes | yes | yes |
| `app_beta` | `libdsp` | A second app on the same copy, with its own answers | yes | yes | yes |
| `app_gamma` | `libdsp` | An app may leave out functions that the library would call but never does | yes | yes | yes |
| `app_mt_cpp` | `libbroker`, `libcompute` | One library uses another; templates, threads, exceptions through the library and back, `dynamic_cast` | yes | yes | yes |
| `app_mt_cpp2` | `libbroker`, `libcompute` | The same copies with another rule for the jobs | yes | yes | yes |
| `app_var` | `libvar` | The library reads and changes a variable of the app | yes | yes | yes |
| `app_var2` | `libvar` | The same name in another app is another variable | yes | yes | yes |
| `app_var_big` | `libvar` | A variable of three pages (11 KB), full of pointers | yes | yes | yes |
| `app_var_sec` | `libvar` | **Must be refused** with `data_import app_var`: its variable is not alone in its section | yes | yes | yes |
| `app_lines` | none | Lines whole, in pieces, long, and from two threads; several copies at a time: `[pid app_name]` in front of each line, and nothing is lost | marks only | yes | yes |
| `app_rtti` | `librtti` | `dynamic_cast` and `catch` with a class of the app, both ways | yes | yes | yes |
| `app_static` | none | Static objects made inside one another, and wanted by three threads at once | no | no | yes |
| `app_vram` | none | 1 MB of virtual memory, more than the SRAM: written and read back | no | no | yes |
| `app_many` | `libmany_00` to `libmany_31` | The sizes of the tables: 32 libraries, 16 of them in a ring, call 320 functions and read 32 variables of the app; each throws an exception; one name has 63 characters | yes | yes | yes |
| `app_work` | `libwork` | The example of this guide: virtual call, exception, own counter, two threads, 1 MB | by hand | yes | yes |
| `app_pair` | `libpair_a`, `libpair_b`, `libpair_c` | Libraries that need each other: each writes the variables of another; `dynamic_cast`, `throw` and `catch` across them; one copy of an `inline` variable | yes | yes | yes |
| `app_pair2` | the same three | The same checks with other numbers, and a larger variable of the app, so the three are linked again together | yes | yes | yes |
| `app_kinds` | `libkinds`, `libkinds2` | Numbered checks for every kind of symbol of section 13, from the app to the libraries and back | yes | yes | yes |
| `app_kinds2`, `app_kinds3` | the same two | The same names with other values: they would see it if the apps were mixed | yes | yes | yes |
| `app_dup` | `libdup_a` or `libdup_b` | Two libraries have the function: a warning, and the one in `( )` is used | yes | yes | yes |
| `app_dup_ab` | both | It needs both: the first in `( )` gives the function | yes | yes | yes |
| `app_dup_c` | `libdup_c` and one of the two | The same when a library needs the function | yes | yes | yes |
| `app_dup_own` | `libdup_c` and one of the two | **Must be refused** with `duplicate_symbol`: the app has the function too | yes | no | no |
| `app_cxx1` | `libwords`, `libcxx` | 60 numbered checks of the C++ library: containers, errors, threads, `std::atomic`, `std::shared_ptr` between threads, `std::thread`, `std::mutex`, `std::condition_variable`, `std::call_once`, semaphores, `std::latch`, `std::barrier`, `std::jthread`, `stod` and `to_string`, clocks, alignment, `std::any`, `std::pmr` | yes | yes | yes |
| `app_cxx2` | `libwords`, `libcxx` | The same checks with other data: it would see the data of `app_cxx1` if the two were mixed | yes | yes | yes |
| `app_stdcpp` | `libwords`, `libcxx` | The 72 checks of the stdc++ package, unchanged, and 22 more: `std::async`, exceptions between threads, waits with a time limit, `thread_local` in apps and libraries, and the end of a thread | yes | yes | yes |
| `app_prod` | none | An example: sends 32 or `--count N` numbered messages through a ring in the shared memory; `--forever` until `kill` | linked | yes | yes |
| `app_cons` | none | An example: reads the ring, and checks the number and the sum of each message; 0 only if all are right | linked | yes | yes |

On the PC, the real Arm and RISC-V files are linked and checked, but their code does not run; `app_alpha`, `app_beta` and the two `app_mt_cpp` are also built for the PC itself and run there. `app_work` runs there by hand, as section 6 shows. QEMU runs the Arm code on one core. Only a board runs both kinds on two cores.

## 12.3 Checks With More Than One App

| Check | What it brings |
|---|---|
| `app_alpha` + `app_beta`, `app_mt_cpp` + `app_mt_cpp2`, `app_cxx1` + `app_cxx2`, `app_stdcpp` + `app_cxx1` | Two apps use one copy of a library at the same time, and each gets its own functions and data |
| `app_var` + `app_var2`, `app_var` + `app_var_big` | The same for variables, also when they have different sizes |
| `app_pair` + `app_pair2` | The same for three libraries that need each other |
| `app_kinds` + `app_kinds2` + `app_kinds3` (QEMU and board) | Three apps at once on two libraries: each library is linked once and is in the Flash once, each app has its own values, and a second start writes nothing |
| `app_dup`, first with one library in `( )`, then with the other, then with the first again | The one in `( )` is used each time, although the other is loaded already |
| The ring of `libpair_a`, `b`, `c` (PC) | Every address that one has of another is right: on the first start, after a changed file, after one is gone from the Flash, with little memory, and after a power loss at any moment of the link |
| `app_var`, `app_alpha`, `app_cxx1`, `app_many`, each twice | The same app runs twice at once |
| 16 small apps at the same time (QEMU and board) | A 17th is refused. Without PSRAM the page tables end before: the next app is refused while it is loaded, and the others run |
| More threads than there are places (board) | One too many is refused, all others run, nothing is lost |
| Libraries named in every combination and order (PC) | 3 libraries that need each other, 16 ways to name them: every address is right |
| The number of files that one start opens (PC) | A library is not read again for each function |
| 150 libraries and 150 apps one after the other (PC) | The places for functions and variables are used again |
| `app_alpha` alone, twice, alone | Nothing is linked again |
| A changed `libbroker` on the card (board and PC) | It is linked again, and `libcompute` too, because it uses it |
| The clock, read for one second on each core (board) | Time never goes back |
| The counters of `shared_ptr`, changed by both cores (board) | No count is lost in the SRAM, in virtual memory and in the PSRAM |
| Two cores that wake each other 2000 times (board) | No wake-up is lost, with the variable in the SRAM and in the PSRAM |
| A reservation in virtual memory (board, Arm) | An atomic change of one thread is not taken for that of another |
| The SRAM and the main stack at the end | Nothing is lost, and 1 KB or more of the stack was never used |
| `app_prod` + `app_cons`, ten times one after the other, and the consumer first (QEMU: three times) | Each run gets a new ring under the same name; nothing of the run before is taken for new |
| `shm rm` while `app_prod --forever` uses the segment (QEMU and board) | The memory is not given to anybody until the app has ended |
| `kill`, and an app that ends without closing its segment | Its segments are closed, and no memory is lost |
| `Ctrl-C` in `wait` (QEMU) | The prompt comes back, the apps go on |
| Import slots change while the other core uses them (board) | Core 1 calls a function of `app_alpha` through its slot without a pause, while core 0 starts and ends `app_beta` 20 times: no wrong answer |
| A full card (PC) | The database says that it is not complete, and `app_work` still starts |
| Persistent per-ISA SD symbol DB (`sym_db`, PC, QEMU and board) | Indexes all defined non-local symbols of `.lib` and `.elf` modules into separate `SYMA_*` (ARM) and `SYMR_*` (RISC-V) Mini-LSM files; verifies last-resort loader fallback (37→4 SD opens on `app_work`), A/B compaction, power-cut recovery, external PC sync, and the 30-line paged `symdb dump` terminal viewer |

## 12.4 How They Are Built

You do not build them by hand: `make -C agy-shlib/tests` and CMake do it. Every module is made in two steps, a compile with a partial link (`-r`), and then `objcopy --strip-unneeded`, which takes away the names that nobody needs. All of them have `-Os -nostdlib -fno-pic -std=gnu++20 -r -Wl,--force-group-allocation` and the options of the processor.

| | Library (`.lib`) | App (`.elf`) |
|---|---|---|
| Linker script | `ld/agy_et_rel.ld` | `ld/agy_app_rel.ld` |
| Start code | none | `examples/crt0_agy.c` |
| More options | none | `-fdata-sections`, so that each variable is alone in its section |

| Kind of module | Options | Which ones |
|---|---|---|
| Small C++ | `-ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics` | `libdsp`, `app_alpha`, `app_beta`, `app_gamma`, `app_prod`, `app_cons` |
| Full C++ | `-fexceptions -frtti -fno-builtin-printf -isystem libcxx/include` | All the others |
| The C++ library | `libcxx/mk_libcxx.py`, which takes the parts of the compiler's own library | `libcxx` |

| Processor | Options |
|---|---|
| Arm | `-mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls` |
| RISC-V | `-march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32 -mcmodel=medany -mno-relax -msmall-data-limit=0` |

A complete command for your own module, and the reason for each option, are in section 13.

## 12.5 How They Are Used

| Where | Command | What happens |
|---|---|---|
| PC | `make -C agy-shlib/tests test` | Builds the modules for both processors and runs all PC checks |
| QEMU | `make -C agy-shlib/tests qemu-test` | Puts the Arm modules on a card image and runs them, without and with PSRAM |
| QEMU, shell only | `make -C agy-shlib/tests qemu-shell` (or `qemu-shell-psram`) | Boots straight into the interactive `agy-qemu:/#` shell without running the test suite |
| Board, shell only | `cmake --preset agy-shell-arm && cmake --build --preset agy-shell-arm` (or `agy-shell-riscv`) | Firmware built with `-DAGY_SHELL_ONLY=ON`: mounts SD, syncs `sym_db`, and drops straight into the UART0 shell without running boot demos or tests |
| Board, all tests | `.claude/skills/agy-shlib/agy-brd.sh pizero arm` (or `pico2`, `weact`; `riscv`) | Builds the firmware with `-DAGY_BOARD_TEST=ON`, flashes it and reads the result. The firmware writes the modules to the card, runs them and removes the tests again; the examples stay |
| Board, by hand | Copy the files to the card, then in the shell: `run app_work`, `app_work p1 p2 (libwork)`, or `demo app_var app_var2` for two at once | Execution parameters `p1 ... pn` go to `main()`, while shared libs go inside `(...)`; `app_work (libwork)` is faster than scanning (section 5.8) |

After a build, the examples and `libcxx` are in `build/<preset>/sdcard/`, and the tests, with `-DAGY_BOARD_TEST=ON`, in `test-modules/` next to it. To run a test by hand, copy the app **and** its libraries from the table in 12.2, all for the same processor (`-arm` or `-riscv`).

# 13. How to Build Apps and Libraries That Share Every Kind of Symbol

An app uses names of a library, and the library uses names of the app: functions, variables, classes with and without virtual functions, type information, exceptions, templates. All of this works, in both directions, and between libraries too, if both sides are written and built as this chapter says.

The chapter is one tested example: `kinds_iface.hpp`, `libkinds.cpp`, `libkinds2.cpp`, `app_kinds.cpp`, `app_kinds2.cpp` and `app_kinds3.cpp` in `agy-shlib/tests/modules/`. Every kind of symbol in the table below is used there, both ways. Copy from it.

## 13.1 The Three Things That Count

1. **One header for both sides.** It says what each side has: types, `extern` variables, function names, classes. The app and all its libraries must be built with the **same** version of it.
2. **One owner for each name.** The header *declares*; exactly one `.cpp` file, in the app or in one library, *defines*.
3. **The right options and linker script:** `agy_et_rel.ld` for a library, `-fdata-sections` and `agy_app_rel.ld` for an app (13.3).

There is no list of imports or exports, no `dllexport`, and no `-l` option. The loader finds each name on the card.

## 13.2 Each Kind of Symbol: What to Write

| Kind | In the common header | In the `.cpp` of the owner | The other side |
|---|---|---|---|
| Plain type: `struct`, `enum`, `using` | The whole type | Nothing | Includes the header |
| Function | `int lib_sum(const Point& p);` | The body | Calls it |
| Variable | `extern Point app_point;` | `Point app_point{7, 8, Level::high};` | Reads and writes it |
| Constant table | `extern const int app_table[4];` | `const int app_table[4] = {1, 2, 3, 4};` after including the header | Reads it |
| Class without virtual functions | The class, with the declarations of its functions | The bodies | Makes objects, calls them |
| Static member | `static int made;` in the class | `int AppCounter::made = 0;` | Uses it as any variable |
| Class with virtual functions | The class; the destructor only **declared**: `virtual ~LibShape();` | `LibShape::~LibShape() = default;` and the other bodies | Derives from it, overrides, calls through a pointer |
| Type information (`dynamic_cast`, `typeid`) | Nothing more | Comes with the destructor above | Uses it |
| Exception | A class with a declared destructor, as above | The destructor | `throw` and `catch`, on either side |
| Pointer to a function (callback) | `using callback_t = int (*)(int);` | | Either side gives one to the other |
| Template, `inline` function | The whole body | Nothing | Uses it |
| `inline` variable | `inline int shared_total = 0;` | Nothing | Uses it: the app and its library have one copy |

"Owner" may be the app or a library; the rules are the same. The classes may be mixed: in the example `Lib2Room`, a class of the second library, is made from a class of the first library and calls a virtual function of the app.

**Common mistakes**

| Mistake | What happens | Do this |
|---|---|---|
| `static` in front of the function or variable, or an unnamed `namespace` | The name stays inside its file, and the other side does not find it | Leave it out |
| `const int table[4] = {...};` without the header in that `.cpp` | In C++ a `const` variable is private to its file, unless an `extern` declaration came before | Include the common header |
| The virtual destructor written in the class: `virtual ~X() {}` | No single owner: each module may make its own table and type record | Only declare it in the header |
| C and C++ mixed | The names differ: C++ adds the types of the parameters to the name | `extern "C"` in the header, for both sides |
| An old library with a new header | The names fit, but the layout of a class does not: wrong values, and no error | Build all modules again when the header changes |

## 13.3 The Options

**For every module, app or library:**

| Option | Why |
|---|---|
| `-r` | The result stays relocatable: the loader links it on the board |
| `-fno-pic` | Plain addresses, no table (GOT) between code and data |
| `-nostdlib` | Functions of the C and C++ library come from the firmware and from `libcxx`, not from a copy in each module |
| `-Wl,--force-group-allocation` | Puts templates and `inline` functions into the normal sections |
| `-std=gnu++20 -Os` | As the firmware; `-Os` because the code is in the Flash |

**For the processor:**

| Processor | Options | Why |
|---|---|---|
| Arm | `-mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16` | The same for all modules: with another `-mfloat-abi`, `float` parameters would be in other registers |
| | `-mlong-calls` | A call must reach from the Flash into the SRAM |
| RISC-V | `-march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32` | Without `a`: atomic changes go through the firmware (section 5.6) |
| | `-mcmodel=medany -mno-relax -msmall-data-limit=0` | Code and data may be far from each other |

**What the app and the library have different:**

| | Library (`.lib`) | App (`.elf`) |
|---|---|---|
| Linker script | `-T agy-shlib/ld/agy_et_rel.ld` | `-T agy-shlib/ld/agy_app_rel.ld` |
| Sections for data | Together, in one block | `-fdata-sections`: each variable and type record alone |
| Start code | None | `agy-shlib/examples/crt0_agy.c` |
| File name | `NAME-arm.lib`, `NAME-riscv.lib` | `NAME-arm.elf`, `NAME-riscv.elf` |

**For exceptions, `dynamic_cast`, `typeid` and the standard library:** `-fexceptions -frtti -fno-builtin-printf -isystem agy-shlib/libcxx/include`, in **all** modules that share such classes. A small module without any of these may have `-ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics` instead. Do not mix the two kinds for a class with virtual functions: without `-frtti` it has no type record.

**Never add:** `-fPIC`, `-shared`, `-flto`, `-Wl,--gc-sections` (it damages the exception table on RISC-V), or the RISC-V `a` extension.

## 13.4 The Two Linker Scripts, and Why There Are Two

They do not give addresses, as the linker script of a firmware does. They only say **which sections are put together** in the relocatable file.

| Section | `agy_et_rel.ld` (library) | `agy_app_rel.ld` (app) |
|---|---|---|
| Code `.text.*` | One `.text` | One `.text`, `app_entry` first |
| Variables `.data.*`, `.bss.*` | One `.data`, one `.bss` | **Each one stays alone**, as `.data.app_point` |
| Constants `.rodata.*` | One `.rodata` | Text and small constants together; **named tables, `_ZTV...` and `_ZTI...` stay alone** |
| `.init_array`, exception tables | Kept | Kept |

**Why the app's variables must be alone.** There is one copy of the library, and its code can hold only one address for `app_point`. Two apps that run at the same time both have an `app_point`. So the loader gives the name one *virtual* address, and behind it each app has its own 4 KB page. A page can hold the variable of this app only if nothing else is in the same section. If the script or `-fdata-sections` is missing, the loader refuses the app with `data_import` and the name of the variable.

**Why the library's variables need not be.** Each app gets its own copy of the whole block of variables of a library. So each app also has its own `lib_point`.

You do not change these scripts for a new app or library.

## 13.5 The Commands

From the main folder of the repository. This is one shell function for all four cases. The files that it makes from the example are byte for byte those of `make -C agy-shlib/tests`:

```sh
# agy_build <arm|riscv> <lib|app> <name> <file.cpp> ...
agy_build () {
  isa=$1 kind=$2 name=$3; shift 3
  A=agy-shlib
  if [ "$isa" = arm ]; then
    T=arm-none-eabi;  ATTR=.ARM.attributes
    CPU="-mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls"
  else
    T=riscv-none-elf; ATTR=.riscv.attributes
    CPU="-march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32 -mcmodel=medany -mno-relax -msmall-data-limit=0"
  fi
  CXX="-std=gnu++20 -Os -fexceptions -frtti -fno-builtin-printf -isystem $A/libcxx/include"
  LINK="-nostdlib -fno-pic -r -Wl,--force-group-allocation"
  if [ "$kind" = lib ]; then
    out=$name-$isa.lib; MORE="-T $A/ld/agy_et_rel.ld"
  else
    out=$name-$isa.elf; MORE="-fdata-sections -T $A/ld/agy_app_rel.ld -x c++ $A/examples/crt0_agy.c"
  fi
  $T-g++ $CPU $CXX $LINK -Wall -Wextra -I $A/examples $MORE "$@" -o "$out.full" &&
  $T-objcopy --strip-unneeded -R .comment -R $ATTR "$out.full" "$out" && rm "$out.full"
}
```

```sh
export PATH="$PWD/xpacks/.bin:$PATH"
M=agy-shlib/tests/modules

agy_build arm   lib libkinds  $M/libkinds.cpp      # libkinds-arm.lib
agy_build arm   lib libkinds2 $M/libkinds2.cpp     # libkinds2-arm.lib
agy_build arm   app app_kinds $M/app_kinds.cpp     # app_kinds-arm.elf
agy_build riscv lib libkinds  $M/libkinds.cpp      # libkinds-riscv.lib, and so on
```

Copy the `.lib` and `.elf` files to the card. In the shell:

```text
run app_kinds
run app_kinds (libkinds, libkinds2)
demo app_kinds app_kinds2
spawn -w app_kinds ; app_kinds2 ; app_kinds3
```

The app returns 0, or the number of the check that failed.

**To look into a file** (`U` is a name that it needs, all others with a capital letter are names that it gives):

```sh
arm-none-eabi-nm -C app_kinds-arm.elf
```

## 13.6 Three Apps and Two Libraries

`app_kinds`, `app_kinds2` and `app_kinds3` have the **same names with different values**: `app_table` is `{1, 2, 3, 4}`, `{2, 4, 6, 8}` and `{3, 6, 9, 12}`. This runs all three at the same time:

```text
spawn -w app_kinds ; app_kinds2 ; app_kinds3
```

**Each library is in the Flash once.** The first app that needs `libkinds` and `libkinds2` has them linked; the two others use these copies. The test counts it: two libraries linked for three apps, one place in the Flash for each, and a second start of the three writes nothing. In another order, an app may get another address for its variables, and is then linked again; a library never is.

In `lib2_mix()` the second library adds 50 times to a variable of the first library and to one of the app, and sleeps in between, so that the other apps run. After each step both values must be those of the app that called. If one app ever saw a value of another, the check would fail.

## 13.7 The Same Name in Two Libraries

If two libraries on the card define the same function or variable, only one can be used. The loader takes one and **tells you**:

```text
[agy] warning: '_Z6dup_idv' in 'libdup_a-arm.lib' and 'libdup_b-arm.lib':
      'app_dup-arm.elf' uses 'libdup_a-arm.lib'. To choose, name one in ( )
```

It is one line on the terminal; here it is broken to fit the page. To choose, name the library, and the warning is gone:

```text
run app_dup (libdup_b)
```

- **A library in `( )` goes before all others,** also before one that is loaded already. With several in `( )`, the first that has the name is used.
- The warning comes **when the app or library is linked**, not at each start: a linked copy from the Flash keeps its choice. Another choice links the app again.
- If a **library** needs the name (`'libdup_c-arm.lib' uses ...`), its linked copy is shared by all apps. To choose again: `flash-clear`, then `run app_dup_c (libdup_b)`.
- Two libraries that do not use each other keep their **own** function of that name. Only who takes it from outside has to choose.
- `inline` functions and templates may be in all libraries: no warning.
- If the **app** defines the name too, and also gets a library with it, the app is refused: `duplicate_symbol`, with the name. It is the same for a library and one that it uses. Rename one of them, or make it `static` if nobody else needs it.
- `and 3 more` in the warning: the two libraries share three more names. Often one is an old copy of the other. `symdb find NAME` shows all files that have a name.
- The warning needs the symbol database, which the firmware always makes. If it is not complete (`symdb status`), a library that is missing in it cannot be reported.

**The best protection is a `namespace` for each library,** as in `namespace motor { int init(); }`. Then two libraries can both have an `init()`.

## 13.8 When It Does Not Work

| You see | Reason | Do this |
|---|---|---|
| `symbol_not_found NAME` | An app needs a name that nobody has | Is the library on the card, for the same processor? Is the function `static`? `symdb find NAME` |
| `called unbound external app symbol veneer` | A library called a function that neither a library nor this app has | Define it in the app |
| `data_import NAME` | The variable of the app is not alone in its section | `-fdata-sections` and `agy_app_rel.ld` (13.3) |
| `duplicate_symbol NAME` | The app and one of its libraries, or a library and one that it uses, define the same name | 13.7 |
| `warning: 'NAME' in ... and ...` | Two libraries have the name | 13.7 |
| Wrong values, no error | A module was built with an old header | Build all modules again |
| `dynamic_cast` gives `nullptr`, or a `catch` is passed over | Two type records for one class | The destructor in one `.cpp` only, `-frtti` in all modules |
