/*
 * backend_sdio_pio.cpp - Bare-metal RP2350B PIO0 4-bit SDIO microSD SDHC/SDXC
 *                        backend for tlb_smmu (Waveshare RP2350-PiZero).
 *
 * Pinout (Waveshare RP2350-PiZero, contiguous DAT0..3 on GP40..43!):
 *   CLK  = GPIO 30  (PIO0 pin 14 with GPIOBASE = 16)
 *   CMD  = GPIO 31  (PIO0 pin 15, SIO bit-banged for 48-bit CMD/R1)
 *   DAT0 = GPIO 40  (PIO0 pin 24)
 *   DAT1 = GPIO 41  (PIO0 pin 25)
 *   DAT2 = GPIO 42  (PIO0 pin 26)
 *   DAT3 = GPIO 43  (PIO0 pin 27)
 *
 * Works identically on BOTH ARM Cortex-M33 and Hazard3 RISC-V roots!
 * Implements the exact same tlb_sd_* API as backend_sdcard.cpp (SPI1) so both
 * libtlb_smmu swap and fat32.cpp transparently gain 4-bit SDIO bandwidth.
 */

#include <tlb_smmu/backend.h>
#include <tlb_smmu/port.h>

#if defined(__riscv)
#include <led.hpp>
#include <rp2350.hpp>
#else
#include <bsp/led.hpp>
#include <bsp/rp2350.hpp>
#endif

#include <cstdint>
#include <cstring>

extern "C"
{
  uint32_t app_cycles (void);
  uint32_t app_cpu_hz (void);
}

#ifndef SD_SPI_MHZ
#define SD_SPI_MHZ 25
#endif

namespace
{
  using rp2350::reg;

  /* Waveshare RP2350-PiZero microSD pins */
  constexpr uint32_t kPinClk  = 30u;
  constexpr uint32_t kPinCmd  = 31u;
  constexpr uint32_t kPinDat0 = 40u;
  constexpr uint32_t kPinDat1 = 41u;
  constexpr uint32_t kPinDat2 = 42u;
  constexpr uint32_t kPinDat3 = 43u;

  /* PIO0 pin indices when PIO0_GPIOBASE = 16 */
  constexpr uint32_t kPioGpioBase = 16u;
  constexpr uint32_t kPioClk      = kPinClk - kPioGpioBase;  /* 14 */
  constexpr uint32_t kPioDat0     = kPinDat0 - kPioGpioBase; /* 24 */

  /* RP2350 RESETS bits (PIO0 moved to bit 11 on RP2350!) */
  constexpr uint32_t kResetIoBank0   = 1u << 6;
  constexpr uint32_t kResetPadsBank0 = 1u << 9;
  constexpr uint32_t kResetPio0      = 1u << 11;

  /* RP2350 SIO GPIO registers (offset +4 for GPIO 32..47) */
  constexpr uint32_t kSioGpioIn     = rp2350::SIO_BASE + 0x004u;
  constexpr uint32_t kSioGpioOutSet = rp2350::SIO_BASE + 0x018u;
  constexpr uint32_t kSioGpioOutClr = rp2350::SIO_BASE + 0x020u;
  constexpr uint32_t kSioGpioOeSet  = rp2350::SIO_BASE + 0x038u;
  constexpr uint32_t kSioGpioOeClr  = rp2350::SIO_BASE + 0x040u;

  /* RP2350 PIO0 registers */
  constexpr uint32_t kPio0Base       = 0x50200000u;
  constexpr uint32_t kPioCtrl        = kPio0Base + 0x000u;
  constexpr uint32_t kPioFstat       = kPio0Base + 0x004u;
  constexpr uint32_t kPioTxf0        = kPio0Base + 0x010u;
  constexpr uint32_t kPioRxf0        = kPio0Base + 0x020u;
  constexpr uint32_t kPioIrq         = kPio0Base + 0x030u;
  constexpr uint32_t kPioSyncBypass  = kPio0Base + 0x038u;
  constexpr uint32_t kPioInstrMem0   = kPio0Base + 0x048u;
  constexpr uint32_t kPioSm0Clkdiv   = kPio0Base + 0x0C8u;
  constexpr uint32_t kPioSm0Execctrl = kPio0Base + 0x0CCu;
  constexpr uint32_t kPioSm0Shift    = kPio0Base + 0x0D0u;
  constexpr uint32_t kPioSm0Instr    = kPio0Base + 0x0D8u;
  constexpr uint32_t kPioSm0Pinctrl  = kPio0Base + 0x0DCu;
  constexpr uint32_t kPioGpioBaseReg = kPio0Base + 0x168u;

  constexpr uint32_t kFstatRxEmpty0 = 1u << 8;
  constexpr uint32_t kFstatTxFull0  = 1u << 16;

  constexpr uint32_t kFuncSio     = 5u;
  constexpr uint32_t kFuncPio0    = 6u;
  constexpr uint32_t kPadIso      = 1u << 8;
  constexpr uint32_t kPadIe       = 1u << 6;
  constexpr uint32_t kPadDrive8mA = 2u << 4;
  constexpr uint32_t kPadDrive12  = 3u << 4;
  constexpr uint32_t kPadPue      = 1u << 3;
  constexpr uint32_t kPadPde      = 1u << 2;
  constexpr uint32_t kPadSchmitt  = 1u << 1;
  constexpr uint32_t kPadSlewFast = 1u << 0;

  /* 9-instruction PIO0 program (1-bit mandatory sideset on CLK = pin 14):
   *   [0..5] sdio_rx4: wait DAT0==0 start bit while toggling CLK, read X+1
   *                    4-bit nibbles (MSB-first, autopush 32), clock stop bit,
   *                    raise IRQ0 and stall.
   *   [6..8] sdio_tx4: shift out X+1 4-bit nibbles (MSB-first, autopull 32) on
   *                    CLK falling edge (card samples rising), raise IRQ0. */
  constexpr uint16_t kPioProg[9] = {
    0xB042u, /* 0: nop           side 1  */
    0x00C0u, /* 1: jmp pin, 0    side 0  */
    0x5004u, /* 2: in pins, 4    side 1  */
    0x0042u, /* 3: jmp x--, 2    side 0  */
    0xB042u, /* 4: nop           side 1  */
    0xC020u, /* 5: irq wait 0    side 0  */
    0x6004u, /* 6: out pins, 4   side 0  */
    0x1046u, /* 7: jmp x--, 6    side 1  */
    0xC020u, /* 8: irq wait 0    side 0  */
  };

  constexpr uint32_t kProgRxEntry = 0u;
  constexpr uint32_t kProgTxEntry = 6u;

  bool           g_sdhc         = false;
  uint32_t       g_rca          = 0u;
  uint32_t       g_pio_clkdiv   = (5u << 16); /* 25 MHz at 250 MHz clk_sys */
  uint32_t       g_sdio_hz      = 0u;
  bool           g_fast_cmd     = false;
  bool           g_led_phase    = true;
  uint32_t       g_led_last_cyc = 0u;
  tlb_sd_stats_t g_sd_stats     = { 0u, 0u, 0u };

  inline void
  mb (void)
  {
#if defined(__riscv)
    __asm__ volatile ("fence iorw, iorw" ::: "memory");
#else
    __asm__ volatile ("dsb sy" ::: "memory");
#endif
  }

  void
  sd_led_begin (void)
  {
    uint32_t now    = app_cycles ();
    uint32_t period = app_cpu_hz () / 40u;
    if ((now - g_led_last_cyc) > period * 4u)
      {
        g_led_phase    = true;
        g_led_last_cyc = now;
      }
    else if ((now - g_led_last_cyc) >= period)
      {
        g_led_phase    = !g_led_phase;
        g_led_last_cyc = now;
      }
    if (g_led_phase)
      led::on ();
    else
      led::off ();
  }

  void
  sd_led_idle (void)
  {
    led::off ();
  }

  void
  delay_us (uint32_t us)
  {
    uint32_t start = app_cycles ();
    uint32_t ticks = static_cast<uint32_t> (
        (static_cast<uint64_t> (app_cpu_hz ()) * us) / 1000000u);
    while ((app_cycles () - start) < ticks)
      {
      }
  }

  void
  unreset_block (uint32_t mask)
  {
    reg (rp2350::RESETS_BASE + 0x00u) &= ~mask;
    while ((reg (rp2350::RESETS_BASE + 0x08u) & mask) != mask)
      {
      }
  }

  void
  reset_and_unreset (uint32_t mask)
  {
    reg (rp2350::RESETS_BASE + 0x00u) |= mask;
    mb ();
    unreset_block (mask);
  }

  inline void
  sio_write (uint32_t base_reg, uint32_t pin)
  {
    reg (base_reg + ((pin >= 32u) ? 4u : 0u)) = 1u << (pin & 31u);
  }

  inline uint32_t
  sio_read_pin (uint32_t pin)
  {
    return (reg (kSioGpioIn + ((pin >= 32u) ? 4u : 0u)) >> (pin & 31u)) & 1u;
  }

  inline uint32_t
  sio_read_dat4 (void)
  {
    return (reg (kSioGpioIn + 4u) >> (kPinDat0 - 32u)) & 0xFu;
  }

  inline void
  gpio_set_func (uint32_t pin, uint32_t func)
  {
    volatile uint32_t& ctrl = reg (rp2350::IO_BANK0_BASE + pin * 8u + 4u);
    ctrl                    = (ctrl & ~0x1Fu) | func;
  }

  void
  gpio_config (uint32_t pin, uint32_t func, uint32_t pad_flags)
  {
    volatile uint32_t& pad = reg (rp2350::PADS_BANK0_BASE + 0x04u + pin * 4u);
    pad = (pad & ~(kPadIso | kPadPue | kPadPde | (3u << 4) | kPadSlewFast))
          | pad_flags;
    gpio_set_func (pin, func);
  }

  inline void
  cmd_half_delay (void)
  {
    if (!g_fast_cmd)
      delay_us (1u);
    else
      {
        /* ~5-10 MHz safe CMD bit-bang rate at 250 MHz (exact verified timing). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wvolatile"
        for (volatile int d = 0; d < 4; ++d)
          {
          }
#pragma GCC diagnostic pop
      }
  }

  inline void
  clk_hi (void)
  {
    sio_write (kSioGpioOutSet, kPinClk);
  }
  inline void
  clk_lo (void)
  {
    sio_write (kSioGpioOutClr, kPinClk);
  }

  inline void
  cmd_out_en (void)
  {
    sio_write (kSioGpioOeSet, kPinCmd);
  }
  inline void
  cmd_out_dis (void)
  {
    sio_write (kSioGpioOeClr, kPinCmd);
  }
  inline void
  cmd_set (uint32_t bit)
  {
    sio_write (bit ? kSioGpioOutSet : kSioGpioOutClr, kPinCmd);
  }

  void
  sio_clock_dummy (unsigned clocks)
  {
    cmd_out_dis ();
    for (unsigned i = 0u; i < clocks; ++i)
      {
        clk_lo ();
        cmd_half_delay ();
        clk_hi ();
        cmd_half_delay ();
      }
    clk_lo ();
  }

  void
  pins_to_sio (void)
  {
    /* Stop SM0 before reclaiming pins for SIO CMD/status. */
    reg (kPioCtrl) &= ~1u;
    clk_lo ();
    sio_write (kSioGpioOeSet, kPinClk);
    cmd_out_dis ();
    reg (kSioGpioOeClr + 4u) = 0xFu << (kPinDat0 - 32u);
    gpio_set_func (kPinClk, kFuncSio);
    gpio_set_func (kPinDat0, kFuncSio);
    gpio_set_func (kPinDat1, kFuncSio);
    gpio_set_func (kPinDat2, kFuncSio);
    gpio_set_func (kPinDat3, kFuncSio);
  }

  void
  pins_to_pio (void)
  {
    gpio_set_func (kPinClk, kFuncPio0);
    gpio_set_func (kPinDat0, kFuncPio0);
    gpio_set_func (kPinDat1, kFuncPio0);
    gpio_set_func (kPinDat2, kFuncPio0);
    gpio_set_func (kPinDat3, kFuncPio0);
  }

  /* -------------------------------------------------------------------------
   * SD CRC7 (CMD) and Bitsliced 4-lane SDIO CRC16 (DAT0..3)
   * ------------------------------------------------------------------------- */

  uint8_t
  crc7_update (uint8_t crc, uint8_t data)
  {
    for (unsigned i = 0u; i < 8u; ++i)
      {
        crc <<= 1;
        if (((data ^ crc) & 0x80u) != 0u)
          crc ^= 0x09u;
        data <<= 1;
      }
    return crc & 0x7Fu;
  }

  /* Bitsliced 4-lane CRC-16-CCITT (x^16 + x^12 + x^5 + 1) across DAT3..DAT0!
   * Output bits [63:32] and [31:0] are ALREADY interleaved in exact TX/RX order! */
  uint64_t
  crc16_4bit_block (const uint8_t* buf, uint32_t len)
  {
    uint64_t crc = 0ull;
    for (uint32_t i = 0u; i < len; ++i)
      {
        uint8_t  b   = buf[i];
        uint64_t hi  = static_cast<uint64_t> (b >> 4);
        uint64_t inv = ((crc >> 60) ^ hi) & 0xFull;
        crc          = (crc << 4) ^ (inv << 48) ^ (inv << 20) ^ inv;

        uint64_t lo = static_cast<uint64_t> (b & 0xFu);
        inv         = ((crc >> 60) ^ lo) & 0xFull;
        crc         = (crc << 4) ^ (inv << 48) ^ (inv << 20) ^ inv;
      }
    return crc;
  }

  /* -------------------------------------------------------------------------
   * SDIO Command / Response over SIO (GP30 = CLK, GP31 = CMD)
   * ------------------------------------------------------------------------- */

  void
  sdio_send_cmd_raw (uint8_t cmd, uint32_t arg)
  {
    uint8_t pkt[6];
    pkt[0] = static_cast<uint8_t> (0x40u | (cmd & 0x3Fu));
    pkt[1] = static_cast<uint8_t> (arg >> 24);
    pkt[2] = static_cast<uint8_t> (arg >> 16);
    pkt[3] = static_cast<uint8_t> (arg >> 8);
    pkt[4] = static_cast<uint8_t> (arg);
    uint8_t c = 0u;
    for (unsigned i = 0u; i < 5u; ++i)
      c = crc7_update (c, pkt[i]);
    pkt[5] = static_cast<uint8_t> ((c << 1) | 1u);

    cmd_set (1u);
    cmd_out_en ();
    for (unsigned i = 0u; i < 6u; ++i)
      {
        uint8_t b = pkt[i];
        for (int bit = 7; bit >= 0; --bit)
          {
            clk_lo ();
            cmd_set ((b >> bit) & 1u);
            cmd_half_delay ();
            clk_hi ();
            cmd_half_delay ();
          }
      }
    clk_lo ();
    cmd_out_dis ();
  }

  /* Receive a 48-bit (R1/R3/R6/R7) or 136-bit (R2) response on CMD.
   * For data read commands, pass trailing_clocks=0 so PIO immediately takes
   * over CLK/DAT right after the R1 end bit! */
  bool
  sdio_recv_resp (uint32_t* resp_words, unsigned nbits, unsigned trailing_clocks)
  {
    /* Wait up to 128 clocks for start bit (CMD == 0). */
    bool got_start = false;
    for (unsigned i = 0u; i < 128u; ++i)
      {
        clk_lo ();
        cmd_half_delay ();
        clk_hi ();
        uint32_t b = sio_read_pin (kPinCmd);
        cmd_half_delay ();
        if (b == 0u)
          {
            got_start = true;
            break;
          }
      }
    if (!got_start)
      {
        clk_lo ();
        return false;
      }

    /* Bit 0 (start bit = 0) already sampled; shift remaining (nbits - 1) bits. */
    uint32_t w[5] = { 0u, 0u, 0u, 0u, 0u };
    for (unsigned bit = 1u; bit < nbits; ++bit)
      {
        clk_lo ();
        cmd_half_delay ();
        clk_hi ();
        uint32_t b = sio_read_pin (kPinCmd);
        cmd_half_delay ();
        w[bit >> 5] = (w[bit >> 5] << 1) | b;
      }
    clk_lo ();

    if (nbits == 48u && resp_words)
      {
        /* w[0] has bits [0..31] (start..arg[15:8]), w[1] has bits [32..47] in low 16 bits.
         * Extract 32-bit response payload (bits 8..39): */
        resp_words[0] = (w[0] << 8) | ((w[1] >> 8) & 0xFFu);
      }
    else if (nbits == 136u && resp_words)
      {
        /* Pack bits [8..135] into resp_words[0..3] (MSB first). */
        resp_words[0] = (w[0] << 8) | (w[1] >> 24);
        resp_words[1] = (w[1] << 8) | (w[2] >> 24);
        resp_words[2] = (w[2] << 8) | (w[3] >> 24);
        resp_words[3] = (w[3] << 8) | (w[4] & 0xFFu);
      }

    if (trailing_clocks > 0u)
      sio_clock_dummy (trailing_clocks);
    return true;
  }

  bool
  sdio_cmd_r1 (uint8_t cmd, uint32_t arg, uint32_t* r1_out,
               unsigned trailing_clocks = 8u)
  {
    pins_to_sio ();
    sdio_send_cmd_raw (cmd, arg);
    uint32_t r = 0u;
    if (!sdio_recv_resp (&r, 48u, trailing_clocks))
      return false;
    if (r1_out)
      *r1_out = r;
    return true;
  }

  bool
  sdio_wait_dat0_ready (uint32_t timeout_ms)
  {
    pins_to_sio ();
    uint32_t t0   = app_cycles ();
    uint32_t tlim = static_cast<uint32_t> (
        (static_cast<uint64_t> (app_cpu_hz ()) * timeout_ms) / 1000u);
    while ((app_cycles () - t0) < tlim)
      {
        clk_lo ();
        cmd_half_delay ();
        clk_hi ();
        uint32_t d0 = sio_read_pin (kPinDat0);
        cmd_half_delay ();
        if (d0 != 0u)
          {
            clk_lo ();
            return true;
          }
      }
    clk_lo ();
    return false;
  }

  /* -------------------------------------------------------------------------
   * PIO0 4-bit Data Transfers (RX and TX)
   * ------------------------------------------------------------------------- */

  void
  pio_init_hw (uint32_t target_hz)
  {
    reset_and_unreset (kResetPio0);

    /* RP2350B: map PIO0 pins 0..31 to GPIO 16..47! */
    reg (kPioGpioBaseReg) = kPioGpioBase;

    /* Load our 9-instruction RX/TX program into PIO0 instruction memory. */
    for (unsigned i = 0u; i < 9u; ++i)
      reg (kPioInstrMem0 + i * 4u) = kPioProg[i];

    /* 2 PIO cycles per SDIO clock -> int_div = ceil(clk_sys / (2 * target_hz)). */
    uint32_t clk = app_cpu_hz ();
    uint32_t div = (clk + (2u * target_hz) - 1u) / (2u * target_hz);
    if (div < 2u)
      div = 2u; /* safety floor: <= 62.5 MHz at 250 MHz clk_sys */
    g_pio_clkdiv = div << 16;
    g_sdio_hz    = clk / (2u * div);

    /* Bypass 2-stage input synchronizer on DAT0..3 so rising-edge sampling
     * sees data cleanly at 25-50 MHz SDIO clocks. */
    reg (kPioSyncBypass) = 0xFu << kPioDat0;
    mb ();
  }

  bool
  pio_rx_block (uint8_t* dst, uint32_t len_bytes)
  {
    /* len_bytes must be a multiple of 4 (64 for CMD6 status, 512 for sector). */
    const uint32_t data_words = len_bytes >> 2;
    const uint32_t total_nib  = (len_bytes + 8u) * 2u; /* data + 8 B CRC16 */

    reg (kPioCtrl) &= ~1u;
    reg (kPioIrq) = 0xFFu;

    /* Configure SM0 for 4-bit RX (FJOIN_RX, autopush 32, shift left). */
    reg (kPioSm0Clkdiv) = g_pio_clkdiv;
    reg (kPioSm0Execctrl)
        = (kPioDat0 << 24) | (5u << 12) | (0u << 7); /* JMP_PIN=DAT0, wrap 0..5 */
    reg (kPioSm0Shift)
        = (1u << 31) | (1u << 16); /* FJOIN_RX | AUTOPUSH (32b, shift left) */
    reg (kPioSm0Pinctrl)
        = (1u << 29)          /* SIDESET_COUNT = 1 */
          | (4u << 26)        /* SET_COUNT = 4 (for pindirs) */
          | (kPioDat0 << 15)  /* IN_BASE = DAT0 */
          | (kPioClk << 10)   /* SIDESET_BASE = CLK */
          | (kPioDat0 << 5);  /* SET_BASE = DAT0 */

    /* Clear FIFOs + restart SM0 + restart clkdiv. */
    reg (kPioCtrl) = (1u << 8) | (1u << 4);

    /* Set CLK as output (low) and DAT0..3 as inputs via forced PIO instructions.
     * Note: first set CLK pindir=1 using temporary SET_BASE=CLK, SET_COUNT=1. */
    reg (kPioSm0Pinctrl) = (1u << 29) | (1u << 26) | (kPioClk << 10)
                           | (kPioClk << 5);
    reg (kPioSm0Instr) = 0xE081u; /* set pindirs, 1 side 0 (CLK out) */
    reg (kPioSm0Instr) = 0xE000u; /* set pins, 0    side 0 (CLK low) */

    /* Now set DAT0..3 as inputs (pindirs = 0) and restore RX pinctrl. */
    reg (kPioSm0Pinctrl) = (1u << 29) | (4u << 26) | (kPioDat0 << 15)
                           | (kPioClk << 10) | (kPioDat0 << 5);
    reg (kPioSm0Instr) = 0xE080u; /* set pindirs, 0 side 0 (DAT0..3 in) */

    /* Load X = total_nib - 1 via TXF0 -> pull -> out x, 32 (temporarily disable FJOIN_RX). */
    reg (kPioSm0Shift) = (1u << 16); /* normal 4+4 FIFOs for preload */
    reg (kPioTxf0)     = total_nib - 1u;
    reg (kPioSm0Instr) = 0x80A0u; /* pull block side 0 */
    reg (kPioSm0Instr) = 0x6020u; /* out x, 32  side 0 */
    reg (kPioSm0Shift) = (1u << 31) | (1u << 16); /* FJOIN_RX | AUTOPUSH */
    reg (kPioSm0Instr) = kProgRxEntry;            /* jmp 0 */

    pins_to_pio ();
    reg (kPioCtrl) = 1u; /* enable SM0! */

    uint32_t t0   = app_cycles ();
    uint32_t tlim = app_cpu_hz () / 4u; /* 250 ms safety timeout */

    for (uint32_t i = 0u; i < data_words; ++i)
      {
        while (reg (kPioFstat) & kFstatRxEmpty0)
          {
            if ((app_cycles () - t0) >= tlim)
              {
                reg (kPioCtrl) &= ~1u;
                return false;
              }
          }
        uint32_t w = __builtin_bswap32 (reg (kPioRxf0));
        std::memcpy (dst + i * 4u, &w, 4u);
      }

    /* Read 2 interleaved CRC16 words (16 nibbles = 64 bits). */
    uint32_t crc_hi = 0u, crc_lo = 0u;
    for (unsigned c = 0u; c < 2u; ++c)
      {
        while (reg (kPioFstat) & kFstatRxEmpty0)
          {
            if ((app_cycles () - t0) >= tlim)
              {
                reg (kPioCtrl) &= ~1u;
                return false;
              }
          }
        if (c == 0u)
          crc_hi = reg (kPioRxf0);
        else
          crc_lo = reg (kPioRxf0);
      }

    /* Wait for stop bit + IRQ0 stall. */
    while ((reg (kPioIrq) & 1u) == 0u)
      {
        if ((app_cycles () - t0) >= tlim)
          {
            reg (kPioCtrl) &= ~1u;
            return false;
          }
      }
    reg (kPioCtrl) &= ~1u;

    uint64_t got_crc = (static_cast<uint64_t> (crc_hi) << 32) | crc_lo;
    uint64_t exp_crc = crc16_4bit_block (dst, len_bytes);
    return got_crc == exp_crc;
  }

  bool
  pio_tx_block (const uint8_t* src)
  {
    /* Compute bitsliced 4-lane CRC16 BEFORE starting PIO so TX FIFO never stalls! */
    uint64_t crc    = crc16_4bit_block (src, 512u);
    uint32_t crc_hi = static_cast<uint32_t> (crc >> 32);
    uint32_t crc_lo = static_cast<uint32_t> (crc);

    /* Exact nibble count: 7 idle (0xF) + 1 start (0x0) + 1024 data + 16 CRC + 1 stop (0xF) = 1049. */
    constexpr uint32_t kTxNibbles = 1049u;

    reg (kPioCtrl) &= ~1u;
    reg (kPioIrq) = 0xFFu;

    reg (kPioSm0Clkdiv)   = g_pio_clkdiv;
    reg (kPioSm0Execctrl) = (8u << 12) | (6u << 7);
    reg (kPioSm0Shift)    = (1u << 17); /* normal FIFOs for X preload */

    /* Ensure CLK out (low) and DAT0..3 out (all high = 0xF) before enabling PIO. */
    reg (kPioSm0Pinctrl)
        = (1u << 29) | (1u << 26) | (kPioClk << 10) | (kPioClk << 5);
    reg (kPioSm0Instr) = 0xE081u; /* CLK pindir = 1 */
    reg (kPioSm0Instr) = 0xE000u; /* CLK = 0 */

    reg (kPioSm0Pinctrl)
        = (1u << 29) | (4u << 26) | (4u << 20) | (kPioClk << 10)
          | (kPioDat0 << 5) | kPioDat0;
    reg (kPioSm0Instr) = 0xE00Fu; /* DAT0..3 = 0xF (idle high) */
    reg (kPioSm0Instr) = 0xE08Fu; /* DAT0..3 pindirs = 0xF (output) */

    reg (kPioCtrl)     = (1u << 8) | (1u << 4);
    reg (kPioTxf0)     = kTxNibbles - 1u;
    reg (kPioSm0Instr) = 0x80A0u; /* pull block */
    reg (kPioSm0Instr) = 0x6020u; /* out x, 32 */

    /* Now join TX FIFO (8 words deep) + autopull 32 + shift left! */
    reg (kPioSm0Shift) = (1u << 30) | (1u << 17);
    reg (kPioSm0Instr) = kProgTxEntry; /* jmp 6 */

    /* Pre-fill first 4 words into TX FIFO before enabling SM0. */
    uint32_t w0, w1, w2;
    std::memcpy (&w0, src + 0u, 4u);
    std::memcpy (&w1, src + 4u, 4u);
    std::memcpy (&w2, src + 8u, 4u);
    reg (kPioTxf0) = 0xFFFFFFF0u; /* 7 idle high + 1 start bit (0) */
    reg (kPioTxf0) = __builtin_bswap32 (w0);
    reg (kPioTxf0) = __builtin_bswap32 (w1);
    reg (kPioTxf0) = __builtin_bswap32 (w2);

    pins_to_pio ();
    reg (kPioCtrl) = 1u; /* GO! */

    for (uint32_t i = 3u; i < 128u; ++i)
      {
        uint32_t w;
        std::memcpy (&w, src + i * 4u, 4u);
        w = __builtin_bswap32 (w);
        while (reg (kPioFstat) & kFstatTxFull0)
          {
          }
        reg (kPioTxf0) = w;
      }

    /* Push 2 CRC16 words + 1 stop-bit word (top nibble 0xF). */
    while (reg (kPioFstat) & kFstatTxFull0)
      {
      }
    reg (kPioTxf0) = crc_hi;
    while (reg (kPioFstat) & kFstatTxFull0)
      {
      }
    reg (kPioTxf0) = crc_lo;
    while (reg (kPioFstat) & kFstatTxFull0)
      {
      }
    reg (kPioTxf0) = 0xFFFFFFFFu;

    /* Wait for IRQ0 (exact end of stop bit!). */
    uint32_t t0   = app_cycles ();
    uint32_t tlim = app_cpu_hz () / 4u;
    while ((reg (kPioIrq) & 1u) == 0u)
      {
        if ((app_cycles () - t0) >= tlim)
          {
            reg (kPioCtrl) &= ~1u;
            pins_to_sio ();
            return false;
          }
      }
    reg (kPioCtrl) &= ~1u;

    /* Immediately switch DAT0..3 back to input and read 5-bit CRC status token
     * on DAT0: 2 turnaround clocks, then start(0), 3-bit status ("010" = OK),
     * end(1), followed by busy (DAT0 == 0 until programming finishes). */
    pins_to_sio ();

    /* Wait up to 16 clocks for CRC status start bit (DAT0 == 0). */
    bool got_tok = false;
    for (unsigned i = 0u; i < 16u; ++i)
      {
        clk_lo ();
        cmd_half_delay ();
        clk_hi ();
        uint32_t d0 = sio_read_pin (kPinDat0);
        cmd_half_delay ();
        if (d0 == 0u)
          {
            got_tok = true;
            break;
          }
      }
    if (!got_tok)
      {
        clk_lo ();
        return false;
      }

    uint32_t status = 0u;
    for (unsigned i = 0u; i < 4u; ++i) /* 3 status bits + 1 end bit */
      {
        clk_lo ();
        cmd_half_delay ();
        clk_hi ();
        status = (status << 1) | sio_read_pin (kPinDat0);
        cmd_half_delay ();
      }
    clk_lo ();

    /* Expected: status[3:1] == 0b010 (CRC accepted), status[0] == 1 (end bit) -> 0x5. */
    if (((status >> 1) & 0x7u) != 0x2u)
      {
        sdio_wait_dat0_ready (500u);
        return false;
      }

    return sdio_wait_dat0_ready (500u);
  }

  /* -------------------------------------------------------------------------
   * Block read / write helpers & tlb_backend_t adapter
   * ------------------------------------------------------------------------- */

  uint32_t
  le32 (const uint8_t* p)
  {
    return static_cast<uint32_t> (p[0]) | (static_cast<uint32_t> (p[1]) << 8)
           | (static_cast<uint32_t> (p[2]) << 16)
           | (static_cast<uint32_t> (p[3]) << 24);
  }

  int
  sd_be_read (void* vctx, uint32_t offset, void* dst, uint32_t size)
  {
    const tlb_sd_be_ctx_t* ctx = static_cast<const tlb_sd_be_ctx_t*> (vctx);
    if (!ctx || (offset & 511u) != 0u || (size & 511u) != 0u
        || offset + size > ctx->size_bytes)
      return TLB_E_INVAL;
    uint32_t lba    = ctx->base_lba + (offset >> 9);
    uint32_t blocks = size >> 9;
    int      rc     = tlb_sd_read_sectors (lba, blocks, dst);
    if (rc != 0)
      {
        g_sd_stats.errors++;
        return TLB_E_IO;
      }
    g_sd_stats.read_pages++;
    return TLB_OK;
  }

  int
  sd_be_write (void* vctx, uint32_t offset, const void* src, uint32_t size)
  {
    const tlb_sd_be_ctx_t* ctx = static_cast<const tlb_sd_be_ctx_t*> (vctx);
    if (!ctx || (offset & 511u) != 0u || (size & 511u) != 0u
        || offset + size > ctx->size_bytes)
      return TLB_E_INVAL;
    uint32_t lba    = ctx->base_lba + (offset >> 9);
    uint32_t blocks = size >> 9;
    int      rc     = tlb_sd_write_sectors (lba, blocks, src);
    if (rc != 0)
      {
        g_sd_stats.errors++;
        return TLB_E_IO;
      }
    g_sd_stats.write_pages++;
    return TLB_OK;
  }
} // namespace

extern "C"
{
  static int
  sd_read_raw (uint32_t lba, uint32_t count, void* dst)
  {
    if (!dst || count == 0u)
      return -1;
    sd_led_begin ();

    uint8_t* p    = static_cast<uint8_t*> (dst);
    uint32_t addr = g_sdhc ? lba : (lba << 9);
    uint32_t r1   = 0u;
    bool     ok   = false;

    for (unsigned attempt = 0u; attempt < 2u && !ok; ++attempt)
      {
        uint8_t cmd = (count == 1u) ? 17u : 18u;
        /* Pass trailing_clocks=0 so PIO grabs CLK+DAT right after R1! */
        if (!sdio_cmd_r1 (cmd, addr, &r1, 0u))
          {
            sio_clock_dummy (16u);
            continue;
          }

        ok = true;
        for (uint32_t i = 0u; i < count; ++i)
          {
            if (!pio_rx_block (p + i * 512u, 512u))
              {
                ok = false;
                break;
              }
          }

        pins_to_sio ();
        if (count > 1u)
          {
            (void)sdio_cmd_r1 (12u, 0u, &r1, 8u); /* CMD12 STOP_TRANSMISSION */
            (void)sdio_wait_dat0_ready (200u);
          }
        else
          {
            sio_clock_dummy (8u);
          }
      }

    sd_led_idle ();
    return ok ? 0 : -2;
  }

  static int
  sd_write_raw (uint32_t lba, uint32_t count, const void* src)
  {
    if (!src || count == 0u)
      return -1;
    sd_led_begin ();

    const uint8_t* p    = static_cast<const uint8_t*> (src);
    uint32_t       addr = g_sdhc ? lba : (lba << 9);
    uint32_t       r1   = 0u;
    bool           ok   = false;

    for (unsigned attempt = 0u; attempt < 2u && !ok; ++attempt)
      {
        if (count > 1u)
          {
            /* Pre-erase hint ACMD23 speeds up multi-block NAND writes! */
            if (sdio_cmd_r1 (55u, g_rca, &r1, 8u))
              (void)sdio_cmd_r1 (23u, count, &r1, 8u);
          }
        uint8_t cmd = (count == 1u) ? 24u : 25u;
        if (!sdio_cmd_r1 (cmd, addr, &r1, 8u))
          {
            sio_clock_dummy (16u);
            continue;
          }

        ok = true;
        for (uint32_t i = 0u; i < count; ++i)
          {
            if (!pio_tx_block (p + i * 512u))
              {
                ok = false;
                break;
              }
          }

        if (count > 1u)
          {
            (void)sdio_cmd_r1 (12u, 0u, &r1, 8u); /* CMD12 STOP_TRANSMISSION */
            if (!sdio_wait_dat0_ready (500u))
              ok = false;
          }
        else
          {
            sio_clock_dummy (8u);
          }
      }

    sd_led_idle ();
    return ok ? 0 : -2;
  }

  /* The card has a lock of its own (SIO spinlock 30, interrupts masked):
   * a file transfer does not hold tlb_port_lock (), so the other core's
   * page-table hits and misses go on meanwhile. Order: tlb_port_lock ()
   * first (swap transfers run inside it), then this one; file code takes
   * only this one. The buffer must not be in the window: a fault in here
   * would wait for the card for ever. */
  /* With the card's lock: after an app faulted in a transfer the card may be
   * in the middle of a command; it starts again from its reset. */
  static void
  sd_reset_if_asked (void)
  {
    if (tlb_sd_reset_req == 0u)
      return;
    tlb_sd_reset_req = 0u;
    tlb_sd_info_t i;
    (void)tlb_sd_init (&i, 0u);
  }

  int
  tlb_sd_read_sectors (uint32_t lba, uint32_t count, void* dst)
  {
    const uint32_t s = tlb_port_sd_lock ();
    sd_reset_if_asked ();
    const int      r = sd_read_raw (lba, count, dst);
    tlb_port_sd_unlock (s);
    return r;
  }

  int
  tlb_sd_write_sectors (uint32_t lba, uint32_t count, const void* src)
  {
    const uint32_t s = tlb_port_sd_lock ();
    sd_reset_if_asked ();
    const int      r = sd_write_raw (lba, count, src);
    tlb_port_sd_unlock (s);
    return r;
  }

  int
  tlb_sd_init (tlb_sd_info_t* out, uint32_t max_swap_bytes)
  {
    if (!out)
      return -1;
    std::memset (out, 0, sizeof (*out));
    std::memset (&g_sd_stats, 0, sizeof (g_sd_stats));
    g_sdhc     = false;
    g_rca      = 0u;
    g_fast_cmd = false;

    unreset_block (kResetIoBank0 | kResetPadsBank0);

    const uint32_t clk_pad = kPadIe | kPadDrive12 | kPadSlewFast;
    const uint32_t dat_pad = kPadIe | kPadDrive8mA | kPadPue | kPadSchmitt
                             | kPadSlewFast;
    gpio_config (kPinClk, kFuncSio, clk_pad);
    gpio_config (kPinCmd, kFuncSio, dat_pad);
    gpio_config (kPinDat0, kFuncSio, dat_pad);
    gpio_config (kPinDat1, kFuncSio, dat_pad);
    gpio_config (kPinDat2, kFuncSio, dat_pad);
    gpio_config (kPinDat3, kFuncSio, dat_pad);

    /* Ensure DAT3 is high (SDIO mode, NOT SPI!) during power-up clocks. */
    clk_lo ();
    sio_write (kSioGpioOeSet, kPinClk);
    cmd_out_dis ();
    reg (kSioGpioOeClr + 4u) = 0xFu << (kPinDat0 - 32u);

    /* 80+ power-up clocks at ~400 kHz with CMD=1, DAT0..3=1. */
    delay_us (1000u);
    sio_clock_dummy (88u);

    /* CMD0: GO_IDLE_STATE (no response). */
    sdio_send_cmd_raw (0u, 0u);
    sio_clock_dummy (16u);

    /* CMD8: SEND_IF_COND (0x1AA, R7). */
    uint32_t r7 = 0u;
    if (!sdio_cmd_r1 (8u, 0x000001AAu, &r7, 8u) || (r7 & 0xFFFu) != 0x1AAu)
      return -21;

    /* ACMD41: SD_SEND_OP_COND (HCS=1, 3.2-3.4V) until card ready (bit 31). */
    uint32_t ocr  = 0u;
    uint32_t t0   = app_cycles ();
    uint32_t tlim = static_cast<uint32_t> (
        (static_cast<uint64_t> (app_cpu_hz ()) * 1500u) / 1000u);
    bool ready = false;
    while ((app_cycles () - t0) < tlim)
      {
        uint32_t r1 = 0u;
        if (!sdio_cmd_r1 (55u, 0u, &r1, 8u))
          {
            delay_us (2000u);
            continue;
          }
        if (sdio_cmd_r1 (41u, 0x40FF8000u, &ocr, 8u)
            && (ocr & 0x80000000u) != 0u)
          {
            ready = true;
            break;
          }
        delay_us (2000u);
      }
    if (!ready)
      return -22;
    g_sdhc       = (ocr & 0x40000000u) != 0u;
    out->is_sdhc = g_sdhc ? 1u : 0u;

    /* CMD2: ALL_SEND_CID (R2 = 136 bits). */
    uint32_t r2[4] = { 0 };
    sdio_send_cmd_raw (2u, 0u);
    if (!sdio_recv_resp (r2, 136u, 8u))
      return -23;

    /* CMD3: SEND_RELATIVE_ADDR (R6 -> RCA in bits [31:16]). */
    uint32_t r6 = 0u;
    if (!sdio_cmd_r1 (3u, 0u, &r6, 8u))
      return -24;
    g_rca = r6 & 0xFFFF0000u;

    /* CMD9: SEND_CSD (R2 = 136 bits) -> extract total sectors (CSD v2). */
    uint32_t csd[4] = { 0 };
    sdio_send_cmd_raw (9u, g_rca);
    if (sdio_recv_resp (csd, 136u, 8u))
      {
        if ((csd[0] >> 30) == 1u)
          {
            uint32_t c_size = ((csd[1] & 0x3Fu) << 16) | (csd[2] >> 16);
            out->total_sectors = (c_size + 1u) * 1024u;
          }
      }

    /* CMD7: SELECT_CARD (R1b). */
    uint32_t r1 = 0u;
    if (!sdio_cmd_r1 (7u, g_rca, &r1, 8u))
      return -25;
    (void)sdio_wait_dat0_ready (200u);

    /* ACMD42(0): disconnect internal DAT3 50k pull-up. */
    if (sdio_cmd_r1 (55u, g_rca, &r1, 8u))
      (void)sdio_cmd_r1 (42u, 0u, &r1, 8u);

    /* ACMD6(2): switch card to 4-BIT SDIO DATA BUS! */
    if (!sdio_cmd_r1 (55u, g_rca, &r1, 8u)
        || !sdio_cmd_r1 (6u, 2u, &r1, 8u))
      return -26;

    /* Set block length = 512 (harmless on SDHC, required on SDSC). */
    (void)sdio_cmd_r1 (16u, 512u, &r1, 8u);

    /* Bring up PIO0 first at 25 MHz Default Speed for optional CMD6 HS switch. */
    g_fast_cmd = true;
    uint32_t target_hz = static_cast<uint32_t> (SD_SPI_MHZ) * 1000000u;
    pio_init_hw (25000000u);

    /* If user asked for > 25 MHz, request High-Speed mode via CMD6 (50 MHz). */
    if (target_hz > 25000000u)
      {
        uint8_t sw_status[64] __attribute__ ((aligned (4)));
        if (sdio_cmd_r1 (6u, 0x80FFFFF1u, &r1, 0u)
            && pio_rx_block (sw_status, 64u))
          {
            pins_to_sio ();
            sio_clock_dummy (16u);
            if ((sw_status[16] & 0x0Fu) == 1u)
              pio_init_hw (target_hz); /* High-Speed accepted! */
          }
        else
          {
            pins_to_sio ();
            sio_clock_dummy (16u);
            /* Still allow requested clock if card rejected CMD6 or retry DS */
            pio_init_hw (target_hz);
          }
      }

    out->spi_hz = g_sdio_hz;

    /* Read MBR sector 0 via 4-bit PIO SDIO and locate Partition 2 (0x82)! */
    uint8_t mbr[512] __attribute__ ((aligned (4)));
    /* Not tlb_sd_read_sectors (): a restart (sd_reset_if_asked ()) comes here
     * with the card's lock, and the lock cannot be taken twice. */
    if (sd_read_raw (0u, 1u, mbr) != 0)
      return -27;

    if (max_swap_bytes == 0u || max_swap_bytes > (1024u << 20))
      max_swap_bytes = (1024u << 20);

    if (mbr[510] == 0x55u && mbr[511] == 0xAAu)
      {
        for (unsigned i = 0u; i < 4u; ++i)
          {
            const uint8_t* e     = &mbr[446u + i * 16u];
            uint8_t        ptype = e[4];
            uint32_t       lba   = le32 (e + 8);
            uint32_t       secs  = le32 (e + 12);
            if (ptype == 0x82u && secs >= 32768u)
              {
                out->part_type    = ptype;
                out->swap_lba     = lba;
                out->swap_sectors = secs;
                uint64_t bytes    = static_cast<uint64_t> (secs) * 512ull;
                if (bytes > max_swap_bytes)
                  bytes = max_swap_bytes;
                out->swap_bytes = static_cast<uint32_t> (bytes & ~4095ull);
                out->ready      = 1u;
                break;
              }
          }
      }
    sd_led_idle ();
    return out->ready ? 0 : -28;
  }

  int
  tlb_sd_clean_swap (const tlb_sd_info_t* info)
  {
    if (!info || !info->ready || info->swap_bytes < (128u << 10))
      return -1;
    static const uint8_t zero4k[4096] __attribute__ ((aligned (4))) = { 0 };
    for (uint32_t p = 0u; p < 16u; ++p)
      if (tlb_sd_write_sectors (info->swap_lba + p * 8u, 8u, zero4k) != 0)
        return -2;
    uint32_t tail_lba
        = info->swap_lba + ((info->swap_bytes - (64u << 10)) >> 9);
    for (uint32_t p = 0u; p < 16u; ++p)
      if (tlb_sd_write_sectors (tail_lba + p * 8u, 8u, zero4k) != 0)
        return -3;
    sd_led_idle ();
    return 0;
  }

  void
  tlb_sd_stats_get (tlb_sd_stats_t* out)
  {
    if (out)
      *out = g_sd_stats;
  }

  void
  tlb_sd_stats_reset (void)
  {
    std::memset (&g_sd_stats, 0, sizeof (g_sd_stats));
  }

  int
  tlb_backend_sdcard_init (tlb_backend_t* be, tlb_sd_be_ctx_t* ctx,
                           uint32_t base_lba, uint32_t size_bytes,
                           uint32_t flags)
  {
    if (!be || !ctx || size_bytes == 0u || (size_bytes & 4095u) != 0u)
      return TLB_E_INVAL;
    ctx->base_lba   = base_lba;
    ctx->size_bytes = size_bytes;
    be->read_page   = sd_be_read;
    be->write_page  = sd_be_write;
    be->ctx         = ctx;
    be->size        = size_bytes;
    be->flags       = flags;
    return TLB_OK;
  }
}
