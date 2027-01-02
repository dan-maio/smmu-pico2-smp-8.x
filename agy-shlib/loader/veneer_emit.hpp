#pragma once
/**
 * @file veneer_emit.hpp
 * @brief Exact machine-code emitters for 16-byte Adaptive SRAM Import Veneers.
 *
 * Each late-bound external symbol imported by a single-copy Flash XIP shared
 * library is assigned a 16-byte aligned executable SRAM veneer slot V_k.
 *
 *   - Mode A (Single-App Fast Path): jump to one target (0 traps).
 *   - Mode B (Concurrent Multi-App Path): loads the current process's target
 *     address from the per-ASID table (`asid_veneer_va + k * 4`) and tail-jumps,
 *     preserving all argument registers (r0-r3, s0-s15 / a0-a7), sp, and lr.
 */

#include <cstdint>
#include <cstring>

namespace agy::reloc {

inline constexpr uint16_t kMachineArm   = 40u;
inline constexpr uint16_t kMachineRiscv = 243u;
inline constexpr uint32_t kVeneerStride = 16u;

enum class veneer_mode : uint8_t {
    uninitialized = 0,
    direct_fast   = 1, ///< Mode A: single active target (0 traps)
    asid_indirect = 2, ///< Mode B: concurrent multi-app via per-ASID fixed VA page
};

inline void wr16_le(uint8_t* p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void wr32_le(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline uint32_t rd32_le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint16_t rd16_le(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

/**
 * One slot, 16 bytes. Its code never changes as a whole while an app can run: the other core,
 * or a thread that was interrupted inside the slot, may be between any two instructions.
 * Only the FIRST WORD decides between Mode A and Mode B, and it is changed by one aligned
 * 32-bit write. All that follows is the same in both modes, or is only read by one of them.
 *
 * ARM Cortex-M33 (Thumb-2; clobbers only IP/r12):
 *   +0x00: A: ldr.w pc,  [pc, #4]   (0xF8DF, 0xF004) -> jumps to the word at +0x08
 *          B: ldr.w r12, [pc, #8]   (0xF8DF, 0xC008) -> r12 = asid_slot_va (+0x0C)
 *   +0x04:    ldr.w pc,  [r12, #0]  (0xF8DC, 0xF000) -> only Mode B comes here
 *   +0x08:    .word target          (bit 0 = Thumb)
 *   +0x0C:    .word asid_slot_va
 *
 * RISC-V Hazard3 (clobbers only t0/x5). `target` is a word outside the slot, at an address
 * with the same lower 12 bits as asid_slot_va, so that one `lw` serves both modes:
 *   +0x00: A: lui  t0, %hi(&target)
 *          B: lui  t0, %hi(asid_slot_va)
 *   +0x04:    lw   t0, %lo(asid_slot_va)(t0)
 *   +0x08:    jalr x0, 0(t0)
 *   +0x0C:    nop
 */
struct veneer_place {
    uint8_t*  slot;         ///< 16 bytes, aligned
    uint32_t* target_word;  ///< RISC-V: where the word `target` is (ARM: nullptr, it is in the slot)
    uint32_t  target_run;   ///< RISC-V: its address for the chip
    uint32_t  asid_slot_va; ///< Address of this slot's word in the page of each app
};

/// Everything written before is visible to both cores before anything written later.
inline void veneer_write_fence() noexcept {
#if defined(__arm__) || defined(__thumb__)
    __asm__ volatile("dsb sy" ::: "memory");
#elif defined(__riscv)
    __asm__ volatile("fence rw, rw" ::: "memory");
#endif
}

inline void emit_veneer(uint16_t machine, const veneer_place& at, veneer_mode mode, uint32_t target) noexcept {
    const bool arm = machine == kMachineArm;
    auto*      w   = reinterpret_cast<volatile uint32_t*>(at.slot);
    auto       put = [](volatile uint32_t* p, uint32_t v) noexcept { if (*p != v) *p = v; };
    auto       hi  = [](uint32_t va) noexcept { return ((va + 0x800u) & 0xFFFFF000u) | (5u << 7) | 0x37u; };

    uint32_t first;
    if (arm) {
        put(w + 1, 0xF000F8DCu);
        if (mode == veneer_mode::direct_fast) put(w + 2, target);
        put(w + 3, at.asid_slot_va);
        first = mode == veneer_mode::direct_fast ? 0xF004F8DFu : 0xC008F8DFu;
    } else {
        put(w + 1, ((at.asid_slot_va & 0xFFFu) << 20) | (5u << 15) | (2u << 12) | (5u << 7) | 0x03u);
        put(w + 2, (5u << 15) | 0x67u);
        put(w + 3, 0x00000013u);
        if (mode == veneer_mode::direct_fast) put(at.target_word, target);
        first = hi(mode == veneer_mode::direct_fast ? at.target_run : at.asid_slot_va);
    }
    veneer_write_fence();
    put(w + 0, first);
}

/// Architecture-correct executable address of a veneer slot (sets Thumb bit 0 on ARM).
inline uint32_t veneer_exec_addr(uint16_t machine, uint32_t slot_run_addr) noexcept {
    return (machine == kMachineArm) ? (slot_run_addr | 1u) : slot_run_addr;
}

/// Flush I/D barriers after patching an SRAM veneer at runtime.
inline void veneer_sync_icache(void* addr, uint32_t len) noexcept {
    (void)addr;
    (void)len;
#if defined(__arm__) || defined(__thumb__)
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
#elif defined(__riscv)
    __asm__ volatile("fence.i" ::: "memory");
#endif
}

} // namespace agy::reloc
