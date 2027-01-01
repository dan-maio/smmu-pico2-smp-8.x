---
title: "How to Write a New C++ Test for Agy"
subtitle: "Step by step, in plain English: one library, one app, then the PC, QEMU and the board"
date: "1 January 2027"
---

# 1. The Idea

An agy test is normally **two small C++ programs that need each other**:

- a **library** (`.lib`), kept once in the Flash;
- an **app** (`.elf`), which uses the library and runs the checks.

The app returns **0 if all is well**, or another number that says which check failed.

This guide builds one complete example, `libwork` and `app_work`. **It is already in both projects,** with all the changes of sections 7 and 8, so you can read it, run it, and do the same with new names for your own test. Results on 1 January 2027:

| Where | Result |
|---|---|
| PC (`g++`) | returns 0 |
| QEMU, Arm, without PSRAM | 25 passed, 0 failed |
| QEMU, Arm, 8 MB PSRAM | 27 passed, 0 failed |
| RP2350-PiZero, Pico 2 and WeAct, Arm and RISC-V | whole board test: 23 passed, 0 failed; after a restart 24 passed, 0 failed |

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

- **The library may call functions of the app, but never use its variables.** Otherwise the loader refuses the app with `data_import` and prints the symbol's name.
- **Classes used by both sides belong to the library.** Define their destructor in the library's `.cpp`, not in the header. Otherwise exceptions and `dynamic_cast` across the two files may not work.
- **Use only functions that the firmware gives.** They are the `AGY_EXP` list in `agy-shlib/core/cpp_runtime.cpp`. If an **app** uses another function, the loader refuses it with `symbol_not_found`. If a **library** does, the loader takes it for a function of the app: the app starts, and stops with `called unbound external app symbol veneer` when the function is called.
- **`std::vector` and `std::string` cannot be used.** The modules are built with `-ffreestanding`, and the compiler refuses these headers. Use arrays, `new` or your own templates, as `BoundedQueue` in `agy-shlib/examples/broker_iface.hpp` does.
- **Put big data in `agy_vmalloc()`,** not on the stack. An app has 8 KB of stack, a thread 6 KB unless you ask for more.
- **Free everything.** The board test also checks that no SRAM is lost.
- **File names have up to 23 characters,** with the ending (`-arm.lib`, `-riscv.elf`).

# 5. Why These Limits Exist

Almost all of them come from one decision: **there is only one copy of each library, in the Flash, and every app shares it.** The rest come from the small memory.

When a library is linked, the loader writes real addresses into its code: "call the function at address X". The code then goes into the Flash and is not changed again, because Flash is slow to write and wears out, and because other apps may be running the same copy at that moment.

> **A picture to remember:** the library is like a printed book. Many people read the same copy, and nobody can write their own notes in it.

## 5.1 A Library Cannot Use an App's Variables

App A has its `limit` at one address, app B has its own at another. The library has room for only one address. Which one should be printed in the book?

**For functions there is a trick.** The library calls a small jump in SRAM, a *veneer*, which is like a signpost. The loader turns the signpost towards A or B, and the book does not change.

**For variables the trick does not work.** A signpost is code: one can jump to it. To read a variable, the processor goes to the address and takes what is there. It would read the signpost itself as if it were the number.

The library would then silently use a wrong value, so the loader refuses the app with `data_import`.

**What to do:** let the app give the value through a function, as `int32_t app_limit() { return 1000; }` does.

Linux solves this with an additional table of addresses (GOT). Agy does without one on purpose, to keep the code simple and fast.

## 5.2 The Same for Type Information

`catch` and `dynamic_cast` need a small record that says "this is class X". The record is **data, not code**, so the problem is the same.

**What to do:** let the library own the shared classes. An app can use the library's records directly: the library has one fixed address, and the app is linked after it.

## 5.3 The Destructor Goes in the `.cpp` File

The compiler must put the function table and the type record of each class somewhere. It puts them where the first virtual function with a body outside the class is, often the destructor.

If everything is in the header, the library and the app **each get their own copy**: two records for one class, and it is not clear which module owns them. With the destructor in the library's `.cpp`, there is exactly one.

## 5.4 Only the Functions of the Firmware

On a PC, a program brings the C++ library with it or finds it on the system. An agy module is built without it (`-nostdlib`), to stay small: `app_work-arm.elf` has 3.4 KB. It can use only what the firmware offers, like a menu.

**Why a missing function in a library is noticed late:** the loader cannot know whether it was forgotten or whether an app should supply it. An app may leave out functions that it never uses. So the loader accepts it, and the program stops only if the function is really called.

## 5.5 No `std::vector`, `std::string`, `std::map`

The modules are built in "freestanding" mode, which tells the compiler that there is no full C++ library. It then refuses these headers. They need support functions, for example for "out of memory" errors, which are not on the menu.

Other headers do compile, among them `<array>`, `<span>`, `<optional>`, `<atomic>`, `<tuple>`, `<string_view>` and `<algorithm>`.

**This is a choice, not a law of nature.** The functions could be added to the firmware and the build flags changed. This has not been tried, and the modules would be larger.

## 5.6 Small Stacks

An app has 8 KB, a thread 6 KB unless it asks for more. Stacks must be in the real SRAM:

- virtual memory is much slower, about 2 µs for each access;
- while the Flash is being written, the PSRAM cannot be read either, and a running thread always needs its stack.

The SRAM has only 520 KB for everything, and large stacks for several apps and threads would use it up.

**What to do:** put big data in `agy_vmalloc()`.

## 5.7 Names and Number of Libraries

The loader has tables of fixed size. A name has 24 places: 23 characters and an end mark. There is room for 64 libraries. Fixed tables use a known amount of memory; larger ones cost more.

## 5.8 In Short

| Limit | Real reason | Can it change? |
|---|---|---|
| Variables and type information of the app | One shared copy in the Flash | Only with another design |
| Destructor in the `.cpp` | How C++ compilers work | No |
| Only the firmware's functions | Modules stay small | Yes: add functions |
| No `vector`, `string`, `map` | Build mode and missing functions | Probably, with work |
| Stack size | Little SRAM | Yes, but it costs SRAM |
| Names, number of libraries | Fixed tables | Yes, easily |

Only the first is a true wall, and a small function gets around it.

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

1. In the rule that starts with `$(OUT)/libvar-arm.lib $(OUT)/librtti-arm.lib:`, add `$(OUT)/libwork-arm.lib` before the first colon.
2. In the rule that starts with `$(OUT)/app_var-arm.elf $(OUT)/app_rtti-arm.elf:`, add `$(OUT)/app_work-arm.elf` before the first colon.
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

With `app_work`: 25 and 27 passed, 0 failed. Each new check adds one. QEMU tests Arm only.

# 8. Add It to the Board Test

This too is done for `app_work`.

**In `agy-shlib/CMakeLists.txt`**, in the `AGY_BOARD_TEST` part:

1. Add `libwork` and `app_work` to the list `libvar librtti app_var app_rtti app_static app_vram`. A name that starts with `lib` becomes a `.lib`, any other an `.elf`.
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

With `app_work`: **23 passed on a first start, 24 after a restart**, 0 failed. Each new check adds one. A board that already holds the same linked modules gives 24 at once.

> **This replaces the firmware on the board,** and the files with the same names on the card.

# 9. Prove That the Test Can Fail

A test that never fails proves nothing. Break something on purpose: in `app_work.cpp`, change the expected `12` to `13` and run it again. It must now return 1. Then put it back. Do the same once for each important check.

# 10. When It Fails

| What you see | What it means |
|---|---|
| The app returns 1 to 6 | The check with this number: see section 2 |
| `data_import <symbol>` | The library uses a variable or the type information of the app |
| `symbol_not_found` | The library is not on the card, or the app uses a function that is not in the `AGY_EXP` list |
| `called unbound external app symbol veneer` | The library called a function that neither the app nor the firmware has |
| `This header is not available in freestanding mode` | A header such as `<vector>` or `<string>`: see section 4 |
| "no SRAM lost" fails | Something was not freed |
| It works on the PC but not in QEMU | Look first at the class rule and the function list in section 4 |

# 11. Make It Harder

- Add a second library that uses the first one.
- Add a second app, `app_work2`, with another `app_limit()`, and run both at the same time with `demo app_work app_work2` in the shell. Each app must get its own limit and its own counter.
- Change the library on the card between two runs: the loader must link it again.

`libbroker`, `libcompute` and `app_mt_cpp` in `agy-shlib/examples/` are a larger example of the same kind. The full rules are in `readme-agy-shared.md`, section 8.1.
