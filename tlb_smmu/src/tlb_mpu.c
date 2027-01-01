/*
 * tlb_mpu.c - ARMv8-M PMSAv8 trap window using two overlapping MPU regions
 *             (ARMv8-M Architecture Reference Manual rule RLLLP).
 *
 * Must be called once on EACH CPU core (Core 0 and Core 1 on RP2350 SMP).
 */

#include "tlb_internal.h"

#define REG32(a) (*(volatile uint32_t*)(a))
#define SCB_SHCSR 0xE000ED24u
#define SCB_SHPR1 0xE000ED18u
#define MPU_TYPE  0xE000ED90u
#define MPU_CTRL  0xE000ED94u
#define MPU_RNR   0xE000ED98u
#define MPU_RBAR  0xE000ED9Cu
#define MPU_RLAR  0xE000EDA0u
#define MPU_MAIR0 0xE000EDC0u

int
tlb_mpu_install (void)
{
  const tlb_config_t* c       = &tlb_g.cfg;
  uint32_t            dregion = (REG32 (MPU_TYPE) >> 8) & 0xFFu;
  if (!tlb_g.ready || c->mpu_region + (c->shared_size ? 2u : 1u) >= dregion)
    return TLB_E_INVAL;

  uint32_t base  = c->window_base & ~31u;
  uint32_t limit = (c->window_base + c->window_size - 1u) & ~31u;

  uint32_t pm;
  __asm__ volatile ("mrs %0, primask\n\tcpsid i" : "=r"(pm)::"memory");
  uint32_t ctrl = REG32 (MPU_CTRL);
  REG32 (MPU_CTRL) = 0u;
  __asm__ volatile ("dsb\n\tisb" ::: "memory");

  for (uint32_t r = c->mpu_region; r <= c->mpu_region + 1u; ++r)
    {
      REG32 (MPU_RNR)  = r;
      REG32 (MPU_RBAR) = base | 1u;  /* XN = 1, AP = 00 */
      REG32 (MPU_RLAR) = limit | 1u; /* EN = 1 */
    }

  if (c->shared_size)
    {
      /* As in the default memory map, but shareable: an exclusive access then
       * goes to the monitor that all cores share. */
      REG32 (MPU_MAIR0) = (REG32 (MPU_MAIR0) & ~0xFF00u) | 0x4400u; /* 1: normal, not cached */
      REG32 (MPU_RNR)   = c->mpu_region + 2u;
      REG32 (MPU_RBAR)  = (c->shared_base & ~31u) | (3u << 3) | (1u << 1); /* shareable, AP = 01, XN = 0 */
      REG32 (MPU_RLAR)  = ((c->shared_base + c->shared_size - 1u) & ~31u) | (1u << 1) | 1u;
    }

  ((volatile uint8_t*)SCB_SHPR1)[0] = 0u; /* MemManage priority 0 */
  /* MEMFAULTENA for the TLB window; USGFAULTENA so a usage fault is
   * reported as such on every core. */
  REG32 (SCB_SHCSR) |= (1u << 16) | (1u << 18);
  REG32 (MPU_CTRL)   = ctrl | (1u << 2) | 1u; /* PRIVDEFENA | ENABLE */
  __asm__ volatile ("dsb\n\tisb\n\tmsr primask, %0" ::"r"(pm) : "memory");
  return TLB_OK;
}
