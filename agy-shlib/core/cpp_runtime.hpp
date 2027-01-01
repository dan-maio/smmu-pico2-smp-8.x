#pragma once
/**
 * @file cpp_runtime.hpp
 * @brief Exported C/C++ (templates, exceptions, RTTI), µOS++ IIIe SMP RTOS, and
 *        tlb-smmu runtime table for ET_REL apps & single-copy shared libs.
 */

#include <cstdint>
#include <string_view>

namespace agy {

namespace reloc {
struct app_instance;
}

/// One-time boot init for C++ exception unwinding (RISC-V .eh_frame, per-thread EH table).
void init_cpp_runtime() noexcept;

/// Register / unregister a dynamically loaded RISC-V .eh_frame table (no-op on ARM/host).
void register_eh_frame(void* ctx, const void* eh_begin) noexcept;
void unregister_eh_frame(void* ctx, const void* eh_begin) noexcept;

/// Resolve a firmware-provided runtime symbol by name (used by agy::reloc).
bool runtime_symbol_find(void* ctx, std::string_view name, uint32_t& out_addr) noexcept;

/// Address of the guarded unresolved-veneer trap stub (for partial-subset apps).
uint32_t unresolved_trap_addr() noexcept;

/// Run an app's + attached libraries' constructors, call app_entry(), run destructors.
int run_loaded_app(const reloc::app_instance& app, int argc, char** argv) noexcept;

} // namespace agy
