/**
 * @file test_agy_loader.cpp
 * @brief Comprehensive host unit & integration test suite for Agy-ShLib:
 *   1. mem_mgr: Base Pico 2 SRAM-only elastic TLB frame lending + floor guard
 *   2. mem_mgr: RP2350B SRAM + 8 MB PSRAM tiered extension (256 MB VRAM, spill, swap)
 *   3. sd_fat_cache: 8-sector LRU cache accuracy, CRC32, and hit-rate verification
 *   4. flash_store: Strict NOR Flash enforcement + dual-copy power-cut recovery
 *   5. sym_index: FNV-1a O(1) lookups, STB_GLOBAL > STB_WEAK ODR rules, duplicate error
 *   6. agy::reloc on REAL ARM Cortex-M33 & RISC-V Hazard3 ET_REL binaries:
 *      - Single-copy FK_SHLIB (libdsp) linked ONCE, shared by app_alpha, app_beta, app_gamma!
 *      - Bidirectional external symbols via Adaptive SRAM Veneers (Mode A <-> Mode B)
 *      - Exact Thumb-2 & RV32 veneer machine-code verification
 *      - Exact relocated C++ vtable pointer verification inside Flash XIP!
 *      - Partial-subset guarded trap (__agy_unresolved_trap) for app_gamma
 *      - Warm Flash cache hit (0 Flash erases, 0 Flash programs, 0 relinks!)
 */

#include "../core/agy_shell.hpp"
#include "../core/agy_shm.hpp"
#include "../core/app_heap.hpp"
#include "../core/atomic_rt.hpp"
#include "../core/cpp_runtime.hpp"
#include "../core/flash_store.hpp"
#include "../core/mem_mgr.hpp"
#include "../core/load_report.hpp"
#include "../core/app_print.hpp"
#include "../core/sd_fat_cache.hpp"
#include "../core/sym_db.hpp"
#include "../loader/agy_reloc.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (cond) {                                                                \
            ++g_pass;                                                              \
        } else {                                                                   \
            ++g_fail;                                                              \
            std::printf("  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));        \
        }                                                                          \
    } while (0)

// ============================================================================
// Simulated strict NOR Flash (enforces 1->0 bit clearing without erase!)
// ============================================================================
/// RISC-V: the word with the target of each slot (loader_config::veneer_words_buf).
alignas(4096) uint32_t g_veneer_words[agy::reloc::kMaxVeneerSlots];

struct sim_nor_flash {
    static constexpr uint32_t kRunBase = 0x10080000u;
    std::vector<uint8_t> mem;
    uint32_t erases{0};
    uint32_t programs{0};
    uint32_t power{0xFFFFFFFFu}; // writes and erases until the power goes

    explicit sim_nor_flash(uint32_t bytes) : mem(bytes, 0xFFu) {}

    agy::flash_ops ops() noexcept {
        return agy::flash_ops{
            [](void* c, uint32_t off) noexcept -> const uint8_t* {
                auto* f = static_cast<sim_nor_flash*>(c);
                return (off < f->mem.size()) ? (f->mem.data() + off) : nullptr;
            },
            [](void*, uint32_t off) noexcept -> uint32_t { return kRunBase + off; },
            [](void* c, uint32_t off) noexcept -> bool {
                auto* f = static_cast<sim_nor_flash*>(c);
                if ((off & 4095u) != 0u || off + 4096u > f->mem.size()) return false;
                if (f->power == 0u) return false;
                --f->power;
                std::memset(f->mem.data() + off, 0xFF, 4096u);
                ++f->erases;
                return true;
            },
            [](void* c, uint32_t off, const uint8_t* src, uint32_t len) noexcept -> bool {
                auto* f = static_cast<sim_nor_flash*>(c);
                if (off + len > f->mem.size()) return false;
                if (f->power == 0u) return false;
                --f->power;
                // Enforce NOR physics: cannot flip 0 -> 1 without erasing first!
                for (uint32_t i = 0u; i < len; ++i) {
                    if ((f->mem[off + i] & src[i]) != src[i]) return false;
                    f->mem[off + i] &= src[i];
                }
                ++f->programs;
                return true;
            },
            [](void*) noexcept {},
            this,
        };
    }
};

// ============================================================================
// Simulated SD Catalog backed by real cross-compiled ET_REL files on disk
// ============================================================================
struct sim_sd_file {
    std::string          name;
    std::vector<uint8_t> bytes;
};

struct sim_open_token {
    const sim_sd_file*      file;
    agy::cached_byte_source cached;
};

struct sim_sd_catalog {
    std::vector<sim_sd_file> files;
    uint32_t total_cache_hits{0};
    uint32_t total_cache_misses{0};
    uint32_t opens{0};

    bool add_disk_file(const std::string& sd_name, const std::string& disk_path) {
        std::ifstream ifs(disk_path, std::ios::binary | std::ios::ate);
        if (!ifs) return false;
        const auto sz = ifs.tellg();
        ifs.seekg(0, std::ios::beg);
        std::vector<uint8_t> data(static_cast<size_t>(sz));
        if (!ifs.read(reinterpret_cast<char*>(data.data()), sz)) return false;
        files.push_back(sim_sd_file{sd_name, std::move(data)});
        return true;
    }

    agy::reloc::file_catalog ops() noexcept {
        return agy::reloc::file_catalog{
            [](void* c, const char* suf, void (*cb)(const char*, uint32_t, void*), void* u) noexcept -> bool {
                auto* sd = static_cast<sim_sd_catalog*>(c);
                const size_t ns = std::strlen(suf);
                for (const auto& f : sd->files) {
                    if (f.name.size() > ns && f.name.compare(f.name.size() - ns, ns, suf) == 0) {
                        cb(f.name.c_str(), static_cast<uint32_t>(f.bytes.size()), u);
                    }
                }
                return true;
            },
            [](void* c, const char* name, loader::byte_source*& out_src,
               uint32_t& out_size, uint32_t& out_crc, void*& out_tok) noexcept -> bool {
                auto* sd = static_cast<sim_sd_catalog*>(c);
                for (const auto& f : sd->files) {
                    if (f.name == name) {
                        ++sd->opens;
                        auto* tok = new sim_open_token{};
                        tok->file = &f;
                        agy::file_reader_ops rops{
                            [](void* vc, uint32_t sec, uint8_t dst[512]) noexcept -> bool {
                                auto* sf = static_cast<const sim_sd_file*>(vc);
                                const uint32_t off = sec * 512u;
                                if (off >= sf->bytes.size()) return false;
                                std::memset(dst, 0, 512u);
                                size_t take = sf->bytes.size() - off;
                                if (take > 512u) take = 512u;
                                std::memcpy(dst, sf->bytes.data() + off, take);
                                return true;
                            },
                            static_cast<uint32_t>(f.bytes.size()),
                            const_cast<sim_sd_file*>(&f),
                        };
                        if (!tok->cached.init(rops) || !tok->cached.compute_crc32(out_crc)) {
                            delete tok;
                            return false;
                        }
                        out_src  = &tok->cached;
                        out_size = static_cast<uint32_t>(f.bytes.size());
                        out_tok  = tok;
                        return true;
                    }
                }
                return false;
            },
            [](void* c, void* vtok) noexcept {
                auto* sd  = static_cast<sim_sd_catalog*>(c);
                auto* tok = static_cast<sim_open_token*>(vtok);
                if (tok) {
                    const auto st = tok->cached.stats();
                    sd->total_cache_hits   += st.hits;
                    sd->total_cache_misses += st.misses;
                    delete tok;
                }
            },
            this,
        };
    }
};

// ============================================================================
// Simulated tlb-smmu tracker (verifies per-ASID isolation & CoW mappings!)
// ============================================================================
struct sim_tlb_space {
    std::string                          name;
    uint16_t                             asid;
    std::map<uint32_t, uint32_t>         cow_maps;   // share_va -> share_bytes
    std::map<uint32_t, const uint8_t*>   cow_tpls;   // share_va -> Flash template ptr
    std::map<uint32_t, uint32_t>         asid_slots; // slot_k -> target_addr
};

struct sim_tlb_env {
    uint16_t                        next_asid{1};
    uint32_t                        spaces_alive{0};
    std::map<uint32_t, uint32_t>    exidx_regs;    // code_base -> exidx_count
    std::map<const void*, uint32_t> eh_frame_regs; // eh_begin -> count

    agy::reloc::tlb_loader_hooks hooks() noexcept {
        return agy::reloc::tlb_loader_hooks{
            [](void* c, const char* nm) noexcept -> void* {
                auto* e = static_cast<sim_tlb_env*>(c);
                ++e->spaces_alive;
                return new sim_tlb_space{nm, e->next_asid++, {}, {}, {}};
            },
            [](void* c, void* vsp) noexcept {
                auto* e = static_cast<sim_tlb_env*>(c);
                if (vsp) {
                    --e->spaces_alive;
                    delete static_cast<sim_tlb_space*>(vsp);
                }
            },
            [](void*, void* vsp, uint32_t va, uint32_t sz, const uint8_t* tpl) noexcept -> bool {
                auto* sp = static_cast<sim_tlb_space*>(vsp);
                if (!sp || !tpl || sz == 0u) return false;
                sp->cow_maps[va] = sz;
                sp->cow_tpls[va] = tpl;
                return true;
            },
            [](void*, void* vsp, uint32_t, uint32_t k, uint32_t tgt) noexcept -> bool {
                auto* sp = static_cast<sim_tlb_space*>(vsp);
                if (!sp) return false;
                sp->asid_slots[k] = tgt;
                return true;
            },
            [](void* c, uint32_t code_base, uint32_t, uint32_t, uint32_t cnt) noexcept {
                auto* e = static_cast<sim_tlb_env*>(c);
                e->exidx_regs[code_base] = cnt;
            },
            [](void* c, uint32_t code_base) noexcept {
                auto* e = static_cast<sim_tlb_env*>(c);
                e->exidx_regs.erase(code_base);
            },
            [](void* c, const void* eh_begin) noexcept {
                auto* e = static_cast<sim_tlb_env*>(c);
                e->eh_frame_regs[eh_begin] += 1u;
            },
            [](void* c, const void* eh_begin) noexcept {
                auto* e = static_cast<sim_tlb_env*>(c);
                e->eh_frame_regs.erase(eh_begin);
            },
            this,
        };
    }
};

// ============================================================================
// Test 1: Unified Dynamic SRAM Manager (Pico 2 SRAM-only + elastic TLB floor)
// ============================================================================
void test_mem_mgr_sram_only() {
    std::printf("[Test 1] mem_mgr: Pico 2 SRAM-only + elastic TLB frames\n");
    alignas(4096) static uint8_t sram[320 * 1024]; // 80 x 4 KB pages
    static uint32_t lent_total = 0;
    lent_total = 0;

    agy::mem_tlb_hooks hooks{};
    hooks.lend_frames = [](uint32_t, uint32_t n) -> int {
        lent_total += n;
        return 0;
    };
    hooks.return_frames = [](uint32_t, uint32_t n) { lent_total -= n; };

    agy::mem_mgr mm;
    CHECK(mm.init(sram, sizeof(sram), 64u, nullptr, 0u, hooks), "init 320 KB SRAM, 64 KB floor");
    CHECK(!mm.has_ext_ram(), "no external PSRAM on base Pico 2");

    // Allocate 128 KB (32 pages) -> should lend 32 frames from TLB!
    void* p1 = mm.alloc(128 * 1024, 16, agy::mem_tier::sram_only);
    CHECK(p1 != nullptr, "alloc 128 KB in SRAM");
    CHECK(lent_total == 32u, "lent exactly 32 frames (128 KB)");

    // Try allocating 200 KB more -> would exceed 256 KB cap (breaching 64 KB TLB floor!) -> must fail!
    void* too_big = mm.alloc(200 * 1024, 16, agy::mem_tier::sram_only);
    CHECK(too_big == nullptr, "refuses to breach 64 KB TLB frame floor");

    // Free p1 -> all 32 frames immediately return to TLB cache!
    mm.free(p1);
    CHECK(lent_total == 0u, "all 32 frames returned to TLB on free");
    CHECK(mm.stats().sram_used_bytes == 0u, "0 SRAM bytes leaked");
}

// ============================================================================
// Test 2: Unified Dynamic Memory Manager with 8 MB PSRAM Tier 1 Extension
// ============================================================================
void test_mem_mgr_psram_extension() {
    std::printf("[Test 2] mem_mgr: RP2350B SRAM + 8 MB PSRAM auto-extension\n");
    alignas(4096) static uint8_t sram[128 * 1024];       // 32 pages, floor 64 KB -> 64 KB SRAM pool
    std::vector<uint8_t> psram_buf(8u * 1024u * 1024u);  // 8 MB simulated QMI PSRAM

    agy::mem_mgr mm;
    CHECK(mm.init(sram, sizeof(sram), 64u, psram_buf.data(),
                  static_cast<uint32_t>(psram_buf.size())),
          "init SRAM + 8 MB PSRAM");
    CHECK(mm.has_ext_ram(), "Tier 1 PSRAM detected");

    const auto& el = mm.ext_layout();
    CHECK(el.l2_table_count == 256u, "PSRAM holds 256 L2 tables (256 MB VRAM window!)");
    CHECK(el.ipc_shm_bytes == 512u * 1024u, "PSRAM reserves 0.5 MB (512 KB) Direct IPC SHM");
    CHECK(el.ipc_shm_addr == el.dyn_heap_addr + el.dyn_heap_bytes, "PSRAM IPC SHM follows Tier-1 dynamic heap");
    CHECK(el.swap_addr == el.ipc_shm_addr + el.ipc_shm_bytes, "PSRAM fast swap starts at +0x200000");
    CHECK(el.swap_bitmap_bytes == 32u * 1024u, "32 KB swap bitmap offloaded to PSRAM");
    CHECK(el.swap_bytes == 6112u * 1024u, "PSRAM provides 6,112 KB (~5.97 MB) Tier-1 fast swap");

    // Fill 64 KB SRAM pool, then verify mem_tier::any spills transparently to PSRAM!
    void* s1 = mm.alloc(60 * 1024, 16, agy::mem_tier::any);
    void* p2 = mm.alloc(60 * 1024, 16, agy::mem_tier::any); // spills into PSRAM!
    void* p3 = mm.alloc(32 * 1024, 16, agy::mem_tier::ext_pref);
    CHECK(s1 != nullptr && p2 != nullptr && p3 != nullptr, "SRAM + PSRAM spill allocations succeed");
    const auto st = mm.stats();
    CHECK(st.sram_used_bytes == 60u * 1024u, "first block in Tier 0 SRAM");
    CHECK(st.ext_used_bytes == 92u * 1024u, "spill + ext_pref blocks in Tier 1 PSRAM");

    mm.free(s1);
    mm.free(p2);
    mm.free(p3);
    CHECK(mm.stats().sram_used_bytes == 0u && mm.stats().ext_used_bytes == 0u, "zero leak across tiers");
}

// ============================================================================
// Test 3: C4 FAT32 Sector LRU Cache
// ============================================================================
void test_sd_fat_cache() {
    std::printf("[Test 3] sd_fat_cache: 8-sector LRU cache accuracy & hit rate\n");
    std::vector<uint8_t> blob(16 * 512);
    for (size_t i = 0; i < blob.size(); ++i) blob[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);

    agy::file_reader_ops rops{
        [](void* ctx, uint32_t sec, uint8_t dst[512]) noexcept -> bool {
            auto* v = static_cast<const std::vector<uint8_t>*>(ctx);
            if ((sec + 1u) * 512u > v->size()) return false;
            std::memcpy(dst, v->data() + sec * 512u, 512u);
            return true;
        },
        static_cast<uint32_t>(blob.size()),
        &blob,
    };

    uint8_t cbuf[8 * 512];
    agy::cached_byte_source cbs;
    CHECK(cbs.init(rops, cbuf, 8u), "cached_byte_source init");

    uint32_t crc1 = 0u;
    CHECK(cbs.compute_crc32(crc1), "CRC32 via cache");
    CHECK(crc1 == agy::crc32_ieee(blob.data(), blob.size()), "CRC32 matches direct memory");

    // Repeated unaligned random reads inside hot 4 sectors -> 100% cache hits after warmup!
    std::byte tmp[77];
    for (int iter = 0; iter < 50; ++iter) {
        const size_t off = static_cast<size_t>((iter * 193) % 1800) + 12 * 512;
        CHECK(static_cast<bool>(cbs.read_at(off, tmp)), "cached read_at");
        CHECK(std::memcmp(tmp, blob.data() + off, sizeof(tmp)) == 0, "cached bytes exact");
    }
    const auto st = cbs.stats();
    CHECK(st.hits > st.misses * 2u, "LRU cache achieves strong hit ratio on hot sectors");
}

// ============================================================================
// Test 4: C5 Persistent Flash Store (NOR physics + power-cut recovery)
// ============================================================================
void test_flash_store_dual_dir() {
    std::printf("[Test 4] flash_store: strict NOR Flash & dual-dir power-cut recovery\n");
    sim_nor_flash nor(256 * 1024);
    agy::flash_store fs;
    CHECK(fs.init(nor.ops(), 256 * 1024, 0x12345678u), "flash_store format & init");

    uint32_t ext = 0u;
    CHECK(fs.alloc_extent(8192u, ext), "alloc 8 KB extent");
    agy::flash_dir_entry ent{};
    ent.name         = agy::key_of("libdsp-arm.lib");
    ent.key_size     = 1234u;
    ent.key_crc      = 0xAABBCCDDu;
    ent.extent_off   = ext;
    ent.extent_bytes = 8192u;
    ent.machine      = 40u;
    ent.kind         = static_cast<uint8_t>(agy::flash_kind::shlib);
    CHECK(fs.commit_entry(ent), "commit entry gen 2 (dir copy 1)");

    // Simulate power cut corrupting dir copy 1 (at 0x1000); copy 0 must still recover cleanly!
    nor.mem[4096u + 128u] ^= 0x55u;
    agy::flash_store fs2;
    CHECK(fs2.init(nor.ops(), 256 * 1024, 0x12345678u), "recovers from valid alternate dir copy");
    CHECK(fs2.find(agy::flash_kind::shlib, 40u, "libdsp-arm.lib", 1234u, 0xAABBCCDDu) == nullptr,
          "rolled back cleanly to prior committed generation after simulated power cut");

    // After a format the next start finds nothing, whichever copy was the last one.
    for (int commits = 1; commits <= 2; ++commits) {
        for (int i = 0; i < commits; ++i) CHECK(fs2.commit_entry(ent), "commit");
        CHECK(fs2.format(), "format");
        agy::flash_store fs3;
        CHECK(fs3.init(nor.ops(), 256 * 1024, 0x12345678u) && fs3.stats().shlib_count == 0u, "a formatted store stays empty after a restart");
    }
}

// ============================================================================
// Test 5: C3 Unified Hashed Symbol Index (STB_GLOBAL > STB_WEAK ODR rules)
// ============================================================================
void test_sym_index_odr() {
    std::printf("[Test 5] sym_index: FNV-1a O(1) lookups & C++ ODR weak/strong rules\n");
    agy::reloc::sym_index idx;
    CHECK(idx.init(256u), "sym_index init (256 slots)");

    CHECK(idx.insert("_ZTVN3dsp7IFilterE", 0x10310100u, agy::reloc::sym_index::bind_t::weak)
              == agy::reloc::status::ok,
          "insert first weak vtable");
    CHECK(idx.insert("_ZTVN3dsp7IFilterE", 0x10320200u, agy::reloc::sym_index::bind_t::weak)
              == agy::reloc::status::ok,
          "second weak keeps canonical first address");
    uint32_t addr = 0u;
    CHECK(idx.find("_ZTVN3dsp7IFilterE", addr) && addr == 0x10310100u, "canonical weak preserved");

    CHECK(idx.insert("_ZTVN3dsp7IFilterE", 0x10310500u, agy::reloc::sym_index::bind_t::global)
              == agy::reloc::status::ok,
          "strong STB_GLOBAL overrides STB_WEAK");
    CHECK(idx.find("_ZTVN3dsp7IFilterE", addr) && addr == 0x10310500u, "strong address active");
    CHECK(idx.weak_overrides() == 1u, "weak_overrides counter incremented");

    CHECK(idx.insert("_ZTVN3dsp7IFilterE", 0x10399999u, agy::reloc::sym_index::bind_t::global)
              == agy::reloc::status::duplicate_symbol,
          "duplicate STB_GLOBAL rejected cleanly");
}

// ============================================================================
// Test 6: Real ARM Cortex-M33 & RISC-V Hazard3 ET_REL Single-Copy Integration!
// ============================================================================
void test_real_et_rel(const char* label, uint16_t machine, const std::string& dir, const char* suf) {
    std::printf("[Test 6 - %s] Real ET_REL single-copy libdsp + 3 apps (Mode A <-> Mode B)\n", label);

    sim_nor_flash nor(1024 * 1024); // 1 MB simulated QSPI Flash store
    agy::flash_store fstore;
    CHECK(fstore.init(nor.ops(), 1024 * 1024, 0xA6700001u), "flash store init");

    sim_sd_catalog sd;
    const std::string lib_name   = std::string("libdsp-") + suf + ".lib";
    const std::string alpha_name = std::string("app_alpha-") + suf + ".elf";
    const std::string beta_name  = std::string("app_beta-") + suf + ".elf";
    const std::string gamma_name = std::string("app_gamma-") + suf + ".elf";

    CHECK(sd.add_disk_file(lib_name,   dir + "/" + lib_name),   "load libdsp ET_REL from disk");
    CHECK(sd.add_disk_file(alpha_name, dir + "/" + alpha_name), "load app_alpha ET_REL from disk");
    CHECK(sd.add_disk_file(beta_name,  dir + "/" + beta_name),  "load app_beta ET_REL from disk");
    CHECK(sd.add_disk_file(gamma_name, dir + "/" + gamma_name), "load app_gamma ET_REL from disk");

    sim_tlb_env tlb_env;
    alignas(16) uint8_t veneer_sram[agy::reloc::kMaxVeneerSlots * agy::reloc::kVeneerStride]{};
    constexpr uint32_t kVeneerRunBase = 0x20008000u;
    constexpr uint32_t kTrapAddr      = (0x10001234u);
    const uint32_t     trap_exec      = (machine == agy::reloc::kMachineArm) ? (kTrapAddr | 1u) : kTrapAddr;

    // Mock 32-bit firmware runtime export addresses matching target ISA.
    auto rt_find = [](void* c, std::string_view nm, uint32_t& out) noexcept -> bool {
        const uint16_t m = *static_cast<const uint16_t*>(c);
        static const char* kSyms[] = {
            "printf", "puts", "tlb_vmalloc", "tlb_vfree",
            "_Znwj", "_ZdlPv", "_ZdlPvj", "__cxa_pure_virtual",
            "__aeabi_f2d", "__aeabi_d2f", "__aeabi_dadd", "__aeabi_ddiv",
            "__aeabi_ui2d", "__aeabi_fadd", "__aeabi_fmul",
            "__extendsfdf2", "__truncdfsf2", "__adddf3", "__divdf3",
            "__floatunsidf", "__addsf3", "__mulsf3", "__gtsf2", "__ltsf2",
            "memcpy", "memset",
        };
        for (uint32_t i = 0; i < sizeof(kSyms) / sizeof(kSyms[0]); ++i) {
            if (nm == kSyms[i]) {
                const uint32_t base = 0x10002000u + i * 0x20u;
                out = (m == agy::reloc::kMachineArm) ? (base | 1u) : base;
                return true;
            }
        }
        return false;
    };

    agy::reloc::loader_config cfg{};
    cfg.machine              = machine;
    cfg.share_va_base        = 0x61B01000u;
    cfg.share_va_end         = 0x61F00000u;
    cfg.asid_veneer_va       = 0x61B00000u;
    cfg.unresolved_trap_addr = trap_exec;
    cfg.veneer_sram_buf      = veneer_sram;
    cfg.veneer_words_buf     = g_veneer_words;
    cfg.veneer_run_base      = kVeneerRunBase;
    cfg.app_globals_run_base = 0x20010000u;
    cfg.flash                = &fstore;
    cfg.catalog              = sd.ops();
    cfg.runtime              = agy::reloc::runtime_resolver{rt_find, &machine};
    cfg.tlb                  = tlb_env.hooks();

    agy::reloc::loader_engine eng;
    CHECK(eng.init(cfg), "loader_engine init");

    // 1. Load app_alpha -> auto-discovers & links libdsp ONCE in Flash!
    agy::reloc::app_instance* alpha = nullptr;
    auto st1 = eng.load_app(alpha_name.c_str(), alpha, 4096u, 4096u);
    CHECK(st1 == agy::reloc::status::ok && alpha != nullptr, "app_alpha loads cleanly");
    CHECK(alpha->nlibs == 1u && alpha->libs[0] != nullptr, "libdsp auto-discovered from undefined syms");
    CHECK(alpha->libs[0]->refcount == 1u, "libdsp refcount == 1");
    CHECK(eng.stats().shlib_links == 1u, "libdsp linked ONCE");
    CHECK(fstore.stats().shlib_count == 1u, "exactly 1 FK_SHLIB entry in Flash store");

    const uint32_t lib_extent_addr = alpha->libs[0]->hdr->code_run;
    const uint32_t lib_share_va    = alpha->libs[0]->hdr->data_run;
    CHECK(lib_share_va == 0x61B01000u, "libdsp writable globals placed at fixed VA 0x61B01000");

    // Verify all late-bound Lib->App external symbols received Mode A (~12 ns) SRAM veneers!
    const auto st_after_alpha = eng.stats();
    CHECK(st_after_alpha.veneers_allocated >= 3u, "allocated SRAM veneers for Pipeline::app_bias + IHostService");
    CHECK(st_after_alpha.veneers_mode_a == st_after_alpha.veneers_allocated,
          "single active app -> ALL veneers in Mode A (~12 ns direct fast path!)");
    CHECK(st_after_alpha.veneers_mode_b == 0u, "0 veneers in Mode B while 1 app active");

    // Inspect exact machine-code opcodes of Veneer #0 in Mode A!
    agy::reloc::veneer_info vi0{};
    CHECK(eng.get_veneer_info(0u, vi0), "inspect veneer 0");
    if (machine == agy::reloc::kMachineArm) {
        CHECK(agy::reloc::rd16_le(vi0.code + 0) == 0xF8DFu &&
              agy::reloc::rd16_le(vi0.code + 2) == 0xF004u,
              "ARM Mode A opcode is exact `ldr.w pc, [pc, #4]`");
        CHECK(agy::reloc::rd32_le(vi0.code + 8) == vi0.direct_target,
              "ARM Mode A literal matches app_alpha's Flash symbol address");
    } else {
        CHECK((agy::reloc::rd32_le(vi0.code + 0) & 0xFFFu) == ((5u << 7) | 0x37u),
              "RV32 Mode A opcode[0] is exact `lui t0, hi`");
        CHECK((agy::reloc::rd32_le(vi0.code + 4) & 0xFFFFFu) == ((5u << 15) | (2u << 12) | (5u << 7) | 0x03u) &&
              agy::reloc::rd32_le(vi0.code + 8) == ((5u << 15) | 0x67u),
              "RV32 Mode A opcode[1..2] is exact `lw t0, lo(t0); jalr x0, 0(t0)`");
    }
    std::vector<agy::reloc::veneer_info> in_a(st_after_alpha.veneers_allocated);
    for (uint32_t k = 0u; k < in_a.size(); ++k) eng.get_veneer_info(k, in_a[k]);

    // Verify relocated C++ vtable _ZTVN3dsp8PipelineE in libdsp's Flash .rodata
    // ACTUALLY contains the SRAM veneer address for Pipeline::app_bias()!
    uint32_t vtv_pipe_addr = 0u;
    CHECK(eng.find_obj_export(*alpha->libs[0]->hdr, alpha->libs[0]->extent_off,
                              "_ZTVN3dsp8PipelineE", vtv_pipe_addr),
          "libdsp exports _ZTVN3dsp8PipelineE");
    const uint32_t vtv_flash_off = vtv_pipe_addr - sim_nor_flash::kRunBase;
    bool found_veneer_in_vtable = false;
    for (uint32_t slot = 0u; slot < 6u; ++slot) {
        const uint32_t w = agy::reloc::rd32_le(nor.mem.data() + vtv_flash_off + slot * 4u);
        for (uint32_t k = 0u; k < st_after_alpha.veneers_allocated; ++k) {
            agy::reloc::veneer_info vk{};
            eng.get_veneer_info(k, vk);
            if (std::string(vk.name).find("app_bias") != std::string::npos && w == vk.exec_addr) {
                found_veneer_in_vtable = true;
            }
        }
    }
    CHECK(found_veneer_in_vtable,
          "libdsp Flash vtable _ZTVN3dsp8PipelineE directly patched with SRAM veneer exec_addr!");

    // 2. CONCURRENTLY load app_beta while app_alpha is STILL running!
    const uint32_t erases_before_beta = nor.erases;
    agy::reloc::app_instance* beta = nullptr;
    auto st2 = eng.load_app(beta_name.c_str(), beta, 4096u, 4096u);
    CHECK(st2 == agy::reloc::status::ok && beta != nullptr, "app_beta loads concurrently");
    CHECK(beta->libs[0] == alpha->libs[0], "app_beta shares EXACT SAME shlib_handle as app_alpha!");
    CHECK(beta->libs[0]->hdr->code_run == lib_extent_addr, "EXACT SAME Flash XIP code address!");
    CHECK(beta->libs[0]->refcount == 2u, "libdsp refcount == 2 (shared concurrently)");
    CHECK(eng.stats().shlib_links == 1u && fstore.stats().shlib_count == 1u,
          "libdsp STILL linked only ONCE (0 duplicates!)");

    // Verify conflicting SRAM veneers automatically upgraded to Mode B (per-ASID)!
    const auto st_concurrent = eng.stats();
    CHECK(st_concurrent.veneers_mode_b == st_concurrent.veneers_allocated,
          "concurrent app_alpha + app_beta -> veneers auto-switched to Mode B (ASID indirect)!");

    // Inspect exact Mode B opcodes!
    CHECK(eng.get_veneer_info(0u, vi0), "inspect veneer 0 in Mode B");
    if (machine == agy::reloc::kMachineArm) {
        CHECK(agy::reloc::rd16_le(vi0.code + 0) == 0xF8DFu &&
              agy::reloc::rd16_le(vi0.code + 2) == 0xC008u &&
              agy::reloc::rd32_le(vi0.code + 4) == 0xF000F8DCu &&
              agy::reloc::rd32_le(vi0.code + 12) == 0x61B00000u,
              "ARM Mode B opcode is exact `ldr r12,[pc,#8]; ldr pc,[r12]; .word 0x61B00000`");
    } else {
        CHECK((agy::reloc::rd32_le(vi0.code + 8)) == ((5u << 15) | 0x67u),
              "RV32 Mode B opcode[2] is exact `jalr x0, 0(t0)`");
    }
    // app_alpha may be inside a slot on the other core at this moment: only the first word may
    // change, and the old target must stay where the old code reads it.
    bool one_word = true;
    for (uint32_t k = 0u; k < in_a.size(); ++k) {
        agy::reloc::veneer_info b{};
        eng.get_veneer_info(k, b);
        one_word = one_word && std::memcmp(in_a[k].code + 4, b.code + 4, 12u) == 0 &&
                   agy::reloc::rd32_le(in_a[k].code) != agy::reloc::rd32_le(b.code);
    }
    CHECK(one_word, "Mode A -> Mode B changes one word of each slot, and nothing else");

    // Verify per-ASID tables hold distinct targets for app_alpha vs app_beta!
    auto* sp_alpha = static_cast<sim_tlb_space*>(alpha->tlb_space);
    auto* sp_beta  = static_cast<sim_tlb_space*>(beta->tlb_space);
    CHECK(sp_alpha->asid != sp_beta->asid, "distinct ASIDs for app_alpha and app_beta");
    CHECK(sp_alpha->cow_maps[0x61B01000u] == 4096u && sp_beta->cow_maps[0x61B01000u] == 4096u,
          "both ASIDs map libdsp CoW globals at identical VA 0x61B01000");
    CHECK(sp_alpha->asid_slots[0u] != sp_beta->asid_slots[0u],
          "ASID 1 and ASID 2 point veneer slot 0 to distinct app_alpha vs app_beta functions!");

    // 3. CONCURRENTLY load app_gamma (partial-subset app without app::IHostService)!
    agy::reloc::app_instance* gamma = nullptr;
    auto st3 = eng.load_app(gamma_name.c_str(), gamma, 4096u, 4096u);
    CHECK(st3 == agy::reloc::status::ok && gamma != nullptr, "partial-subset app_gamma loads cleanly");
    CHECK(gamma->libs[0] == alpha->libs[0] && gamma->libs[0]->refcount == 3u,
          "all 3 apps concurrently share the ONE single Flash copy of libdsp (refcount == 3)!");

    auto* sp_gamma = static_cast<sim_tlb_space*>(gamma->tlb_space);
    bool gamma_bias_bound = false, gamma_host_trapped = false;
    for (uint32_t k = 0u; k < st_concurrent.veneers_allocated; ++k) {
        agy::reloc::veneer_info vk{};
        eng.get_veneer_info(k, vk);
        if (std::string(vk.name).find("app_bias") != std::string::npos) {
            gamma_bias_bound = (sp_gamma->asid_slots[k] != trap_exec);
        } else if (std::string(vk.name).find("IHostService") != std::string::npos) {
            gamma_host_trapped = (sp_gamma->asid_slots[k] == trap_exec);
        }
    }
    CHECK(gamma_bias_bound, "app_gamma bound Pipeline::app_bias to its own Flash code");
    CHECK(gamma_host_trapped, "app_gamma unbound IHostService slots safely routed to __agy_unresolved_trap");
    (void)erases_before_beta;

    // 4. Unload app_alpha & app_gamma -> veneers auto-collapse back to Mode A (~12 ns) for app_beta!
    eng.unload_app(alpha);
    eng.unload_app(gamma);
    CHECK(beta->libs[0]->refcount == 1u, "libdsp refcount dropped to 1");
    CHECK(eng.stats().veneers_mode_a == eng.stats().veneers_allocated &&
          eng.stats().veneers_mode_b == 0u,
          "veneers collapsed back to Mode A (~12 ns direct fast path) for remaining app_beta!");

    // 5. Unload app_beta -> libdsp stays cached in Flash (refcount 0), 0 TLB spaces leaked!
    eng.unload_app(beta);
    CHECK(tlb_env.spaces_alive == 0u, "all TLB address spaces destroyed cleanly");
    CHECK(eng.find_shlib(lib_name.c_str())->refcount == 0u, "libdsp stays resident in Flash");

    // 6. Warm-cache reload of app_alpha -> ZERO Flash erases, ZERO Flash programs, ZERO relinks!
    const uint32_t erases_before_warm   = nor.erases;
    const uint32_t programs_before_warm = nor.programs;
    agy::reloc::app_instance* alpha_warm = nullptr;
    auto st4 = eng.load_app(alpha_name.c_str(), alpha_warm, 4096u, 4096u);
    CHECK(st4 == agy::reloc::status::ok && alpha_warm != nullptr && alpha_warm->cache_hit,
          "second load of app_alpha is a WARM FLASH CACHE HIT!");
    CHECK(nor.erases == erases_before_warm && nor.programs == programs_before_warm,
          "warm launch performs ZERO Flash erases and ZERO Flash writes!");
    CHECK(eng.stats().shlib_links == 1u && eng.stats().app_links == 3u,
          "zero extra links across 4 app launches on 1 single-copy shared library");

    eng.unload_app(alpha_warm);
    eng.shutdown();

    std::printf("  -> %s stats: shlib_links=%u app_links=%u app_hits=%u veneers=%u "
                "sym_lookups=%u avg_probes=%.2f sd_cache_hits=%u/%u\n",
                label, eng.stats().shlib_links, eng.stats().app_links, eng.stats().app_cache_hits,
                eng.stats().veneers_allocated, eng.stats().sym_lookups,
                eng.stats().sym_lookups
                    ? (double(eng.stats().sym_probes) / double(eng.stats().sym_lookups))
                    : 0.0,
                sd.total_cache_hits, sd.total_cache_hits + sd.total_cache_misses);
}

// ============================================================================
// Test 7: Complex C++20 Multi-Lib (libcompute -> libbroker) + Templates +
//         Exceptions + RTTI + uOS++ SMP Threads/Mutex/CondVar/Sem ET_REL!
// ============================================================================
void test_complex_cpp_multilib(const char* label, uint16_t machine,
                               const std::string& dir, const char* suf) {
    std::printf("[Test 7 - %s] Real ET_REL C++20 Multi-Lib (libcompute -> libbroker) + "
                "Templates + Exceptions + RTTI + uOS++ RTOS\n", label);

    sim_nor_flash nor(1024 * 1024);
    agy::flash_store fstore;
    CHECK(fstore.init(nor.ops(), 1024 * 1024, 0xA6700002u), "complex test flash init");

    sim_sd_catalog sd;
    const std::string brk_name  = std::string("libbroker-") + suf + ".lib";
    const std::string cmp_name  = std::string("libcompute-") + suf + ".lib";
    const std::string app1_name = std::string("app_mt_cpp-") + suf + ".elf";
    const std::string app2_name = std::string("app_mt_cpp2-") + suf + ".elf";

    CHECK(sd.add_disk_file(brk_name,  dir + "/" + brk_name),  "load libbroker ET_REL");
    CHECK(sd.add_disk_file(cmp_name,  dir + "/" + cmp_name),  "load libcompute ET_REL");
    CHECK(sd.add_disk_file(app1_name, dir + "/" + app1_name), "load app_mt_cpp ET_REL");
    CHECK(sd.add_disk_file(app2_name, dir + "/" + app2_name), "load app_mt_cpp2 ET_REL");

    sim_tlb_env tlb_env;
    alignas(16) uint8_t veneer_sram[agy::reloc::kMaxVeneerSlots * agy::reloc::kVeneerStride]{};
    constexpr uint32_t kVeneerRunBase = 0x20008000u;
    constexpr uint32_t kTrapAddr      = 0x10001234u;
    const uint32_t     trap_exec      = (machine == agy::reloc::kMachineArm) ? (kTrapAddr | 1u) : kTrapAddr;

    auto rt_find = [](void* c, std::string_view nm, uint32_t& out) noexcept -> bool {
        const uint16_t m = *static_cast<const uint16_t*>(c);
        static const char* kSyms[] = {
            "printf", "puts", "snprintf", "tlb_vmalloc", "tlb_vfree",
            "malloc", "free", "calloc", "memcpy", "memmove", "memset", "memcmp", "strlen", "strcmp",
            "_Znwj", "_Znaj", "_ZdlPv", "_ZdaPv", "_ZdlPvj", "_ZdaPvj",
            "__cxa_pure_virtual", "__cxa_deleted_virtual", "__cxa_atexit", "__aeabi_atexit",
            "__cxa_guard_acquire", "__cxa_guard_release", "__cxa_guard_abort",
            // C++ exceptions & RTTI (libsupc++ / libgcc)
            "__cxa_allocate_exception", "__cxa_free_exception", "__cxa_throw", "__cxa_rethrow",
            "__cxa_begin_catch", "__cxa_end_catch", "__cxa_end_cleanup",
            "__cxa_get_exception_ptr", "__cxa_current_exception_type", "__cxa_call_unexpected",
            "__cxa_bad_cast", "__cxa_bad_typeid", "_ZSt9terminatev",
            "__cxa_get_globals", "__cxa_get_globals_fast",
            "__gxx_personality_v0", "__aeabi_unwind_cpp_pr0", "__aeabi_unwind_cpp_pr1",
            "__aeabi_unwind_cpp_pr2", "_Unwind_Resume", "__dynamic_cast",
            "_ZNKSt9type_infoeqERKS_",
            "_ZTVN10__cxxabiv117__class_type_infoE", "_ZTVN10__cxxabiv120__si_class_type_infoE",
            "_ZTVN10__cxxabiv121__vmi_class_type_infoE", "_ZTVN10__cxxabiv119__pointer_type_infoE",
            "_ZTISt9exception", "_ZTVSt9exception", "_ZNKSt9exception4whatEv",
            "_ZNSt9exceptionD0Ev", "_ZNSt9exceptionD1Ev", "_ZNSt9exceptionD2Ev",
            "_ZTISt9bad_alloc", "_ZTVSt9bad_alloc", "_ZTISt8bad_cast", "_ZTISt10bad_typeid",
            // uOS++ IIIe SMP RTOS C ABI
            "agy_mutex_create", "agy_mutex_destroy", "agy_mutex_lock", "agy_mutex_try_lock", "agy_mutex_unlock",
            "agy_cond_create", "agy_cond_destroy", "agy_cond_wait", "agy_cond_signal", "agy_cond_broadcast",
            "agy_sem_create", "agy_sem_destroy", "agy_sem_post", "agy_sem_wait", "agy_sem_try_wait",
            "agy_thread_create", "agy_thread_join", "agy_thread_yield",
            "agy_sleep_ms", "agy_ticks_ms", "agy_core_id",
            // Compiler float/double/EABI helpers
            "__aeabi_f2d", "__aeabi_d2f", "__aeabi_dadd", "__aeabi_dsub", "__aeabi_dmul", "__aeabi_ddiv",
            "__aeabi_ui2d", "__aeabi_i2d", "__aeabi_i2f", "__aeabi_ui2f", "__aeabi_fadd", "__aeabi_fmul",
            "__aeabi_fsub", "__aeabi_fdiv", "__aeabi_fcmplt", "__aeabi_fcmpgt", "__aeabi_fcmple", "__aeabi_fcmpge",
            "__aeabi_dcmplt", "__aeabi_dcmpgt", "__aeabi_dcmple", "__aeabi_dcmpge",
            "__aeabi_memcpy", "__aeabi_memcpy4", "__aeabi_memcpy8",
            "__aeabi_memmove", "__aeabi_memmove4", "__aeabi_memmove8",
            "__aeabi_memset", "__aeabi_memset4", "__aeabi_memset8",
            "__aeabi_memclr", "__aeabi_memclr4", "__aeabi_memclr8",
            "__extendsfdf2", "__truncdfsf2", "__adddf3", "__subdf3", "__muldf3", "__divdf3",
            "__floatunsidf", "__floatsidf", "__floatsisf", "__floatunsisf",
            "__addsf3", "__subsf3", "__mulsf3", "__divsf3",
            "__gtsf2", "__ltsf2", "__gesf2", "__lesf2", "__gtdf2", "__ltdf2", "__gedf2", "__ledf2",
        };
        for (uint32_t i = 0; i < sizeof(kSyms) / sizeof(kSyms[0]); ++i) {
            if (nm == kSyms[i]) {
                const uint32_t base = 0x10002000u + i * 0x20u;
                const bool is_data = (nm.rfind("_ZTV", 0) == 0 || nm.rfind("_ZTI", 0) == 0);
                out = (m == agy::reloc::kMachineArm && !is_data) ? (base | 1u) : base;
                return true;
            }
        }
        return false;
    };

    agy::reloc::loader_config cfg{};
    cfg.machine              = machine;
    cfg.share_va_base        = 0x61B01000u;
    cfg.share_va_end         = 0x61F00000u;
    cfg.asid_veneer_va       = 0x61B00000u;
    cfg.unresolved_trap_addr = trap_exec;
    cfg.veneer_sram_buf      = veneer_sram;
    cfg.veneer_words_buf     = g_veneer_words;
    cfg.veneer_run_base      = kVeneerRunBase;
    cfg.app_globals_run_base = 0x20010000u;
    cfg.flash                = &fstore;
    cfg.catalog              = sd.ops();
    cfg.runtime              = agy::reloc::runtime_resolver{rt_find, &machine};
    cfg.tlb                  = tlb_env.hooks();

    agy::reloc::loader_engine eng;
    CHECK(eng.init(cfg), "complex loader init");

    // 1. Load app_mt_cpp -> transitively discovers libcompute AND libbroker (topological order!)
    agy::reloc::app_instance* a1 = nullptr;
    const auto st1 = eng.load_app(app1_name.c_str(), a1, 8192u, 8192u);
    CHECK(st1 == agy::reloc::status::ok && a1 != nullptr, "app_mt_cpp loads cleanly");
    CHECK(a1->nlibs == 2u, "app_mt_cpp attached BOTH single-copy libs (libbroker + libcompute)");
    CHECK(std::string(a1->libs[0]->name()) == brk_name && std::string(a1->libs[1]->name()) == cmp_name,
          "topological dependency order: libbroker BEFORE libcompute!");
    CHECK(eng.stats().shlib_links == 2u && fstore.stats().shlib_count == 2u,
          "each shared library linked exactly ONCE in Flash XIP");

    bool saw_validate_veneer = false;
    bool saw_broker_internal_veneer = false;
    for (uint32_t k = 0u; k < eng.stats().veneers_allocated; ++k) {
        agy::reloc::veneer_info vi{};
        eng.get_veneer_info(k, vi);
        std::string s(vi.name);
        if (s.find("app_validate_job") != std::string::npos) saw_validate_veneer = true;
        if (s.find("RangeError") != std::string::npos || s.find("BoundedQueue") != std::string::npos) {
            saw_broker_internal_veneer = true;
        }
    }
    CHECK(saw_validate_veneer, "libbroker -> app_validate_job bound through Adaptive SRAM Veneer");
    CHECK(!saw_broker_internal_veneer,
          "libcompute -> libbroker templates & RTTI bound directly in Flash XIP (0 veneers!)");

    // Verify C++ exception unwind tables registered for BOTH libs AND app!
    if (machine == agy::reloc::kMachineArm) {
        CHECK(a1->libs[0]->hdr->exidx_count > 0u && a1->libs[1]->hdr->exidx_count > 0u &&
              a1->hdr->exidx_count > 0u,
              "ARM .ARM.exidx tables present in libbroker, libcompute, and app_mt_cpp");
        CHECK(tlb_env.exidx_regs.size() == 3u,
              "all 3 ARM .ARM.exidx tables registered with __gnu_Unwind_Find_exidx");
    } else {
        CHECK(a1->libs[0]->hdr->eh_frame_bytes > 4u && a1->libs[1]->hdr->eh_frame_bytes > 4u &&
              a1->hdr->eh_frame_bytes > 4u,
              "RISC-V DWARF .eh_frame tables preserved in libbroker, libcompute, and app_mt_cpp");
        CHECK(tlb_env.eh_frame_regs.size() == 3u,
              "all 3 RISC-V .eh_frame tables registered with __register_frame_info");
        const auto& h = *a1->libs[0]->hdr;
        const uint8_t* ep = fstore.xip_ptr(a1->libs[0]->extent_off + h.code_off + h.eh_frame_off);
        const uint32_t term = agy::reloc::rd32_le(ep + h.eh_frame_bytes - 4u);
        CHECK(term == 0u, "RISC-V .eh_frame ends with exact 0x00000000 DWARF terminator in Flash!");
    }

    // 2. Concurrently load app_mt_cpp2 -> shares EXACT SAME Flash copies of libbroker & libcompute!
    agy::reloc::app_instance* a2 = nullptr;
    const auto st2 = eng.load_app(app2_name.c_str(), a2, 8192u, 8192u);
    CHECK(st2 == agy::reloc::status::ok && a2 != nullptr, "app_mt_cpp2 loads concurrently");
    CHECK(a2->libs[0] == a1->libs[0] && a2->libs[1] == a1->libs[1],
          "app_mt_cpp2 shares EXACT SAME single Flash copies of libbroker & libcompute!");
    CHECK(a2->libs[0]->refcount == 2u && a2->libs[1]->refcount == 2u, "both libs refcount == 2");
    CHECK(eng.stats().shlib_links == 2u, "0 duplicate shared-lib Flash links!");
    CHECK(eng.stats().veneers_mode_b >= 1u,
          "app_validate_job veneer auto-upgraded to Mode B (per-ASID) for concurrent apps!");

    // 3. Unload app_mt_cpp while app_mt_cpp2 stays running -> libs stay registered!
    eng.unload_app(a1);
    if (machine == agy::reloc::kMachineArm) {
        CHECK(tlb_env.exidx_regs.size() == 3u,
              "shared libs' .ARM.exidx stay registered while app_mt_cpp2 is still active!");
    } else {
        CHECK(tlb_env.eh_frame_regs.size() == 3u,
              "shared libs' .eh_frame stay registered while app_mt_cpp2 is still active!");
    }
    CHECK(eng.stats().veneers_mode_b == 0u,
          "veneers auto-collapsed back to Mode A (~12 ns) for remaining app_mt_cpp2");

    // 4. Unload app_mt_cpp2 -> all unwind registrations & TLB spaces cleaned up!
    eng.unload_app(a2);
    CHECK(tlb_env.spaces_alive == 0u, "all TLB spaces freed");
    CHECK(tlb_env.exidx_regs.empty() && tlb_env.eh_frame_regs.empty(),
          "all ARM .ARM.exidx & RISC-V .eh_frame registrations cleanly unregistered at refcount 0");

    eng.shutdown();
    std::printf("  -> %s complex C++20 stats: shlib_links=%u app_links=%u veneers=%u (modeA=%u) "
                "sym_lookups=%u avg_probes=%.2f\n",
                label, eng.stats().shlib_links, eng.stats().app_links,
                eng.stats().veneers_allocated, eng.stats().veneers_mode_a,
                eng.stats().sym_lookups,
                eng.stats().sym_lookups
                    ? (double(eng.stats().sym_probes) / double(eng.stats().sym_lookups))
                    : 0.0);
}

// ============================================================================
// Test 8: Interactive UART Shell CLI (ls, rm <name|*>, run, demo, ps, libs,
//         mem, flash-clear) on simulated microSD + Flash XIP + agy::reloc!
// ============================================================================
void test_interactive_shell(const std::string& dir) {
    std::printf("[Test 8] agy_shell CLI: ls, rm (<name>, *.elf, *), run, demo, ps, libs, mem, flash-clear\n");

    // 1. Glob matcher edge cases
    CHECK(agy::shell_glob_match_ci("*", "anything.elf"), "glob * matches all");
    CHECK(agy::shell_glob_match_ci("*.ELF", "app_alpha-arm.elf"), "glob *.ELF is case-insensitive");
    CHECK(agy::shell_glob_match_ci("app_*-arm.elf", "app_mt_cpp-arm.elf"), "glob app_*-arm.elf matches");
    CHECK(!agy::shell_glob_match_ci("*.lib", "app_alpha-arm.elf"), "glob *.lib rejects .elf");
    CHECK(agy::shell_glob_match_ci("lib???.lib", "libdsp.lib"), "glob ? single-char wildcard");

    sim_nor_flash nor(1024 * 1024);
    agy::flash_store fstore;
    CHECK(fstore.init(nor.ops(), 1024 * 1024, 0xA6700008u), "shell test flash init");

    sim_sd_catalog sd;
    CHECK(sd.add_disk_file("libdsp-arm.lib",    dir + "/libdsp-arm.lib"),    "shell sd: libdsp");
    CHECK(sd.add_disk_file("app_alpha-arm.elf", dir + "/app_alpha-arm.elf"), "shell sd: app_alpha");
    CHECK(sd.add_disk_file("app_beta-arm.elf",  dir + "/app_beta-arm.elf"),  "shell sd: app_beta");
    CHECK(sd.add_disk_file("app_gamma-arm.elf", dir + "/app_gamma-arm.elf"), "shell sd: app_gamma");

    sim_tlb_env tlb_env;
    alignas(16) uint8_t veneer_sram[agy::reloc::kMaxVeneerSlots * agy::reloc::kVeneerStride]{};
    uint16_t machine = agy::reloc::kMachineArm;
    auto rt_find = [](void*, std::string_view nm, uint32_t& out) noexcept -> bool {
        static const char* kSyms[] = {
            "printf", "puts", "tlb_vmalloc", "tlb_vfree",
            "_Znwj", "_ZdlPv", "_ZdlPvj", "__cxa_pure_virtual",
            "__aeabi_f2d", "__aeabi_d2f", "__aeabi_dadd", "__aeabi_ddiv",
            "__aeabi_ui2d", "__aeabi_fadd", "__aeabi_fmul", "memcpy", "memset",
        };
        for (uint32_t i = 0; i < sizeof(kSyms) / sizeof(kSyms[0]); ++i) {
            if (nm == kSyms[i]) { out = (0x10002000u + i * 0x20u) | 1u; return true; }
        }
        return false;
    };

    agy::reloc::loader_config cfg{};
    cfg.machine              = machine;
    cfg.share_va_base        = 0x61B01000u;
    cfg.share_va_end         = 0x61F00000u;
    cfg.asid_veneer_va       = 0x61B00000u;
    cfg.unresolved_trap_addr = 0x10001235u;
    cfg.veneer_sram_buf      = veneer_sram;
    cfg.veneer_words_buf     = g_veneer_words;
    cfg.veneer_run_base      = 0x20008000u;
    cfg.app_globals_run_base = 0x20010000u;
    cfg.flash                = &fstore;
    cfg.catalog              = sd.ops();
    cfg.runtime              = agy::reloc::runtime_resolver{rt_find, nullptr};
    cfg.tlb                  = tlb_env.hooks();

    agy::reloc::loader_engine eng;
    CHECK(eng.init(cfg), "shell loader init");

    struct sh_ctx_t {
        sim_sd_catalog*            sd;
        agy::reloc::loader_engine* eng;
        std::string                out;
        bool                       mem_called{false};
        bool                       saw_mode_b_in_demo{false};
        uint32_t                   ps_during_demo{0};
        std::vector<std::string>   last_app_argv;
        std::vector<std::string>   last_lib_names;
        agy::flash_store*          fstore{nullptr};
    } sctx{&sd, &eng, {}, false, false, 0, {}, {}};

    agy::shell_env env{};
    env.machine = machine;
    env.loader  = &eng;
    env.flash   = &fstore;
    env.ctx     = &sctx;
    env.write_str = [](void* c, const char* s) noexcept {
        static_cast<sh_ctx_t*>(c)->out += s;
    };
    env.sd_list = [](void* c, void (*cb)(const char*, uint32_t, void*), void* u) noexcept -> bool {
        auto* sc = static_cast<sh_ctx_t*>(c);
        for (const auto& f : sc->sd->files) {
            cb(f.name.c_str(), static_cast<uint32_t>(f.bytes.size()), u);
        }
        return true;
    };
    env.sd_remove = [](void* c, const char* nm) noexcept -> int {
        auto* sc = static_cast<sh_ctx_t*>(c);
        for (auto it = sc->sd->files.begin(); it != sc->sd->files.end(); ++it) {
            if (it->name == nm) {
                sc->sd->files.erase(it);
                return 0;
            }
        }
        return -2;
    };
    env.run_app = [](void* c, const char* nm, int app_argc, char** app_argv,
                     int lib_count, char** lib_names) noexcept -> int {
        auto* sc = static_cast<sh_ctx_t*>(c);
        sc->last_app_argv.clear();
        for (int i = 0; i < app_argc && app_argv; ++i) sc->last_app_argv.emplace_back(app_argv[i]);
        sc->last_lib_names.clear();
        for (int i = 0; i < lib_count && lib_names; ++i) sc->last_lib_names.emplace_back(lib_names[i]);
        agy::reloc::app_instance* app = nullptr;
        if (sc->eng->load_app(nm, app, 4096u, 4096u, lib_count, lib_names) != agy::reloc::status::ok) return -1;
        sc->eng->unload_app(app);
        return 0;
    };
    env.run_concurrent = [](void* c, const char* a1, const char* a2) noexcept -> int {
        auto* sc = static_cast<sh_ctx_t*>(c);
        agy::reloc::app_instance *p1 = nullptr, *p2 = nullptr;
        if (sc->eng->load_app(a1, p1, 4096u, 4096u) != agy::reloc::status::ok) return -1;
        if (sc->eng->load_app(a2, p2, 4096u, 4096u) != agy::reloc::status::ok) {
            sc->eng->unload_app(p1);
            return -1;
        }
        sc->ps_during_demo     = sc->eng->active_app_count();
        sc->saw_mode_b_in_demo = (sc->eng->stats().veneers_mode_b > 0u);
        sc->eng->unload_app(p1);
        sc->eng->unload_app(p2);
        return 0;
    };
    env.print_mem = [](void* c) noexcept {
        static_cast<sh_ctx_t*>(c)->mem_called = true;
    };

    // 2. Test help, ls, ls *.lib, mem, ps
    CHECK(agy::shell_exec_line(env, "help") == 0 && sctx.out.find("flash-clear") != std::string::npos,
          "help prints command table");
    sctx.out.clear();
    CHECK(agy::shell_exec_line(env, "ls") == 0 && sctx.out.find("4 file(s)") != std::string::npos,
          "ls lists all 4 SD files");
    sctx.out.clear();
    CHECK(agy::shell_exec_line(env, "ls *.lib") == 0 && sctx.out.find("1 file(s)") != std::string::npos,
          "ls *.lib filters to 1 library");
    CHECK(agy::shell_exec_line(env, "mem") == 0 && sctx.mem_called, "mem invokes telemetry callback");
    sctx.out.clear();
    CHECK(agy::shell_exec_line(env, "ps") == 0 && sctx.out.find("idle") != std::string::npos,
          "ps reports idle when no apps active");

    // 3. Test `run app_alpha` (short name auto-resolved to app_alpha-arm.elf!) & `libs`
    CHECK(agy::shell_exec_line(env, "run app_alpha") == 0, "run app_alpha auto-resolves & loads");
    CHECK(sctx.last_app_argv == std::vector<std::string>{"app_alpha"} && sctx.last_lib_names.empty(),
          "run app_alpha: 1 arg, 0 libs");

    // 3b. Test execution parameters `p1 p2...` vs parenthesized libs `(lib1, lib2, ...)`!
    using svec = std::vector<std::string>;
    CHECK((agy::shell_exec_line(env, "run app_alpha p1 p2 --flag (libdsp)") == 0 &&
           sctx.last_app_argv == svec{"app_alpha", "p1", "p2", "--flag"} &&
           sctx.last_lib_names == svec{"libdsp"}),
          "run app p1 p2 --flag (libdsp): cleanly splits main() params from libs");
    CHECK((agy::shell_exec_line(env, "run app_alpha (libdsp, libextra)") == 0 &&
           sctx.last_app_argv == svec{"app_alpha"} &&
           sctx.last_lib_names == svec{"libdsp", "libextra"}),
          "run app (lib1, lib2): no params, comma-separated libs");
    CHECK((agy::shell_exec_line(env, "app_alpha p1 p2 (libdsp)") == 0 &&
           sctx.last_app_argv == svec{"app_alpha", "p1", "p2"} &&
           sctx.last_lib_names == svec{"libdsp"}),
          "direct shorthand: app p1 p2 (libdsp) without 'run'");
    CHECK((agy::shell_exec_line(env, "app_alpha (libdsp)") == 0 &&
           sctx.last_app_argv == svec{"app_alpha"} &&
           sctx.last_lib_names == svec{"libdsp"}),
          "direct shorthand: app (libdsp) with no params");
    CHECK((agy::shell_exec_line(env, "app_alpha(libdsp, lib2)") == 0 &&
           sctx.last_app_argv == svec{"app_alpha"} &&
           sctx.last_lib_names == svec{"libdsp", "lib2"}),
          "direct shorthand: app(lib1, lib2) with no space before '('");
    CHECK((agy::shell_exec_line(env, "app_alpha libdsp") == 0 &&
           sctx.last_app_argv == svec{"app_alpha", "libdsp"} &&
           sctx.last_lib_names.empty()),
          "unparenthesized token after app stays a main() param, NOT a library!");
    CHECK(agy::shell_exec_line(env, "run app_alpha (libdsp") != 0 &&
          agy::shell_exec_line(env, "run app_alpha libdsp)") != 0 &&
          agy::shell_exec_line(env, "run app_alpha (libdsp) extra") != 0 &&
          agy::shell_exec_line(env, "no_such_cmd (libdsp)") != 0,
          "malformed () syntax and unknown commands are cleanly rejected");

    sctx.out.clear();
    CHECK(agy::shell_exec_line(env, "libs") == 0 &&
          sctx.out.find("libdsp-arm.lib") != std::string::npos &&
          sctx.out.find("ModeA(12ns)") != std::string::npos,
          "libs prints single-copy Flash XIP shlib & Mode A veneers");

    // 3c. The report of `run -p`: addresses of the app and its library, and the caches
    {
        static bool s_want;
        s_want           = false;
        env.report_loads = [](void*, bool on) noexcept { s_want = on; };
        auto run_app     = env.run_app;
        env.run_app      = [](void* c, const char* nm, int, char**, int, char**) noexcept -> int {
            auto* sc = static_cast<sh_ctx_t*>(c);
            agy::reloc::app_instance* app = nullptr;
            if (sc->eng->load_app(nm, app, 4096u, 4096u) != agy::reloc::status::ok) return -1;
            agy::load_report_env re{};
            re.ctx     = c;
            re.write   = [](void* u, const char* s) noexcept { static_cast<sh_ctx_t*>(u)->out += s; };
            re.page_of = [](void*, uint32_t va) noexcept {
                agy::page_place p{};
                p.where = (va & 0x1000u) ? agy::page_place::sram : agy::page_place::not_read;
                p.real  = 0x20030000u;
                return p;
            };
            if (s_want) agy::print_load_report(*sc->fstore, *app, sc->eng->last_load(), re);
            sc->eng->unload_app(app);
            return 0;
        };
        sctx.fstore = &fstore;
        sctx.out.clear();
        CHECK(agy::shell_exec_line(env, "run app_alpha") == 0 && sctx.out.empty(), "run without -p prints no addresses");
        CHECK(agy::shell_exec_line(env, "run -p app_alpha") == 0 && !s_want, "run -p");
        char line[96];
        const auto* lib = eng.find_shlib("libdsp-arm.lib");
        CHECK(lib != nullptr, "libdsp is known");
        if (lib) {
            std::snprintf(line, sizeof(line), "Flash 0x%08lX, %lu bytes", static_cast<unsigned long>(lib->hdr->code_run),
                          static_cast<unsigned long>(lib->hdr->code_bytes));
            CHECK(sctx.out.find("lib libdsp-arm.lib: Flash cache hit") != std::string::npos &&
                  sctx.out.find(line) != std::string::npos, "the report has the code of the library");
            std::snprintf(line, sizeof(line), "virtual 0x%08lX, %lu bytes", static_cast<unsigned long>(lib->hdr->data_run),
                          static_cast<unsigned long>(lib->hdr->share_bytes));
            CHECK(lib->hdr->share_bytes == 0u || (sctx.out.find(line) != std::string::npos &&
                  sctx.out.find("real SRAM 0x20030000") != std::string::npos), "and its data, virtual and real");
        }
        CHECK(sctx.out.find("app app_alpha-arm.elf: Flash cache hit") != std::string::npos &&
              sctx.out.find("2 of 2 found") != std::string::npos, "the report has the app and the Flash cache");
        CHECK(agy::shell_exec_line(env, "flash-clear") == 0, "flash-clear before the cold report");
        sctx.out.clear();
        CHECK(agy::shell_exec_line(env, "run -p app_alpha") == 0 &&
              sctx.out.find("lib libdsp-arm.lib: linked now") != std::string::npos &&
              sctx.out.find("0 of 2 found") != std::string::npos, "the report after a first load: both linked now");
        env.run_app = run_app;
    }

    // 4. Test concurrent `demo` (default app_alpha + app_beta)
    CHECK(agy::shell_exec_line(env, "demo") == 0, "demo runs concurrently");
    CHECK(sctx.ps_during_demo == 2u && sctx.saw_mode_b_in_demo,
          "demo had 2 active apps concurrently with Mode B per-ASID veneers!");

    // 5. Test `flash-clear` refused while an app is active, succeeds when idle!
    agy::reloc::app_instance* held = nullptr;
    CHECK(eng.load_app("app_alpha-arm.elf", held, 4096u, 4096u) == agy::reloc::status::ok,
          "hold app_alpha active");
    sctx.out.clear();
    CHECK(agy::shell_exec_line(env, "ps") == 0 && sctx.out.find("app_alpha-arm.elf") != std::string::npos,
          "ps lists active app_alpha-arm.elf");
    CHECK(agy::shell_exec_line(env, "flash-clear") != 0,
          "flash-clear safely refused while app is active");
    eng.unload_app(held);

    CHECK(agy::shell_exec_line(env, "flash-clear") == 0, "flash-clear succeeds when idle");
    CHECK(fstore.stats().shlib_count == 0u && fstore.stats().app_count == 0u &&
          eng.stats().veneers_allocated == 0u,
          "flash-clear wiped Flash store & loader cache cleanly");

    // 6. Test `rm`: exact name -> glob (*.elf) -> wildcard (*)
    CHECK(agy::shell_exec_line(env, "rm app_gamma-arm.elf") == 0 && sd.files.size() == 3u,
          "rm <exact name> deleted app_gamma-arm.elf (3 files remain)");
    CHECK(agy::shell_exec_line(env, "rm nonexistent.elf") != 0 && sd.files.size() == 3u,
          "rm <missing> returns error without deleting anything");
    CHECK(agy::shell_exec_line(env, "rm *.elf") == 0 && sd.files.size() == 1u &&
          sd.files[0].name == "libdsp-arm.lib",
          "rm *.elf deleted all remaining .elf apps while keeping libdsp-arm.lib!");
    CHECK(agy::shell_exec_line(env, "rm *") == 0 && sd.files.empty(),
          "rm * deleted all remaining files from microSD!");
    CHECK(agy::shell_exec_line(env, "rm *") != 0,
          "rm * on empty microSD cleanly reports no matches");

    eng.shutdown();
    CHECK(agy::global_mem().stats().sram_used_bytes == 0u &&
          agy::global_mem().stats().ext_used_bytes == 0u,
          "zero SRAM and zero PSRAM leaks after shell test");
}

// ============================================================================
// Test 10: faults found in the analysis of 1 January 2027, one check each
// ============================================================================
namespace regress {

using namespace agy::reloc;

uint32_t g_shift = 0u; // where "this firmware" has its functions

bool rt_find(void* ctx, std::string_view nm, uint32_t& out) noexcept {
    static std::map<std::string, uint32_t> known;
    const uint16_t m = ctx ? *static_cast<const uint16_t*>(ctx) : kMachineArm;
    const std::string s(nm);
    for (const char* own : {"app_", "broker", "compute", "dsp", "AppBase", "lib_", "make_lib", "pair", "many", "4work", "_read_var", "_add_var", "_word_at", "_add_at"}) {
        if (s.find(own) != std::string::npos) return false; // of a module, not of the firmware
    }
    auto it = known.find(s);
    if (it == known.end()) it = known.emplace(s, 0x10002000u + static_cast<uint32_t>(known.size()) * 0x20u).first;
    const bool is_data = (s.rfind("_ZTV", 0) == 0 || s.rfind("_ZTI", 0) == 0);
    out = (it->second + g_shift) | ((m == kMachineArm && !is_data) ? 1u : 0u);
    return true;
}

std::vector<std::string> not_named; // What the loader told about

struct rig {
    sim_nor_flash    nor{1024u * 1024u};
    agy::flash_store store;
    sim_sd_catalog   sd;
    sim_tlb_env      tlb;
    alignas(16) uint8_t veneers[kMaxVeneerSlots * kVeneerStride]{};
    uint16_t         machine{kMachineArm};
    loader_engine    eng;

    void boot(uint32_t build_id, uint16_t mach = kMachineArm, uint32_t globals = 0x20010000u) {
        machine = mach;
        store.init(nor.ops(), 1024u * 1024u, build_id);
        loader_config c{};
        c.machine              = mach;
        c.share_va_base        = 0x6F001000u;
        c.share_va_end         = 0x6FF00000u;
        c.asid_veneer_va       = 0x6F000000u;
        c.unresolved_trap_addr = (mach == kMachineArm) ? 0x10001235u : 0x10001234u;
        c.veneer_sram_buf      = veneers;
        c.veneer_words_buf     = g_veneer_words;
        c.veneer_run_base      = 0x20008000u;
        c.app_globals_run_base = globals;
        c.flash                = &store;
        c.catalog              = sd.ops();
        c.runtime              = runtime_resolver{rt_find, &machine};
        c.not_named            = [](const char* lib) noexcept { not_named.push_back(lib); };
        c.tlb                  = tlb.hooks();
        eng.init(c);
    }
    // Words of the linked code that are addresses in [lo, hi).
    uint32_t words(const flash_obj_header& h, uint32_t ext, uint32_t lo, uint32_t hi) const {
        uint32_t n = 0u;
        for (uint32_t o = 0u; o + 4u <= h.code_bytes; o += 2u) {
            const uint32_t v = rd32_le(nor.mem.data() + ext + h.code_off + o);
            if (v >= lo && v < hi) ++n;
        }
        return n;
    }
};

void run(const std::string& dir) {
    std::printf("[Test 10] new firmware, changed library, variables of the app, flash buffer\n");
    alignas(4096) static uint8_t arena[512 * 1024];
    agy::global_mem().init(arena, sizeof(arena), 64u, nullptr, 0u);
    app_instance* app = nullptr;
    {
        static rig g;
        g_shift = 0u;
        for (const char* f : {"libdsp-arm.lib", "app_alpha-arm.elf"}) CHECK(g.sd.add_disk_file(f, dir + "/" + f), f);
        g.boot(1u);
        CHECK(g.eng.load_app("app_alpha-arm.elf", app) == status::ok, "app_alpha with the first firmware");
        CHECK(app && g.words(*app->hdr, app->extent_off, 0x10002000u, 0x10004000u) > 0u, "it calls the first firmware");
        g.eng.unload_app(app);
        g_shift = 0x4000u;
        g.boot(2u);
        CHECK(g.eng.load_app("app_alpha-arm.elf", app) == status::ok && !app->cache_hit, "new firmware: app linked again");
        CHECK(app && g.words(*app->hdr, app->extent_off, 0x10002000u, 0x10004000u) == 0u, "app: no address of the old firmware");
        const auto* sh = g.eng.find_shlib("libdsp-arm.lib");
        CHECK(sh && g.words(*sh->hdr, sh->extent_off, 0x10002000u, 0x10004000u) == 0u, "library: no address of the old firmware");
        g.eng.unload_app(app);
        g.boot(2u);
        CHECK(g.eng.load_app("app_alpha-arm.elf", app) == status::ok && app->cache_hit, "same firmware: from the flash");
        g.eng.unload_app(app);
        g_shift = 0u;
        CHECK(agy::runtime_abi_id(0x20008000u) != agy::runtime_abi_id(0x20009000u), "the firmware's id follows the veneers' place");
    }
    for (int restart = 0; restart < 2; ++restart) {
        static rig rigs[2];
        rig& g = rigs[restart];
        for (const char* f : {"libbroker-arm.lib", "libcompute-arm.lib", "app_mt_cpp-arm.elf"}) CHECK(g.sd.add_disk_file(f, dir + "/" + f), f);
        g.boot(1u);
        CHECK(g.eng.load_app("app_mt_cpp-arm.elf", app) == status::ok, "app_mt_cpp");
        const auto     old = *g.eng.find_shlib("libbroker-arm.lib")->hdr;
        const auto*    co0 = g.eng.find_shlib("libcompute-arm.lib");
        const uint32_t calls = g.words(*co0->hdr, co0->extent_off, old.code_run, old.code_run + old.code_bytes);
        g.sd.files[0].bytes.push_back(0u); // another libbroker on the card
        app_instance* second = nullptr;
        CHECK(g.eng.load_app("app_mt_cpp-arm.elf", second) == status::ok && g.eng.stats().shlib_links == 2u,
              "libraries of a running app stay as they are");
        g.eng.unload_app(second);
        g.eng.unload_app(app);
        if (restart) g.boot(1u);
        CHECK(g.eng.load_app("app_mt_cpp-arm.elf", app) == status::ok, "app_mt_cpp with the other libbroker");
        const auto* br = g.eng.find_shlib("libbroker-arm.lib");
        const auto* co = g.eng.find_shlib("libcompute-arm.lib");
        CHECK(br && co && br->hdr->code_run != old.code_run, "libbroker linked at another place");
        CHECK(co && g.words(*co->hdr, co->extent_off, br->hdr->code_run, br->hdr->code_run + br->hdr->code_bytes) == calls && calls > 0u,
              "libcompute: all its addresses of libbroker are the new ones");
        g.eng.unload_app(app);
        const uint32_t erases = g.nor.erases;
        CHECK(g.eng.load_app("app_mt_cpp-arm.elf", app) == status::ok && g.nor.erases == erases, "then no flash write");
        g.eng.unload_app(app);
    }
    for (int isa = 0; isa < 2; ++isa) {
        const uint16_t mach = (isa == 0) ? kMachineArm : kMachineRiscv;
        const std::string s = (isa == 0) ? "arm" : "riscv";
        auto g = std::make_unique<rig>();
        for (const std::string& f : {"libvar-" + s + ".lib", "app_var-" + s + ".elf", "app_var2-" + s + ".elf",
                                     "app_var_big-" + s + ".elf", "app_var_sec-" + s + ".elf", "librtti-" + s + ".lib", "app_rtti-" + s + ".elf"}) {
            CHECK(g->sd.add_disk_file(f, dir + "/" + f), f.c_str());
        }
        g->boot(1u, mach);

        // 1. Lib -> App mutable variable (single-copy libvar + concurrent app_var & app_var2 per-ASID isolation!)
        app_instance *a1 = nullptr, *a2 = nullptr;
        CHECK(g->eng.load_app(("app_var-" + s + ".elf").c_str(), a1) == status::ok && a1 != nullptr,
              "Lib->App variable (app_var) loads cleanly via per-ASID tlb-smmu data page");
        CHECK(g->eng.load_app(("app_var2-" + s + ".elf").c_str(), a2) == status::ok && a2 != nullptr,
              "concurrent app_var2 shares exact same single-copy libvar");
        if (a1 && a2) {
            CHECK(a1->libs[0] == a2->libs[0] && a1->libs[0]->refcount == 2u && g->eng.stats().shlib_links == 1u,
                  "libvar linked ONCE and shared concurrently by app_var and app_var2");
            CHECK(a1->hdr->data_map_count == 1u && a2->hdr->data_map_count == 1u &&
                  a1->hdr->data_map_va[0] == 0x6FEFF000u && a2->hdr->data_map_va[0] == 0x6FEFF000u,
                  "both apps pin app_var at identical fixed VA 0x6FEFF000");
            auto* sp1 = static_cast<sim_tlb_space*>(a1->tlb_space);
            auto* sp2 = static_cast<sim_tlb_space*>(a2->tlb_space);
            CHECK(sp1->cow_maps[0x6FEFF000u] == 4096u && sp2->cow_maps[0x6FEFF000u] == 4096u,
                  "both ASIDs map per-ASID data page 0x6FEFF000");
            CHECK(rd32_le(sp1->cow_tpls[0x6FEFF000u]) == 42u && rd32_le(sp2->cow_tpls[0x6FEFF000u]) == 777u,
                  "ASID 1 sees app_var=42 while ASID 2 sees app_var=777 at the SAME VA!");
            g->eng.unload_app(a1);
            g->eng.unload_app(a2);
        }

        // 2. A variable of 3 pages. libvar has 1 page for it: it is linked again, but not while an app runs it.
        app_instance* big = nullptr;
        const std::string big_name = "app_var_big-" + s + ".elf";
        CHECK(g->eng.load_app(("app_var-" + s + ".elf").c_str(), a1) == status::ok, "app_var again");
        CHECK(g->eng.load_app(big_name.c_str(), big) == status::data_import &&
              std::strcmp(g->eng.last_symbol(), "app_var") == 0, "libvar in use with 1 page: refused, with the name");
        g->eng.unload_app(a1);
        const uint32_t links = g->eng.stats().shlib_links;
        CHECK(g->eng.load_app(big_name.c_str(), big) == status::ok && big != nullptr, "3 pages");
        if (big) {
            const uint32_t va = big->hdr->data_map_va[0];
            CHECK(g->eng.stats().shlib_links == links + 1u, "libvar linked again, once");
            CHECK(big->hdr->data_map_count == 1u && big->hdr->data_map_bytes[0] == 12288u && va == 0x6FEFC000u, "its place");
            auto* spb = static_cast<sim_tlb_space*>(big->tlb_space);
            CHECK(spb->cow_maps[va] == 12288u, "mapped with its whole size");
            const uint8_t* t = spb->cow_tpls[va];
            const uint32_t even = rd32_le(t), odd = rd32_le(t + 8);
            bool same = even >= big->hdr->code_run && odd >= big->hdr->code_run && even != odd &&
                        even < big->hdr->code_run + big->hdr->code_bytes && odd < big->hdr->code_run + big->hdr->code_bytes;
            for (uint32_t i = 0u; i < 1400u; ++i) {
                same = same && rd32_le(t + 8u * i) == (i % 2u ? odd : even) && rd32_le(t + 8u * i + 4u) == 2u - i % 2u;
            }
            for (uint32_t i = 11200u; i < 12288u; ++i) same = same && t[i] == 0u;
            CHECK(same, "every pointer and number in all 3 pages");
            CHECK(g->eng.load_app(("app_var-" + s + ".elf").c_str(), a1) == status::ok && a1 &&
                  a1->hdr->data_map_va[0] == va && a1->hdr->data_map_bytes[0] == 4096u, "the small one beside it, same address");
            g->eng.unload_app(a1);
            g->eng.unload_app(big);
        }
        CHECK(g->eng.load_app(("app_var_sec-" + s + ".elf").c_str(), big) == status::data_import &&
              std::strcmp(g->eng.last_symbol(), "app_var") == 0,
              "a variable inside a section with others is refused, with the name");

        // 3. Lib -> App RTTI (_ZTI7AppBase): dynamic_cast + cross-boundary throw/catch!
        app_instance* ar = nullptr;
        CHECK(g->eng.load_app(("app_rtti-" + s + ".elf").c_str(), ar) == status::ok && ar != nullptr,
              "Lib->App RTTI (app_rtti) loads cleanly via per-ASID tlb-smmu data page");
        if (ar) {
            CHECK(ar->hdr->data_map_count == 1u && ar->hdr->data_map_va[0] == 0x6FEFB000u,
                  "_ZTI7AppBase pinned at next free per-ASID data page 0x6FEFB000");
            auto* spr = static_cast<sim_tlb_space*>(ar->tlb_space);
            CHECK(spr->cow_maps[0x6FEFB000u] == 4096u &&
                  rd32_le(spr->cow_tpls[0x6FEFB000u] + 0) != 0u &&
                  rd32_le(spr->cow_tpls[0x6FEFB000u] + 4) != 0u,
                  "_ZTI7AppBase relocated cleanly inside its Flash template page");
            g->eng.unload_app(ar);
        }

        // 4. Warm reboot preserves kImportIsData slots -> 0 Flash erases on reload!
        g->boot(1u, mach);
        const uint32_t erases0 = g->nor.erases;
        CHECK(g->eng.load_app(("app_var-" + s + ".elf").c_str(), a1) == status::ok && a1 && a1->cache_hit,
              "warm reboot: app_var cache hit with persisted data_map");
        CHECK(g->eng.load_app(("app_rtti-" + s + ".elf").c_str(), ar) == status::ok && ar && ar->cache_hit,
              "warm reboot: app_rtti cache hit with persisted data_map");
        CHECK(g->nor.erases == erases0, "warm reboot reload performs 0 Flash erases");
        if (a1) g->eng.unload_app(a1);
        if (ar) g->eng.unload_app(ar);
        CHECK(g->eng.active_app_count() == 0u && g->tlb.spaces_alive == 0u &&
              agy::global_mem().stats().sram_used_bytes == 0u,
              "nothing left behind");
    }
    {
        // The same app several times at once, each at its own address (as on the board).
        static rig g;
        for (const char* f : {"libdsp-arm.lib", "app_alpha-arm.elf", "app_beta-arm.elf"}) CHECK(g.sd.add_disk_file(f, dir + "/" + f), f);
        g.boot(1u, kMachineArm, 0u);
        app_instance* t[3]{};
        for (auto& a : t) CHECK(g.eng.load_app("app_alpha-arm.elf", a) == status::ok && a, "app_alpha three times");
        std::vector<uint8_t> was[3];
        for (int i = 0; i < 3; ++i) {
            const uint8_t* c = g.store.xip_ptr(t[i]->extent_off);
            was[i].assign(c, c + t[i]->hdr->code_off + t[i]->hdr->code_bytes);
        }
        CHECK(t[0]->extent_off != t[1]->extent_off && t[1]->extent_off != t[2]->extent_off && t[0]->extent_off != t[2]->extent_off &&
              t[0]->sram_globals != t[1]->sram_globals && t[0]->hdr->data_run != t[1]->hdr->data_run, "each has its own copy and variables");
        app_instance* other = nullptr;
        CHECK(g.eng.load_app("app_beta-arm.elf", other) == status::ok && other, "another app is linked meanwhile");
        bool whole = true;
        for (int i = 0; i < 3; ++i) whole = whole && std::memcmp(was[i].data(), g.store.xip_ptr(t[i]->extent_off), was[i].size()) == 0;
        CHECK(whole, "no copy that runs is written over");
        if (other) g.eng.unload_app(other);
        for (auto& a : t) g.eng.unload_app(a);
        for (int round = 0; round < 3; ++round) { // alone, two together, alone
            const uint32_t links = g.eng.stats().app_links;
            CHECK(g.eng.load_app("app_alpha-arm.elf", t[0]) == status::ok && g.eng.load_app("app_alpha-arm.elf", t[1]) == status::ok, "twice");
            g.eng.unload_app(t[1]);
            g.eng.unload_app(t[0]);
            CHECK(round == 0 || g.eng.stats().app_links == links, "the second time nothing is linked");
        }
        CHECK(agy::global_mem().stats().sram_used_bytes == 0u, "nothing left behind");
    }
    {
        // A card that holds many other libraries, listed before the one needed.
        static rig g;
        for (int i = 0; i < 20; ++i) {
            char other[24];
            std::snprintf(other, sizeof(other), "other%02d-arm.lib", i % 100);
            CHECK(g.sd.add_disk_file(other, dir + "/libvar-arm.lib"), other);
        }
        for (const char* f : {"libdsp-arm.lib", "app_alpha-arm.elf"}) CHECK(g.sd.add_disk_file(f, dir + "/" + f), f);
        g.boot(1u);
        CHECK(g.eng.load_app("app_alpha-arm.elf", app) == status::ok, "the library is found after 20 others on the card");
        if (app) g.eng.unload_app(app);
    }
    {
        // SRAM full, PSRAM free: what is programmed must still never come from PSRAM.
        static std::vector<uint8_t> psram(8u * 1024u * 1024u);
        static uint32_t from_psram;
        from_psram = 0u;
        static rig g;
        for (const char* f : {"libdsp-arm.lib", "app_alpha-arm.elf"}) CHECK(g.sd.add_disk_file(f, dir + "/" + f), f);
        for (uint32_t keep_kb = 4u; keep_kb <= 64u; keep_kb += 4u) {
            agy::global_mem().init(arena, sizeof(arena), 64u, psram.data(), static_cast<uint32_t>(psram.size()));
            std::memset(g.nor.mem.data(), 0xFF, g.nor.mem.size());
            g.boot(1u);
            auto ops = g.nor.ops();
            static agy::flash_ops inner;
            inner = ops;
            ops.program_page = [](void* c, uint32_t off, const uint8_t* src, uint32_t len) noexcept -> bool {
                if (src >= psram.data() && src < psram.data() + psram.size()) ++from_psram;
                return inner.program_page(c, off, src, len);
            };
            g.store.init(ops, 1024u * 1024u, 1u);
            void* hog = agy::global_mem().alloc((448u - keep_kb) * 1024u, 8u, agy::mem_tier::sram_only);
            CHECK(hog != nullptr, "fill the SRAM");
            if (g.eng.load_app("app_alpha-arm.elf", app) == status::ok) g.eng.unload_app(app);
            agy::global_mem().free(hog);
        }
        CHECK(from_psram == 0u, "the flash is never programmed from PSRAM");
    }
}

// Three libraries that need each other: libpair_a <-> libpair_b, and a ring with libpair_c.
struct pair_rig : rig {
    std::string s;
    pair_rig(const std::string& dir, const std::string& isa) : s(isa) {
        for (const std::string& f : {lib('a'), lib('b'), lib('c'), app(""), app("2")}) CHECK(sd.add_disk_file(f, dir + "/" + f), f.c_str());
    }
    std::string lib(char c) const { return std::string("libpair_") + c + "-" + s + ".lib"; }
    std::string app(const char* n) const { return std::string("app_pair") + n + "-" + s + ".elf"; }
    uint32_t addr(char l, const char* sym) {
        uint32_t    a  = 0u;
        const auto* sh = eng.find_shlib(lib(l).c_str());
        return sh && eng.find_obj_export(*sh->hdr, sh->extent_off, sym, a) ? a : 0u;
    }
    uint32_t word(uint32_t at) const { // of the linked code, in the flash
        constexpr uint32_t base = sim_nor_flash::kRunBase;
        return at >= base && at - base + 4u <= nor.mem.size() ? rd32_le(nor.mem.data() + (at - base)) : 0u;
    }
    // Every address that one library has of another is the right one.
    bool right() {
        bool ok = addr('b', "_ZN4pair7b_totalE") != 0u && addr('a', "_ZN4pair7a_tableE") != 0u;
        ok = ok && word(addr('a', "_ZN4pair8a_sees_bE")) == addr('b', "_ZN4pair7b_totalE");
        ok = ok && word(addr('b', "_ZN4pair8b_sees_aE")) == addr('a', "_ZN4pair7a_tableE") + 4u * 2999u;
        // Third word of the type information of a class: the one of its base class.
        ok = ok && word(addr('b', "_ZTIN4pair4LeafE") + 8u) == addr('a', "_ZTIN4pair4NodeE");
        ok = ok && word(addr('c', "_ZTIN4pair3TipE") + 8u) == addr('b', "_ZTIN4pair4LeafE");
        for (const char* one : {"_ZN4pair11shared_onceE", "_ZZN4pair7counterEvE1n"}) {
            ok = ok && addr('a', one) != 0u && addr('a', one) == addr('b', one);
        }
        ok = ok && addr('a', "_ZTIN4pair3BoxIlEE") != 0u && addr('a', "_ZTIN4pair3BoxIlEE") == addr('b', "_ZTIN4pair3BoxIlEE");
        uint32_t lo[3], hi[3];
        for (int i = 0; i < 3; ++i) {
            const auto* sh = eng.find_shlib(lib(static_cast<char>('a' + i)).c_str());
            if (!sh) return false;
            lo[i] = sh->hdr->data_run;
            hi[i] = lo[i] + sh->hdr->share_bytes;
            const auto* e = store.find_by_name(agy::flash_kind::shlib, machine, sh->name());
            ok = ok && e && e->extent_off == sh->extent_off && e->generation == sh->generation && !sh->linking;
            for (int k = 0; k < i; ++k) ok = ok && (hi[k] <= lo[i] || hi[i] <= lo[k]);
        }
        return ok;
    }
    status load(const char* n, app_instance*& a) { return eng.load_app(app(n).c_str(), a); }
    bool   once(const char* n) { // loads, looks, unloads
        app_instance* a  = nullptr;
        const bool    ok = load(n, a) == status::ok && a && a->nlibs == 3u && right();
        if (a) eng.unload_app(a);
        return ok;
    }
};

void pairs(const std::string& dir, uint16_t mach, const std::string& isa) {
    std::printf("[Test 13 - %s] three libraries that need each other\n", isa.c_str());
    alignas(4096) static uint8_t arena[512 * 1024];
    agy::global_mem().init(arena, sizeof(arena), 64u, nullptr, 0u);
    auto g = std::make_unique<pair_rig>(dir, isa);
    g->boot(1u, mach, 0u);
    app_instance *a = nullptr, *b = nullptr;
    const auto st = g->load("", a);
    CHECK(st == status::ok && a, (std::string("app_pair: ") + status_name(st) + " " + g->eng.last_symbol()).c_str());
    if (!a) return;
    CHECK(g->eng.stats().shlib_links == 3u && a->nlibs == 3u, "each linked once");
    CHECK(g->right(), "variables and types: every address of another library is right");
    uint32_t imports = 0u;
    for (uint32_t i = 0u; i < a->nlibs; ++i) imports += a->libs[i]->hdr->import_count;
    CHECK(imports == 1u && g->eng.stats().veneers_allocated == 0u, "no jump between them; only the variable of the app is open");
    CHECK(g->load("2", b) == status::data_import && !b, "a larger variable while the ring is in use: refused");
    CHECK(g->right(), "the ring in use did not change");
    g->eng.unload_app(a);
    CHECK(g->load("2", b) == status::ok && b && g->eng.stats().shlib_links == 6u && g->right(), "then the whole ring is linked again");
    CHECK(g->load("", a) == status::ok && a && g->eng.stats().shlib_links == 6u, "both apps together");
    if (!a || !b) return;
    bool same = a->nlibs == 3u && b->nlibs == 3u;
    for (uint32_t i = 0u; i < 3u && same; ++i) same = a->libs[i]->refcount == 2u;
    CHECK(same, "one copy of each for both apps");

    // A changed file: not while it runs, then all three.
    g->sd.files[1].bytes.push_back(0u);
    const uint32_t old = g->eng.find_shlib(g->lib('a').c_str())->extent_off;
    g->eng.unload_app(a);
    CHECK(g->load("", a) == status::ok && g->eng.stats().shlib_links == 6u, "a changed library in use stays");
    g->eng.unload_app(a);
    g->eng.unload_app(b);
    CHECK(g->once("2") && g->eng.stats().shlib_links == 9u, "one file changed: all three linked again");
    CHECK(g->eng.find_shlib(g->lib('a').c_str())->extent_off != old, "at other places");
    CHECK(g->once("") && g->once("2"), "both apps");
    uint32_t erases = g->nor.erases;
    CHECK(g->once("") && g->once("2") && g->nor.erases == erases, "again: no flash write");
    g->boot(1u, mach, 0u);
    CHECK(g->once("2") && g->eng.stats().shlib_links == 0u && g->once("") && g->nor.erases == erases, "after a restart: no flash write");

    // One of them is gone from the flash.
    for (char gone : {'a', 'b', 'c'}) {
        for (int restart = 0; restart < 2; ++restart) {
            CHECK(g->store.remove_entry(agy::flash_kind::shlib, mach, g->lib(gone).c_str()), "remove one from the flash");
            if (restart) g->boot(1u, mach, 0u);
            const uint32_t links = g->eng.stats().shlib_links;
            CHECK(g->once("2") && g->eng.stats().shlib_links == links + 3u, "all three linked again");
        }
    }
    // The search starts at each of them, in an empty flash.
    for (char first : {'a', 'b', 'c'}) {
        pair_rig f(dir, isa);
        f.boot(1u, mach, 0u);
        shlib_handle* sh = nullptr;
        CHECK(f.eng.ensure_shlib(f.lib(first).c_str(), sh) == status::ok && sh && f.eng.stats().shlib_links == 3u && f.right(),
              "the search starts at each of the three");
        CHECK(f.once("2") && f.once(""), "and the apps run with them");
    }
    // A file missing on the card.
    const auto file_b = g->sd.files[1];
    g->sd.files.erase(g->sd.files.begin() + 1);
    CHECK(g->once("2"), "its copy in the flash still serves");
    g->boot(1u, mach, 0u);
    CHECK(g->load("2", a) == status::io_error && !a, "after a restart the file is needed");
    g->sd.files.insert(g->sd.files.begin() + 1, file_b);
    CHECK(g->once("2"), "the file is back");

    // The power goes at any moment of the link.
    agy::global_mem().init(arena, sizeof(arena), 64u, nullptr, 0u);
    uint32_t cuts = 0u, bad = 0u, mixed = 0u;
    for (uint32_t cut = 0u;; cut += 3u) {
        g->sd.files[1].bytes.push_back(0u); // changed: all three are linked again
        g->nor.power = cut;
        g->boot(1u, mach, 0u);
        const bool whole = g->load("2", a) == status::ok;
        if (a) g->eng.unload_app(a);
        if (agy::global_mem().stats().sram_used_bytes != 0u) ++bad;
        g->nor.power = 0xFFFFFFFFu;
        g->boot(1u, mach, 0u); // the board starts again
        uint32_t with_new = 0u;
        for (char l : {'a', 'b', 'c'}) {
            const auto* e = g->store.find_by_name(agy::flash_kind::shlib, mach, g->lib(l).c_str());
            const auto* h = e ? reinterpret_cast<const flash_obj_header*>(g->store.xip_ptr(e->extent_off)) : nullptr;
            for (uint32_t d = 0u; h && d < h->dep_count; ++d) {
                const auto* o = g->store.find_by_name(agy::flash_kind::shlib, mach, h->dep_names[d]);
                with_new += o && o->extent_off == h->dep_extent[d] && o->generation == h->dep_gen[d];
            }
        }
        if (with_new != 6u) ++mixed;
        if (!g->once("2")) ++bad;
        ++cuts;
        if (whole || cuts > 2000u) break;
    }
    CHECK(cuts > 20u && bad == 0u, "power loss at any moment: the next start is right");
    CHECK(mixed == 0u, "the directory has all three old ones or all three new ones");

    // Little memory: it works or it is refused, and the next load is right.
    uint32_t refused = 0u, fine = 0u;
    bad = 0u;
    for (uint32_t keep = 2u; keep <= 160u; keep += 2u) {
        g->sd.files[2].bytes.push_back(0u);
        void* hog = agy::global_mem().alloc((500u - keep) * 1024u, 8u, agy::mem_tier::any);
        if (!hog) continue;
        const uint32_t used = agy::global_mem().stats().sram_used_bytes;
        if (g->load("2", a) == status::ok) ++fine; else ++refused;
        if (a) g->eng.unload_app(a);
        if (agy::global_mem().stats().sram_used_bytes != used) ++bad;
        agy::global_mem().free(hog);
        if (!g->once("2")) ++bad;
    }
    CHECK(refused > 3u && fine > 3u && bad == 0u, "little memory: refused or right, nothing lost");

    // A flash with room for little more than one set of them.
    for (uint32_t kb : {160u, 192u, 224u}) {
        pair_rig small(dir, isa);
        small.boot(1u, mach, 0u);
        small.store.init(small.nor.ops(), kb * 1024u, 1u);
        bool ok = true;
        for (int i = 0; i < 6; ++i) {
            small.sd.files[i % 3].bytes.push_back(0u);
            ok = ok && small.once(i % 2 ? "" : "2");
        }
        CHECK(ok, "a small flash store");
    }
    CHECK(g->tlb.spaces_alive == 0u && agy::global_mem().stats().sram_used_bytes == 0u, "nothing left behind");
}

// ============================================================================
// Test 14: the sizes of the tables
// ============================================================================
struct large_rig : rig {
    std::string s;
    large_rig(uint16_t mach, const std::string& isa) : s(isa) {
        nor     = sim_nor_flash{8u * 1024u * 1024u};
        machine = mach;
    }
    void start(uint32_t store_kb = 8192u) {
        store.init(nor.ops(), store_kb * 1024u, 1u);
        loader_config c = cfg();
        eng.init(c);
    }
    loader_config cfg() {
        loader_config c{};
        c.machine              = machine;
        c.share_va_base        = 0x6F001000u;
        c.share_va_end         = 0x6FF00000u;
        c.asid_veneer_va       = 0x6F000000u;
        c.unresolved_trap_addr = (machine == kMachineArm) ? 0x10001235u : 0x10001234u;
        c.veneer_sram_buf      = veneers;
        c.veneer_words_buf     = g_veneer_words;
        c.veneer_run_base      = 0x20008000u;
        c.flash                = &store;
        c.catalog              = sd.ops();
        c.runtime              = runtime_resolver{rt_find, &machine};
        c.not_named            = [](const char* lib) noexcept { not_named.push_back(lib); };
        c.tlb                  = tlb.hooks();
        return c;
    }
    // A file from the disk; `names` gives its symbols other names of the same length.
    bool add(const std::string& dir, const std::string& file, const std::string& as = "",
             const std::vector<std::pair<std::string, std::string>>& names = {}) {
        if (!sd.add_disk_file(as.empty() ? file : as, dir + "/" + file)) return false;
        auto& b = sd.files.back().bytes;
        for (const auto& [from, to] : names) {
            for (auto it = b.begin(); (it = std::search(it, b.end(), from.begin(), from.end())) != b.end();) {
                it = std::copy(to.begin(), to.end(), it);
            }
        }
        return true;
    }
    // Every function and variable of the app that its libraries use leads to this very app.
    // Returns how many there are, 0 if one is wrong.
    uint32_t bound(const app_instance& app) const {
        const auto* sp   = static_cast<const sim_tlb_space*>(app.tlb_space);
        uint32_t    good = 0u;
        for (uint32_t i = 0u; i < app.nlibs; ++i) {
            const auto*    sh   = app.libs[i];
            const uint8_t* blob = store.xip_ptr(sh->extent_off + sh->hdr->import_off);
            for (uint32_t j = 0u; j < sh->hdr->import_count; ++j) {
                flash_import_rec rec{};
                std::memcpy(&rec, blob + j * sizeof(rec), sizeof(rec));
                const char* nm   = reinterpret_cast<const char*>(blob + rec.name_off);
                uint32_t    addr = 0u;
                if (!eng.find_obj_export(*app.hdr, app.extent_off, nm, addr)) return 0u;
                if (rec.veneer_slot & kImportIsData) {
                    const auto     r  = data_ref::unpack(rec.veneer_slot);
                    const uint32_t va = 0x6FF00000u - (r.page + 1u) * 4096u;
                    if (addr != va || sp->cow_maps.count(va) == 0u) return 0u;
                } else {
                    const auto it = sp->asid_slots.find(rec.veneer_slot);
                    if (it == sp->asid_slots.end() || it->second != addr) return 0u;
                    veneer_info vi{};
                    if (!eng.get_veneer_info(rec.veneer_slot, vi) || std::strcmp(vi.name, nm) != 0) return 0u;
                    if (vi.mode == veneer_mode::direct_fast && vi.direct_target != addr) return 0u;
                }
                ++good;
            }
        }
        return good;
    }
};

/// Three libraries that need each other and the app: any of them named in `(...)`, in any order.
/// The app uses the libraries, they use the app, and each library uses the others, both ways.
void combinations(const std::string& dir, uint16_t mach, const std::string& isa) {
    std::printf("[Test 16 - %s] libraries named in every combination: app [params] (lib1, ...)\n", isa.c_str());
    alignas(4096) static uint8_t arena[512 * 1024];
    uint32_t n = 0u, right = 0u, imports = 0u;
    for (int code = 0; code < 64; ++code) { // three places, each: a, b, c or nothing
        std::vector<std::string> picked;
        bool good = true;
        const char* lib[3] = {"libpair_a", "libpair_b", "libpair_c"};
        for (int p = 0, c = code; p < 3; ++p, c /= 4) {
            if (c % 4 == 3) { good = good && (p == 2 || c / 4 % 4 == 3); continue; }
            for (const auto& s : picked) good = good && (s != lib[c % 4]);
            picked.emplace_back(lib[c % 4]);
        }
        if (!good) continue;
        ++n;
        agy::global_mem().init(arena, sizeof(arena), 64u, nullptr, 0u);
        auto g = std::make_unique<pair_rig>(dir, isa);
        g->boot(1u, mach, 0u);

        // Alternate `run app_pair (lib1, ...)` and direct `app_pair p1 p2 (lib1, ...)`
        std::string cmd = (n % 2u == 0u) ? "run app_pair" : "app_pair p1 p2";
        if (!picked.empty()) {
            cmd += " (";
            for (size_t k = 0; k < picked.size(); ++k) {
                if (k > 0) cmd += ", ";
                cmd += picked[k];
            }
            cmd += ")";
        }

        struct rctx_t {
            pair_rig*                rig;
            status                   st{status::io_error};
            uint32_t                 nlibs{0};
            uint32_t                 imports{0};
            bool                     right{false};
            std::vector<std::string> got_argv;
            std::vector<std::string> got_libs;
        } rctx{};
        rctx.rig = g.get();

        agy::shell_env env{};
        env.machine = mach;
        env.loader  = &g->eng;
        env.ctx     = &rctx;
        env.sd_list = [](void* c, void (*cb)(const char*, uint32_t, void*), void* u) noexcept -> bool {
            for (const auto& f : static_cast<rctx_t*>(c)->rig->sd.files) {
                cb(f.name.c_str(), static_cast<uint32_t>(f.bytes.size()), u);
            }
            return true;
        };
        env.run_app = [](void* c, const char* nm, int app_argc, char** app_argv,
                         int lib_count, char** lib_names) noexcept -> int {
            auto* r = static_cast<rctx_t*>(c);
            for (int i = 0; i < app_argc && app_argv; ++i) r->got_argv.emplace_back(app_argv[i]);
            for (int i = 0; i < lib_count && lib_names; ++i) r->got_libs.emplace_back(lib_names[i]);
            app_instance* a = nullptr;
            r->st = r->rig->eng.load_app(nm, a, 8192u, 8192u, lib_count, lib_names);
            if (r->st == status::ok && a) {
                r->nlibs = a->nlibs;
                for (uint32_t i = 0u; i < a->nlibs; ++i) r->imports += a->libs[i]->hdr->import_count;
                r->right = r->rig->right();
                r->rig->eng.unload_app(a);
                return 0;
            }
            return -1;
        };

        not_named.clear();
        const int rc = agy::shell_exec_line(env, cmd.c_str());
        if (n == 1u) imports = rctx.imports;
        const std::vector<std::string> exp_argv =
            (n % 2u == 0u) ? std::vector<std::string>{"app_pair"}
                           : std::vector<std::string>{"app_pair", "p1", "p2"};
        const bool ok = rc == 0 && rctx.st == status::ok && rctx.nlibs == 3u && rctx.right &&
                        rctx.imports == imports && g->eng.stats().shlib_links == 3u &&
                        rctx.got_argv == exp_argv && rctx.got_libs == picked &&
                        not_named.size() == (picked.empty() ? 0u : (3u - picked.size()));
        right += ok;
        if (!ok) std::printf("  wrong cmd='%s'\n", cmd.c_str());
    }
    std::printf("  %u combinations, %u right\n", n, right);
    CHECK(n == 16u && right == 16u, "any parenthesized lib names in any order: every address and argv is right");
}

/// Parenthesized shared libraries `app [p1 ...] (lib1, ...)`: only those files are read,
/// while unparenthesized execution parameters stay strictly in main()'s argv.
void named(const std::string& dir, uint16_t mach, const std::string& isa) {
    std::printf("[Test 15 - %s] app [params] (lib1, ...) separates params from named libs\n", isa.c_str());
    alignas(4096) static uint8_t arena[512 * 1024];
    agy::global_mem().init(arena, sizeof(arena), 64u, nullptr, 0u);
    const std::string app  = "app_work-" + isa + ".elf";
    const std::string full = "LIBWORK-" + isa + ".lib";
    uint32_t          opens[5]{}, bound[5]{};
    const std::string cmds[5] = {
        "app_work",
        "app_work (libwork)",
        "run app_work -v x (" + full + ")",
        "app_work libwork 12",       // unparenthesized 'libwork' is a main() param, NOT a library!
        "app_work p1 (libdsp)",      // wrong library in (): others are searched too
    };
    const std::vector<std::string> exp_argv[5] = {
        {"app_work"},
        {"app_work"},
        {"app_work", "-v", "x"},
        {"app_work", "libwork", "12"},
        {"app_work", "p1"},
    };
    const std::vector<std::string> exp_libs[5] = {
        {},
        {"libwork"},
        {full},
        {},
        {"libdsp"},
    };
    for (int i = 0; i < 5; ++i) {
        auto g = std::make_unique<large_rig>(mach, isa);
        for (const auto& e : std::filesystem::directory_iterator(dir)) {
            const std::string n = e.path().filename().string();
            const std::string s = "-" + isa + ".lib";
            if (n == app || (n.size() > s.size() && n.compare(n.size() - s.size(), s.size(), s) == 0)) CHECK(g->add(dir, n), n.c_str());
        }
        g->start();

        struct nctx_t {
            large_rig*               rig;
            status                   st{status::io_error};
            uint32_t                 nlibs{0};
            uint32_t                 bound{0};
            std::vector<std::string> got_argv;
            std::vector<std::string> got_libs;
        } nctx{};
        nctx.rig = g.get();

        agy::shell_env env{};
        env.machine = mach;
        env.loader  = &g->eng;
        env.ctx     = &nctx;
        env.sd_list = [](void* c, void (*cb)(const char*, uint32_t, void*), void* u) noexcept -> bool {
            for (const auto& f : static_cast<nctx_t*>(c)->rig->sd.files) {
                cb(f.name.c_str(), static_cast<uint32_t>(f.bytes.size()), u);
            }
            return true;
        };
        env.run_app = [](void* c, const char* nm, int app_argc, char** app_argv,
                         int lib_count, char** lib_names) noexcept -> int {
            auto* x = static_cast<nctx_t*>(c);
            for (int k = 0; k < app_argc && app_argv; ++k) x->got_argv.emplace_back(app_argv[k]);
            for (int k = 0; k < lib_count && lib_names; ++k) x->got_libs.emplace_back(lib_names[k]);
            app_instance* a = nullptr;
            x->st = x->rig->eng.load_app(nm, a, 8192u, 8192u, lib_count, lib_names);
            if (x->st == status::ok && a) {
                x->nlibs = a->nlibs;
                x->bound = x->rig->bound(*a);
                x->rig->eng.unload_app(a);
                return 0;
            }
            return -1;
        };

        not_named.clear();
        const int  rc    = agy::shell_exec_line(env, cmds[i].c_str());
        const bool wrong = (i == 4);
        CHECK(wrong ? not_named == std::vector<std::string>{"libwork-" + isa + ".lib"} : not_named.empty(),
              "a message only for a library that is not named in ()");
        CHECK(rc == 0 && nctx.st == status::ok && nctx.nlibs == 1u,
              (std::string("app_work: ") + status_name(nctx.st) + " " + g->eng.last_symbol()).c_str());
        CHECK(nctx.got_argv == exp_argv[i] && nctx.got_libs == exp_libs[i],
              "main() argv and loader lib_names strictly separated");
        opens[i] = g->sd.opens;
        bound[i] = nctx.bound;
        CHECK(agy::global_mem().stats().sram_used_bytes == 0u, "nothing left behind");
    }
    std::printf("  files opened: %u without (), %u with (libwork)\n", opens[0], opens[1]);
    CHECK(opens[1] <= 7u && opens[2] == opens[1] && opens[0] > 30u, "only the app and its () library are read");
    CHECK(opens[3] == opens[0], "unparenthesized 'libwork' is treated as main() param, not a library");
    CHECK(opens[4] <= opens[0], "a wrong library in (): the others are searched too");
    CHECK(bound[0] > 0u && bound[1] == bound[0] && bound[2] == bound[0] && bound[3] == bound[0] && bound[4] == bound[0], "the same result each time");
}

void tables(const std::string& dir, uint16_t mach, const std::string& isa) {
    std::printf("[Test 14 - %s] the sizes of the tables\n", isa.c_str());
    alignas(4096) static uint8_t arena[512 * 1024];
    agy::global_mem().init(arena, sizeof(arena), 64u, nullptr, 0u);
    app_instance* a = nullptr;
    std::string   lib0;
    { // 32 libraries, 320 functions, 32 variables, a ring of 16, a name of 63 characters
        auto g = std::make_unique<large_rig>(mach, isa);
        for (const auto& e : std::filesystem::directory_iterator(dir)) {
            const std::string n = e.path().filename().string();
            if (n.find("many") != std::string::npos && n.find("-" + isa + ".") != std::string::npos) CHECK(g->add(dir, n), n.c_str());
            if (n.rfind("libmany_00", 0) == 0 && n.find("-" + isa + ".") != std::string::npos) lib0 = n;
        }
        CHECK(g->sd.files.size() == 33u && lib0.size() == (mach == kMachineRiscv ? 63u : 61u), "app_many and 32 libraries, one with the longest name");
        g->start();
        const std::string app = "app_many-" + isa + ".elf";
        const auto        st  = g->eng.load_app(app.c_str(), a);
        CHECK(st == status::ok && a, (std::string("app_many: ") + status_name(st) + " " + g->eng.last_symbol()).c_str());
        if (!a) return;
        // To open a file is to read all of it: on a real card the time of a load is mostly this.
        std::printf("  first load: %u files opened, %u sectors read\n", g->sd.opens, g->sd.total_cache_misses);
        CHECK(g->sd.opens <= 33u * 8u, "a file is not opened again for each function");
        CHECK(g->sd.total_cache_misses <= 8000u, "the symbols of the app are not read again for each name");
        CHECK(a->nlibs == 32u && g->eng.stats().shlib_links == 32u && a->hdr->data_map_count == 32u, "32 libraries, 32 variables of the app");
        CHECK(g->bound(*a) == 352u && g->eng.stats().veneers_allocated == 320u, "320 functions: each library calls the right one");
        CHECK((mach == kMachineArm ? g->tlb.exidx_regs.size() : g->tlb.eh_frame_regs.size()) == 33u, "33 exception tables");
        bool ring = true;
        for (uint32_t i = 0u; i < 32u; ++i) {
            uint32_t at = 0u, own = 0u;
            char     p[24], o[24];
            const uint32_t k = static_cast<uint32_t>(std::atoi(a->libs[i]->name() + 8));
            std::snprintf(p, sizeof(p), "many_%02u_ptr", k % 100u);
            std::snprintf(o, sizeof(o), "many_%02u_own", (k < 16u ? (k + 1u) % 16u : k) % 100u);
            ring = ring && g->eng.find_obj_export(*a->libs[i]->hdr, a->libs[i]->extent_off, p, at);
            for (uint32_t j = 0u; j < 32u && own == 0u; ++j) (void)g->eng.find_obj_export(*a->libs[j]->hdr, a->libs[j]->extent_off, o, own);
            const uint32_t in_flash = a->libs[i]->extent_off + a->libs[i]->hdr->template_off + (at - a->libs[i]->hdr->data_run);
            ring = ring && own != 0u && rd32_le(g->nor.mem.data() + in_flash) == own;
        }
        CHECK(ring, "a ring of 16: each has the address of the next one's variable");
        app_instance* b = nullptr;
        CHECK(g->eng.load_app(app.c_str(), b) == status::ok && b && g->bound(*b) == 352u && g->bound(*a) == 352u, "the same app twice");
        if (b) g->eng.unload_app(b);
        g->eng.unload_app(a);
        CHECK(g->store.pin_extent(0x12345000u), "a place for a pin");
        g->store.unpin_extent(0x12345000u);
        const uint32_t erases = g->nor.erases;
        g->start();
        g->sd.opens = 0u;
        CHECK(g->eng.load_app(app.c_str(), a) == status::ok && a && g->bound(*a) == 352u && g->nor.erases == erases, "after a restart: from the flash");
        std::printf("  after a restart: %u files opened\n", g->sd.opens);
        CHECK(g->sd.opens <= 33u * 4u, "after a restart: few files opened");
        if (a) g->eng.unload_app(a);

        // Little memory: refused or right, nothing lost.
        uint32_t fine = 0u, refused = 0u, bad = 0u;
        for (uint32_t kb = 16u; kb <= 160u; kb += 4u) {
            if (!agy::global_mem().init(arena, kb * 1024u, 0u, nullptr, 0u)) ++bad;
            g->store.format();
            g->start();
            if (g->store.stats().shlib_count != 0u) ++bad;
            if (g->eng.load_app(app.c_str(), a) == status::ok) ++fine; else ++refused;
            if (fine == 1u && a) std::printf("  app_many is linked with %u KB\n", kb);
            if (a && g->bound(*a) != 352u) ++bad;
            if (a) g->eng.unload_app(a);
            if (agy::global_mem().stats().sram_used_bytes != 0u) ++bad;
        }
        CHECK(fine > 0u && refused > 0u && bad == 0u, "little memory: refused or right, nothing lost");
        agy::global_mem().init(arena, sizeof(arena), 64u, nullptr, 0u);
    }
    { // Names
        auto g = std::make_unique<large_rig>(mach, isa);
        const std::string tail = "-" + isa + ".elf", x(63u - tail.size(), 'x');
        CHECK(g->add(dir, "app_var-" + isa + ".elf", x + tail) && g->add(dir, "app_var-" + isa + ".elf", x + "y" + tail), "two files with long names");
        CHECK(g->add(dir, "app_var2-" + isa + ".elf", x.substr(1u) + "z" + tail) && g->add(dir, "libvar-" + isa + ".lib"), "a third one, different only at the end");
        g->start();
        app_instance* b = nullptr;
        CHECK(g->eng.load_app((x + tail).c_str(), a) == status::ok && a && a->name == x + tail, "63 characters");
        CHECK(g->eng.load_app((x.substr(1u) + "z" + tail).c_str(), b) == status::ok && b && b->extent_off != a->extent_off, "two long names that are almost the same");
        if (a) g->eng.unload_app(a);
        if (b) g->eng.unload_app(b);
        CHECK(g->eng.load_app((x + "y" + tail).c_str(), a) == status::name_too_long && !a, "64 characters: refused by name");
        shlib_handle* sh = nullptr;
        CHECK(g->eng.ensure_shlib((x + "y-" + isa + ".lib").c_str(), sh) == status::name_too_long && !sh, "a library too");
    }
    { // 16 apps at the same time
        auto g = std::make_unique<large_rig>(mach, isa);
        for (const char* f : {"app_var-", "app_var2-"}) CHECK(g->add(dir, f + isa + ".elf"), f);
        CHECK(g->add(dir, "libvar-" + isa + ".lib"), "libvar");
        g->start();
        app_instance* all[17]{};
        bool          ok = true;
        for (uint32_t i = 0u; i < 16u; ++i) {
            ok = ok && g->eng.load_app(((i % 2u ? "app_var2-" : "app_var-") + isa + ".elf").c_str(), all[i], 4096u, 4096u) == status::ok;
        }
        CHECK(ok && g->eng.active_app_count() == 16u && g->eng.find_shlib(("libvar-" + isa + ".lib").c_str())->refcount == 16u, "16 apps together, one library");
        CHECK(g->eng.load_app(("app_var-" + isa + ".elf").c_str(), all[16]) == status::too_many_apps, "one more is refused by name");
        for (uint32_t i = 0u; i < 16u; ++i) ok = ok && all[i] && g->bound(*all[i]) == 1u;
        CHECK(ok, "each has its own variable");
        for (auto*& p : all) if (p) g->eng.unload_app(p);
        CHECK(g->tlb.spaces_alive == 0u && agy::global_mem().stats().sram_used_bytes == 0u, "nothing left behind");
    }
    // Many libraries one after the other, while one app runs: their places in the tables are used
    // again, and the running app keeps its own.
    for (uint32_t store_kb : {1024u, 8192u}) {
        auto g = std::make_unique<large_rig>(mach, isa);
        for (const std::string& f : {"app_alpha-" + isa + ".elf", "libdsp-" + isa + ".lib"}) CHECK(g->add(dir, f), f.c_str());
        g->start(store_kb);
        CHECK(g->eng.load_app(("app_alpha-" + isa + ".elf").c_str(), a) == status::ok && a, "app_alpha");
        if (!a) return;
        const uint32_t links = g->bound(*a);
        auto           code  = [](uint32_t i) { return std::string{static_cast<char>('A' + i / 26u), static_cast<char>('a' + i % 26u)}; };
        bool           ok = true, still = true;
        for (uint32_t i = 0u; i < 150u && ok; ++i) { // 1,650 names of functions
            const std::string n = "libc" + code(i) + "-" + isa + ".lib";
            ok = ok && g->add(dir, "libmany_31_with_a_long_name-" + isa + ".lib", n, {{"many_31_", "many_" + code(i) + "_"}});
            shlib_handle* sh = nullptr;
            const auto    st = g->eng.ensure_shlib(n.c_str(), sh);
            ok    = ok && st == status::ok && sh && sh->hdr->import_count == 11u;
            if (!ok) std::printf("  library %u: %s %s\n", i, status_name(st), g->eng.last_symbol());
            still = still && links > 0u && g->bound(*a) == links;
            g->sd.files.pop_back();
        }
        CHECK(ok, "150 libraries one after the other, 1,650 functions");
        CHECK(still, "the running app keeps its functions");
        CHECK(g->eng.stats().veneers_allocated == kMaxVeneerSlots, "the table was full");
        ok = still = true;
        for (uint32_t i = 0u; i < 150u && ok; ++i) { // 150 variables of 3 pages
            const std::string n = "app_v" + code(i), l = "libv" + code(i) + "-" + isa + ".lib";
            const std::vector<std::pair<std::string, std::string>> names{{"app_var", n}, {"lib_", "l" + code(i) + "_"}};
            ok = ok && g->add(dir, "app_var_big-" + isa + ".elf", n + "-" + isa + ".elf", names) &&
                 g->add(dir, "libvar-" + isa + ".lib", l, names);
            app_instance* b = nullptr;
            const auto st = g->eng.load_app((n + "-" + isa + ".elf").c_str(), b);
            ok    = ok && st == status::ok && b && g->bound(*b) == 1u;
            if (!ok) std::printf("  app %u: %s %s\n", i, status_name(st), g->eng.last_symbol());
            still = still && g->bound(*a) == links;
            if (b) g->eng.unload_app(b);
            g->sd.files.pop_back();
            g->sd.files.pop_back();
        }
        CHECK(ok, "150 apps one after the other, each with a variable of 3 pages");
        CHECK(still, "the running app is not disturbed");
        g->eng.unload_app(a);
        g->start(store_kb);
        CHECK(g->eng.load_app(("app_alpha-" + isa + ".elf").c_str(), a) == status::ok && a && g->bound(*a) == links, "and after a restart");
        if (a) g->eng.unload_app(a);
        CHECK(agy::global_mem().stats().sram_used_bytes == 0u, "nothing left behind");
    }
    { // Not one place more than there is: an app with 33 libraries
        auto g = std::make_unique<large_rig>(mach, isa);
        for (const auto& e : std::filesystem::directory_iterator(dir)) {
            const std::string n = e.path().filename().string();
            if (n.find("many") != std::string::npos && n.find("-" + isa + ".") != std::string::npos) (void)g->add(dir, n);
        }
        // libmany_31 finds its last function in a library, not in the app.
        CHECK(g->add(dir, "libmany_16_with_a_long_name-" + isa + ".lib", "libmore-" + isa + ".lib",
                     {{"many_16_own", std::string("many_31_f9") + '\0'}, {"many_16_", "many_xx_"}}), "one more library");
        g->start();
        CHECK(g->eng.load_app(("app_many-" + isa + ".elf").c_str(), a) == status::too_many_libs && !a, "refused by name");
        CHECK(agy::global_mem().stats().sram_used_bytes == 0u, "nothing left behind");
    }
}

} // namespace regress

} // namespace

// ============================================================================
// Test 11: the heap of each app, and the standard C++ library for several apps
// ============================================================================
namespace cxx {

using namespace agy::reloc;

void heap() {
    std::printf("[Test 11] a heap for each app\n");
    alignas(4096) static uint8_t arena[512 * 1024];
    auto& gm = agy::global_mem();
    gm.init(arena, sizeof(arena), 16u, nullptr, 0u);
    int   s1 = 0, s2 = 0;
    void* first = gm.alloc(8192u);
    CHECK(agy::app_heap_open(&s1, first, 8192u) && agy::app_heap_open(&s2, nullptr, 0u), "two apps");
    CHECK(!agy::app_heap_open(&s1, nullptr, 0u), "an app has one heap");

    // 20000 steps with blocks of both apps; each keeps its own pattern.
    struct item { uint8_t* p; uint32_t n; uint8_t v; int* s; };
    std::vector<item> live;
    uint32_t          rnd = 12345u, bad = 0u, most = 0u;
    auto next = [&rnd]() { rnd = rnd * 1103515245u + 12345u; return (rnd >> 16) & 0x7FFFu; };
    auto drop = [&](size_t i) {
        for (uint32_t k = 0u; k < live[i].n; ++k) bad += live[i].p[k] != live[i].v;
        agy::app_heap_free(live[i].p);
        live[i] = live.back();
        live.pop_back();
    };
    for (uint32_t step = 0u; step < 20000u; ++step) {
        if (live.size() < 700u && (next() % 5u) < 3u) {
            const uint32_t n = (next() % 50u == 0u) ? 9000u : 1u + next() % 120u;
            int*  s = (next() & 1u) ? &s1 : &s2;
            auto* p = static_cast<uint8_t*>(agy::app_heap_alloc(s, n));
            if (!p) { ++bad; continue; }
            bad += (reinterpret_cast<uintptr_t>(p) & (alignof(std::max_align_t) - 1u)) != 0u;
            const auto v = static_cast<uint8_t>(step);
            std::memset(p, v, n);
            live.push_back({p, n, v, s});
            if (live.size() > most) most = static_cast<uint32_t>(live.size());
        } else if (!live.empty()) {
            drop(next() % live.size());
        }
    }
    CHECK(bad == 0u && most > 256u, "more small blocks than mem_mgr has, none damaged");
    while (!live.empty()) drop(live.size() - 1u);
    CHECK(bad == 0u && agy::app_heap_used(&s1) == 0u && agy::app_heap_used(&s2) == 0u, "all free again");
    CHECK(gm.stats().sram_used_bytes == 8192u, "only the first block of the first app is kept");
    void* p = agy::app_heap_alloc(&s1, 8000u);
    CHECK(p != nullptr, "the free blocks are one again");
    agy::app_heap_free(p);
    agy::app_heap_free(p);
    CHECK(agy::app_heap_used(&s1) == 0u, "freed twice: no harm");

    static std::string order;
    order.clear();
    for (const char* n : {"a", "b", "c"}) (void)agy::app_heap_atexit(&s1, [](void* o) { order += static_cast<const char*>(o); }, const_cast<char*>(n));
    agy::app_heap_run_atexit(&s2);
    CHECK(order.empty(), "the other app's static objects stay");
    agy::app_heap_run_atexit(&s1);
    CHECK(order == "cba", "static objects: the last one is destroyed first");

    for (int i = 0; i < 500; ++i) (void)agy::app_heap_alloc(&s2, 100u);
    CHECK(gm.stats().sram_used_bytes > 50000u, "an app that frees nothing");
    agy::app_heap_close(&s2);
    agy::app_heap_close(&s1);
    gm.free(first);
    CHECK(gm.stats().sram_used_bytes == 0u, "all comes back when it is unloaded");
}

template <class T>
bool hammer(T (*add)(volatile void*, T, int), T (*sub)(volatile void*, T, int), T (*andf)(volatile void*, T, int),
            T (*orf)(volatile void*, T, int), T (*xorf)(volatile void*, T, int), T (*xchg)(volatile void*, T, int),
            bool (*cas)(volatile void*, void*, T, int, int)) {
    struct { T left, sum, bits, sum2, right; } v{static_cast<T>(0x5A), 0, 0, 0, static_cast<T>(0xA5)};
    T in = 0, out = 0; // xchg: what goes in must come out
    std::mutex               m;
    std::vector<std::thread> th;
    T                        box = 0;
    for (unsigned me = 0u; me < 4u; ++me) {
        th.emplace_back([&, me]() {
            T my_in = 0, my_out = 0;
            for (unsigned k = 0u; k < 50000u; ++k) {
                (void)add(&v.sum, 3, 0);
                (void)sub(&v.sum, 1, 0);
                (void)orf(&v.bits, static_cast<T>(1u << me), 0);
                (void)xorf(&v.bits, static_cast<T>(16u << me), 0);
                (void)andf(&v.bits, static_cast<T>(~(1u << me)), 0);
                T old = 0;
                while (!cas(&v.sum2, &old, static_cast<T>(old + 5u), 0, 0)) {}
                const auto x = static_cast<T>(k * 4u + me);
                my_in  = static_cast<T>(my_in + x);
                my_out = static_cast<T>(my_out + xchg(&box, x, 0));
            }
            std::lock_guard<std::mutex> l(m);
            in  = static_cast<T>(in + my_in);
            out = static_cast<T>(out + my_out);
        });
    }
    for (auto& t : th) t.join();
    return v.sum == static_cast<T>(400000u) && v.sum2 == static_cast<T>(1000000u) && v.bits == 0 &&
           static_cast<T>(out + box) == in && v.left == static_cast<T>(0x5A) && v.right == static_cast<T>(0xA5);
}

void atomics() {
    std::printf("[Test 11] std::atomic: four threads change the same variables\n");
    static std::mutex m;
    agy::atomic_set_lock([]() { m.lock(); }, []() { m.unlock(); });
#define AGY_HAMMER(n, T) hammer<T>(agy__atomic_fetch_add_##n, agy__atomic_fetch_sub_##n, agy__atomic_fetch_and_##n, \
        agy__atomic_fetch_or_##n, agy__atomic_fetch_xor_##n, agy__atomic_exchange_##n, agy__atomic_compare_exchange_##n)
    CHECK(AGY_HAMMER(1, uint8_t), "8 bits");
    CHECK(AGY_HAMMER(2, uint16_t), "16 bits");
    CHECK(AGY_HAMMER(4, uint32_t), "32 bits");
    CHECK(AGY_HAMMER(8, uint64_t), "64 bits");
#undef AGY_HAMMER
    uint64_t w = 1u, e = 2u;
    CHECK(!agy__atomic_compare_exchange_8(&w, &e, 9u, 0, 0) && e == 1u && agy__atomic_load_8(&w, 0) == 1u, "a failed change gives the value");
    struct big { uint32_t v[5]; } a{{1, 2, 3, 4, 5}}, b{{6, 7, 8, 9, 10}}, c{};
    agy__atomic_exchange(sizeof(big), &a, &b, &c, 0);
    CHECK(a.v[4] == 10u && c.v[4] == 5u && !agy__atomic_compare_exchange(sizeof(big), &a, &c, &b, 0, 0) && c.v[0] == 6u, "20 bytes");
    bool flag = false;
    CHECK(!agy__atomic_test_and_set(&flag, 0) && agy__atomic_test_and_set(&flag, 0), "flag");
    agy::atomic_set_lock(nullptr, nullptr);

    int                      count = 1, by_cas = 0;
    std::vector<std::thread> th;
    for (int me = 0; me < 4; ++me) {
        th.emplace_back([&]() {
            for (int k = 0; k < 50000; ++k) {
                (void)agy_count_add(&count, 2);
                (void)agy_count_add(&count, -1);
                int old = 0;
                while (!agy_count_cas(&by_cas, &old, old + 1)) {}
            }
        });
    }
    for (auto& t : th) t.join();
    int seen = 5;
    CHECK(count == 200001 && by_cas == 200000, "the counters of shared_ptr");
    CHECK(agy_count_add(&count, 1) == 200001 && !agy_count_cas(&count, &seen, 9) && seen == 200002, "they give the value before");
}

struct firmware { std::set<std::string> names; uint32_t thumb; };

// The functions that the board's firmware has, from mk_libcxx.py --exports.
bool fw_find(void* c, std::string_view nm, uint32_t& out) noexcept {
    auto* f = static_cast<firmware*>(c);
    auto  it = f->names.find(std::string(nm));
    if (it == f->names.end()) return false;
    out = (0x10002000u + static_cast<uint32_t>(std::distance(f->names.begin(), it)) * 0x20u) | f->thumb;
    return true;
}

void libcxx(const std::string& dir, uint16_t machine, const std::string& suf) {
    std::printf("[Test 11 - %s] libcxx: one copy for two apps and another library\n", suf.c_str());
    alignas(4096) static uint8_t arena[512 * 1024];
    agy::global_mem().init(arena, sizeof(arena), 64u, nullptr, 0u);
    firmware      fw{{}, machine == kMachineArm ? 1u : 0u};
    std::ifstream in(dir + "/firmware-" + suf + ".txt");
    for (std::string s; in >> s;) fw.names.insert(s);
    CHECK(fw.names.size() > 100u, "the firmware's function list");

    auto g = std::make_unique<regress::rig>();
    for (const std::string& f : {"libcxx-" + suf + ".lib", "libwords-" + suf + ".lib", "app_cxx1-" + suf + ".elf", "app_cxx2-" + suf + ".elf"}) {
        CHECK(g->sd.add_disk_file(f, dir + "/" + f), f.c_str());
    }
    g->store.init(g->nor.ops(), 1024u * 1024u, 1u);
    loader_config c{};
    c.machine              = machine;
    c.share_va_base        = 0x6F001000u;
    c.share_va_end         = 0x6FF00000u;
    c.asid_veneer_va       = 0x6F000000u;
    c.unresolved_trap_addr = 0x10001234u | fw.thumb;
    c.veneer_sram_buf      = g->veneers;
    c.veneer_words_buf     = g_veneer_words;
    c.veneer_run_base      = 0x20008000u;
    c.app_globals_run_base = 0x20010000u;
    c.flash                = &g->store;
    c.catalog              = g->sd.ops();
    c.runtime              = runtime_resolver{fw_find, &fw};
    c.tlb                  = g->tlb.hooks();
    CHECK(g->eng.init(c), "loader");

    app_instance *a = nullptr, *b = nullptr;
    const auto s1 = g->eng.load_app(("app_cxx1-" + suf + ".elf").c_str(), a);
    const auto s2 = g->eng.load_app(("app_cxx2-" + suf + ".elf").c_str(), b);
    CHECK(s1 == status::ok && s2 == status::ok, (std::string("two C++ apps: ") + status_name(s1) + " " + g->eng.last_symbol()).c_str());
    if (!a || !b) return;
    CHECK(g->eng.stats().shlib_links == 2u && a->nlibs == 2u && b->nlibs == 2u, "libcxx and libwords, linked once");
    CHECK(a->libs[0] == b->libs[0] && a->libs[1] == b->libs[1] && std::string(a->libs[0]->name()) == "libcxx-" + suf + ".lib",
          "both apps use the same copies, libcxx first");
    for (auto* l : {a->libs[0], a->libs[1]}) CHECK(l->hdr->import_count == 0u, "nothing is missing in the library");
    if (machine == kMachineRiscv) {
        // The unwind tables as an exception reads them: each entry has its head, and
        // names a function inside the same module.
        uint32_t entries = 0u, wrong = 0u;
        auto walk = [&](uint32_t extent, const flash_obj_header& h) {
            const uint8_t* code = g->nor.mem.data() + extent + h.code_off;
            auto word = [&](uint32_t at) { uint32_t v; std::memcpy(&v, code + at, 4); return v; };
            uint32_t at = h.eh_frame_off;
            const uint32_t end = at + h.eh_frame_bytes;
            while (at + 4u <= end && word(at) != 0u) {
                if (word(at + 4u) != 0u) {
                    ++entries;
                    const uint32_t head = at + 4u - word(at + 4u);
                    const uint32_t fn = h.code_run + at + 8u + word(at + 8u) - h.code_run;
                    wrong += head < h.eh_frame_off || head >= at || word(head + 4u) != 0u ||
                             fn >= h.code_bytes || word(at + 12u) == 0u || word(at + 12u) > h.code_bytes - fn;
                }
                at += 4u + word(at);
            }
            wrong += at + 4u != end;
        };
        for (auto* l : {a->libs[0], a->libs[1]}) walk(l->extent_off, *l->hdr);
        walk(a->extent_off, *a->hdr);
        CHECK(entries > 100u && wrong == 0u, "unwind tables: every entry is right");
    }
    void* pa = agy::app_heap_alloc(a->tlb_space, 100u);
    void* pb = agy::app_heap_alloc(b->tlb_space, 100u);
    CHECK(pa >= a->sram_heap && pa < static_cast<uint8_t*>(a->sram_heap) + 8192u &&
          pb >= b->sram_heap && pb < static_cast<uint8_t*>(b->sram_heap) + 8192u, "each app has its own heap");
    g->eng.unload_app(a);
    g->eng.unload_app(b);
    CHECK(g->tlb.spaces_alive == 0u && g->tlb.exidx_regs.empty() && g->tlb.eh_frame_regs.empty() &&
          agy::global_mem().stats().sram_used_bytes == 0u, "nothing left behind");
}

// A large C++ app on a board without PSRAM: linked in the memory that the Pico 2 has.
void large_app(const std::string& dir, uint16_t machine, const std::string& suf, uint32_t arena_kb) {
    std::printf("[Test 12 - %s] app_stdcpp in %u KB\n", suf.c_str(), arena_kb);
    alignas(4096) static uint8_t arena[512 * 1024];
    agy::global_mem().init(arena, arena_kb * 1024u, 64u, nullptr, 0u);
    firmware      fw{{}, machine == kMachineArm ? 1u : 0u};
    std::ifstream in(dir + "/firmware-" + suf + ".txt");
    for (std::string s; in >> s;) fw.names.insert(s);
    auto g = std::make_unique<regress::rig>();
    for (const std::string& f : {"libcxx-" + suf + ".lib", "libwords-" + suf + ".lib", "app_stdcpp-" + suf + ".elf"}) {
        CHECK(g->sd.add_disk_file(f, dir + "/" + f), f.c_str());
    }
    g->store.init(g->nor.ops(), 1024u * 1024u, 1u);
    loader_config c{};
    c.machine              = machine;
    c.share_va_base        = 0x6F001000u;
    c.share_va_end         = 0x6FF00000u;
    c.asid_veneer_va       = 0x6F000000u;
    c.unresolved_trap_addr = 0x10001234u | fw.thumb;
    c.veneer_sram_buf      = g->veneers;
    c.veneer_words_buf     = g_veneer_words;
    c.veneer_run_base      = 0x20008000u;
    c.app_globals_run_base = 0x20010000u;
    c.flash                = &g->store;
    c.catalog              = g->sd.ops();
    c.runtime              = runtime_resolver{fw_find, &fw};
    c.tlb                  = g->tlb.hooks();
    CHECK(g->eng.init(c), "loader");
    app_instance* a = nullptr;
    const auto   st = g->eng.load_app(("app_stdcpp-" + suf + ".elf").c_str(), a);
    CHECK(st == status::ok, (std::string("a large C++ app: ") + status_name(st) + " " + g->eng.last_symbol()).c_str());
    if (a) g->eng.unload_app(a);
}

} // namespace cxx

// ============================================================================
// Test 13: Persistent Mini-LSM Symbol Database (sym_db) + agy::reloc fallback
// ============================================================================
namespace symdb_test {

using namespace agy::symdb;
using namespace agy::reloc;

struct sim_rw_fh {
    std::string name;
    bool        write;
};

struct sim_rw_sd : sim_sd_catalog {
    std::map<std::string, uint32_t> clusters;
    uint32_t                        next_clus{10u};
    uint32_t                        room{0xFFFFFFFFu}; ///< Bytes that can still be written: a full card.

    sim_sd_file* find_file(const std::string& nm) {
        auto eq_ci = [](const std::string& a, const std::string& b) {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i) {
                char ca = (a[i] >= 'A' && a[i] <= 'Z') ? char(a[i] - 'A' + 'a') : a[i];
                char cb = (b[i] >= 'A' && b[i] <= 'Z') ? char(b[i] - 'A' + 'a') : b[i];
                if (ca != cb) return false;
            }
            return true;
        };
        for (auto& f : files) {
            if (eq_ci(f.name, nm)) return &f;
        }
        return nullptr;
    }

    bool add_disk_file_tracked(const std::string& sd_name, const std::string& disk_path) {
        if (!add_disk_file(sd_name, disk_path)) return false;
        clusters[sd_name] = next_clus++;
        return true;
    }

    bool remove_file(const std::string& nm) {
        auto* f = find_file(nm);
        if (!f) return false;
        const size_t idx = static_cast<size_t>(f - files.data());
        clusters.erase(files[idx].name);
        files.erase(files.begin() + static_cast<ptrdiff_t>(idx));
        return true;
    }

    sym_db_io db_io() noexcept {
        return sym_db_io{
            // list_root
            [](void* c, void (*cb)(const char*, uint32_t, uint32_t, void*), void* u) noexcept -> bool {
                auto* sd = static_cast<sim_rw_sd*>(c);
                for (const auto& f : sd->files) {
                    const uint32_t cl = sd->clusters.count(f.name) ? sd->clusters[f.name] : 1u;
                    cb(f.name.c_str(), static_cast<uint32_t>(f.bytes.size()), cl, u);
                }
                return true;
            },
            // open_rw
            [](void* c, const char* nm, unsigned mode) noexcept -> void* {
                auto* sd = static_cast<sim_rw_sd*>(c);
                auto* f  = sd->find_file(nm);
                if (!f) {
                    if (!(mode & kOpenCreate)) return nullptr;
                    sd->files.push_back(sim_sd_file{nm, {}});
                    sd->clusters[nm] = sd->next_clus++;
                    f = &sd->files.back();
                } else if (mode & kOpenTrunc) {
                    f->bytes.clear();
                }
                return new sim_rw_fh{f->name, (mode & kOpenWrite) != 0u};
            },
            // read
            [](void* c, void* vfh, uint32_t off, void* dst, uint32_t len) noexcept -> int32_t {
                auto* sd = static_cast<sim_rw_sd*>(c);
                auto* fh = static_cast<sim_rw_fh*>(vfh);
                auto* f  = sd->find_file(fh->name);
                if (!f || off > f->bytes.size()) return -1;
                uint32_t take = static_cast<uint32_t>(f->bytes.size() - off);
                if (take > len) take = len;
                if (take > 0u) std::memcpy(dst, f->bytes.data() + off, take);
                return static_cast<int32_t>(take);
            },
            // write
            [](void* c, void* vfh, uint32_t off, const void* src, uint32_t len) noexcept -> int32_t {
                auto* sd = static_cast<sim_rw_sd*>(c);
                auto* fh = static_cast<sim_rw_fh*>(vfh);
                auto* f  = sd->find_file(fh->name);
                if (!f || !fh->write || off > f->bytes.size()) return -1;
                if (off + len > f->bytes.size()) {
                    const uint32_t more = off + len - static_cast<uint32_t>(f->bytes.size());
                    if (more > sd->room) return -1;
                    if (sd->room != 0xFFFFFFFFu) sd->room -= more;
                    f->bytes.resize(off + len);
                }
                if (len > 0u) std::memcpy(f->bytes.data() + off, src, len);
                return static_cast<int32_t>(len);
            },
            // sync
            [](void*, void*) noexcept -> bool { return true; },
            // close
            [](void*, void* vfh) noexcept { delete static_cast<sim_rw_fh*>(vfh); },
            // remove
            [](void* c, const char* nm) noexcept -> bool {
                return static_cast<sim_rw_sd*>(c)->remove_file(nm);
            },
            // file_size
            [](void* c, void* vfh) noexcept -> uint32_t {
                auto* sd = static_cast<sim_rw_sd*>(c);
                auto* fh = static_cast<sim_rw_fh*>(vfh);
                auto* f  = sd->find_file(fh->name);
                return f ? static_cast<uint32_t>(f->bytes.size()) : 0u;
            },
            // open_elf
            [](void* c, const char* nm, loader::byte_source*& out_src,
               uint32_t& out_sz, uint32_t& out_crc, void*& out_tok) noexcept -> bool {
                auto* sd  = static_cast<sim_rw_sd*>(c);
                auto  ops = sd->ops();
                return ops.open(ops.ctx, nm, out_src, out_sz, out_crc, out_tok);
            },
            // close_elf
            [](void* c, void* tok) noexcept {
                auto* sd  = static_cast<sim_rw_sd*>(c);
                auto  ops = sd->ops();
                ops.close(ops.ctx, tok);
            },
            this,
        };
    }
};

void run(const std::string& dir) {
    std::printf("[Test 13] Persistent Mini-LSM sym_db (dual-ISA, A/B compact, power-cut, sync, 32-lib benchmark)\n");
    alignas(4096) static uint8_t arena[512 * 1024];
    agy::global_mem().init(arena, sizeof(arena), 64u, nullptr, 0u);

    // 1. Separate per-architecture DBs (SYMA_* for ARM, SYMR_* for RISC-V) coexisting on ONE SD card!
    sim_rw_sd sd;
    const std::vector<std::string> seed = {
        "libdsp-arm.lib", "libbroker-arm.lib", "libcompute-arm.lib", "libcxx-arm.lib",
        "app_alpha-arm.elf", "app_beta-arm.elf", "app_cxx1-arm.elf",
        "libdsp-riscv.lib", "app_alpha-riscv.elf",
    };
    for (const auto& f : seed) {
        CHECK(sd.add_disk_file_tracked(f, dir + "/" + f), ("symdb seed " + f).c_str());
    }

    sym_db db;
    CHECK(db.init(sd.db_io(), kMachineArm), "sym_db ARM init");
    const uint32_t sram_after_init = agy::global_mem().stats().sram_used_bytes;
    CHECK(!db.complete(), "sym_db is not complete before the first sync_sd");
    CHECK(db.sync_sd(false) && db.complete(), "sym_db ARM initial sync_sd");
    CHECK(agy::global_mem().stats().sram_used_bytes <= sram_after_init + 4096u,
          "sym_db with up to 32 modules keeps less than 4 KB (256 modules: 24 KB)");

    const auto st0 = db.stats();
    CHECK(st0.active_base == 'A' && st0.base_gen == 1u && st0.machine == kMachineArm,
          "ARM initial sync builds SYMA_A.IDX gen=1");
    CHECK(st0.lib_count == 4u && st0.app_count == 3u && st0.module_count == 7u,
          "ARM sym_db indexed ONLY the 4 ARM libs and 3 ARM apps (skipped RISC-V)");
    CHECK(st0.base_symbols > 300u, "ARM sym_db indexed >300 non-local symbols");
    CHECK(st0.delta_bytes == 0u, "delta log empty right after initial compact");

    // Mount RISC-V DB on the EXACT SAME SD card simultaneously -> SYMR_A.IDX!
    sym_db db_rv;
    CHECK(db_rv.init(sd.db_io(), kMachineRiscv) && db_rv.sync_sd(false),
          "sym_db RISC-V init & sync on same SD card");
    CHECK(db_rv.stats().active_base == 'A' && db_rv.stats().machine == kMachineRiscv &&
          db_rv.stats().lib_count == 1u && db_rv.stats().app_count == 1u,
          "RISC-V sym_db indexed ONLY the 1 RV32 lib and 1 RV32 app into SYMR_A.IDX");
    CHECK(sd.find_file(kArmBaseFileA) != nullptr && sd.find_file(kRiscvBaseFileA) != nullptr,
          "SYMA_A.IDX and SYMR_A.IDX coexist cleanly on the same FAT32 SD card");

    // 2. Verify ALL non-local symbols (apps AND libs, strict ISA isolation, priority ordering)
    lookup_hit hits[16];
    const uint32_t n_ent_arm = db.find(kMachineArm, "app_entry", hits, 16u);
    CHECK(n_ent_arm == 3u, "app_entry found in all 3 ARM .elf apps");
    CHECK(db_rv.find(kMachineRiscv, "app_entry", hits, 16u) == 1u,
          "app_entry found in 1 RISC-V .elf app");

    lookup_hit first_hit{};
    CHECK(db.find_first(kMachineArm, "_ZN3dsp12dsp_last_avgEv", nullptr, true, first_hit) &&
          std::string(first_hit.module_name) == "libdsp-arm.lib" &&
          first_hit.kind == mod_kind::lib,
          "ARM find_first locates libdsp-arm.lib for _ZN3dsp12dsp_last_avgEv");
    CHECK(db_rv.find_first(kMachineRiscv, "_ZN3dsp12dsp_last_avgEv", nullptr, true, first_hit) &&
          std::string(first_hit.module_name) == "libdsp-riscv.lib",
          "RISC-V find_first locates libdsp-riscv.lib for _ZN3dsp12dsp_last_avgEv");
    CHECK(!db.find_first(kMachineArm, "app_entry", nullptr, true, first_hit),
          "libs_only=true skips app-only symbols (does not auto-load unloaded .elf)");
    CHECK(db.find_first(kMachineArm, "app_entry", nullptr, false, first_hit) &&
          first_hit.kind == mod_kind::app,
          "libs_only=false returns .elf app provider");
    db_rv.shutdown();

    // 3. Firmware incremental delta log: add a new lib + delete an existing lib
    CHECK(sd.add_disk_file_tracked("libwork-arm.lib", dir + "/libwork-arm.lib"), "add libwork");
    CHECK(db.on_file_saved("libwork-arm.lib"), "on_file_saved appends to SYMA.LOG");
    CHECK(db.stats().delta_bytes > 0u && db.stats().delta_ops == 1u, "delta log updated");
    CHECK(db.find_first(kMachineArm, "_ZN4work5callsEv", nullptr, true, first_hit) &&
          std::string(first_hit.module_name) == "libwork-arm.lib",
          "delta lookup finds symbol from newly saved libwork-arm.lib");

    CHECK(sd.remove_file("libwork-arm.lib") && db.on_file_removed("libwork-arm.lib"),
          "on_file_removed tombstones deleted lib");
    CHECK(!db.find_first(kMachineArm, "_ZN4work5callsEv", nullptr, true, first_hit),
          "tombstoned libwork no longer returned");

    // 4. Test BOTH compaction paths: 16-bucket streaming AND single-pass A/B flip!
    db.set_force_bucketed(true);
    CHECK(db.compact(), "16-bucket streaming compact A -> B");
    CHECK(db.stats().active_base == 'B' && db.stats().base_gen == 2u && db.stats().delta_bytes == 0u,
          "bucketed compact flipped A -> B gen=2");
    CHECK(db.find_first(kMachineArm, "_ZN3dsp12dsp_last_avgEv", nullptr, true, first_hit) &&
          std::string(first_hit.module_name) == "libdsp-arm.lib",
          "bucketed index lookup intact");
    CHECK(db.find(kMachineArm, "app_entry", hits, 16u) == 3u, "bucketed index keeps all 3 ARM app_entry postings");

    db.set_force_bucketed(false);
    CHECK(db.compact(), "single-pass compact B -> A");
    CHECK(db.stats().active_base == 'A' && db.stats().base_gen == 3u,
          "single-pass compact flipped B -> A gen=3");

    // 5. Power-cut recovery tests:
    // (a) Corrupt inactive/newer SYM{A|R}_B.IDX -> mount falls back cleanly to valid SYM{A|R}_A.IDX!
    // (b) Append torn trailing garbage to SYM{A|R}.LOG -> mount recovers prior delta & auto-compacts!
    CHECK(sd.add_disk_file_tracked("libvar-arm.lib", dir + "/libvar-arm.lib"), "add libvar");
    CHECK(db.on_file_saved("libvar-arm.lib"), "log libvar in SYM{A|R}.LOG");
    if (auto* logf = sd.find_file(kArmLogFile)) {
        // Append partial/corrupted record simulating power loss mid-write.
        const uint8_t torn[12] = {2u, 0u, 0u, 0u, 0xFFu, 0x00u, 0x00u, 0x00u, 0xDEu, 0xADu, 0xBEu, 0xEFu};
        logf->bytes.insert(logf->bytes.end(), torn, torn + sizeof(torn));
    }
    if (auto* bf = sd.find_file(kArmBaseFileB)) {
        // Corrupt SYMA_B.IDX body to simulate interrupted compaction.
        if (bf->bytes.size() > 80u) bf->bytes[72] ^= 0xFFu;
    }
    db.shutdown();
    CHECK(db.init(sd.db_io(), kMachineArm), "remount after simulated power cut succeeds");
    CHECK(db.find_first(kMachineArm, "lib_add_var", nullptr, true, first_hit) &&
          std::string(first_hit.module_name) == "libvar-arm.lib",
          "power-cut recovery preserved committed libvar record & healed torn log");
    CHECK(db.stats().delta_bytes == 0u, "torn tail healed via clean auto-compaction");

    // 6. External PC edits (add + delete + same-size in-place edit)
    CHECK(sd.add_disk_file_tracked("libwords-arm.lib", dir + "/libwords-arm.lib"), "external add libwords");
    CHECK(sd.remove_file("libvar-arm.lib"), "external delete libvar");
    CHECK(db.sync_sd(false), "sync_sd catches external add & delete");
    CHECK(!db.find_first(kMachineArm, "lib_add_var", nullptr, true, first_hit),
          "sync_sd removed externally deleted libvar");
    CHECK(db.find_first(kMachineArm, "_ZN5words3hitEv", nullptr, true, first_hit) &&
          std::string(first_hit.module_name) == "libwords-arm.lib",
          "sync_sd indexed externally added libwords");

    // 7. Interactive shell `symdb` commands + 30-line paged `symdb dump`
    struct sh_cap {
        std::string out;
        uint32_t    pauses{0u};
        uint32_t    max_pauses{2u};
    } cap{};
    agy::shell_env sh{};
    sh.machine = kMachineArm;
    sh.sym_db  = &db;
    sh.ctx     = &cap;
    sh.write_str = [](void* c, const char* s) noexcept { static_cast<sh_cap*>(c)->out += s; };
    CHECK(agy::shell_exec_line(sh, "symdb status") == 0 &&
          cap.out.find("Mini-LSM, ARM") != std::string::npos &&
          cap.out.find("SYMA_") != std::string::npos,
          "shell: symdb status shows ARM + SYMA_*.IDX");
    cap.out.clear();
    CHECK(agy::shell_exec_line(sh, "symdb find _ZN3dsp12dsp_last_avgEv") == 0 &&
          cap.out.find("libdsp-arm.lib") != std::string::npos &&
          cap.out.find("libdsp-riscv.lib") == std::string::npos,
          "shell: symdb find isolates ARM provider");
    // Test 30-line pager: continue twice (' '), then quit on 3rd pause ('q')!
    cap.out.clear();
    cap.pauses = 0u;
    sh.read_char = [](void* c) noexcept -> int {
        auto* sc = static_cast<sh_cap*>(c);
        ++sc->pauses;
        return (sc->pauses <= sc->max_pauses) ? ' ' : 'q';
    };
    CHECK(agy::shell_exec_line(sh, "symdb dump") == 0 && cap.pauses == 3u &&
          cap.out.find("-- More") != std::string::npos &&
          cap.out.find("End of DB") == std::string::npos,
          "shell: symdb dump pauses every 30 lines, continues on Space, quits on 'q'");
    sh.read_char = nullptr;
    CHECK(agy::shell_exec_line(sh, "symdb sync --crc") == 0, "shell: symdb sync --crc");
    CHECK(agy::shell_exec_line(sh, "symdb rebuild") == 0 && db.stats().base_gen == 1u,
          "shell: symdb rebuild");

    // 7b. The card is full: what cannot be written makes the database not complete, never wrong.
    sd.room = 0u;
    CHECK(sd.add_disk_file_tracked("libvar-arm.lib", dir + "/libvar-arm.lib"), "libvar on a full card");
    CHECK(!db.on_file_saved("libvar-arm.lib") && !db.complete(), "full card: a new library is not in the database, and it says so");
    CHECK(db.sync_sd(false) && !db.complete(), "full card: still not complete after a sync");
    CHECK(sd.remove_file("libwords-arm.lib"), "libwords deleted on the PC");
    CHECK(db.sync_sd(false) && !db.find_first(kMachineArm, "_ZN5words3hitEv", nullptr, true, first_hit),
          "full card: a deleted library is no longer offered");
    cap.out.clear();
    CHECK(agy::shell_exec_line(sh, "symdb status") == 0 && cap.out.find("NOT COMPLETE") != std::string::npos,
          "shell: symdb status says that it is not complete");
    sd.room = 0xFFFFFFFFu;
    CHECK(db.sync_sd(false) && db.complete() && db.find_first(kMachineArm, "lib_add_var", nullptr, true, first_hit),
          "room again: the next sync completes the database");
    sd.files.push_back(sim_sd_file{"broken-arm.lib", {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}});
    CHECK(db.sync_sd(false) && db.complete(),
          "a .lib that is no library has no symbols: the database stays complete");

    // 7c. More than one block of modules, with a compaction in the middle: none is lost.
    for (uint32_t i = 0u; i < 70u; ++i) {
        const std::string nm = "copy" + std::to_string(i) + "-arm.lib";
        CHECK(sd.add_disk_file_tracked(nm, dir + "/libwork-arm.lib"), "a copy of libwork");
    }
    CHECK(db.sync_sd(false) && db.complete() && db.stats().lib_count == 75u, "70 more libraries are in the database");
    db.shutdown();
    CHECK(db.init(sd.db_io(), kMachineArm) && db.sync_sd(false) && db.complete() && db.stats().lib_count == 75u,
          "and after a restart");
    CHECK(db.find_first(kMachineArm, "_ZN3dsp12dsp_last_avgEv", nullptr, true, first_hit), "libdsp is still found");

    db.shutdown();
    CHECK(agy::global_mem().stats().sram_used_bytes == 0u, "sym_db shutdown frees 100% of SRAM");

    // 8. Cold-load benchmark on real 32-library `app_many` (with 16-lib cycle!)
    //    AND `app_work` on a crowded 34-library SD card:
    //    compare SD file opens WITHOUT sym_db vs WITH sym_db (both ARM & RISC-V).
    auto bench_many = [&](uint16_t machine, const std::string& suf) {
        std::set<std::string> fw_names;
        {
            std::ifstream in(dir + "/firmware-" + suf + ".txt");
            for (std::string s; in >> s;) fw_names.insert(s);
        }
        struct fw_ctx { const std::set<std::string>* names; uint32_t thumb; } fwc{&fw_names, machine == kMachineArm ? 1u : 0u};

        auto run_once = [&](const std::string& target_app, uint32_t expect_libs,
                            bool use_db, uint32_t& out_opens, bool full = false) -> bool {
            sim_rw_sd bsd;
            for (uint32_t k = 0u; k < 32u; ++k) {
                char nm[80];
                std::snprintf(nm, sizeof(nm), "libmany_%02u_%s-%s.lib", k,
                              k == 0u ? "a_name_as_long_as_the_driver_of_a_card_can" : "with_a_long_name",
                              suf.c_str());
                if (!bsd.add_disk_file_tracked(nm, dir + "/" + nm)) return false;
            }
            if (!bsd.add_disk_file_tracked("libwork-" + suf + ".lib", dir + "/libwork-" + suf + ".lib")) return false;
            if (!bsd.add_disk_file_tracked("app_many-" + suf + ".elf", dir + "/app_many-" + suf + ".elf")) return false;
            if (!bsd.add_disk_file_tracked("app_work-" + suf + ".elf", dir + "/app_work-" + suf + ".elf")) return false;

            sym_db bdb;
            if (full) bsd.room = 0u;
            if (use_db) {
                if (!bdb.init(bsd.db_io(), machine) || !bdb.sync_sd(false)) return false;
            }
            // Reset open counter AFTER DB is warm (simulating normal boot with existing SYM{A|R}_A.IDX).
            bsd.opens = 0u;

            sim_nor_flash nor(1024u * 1024u);
            agy::flash_store store;
            store.init(nor.ops(), 1024u * 1024u, 1u);
            sim_tlb_env tlb;
            alignas(16) uint8_t veneers[kMaxVeneerSlots * kVeneerStride]{};

            loader_config c{};
            c.machine              = machine;
            c.share_va_base        = 0x61B01000u;
            c.share_va_end         = 0x61F00000u;
            c.asid_veneer_va       = 0x61B00000u;
            c.unresolved_trap_addr = 0x10001234u | fwc.thumb;
            c.veneer_sram_buf      = veneers;
            c.veneer_words_buf     = g_veneer_words;
            c.veneer_run_base      = 0x20008000u;
            c.app_globals_run_base = 0x20010000u;
            c.flash                = &store;
            c.sym_db               = use_db ? &bdb : nullptr;
            c.catalog              = bsd.ops();
            c.runtime              = runtime_resolver{
                [](void* vc, std::string_view nm, uint32_t& a) noexcept -> bool {
                    auto* fc = static_cast<const fw_ctx*>(vc);
                    if (!fc->names->count(std::string(nm))) return false;
                    a = 0x10002000u | fc->thumb;
                    return true;
                },
                &fwc};
            c.tlb = tlb.hooks();

            loader_engine eng;
            if (!eng.init(c)) return false;
            app_instance* app = nullptr;
            const auto st = eng.load_app(target_app.c_str(), app);
            out_opens = bsd.opens;
            const bool ok = (st == status::ok && app && app->nlibs == expect_libs);
            if (app) eng.unload_app(app);
            eng.shutdown();
            if (use_db) bdb.shutdown();
            return ok;
        };

        uint32_t opens_no_db = 0u, opens_with_db = 0u;
        CHECK(run_once("app_many-" + suf + ".elf", 32u, false, opens_no_db),
              ("app_many (" + suf + ") without sym_db").c_str());
        CHECK(run_once("app_many-" + suf + ".elf", 32u, true, opens_with_db),
              ("app_many (" + suf + ") WITH sym_db").c_str());
        std::printf("  [bench %s] app_many (32 libs, 16-lib cycle) SD opens: without sym_db=%u, WITH sym_db=%u\n",
                    suf.c_str(), opens_no_db, opens_with_db);
        CHECK(opens_with_db < opens_no_db, ("sym_db reduced cold-load SD opens for app_many (" + suf + ")").c_str());

        uint32_t w_no_db = 0u, w_with_db = 0u;
        CHECK(run_once("app_work-" + suf + ".elf", 1u, false, w_no_db),
              ("app_work (" + suf + ") on 33-lib card without sym_db").c_str());
        CHECK(run_once("app_work-" + suf + ".elf", 1u, true, w_with_db),
              ("app_work (" + suf + ") on 33-lib card WITH sym_db").c_str());
        std::printf("  [bench %s] app_work (1 lib on 33-lib card)  SD opens: without sym_db=%u, WITH sym_db=%u\n",
                    suf.c_str(), w_no_db, w_with_db);
        uint32_t w_full = 0u;
        CHECK(run_once("app_work-" + suf + ".elf", 1u, true, w_full, true) && w_full >= w_no_db,
              ("app_work (" + suf + ") on a full card: found by a search of all libraries").c_str());
        CHECK(w_with_db * 4u < w_no_db, ("sym_db gives >4x fewer SD opens for app_work (" + suf + ")").c_str());
    };
    bench_many(kMachineArm, "arm");
    bench_many(kMachineRiscv, "riscv");
    CHECK(agy::global_mem().stats().sram_used_bytes == 0u, "zero SRAM leaked after Test 13");
}

} // namespace symdb_test

// ============================================================================
// Test 20: a name that several libraries have: who is used, and the warning
// ============================================================================
namespace symdb_test {

std::vector<ambiguity> warned;

void same_names(const std::string& dir, const std::string& isa) {
    std::printf("[Test 20 - %s] the same name in two libraries\n", isa.c_str());
    alignas(4096) static uint8_t arena[512 * 1024];
    agy::global_mem().init(arena, sizeof(arena), 64u, nullptr, 0u);
    const bool        arm = isa == "arm";
    const uint16_t    m   = arm ? kMachineArm : kMachineRiscv;
    const std::string L = "-" + isa + ".lib", E = "-" + isa + ".elf";
    std::set<std::string> fw;
    {
        std::ifstream in(dir + "/firmware-" + isa + ".txt");
        for (std::string s; in >> s;) fw.insert(s);
    }
    {
        sim_rw_sd sd;
        for (const char* f : {"libdup_a", "libdup_b", "libdup_c", "libkinds", "libkinds2"}) CHECK(sd.add_disk_file_tracked(f + L, dir + "/" + f + L), f);
        for (const char* f : {"app_dup", "app_dup_ab", "app_dup_c", "app_dup_own", "app_kinds", "app_kinds2", "app_kinds3"}) CHECK(sd.add_disk_file_tracked(f + E, dir + "/" + f + E), f);
        sym_db db;
        CHECK(db.init(sd.db_io(), m) && db.sync_sd(false) && db.complete(), "database of the card");
        sim_nor_flash    nor(1024u * 1024u);
        agy::flash_store store;
        store.init(nor.ops(), 1024u * 1024u, 1u);
        sim_tlb_env tlb;
        alignas(16) static uint8_t veneers[kMaxVeneerSlots * kVeneerStride];
        loader_config c{};
        c.machine              = m;
        c.share_va_base        = 0x61B01000u;
        c.share_va_end         = 0x61F00000u;
        c.asid_veneer_va       = 0x61B00000u;
        c.unresolved_trap_addr = arm ? 0x10001235u : 0x10001234u;
        c.veneer_sram_buf      = veneers;
        c.veneer_words_buf     = g_veneer_words;
        c.veneer_run_base      = 0x20008000u;
        c.app_globals_run_base = 0x20010000u;
        c.flash                = &store;
        c.sym_db               = &db;
        c.catalog              = sd.ops();
        struct fw_ctx { const std::set<std::string>* names; uint32_t thumb; } fc{&fw, arm ? 1u : 0u};
        c.runtime = runtime_resolver{[](void* v, std::string_view nm, uint32_t& a) noexcept -> bool {
                                         auto* f = static_cast<const fw_ctx*>(v);
                                         if (!f->names->count(std::string(nm))) return false;
                                         a = 0x10002000u | f->thumb;
                                         return true;
                                     }, &fc};
        c.ambiguous = [](const ambiguity& w) noexcept { warned.push_back(w); warned.back().user = nullptr; };
        c.tlb       = tlb.hooks();
        auto eng = std::make_unique<loader_engine>();
        CHECK(eng->init(c), "loader");

        // Loads `app`; returns the libraries that it got. `to`: 1 or 2, whose dup_id() its code calls (Arm only).
        auto load = [&](const char* app, std::vector<const char*> named, int& to, bool& linked) -> std::string {
            warned.clear();
            app_instance* a = nullptr;
            const auto st = eng->load_app((app + E).c_str(), a, 4096u, 4096u, static_cast<int>(named.size()), named.data());
            CHECK(st == status::ok && a, (std::string(app) + ": " + status_name(st) + " " + eng->last_symbol()).c_str());
            if (!a) return "";
            std::string libs;
            to     = 0;
            linked = !a->cache_hit;
            for (uint32_t i = 0u; i < a->nlibs; ++i) {
                const std::string n = a->libs[i]->name();
                libs += n.substr(0, n.find('-')) + " ";
                uint32_t id = 0u;
                if (!eng->find_obj_export(*a->libs[i]->hdr, a->libs[i]->extent_off, "_Z6dup_idv", id)) continue;
                for (uint32_t o = 0u; o + 4u <= a->hdr->code_bytes; o += 2u) {
                    if (rd32_le(nor.mem.data() + a->extent_off + a->hdr->code_off + o) == id) to = n[7] == 'a' ? 1 : 2;
                }
            }
            eng->unload_app(a);
            return libs;
        };
        int  to = 0;
        bool linked = false;
        auto one = [&](const char* used, const char* other) {
            return warned.size() == 1u && warned[0].used == used + L && warned[0].other == other + L &&
                   std::string(warned[0].symbol) == "_Z6dup_idv" && warned[0].more == 0u;
        };
        CHECK(load("app_dup", {}, to, linked) == "libdup_a " && one("libdup_a", "libdup_b") && warned[0].user_kind == agy::flash_kind::app,
              "nobody chose: one warning, with the name and both libraries");
        CHECK(load("app_dup", {}, to, linked) == "libdup_a " && !linked && warned.empty(), "the linked copy again: nothing to say");
        CHECK(load("app_dup", {"libdup_b"}, to, linked) == "libdup_b " && warned.empty() && (!arm || to == 2),
              "(libdup_b) is used although libdup_a is loaded already, without a warning");
        CHECK(load("app_dup", {"libdup_a"}, to, linked) == "libdup_a " && linked && warned.empty() && (!arm || to == 1), "(libdup_a): another choice links the app again, not the library");

        CHECK(load("app_dup_ab", {"libdup_a"}, to, linked).size() == 18u && warned.empty() && (!arm || to == 1), "both needed, (libdup_a) gives the name");
        CHECK(load("app_dup_ab", {"libdup_b"}, to, linked).size() == 18u && linked && warned.empty() && (!arm || to == 2), "both needed, (libdup_b): linked again");
        CHECK(load("app_dup_ab", {"libdup_b", "libdup_a"}, to, linked).size() == 18u && (!arm || to == 2), "both named: the first one");
        CHECK(load("app_dup_ab", {"libdup_a", "libdup_b"}, to, linked).size() == 18u && (!arm || to == 1), "both named: the first one, the other way");
        load("app_dup_ab", {}, to, linked);
        CHECK(warned.size() == 1u && std::string(warned[0].symbol) == "_Z6dup_idv", "dup_same is an inline template in both: no conflict, only dup_id is told");

        load("app_dup_c", {}, to, linked);
        CHECK(warned.size() == 1u && warned[0].user_kind == agy::flash_kind::shlib, "a library that needs the name: the warning names it");

        app_instance* own = nullptr;
        const auto    ost = eng->load_app(("app_dup_own" + E).c_str(), own);
        CHECK(ost == status::duplicate_symbol && !own && std::string(eng->last_symbol()) == "_Z6dup_idv", (std::string("the app and its library both have the name: refused, ") + status_name(ost)).c_str());

        CHECK(load("app_kinds", {}, to, linked).find("libkinds ") != std::string::npos && warned.empty(), "app_kinds: every kind of symbol, no conflict");
        const auto    links = eng->stats().shlib_links;
        app_instance *a1 = nullptr, *a2 = nullptr, *a3 = nullptr;
        CHECK(eng->load_app(("app_kinds" + E).c_str(), a1) == status::ok && eng->load_app(("app_kinds2" + E).c_str(), a2) == status::ok &&
              eng->load_app(("app_kinds3" + E).c_str(), a3) == status::ok && a1->nlibs == 2u && a2->nlibs == 2u && a3->nlibs == 2u &&
              a1->libs[0] == a2->libs[0] && a1->libs[1] == a2->libs[1] && a1->libs[0] == a3->libs[0] && a1->libs[1] == a3->libs[1] &&
              eng->stats().shlib_links == links, "three apps together share one copy of the two libraries");
        if (a3) eng->unload_app(a3);
        if (a2) eng->unload_app(a2);
        if (a1) eng->unload_app(a1);
        eng->shutdown();
        db.shutdown();
    }
    CHECK(agy::global_mem().stats().sram_used_bytes == 0u, "nothing left behind");
}

} // namespace symdb_test

namespace spawn_shm_test {

void run(const std::string& dir) {
    std::printf("[Test 18] Direct Shared RAM (2 KB SRAM & 0.5 MB PSRAM) + spawn/wait/kill/shm + app_prod/app_cons\n");
    alignas(4096) static uint8_t arena[512 * 1024];
    agy::global_mem().init(arena, sizeof(arena), 64u, nullptr, 0u);

    // 1. Direct Shared RAM: 2 KB Non-PSRAM SRAM mode
    static std::mutex shm_mtx;
    auto lk = []() noexcept { shm_mtx.lock(); };
    auto ul = []() noexcept { shm_mtx.unlock(); };
    CHECK(agy::shm::init(nullptr, agy::shm::kNonPsramBytes, false, lk, ul),
          "agy::shm init 2 KB non-PSRAM SRAM");
    CHECK(agy_shm_base() != nullptr && agy_shm_size() == 2048u,
          "agy_shm_size() == 2048 B on non-PSRAM");
    CHECK((reinterpret_cast<uintptr_t>(agy_shm_base()) & 31u) == 0u,
          "agy_shm_base() is 32-byte aligned");

    void* s1 = agy_shm_open("ring", 1088u, AGY_SHM_CREAT | AGY_SHM_EXCL);
    CHECK(s1 != nullptr && (reinterpret_cast<uintptr_t>(s1) & 31u) == 0u,
          "agy_shm_open creates 1,088 B SPSC ring inside 2 KB SRAM");
    CHECK(agy_shm_open("ring", 1088u, AGY_SHM_CREAT | AGY_SHM_EXCL) == nullptr,
          "AGY_SHM_EXCL rejects duplicate segment");
    void* s1_b = agy_shm_open("ring", 1088u, AGY_SHM_CREAT);
    CHECK(s1_b == s1, "second open attaches to identical direct RAM address");
    std::memset(s1, 0x5A, 128u);
    CHECK(static_cast<uint8_t*>(s1_b)[64] == 0x5Au, "shared bytes visible across handles");
    // Open with AGY_SHM_TRUNC zeroes content
    CHECK(agy_shm_open("ring", 1088u, AGY_SHM_CREAT | AGY_SHM_TRUNC) == s1 &&
          static_cast<uint8_t*>(s1)[64] == 0u,
          "AGY_SHM_TRUNC zeroes existing segment");

    // Exhaustion check: 2048 - 1088 = 960 B left, so 1024 B must fail while 512 B succeeds!
    CHECK(agy_shm_open("too_big", 1024u, AGY_SHM_CREAT) == nullptr,
          "rejects allocation exceeding 2 KB SRAM budget");
    void* s2 = agy_shm_open("meta", 512u, AGY_SHM_CREAT);
    CHECK(s2 != nullptr && s2 != s1, "second segment fits in remaining 960 B");
    agy::shm::seg_info si{};
    CHECK(agy::shm::stat("ring", si) && si.ref_count == 3u && si.size == 1088u,
          "stat reports exact size and ref_count");
    CHECK(agy_shm_close("ring") == 0 && agy_shm_close("ring") == 0 && agy_shm_close("ring") == 0,
          "close decrements ref_count to 0");
    CHECK(agy_shm_open("ring", 0xFFFFFFF8u, AGY_SHM_CREAT) == nullptr, "a size near 4 GB is refused");
    CHECK(agy_shm_close("meta") == 0 && agy_shm_unlink("ring") == 0 && agy_shm_unlink("meta") == 0,
          "unlink reclaims named segments");

    // Two apps and the system. Only the last one that closes frees a segment without a name.
    static const void* who = nullptr;
    static const int   app_1 = 1, app_2 = 2;
    agy::shm::set_owner_hook([]() -> const void* { return who; });
    who      = &app_1;
    auto* a1 = static_cast<uint8_t*>(agy_shm_open("seg", 1024u, AGY_SHM_CREAT));
    who      = &app_2;
    CHECK(a1 && agy_shm_open("seg", 1024u, 0u) == a1, "two apps open the same segment");
    who = nullptr;
    CHECK(agy_shm_unlink("seg") == 0 && agy_shm_unlink("seg") != 0 && !agy::shm::stat("seg", si),
          "unlink takes the name away at once");
    a1[7] = 0x77u;
    CHECK(agy_shm_open("seg", 1536u, AGY_SHM_CREAT) == nullptr && agy::shm::region_info().used_bytes == 1024u,
          "the memory is not given to anybody while it is open");
    auto* a2 = static_cast<uint8_t*>(agy_shm_open("seg", 512u, AGY_SHM_CREAT));
    CHECK(a2 && (a2 >= a1 + 1024u || a2 + 512u <= a1) && a1[7] == 0x77u, "a new segment with that name has its own memory");
    who = &app_1;
    CHECK(agy_shm_close("seg") == 0 && agy::shm::stat("seg", si) && si.ref_count == 1u && si.size == 512u,
          "an app closes what it opened, not the new one");
    agy::shm::release_owner(&app_2);
    CHECK(agy::shm::region_info().used_bytes == 512u, "an app that ends without closing: its segments are closed");
    who = nullptr;
    CHECK(agy_shm_close("seg") == 0 && agy_shm_unlink("seg") == 0, "the new one goes too");
    agy::shm::set_owner_hook(nullptr);
    CHECK(agy::shm::region_info().seg_count == 0u && agy::shm::region_info().used_bytes == 0u,
          "2 KB region 100% free after unlink");

    // 2. Direct Shared RAM: 0.5 MB (512 KB) PSRAM mode
    std::vector<uint8_t> psram_ipc(agy::shm::kPsramBytes + 64u, 0u);
    uintptr_t p_aligned = (reinterpret_cast<uintptr_t>(psram_ipc.data()) + 31u) & ~uintptr_t(31u);
    CHECK(agy::shm::init(reinterpret_cast<void*>(p_aligned), agy::shm::kPsramBytes, true, lk, ul),
          "agy::shm init 0.5 MB (512 KB) PSRAM");
    CHECK(agy_shm_size() == 512u * 1024u && agy::shm::region_info().is_psram,
          "agy_shm_size() == 524,288 B in PSRAM mode");
    void* pA = agy_shm_open("bufA", 128u * 1024u, AGY_SHM_CREAT);
    void* pB = agy_shm_open("bufB", 256u * 1024u, AGY_SHM_CREAT);
    void* pC = agy_shm_open("bufC", 64u * 1024u, AGY_SHM_CREAT);
    CHECK(pA && pB && pC, "allocates 128 KB + 256 KB + 64 KB (448 KB) inside 512 KB PSRAM");
    CHECK(agy_shm_open("bufD", 128u * 1024u, AGY_SHM_CREAT) == nullptr,
          "rejects 128 KB when only 64 KB remains in 512 KB PSRAM");
    CHECK(agy_shm_unlink("bufB") == 0 && agy_shm_close("bufB") == 0, "unlink and close middle 256 KB segment");
    void* pB2 = agy_shm_open("bufB2", 200u * 1024u, AGY_SHM_CREAT);
    CHECK(pB2 == pB, "first-fit reuses unlinked 256 KB hole");
    CHECK(agy::shm::clear() == 3u && agy::shm::region_info().seg_count == 3u, "clear() takes the names; what is open stays");
    agy::shm::release_owner(nullptr);
    CHECK(agy::shm::region_info().seg_count == 0u && agy::shm::region_info().used_bytes == 0u,
          "agy::shm::clear() resets 512 KB PSRAM region");

    // 3. Shell `spawn`, `wait`, `kill`, `ps`, `shm` parsing & dispatch tests
    struct mock_job_env {
        bool                                         last_wait_all{false};
        std::vector<std::string>                     apps;
        std::vector<std::vector<std::string>>        argvs;
        std::vector<std::vector<std::string>>        libs;
        int                                          last_wait_pid{-99};
        std::string                                  last_kill_target;
        bool                                         ps_called{false};
        std::string                                  out;
    } mj{};

    agy::shell_env sh{};
    sh.machine   = agy::reloc::kMachineArm;
    sh.ctx       = &mj;
    sh.write_str = [](void* c, const char* s) noexcept { static_cast<mock_job_env*>(c)->out += s; };
    sh.spawn_apps = [](void* c, const agy::shell_spawn_spec* specs, uint32_t count, bool wait_all) noexcept -> int {
        auto* m = static_cast<mock_job_env*>(c);
        m->last_wait_all = wait_all;
        m->apps.clear(); m->argvs.clear(); m->libs.clear();
        for (uint32_t i = 0u; i < count; ++i) {
            m->apps.emplace_back(specs[i].app_name);
            std::vector<std::string> av, lv;
            for (int a = 0; a < specs[i].app_argc; ++a) av.emplace_back(specs[i].app_argv[a]);
            for (int l = 0; l < specs[i].lib_count; ++l) lv.emplace_back(specs[i].lib_names[l]);
            m->argvs.push_back(std::move(av));
            m->libs.push_back(std::move(lv));
        }
        return 0;
    };
    sh.wait_jobs = [](void* c, int pid) noexcept -> int {
        static_cast<mock_job_env*>(c)->last_wait_pid = pid;
        return 0;
    };
    sh.kill_jobs = [](void* c, const char* t) noexcept -> int {
        static_cast<mock_job_env*>(c)->last_kill_target = t ? t : "";
        return 0;
    };
    sh.list_jobs = [](void* c) noexcept -> bool {
        static_cast<mock_job_env*>(c)->ps_called = true;
        return true;
    };

    // 3a. Shorthand background spawn with parenthesized libs
    CHECK(agy::shell_exec_line(sh, "spawn app_alpha (libdsp) app_beta (libdsp)") == 0,
          "spawn shorthand parses two apps with libs");
    CHECK(!mj.last_wait_all && mj.apps.size() == 2u &&
          mj.apps[0] == "app_alpha-arm.elf" && mj.apps[1] == "app_beta-arm.elf" &&
          mj.libs[0].size() == 1u && mj.libs[0][0] == "libdsp" &&
          mj.libs[1].size() == 1u && mj.libs[1][0] == "libdsp",
          "spawn shorthand passes resolved ELF names & libs with wait_all=false");

    // 3b. Semicolon form with -w, per-app main() params, and libs
    CHECK(agy::shell_exec_line(sh, "spawn -w app_prod --count 64 --seg s1 ; app_cons --count 64 --seg s1 --unlink") == 0,
          "spawn -w semicolon form parses per-app params");
    CHECK(mj.last_wait_all && mj.apps.size() == 2u &&
          mj.apps[0] == "app_prod-arm.elf" && mj.apps[1] == "app_cons-arm.elf" &&
          (mj.argvs[0] == std::vector<std::string>{"app_prod", "--count", "64", "--seg", "s1"}) &&
          (mj.argvs[1] == std::vector<std::string>{"app_cons", "--count", "64", "--seg", "s1", "--unlink"}) &&
          mj.libs[0].empty() && mj.libs[1].empty(),
          "spawn -w semicolon form preserves exact argv per app");

    // 3c. Semicolon form combining params + parenthesized libs
    CHECK(agy::shell_exec_line(sh, "spawn --wait app_work -v p1 (libwork) ; app_alpha (libdsp)") == 0,
          "spawn --wait semicolon form with params + (libs)");
    CHECK(mj.last_wait_all && mj.apps.size() == 2u &&
          (mj.argvs[0] == std::vector<std::string>{"app_work", "-v", "p1"}) &&
          (mj.libs[0] == std::vector<std::string>{"libwork"}) &&
          (mj.argvs[1] == std::vector<std::string>{"app_alpha"}) &&
          (mj.libs[1] == std::vector<std::string>{"libdsp"}),
          "spawn --wait separates params and (libs) in each segment");

    // 3c-2. Single background app with flags (no ';' required!)
    CHECK(agy::shell_exec_line(sh, "spawn app_prod --forever --seg live_r") == 0 &&
          !mj.last_wait_all && mj.apps.size() == 1u &&
          mj.apps[0] == "app_prod-arm.elf" &&
          (mj.argvs[0] == std::vector<std::string>{"app_prod", "--forever", "--seg", "live_r"}),
          "spawn single background app with --flags parses as 1 app with argv");

    // 3d. Syntax errors rejected cleanly
    // 3c-3. Option -p, in any order with -w, and only before the name of the app
    static uint32_t s_on, s_off;
    s_on = s_off = 0u;
    sh.report_loads = [](void*, bool on) noexcept { ++(on ? s_on : s_off); };
    CHECK(agy::shell_exec_line(sh, "spawn -p -w app_alpha app_beta") == 0 && mj.last_wait_all && mj.apps.size() == 2u &&
          s_on == 1u && s_off == 1u, "spawn -p -w: both options");
    CHECK(agy::shell_exec_line(sh, "spawn -w -p app_alpha") == 0 && mj.last_wait_all && mj.apps.size() == 1u &&
          s_on == 2u && s_off == 2u, "spawn -w -p: the same");
    CHECK(agy::shell_exec_line(sh, "spawn app_prod -p") == 0 && (mj.argvs[0] == std::vector<std::string>{"app_prod", "-p"}) &&
          s_on == 2u, "spawn app -p: the option is for the app");

    CHECK(agy::shell_exec_line(sh, "spawn") != 0, "spawn without args returns error");
    CHECK(agy::shell_exec_line(sh, "spawn app_alpha (libdsp") != 0, "spawn unclosed '(' returns error");

    // 3e. wait, kill, ps, shm commands
    CHECK(agy::shell_exec_line(sh, "wait") == 0 && mj.last_wait_pid == 0, "wait (all) passes pid=0");
    CHECK(agy::shell_exec_line(sh, "wait 7") == 0 && mj.last_wait_pid == 7, "wait 7 passes pid=7");
    CHECK(agy::shell_exec_line(sh, "kill app_prod") == 0 && mj.last_kill_target == "app_prod", "kill app_prod");
    CHECK(agy::shell_exec_line(sh, "kill all") == 0 && mj.last_kill_target == "all", "kill all");
    CHECK(agy::shell_exec_line(sh, "ps") == 0 && mj.ps_called, "ps invokes list_jobs");
    (void)agy_shm_open("demo_seg", 256u, AGY_SHM_CREAT);
    mj.out.clear();
    CHECK(agy::shell_exec_line(sh, "shm") == 0 && mj.out.find("demo_seg") != std::string::npos,
          "shm lists active Direct Shared RAM segment");
    mj.out.clear();
    CHECK(agy::shell_exec_line(sh, "shm rm demo_seg") == 0 && mj.out.find("still open") != std::string::npos,
          "shm rm says that the segment is still open");
    CHECK(agy_shm_close("demo_seg") == 0 && agy::shm::region_info().seg_count == 0u,
          "shm rm unlinks named segment");
    CHECK(agy_shm_open("tmp1", 128u, AGY_SHM_CREAT) && agy_shm_close("tmp1") == 0, "a segment that nobody has open");
    CHECK(agy::shell_exec_line(sh, "shm clear") == 0 && agy::shm::region_info().seg_count == 0u,
          "shm clear frees all segments");

    // 4. Real ARM & RISC-V ET_REL loading of app_prod and app_cons!
    for (int isa = 0; isa < 2; ++isa) {
        const uint16_t mach = (isa == 0) ? agy::reloc::kMachineArm : agy::reloc::kMachineRiscv;
        const std::string suf = (isa == 0) ? "arm" : "riscv";
        sim_sd_catalog sd;
        CHECK(sd.add_disk_file("app_prod-" + suf + ".elf", dir + "/app_prod-" + suf + ".elf"),
              ("load app_prod-" + suf + ".elf from disk").c_str());
        CHECK(sd.add_disk_file("app_cons-" + suf + ".elf", dir + "/app_cons-" + suf + ".elf"),
              ("load app_cons-" + suf + ".elf from disk").c_str());

        sim_nor_flash nor(512u * 1024u);
        agy::flash_store store;
        store.init(nor.ops(), 512u * 1024u, 1u);
        sim_tlb_env tlb;
        alignas(16) uint8_t veneers[agy::reloc::kMaxVeneerSlots * agy::reloc::kVeneerStride]{};
        agy::reloc::loader_config lcfg{};
        lcfg.machine              = mach;
        lcfg.share_va_base        = 0x6F001000u;
        lcfg.share_va_end         = 0x6FF00000u;
        lcfg.asid_veneer_va       = 0x6F000000u;
        lcfg.unresolved_trap_addr = (mach == agy::reloc::kMachineArm) ? 0x10001235u : 0x10001234u;
        lcfg.veneer_sram_buf      = veneers;
        lcfg.veneer_words_buf     = g_veneer_words;
        lcfg.veneer_run_base      = 0x20008000u;
        lcfg.app_globals_run_base = 0x20010000u;
        lcfg.flash                = &store;
        lcfg.catalog              = sd.ops();
        lcfg.runtime              = agy::reloc::runtime_resolver{agy::runtime_symbol_find, nullptr};
        lcfg.tlb                  = tlb.hooks();
        agy::reloc::loader_engine eng;
        CHECK(eng.init(lcfg), ("loader init for app_prod/app_cons (" + suf + ")").c_str());

        agy::reloc::app_instance *ap = nullptr, *ac = nullptr;
        CHECK(eng.load_app(("app_prod-" + suf + ".elf").c_str(), ap) == agy::reloc::status::ok && ap,
              ("app_prod-" + suf + ".elf links cleanly with agy_shm_* & agy_should_stop").c_str());
        CHECK(eng.load_app(("app_cons-" + suf + ".elf").c_str(), ac) == agy::reloc::status::ok && ac,
              ("app_cons-" + suf + ".elf links concurrently alongside app_prod").c_str());
        if (ap) eng.unload_app(ap);
        if (ac) eng.unload_app(ac);
        eng.shutdown();
    }
    CHECK(agy::global_mem().stats().sram_used_bytes == 0u, "zero SRAM leaked after Test 18");
}

} // namespace spawn_shm_test

// "[pid name] " in front of the lines of apps that run at the same time.
static std::string s_console;
static void marked_lines() {
    std::printf("[Test 19] [pid name] in front of the lines of several apps\n");
    static agy::reloc::app_instance a, b, c;
    int spaces[3];
    auto set = [&](agy::reloc::app_instance& x, const char* name, int* space) {
        x = agy::reloc::app_instance{};
        std::snprintf(x.name, sizeof(x.name), "%s", name);
        x.tlb_space = space;
    };
    auto print = [](agy::reloc::app_instance& x, const char* fmt, ...) {
        va_list ap;
        va_start(ap, fmt);
        const auto* m = agy::app_print_marked(x.tlb_space);
        const int   n = m ? agy::app_vprintf(*m, fmt, ap) : -1;
        va_end(ap);
        return n;
    };
    auto got = [](const char* want) { const bool ok = s_console == want; s_console.clear(); return ok; };
    agy::app_print_set_tap([](const char* s, uint32_t n) { s_console.append(s, n); });
    set(a, "app_one-arm.elf", &spaces[0]);
    set(b, "app_two-riscv.elf", &spaces[1]);
    set(c, "other.elf", &spaces[2]);

    agy::app_print_open(a, 7u);
    CHECK(print(a, "x\n") == -1 && agy::app_print_marked(nullptr) == nullptr && got(""), "one app alone is not marked");
    agy::app_print_open(b, 8u);
    CHECK(print(a, "n=%d\n", 5) == 4 && got("[7 app_one] n=5\n"), "with a second app, also the first one is marked");
    CHECK(print(b, "a\nb\n\nc\n") == 7 && got("[8 app_two] a\n[8 app_two] b\n[8 app_two] \n[8 app_two] c\n"), "each line of one print");
    print(a, "one ");
    print(a, "two\n");
    CHECK(got("[7 app_one] one two\n"), "a line in pieces is marked once");
    print(a, "one ");
    print(b, "B\n");
    print(a, "two\n");
    CHECK(got("[7 app_one] one \n[8 app_two] B\n[7 app_one] two\n"), "another app in the middle of a line starts a new one");
    const std::string lng(500, 'q');
    CHECK(print(a, "%s\n", lng.c_str()) == 501 && got(("[7 app_one] " + lng + "\n").c_str()), "a long line is complete");
    CHECK(agy::app_puts(*agy::app_print_marked(&spaces[1]), "") == 1 && got("[8 app_two] \n"), "puts");
    print(b, "no end");
    agy::app_print_close(b);
    CHECK(got("[8 app_two] no end\n") && agy::app_print_marked(&spaces[1]) == nullptr, "an app that ends in the middle of a line");
    CHECK(print(a, "x\n") == 2 && got("[7 app_one] x\n"), "the one that is left stays marked until its end");
    agy::app_print_close(a);
    agy::app_print_open(c, 9u);
    CHECK(print(c, "x\n") == -1, "a new one alone is not marked");
    agy::app_print_close(c);
    agy::app_print_set_tap(nullptr);
}

int main(int argc, char** argv) {
    // Initialize global mem_mgr with a 512 KB host SRAM arena for the test suite.
    alignas(4096) static uint8_t g_arena[512 * 1024];
    agy::global_mem().init(g_arena, sizeof(g_arena), 64u, nullptr, 0u);

    test_mem_mgr_sram_only();
    test_mem_mgr_psram_extension();
    test_sd_fat_cache();
    test_flash_store_dual_dir();
    test_sym_index_odr();

    const std::string mod_dir = (argc > 1) ? argv[1] : "build_mods";
    test_real_et_rel("ARM Cortex-M33",  agy::reloc::kMachineArm,   mod_dir, "arm");
    test_real_et_rel("RISC-V Hazard3", agy::reloc::kMachineRiscv, mod_dir, "riscv");
    test_complex_cpp_multilib("ARM Cortex-M33",  agy::reloc::kMachineArm,   mod_dir, "arm");
    test_complex_cpp_multilib("RISC-V Hazard3", agy::reloc::kMachineRiscv, mod_dir, "riscv");
    test_interactive_shell(mod_dir);
    regress::run(mod_dir);
    regress::pairs(mod_dir, agy::reloc::kMachineArm, "arm");
    regress::pairs(mod_dir, agy::reloc::kMachineRiscv, "riscv");
    regress::tables(mod_dir, agy::reloc::kMachineArm, "arm");
    regress::named(mod_dir, agy::reloc::kMachineArm, "arm");
    regress::combinations(mod_dir, agy::reloc::kMachineArm, "arm");
    regress::combinations(mod_dir, agy::reloc::kMachineRiscv, "riscv");
    regress::tables(mod_dir, agy::reloc::kMachineRiscv, "riscv");
    regress::named(mod_dir, agy::reloc::kMachineRiscv, "riscv");
    cxx::heap();
    cxx::atomics();
    cxx::libcxx(mod_dir, agy::reloc::kMachineArm, "arm");
    cxx::libcxx(mod_dir, agy::reloc::kMachineRiscv, "riscv");
    cxx::large_app(mod_dir, agy::reloc::kMachineArm, "arm", 232u);
    cxx::large_app(mod_dir, agy::reloc::kMachineRiscv, "riscv", 208u);
    marked_lines();
    symdb_test::run(mod_dir);
    for (const char* isa : {"arm", "riscv"}) symdb_test::same_names(mod_dir, isa);
    spawn_shm_test::run(mod_dir);

    std::printf("\n====================================================\n");
    std::printf("  Agy-ShLib Test Suite: %d passed, %d failed\n", g_pass, g_fail);
    std::printf("====================================================\n");
    return g_fail == 0 ? 0 : 1;
}
