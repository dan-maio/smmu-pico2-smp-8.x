#pragma once
/**
 * @file app_print.hpp
 * @brief "[pid name] " in front of what apps print, when several run at a time.
 *
 * As soon as a second app runs, each line of both begins with it, until that app
 * ends. Each print then goes out in one piece. If one app stops in the middle of a
 * line and another one prints, that one starts a new line. An app that runs alone
 * prints as always. The same code serves the board, QEMU and the PC tests.
 */
#include "../loader/agy_reloc.hpp"

#include <cstdarg>
#include <cstdint>

namespace agy {

/// Lock for the console and the list of apps (none needed in the PC tests).
void app_print_set_lock(void (*lock)(), void (*unlock)()) noexcept;

/// Before the app runs. Apps that are to run together: all of them before the first one runs.
void app_print_open(reloc::app_instance& app, uint32_t pid) noexcept;
/// The loader, when it unloads the app. Nothing if it was not opened.
void app_print_close(const reloc::app_instance& app) noexcept;

/// The app of this address space, if its lines are to be marked; else nullptr: print as always.
const reloc::app_instance* app_print_marked(const void* space) noexcept;
/// Like vprintf and puts, for an app that app_print_marked() gave.
int  app_vprintf(const reloc::app_instance& app, const char* fmt, va_list ap) noexcept;
int  app_puts(const reloc::app_instance& app, const char* s) noexcept;

/// For tests: sees all that the functions above write. With the lock held.
void app_print_set_tap(void (*tap)(const char* s, uint32_t n)) noexcept;

} // namespace agy
