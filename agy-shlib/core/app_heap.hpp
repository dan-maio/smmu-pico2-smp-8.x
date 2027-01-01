#pragma once
/**
 * @file app_heap.hpp
 * @brief A heap for each running app: its malloc/new, and its atexit list.
 *
 * Small objects (std::string, the nodes of std::map, ...) share chunks, so that
 * an app takes few of the blocks of mem_mgr, which all apps and the firmware
 * share. All chunks go back when the app is unloaded, also what it did not free.
 * An app is known by its address space; all its threads use the same heap.
 */
#include <cstddef>
#include <cstdint>

namespace agy {

/// Lock for all app heaps (none needed in the PC tests, which have one thread).
void app_heap_set_lock(void (*lock)(), void (*unlock)()) noexcept;

/// The loader: start with the block @p first of @p bytes (may be null).
bool app_heap_open(const void* space, void* first, uint32_t bytes) noexcept;
/// The loader: give all chunks back, except @p first, which the loader owns.
void app_heap_close(const void* space) noexcept;

/// Memory of the app @p space. Without a heap for it: from mem_mgr.
void* app_heap_alloc(const void* space, size_t bytes) noexcept;
/// Of any app, or of mem_mgr.
void app_heap_free(void* p) noexcept;
/// Bytes in use by the app, for tests and the shell.
uint32_t app_heap_used(const void* space) noexcept;

/// Destructor of a static object: kept until app_heap_run_atexit().
bool app_heap_atexit(const void* space, void (*fn)(void*), void* obj) noexcept;
/// Run them, the last one first, in the app's own address space.
void app_heap_run_atexit(const void* space) noexcept;

} // namespace agy
