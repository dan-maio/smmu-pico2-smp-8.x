#pragma once
/**
 * @file veneer_emit.hpp
 * @brief Exact machine-code emitters for 16-byte Adaptive SRAM Import Veneers.
 *
 * Each late-bound external symbol imported by a single-copy Flash XIP shared
 * library is assigned a 16-byte aligned executable SRAM veneer slot V_k.
 *
 *   - Mode A (Single-App Fast Path): direct 8-byte jump (~12 ns, 0 traps).
 *   - Mode B (Concurrent Multi-App Path): loads the current process's target
 *     address from the per-ASID table at `0x61B00000 + k * 4` and tail-jumps,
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
    direct_fast   = 1, ///< Mode A: single active target (~12 ns, 0 traps)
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
 * Emit Mode A (direct jump, ~12 ns, 0 traps) into a 16-byte aligned SRAM slot.
 *
 * ARM Cortex-M33 (Thumb-2, 8 bytes + 8 bytes NOP):
 *   +0x00: ldr.w pc, [pc, #0]   (0xF8DF, 0xF000) -> loads word at +0x04 into PC
 *   +0x04: .word target_addr    (Thumb bit 0 preserved!)
 *   +0x08: nop ; nop ; nop ; nop
 *
 * RISC-V Hazard3 (RV32I, 8 bytes + 8 bytes NOP):
 *   +0x00: lui  t0, %hi(target_addr)
 *   +0x04: jalr x0, %lo(target_addr)(t0)
 *   +0x08: nop ; nop
 */
inline void emit_veneer_direct(uint16_t machine, uint8_t slot[kVeneerStride],
                               uint32_t target_addr) noexcept {
    if (machine == kMachineArm) {
        wr16_le(slot + 0, 0xF8DFu); // ldr.w pc, [pc, #0] (hw0)
        wr16_le(slot + 2, 0xF000u); // ldr.w pc, [pc, #0] (hw1)
        wr32_le(slot + 4, target_addr);
        wr16_le(slot + 8,  0xBF00u); // nop
        wr16_le(slot + 10, 0xBF00u);
        wr16_le(slot + 12, 0xBF00u);
        wr16_le(slot + 14, 0xBF00u);
    } else {
        const uint32_t hi = (target_addr + 0x800u) & 0xFFFFF000u;
        const uint32_t lo = (target_addr - hi) & 0xFFFu;
        // lui t0 (x5), hi
        wr32_le(slot + 0, hi | (5u << 7) | 0x37u);
        // jalr x0, lo(t0)
        wr32_le(slot + 4, (lo << 20) | (5u << 15) | 0x67u);
        // nop (addi x0, x0, 0)
        wr32_le(slot + 8,  0x00000013u);
        wr32_le(slot + 12, 0x00000013u);
    }
}

/**
 * Emit Mode B (concurrent multi-app ASID indirect dispatch) into a 16-byte slot.
 *
 * ARM Cortex-M33 (Thumb-2, 16 bytes exact; clobbers only IP/r12):
 *   +0x00: ldr.w r12, [pc, #8]  (0xF8DF, 0xC008) -> r12 = asid_slot_va (at +0x0C)
 *   +0x04: ldr.w r12, [r12, #0] (0xF8DC, 0xC000) -> r12 = *(uint32_t*)asid_slot_va
 *   +0x08: bx    r12            (0x4760)
 *   +0x0A: nop                  (0xBF00)
 *   +0x0C: .word asid_slot_va   (0x61B00000 + k * 4)
 *
 * RISC-V Hazard3 (RV32I, 12 bytes + 4 bytes NOP; clobbers only t0/x5):
 *   +0x00: lui  t0, %hi(asid_slot_va)
 *   +0x04: lw   t0, %lo(asid_slot_va)(t0)
 *   +0x08: jalr x0, 0(t0)
 *   +0x0C: nop
 */
inline void emit_veneer_asid(uint16_t machine, uint8_t slot[kVeneerStride],
                             uint32_t asid_slot_va) noexcept {
    if (machine == kMachineArm) {
        wr16_le(slot + 0,  0xF8DFu); // ldr.w r12, [pc, #8]
        wr16_le(slot + 2,  0xC008u);
        wr16_le(slot + 4,  0xF8DCu); // ldr.w r12, [r12, #0]
        wr16_le(slot + 6,  0xC000u);
        wr16_le(slot + 8,  0x4760u); // bx r12
        wr16_le(slot + 10, 0xBF00u); // nop
        wr32_le(slot + 12, asid_slot_va);
    } else {
        const uint32_t hi = (asid_slot_va + 0x800u) & 0xFFFFF000u;
        const uint32_t lo = (asid_slot_va - hi) & 0xFFFu;
        wr32_le(slot + 0,  hi | (5u << 7) | 0x37u);                 // lui t0, hi
        wr32_le(slot + 4,  (lo << 20) | (5u << 15) | (2u << 12) |
                           (5u << 7) | 0x03u);                      // lw t0, lo(t0)
        wr32_le(slot + 8,  (5u << 15) | 0x67u);                     // jalr x0, 0(t0)
        wr32_le(slot + 12, 0x00000013u);                            // nop
    }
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
