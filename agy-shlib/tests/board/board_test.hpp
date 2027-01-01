#pragma once
#include "core/agy_shell.hpp"
struct fat32_vol;
namespace agy {
/// Writes the modules to the card, runs them, and counts the checks in
/// agy_bt_pass / agy_bt_fail; agy_bt_done is 1 at the end (read over SWD).
void board_test(shell_env& env, const void* fat_vol) noexcept;
}
