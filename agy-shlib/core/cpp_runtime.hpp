#pragma once
/**
 * @file cpp_runtime.hpp
 * @brief Minimal exported C/C++ + tlb-smmu runtime table for ET_REL apps & shared libs.
 */

#include <cstdint>
#include <string_view>

namespace agy {

namespace reloc {
struct app_instance;
}

/// Resolve a firmware-provided runtime symbol by name (used by agy::reloc).
bool runtime_symbol_find(void* ctx, std::string_view name, uint32_t& out_addr) noexcept;

/// Address of the guarded unresolved-veneer trap stub (for partial-subset apps).
uint32_t unresolved_trap_addr() noexcept;

/// Run an app's + attached libraries' constructors, call app_entry(), run destructors.
int run_loaded_app(const reloc::app_instance& app, int argc, char** argv) noexcept;

} // namespace agy
