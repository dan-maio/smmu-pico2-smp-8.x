/**
 * @file main.cpp
 * @brief RP2350 Agy-ShLib Firmware (~1,100 lines):
 *        Unified Dynamic SRAM (+ auto PSRAM Tier 1) + libtlb_smmu +
 *        SPI0 FAT32 Sector LRU Cache + Single-Copy Flash XIP Store + agy::reloc.
 */

#include "agy_shell.hpp"
#include "agy_shm.hpp"
#include "cpp_runtime.hpp"
#include "flash_store.hpp"
#include "mem_mgr.hpp"
#include "tlb_tables.hpp"
#include "app_print.hpp"
#include "wait_list.hpp"
#include "sd_fat_cache.hpp"
#include "sym_db.hpp"
#include "load_report.hpp"
#include "../loader/agy_reloc.hpp"
#if defined(AGY_BOARD_TEST)
#include "../tests/board/board_test.hpp"
#endif

#include <cmsis-plus/rtos/os.h>
#include <tlb_smmu/flash_rp2350.h>
#include <tlb_smmu/posix.h>
#include <tlb_smmu/uos_smp.h>
#include "fat32.h"
#if defined(__arm__)
#include "scl/unwind-exidx.h"
#endif

#include <cstdio>
#include <cstring>
#if !defined(__riscv)
#include <bsp/uart.hpp>
#endif

extern "C" {
extern char __agy_arena_start[];
extern char __agy_arena_end[];
extern char __flash_image_end[];
}

#ifndef AGY_STORE_BASE
#define AGY_STORE_BASE 0x10080000u
#endif
#ifndef AGY_STORE_BYTES
#define AGY_STORE_BYTES (3584u * 1024u) /* 3.5 MB on 4 MB Pico 2 */
#endif

namespace {

#if defined(__riscv)
constexpr uint16_t kHostMachine = agy::reloc::kMachineRiscv;
#else
constexpr uint16_t kHostMachine = agy::reloc::kMachineArm;
#endif

os::rtos::mutex s_mem_mtx{"mem"};
os::rtos::mutex s_fs_mtx{"fs"};
os::rtos::mutex s_shm_mtx{"shm"};
os::rtos::mutex s_loader_mtx{"ldr"};
fat32_vol_t     s_fs{};
agy::flash_store          s_flash;
agy::symdb::sym_db        s_symdb;
agy::reloc::loader_engine s_loader;
// At a fixed place: the libraries in the flash hold these addresses.
alignas(16) uint8_t s_veneers[agy::reloc::kMaxVeneerSlots * agy::reloc::kVeneerStride];

// ---- RP2350 QSPI NOR Flash ops (parks Core 1 cleanly per sector write) -----
struct rp2350_flash_ctx {
    uint32_t store_base;
};
rp2350_flash_ctx s_fctx{AGY_STORE_BASE};

const uint8_t* rp_xip_ptr(void* c, uint32_t off) noexcept {
    auto* fc = static_cast<rp2350_flash_ctx*>(c);
    return reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(fc->store_base + off));
}

uint32_t rp_xip_run_addr(void* c, uint32_t off) noexcept {
    return static_cast<rp2350_flash_ctx*>(c)->store_base + off;
}

void rp_flash_exec(const mu_flash_op* ops, uint32_t n) noexcept {
    tlb_uos_core1_park_request();
    while (!tlb_uos_core1_park_acked()) {}
    mu_flash_run(ops, n);
    tlb_uos_core1_park_release();
    while (tlb_uos_core1_park_acked()) {}
}

bool rp_erase_sector(void* c, uint32_t off) noexcept {
    auto* fc = static_cast<rp2350_flash_ctx*>(c);
    const mu_flash_op op{(fc->store_base - MU_FLASH_XIP_BASE) + off, MU_FLASH_SECTOR, nullptr};
    rp_flash_exec(&op, 1u);
    return true;
}

bool rp_program_page(void* c, uint32_t off, const uint8_t* src, uint32_t len) noexcept {
    auto* fc = static_cast<rp2350_flash_ctx*>(c);
    const mu_flash_op op{(fc->store_base - MU_FLASH_XIP_BASE) + off, len, src};
    rp_flash_exec(&op, 1u);
    return true;
}

void rp_flush_xip(void*) noexcept { mu_flash_xip_flush(); }

// ---- FAT32 + C4 Sector LRU Cache catalog adapter ---------------------------
struct open_fat_handle {
    fat32_file_t             file;
    uint32_t*                clus_map;
    uint32_t                 clus_count;
    agy::cached_byte_source  cached;
};

bool fat_read_sector_cb(void* ctx, uint32_t file_sector, uint8_t dst[512]) noexcept {
    auto* h = static_cast<open_fat_handle*>(ctx);
    const uint32_t off = file_sector * 512u;
    if (off >= h->file.size) return false;
    uint32_t len = h->file.size - off;
    if (len > 512u) len = 512u;
    std::memset(dst, 0, 512u);
    s_fs_mtx.lock();
    const int rc = fat32_file_read_at(&h->file, h->clus_map, h->clus_count, off, dst, len);
    s_fs_mtx.unlock();
    return rc >= 0;
}

bool sd_list_suffix(void*, const char* suffix,
                    void (*cb)(const char* name, uint32_t size, void* u),
                    void* u) noexcept {
    if (!s_fs.mounted) return false;
    struct lctx {
        const char* suf;
        void (*cb)(const char*, uint32_t, void*);
        void* u;
    } ctx{suffix, cb, u};
    s_fs_mtx.lock();
    const int rc = fat32_list_root(
        &s_fs,
        [](const fat32_dirent_info_t* e, void* c) {
            auto* lc = static_cast<lctx*>(c);
            if ((e->attr & 0x10u) != 0u) return;
            const size_t n = std::strlen(e->name), ns = std::strlen(lc->suf);
            if (n <= ns) return;
            bool match = true;
            for (size_t i = 0; i < ns && match; ++i) {
                char a = e->name[n - ns + i], b = lc->suf[i];
                if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
                match = (a == b);
            }
            if (match) lc->cb(e->name, e->size, lc->u);
        },
        &ctx);
    s_fs_mtx.unlock();
    return rc >= 0;
}

bool sd_open_file(void*, const char* name, loader::byte_source*& out_src,
                  uint32_t& out_size, uint32_t& out_crc, void*& out_tok) noexcept {
    if (!s_fs.mounted) return false;
    auto* h = static_cast<open_fat_handle*>(
        agy::global_mem().alloc(sizeof(open_fat_handle), 8u, agy::mem_tier::any));
    if (!h) return false;
    new (h) open_fat_handle{};

    s_fs_mtx.lock();
    const int orc = fat32_file_open(&s_fs, name, &h->file);
    s_fs_mtx.unlock();
    if (orc != 0) {
        h->~open_fat_handle();
        agy::global_mem().free(h);
        return false;
    }

    const uint32_t nclus = (h->file.size + h->file.cluster_bytes - 1u) / h->file.cluster_bytes;
    h->clus_map = static_cast<uint32_t*>(
        agy::global_mem().alloc((nclus ? nclus : 1u) * 4u, 4u, agy::mem_tier::any));
    if (!h->clus_map) {
        h->~open_fat_handle();
        agy::global_mem().free(h);
        return false;
    }

    s_fs_mtx.lock();
    const int crc_chain = fat32_file_chain(&h->file, h->clus_map, nclus ? nclus : 1u, &h->clus_count);
    s_fs_mtx.unlock();
    if (crc_chain != 0) {
        agy::global_mem().free(h->clus_map);
        h->~open_fat_handle();
        agy::global_mem().free(h);
        return false;
    }

    agy::file_reader_ops rops{fat_read_sector_cb, h->file.size, h};
    if (!h->cached.init(rops, nullptr, agy::cached_byte_source::kDefaultSlots) ||
        !h->cached.compute_crc32(out_crc)) {
        agy::global_mem().free(h->clus_map);
        h->~open_fat_handle();
        agy::global_mem().free(h);
        return false;
    }

    out_src  = &h->cached;
    out_size = h->file.size;
    out_tok  = h;
    return true;
}

void sd_close_file(void*, void* tok) noexcept {
    if (!tok) return;
    auto* h = static_cast<open_fat_handle*>(tok);
    if (h->clus_map) agy::global_mem().free(h->clus_map);
    h->~open_fat_handle();
    agy::global_mem().free(h);
}

// ---- FAT32 adapter for persistent Mini-LSM sym_db --------------------------
bool symdb_list_root(void*,
                     void (*cb)(const char* name, uint32_t size, uint32_t first_clus, void* u),
                     void* u) noexcept {
    if (!s_fs.mounted) return false;
    struct lctx {
        void (*cb)(const char*, uint32_t, uint32_t, void*);
        void* u;
    } ctx{cb, u};
    s_fs_mtx.lock();
    const int rc = fat32_list_root(
        &s_fs,
        [](const fat32_dirent_info_t* e, void* c) {
            auto* lc = static_cast<lctx*>(c);
            if ((e->attr & 0x10u) != 0u) return;
            lc->cb(e->name, e->size, e->first_clus, lc->u);
        },
        &ctx);
    s_fs_mtx.unlock();
    return rc >= 0;
}

void* symdb_open_rw(void*, const char* name, unsigned mode) noexcept {
    if (!s_fs.mounted) return nullptr;
    auto* fh = static_cast<fat32_fh_t*>(
        agy::global_mem().alloc(sizeof(fat32_fh_t), 8u, agy::mem_tier::any));
    if (!fh) return nullptr;
    std::memset(fh, 0, sizeof(fat32_fh_t));
    s_fs_mtx.lock();
    const int rc = fat32_fh_open(&s_fs, name, mode, fh);
    s_fs_mtx.unlock();
    if (rc != 0) {
        agy::global_mem().free(fh);
        return nullptr;
    }
    return fh;
}

int32_t symdb_read(void*, void* vfh, uint32_t off, void* dst, uint32_t len) noexcept {
    if (!vfh) return -1;
    s_fs_mtx.lock();
    const int32_t rc = fat32_fh_read(static_cast<fat32_fh_t*>(vfh), off, dst, len);
    s_fs_mtx.unlock();
    return rc;
}

int32_t symdb_write(void*, void* vfh, uint32_t off, const void* src, uint32_t len) noexcept {
    if (!vfh) return -1;
    s_fs_mtx.lock();
    const int32_t rc = fat32_fh_write(static_cast<fat32_fh_t*>(vfh), off, src, len);
    s_fs_mtx.unlock();
    return rc;
}

bool symdb_sync(void*, void* vfh) noexcept {
    if (!vfh) return false;
    s_fs_mtx.lock();
    const int rc = fat32_fh_sync(static_cast<fat32_fh_t*>(vfh));
    s_fs_mtx.unlock();
    return rc == 0;
}

void symdb_close(void*, void* vfh) noexcept {
    if (!vfh) return;
    auto* fh = static_cast<fat32_fh_t*>(vfh);
    s_fs_mtx.lock();
    (void)fat32_fh_close(fh);
    s_fs_mtx.unlock();
    agy::global_mem().free(fh);
}

bool symdb_remove(void*, const char* name) noexcept {
    if (!s_fs.mounted) return false;
    s_fs_mtx.lock();
    const int rc = fat32_remove_file(&s_fs, name);
    s_fs_mtx.unlock();
    return rc == 0;
}

uint32_t symdb_file_size(void*, void* vfh) noexcept {
    return vfh ? static_cast<fat32_fh_t*>(vfh)->size : 0u;
}

// ---- libtlb_smmu per-app address-space & CoW mapping hooks -----------------
void* tlb_space_create_cb(void*, const char* app_name) noexcept {
    auto* sp = static_cast<tlb_space_t*>(
        agy::global_mem().alloc(sizeof(tlb_space_t), 8u, agy::mem_tier::sram_only));
    if (!sp) return nullptr;
    if (tlb_space_init(sp, app_name) != TLB_OK) {
        agy::global_mem().free(sp);
        return nullptr;
    }
    return sp;
}

void tlb_space_destroy_cb(void*, void* vsp) noexcept {
    if (!vsp) return;
    auto* sp = static_cast<tlb_space_t*>(vsp);
    agy::shm::release_owner(sp); // What the app did not close itself.
    tlb_space_destroy(sp);
    agy::global_mem().free(sp);
}

bool tlb_map_shlib_cow_cb(void*, void* vsp, uint32_t share_va, uint32_t share_bytes,
                          const uint8_t* flash_template) noexcept {
    auto* sp = static_cast<tlb_space_t*>(vsp);
    void* r  = tlb_mmap_in(sp, reinterpret_cast<void*>(static_cast<uintptr_t>(share_va)),
                           share_bytes, TLB_PROT_RW,
                           TLB_MAP_FIXED | TLB_MAP_PRIVATE | TLB_MAP_DIRECT | TLB_MAP_LIB,
                           flash_template, 0u);
    return r != TLB_MAP_FAILED && agy::tlb_take_tables(sp, share_va, share_bytes);
}

bool tlb_write_asid_slot_cb(void*, void* vsp, uint32_t asid_va_base,
                            uint32_t slot_k, uint32_t target_addr) noexcept {
    auto* sp = static_cast<tlb_space_t*>(vsp);
    if (tlb_write(sp, asid_va_base + slot_k * 4u, &target_addr, 4u) == TLB_OK) return true;
    if (tlb_mmap_in(sp, reinterpret_cast<void*>(static_cast<uintptr_t>(asid_va_base)),
                    TLB_PAGE_SIZE, TLB_PROT_RW,
                    TLB_MAP_FIXED | TLB_MAP_PRIVATE | TLB_MAP_ANON | TLB_MAP_LIB,
                    nullptr, 0u) == TLB_MAP_FAILED) {
        return false;
    }
    return tlb_write(sp, asid_va_base + slot_k * 4u, &target_addr, 4u) == TLB_OK;
}

#if defined(__arm__)
void arm_register_exidx_cb(void*, uint32_t code_base, uint32_t code_bytes,
                           uint32_t exidx_base, uint32_t exidx_count) noexcept {
    dl_exidx_register(code_base, code_bytes, exidx_base, static_cast<int>(exidx_count));
}
void arm_unregister_exidx_cb(void*, uint32_t code_base) noexcept {
    dl_exidx_unregister(code_base);
}
#endif

bool sd_list_all_cb(void*, void (*cb)(const char* name, uint32_t size, void* u), void* u) noexcept {
    if (!s_fs.mounted) return false;
    struct actx {
        void (*cb)(const char*, uint32_t, void*);
        void* u;
    } ctx{cb, u};
    s_fs_mtx.lock();
    const int rc = fat32_list_root(
        &s_fs,
        [](const fat32_dirent_info_t* e, void* c) {
            auto* ac = static_cast<actx*>(c);
            if ((e->attr & 0x10u) != 0u) return;
            ac->cb(e->name, e->size, ac->u);
        },
        &ctx);
    s_fs_mtx.unlock();
    return rc >= 0;
}

int sd_remove_cb(void*, const char* name) noexcept {
    if (!s_fs.mounted || !name || !name[0]) return -1;
    s_fs_mtx.lock();
    const int rc = fat32_remove_file(&s_fs, name);
    s_fs_mtx.unlock();
    return rc;
}

// ---- Background Job Manager (`spawn`, `wait`, `kill`, `ps`) ----------------
enum : uint8_t { kJobFree = 0u, kJobRunning = 1u, kJobDone = 2u };

struct bg_job {
    uint32_t                  pid{0};
    uint8_t                   asid_slot{0};
    uint8_t                   state{kJobFree};
    uint8_t                   stopping{0};
    uint8_t                   nlibs{0};
    int                       rc{0};
    uint32_t                  t0_ms{0};
    uint32_t                  dt_ms{0};
    uint32_t                  code_xip{0};
    uint32_t                  globals_va{0};
    char                      name[64]{};
    agy::reloc::app_instance* app{nullptr};
    void*                     stack_buf{nullptr};
    char*                     arg_buf{nullptr};
    char*                     argv_ptrs[16]{};
    int                       argc{0};
    alignas(os::rtos::thread) uint8_t thr_storage[sizeof(os::rtos::thread)]{};
    os::rtos::thread*         thr{nullptr};
};

bg_job   s_jobs[agy::reloc::kMaxActiveApps]{};
uint32_t s_next_pid = 0u;

void reap_job_slot(bg_job& j) noexcept {
    if (j.thr) {
        (void)j.thr->join();
        j.thr->~thread();
        j.thr = nullptr;
    }
    if (j.stack_buf) { agy::global_mem().free(j.stack_buf); j.stack_buf = nullptr; }
    if (j.arg_buf)   { agy::global_mem().free(j.arg_buf);   j.arg_buf   = nullptr; }
    j.state     = kJobFree;
    j.pid       = 0u;
    j.stopping  = 0u;
    j.app       = nullptr;
    j.argc      = 0;
}

void reap_finished_jobs(bool silent = false) noexcept {
    for (auto& j : s_jobs) {
        s_loader_mtx.lock();
        const bool is_done = (j.state == kJobDone);
        const uint32_t pid = j.pid;
        const int      rc  = j.rc;
        const uint32_t dt  = j.dt_ms;
        char nm[64]{};
        if (is_done) std::snprintf(nm, sizeof(nm), "%s", j.name);
        s_loader_mtx.unlock();
        if (is_done) {
            reap_job_slot(j);
            if (!silent) {
                std::printf("[bg] pid=%lu '%s' exited rc=%d (%lu ms)\n",
                            static_cast<unsigned long>(pid), nm, rc,
                            static_cast<unsigned long>(dt));
            }
        }
    }
}

void* bg_job_worker(void* raw) noexcept {
    auto* j  = static_cast<bg_job*>(raw);
    auto* sp = static_cast<tlb_space_t*>(j->app->tlb_space);
    auto* th = &os::rtos::this_thread::thread();
    tlb_uos_bind_thread(th, sp);
    tlb_activate(sp);

    char* fallback_av[2] = {j->name, nullptr};
    int    ac = (j->argc > 0) ? j->argc : 1;
    char** av = (j->argc > 0) ? j->argv_ptrs : fallback_av;
    const int rc = agy::run_loaded_app(*j->app, ac, av);

    tlb_activate(tlb_global_space());
    tlb_uos_unbind_thread(th);

    s_loader_mtx.lock();
    agy::clear_app_stop(j->app->tlb_space);
    s_loader.unload_app(j->app);
    j->app   = nullptr;
    j->rc    = rc;
    j->dt_ms = static_cast<uint32_t>(os::rtos::sysclock.now()) - j->t0_ms;
    j->state = kJobDone;
    s_loader_mtx.unlock();
    return nullptr;
}

bool copy_job_argv(bg_job& j, int argc, char** argv) noexcept {
    j.argc = 0;
    if (argc <= 0 || !argv) return true;
    if (argc > 15) argc = 15;
    size_t total = 0u;
    for (int i = 0; i < argc; ++i) total += (argv[i] ? std::strlen(argv[i]) : 0u) + 1u;
    j.arg_buf = static_cast<char*>(agy::global_mem().alloc(total ? total : 1u, 4u, agy::mem_tier::any));
    if (!j.arg_buf) return false;
    char* dst = j.arg_buf;
    for (int i = 0; i < argc; ++i) {
        const char* src = argv[i] ? argv[i] : "";
        const size_t n  = std::strlen(src) + 1u;
        std::memcpy(dst, src, n);
        j.argv_ptrs[i] = dst;
        dst += n;
    }
    j.argv_ptrs[argc] = nullptr;
    j.argc = argc;
    return true;
}

bool s_report_loads = false; // Option -p of the shell

/// With option -p: where the app and its libraries are. Directly after its load, with s_loader_mtx.
void report_load(const agy::reloc::app_instance& app) noexcept {
    if (!s_report_loads) return;
    agy::load_report_env env{};
    env.page_of      = agy::tlb_page_place;
    env.write        = [](void*, const char* s) noexcept { std::printf("%s", s); };
    env.tlb_entries  = TLB_ENTRIES_PER_CPU;
    env.xip_cache_kb = 16u;
    agy::print_load_report(s_flash, app, s_loader.last_load(), env);
}

constexpr int kWaitStopped = -0x7FFFFFFF; // Ctrl-C. No app returns this.

int wait_jobs_cb(void*, int want_pid) noexcept {
    int  final_rc = 0;
    bool found    = false;
    for (;;) {
        bool still_running = false;
        for (auto& j : s_jobs) {
            s_loader_mtx.lock();
            const bool match = (j.state != kJobFree) &&
                               (want_pid == 0 || static_cast<int>(j.pid) == want_pid);
            const uint8_t st = j.state;
            const uint32_t pid = j.pid;
            const int rc = j.rc;
            const uint32_t dt = j.dt_ms;
            char nm[64]{};
            if (match && st == kJobDone) std::snprintf(nm, sizeof(nm), "%s", j.name);
            s_loader_mtx.unlock();
            if (!match) continue;
            found = true;
            if (st == kJobRunning) {
                still_running = true;
            } else if (st == kJobDone) {
                reap_job_slot(j);
                std::printf("[wait] pid=%lu '%s' exited rc=%d (%lu ms)\n",
                            static_cast<unsigned long>(pid), nm, rc,
                            static_cast<unsigned long>(dt));
                if (rc != 0 && final_rc == 0) final_rc = rc;
            }
        }
        if (!still_running) break;
        if (agy::shell_ctrl_c()) {
            std::printf("^C\nwait: stopped; the jobs go on (see 'ps', 'kill')\n");
            return kWaitStopped;
        }
        os::rtos::sysclock.sleep_for(5u);
    }
    if (want_pid > 0 && !found) {
        std::printf("wait: pid %d not found\n", want_pid);
        return -1;
    }
    return final_rc;
}

int spawn_apps_cb(void*, const agy::shell_spawn_spec* specs, uint32_t count, bool wait_all) noexcept {
    if (!specs || count == 0u || count > agy::reloc::kMaxActiveApps) return -1;
    reap_finished_jobs(false);

    int      slots[agy::reloc::kMaxActiveApps];
    uint32_t pids[agy::reloc::kMaxActiveApps]{};
    uint32_t loaded = 0u;

    s_loader_mtx.lock();
    // 1. Reserve free job slots and load ALL apps atomically before starting threads
    //    (guarantees single-copy libs upgrade Mode A -> Mode B before any thread runs!).
    for (uint32_t i = 0u; i < count; ++i) {
        slots[i] = -1;
        for (uint32_t s = 0u; s < agy::reloc::kMaxActiveApps; ++s) {
            bool already = false;
            for (uint32_t k = 0u; k < i; ++k) if (slots[k] == static_cast<int>(s)) already = true;
            if (!already && s_jobs[s].state == kJobFree) { slots[i] = static_cast<int>(s); break; }
        }
        if (slots[i] < 0) {
            std::printf("spawn: no free job slots (max %lu)\n",
                        static_cast<unsigned long>(agy::reloc::kMaxActiveApps));
            for (uint32_t k = 0u; k < loaded; ++k) {
                auto& prev = s_jobs[slots[k]];
                if (prev.app) { s_loader.unload_app(prev.app); prev.app = nullptr; }
                if (prev.arg_buf) { agy::global_mem().free(prev.arg_buf); prev.arg_buf = nullptr; }
                if (prev.stack_buf) { agy::global_mem().free(prev.stack_buf); prev.stack_buf = nullptr; }
                prev.state = kJobFree;
            }
            s_loader_mtx.unlock();
            return -1;
        }
        auto& j = s_jobs[slots[i]];
        agy::reloc::app_instance* app = nullptr;
        const auto st = s_loader.load_app(specs[i].app_name, app, 8192u, 8192u,
                                          specs[i].lib_count, specs[i].lib_names);
        if (st != agy::reloc::status::ok || !app) {
            std::printf("[spawn] load '%s' failed: %s %s\n",
                        specs[i].app_name, agy::reloc::status_name(st), s_loader.last_symbol());
            for (uint32_t k = 0u; k < loaded; ++k) {
                auto& prev = s_jobs[slots[k]];
                if (prev.app) { s_loader.unload_app(prev.app); prev.app = nullptr; }
                if (prev.arg_buf) { agy::global_mem().free(prev.arg_buf); prev.arg_buf = nullptr; }
                if (prev.stack_buf) { agy::global_mem().free(prev.stack_buf); prev.stack_buf = nullptr; }
                prev.state = kJobFree;
            }
            s_loader_mtx.unlock();
            return -1;
        }
        constexpr uint32_t kJobStack = 8192u;
        void* stk = agy::global_mem().alloc(kJobStack, 8u, agy::mem_tier::sram_only);
        if (!stk || !copy_job_argv(j, specs[i].app_argc, specs[i].app_argv)) {
            if (stk) agy::global_mem().free(stk);
            if (j.arg_buf) { agy::global_mem().free(j.arg_buf); j.arg_buf = nullptr; }
            s_loader.unload_app(app);
            std::printf("[spawn] out of SRAM for '%s' stack\n", specs[i].app_name);
            for (uint32_t k = 0u; k < loaded; ++k) {
                auto& prev = s_jobs[slots[k]];
                if (prev.app) { s_loader.unload_app(prev.app); prev.app = nullptr; }
                if (prev.arg_buf) { agy::global_mem().free(prev.arg_buf); prev.arg_buf = nullptr; }
                if (prev.stack_buf) { agy::global_mem().free(prev.stack_buf); prev.stack_buf = nullptr; }
                prev.state = kJobFree;
            }
            s_loader_mtx.unlock();
            return -1;
        }
        j.pid        = ++s_next_pid;
        j.asid_slot  = app->asid_slot;
        j.state      = kJobRunning;
        j.stopping   = 0u;
        j.nlibs      = static_cast<uint8_t>(app->nlibs);
        j.rc         = 0;
        j.t0_ms      = static_cast<uint32_t>(os::rtos::sysclock.now());
        j.dt_ms      = 0u;
        j.code_xip   = app->hdr->code_run;
        j.globals_va = app->hdr->data_run;
        j.app        = app;
        j.stack_buf  = stk;
        std::snprintf(j.name, sizeof(j.name), "%s", specs[i].app_name);
        agy::clear_app_stop(app->tlb_space);
        pids[i] = j.pid;
        ++loaded;
        report_load(*app);
        agy::app_print_open(*app, j.pid);
    }

    // 2. Launch all worker threads!
    for (uint32_t i = 0u; i < loaded; ++i) {
        auto& j = s_jobs[slots[i]];
        os::rtos::thread::attributes at{};
        at.th_stack_address    = j.stack_buf;
        at.th_stack_size_bytes = 8192u;
        j.thr = new (j.thr_storage) os::rtos::thread("spawn", bg_job_worker, &j, at);
    }
    s_loader_mtx.unlock();

    if (!wait_all) {
        for (uint32_t i = 0u; i < loaded; ++i) {
            const auto& j = s_jobs[slots[i]];
            std::printf("  started [pid=%lu asid=%u] '%s'\n",
                        static_cast<unsigned long>(pids[i]),
                        static_cast<unsigned>(j.asid_slot), specs[i].app_name);
        }
        std::printf("  spawned %lu app(s) in background (use 'ps', 'wait', or 'kill <pid|name|all>')\n",
                    static_cast<unsigned long>(loaded));
        return 0;
    }

    int final_rc = 0;
    for (uint32_t i = 0u; i < loaded; ++i) {
        const int r = wait_jobs_cb(nullptr, static_cast<int>(pids[i]));
        if (r == kWaitStopped) return r;
        if (r != 0 && final_rc == 0) final_rc = r;
    }
    return final_rc;
}

int kill_jobs_cb(void*, const char* target) noexcept {
    if (!target || !target[0]) return -1;
    const bool all = (std::strcmp(target, "all") == 0);
    int want_pid = 0;
    bool is_num = true;
    for (const char* s = target; *s; ++s) {
        if (*s < '0' || *s > '9') { is_num = false; break; }
        want_pid = want_pid * 10 + (*s - '0');
    }
    const char* suf = (kHostMachine == agy::reloc::kMachineArm) ? "-arm.elf" : "-riscv.elf";
    char resolved[64];
    std::snprintf(resolved, sizeof(resolved), "%s%s", target, suf);

    uint32_t signaled = 0u;
    s_loader_mtx.lock();
    for (auto& j : s_jobs) {
        if (j.state != kJobRunning || !j.app) continue;
        bool match = all;
        if (!match && is_num && want_pid > 0 && static_cast<int>(j.pid) == want_pid) match = true;
        if (!match && (std::strcmp(j.name, target) == 0 || std::strcmp(j.name, resolved) == 0)) match = true;
        if (match) {
            agy::set_app_stop(j.app->tlb_space);
            j.stopping = 1u;
            ++signaled;
        }
    }
    s_loader_mtx.unlock();
    if (signaled == 0u) {
        std::printf("kill: no running job matching '%s'\n", target);
        return -1;
    }
    std::printf("kill: signaled %lu job(s)\n", static_cast<unsigned long>(signaled));
    return 0;
}

bool list_jobs_cb(void*) noexcept {
    reap_finished_jobs(false);
    s_loader_mtx.lock();
    uint32_t active = 0u;
    for (const auto& j : s_jobs) if (j.state != kJobFree) ++active;
    std::printf("Active Jobs (%lu / %lu slots):\n",
                static_cast<unsigned long>(active),
                static_cast<unsigned long>(agy::reloc::kMaxActiveApps));
    if (active == 0u) {
        std::printf("  (idle - no background jobs running)\n");
        s_loader_mtx.unlock();
        return true;
    }
    std::printf("  PID   ASID  STATE     LIBS  CODE_XIP    NAME\n");
    for (const auto& j : s_jobs) {
        if (j.state == kJobFree) continue;
        const char* st = (j.state == kJobDone) ? "DONE" : (j.stopping ? "STOPPING" : "RUN");
        std::printf("  %-4lu  %-4u  %-8s  %-4u  0x%08lX  %s\n",
                    static_cast<unsigned long>(j.pid),
                    static_cast<unsigned>(j.asid_slot),
                    st,
                    static_cast<unsigned>(j.nlibs),
                    static_cast<unsigned long>(j.code_xip),
                    j.name);
    }
    s_loader_mtx.unlock();
    return true;
}

bool tlb_shm_info_cb(void*, uint32_t& base, uint32_t& sz, uint32_t& used) noexcept {
    tlb_shm_region_info(&base, &sz, &used);
    return sz > 0u;
}

uint32_t tlb_shm_list_cb(void*, agy::shm::seg_info* out, uint32_t max_out) noexcept {
    tlb_shm_info_t raw[TLB_MAX_SHM];
    const unsigned n = tlb_shm_list(raw, (max_out < TLB_MAX_SHM) ? max_out : TLB_MAX_SHM);
    for (unsigned i = 0u; i < n; ++i) {
        std::snprintf(out[i].name, sizeof(out[i].name), "%.*s",
                      static_cast<int>(sizeof(out[i].name) - 1u), raw[i].name);
        out[i].addr      = raw[i].va;
        out[i].size      = raw[i].size;
        out[i].ref_count = raw[i].ref_count;
    }
    return n;
}

int tlb_shm_unlink_cb(void*, const char* name) noexcept {
    return (tlb_shm_unlink(name) == TLB_OK) ? 0 : -1;
}

// ---- Run one app from SD card in its own tlb-smmu ASID ---------------------
int launch_app_argv(const char* app_name, int argc, char** argv,
                    int lib_count = 0, char** lib_names = nullptr) noexcept {
    reap_finished_jobs(false);
    const uint32_t t0 = static_cast<uint32_t>(os::rtos::sysclock.now());
    agy::reloc::app_instance* app = nullptr;
    s_loader_mtx.lock();
    const auto st = s_loader.load_app(app_name, app, 8192u, 8192u, lib_count, lib_names);
    if (st == agy::reloc::status::ok && app) {
        agy::clear_app_stop(app->tlb_space);
        report_load(*app);
        agy::app_print_open(*app, ++s_next_pid);
    }
    s_loader_mtx.unlock();
    if (st != agy::reloc::status::ok) {
        std::printf("[agy] load '%s' failed: %s %s\n", app_name, agy::reloc::status_name(st),
                    s_loader.last_symbol());
        return -1;
    }
    std::printf("[agy] running '%s' (%s, %lu shlib(s) attached)\n",
                app_name, app->cache_hit ? "WARM CACHE HIT" : "COLD LINK",
                static_cast<unsigned long>(app->nlibs));

    auto* sp = static_cast<tlb_space_t*>(app->tlb_space);
    auto* th = &os::rtos::this_thread::thread();
    tlb_uos_bind_thread(th, sp);
    tlb_activate(sp);

    char* fallback_argv[2] = {const_cast<char*>(app_name), nullptr};
    int   use_argc         = (argc > 0 && argv) ? argc : 1;
    char** use_argv        = (argc > 0 && argv) ? argv : fallback_argv;
    const int rc           = agy::run_loaded_app(*app, use_argc, use_argv);

    tlb_activate(tlb_global_space());
    tlb_uos_unbind_thread(th);
    s_loader_mtx.lock();
    agy::clear_app_stop(app->tlb_space);
    s_loader.unload_app(app);
    s_loader_mtx.unlock();
    const uint32_t dt = static_cast<uint32_t>(os::rtos::sysclock.now()) - t0;
    std::printf("[agy] '%s' exited with rc=%d (%lu ms)\n",
                app_name, rc, static_cast<unsigned long>(dt));
    return rc;
}

[[maybe_unused]] int launch_app_by_name(const char* app_name) noexcept {
    return launch_app_argv(app_name, 0, nullptr);
}

// ---- Concurrent SMP multi-app demo (proves Mode A -> Mode B -> Mode A!) ----
int launch_concurrent_demo(const char* app1_name, const char* app2_name) noexcept {
    reap_finished_jobs(false);
    agy::reloc::app_instance *a1 = nullptr, *a2 = nullptr;
    const uint32_t t0 = static_cast<uint32_t>(os::rtos::sysclock.now());

    s_loader_mtx.lock();
    auto st1 = s_loader.load_app(app1_name, a1, 8192u, 8192u);
    if (st1 != agy::reloc::status::ok || !a1) {
        s_loader_mtx.unlock();
        std::printf("[demo] failed to load '%s': %s\n", app1_name, agy::reloc::status_name(st1));
        return -1;
    }
    report_load(*a1);
    auto st2 = s_loader.load_app(app2_name, a2, 8192u, 8192u);
    if (st2 != agy::reloc::status::ok || !a2) {
        s_loader.unload_app(a1);
        s_loader_mtx.unlock();
        std::printf("[demo] failed to load '%s': %s\n", app2_name, agy::reloc::status_name(st2));
        return -1;
    }
    report_load(*a2);
    agy::app_print_open(*a1, ++s_next_pid);
    agy::app_print_open(*a2, ++s_next_pid);
    agy::clear_app_stop(a1->tlb_space);
    agy::clear_app_stop(a2->tlb_space);
    const auto ls_conc = s_loader.stats();
    s_loader_mtx.unlock();
    std::printf("[demo] BOTH '%s' (ASID %u) & '%s' (ASID %u) loaded concurrently!\n"
                "       veneers: total=%lu ModeA=%lu ModeB=%lu (per-ASID active!)\n",
                app1_name, static_cast<unsigned>(a1->asid_slot),
                app2_name, static_cast<unsigned>(a2->asid_slot),
                static_cast<unsigned long>(ls_conc.veneers_allocated),
                static_cast<unsigned long>(ls_conc.veneers_mode_a),
                static_cast<unsigned long>(ls_conc.veneers_mode_b));

    struct run_ctx {
        agy::reloc::app_instance* app;
        int                       rc;
    };
    run_ctx c1{a1, -1}, c2{a2, -1};

    auto worker = [](void* raw) -> void* {
        auto* rc = static_cast<run_ctx*>(raw);
        auto* sp = static_cast<tlb_space_t*>(rc->app->tlb_space);
        auto* th = &os::rtos::this_thread::thread();
        tlb_uos_bind_thread(th, sp);
        tlb_activate(sp);
        char* av[2] = {rc->app->name, nullptr};
        rc->rc = agy::run_loaded_app(*rc->app, 1, av);
        tlb_activate(tlb_global_space());
        tlb_uos_unbind_thread(th);
        return nullptr;
    };

    constexpr uint32_t kStk = 8192u;
    void* stk1 = agy::global_mem().alloc(kStk, 8u, agy::mem_tier::sram_only);
    void* stk2 = agy::global_mem().alloc(kStk, 8u, agy::mem_tier::sram_only);
    if (stk1 && stk2) {
        os::rtos::thread::attributes at1{}, at2{};
        at1.th_stack_address = stk1; at1.th_stack_size_bytes = kStk;
        at2.th_stack_address = stk2; at2.th_stack_size_bytes = kStk;
        os::rtos::thread th1("demo-1", worker, &c1, at1);
        os::rtos::thread th2("demo-2", worker, &c2, at2);
        (void)th1.join();
        (void)th2.join();
    } else {
        std::printf("[demo] insufficient SRAM for 2 thread stacks; running sequentially while both loaded\n");
        (void)worker(&c1);
        (void)worker(&c2);
    }
    if (stk1) agy::global_mem().free(stk1);
    if (stk2) agy::global_mem().free(stk2);

    s_loader_mtx.lock();
    agy::clear_app_stop(a1->tlb_space);
    agy::clear_app_stop(a2->tlb_space);
    s_loader.unload_app(a1);
    s_loader.unload_app(a2);
    const auto ls_post = s_loader.stats();
    s_loader_mtx.unlock();
    const uint32_t dt  = static_cast<uint32_t>(os::rtos::sysclock.now()) - t0;
    std::printf("[demo] finished in %lu ms: '%s' rc=%d, '%s' rc=%d | veneers ModeA=%lu ModeB=%lu\n",
                static_cast<unsigned long>(dt), app1_name, c1.rc, app2_name, c2.rc,
                static_cast<unsigned long>(ls_post.veneers_mode_a),
                static_cast<unsigned long>(ls_post.veneers_mode_b));
    return c1.rc != 0 ? c1.rc : c2.rc;
}

void print_status() noexcept {
    const auto ms = agy::global_mem().stats();
    const auto fs = s_flash.stats();
    s_loader_mtx.lock();
    const auto ls = s_loader.stats();
    s_loader_mtx.unlock();
    const auto sr = agy::shm::region_info();
    std::printf(
        "\n=== Agy-ShLib Status ===\n"
        "  SRAM arena: %lu KB total, %lu KB used, %lu/%lu pages lent (TLB floor %lu)\n"
        "  Ext PSRAM : %s (heap %lu KB, L2 %lu KB, ipc %lu KB, swap %lu KB)\n"
        "  Direct SHM: %lu KB (%s @ 0x%08lX, %lu B used, %lu segs)\n"
        "  Flash XIP : %lu KB store, %lu KB used, %lu shlibs (1-copy), %lu apps\n"
        "  Loader    : shlib links=%lu hits=%lu | app links=%lu hits=%lu | veneers=%lu (A=%lu B=%lu)\n",
        static_cast<unsigned long>(ms.sram_total_bytes / 1024u),
        static_cast<unsigned long>(ms.sram_used_bytes / 1024u),
        static_cast<unsigned long>(ms.sram_lent_pages),
        static_cast<unsigned long>(ms.sram_total_pages),
        static_cast<unsigned long>(ms.sram_tlb_floor_pages),
        agy::global_mem().has_ext_ram() ? "DETECTED (Tier 1 active)" : "none (SRAM-only)",
        static_cast<unsigned long>(ms.ext_total_bytes / 1024u),
        static_cast<unsigned long>(ms.ext_l2_bytes / 1024u),
        static_cast<unsigned long>(ms.ext_ipc_shm_bytes / 1024u),
        static_cast<unsigned long>(ms.ext_swap_bytes / 1024u),
        static_cast<unsigned long>(sr.total_bytes / 1024u),
        sr.is_psram ? "PSRAM" : "SRAM",
        static_cast<unsigned long>(sr.base_addr),
        static_cast<unsigned long>(sr.used_bytes),
        static_cast<unsigned long>(sr.seg_count),
        static_cast<unsigned long>(fs.store_bytes / 1024u),
        static_cast<unsigned long>(fs.used_bytes / 1024u),
        static_cast<unsigned long>(fs.shlib_count),
        static_cast<unsigned long>(fs.app_count),
        static_cast<unsigned long>(ls.shlib_links),
        static_cast<unsigned long>(ls.shlib_cache_hits),
        static_cast<unsigned long>(ls.app_links),
        static_cast<unsigned long>(ls.app_cache_hits),
        static_cast<unsigned long>(ls.veneers_allocated),
        static_cast<unsigned long>(ls.veneers_mode_a),
        static_cast<unsigned long>(ls.veneers_mode_b));
}

} // namespace

#if !defined(__riscv)
// The board's own _write (weak, syscalls.c) throws the text away: printf of the
// firmware and of the apps goes to UART0 here. On RISC-V the port does it.
extern "C" int _write(int fd, const char* buf, int len) {
    if ((fd == 1 || fd == 2) && len > 0) uart::write(buf, static_cast<std::size_t>(len));
    return len;
}
#endif

int os_main(int, char**) {
#if !defined(__riscv)
    uart::init(); // on RISC-V the board's start-up code has done it
#endif
    std::printf("\n====================================================\n");
    std::printf("  Agy-ShLib Minimal Runtime (RP2350 %s SMP)\n",
                (kHostMachine == agy::reloc::kMachineArm) ? "ARM Cortex-M33" : "RISC-V Hazard3");
    std::printf("====================================================\n");

    // 1. Initialize libtlb_smmu FIRST (on RISC-V this brings up optional 8 MB QMI PSRAM!).
    const uintptr_t arena_lo = reinterpret_cast<uintptr_t>(__agy_arena_start);
    const uintptr_t arena_hi = reinterpret_cast<uintptr_t>(__agy_arena_end);
    const uint32_t  arena_sz = static_cast<uint32_t>((arena_hi - arena_lo) & ~4095u);

    tlb_uos_cfg_t tcfg{};
    tcfg.window_base   = 0x60000000u;
    tcfg.window_size   = 0u; // Port default: 256 MB on PSRAM, 32 MB on SRAM-only
    tcfg.frames        = reinterpret_cast<void*>(arena_lo);
    tcfg.nframes       = arena_sz / TLB_PAGE_SIZE;
    tcfg.swap_kind     = TLB_SWAP_TIERED;
    tcfg.clean_sd_swap = true;

    tlb_sd_info_t sd_info{};
    const int trc = tlb_uos_smp_init(&tcfg, &sd_info);
    std::printf("[agy] tlb_uos_smp_init rc=%d (frames=%lu, sd_ready=%u)\n",
                trc, static_cast<unsigned long>(tcfg.nframes), static_cast<unsigned>(sd_info.ready));
    if (sd_info.spi_hz != 0u) {
        std::printf("[agy] SD card at %lu.%lu MHz%s\n", static_cast<unsigned long>(sd_info.spi_hz / 1000000u),
                    static_cast<unsigned long>(sd_info.spi_hz / 100000u % 10u),
                    (SD_SPI_MHZ > 12 && sd_info.spi_hz <= 12000000u) ? " (the test at a higher speed failed)" : "");
    }

    // 2. Initialize unified dynamic memory manager (Tier 0 SRAM + detected Tier 1 PSRAM).
    void*    psram_base = nullptr;
    uint32_t psram_sz   = 0u;
    if (tlb_uos_psram_ok()) {
        psram_base = reinterpret_cast<void*>(0x11000000u);
        psram_sz   = 8u * 1024u * 1024u;
    }

    tlb_frames_set_min(16u); // 64 KB guaranteed TLB floor
    agy::mem_tlb_hooks mhooks{};
    mhooks.lend_frames   = tlb_frames_lend;
    mhooks.return_frames = tlb_frames_return;
    mhooks.lock          = []() { s_mem_mtx.lock(); };
    mhooks.unlock        = []() { s_mem_mtx.unlock(); };
    agy::global_mem().init(reinterpret_cast<void*>(arena_lo), arena_sz, 64u,
                           psram_base, psram_sz, mhooks);
    if (!agy::wait_list_init()) std::printf("!!! no memory for the list of waiting threads\n");

    // 2b. Initialize Direct Inter-App Shared RAM (2 KB SRAM on non-PSRAM, 0.5 MB PSRAM on PSRAM).
    {
        const auto& el = agy::global_mem().ext_layout();
        auto shm_lock   = []() { s_shm_mtx.lock(); };
        auto shm_unlock = []() { s_shm_mtx.unlock(); };
        if (el.available && el.ipc_shm_addr != 0u && el.ipc_shm_bytes > 0u) {
            (void)agy::shm::init(reinterpret_cast<void*>(el.ipc_shm_addr), el.ipc_shm_bytes,
                                 true, shm_lock, shm_unlock);
        } else {
            (void)agy::shm::init(nullptr, agy::shm::kNonPsramBytes,
                                 false, shm_lock, shm_unlock);
        }
        agy::shm::set_owner_hook([]() -> const void* { return tlb_current_space(); });
        std::printf("[agy] Direct Shared RAM ready: %lu KB (%s @ 0x%08lX)\n",
                    static_cast<unsigned long>(agy_shm_size() / 1024u),
                    (el.available && el.ipc_shm_addr) ? "PSRAM" : "SRAM",
                    static_cast<unsigned long>(reinterpret_cast<uintptr_t>(agy_shm_base())));
    }

    tlb_uos_smp_launch_core1();

    // 3. Mount FAT32 Partition 1 on SPI0 microSD & sync persistent Mini-LSM symbol DB.
    if (fat32_mount(&s_fs) == 0) {
        std::printf("[agy] FAT32 mounted on SPI0 microSD\n");
        agy::symdb::sym_db_io dbio{
            symdb_list_root, symdb_open_rw, symdb_read, symdb_write, symdb_sync,
            symdb_close, symdb_remove, symdb_file_size, sd_open_file, sd_close_file, nullptr};
        if (s_symdb.init(dbio, kHostMachine)) {
            (void)s_symdb.sync_sd(false);
            const auto dbs = s_symdb.stats();
            std::printf("[agy] sym_db (%s) ready: base=%s gen=%lu (%lu mod: %lu lib, %lu app; %lu syms, log=%lu B)\n",
                        (kHostMachine == agy::reloc::kMachineRiscv) ? "RISC-V" : "ARM",
                        s_symdb.active_base_filename(),
                        static_cast<unsigned long>(dbs.base_gen),
                        static_cast<unsigned long>(dbs.module_count),
                        static_cast<unsigned long>(dbs.lib_count),
                        static_cast<unsigned long>(dbs.app_count),
                        static_cast<unsigned long>(dbs.base_symbols),
                        static_cast<unsigned long>(dbs.delta_bytes));
            if (!s_symdb.complete()) {
                std::printf("[agy] sym_db is not complete (card full or not readable?): the loader searches all libraries\n");
            }
        }
    } else {
        std::printf("[agy] warning: no FAT32 card detected\n");
    }

    // 4. Initialize C++ exception unwinder & persistent single-copy Flash XIP store.
    agy::init_cpp_runtime();
    agy::flash_ops fops{rp_xip_ptr, rp_xip_run_addr, rp_erase_sector, rp_program_page, rp_flush_xip, &s_fctx};
    const auto veneer_base = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(s_veneers));
    s_flash.init(fops, AGY_STORE_BYTES, agy::runtime_abi_id(veneer_base));

    // 5. Initialize agy::reloc single-copy bidirectional loader.
    agy::reloc::loader_config lcfg{};
    lcfg.machine              = kHostMachine;
    lcfg.share_va_base        = TLB_LIB_FIXED_BASE + TLB_PAGE_SIZE;
    lcfg.share_va_end         = TLB_LIB_FIXED_END;
    lcfg.asid_veneer_va       = TLB_LIB_FIXED_BASE;
    lcfg.unresolved_trap_addr = agy::unresolved_trap_addr();
    lcfg.veneer_sram_buf      = s_veneers;
    lcfg.flash                = &s_flash;
    lcfg.sym_db               = s_symdb.ready() ? &s_symdb : nullptr;
    lcfg.catalog              = agy::reloc::file_catalog{sd_list_suffix, sd_open_file, sd_close_file, nullptr};
    lcfg.runtime              = agy::reloc::runtime_resolver{agy::runtime_symbol_find, nullptr};
    lcfg.tlb                  = agy::reloc::tlb_loader_hooks{
        tlb_space_create_cb, tlb_space_destroy_cb, tlb_map_shlib_cow_cb,
        tlb_write_asid_slot_cb,
#if defined(__arm__)
        arm_register_exidx_cb, arm_unregister_exidx_cb, nullptr, nullptr,
#else
        nullptr, nullptr, agy::register_eh_frame, agy::unregister_eh_frame,
#endif
        nullptr};
    lcfg.not_named            = [](const char* lib) noexcept {
        std::printf("[agy] '%s' was not named, found on the card\n", lib);
    };
    lcfg.ambiguous            = agy::print_ambiguous;
    s_loader.init(lcfg);

    print_status();

    // 6. Auto-run reciprocal C++ virtual + multithreaded template/exception demos if on microSD!
#if !defined(AGY_BOARD_TEST) && !defined(AGY_SHELL_ONLY)
    if (s_fs.mounted) {
        const char* suf = (kHostMachine == agy::reloc::kMachineArm) ? "arm" : "riscv";
        char a1[32], a2[32], a3[32], a4[32], a5[32];
        std::snprintf(a1, sizeof(a1), "app_alpha-%s.elf", suf);
        std::snprintf(a2, sizeof(a2), "app_beta-%s.elf", suf);
        std::snprintf(a3, sizeof(a3), "app_gamma-%s.elf", suf);
        std::snprintf(a4, sizeof(a4), "app_mt_cpp-%s.elf", suf);
        std::snprintf(a5, sizeof(a5), "app_mt_cpp2-%s.elf", suf);
        (void)launch_app_by_name(a1);
        (void)launch_app_by_name(a2);
        (void)launch_app_by_name(a3);
        // Second run of app_alpha proves warm Flash cache hit (0 relinks, 0 Flash writes!)
        (void)launch_app_by_name(a1);
        // Complex C++20 multi-library (libbroker + libcompute) + templates + exceptions + µOS++ threads!
        (void)launch_app_by_name(a4);
        (void)launch_app_by_name(a5);
        print_status();
    }
#endif

    // 7. Enter interactive UART0 CLI shell (all commands: cmd_help() in agy_shell.cpp).
    agy::shell_env sh{};
    sh.machine        = kHostMachine;
    sh.loader         = &s_loader;
    sh.flash          = &s_flash;
    sh.sym_db         = s_symdb.ready() ? &s_symdb : nullptr;
    sh.sd_list        = sd_list_all_cb;
    sh.sd_remove      = sd_remove_cb;
    sh.run_app        = [](void*, const char* nm, int ac, char** av, int lc, char** lv) noexcept {
        return launch_app_argv(nm, ac, av, lc, lv);
    };
    sh.run_concurrent = [](void*, const char* a1, const char* a2) noexcept {
        return launch_concurrent_demo(a1, a2);
    };
    sh.spawn_apps     = spawn_apps_cb;
    sh.report_loads   = [](void*, bool on) noexcept { s_report_loads = on; };
    sh.wait_jobs      = wait_jobs_cb;
    sh.kill_jobs      = kill_jobs_cb;
    sh.reap_jobs      = [](void*) noexcept { reap_finished_jobs(false); };
    sh.list_jobs      = list_jobs_cb;
    sh.lock_loader    = [](void*, bool on) noexcept { on ? (void)s_loader_mtx.lock() : (void)s_loader_mtx.unlock(); };
    sh.tlb_shm_info   = tlb_shm_info_cb;
    sh.tlb_shm_list   = tlb_shm_list_cb;
    sh.tlb_shm_unlink = tlb_shm_unlink_cb;
    sh.print_mem      = [](void*) noexcept { print_status(); };
#if defined(AGY_BOARD_TEST) && !defined(AGY_SHELL_ONLY)
    agy::board_test(sh, &s_fs);
#endif
    agy::shell_run_uart0(sh);

    for (;;) {
        os::rtos::sysclock.sleep_for(1000u);
    }
}
