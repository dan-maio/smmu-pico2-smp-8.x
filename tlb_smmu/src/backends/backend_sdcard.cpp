/*
 * backend_sdcard.cpp - Bare-metal RP2350B SPI1 (PL022) microSD SDHC/SDXC
 *                      backend for tlb_smmu (Waveshare RP2350-PiZero).
 *
 * Features:
 *   - 25 MHz SPI1 pipelined multi-block CMD18/CMD25 transfers (8 x 512 B = 4 KB)
 *   - MBR Partition 2 (type 0x82) auto-discovery up to 1,024 MiB (1 GB swap)
 *   - Rapid ~20 Hz board LED (GPIO25) activity blink on SD I/O
 *   - tlb_sd_clean_swap() to zero first + last 64 KB on app startup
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
#define SD_SPI_MHZ 12
#endif

/* The card starts at this speed. A higher SD_SPI_MHZ is used only if the
 * card passes sd_fast_works () at the first start. */
#define SD_SPI_SAFE_MHZ 12

namespace
{
  using rp2350::reg;

  /* Standard Raspberry Pi Pico 2 (RP2350A) external microSD adapter:
   * SPI0 MISO=GPIO16, CS=GPIO17, SCK=GPIO18, MOSI=GPIO19. */
  constexpr uint32_t kPinMiso  = 16u;
  constexpr uint32_t kPinCs    = 17u;
  constexpr uint32_t kPinSck   = 18u;
  constexpr uint32_t kPinMosi  = 19u;

  constexpr uint32_t kSpi1Base       = 0x40080000u; /* SPI0 on standard Pico 2 */
  constexpr uint32_t kResetIoBank0   = 1u << 6;
  constexpr uint32_t kResetPadsBank0 = 1u << 9;
  constexpr uint32_t kResetSpi1      = 1u << 18; /* SPI0 reset */

  constexpr uint32_t kSspCr0  = 0x00u;
  constexpr uint32_t kSspCr1  = 0x04u;
  constexpr uint32_t kSspDr   = 0x08u;
  constexpr uint32_t kSspSr   = 0x0Cu;
  constexpr uint32_t kSspCpsr = 0x10u;

  constexpr uint32_t kSrTnf = 1u << 1;
  constexpr uint32_t kSrRne = 1u << 2;
  constexpr uint32_t kSrBsy = 1u << 4;

  constexpr uint32_t kFuncSpi      = 1u;
  constexpr uint32_t kFuncSio      = 5u;
  constexpr uint32_t kPadIso       = 1u << 8;
  constexpr uint32_t kPadIe        = 1u << 6;
  constexpr uint32_t kPadDrive8mA  = 2u << 4;
  constexpr uint32_t kPadPue       = 1u << 3;
  constexpr uint32_t kPadPde       = 1u << 2;
  constexpr uint32_t kPadSchmitt   = 1u << 1;
  constexpr uint32_t kPadSlewFast  = 1u << 0;

  bool           g_sdhc         = false;
  enum : uint8_t { FAST_UNKNOWN, FAST_OK, FAST_NO };
  uint8_t        g_fast         = FAST_UNKNOWN; /* does SD_SPI_MHZ work? */
  bool           g_led_phase    = true;
  uint32_t       g_led_last_cyc = 0u;
  tlb_sd_stats_t g_sd_stats     = { 0u, 0u, 0u };

  /* Flash the board LED (GPIO25 on Pico 2 and WeAct RP2350B) strictly during
   * active SD-card transfers (~20 Hz flicker on sustained bursts, immediate
   * flash on single ops, ALWAYS OFF when idle!). */
  void
  sd_led_begin (void)
  {
    uint32_t now    = app_cycles ();
    uint32_t period = app_cpu_hz () / 40u; /* 25 ms half-period -> ~20 Hz */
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

  inline void
  sio_set_bit (uint32_t base_reg, uint32_t pin)
  {
    reg (base_reg + ((pin >= 32u) ? 4u : 0u)) = 1u << (pin & 31u);
  }

  inline void cs_high (void) { sio_set_bit (rp2350::SIO_GPIO_OUT_SET, kPinCs); }
  inline void cs_low (void)  { sio_set_bit (rp2350::SIO_GPIO_OUT_CLR, kPinCs); }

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
  gpio_config (uint32_t pin, uint32_t func, uint32_t pad_flags)
  {
    volatile uint32_t& pad = reg (rp2350::PADS_BANK0_BASE + 0x04u + pin * 4u);
    pad = (pad & ~(kPadIso | kPadPue | kPadPde | (3u << 4) | kPadSlewFast))
          | pad_flags;
    volatile uint32_t& ctrl = reg (rp2350::IO_BANK0_BASE + pin * 8u + 4u);
    ctrl = (ctrl & ~0x1Fu) | func;
  }

  uint32_t
  spi1_set_baud (uint32_t target_hz)
  {
    uint32_t clk      = app_cpu_hz ();
    uint32_t prescale = 2u;
    uint32_t postdiv  = 1u;
    for (prescale = 2u; prescale <= 254u; prescale += 2u)
      {
        uint32_t need
            = (clk + target_hz * prescale - 1u) / (target_hz * prescale);
        if (need <= 256u)
          {
            postdiv = need < 1u ? 1u : need;
            break;
          }
      }
    if (prescale > 254u)
      {
        prescale = 254u;
        postdiv  = 256u;
      }
    while (reg (kSpi1Base + kSspSr) & kSrBsy)
      {
      }
    reg (kSpi1Base + kSspCr1)  = 0u;
    reg (kSpi1Base + kSspCpsr) = prescale;
    reg (kSpi1Base + kSspCr0)  = ((postdiv - 1u) << 8) | 0x07u;
    reg (kSpi1Base + kSspCr1)  = 1u << 1;
    while (reg (kSpi1Base + kSspSr) & kSrRne)
      {
        uint32_t sink = reg (kSpi1Base + kSspDr);
        (void)sink;
      }
    return clk / (prescale * postdiv);
  }

  inline uint8_t
  spi_xfer (uint8_t b)
  {
    while ((reg (kSpi1Base + kSspSr) & kSrTnf) == 0u)
      {
      }
    reg (kSpi1Base + kSspDr) = b;
    while ((reg (kSpi1Base + kSspSr) & kSrRne) == 0u)
      {
      }
    return static_cast<uint8_t> (reg (kSpi1Base + kSspDr));
  }

  void
  spi_read_block (uint8_t* dst, uint32_t len)
  {
    uint32_t tx_left = len, rx_left = len;
    while (rx_left != 0u)
      {
        uint32_t sr = reg (kSpi1Base + kSspSr);
        if (tx_left != 0u && (sr & kSrTnf) && (tx_left + 4u >= rx_left))
          {
            reg (kSpi1Base + kSspDr) = 0xFFu;
            tx_left--;
          }
        if (sr & kSrRne)
          {
            *dst++ = static_cast<uint8_t> (reg (kSpi1Base + kSspDr));
            rx_left--;
          }
      }
  }

  void
  spi_write_block (const uint8_t* src, uint32_t len)
  {
    uint32_t tx_left = len, rx_left = len;
    while (rx_left != 0u)
      {
        uint32_t sr = reg (kSpi1Base + kSspSr);
        if (tx_left != 0u && (sr & kSrTnf) && (tx_left + 4u >= rx_left))
          {
            reg (kSpi1Base + kSspDr) = *src++;
            tx_left--;
          }
        if (sr & kSrRne)
          {
            uint32_t sink = reg (kSpi1Base + kSspDr);
            (void)sink;
            rx_left--;
          }
      }
  }

  bool
  sd_wait_ready (uint32_t timeout_ms)
  {
    uint32_t start = app_cycles ();
    uint32_t limit = static_cast<uint32_t> (
        (static_cast<uint64_t> (app_cpu_hz ()) * timeout_ms) / 1000u);
    do
      {
        if (spi_xfer (0xFFu) == 0xFFu)
          return true;
      }
    while ((app_cycles () - start) < limit);
    return false;
  }

  void
  sd_deselect (void)
  {
    cs_high ();
    (void)spi_xfer (0xFFu);
  }

  bool
  sd_select (void)
  {
    cs_low ();
    (void)spi_xfer (0xFFu);
    if (sd_wait_ready (500u))
      return true;
    sd_deselect ();
    return false;
  }

  uint8_t
  sd_send_cmd (uint8_t cmd, uint32_t arg, uint8_t crc)
  {
    if (cmd != 0u && cmd != 12u)
      {
        if (!sd_wait_ready (500u))
          return 0xFFu;
      }
    spi_xfer (static_cast<uint8_t> (0x40u | cmd));
    spi_xfer (static_cast<uint8_t> (arg >> 24));
    spi_xfer (static_cast<uint8_t> (arg >> 16));
    spi_xfer (static_cast<uint8_t> (arg >> 8));
    spi_xfer (static_cast<uint8_t> (arg));
    spi_xfer (crc);
    if (cmd == 12u)
      (void)spi_xfer (0xFFu);
    for (unsigned i = 0u; i < 16u; ++i)
      {
        uint8_t r = spi_xfer (0xFFu);
        if ((r & 0x80u) == 0u)
          return r;
      }
    return 0xFFu;
  }

  bool
  sd_recv_data_packet (uint8_t* dst, uint32_t len)
  {
    uint32_t start = app_cycles ();
    uint32_t limit = static_cast<uint32_t> (
        (static_cast<uint64_t> (app_cpu_hz ()) * 250u) / 1000u);
    uint8_t tok;
    do
      {
        tok = spi_xfer (0xFFu);
        if (tok != 0xFFu)
          break;
      }
    while ((app_cycles () - start) < limit);
    if (tok != 0xFEu)
      return false;
    spi_read_block (dst, len);
    (void)spi_xfer (0xFFu);
    (void)spi_xfer (0xFFu);
    return true;
  }

  bool
  sd_send_data_packet (const uint8_t* src, uint8_t token)
  {
    if (!sd_wait_ready (500u))
      return false;
    spi_xfer (token);
    if (token == 0xFDu)
      return true;
    spi_write_block (src, 512u);
    spi_xfer (0xFFu);
    spi_xfer (0xFFu);
    return (spi_xfer (0xFFu) & 0x1Fu) == 0x05u;
  }

  inline uint32_t
  le32 (const uint8_t* p)
  {
    return static_cast<uint32_t> (p[0]) | (static_cast<uint32_t> (p[1]) << 8)
           | (static_cast<uint32_t> (p[2]) << 16)
           | (static_cast<uint32_t> (p[3]) << 24);
  }

  int
  sd_be_read (void* ctx, uint32_t offset, void* dst, uint32_t size)
  {
    const tlb_sd_be_ctx_t* c = static_cast<const tlb_sd_be_ctx_t*> (ctx);
    if (!c || (offset & 511u) || (size & 511u) || offset > c->size_bytes
        || size > c->size_bytes - offset)
      return TLB_E_INVAL;
    uint32_t lba = c->base_lba + (offset >> 9);
    uint32_t cnt = size >> 9;
    int      r   = tlb_sd_read_sectors (lba, cnt, dst);
    if (r != 0)
      r = tlb_sd_read_sectors (lba, cnt, dst);
    if (r != 0)
      {
        g_sd_stats.errors++;
        return TLB_E_IO;
      }
    g_sd_stats.read_pages++;
    return TLB_OK;
  }

  int
  sd_be_write (void* ctx, uint32_t offset, const void* src, uint32_t size)
  {
    const tlb_sd_be_ctx_t* c = static_cast<const tlb_sd_be_ctx_t*> (ctx);
    if (!c || (offset & 511u) || (size & 511u) || offset > c->size_bytes
        || size > c->size_bytes - offset)
      return TLB_E_INVAL;
    uint32_t lba = c->base_lba + (offset >> 9);
    uint32_t cnt = size >> 9;
    int      r   = tlb_sd_write_sectors (lba, cnt, src);
    if (r != 0)
      r = tlb_sd_write_sectors (lba, cnt, src);
    if (r != 0)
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
    if (count == 0u || !dst)
      return -1;
    sd_led_begin ();
    uint32_t addr = g_sdhc ? lba : (lba << 9);
    uint8_t* p    = static_cast<uint8_t*> (dst);
    if (!sd_select ())
      {
        sd_led_idle ();
        return -2;
      }

    bool ok = true;
    if (count == 1u)
      {
        if (sd_send_cmd (17u, addr, 0xFFu) != 0u
            || !sd_recv_data_packet (p, 512u))
          ok = false;
      }
    else
      {
        if (sd_send_cmd (18u, addr, 0xFFu) != 0u)
          ok = false;
        else
          {
            for (uint32_t i = 0u; i < count; ++i)
              {
                if (!sd_recv_data_packet (p + i * 512u, 512u))
                  {
                    ok = false;
                    break;
                  }
              }
            (void)sd_send_cmd (12u, 0u, 0xFFu);
            (void)sd_wait_ready (200u);
          }
      }
    sd_deselect ();
    sd_led_idle ();
    return ok ? 0 : -3;
  }

  static int
  sd_write_raw (uint32_t lba, uint32_t count, const void* src)
  {
    if (count == 0u || !src)
      return -1;
    sd_led_begin ();
    uint32_t       addr = g_sdhc ? lba : (lba << 9);
    const uint8_t* p    = static_cast<const uint8_t*> (src);
    if (!sd_select ())
      {
        sd_led_idle ();
        return -2;
      }

    bool ok = true;
    if (count == 1u)
      {
        if (sd_send_cmd (24u, addr, 0xFFu) != 0u
            || !sd_send_data_packet (p, 0xFEu) || !sd_wait_ready (500u))
          ok = false;
      }
    else
      {
        if (sd_send_cmd (25u, addr, 0xFFu) != 0u)
          ok = false;
        else
          {
            for (uint32_t i = 0u; i < count; ++i)
              {
                if (!sd_send_data_packet (p + i * 512u, 0xFCu))
                  {
                    ok = false;
                    break;
                  }
              }
            if (!sd_send_data_packet (nullptr, 0xFDu))
              ok = false;
            (void)spi_xfer (0xFFu);
            if (!sd_wait_ready (500u))
              ok = false;
          }
      }
    sd_deselect ();
    sd_led_idle ();
    return ok ? 0 : -3;
  }

  /* Does the card work at SD_SPI_MHZ? A pattern is written at that speed and
   * read back at the safe one, then 64 KB are read at that speed: each byte
   * must be right. lba: two sectors that may be written (the start of the
   * swap, before its first use), or else only read. At the first start only. */
  __attribute__ ((noinline)) static bool /* its 2 KB not in the stack of each restart */
  sd_fast_works (uint32_t lba, bool may_write)
  {
    constexpr uint32_t fast = static_cast<uint32_t> (SD_SPI_MHZ) * 1000000u;
    constexpr uint32_t safe = static_cast<uint32_t> (SD_SPI_SAFE_MHZ) * 1000000u;
    uint8_t want[1024], got[1024];
    if (may_write)
      {
        uint32_t x = 0x2545F491u;
        for (uint32_t i = 0u; i < sizeof (want); ++i)
          {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            want[i] = (i & 64u) ? ((i & 1u) ? 0xAAu : 0x55u)
                                : static_cast<uint8_t> (x);
          }
        (void)spi1_set_baud (fast);
        if (sd_write_raw (lba, 2u, want) != 0)
          return false;
        (void)spi1_set_baud (safe);
        if (sd_read_raw (lba, 2u, got) != 0
            || std::memcmp (want, got, sizeof (want)) != 0)
          return false;
      }
    else if (sd_read_raw (lba, 2u, want) != 0)
      return false;

    (void)spi1_set_baud (fast);
    for (uint32_t k = 0u; k < 64u; ++k)
      {
        std::memset (got, 0, sizeof (got));
        const bool ok = (k & 1u) ? sd_read_raw (lba, 1u, got) == 0
                                       && sd_read_raw (lba + 1u, 1u, got + 512u) == 0
                                 : sd_read_raw (lba, 2u, got) == 0;
        if (!ok || std::memcmp (want, got, sizeof (want)) != 0)
          return false;
      }
    return true;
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
    g_sdhc = false;

    unreset_block (kResetIoBank0 | kResetPadsBank0 | kResetSpi1);
    gpio_config (kPinSck, kFuncSpi,
                 kPadIe | kPadDrive8mA | kPadSlewFast | kPadSchmitt);
    gpio_config (kPinMosi, kFuncSpi,
                 kPadIe | kPadDrive8mA | kPadPue | kPadSlewFast | kPadSchmitt);
    gpio_config (kPinMiso, kFuncSpi, kPadIe | kPadPue | kPadSchmitt);
    gpio_config (kPinCs, kFuncSio,
                 kPadIe | kPadDrive8mA | kPadPue | kPadSlewFast | kPadSchmitt);

    cs_high ();
    sio_set_bit (rp2350::SIO_GPIO_OE_SET, kPinCs);
    (void)spi1_set_baud (300000u);
    delay_us (5000u);

    /* A reset (a probe's, a watchdog's) may come in the middle of a
     * transfer: the card still sends a multi-block read or is busy with a
     * write. End it (CMD12), wait until it is free, then start it again;
     * the whole start several times. */
    uint8_t r1  = 0xFFu;
    int     err = -10;
    for (unsigned attempt = 0u; attempt < 8u && err != 0; ++attempt)
      {
        if (attempt != 0u)
          delay_us (50000u);
        cs_low ();
        (void)sd_send_cmd (12u, 0u, 0x61u);
        (void)sd_wait_ready (500u);
        cs_high ();
        for (unsigned i = 0u; i < 16u; ++i)
          (void)spi_xfer (0xFFu);

        err = -10;
        for (unsigned tries = 0u; tries < 10u; ++tries)
          {
            cs_low ();
            (void)spi_xfer (0xFFu);
            r1 = sd_send_cmd (0u, 0u, 0x95u);
            sd_deselect ();
            if (r1 == 0x01u)
              break;
            delay_us (10000u);
          }
        if (r1 != 0x01u)
          continue;

        cs_low ();
        r1 = sd_send_cmd (8u, 0x000001AAu, 0x87u);
        uint8_t r7[4] = { 0 };
        if (r1 == 0x01u)
          for (unsigned i = 0u; i < 4u; ++i)
            r7[i] = spi_xfer (0xFFu);
        sd_deselect ();
        err = (r1 != 0x01u || r7[2] != 0x01u || r7[3] != 0xAAu) ? -11 : 0;
      }
    if (err != 0)
      return err;

    uint32_t t0   = app_cycles ();
    uint32_t tlim = static_cast<uint32_t> (
        (static_cast<uint64_t> (app_cpu_hz ()) * 1500u) / 1000u);
    r1 = 0xFFu;
    while ((app_cycles () - t0) < tlim)
      {
        cs_low ();
        r1 = sd_send_cmd (55u, 0u, 0x65u);
        sd_deselect ();
        if (r1 > 0x01u)
          continue;
        cs_low ();
        r1 = sd_send_cmd (41u, 0x40000000u, 0x77u);
        sd_deselect ();
        if (r1 == 0x00u)
          break;
        delay_us (2000u);
      }
    if (r1 != 0x00u)
      return -12;

    cs_low ();
    r1 = sd_send_cmd (58u, 0u, 0xFDu);
    uint8_t ocr[4] = { 0 };
    if (r1 == 0x00u)
      for (unsigned i = 0u; i < 4u; ++i)
        ocr[i] = spi_xfer (0xFFu);
    sd_deselect ();
    if (r1 != 0x00u)
      return -13;
    g_sdhc       = (ocr[0] & 0x40u) != 0u;
    out->is_sdhc = g_sdhc ? 1u : 0u;

    uint8_t csd[16] = { 0 };
    if (sd_select ())
      {
        if (sd_send_cmd (9u, 0u, 0xFFu) == 0u
            && sd_recv_data_packet (csd, 16u))
          {
            if ((csd[0] >> 6) == 1u)
              {
                uint32_t c_size = (static_cast<uint32_t> (csd[7] & 0x3Fu) << 16)
                                  | (static_cast<uint32_t> (csd[8]) << 8)
                                  | static_cast<uint32_t> (csd[9]);
                out->total_sectors = (c_size + 1u) * 1024u;
              }
          }
        sd_deselect ();
      }

    constexpr uint32_t start_mhz
        = SD_SPI_MHZ < SD_SPI_SAFE_MHZ ? SD_SPI_MHZ : SD_SPI_SAFE_MHZ;
    out->spi_hz = spi1_set_baud (
        static_cast<uint32_t> (g_fast == FAST_OK ? SD_SPI_MHZ : start_mhz)
        * 1000000u);

    uint8_t mbr[512];
    /* Not tlb_sd_read_sectors (): a restart (sd_reset_if_asked ()) comes here
     * with the card's lock, and the lock cannot be taken twice. */
    if (sd_read_raw (0u, 1u, mbr) != 0)
      return -14;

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
    if (SD_SPI_MHZ > SD_SPI_SAFE_MHZ && g_fast == FAST_UNKNOWN)
      {
        const bool swap = out->ready != 0u;
        g_fast = sd_fast_works (swap ? out->swap_lba : 0u, swap) ? FAST_OK
                                                                : FAST_NO;
        /* Start the card again: at the speed that works. */
        return tlb_sd_init (out, max_swap_bytes);
      }
    sd_led_idle ();
    return out->spi_hz ? 0 : -15;
  }

  int
  tlb_sd_clean_swap (const tlb_sd_info_t* info)
  {
    if (!info || !info->ready || info->swap_bytes < (128u << 10))
      return -1;
    static const uint8_t zero4k[4096] = { 0 };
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
