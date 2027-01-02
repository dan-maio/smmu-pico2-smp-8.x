#pragma once
/**
 * @file agy_reloc.hpp
 * @brief Minimal single-copy relocation-only loader (evolved from scl::reloc).
 *
 * Key upgrades over scl::reloc:
 *  1. Unified Hashed Symbol Index (O(1) FNV-1a lookup, STB_GLOBAL > STB_WEAK,
 *     canonical weak ODR deduplication for C++ vtables & RTTI).
 *  2. Single-copy FK_SHLIB placement in QSPI Flash XIP: every .lib is linked
 *     ONCE in ONE place and shared by many apps (sequentially & concurrently).
 *  3. Adaptive SRAM Import Veneers: unresolved external symbols imported by a
 *     shared library from an app bind through 16-byte executable SRAM veneers
 *     (Mode A: ~12 ns direct; Mode B: per-ASID 0x61B00000+k*4) with zero
 *     Flash rewrites and zero PIC/GOT/PLT.
 */

#include "loader/byte-source.hpp"
#include "loader/error.hpp"
#include "veneer_emit.hpp"
#include "../core/flash_store.hpp"
#include "../core/sym_db.hpp"

#include <cstdint>
#include <span>
#include <string_view>

namespace agy::reloc {

inline constexpr uint32_t kMaxActiveApps   = 16u;
inline constexpr uint32_t kMaxAttachedLibs = 32u;  // Libraries of one app
inline constexpr uint32_t kMaxShlibs       = 64u;  // Libraries in use by all running apps
inline constexpr uint32_t kMaxLinkDepth    = flash_store::kMaxReserved; // One needs another, and so on
inline constexpr uint32_t kMaxVeneerSlots  = 512u; // Functions of apps that libraries call, by name.
                                                   // 16 bytes of SRAM each; one 4 KB ASID page has room for 1,024
inline constexpr uint32_t kMaxDataSlots    = 128u; // Variables of apps that libraries use, by name
inline constexpr uint32_t kMaxDataPages    = 256u; // ... and their 4 KB per-ASID pages: 1 MB, one L2 table
inline constexpr uint32_t kMaxAppDataMaps  = 32u;  // Such variables of one app
inline constexpr uint32_t kMaxLinkedImages = kMaxActiveApps + kMaxShlibs; // Exception tables in use
inline constexpr uint32_t kObjMagic        = 0x41475936u; // "AGY6": names of 63 letters
inline constexpr uint32_t kExportIsData    = 0x80000000u; // in flash_export_rec::name_off
inline constexpr uint32_t kImportIsData    = 0x80000000u; // in flash_import_rec::veneer_slot

/// flash_import_rec::veneer_slot of a variable: its data slot and its pages.
/// Page p is at share_va_end - (p + 1) * 4096; `page` is the lowest address.
struct data_ref {
    uint32_t slot, page, pages;
    static constexpr data_ref unpack(uint32_t v) noexcept {
        return {v & 0xFFu, (v >> 8) & 0xFFFu, (v >> 20) & 0x7FFu};
    }
    constexpr uint32_t pack() const noexcept { return kImportIsData | (pages << 20) | (page << 8) | slot; }
    constexpr bool valid() const noexcept {
        return slot < kMaxDataSlots && pages != 0u && page < kMaxDataPages && page + 1u >= pages;
    }
    bool operator==(const data_ref&) const = default;
};

enum class status : uint8_t {
    ok = 0,
    not_elf,
    bad_machine,
    bad_section,
    out_of_memory,
    duplicate_symbol,
    symbol_not_found,
    unsupported_reloc,
    flash_error,
    io_error,
    too_many_libs,
    too_many_veneers,
    bad_header,
    data_import, ///< a library uses a variable (or type information) of the app
    too_many_apps,
    name_too_long,
};

const char* status_name(status s) noexcept;

/// Compact 12-byte export record stored in Flash inside FK_SHLIB & FK_APP extents.
struct flash_export_rec {
    uint32_t hash;      ///< FNV-1a 32-bit hash of symbol name
    uint32_t addr;      ///< Resolved final run address (Thumb bit 0 preserved)
    uint32_t name_off;  ///< Offset of the name in the export blob; kExportIsData: not a function
};
static_assert(sizeof(flash_export_rec) == 12, "flash_export_rec must be 12 bytes");

/// Compact 12-byte late-bound external-import record stored inside FK_SHLIB extents.
struct flash_import_rec {
    uint32_t hash;        ///< FNV-1a 32-bit hash of unresolved App symbol name
    uint32_t veneer_slot; ///< Assigned stable SRAM veneer slot index k
    uint32_t name_off;    ///< Offset from start of import blob to NUL-terminated name
};
static_assert(sizeof(flash_import_rec) == 12, "flash_import_rec must be 12 bytes");

/// What the header of an object says about the object itself.
struct obj_info {
    uint32_t magic;         ///< kObjMagic ("AGYO")
    uint32_t kind;          ///< flash_kind::shlib or flash_kind::app
    uint16_t machine;       ///< kMachineArm (40) or kMachineRiscv (243)
    uint16_t dep_count;     ///< Number of attached FK_SHLIB dependencies
    char     name[kNameMax];///< File name
    uint32_t code_off;      ///< Byte offset of code from extent start (always 4096)
    uint32_t code_bytes;    ///< Packed .text/.rodata + sorted .ARM.exidx bytes
    uint32_t code_run;      ///< Permanent Flash XIP run address of code
    uint32_t exidx_off;     ///< Offset of sorted .ARM.exidx from code_run (or 0)
    uint32_t exidx_count;   ///< Number of 8-byte .ARM.exidx entries
    uint32_t eh_frame_off;  ///< Offset of zero-terminated .eh_frame from code_run (RISC-V)
    uint32_t eh_frame_bytes;///< Byte length of .eh_frame including 4-byte terminator
    uint32_t export_off;    ///< Byte offset of export blob from extent start
    uint32_t export_count;  ///< Number of flash_export_rec entries
    uint32_t export_bytes;  ///< Total byte length of export blob
    uint32_t import_off;    ///< Byte offset of late-bound import blob (FK_SHLIB only)
    uint32_t import_count;  ///< Number of flash_import_rec entries
    uint32_t import_bytes;  ///< Total byte length of import blob
    uint32_t template_off;  ///< Byte offset of initial writable-data template
    uint32_t data_bytes;    ///< Raw .data + .bss size
    uint32_t data_run;      ///< Fixed VA (FK_SHLIB: 0x61B01000+) or SRAM base (FK_APP)
    uint32_t share_bytes;   ///< Page-aligned CoW size (FK_SHLIB only)
    uint32_t entry_off;     ///< Offset of app_entry from code_run (FK_APP only)
    uint32_t init_base;     ///< .init_array run address
    uint32_t init_count;    ///< Number of 4-byte constructor pointers
    uint32_t fini_base;     ///< .fini_array run address
    uint32_t fini_count;    ///< Number of 4-byte destructor pointers
};

/// Sector 0 of every FK_SHLIB or FK_APP extent in Flash: this, and what the object needs.
struct flash_obj_header : obj_info {
    char     dep_names[kMaxAttachedLibs][kNameMax];
    uint32_t dep_extent[kMaxAttachedLibs]; ///< Where each dependency was when this was linked ...
    uint32_t dep_gen[kMaxAttachedLibs];    ///< ... and which copy it was: another one means a relink
    uint32_t data_map_count;               ///< FK_APP: per-ASID Lib->App data/RTTI
    uint32_t data_map_va[kMaxAppDataMaps]; ///< Fixed tlb-smmu VA of each variable
    uint32_t data_map_off[kMaxAppDataMaps];///< Byte offset of its template in Flash extent
    uint32_t data_map_bytes[kMaxAppDataMaps];///< Its size in whole pages
};
static_assert(sizeof(flash_obj_header) <= flash_store::kSectorBytes, "the header has one sector");

/// A library that is being linked. Many can wait for each other: this is small.
struct link_work : obj_info {
    uint8_t deps[kMaxAttachedLibs]; ///< Which libraries it needs (dep_count of them), by their place in shlibs_
};

/// Single-copy shared library handle tracked in RAM while resident/cached.
struct shlib_handle {
    name_key         key;
    uint16_t         machine;
    uint16_t         refcount;       ///< Number of active running apps using this single copy
    uint32_t         extent_off;     ///< Flash store offset
    uint32_t         generation;     ///< Flash store generation
    const flash_obj_header* hdr;     ///< In the flash: read it only while is_resident(). nullptr: `linking`
    link_work*       work;           ///< While `linking`
    uint32_t         epoch;          ///< Load during which it was last checked against the card
    bool             in_use;
    bool             linking;        ///< Being linked now: no copy in the flash yet
    bool             linked;         ///< Linked during the present load; else its copy was in the flash
    uint8_t          link_low;       ///< Lowest depth of the search that it reaches, itself or through others
    uint8_t          link_pos;       ///< 1, 2, ... in the order in which the searches ended; 0: not yet
    uint8_t          dir_index;      ///< Its entry in the directory of the flash store
    const obj_info&  info() const noexcept { return linking ? static_cast<const obj_info&>(*work) : *hdr; }
    const char*      name() const noexcept { return info().name; }
};

/// What the last load did, for print_load_report().
struct load_info {
    uint32_t linked_libs;      ///< Bit a: libs[a] was linked now; else its copy was in the flash
    uint32_t card_hits;        ///< Sectors found in the cache of the card, and read from it
    uint32_t card_reads;
    uint32_t db_lookups;       ///< Names looked up in the symbol database, and found
    uint32_t db_hits;
    uint16_t card_cache_bytes; ///< 0: not used
    bool     card_cache_ext;   ///< In the PSRAM
};
static_assert(kMaxAttachedLibs <= 32u, "linked_libs has one bit for each library");

/// Active running app instance (owns dynamic SRAM globals/heap/stack & ASID space).
struct app_instance {
    char          name[kNameMax];
    uint16_t      machine;
    uint16_t      asid_slot;         ///< 0..kMaxActiveApps-1
    uint32_t      extent_off;
    const flash_obj_header* hdr;     ///< In the flash, pinned while the app runs
    void*         sram_globals;      ///< Dynamic SRAM block (freed on unload!)
    void*         sram_heap;         ///< Dynamic SRAM/PSRAM heap
    void*         sram_stack;        ///< Dynamic SRAM stack
    shlib_handle* libs[kMaxAttachedLibs];
    uint32_t      nlibs;
    uint32_t*     targets;           ///< For each function slot its address in this app; 0: not used
    uint32_t      ntargets;
    void*         tlb_space;         ///< Opaque tlb_space_t* managed by platform hooks
    bool          active;
    bool          cache_hit;         ///< True when launched directly from Flash cache
    bool          marked;            ///< Others ran with it: its lines begin with "[pid name]" (app_print.hpp)
    uint32_t      pid;
};

/// External runtime symbol resolver (firmware exports: printf, new/delete, tlb_vmalloc, ...).
struct runtime_resolver {
    bool (*find)(void* ctx, std::string_view name, uint32_t& out_addr) noexcept = nullptr;
    void* ctx{nullptr};
};

/// Abstract SD/FAT32 file catalog provider for symbol-driven library discovery.
struct file_catalog {
    /// List filenames ending with `suffix` (e.g. "-arm.lib"), calling `cb` for each.
    bool (*list_suffix)(void* ctx, const char* suffix,
                        void (*cb)(const char* name, uint32_t size, void* u),
                        void* u) noexcept = nullptr;
    /// Open `name` into a caller-supplied loader::byte_source handle (and return file CRC32).
    bool (*open)(void* ctx, const char* name, loader::byte_source*& out_src,
                 uint32_t& out_size, uint32_t& out_crc, void*& out_token) noexcept = nullptr;
    void (*close)(void* ctx, void* token) noexcept = nullptr;
    void* ctx{nullptr};
};

/// Platform hooks for per-app tlb-smmu address space, CoW mapping, and veneer ASID page.
struct tlb_loader_hooks {
    void* (*space_create)(void* ctx, const char* app_name) noexcept = nullptr;
    void  (*space_destroy)(void* ctx, void* space) noexcept = nullptr;
    /// Map a single-copy FK_SHLIB CoW data template at fixed `share_va` in `space`.
    bool  (*map_shlib_cow)(void* ctx, void* space, uint32_t share_va, uint32_t share_bytes,
                           const uint8_t* flash_template) noexcept = nullptr;
    /// Map the 4 KB per-ASID veneer table page at `asid_va_base` and write slot `k = addr`.
    bool  (*write_asid_slot)(void* ctx, void* space, uint32_t asid_va_base,
                             uint32_t slot_k, uint32_t target_addr) noexcept = nullptr;
    /// Optional unwind registration for ARM .ARM.exidx.
    void  (*register_exidx)(void* ctx, uint32_t code_base, uint32_t code_bytes,
                            uint32_t exidx_base, uint32_t exidx_count) noexcept = nullptr;
    void  (*unregister_exidx)(void* ctx, uint32_t code_base) noexcept = nullptr;
    /// Optional DWARF .eh_frame registration for RISC-V C++ exceptions.
    void  (*register_eh_frame)(void* ctx, const void* eh_begin) noexcept = nullptr;
    void  (*unregister_eh_frame)(void* ctx, const void* eh_begin) noexcept = nullptr;
    void* ctx{nullptr};
};

struct loader_stats {
    uint32_t sym_lookups;
    uint32_t sym_probes;
    uint32_t weak_overrides;
    uint32_t shlib_links;       ///< Cold Flash links of FK_SHLIB
    uint32_t shlib_cache_hits;  ///< Warm reuse of existing single-copy FK_SHLIB
    uint32_t app_links;         ///< Cold Flash links of FK_APP
    uint32_t app_cache_hits;    ///< Warm reuse of cached FK_APP
    uint32_t veneers_allocated; ///< Stable SRAM veneer slots in use
    uint32_t veneers_mode_a;    ///< Currently in ~12 ns direct fast path
    uint32_t veneers_mode_b;    ///< Currently in concurrent per-ASID mode
};

/// Inspectable state of one SRAM veneer slot (for diagnostics & unit tests).
struct veneer_info {
    char        name[128];
    uint16_t    machine;
    veneer_mode mode;
    uint32_t    exec_addr;      ///< Address patched into FK_SHLIB Flash code/vtables
    uint32_t    direct_target;  ///< Bound target when in Mode A
    uint32_t    asid_va;        ///< 0x61B00000 + slot * 4
    uint8_t     code[kVeneerStride];
};

/// Names of one module that go to another address than the order of its libraries gives.
struct name_picks {
    struct pick { uint32_t sym, addr; }; ///< Place in the symbol table of the module; the address
    pick*    list{nullptr};
    uint32_t count{0}, cap{0};
    name_picks() noexcept = default;
    name_picks(const name_picks&) = delete;
    name_picks& operator=(const name_picks&) = delete;
    ~name_picks() noexcept;
    [[nodiscard]] bool add(uint32_t sym, uint32_t addr) noexcept;
};

/// A name that several libraries define (not inline functions or templates: these may be in all).
struct ambiguity {
    char        symbol[96];       ///< The first such name
    const char* user;             ///< The app or library that is linked
    flash_kind  user_kind;
    char        used[kNameMax];   ///< The library that it is linked to
    char        other[kNameMax];  ///< Another one that has it; empty: the app itself has it
    uint32_t    more;             ///< How many more names the same two have
};

/// Configuration for the Agy-ShLib loader instance.
struct loader_config {
    uint16_t         machine{kMachineArm};
    uint32_t         share_va_base{0x61B01000u}; ///< Fixed VA window for FK_SHLIB globals
    uint32_t         share_va_end{0x61F00000u};
    uint32_t         asid_veneer_va{0x61B00000u};///< 4 KB per-ASID indirect table page
    uint32_t         unresolved_trap_addr{0u};   ///< Target for unbound subset callbacks
    uint8_t*         veneer_sram_buf{nullptr};   ///< Optional caller buffer (else mem_mgr SRAM)
    uint32_t*        veneer_words_buf{nullptr};  ///< RISC-V: kMaxVeneerSlots words, aligned to 4096 (nullptr: allocated)
    uint32_t         veneer_run_base{0u};        ///< Optional runtime VA override (0 = ptr addr)
    uint32_t         app_globals_run_base{0u};   ///< Optional fixed app globals VA (0 = dynamic ptr)
    flash_store*     flash{nullptr};
    symdb::sym_db*   sym_db{nullptr};            ///< Optional persistent SD-card symbol DB (last-resort fallback)
    file_catalog     catalog{};
    runtime_resolver runtime{};
    tlb_loader_hooks tlb{};
    /// The arguments of the app name libraries, and this one is needed too. Once for each load.
    void           (*not_named)(const char* lib_name) noexcept{nullptr};
    /// More than one library on the card has a name that is linked now, and the user did not choose.
    /// Needs the symbol database. Once for each pair of libraries and each file that is linked.
    void           (*ambiguous)(const ambiguity& what) noexcept{nullptr};
};

/**
 * @brief Unified FNV-1a open-addressed symbol index with ELF strong/weak ODR rules.
 */
class sym_index {
public:
    enum class bind_t : uint8_t { global = 1, weak = 2, veneer = 3 };

    sym_index() = default;
    ~sym_index();

    sym_index(const sym_index&) = delete;
    sym_index& operator=(const sym_index&) = delete;

    bool   init(uint32_t capacity_pow2) noexcept;
    void   destroy() noexcept;

    status insert(std::string_view name, uint32_t addr, bind_t bind,
                  bool allow_override = false) noexcept;
    bool   find(std::string_view name, uint32_t& out_addr, bind_t* out_bind = nullptr) const noexcept;

    uint32_t count() const noexcept          { return count_; }
    uint32_t lookups() const noexcept        { return lookups_; }
    uint32_t probes() const noexcept         { return probes_; }
    uint32_t weak_overrides() const noexcept { return weak_overrides_; }

private:
    /// Without the name: with lambdas one can have 300 letters, and a large app has
    /// 100 KB of them. Two different hashes and the length are enough to know it.
    struct slot_t {
        uint32_t hash;
        uint32_t addr;
        uint32_t hash2;
        uint16_t name_len;
        uint8_t  bind;
        uint8_t  used;
    };

    slot_t*  slots_{nullptr};
    uint32_t cap_{0};
    uint32_t count_{0};
    mutable uint32_t lookups_{0};
    mutable uint32_t probes_{0};
    uint32_t weak_overrides_{0};
};

/**
 * @brief Main Agy-ShLib single-copy loader & multi-app lifecycle manager.
 */
class loader_engine {
public:
    bool init(const loader_config& cfg) noexcept;
    void shutdown() noexcept;

    /// Load (or reuse cached) single-copy shared library into Flash XIP ONCE.
    status ensure_shlib(const char* lib_name, shlib_handle*& out) noexcept;

    /// Load (or reuse cached) main app, attach single-copy libs, bind SRAM veneers.
    /// `lib_names[0..lib_count-1]` (from `(lib1, lib2, ...)` on the command line) are searched first.
    status load_app(const char* app_name, app_instance*& out,
                    uint32_t heap_bytes = 8192u, uint32_t stack_bytes = 8192u,
                    int lib_count = 0, const char* const* lib_names = nullptr) noexcept;

    /// Unload an active app: frees dynamic SRAM & ASID space, updates veneers,
    /// keeps all FK_SHLIB copies intact in Flash for future apps!
    void unload_app(app_instance* app) noexcept;

    /// Look up any symbol exported by a Flash object (FK_SHLIB or FK_APP) in O(N_small)/hash.
    bool find_obj_export(const obj_info& hdr, uint32_t extent_off,
                         std::string_view name, uint32_t& out_addr,
                         bool* out_is_data = nullptr) const noexcept;

    /// Of the last load_app(), until the next one begins.
    const load_info& last_load() const noexcept { return load_; }

    /// The symbol that made the last load fail with status::data_import.
    const char* last_symbol() const noexcept { return last_symbol_; }

    /// Inspect veneer slot `k` (0 .. stats().veneers_allocated - 1).
    bool get_veneer_info(uint32_t k, veneer_info& out) const noexcept;

    /// Read current single-copy shared-library handle by name (if loaded).
    shlib_handle* find_shlib(const char* lib_name) noexcept;

    /// Introspection & cache reset helpers (used by interactive agy_shell CLI).
    uint32_t            active_app_count() const noexcept;
    const app_instance* active_app_at(uint32_t idx) const noexcept;
    const shlib_handle* shlib_at(uint32_t idx) const noexcept;
    bool                reset_cache() noexcept;

    loader_stats stats() const noexcept;

private:
    /// A name without its letters: two different hashes and the length. The letters are in
    /// the flash, in the import tables of the libraries.
    struct sym_key {
        uint32_t hash, hash2;
        uint16_t len;
        bool operator==(const sym_key&) const = default;
    };
    static sym_key key_of_symbol(std::string_view name) noexcept;
    /// `fresh`: given out during the present load, maybe for a library not yet in the flash.
    enum class slot_use : uint8_t { free = 0, used, fresh };

    struct veneer_slot_t {
        sym_key     key;
        veneer_mode mode;
        slot_use    use;
        uint32_t    direct_target;
    };
    struct data_slot_t {
        sym_key  key;
        uint16_t page;   ///< Of its lowest address (see data_ref)
        uint16_t pages;
        slot_use use;
    };

    /// fn(rec, name) for each import of each library in the flash.
    template <class F> void each_flash_import(F&& fn) const noexcept;
    /// A new load begins: what the last one gave out is in the flash, or not needed.
    void     begin_load() noexcept;
    /// Frees the slots that no library in the flash uses.
    uint32_t reclaim_slots() noexcept;
    /// The same; when that frees nothing, idle libraries leave the flash. False: all are in use.
    bool     make_room() noexcept;
    bool     find_pages(uint32_t pages, uint32_t& out_page) const noexcept;

    bool     get_or_alloc_veneer(std::string_view name, uint32_t& out_slot,
                                 uint32_t& out_exec_addr) noexcept;
    uint32_t data_va(const data_ref& r) const noexcept {
        return cfg_.share_va_end - (r.page + 1u) * flash_store::kSectorBytes;
    }
    bool     find_data_slot(std::string_view name, data_ref& out) const noexcept;
    /// A slot of at least `bytes`; one that is too small moves to new pages.
    bool     get_or_alloc_data_slot(std::string_view name, uint32_t bytes, data_ref& out) noexcept;
    void     recompute_veneer(uint32_t k) noexcept;
    status   bind_app_veneers(app_instance& app) noexcept;
    void     unbind_app_veneers(app_instance& app) noexcept;
    status   ensure_shlib_impl(const char* lib_name, shlib_handle*& out,
                               bool force_relink = false) noexcept;
    /// The same inside a search. `out->linking`: it needs a library whose search is not
    /// yet at its end (they need each other), and is linked together with that one.
    status   ensure_member(const char* lib_name, shlib_handle*& out, uint32_t depth, bool force_relink) noexcept;
    /// `current`: the flash holds `lib_name` and all that it needs, each made from the file on
    /// the card and against the present copies of the others. Then all of them have handles.
    status   find_current(const char* lib_name, bool& current) noexcept;
    /// Finds and brings up to date what the file `src` of `self` needs.
    status   find_deps(shlib_handle& self, loader::byte_source& src, uint32_t depth) noexcept;
    void     tell_not_named(uint32_t c) noexcept;
    /// The first library named by the arguments that has `nm`: its place in card_, or card_count_.
    /// For find_deps(): the same for the library `self`; `known`: it is one of its libraries already.
    status   named_dep(std::string_view nm, const shlib_handle& self, uint32_t& c, bool& known) noexcept;
    status   named_with(std::string_view nm, const char* self, uint32_t& c) noexcept;
    /// The first of `libs` that the arguments named and that has `nm`, or nullptr.
    const shlib_handle* chosen(std::string_view nm, shlib_handle* const* libs, uint32_t n, uint32_t& addr) const noexcept;
    /// Of the libraries `deps`, which one gives each name to this module: a library that the user named
    /// goes first. Reports a name that other libraries on the card have too.
    /// It runs before link_single_object(), which needs most of the stack.
    status   settle_names(const char* user, flash_kind kind, loader::byte_source& src, shlib_handle* const* deps,
                          uint32_t ndep, name_picks& picks) noexcept;
    void     tell_not_named_by_name(const char* lib_name) noexcept;
    void     listed_first(int argc, const char* const* argv) noexcept;
    status   resolve_from_symdb(std::string_view nm, const char* exclude_name,
                                uint32_t depth, bool for_dep,
                                char (&name_buf)[kNameMax],
                                shlib_handle*& out_sh, bool& found) noexcept;
    status   link_waiting(uint32_t before) noexcept;
    status   link_group(shlib_handle* const* members, uint32_t n) noexcept;
    status   lib_defines(const char* lib_name, std::string_view sym, bool& defines) noexcept;
    bool     hold(uint32_t extent_off) noexcept;
    void          count_caches(load_info& out) const noexcept;
    void          end_count(const app_instance& app) noexcept;
    /// True while the flash store still holds the copy that `sh` describes.
    bool          is_resident(const shlib_handle& sh) const noexcept;
    shlib_handle* free_handle() noexcept;
    void          fill_handle(shlib_handle& sh, const char* name, uint32_t extent_off, uint32_t generation) noexcept;
    struct        pin_scope;
    status   attach_shlib_with_deps(shlib_handle* sh, shlib_handle** attached, uint32_t& nattached,
                                    uint64_t& visited, pin_scope& pins) noexcept;
    /// The names of the libraries on the card, read once for each load.
    struct        card_scope;
    struct        card_lib;
    status   list_card() noexcept;
    static void   drop_work(shlib_handle& sh) noexcept;

    /// `plan` and `finish`: for libraries that need each other. The plan gives one its place and
    /// writes its export table; when all have theirs, each is linked against those addresses.
    enum class link_step : uint8_t { whole, plan, finish };
    status   link_single_object(const char* name, flash_kind kind,
                                loader::byte_source& src, uint32_t file_size,
                                uint32_t key_crc, const name_picks& picks, shlib_handle* const* deps,
                                uint32_t ndep, uint32_t data_run_override,
                                uint8_t* data_stage_buf, uint32_t data_stage_cap,
                                uint32_t& out_extent_off,
                                link_step step = link_step::whole, obj_info* out_plan = nullptr,
                                flash_dir_entry* out_entry = nullptr) noexcept;

    loader_config cfg_{};
    uint8_t*      veneer_mem_{nullptr};
    bool          owns_veneer_mem_{false};
    bool          owns_veneer_words_{false};
    uint32_t*     veneer_words_{nullptr}; ///< RISC-V: the target of each slot in Mode A (kMaxVeneerSlots words)
    uint32_t      veneer_words_run_{0};
    uint32_t      veneer_run_base_{0};
    veneer_slot_t veneers_[kMaxVeneerSlots]{};
    uint32_t      veneer_count_{0};
    data_slot_t   data_slots_[kMaxDataSlots]{};
    uint32_t      data_slot_count_{0};
    uint32_t      data_page_count_{0};
    /// Bytes of a variable (or type information) of the app that is being loaded; 0 = it has none.
    uint32_t    (*cur_app_data_size_)(void* ctx, std::string_view name) noexcept = nullptr;
    bool        (*cur_app_has_)(void* ctx, std::string_view name) noexcept = nullptr;
    void*         cur_app_data_ctx_{nullptr};

    shlib_handle  shlibs_[kMaxShlibs]{};
    card_lib*     card_{nullptr};
    uint32_t      card_count_{0};
    uint32_t      card_named_{0}; ///< The first ones: named by the arguments of the app
    name_key      named_[kMaxAttachedLibs]{}; ///< The same, until the end of the load
    uint32_t      named_count_{0};
    bool          card_listed_{false};
    uint32_t      epoch_{0};
    load_info     load_{}; ///< While load_app() runs: the counters of the caches at its start
    uint32_t      link_seq_{0};
    uint32_t      holds_[kMaxShlibs]{}; ///< Extents that stay until the end of ensure_shlib_impl
    uint32_t      hold_count_{0};
    char          last_symbol_[96]{};
    app_instance  apps_[kMaxActiveApps]{};

    uint32_t      sym_lookups_{0};
    uint32_t      sym_probes_{0};
    uint32_t      weak_overrides_{0};
    uint32_t      shlib_links_{0};
    uint32_t      shlib_cache_hits_{0};
    uint32_t      app_links_{0};
    uint32_t      app_cache_hits_{0};
};

} // namespace agy::reloc
