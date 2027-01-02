#include "agy_shell.hpp"
#include "mem_mgr.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#if defined(AGY_HW_BUILD)
#include <cmsis-plus/rtos/os.h>
#endif

namespace agy {

namespace {

inline char to_lower_ascii(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool ends_with_ci(const char* s, const char* suf) noexcept {
    const size_t ns = std::strlen(s), nf = std::strlen(suf);
    if (ns < nf) return false;
    for (size_t i = 0u; i < nf; ++i) {
        if (to_lower_ascii(s[ns - nf + i]) != to_lower_ascii(suf[i])) return false;
    }
    return true;
}

void sh_printf(shell_env& env, const char* fmt, ...) noexcept {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (env.write_str) {
        env.write_str(env.ctx, buf);
    } else {
        std::fputs(buf, stdout);
        std::fflush(stdout);
    }
}

void resolve_app_name(uint16_t machine, const char* arg, char* out, size_t cap) noexcept {
    if (ends_with_ci(arg, ".elf")) {
        std::snprintf(out, cap, "%s", arg);
        return;
    }
    const char* suf = (machine == reloc::kMachineArm) ? "-arm.elf" : "-riscv.elf";
    std::snprintf(out, cap, "%s%s", arg, suf);
}

int cmd_help(shell_env& env) noexcept {
    static const char* const kLines[] = {
        "Agy-ShLib Interactive Shell Commands:\n",
        "  ls [pattern]           List files on microSD FAT32 (optional * / ? glob)\n",
        "  rm <name | pattern>    Delete file(s) from microSD (exact name, *, *.elf, ...)\n",
        "  run <app> [p1 ...] [(lib1, ...)]  Load & run app with main() params p1..pn and\n"
        "                         optional shared libs in () (e.g. 'run app_work p1 (libwork)')\n"
        "  <app> [p1 ...] [(lib1, ...)]      Shorthand for 'run <app> ...' when <app> is on SD\n",
        "  demo [app1 app2]       Concurrent multi-app demo (default: app_alpha + app_beta)\n",
        "  ps                     List active running apps & ASID slots\n",
        "  libs                   List single-copy Flash XIP shared libs & SRAM veneers\n",
        "  symdb [cmd]            SD symbol DB: status | dump | find <sym> | sync [--crc] | compact | rebuild\n",
        "  mem                    Show SRAM, PSRAM, tiered swap, Flash XIP, and loader stats\n",
        "  flash-clear            Erase persistent Flash XIP store & reset loader cache\n",
        "  clear                  Clear terminal screen\n",
        "  help                   Show this help message\n",
    };
    for (const char* l : kLines) {
        sh_printf(env, "%s", l);
    }
    return 0;
}

int cmd_ls(shell_env& env, const char* pattern) noexcept {
    if (!env.sd_list) {
        sh_printf(env, "ls: microSD catalog unavailable\n");
        return -1;
    }
    struct ls_ctx {
        shell_env*  env;
        const char* pat;
        uint32_t    count;
        uint32_t    total_bytes;
    } ctx{&env, (pattern && pattern[0]) ? pattern : "*", 0u, 0u};

    const bool ok = env.sd_list(
        env.ctx,
        [](const char* name, uint32_t size, void* u) {
            auto* c = static_cast<ls_ctx*>(u);
            if (!shell_glob_match_ci(c->pat, name)) return;
            const char* tag = "[FILE]";
            if (ends_with_ci(name, ".lib")) tag = "[LIB] ";
            else if (ends_with_ci(name, ".elf")) tag = "[APP] ";
            sh_printf(*c->env, "  %s %8lu B  %s\n",
                      tag, static_cast<unsigned long>(size), name);
            ++c->count;
            c->total_bytes += size;
        },
        &ctx);

    if (!ok) {
        sh_printf(env, "ls: failed to read microSD FAT32 root (card mounted?)\n");
        return -1;
    }
    sh_printf(env, "  -- %lu file(s), %lu bytes --\n",
              static_cast<unsigned long>(ctx.count),
              static_cast<unsigned long>(ctx.total_bytes));
    return 0;
}

int cmd_rm(shell_env& env, int argc, char** argv) noexcept {
    if (argc < 2) {
        sh_printf(env, "usage: rm <filename | * | glob-pattern> [...]\n");
        return -1;
    }
    if (!env.sd_list || !env.sd_remove) {
        sh_printf(env, "rm: microSD filesystem unavailable\n");
        return -1;
    }

    uint32_t total_removed = 0u;
    uint32_t total_errors  = 0u;

    for (int a = 1; a < argc; ++a) {
        const char* pat = argv[a];
        const bool has_glob = (std::strchr(pat, '*') != nullptr || std::strchr(pat, '?') != nullptr);

        if (!has_glob) {
            // Exact single-file removal
            const int rc = env.sd_remove(env.ctx, pat);
            if (rc == 0) {
                sh_printf(env, "rm: removed '%s'\n", pat);
                ++total_removed;
                if (env.flash && (!env.loader || env.loader->active_app_count() == 0u)) {
                    (void)env.flash->remove_entry(flash_kind::app, env.machine, pat);
                    (void)env.flash->remove_entry(flash_kind::shlib, env.machine, pat);
                }
                if (env.sym_db && env.sym_db->ready()) {
                    (void)env.sym_db->on_file_removed(pat);
                }
            } else {
                sh_printf(env, "rm: cannot remove '%s' (err=%d)\n", pat, rc);
                ++total_errors;
            }
            continue;
        }

        // Wildcard removal (`rm *`, `rm *.elf`, `rm app_*-arm.elf`, ...):
        // Collect matching filenames first so FAT32 directory isn't mutated during scan!
        constexpr uint32_t kBatchMax = 64u;
        struct rm_batch {
            const char* pat;
            char        names[kBatchMax][64];
            uint32_t    count;
        };
        auto* batch = static_cast<rm_batch*>(
            global_mem().alloc(sizeof(rm_batch), 8u, mem_tier::any));
        if (!batch) {
            sh_printf(env, "rm: out of memory collecting matches\n");
            return -1;
        }

        uint32_t pat_matched = 0u;
        for (uint32_t pass = 0u; pass < 8u; ++pass) {
            batch->pat   = pat;
            batch->count = 0u;
            const bool listed = env.sd_list(
                env.ctx,
                [](const char* name, uint32_t, void* u) {
                    auto* b = static_cast<rm_batch*>(u);
                    if (b->count < kBatchMax && shell_glob_match_ci(b->pat, name)) {
                        std::snprintf(b->names[b->count], sizeof(b->names[0]), "%s", name);
                        ++b->count;
                    }
                },
                batch);
            if (!listed) {
                sh_printf(env, "rm: failed to scan microSD root\n");
                global_mem().free(batch);
                return -1;
            }
            if (batch->count == 0u) break;

            uint32_t pass_removed = 0u;
            for (uint32_t i = 0u; i < batch->count; ++i) {
                ++pat_matched;
                const int rc = env.sd_remove(env.ctx, batch->names[i]);
                if (rc == 0) {
                    sh_printf(env, "rm: removed '%s'\n", batch->names[i]);
                    ++total_removed;
                    ++pass_removed;
                    if (env.flash && (!env.loader || env.loader->active_app_count() == 0u)) {
                        (void)env.flash->remove_entry(flash_kind::app, env.machine, batch->names[i]);
                        (void)env.flash->remove_entry(flash_kind::shlib, env.machine, batch->names[i]);
                    }
                    if (env.sym_db && env.sym_db->ready()) {
                        (void)env.sym_db->on_file_removed(batch->names[i]);
                    }
                } else {
                    sh_printf(env, "rm: failed '%s' (err=%d)\n", batch->names[i], rc);
                    ++total_errors;
                }
            }
            // Stop if all remaining matched entries failed or batch was not full.
            if (pass_removed == 0u || batch->count < kBatchMax) break;
        }

        global_mem().free(batch);
        if (pat_matched == 0u) {
            sh_printf(env, "rm: no files matched '%s'\n", pat);
            ++total_errors;
        }
    }

    sh_printf(env, "rm: %lu file(s) deleted%s\n",
              static_cast<unsigned long>(total_removed),
              total_errors ? " (with errors)" : "");
    return total_errors ? -1 : 0;
}

int cmd_ps(shell_env& env) noexcept {
    if (!env.loader) {
        sh_printf(env, "ps: loader unavailable\n");
        return -1;
    }
    const uint32_t n = env.loader->active_app_count();
    sh_printf(env, "Active Apps (%lu / %lu slots):\n",
              static_cast<unsigned long>(n),
              static_cast<unsigned long>(reloc::kMaxActiveApps));
    if (n == 0u) {
        sh_printf(env, "  (idle - no apps running)\n");
        return 0;
    }
    sh_printf(env, "  ASID  NAME                     LIBS  CODE_XIP    GLOBALS\n");
    for (uint32_t i = 0u; i < reloc::kMaxActiveApps; ++i) {
        const auto* app = env.loader->active_app_at(i);
        if (!app) continue;
        sh_printf(env, "  %-4u  %-23s  %-4lu  0x%08lX  0x%08lX\n",
                  static_cast<unsigned>(app->asid_slot),
                  app->name,
                  static_cast<unsigned long>(app->nlibs),
                  static_cast<unsigned long>(app->hdr->code_run),
                  static_cast<unsigned long>(app->hdr->data_run));
    }
    return 0;
}

int cmd_libs(shell_env& env) noexcept {
    if (!env.loader) {
        sh_printf(env, "libs: loader unavailable\n");
        return -1;
    }
    sh_printf(env, "Single-Copy Shared Libraries (Flash XIP FK_SHLIB):\n");
    uint32_t shown = 0u;
    for (uint32_t i = 0u; i < reloc::kMaxShlibs; ++i) {
        const auto* sh = env.loader->shlib_at(i);
        if (!sh) continue;
        sh_printf(env, "  %-22s  code=0x%08lX (%lu B)  cow=0x%08lX  ref=%u  exp=%lu imp=%lu\n",
                  sh->name(),
                  static_cast<unsigned long>(sh->hdr->code_run),
                  static_cast<unsigned long>(sh->hdr->code_bytes),
                  static_cast<unsigned long>(sh->hdr->data_run),
                  static_cast<unsigned>(sh->refcount),
                  static_cast<unsigned long>(sh->hdr->export_count),
                  static_cast<unsigned long>(sh->hdr->import_count));
        ++shown;
    }
    if (shown == 0u) {
        sh_printf(env, "  (none loaded yet - run an app to load single-copy libs)\n");
    }

    const auto st = env.loader->stats();
    sh_printf(env, "Adaptive SRAM Import Veneers (%lu allocated: ModeA=%lu ModeB=%lu):\n",
              static_cast<unsigned long>(st.veneers_allocated),
              static_cast<unsigned long>(st.veneers_mode_a),
              static_cast<unsigned long>(st.veneers_mode_b));
    for (uint32_t k = 0u; k < st.veneers_allocated; ++k) {
        reloc::veneer_info vi{};
        if (!env.loader->get_veneer_info(k, vi)) continue;
        const char* mode_s = (vi.mode == reloc::veneer_mode::asid_indirect) ? "ModeB(ASID)"
                           : (vi.mode == reloc::veneer_mode::direct_fast)   ? "ModeA(12ns)"
                                                                            : "UNINIT";
        sh_printf(env, "  V[%2lu] %-11s exec=0x%08lX tgt=0x%08lX  %s\n",
                  static_cast<unsigned long>(k), mode_s,
                  static_cast<unsigned long>(vi.exec_addr),
                  static_cast<unsigned long>(vi.mode == reloc::veneer_mode::asid_indirect
                                                 ? vi.asid_va
                                                 : vi.direct_target),
                  vi.name);
    }
    return 0;
}

int cmd_flash_clear(shell_env& env) noexcept {
    if (!env.flash || !env.loader) {
        sh_printf(env, "flash-clear: flash store or loader unavailable\n");
        return -1;
    }
    if (env.loader->active_app_count() > 0u) {
        sh_printf(env, "flash-clear: refused - %lu app(s) still active\n",
                  static_cast<unsigned long>(env.loader->active_app_count()));
        return -1;
    }
    if (!env.flash->format()) {
        sh_printf(env, "flash-clear: Flash format failed!\n");
        return -1;
    }
    if (!env.loader->reset_cache()) {
        sh_printf(env, "flash-clear: loader cache reset failed!\n");
        return -1;
    }
    sh_printf(env, "flash-clear: persistent Flash XIP store formatted & loader cache cleared.\n");
    return 0;
}

struct shell_pager {
    shell_env& env;
    uint32_t   lines{0u};
    uint32_t   page_lines{30u};
    bool       quit{false};

    bool emit_line(const char* fmt, ...) noexcept {
        if (quit) return false;
        char buf[384];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        sh_printf(env, "%s\n", buf);
        ++lines;
        if (lines >= page_lines) {
            lines = 0u;
            if (env.read_char) {
                sh_printf(env, "-- More (Enter/Space: continue, q: quit) --");
                const int c = env.read_char(env.ctx);
                sh_printf(env, "\r\x1b[2K");
                if (c < 0 || c == 'q' || c == 'Q' || c == 0x03) {
                    quit = true;
                    return false;
                }
            }
        }
        return true;
    }
};

int cmd_symdb_dump(shell_env& env) noexcept {
    const auto st   = env.sym_db->stats();
    const char* isa = (st.machine == reloc::kMachineRiscv) ? "RISC-V" : "ARM";
    shell_pager pg{env, 0u, 30u, false};

    if (!pg.emit_line("=== SD Symbol DB Dump [%s] base=%s (gen=%lu, mods=%lu, syms=%lu, log=%lu B) ===",
                      isa, env.sym_db->active_base_filename(),
                      static_cast<unsigned long>(st.base_gen),
                      static_cast<unsigned long>(st.module_count),
                      static_cast<unsigned long>(st.base_symbols),
                      static_cast<unsigned long>(st.delta_bytes))) {
        return 0;
    }

    if (!pg.emit_line("--- Indexed Modules (%lu lib, %lu app) ---",
                      static_cast<unsigned long>(st.lib_count),
                      static_cast<unsigned long>(st.app_count))) {
        return 0;
    }
    for (uint32_t i = 0u; i < symdb::kMaxModules; ++i) {
        symdb::db_module_rec m{};
        if (!env.sym_db->module_at(i, m)) continue;
        const char* kind = (m.kind == static_cast<uint8_t>(symdb::mod_kind::lib)) ? "LIB" : "APP";
        if (!pg.emit_line("  #%03u [%s] %-32s %7lu B  crc=0x%08lX",
                          static_cast<unsigned>(m.module_id), kind, m.name,
                          static_cast<unsigned long>(m.file_size),
                          static_cast<unsigned long>(m.file_crc))) {
            return 0;
        }
    }

    if (!pg.emit_line("--- Exported Non-Local Symbols ---")) return 0;

    struct dump_ctx {
        shell_pager* pg;
        uint32_t     shown;
    } dctx{&pg, 0u};

    (void)env.sym_db->for_each_symbol(
        [](std::string_view sym_name, const symdb::lookup_hit* hits, uint32_t nhits, void* u) noexcept -> bool {
            auto* dc = static_cast<dump_ctx*>(u);
            ++dc->shown;
            char list[220];
            size_t pos = 0u;
            list[0]    = '\0';
            for (uint32_t i = 0u; i < nhits && pos + 8u < sizeof(list); ++i) {
                const char* k = (hits[i].kind == symdb::mod_kind::lib) ? "L" : "A";
                const char* b = (hits[i].sym_bind == 2u) ? "W" : "G";
                const char* t = (hits[i].sym_type == 2u) ? "F" : (hits[i].sym_type == 1u) ? "O" : "?";
                const int   w = std::snprintf(list + pos, sizeof(list) - pos, "%s%s[%s%s%s]",
                                              i ? ", " : "", hits[i].module_name, k, b, t);
                if (w <= 0) break;
                pos += static_cast<size_t>(w);
            }
            const int nlen = (sym_name.size() > 120u) ? 120 : static_cast<int>(sym_name.size());
            return dc->pg->emit_line("  %4lu. %.*s%s -> %s",
                                     static_cast<unsigned long>(dc->shown),
                                     nlen, sym_name.data(),
                                     (sym_name.size() > 120u) ? "..." : "",
                                     list);
        },
        &dctx);

    if (!pg.quit) {
        (void)pg.emit_line("--- End of DB (%lu symbol(s) shown) ---",
                           static_cast<unsigned long>(dctx.shown));
    }
    return 0;
}

int cmd_symdb(shell_env& env, int argc, char** argv) noexcept {
    if (!env.sym_db || !env.sym_db->ready()) {
        sh_printf(env, "symdb: SD symbol database unavailable\n");
        return -1;
    }
    const char* sub = (argc >= 2) ? argv[1] : "status";
    if (std::strcmp(sub, "status") == 0) {
        const auto st   = env.sym_db->stats();
        const char* isa = (st.machine == reloc::kMachineRiscv) ? "RISC-V" : "ARM";
        sh_printf(env,
                  "SD Symbol DB (Mini-LSM, %s):\n"
                  "  Base index : %s (gen=%lu, symbols=%lu)\n"
                  "  Modules    : %lu total (%lu lib, %lu app)\n"
                  "  Delta log  : %s (%lu B, %lu op(s)), compactions=%lu\n"
                  "  Lookups    : %lu total, %lu hit(s)\n",
                  isa,
                  env.sym_db->active_base_filename(),
                  static_cast<unsigned long>(st.base_gen),
                  static_cast<unsigned long>(st.base_symbols),
                  static_cast<unsigned long>(st.module_count),
                  static_cast<unsigned long>(st.lib_count),
                  static_cast<unsigned long>(st.app_count),
                  symdb::log_file_name(st.machine),
                  static_cast<unsigned long>(st.delta_bytes),
                  static_cast<unsigned long>(st.delta_ops),
                  static_cast<unsigned long>(st.compactions),
                  static_cast<unsigned long>(st.lookups),
                  static_cast<unsigned long>(st.hits));
        return 0;
    }
    if (std::strcmp(sub, "dump") == 0 || std::strcmp(sub, "list") == 0 || std::strcmp(sub, "show") == 0) {
        return cmd_symdb_dump(env);
    }
    if (std::strcmp(sub, "find") == 0) {
        if (argc < 3) {
            sh_printf(env, "usage: symdb find <symbol>\n");
            return -1;
        }
        auto* hits = static_cast<symdb::lookup_hit*>(
            global_mem().alloc(16u * sizeof(symdb::lookup_hit), alignof(symdb::lookup_hit), mem_tier::any));
        if (!hits) {
            sh_printf(env, "symdb: out of memory\n");
            return -1;
        }
        const uint32_t n = env.sym_db->find(env.sym_db->machine(), argv[2], hits, 16u);
        if (n == 0u) {
            global_mem().free(hits);
            sh_printf(env, "symdb: '%s' not found\n", argv[2]);
            return -1;
        }
        sh_printf(env, "symdb: '%s' exported by %lu module(s):\n",
                  argv[2], static_cast<unsigned long>(n));
        for (uint32_t i = 0u; i < n; ++i) {
            const auto& h = hits[i];
            const char* arch = (h.machine == reloc::kMachineArm) ? "ARM "
                             : (h.machine == reloc::kMachineRiscv) ? "RV32"
                                                                   : "????";
            const char* kind = (h.kind == symdb::mod_kind::lib) ? "LIB" : "APP";
            const char* bind = (h.sym_bind == 2u) ? "WEAK  " : "GLOBAL";
            const char* type = (h.sym_type == 2u) ? "FUNC"
                             : (h.sym_type == 1u) ? "OBJ "
                                                  : "OTH ";
            sh_printf(env, "  %2lu. [%s %s %s %s] %s\n",
                      static_cast<unsigned long>(i + 1u), arch, kind, bind, type, h.module_name);
        }
        global_mem().free(hits);
        return 0;
    }
    if (std::strcmp(sub, "sync") == 0) {
        const bool crc = (argc >= 3 && std::strcmp(argv[2], "--crc") == 0);
        const bool ok  = env.sym_db->sync_sd(crc);
        sh_printf(env, "symdb: sync%s %s\n", crc ? " --crc" : "", ok ? "ok" : "failed");
        return ok ? 0 : -1;
    }
    if (std::strcmp(sub, "compact") == 0) {
        const bool ok = env.sym_db->compact();
        sh_printf(env, "symdb: compact %s\n", ok ? "ok" : "failed");
        return ok ? 0 : -1;
    }
    if (std::strcmp(sub, "rebuild") == 0) {
        const bool ok = env.sym_db->rebuild();
        sh_printf(env, "symdb: rebuild %s\n", ok ? "ok" : "failed");
        return ok ? 0 : -1;
    }
    sh_printf(env, "usage: symdb [status | dump | find <symbol> | sync [--crc] | compact | rebuild]\n");
    return -1;
}

} // namespace

bool shell_glob_match_ci(const char* pattern, const char* text) noexcept {
    if (!pattern || !text) return false;
    const char* star_pat  = nullptr;
    const char* star_text = nullptr;

    while (*text) {
        if (*pattern == '*') {
            star_pat  = pattern++;
            star_text = text;
        } else if (*pattern == '?' || to_lower_ascii(*pattern) == to_lower_ascii(*text)) {
            ++pattern;
            ++text;
        } else if (star_pat) {
            pattern = star_pat + 1;
            text    = ++star_text;
        } else {
            return false;
        }
    }
    while (*pattern == '*') ++pattern;
    return *pattern == '\0';
}

struct parsed_app_line {
    char  buf[256];
    char* app_argv[32]{};
    int   app_argc{0};
    char* lib_names[32]{};
    int   lib_count{0};
};

// Parse `<app> [p1 p2 ... pn] [(lib1, lib2, ... libn)]` (also `<app>(lib1, ...)`).
// Execution parameters go into `app_argv[0..app_argc-1]` (`app_argv[0]` is `<app>`),
// and library names inside `(...)` (comma and/or whitespace separated) go into `lib_names`.
bool parse_app_line(const char* raw, parsed_app_line& out) noexcept {
    out.app_argc  = 0;
    out.lib_count = 0;
    std::snprintf(out.buf, sizeof(out.buf), "%s", raw ? raw : "");

    char* p = out.buf;
    auto skip_ws = [&]() {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    };

    bool in_libs = false;
    while (*p) {
        skip_ws();
        if (!*p) break;
        if (*p == '(') {
            in_libs = true;
            ++p;
            break;
        }
        if (*p == ')') return false;
        char* tok = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != '(' && *p != ')') ++p;
        if (*p == ')') return false;
        const char stop = *p;
        *p = '\0';
        if (tok[0] && out.app_argc < 31) {
            out.app_argv[out.app_argc++] = tok;
        }
        if (stop == '(') {
            in_libs = true;
            ++p;
            break;
        }
        if (stop != '\0') ++p;
    }

    if (out.app_argc == 0) return false;
    out.app_argv[out.app_argc] = nullptr;

    if (!in_libs) {
        out.lib_names[0] = nullptr;
        return true;
    }

    bool closed = false;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',' || *p == '\r' || *p == '\n') ++p;
        if (*p == ')') {
            closed = true;
            ++p;
            break;
        }
        if (*p == '(') return false;
        if (!*p) break;
        char* tok = p;
        while (*p && *p != ' ' && *p != '\t' && *p != ',' && *p != ')' && *p != '(' && *p != '\r' && *p != '\n') ++p;
        if (*p == '(') return false;
        const char stop = *p;
        *p = '\0';
        if (tok[0] && out.lib_count < 31) {
            out.lib_names[out.lib_count++] = tok;
        }
        if (stop == ')') {
            closed = true;
            ++p;
            break;
        }
        if (stop != '\0') ++p;
    }
    if (!closed) return false;
    skip_ws();
    if (*p != '\0') return false;
    out.lib_names[out.lib_count] = nullptr;
    return true;
}

bool sd_has_file_ci(shell_env& env, const char* target) noexcept {
    if (!env.sd_list || !target || !target[0]) return false;
    struct ctx_t {
        const char* want;
        bool        found;
    } ctx{target, false};
    (void)env.sd_list(
        env.ctx,
        [](const char* name, uint32_t, void* u) {
            auto* c = static_cast<ctx_t*>(u);
            if (!c->found && shell_glob_match_ci(c->want, name)) c->found = true;
        },
        &ctx);
    return ctx.found;
}

int exec_parsed_app(shell_env& env, const char* spec) noexcept {
    if (!env.run_app) {
        sh_printf(env, "run: app launcher unavailable\n");
        return -1;
    }
    parsed_app_line pa{};
    if (!parse_app_line(spec, pa)) {
        sh_printf(env, "usage: run <app> [p1 p2 ...] [(lib1, lib2, ...)]\n");
        return -1;
    }
    char resolved[64];
    resolve_app_name(env.machine, pa.app_argv[0], resolved, sizeof(resolved));
    return env.run_app(env.ctx, resolved, pa.app_argc, pa.app_argv, pa.lib_count, pa.lib_names);
}

int shell_exec_line(shell_env& env, const char* line) noexcept {
    if (!line) return 0;

    // Skip leading whitespace; keep raw pointer so `run` / `<app>` can parse `(...)` cleanly.
    const char* raw = line;
    while (*raw == ' ' || *raw == '\t' || *raw == '\r' || *raw == '\n') ++raw;
    if (!*raw) return 0;

    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s", raw);

    char* argv[40]{};
    int   argc = 0;
    char* p    = buf;
    while (*p && argc < 39) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') ++p;
        if (*p) *p++ = '\0';
    }
    if (argc == 0) return 0;

    const char* cmd = argv[0];
    if (std::strcmp(cmd, "help") == 0 || std::strcmp(cmd, "?") == 0) {
        return cmd_help(env);
    }
    if (std::strcmp(cmd, "ls") == 0) {
        return cmd_ls(env, argc > 1 ? argv[1] : "*");
    }
    if (std::strcmp(cmd, "rm") == 0) {
        return cmd_rm(env, argc, argv);
    }
    if (std::strcmp(cmd, "ps") == 0) {
        return cmd_ps(env);
    }
    if (std::strcmp(cmd, "libs") == 0) {
        return cmd_libs(env);
    }
    if (std::strcmp(cmd, "symdb") == 0) {
        return cmd_symdb(env, argc, argv);
    }
    if (std::strcmp(cmd, "mem") == 0 || std::strcmp(cmd, "status") == 0) {
        if (env.print_mem) {
            env.print_mem(env.ctx);
            return 0;
        }
        sh_printf(env, "mem: telemetry callback not wired\n");
        return -1;
    }
    if (std::strcmp(cmd, "flash-clear") == 0) {
        return cmd_flash_clear(env);
    }
    if (std::strcmp(cmd, "clear") == 0) {
        sh_printf(env, "\x1b[2J\x1b[H");
        return 0;
    }
    if (std::strcmp(cmd, "run") == 0) {
        const char* rest = raw + 3;
        while (*rest == ' ' || *rest == '\t') ++rest;
        if (!*rest) {
            sh_printf(env, "usage: run <app> [p1 p2 ...] [(lib1, lib2, ...)]\n");
            return -1;
        }
        return exec_parsed_app(env, rest);
    }
    if (std::strcmp(cmd, "demo") == 0) {
        if (!env.run_concurrent) {
            sh_printf(env, "demo: concurrent runner unavailable\n");
            return -1;
        }
        char a1[64], a2[64];
        resolve_app_name(env.machine, (argc >= 2) ? argv[1] : "app_alpha", a1, sizeof(a1));
        resolve_app_name(env.machine, (argc >= 3) ? argv[2] : "app_beta",  a2, sizeof(a2));
        return env.run_concurrent(env.ctx, a1, a2);
    }

    // Direct shorthand: `<app> [p1 p2 ... pn] [(lib1, lib2, ...)]` if `<app>` exists on microSD.
    if (env.run_app && env.sd_list) {
        char app_tok[64];
        size_t n = 0u;
        while (raw[n] && raw[n] != ' ' && raw[n] != '\t' && raw[n] != '(' && raw[n] != ')' &&
               raw[n] != '\r' && raw[n] != '\n' && n + 1u < sizeof(app_tok)) {
            app_tok[n] = raw[n];
            ++n;
        }
        app_tok[n] = '\0';
        if (n > 0u) {
            char resolved[64];
            resolve_app_name(env.machine, app_tok, resolved, sizeof(resolved));
            if (sd_has_file_ci(env, resolved)) {
                return exec_parsed_app(env, raw);
            }
        }
    }

    sh_printf(env, "unknown command '%s' (type 'help')\n", cmd);
    return -1;
}

#if defined(AGY_HW_BUILD)

namespace {

constexpr uint32_t kUart0Dr   = 0x40070000u;
constexpr uint32_t kUart0Fr   = 0x40070018u;
constexpr uint32_t kUartFrRxfe = (1u << 4);

char uart0_getc_blocking() noexcept {
    auto* const fr = reinterpret_cast<const volatile uint32_t*>(kUart0Fr);
    auto* const dr = reinterpret_cast<const volatile uint32_t*>(kUart0Dr);
    while ((*fr & kUartFrRxfe) != 0u) {
        os::rtos::sysclock.sleep_for(2u);
    }
    return static_cast<char>(*dr & 0xFFu);
}

void redraw_prompt(shell_env& env, const char* prompt, const char* line) noexcept {
    sh_printf(env, "\r\x1b[2K%s%s", prompt, line);
}

} // namespace

void shell_run_uart0(shell_env& env) noexcept {
    // Wire interactive blocking keypress reader for paged commands (`symdb dump`).
    if (!env.read_char) {
        env.read_char = [](void*) noexcept -> int {
            return static_cast<unsigned char>(uart0_getc_blocking());
        };
    }
    // Drain stale RX FIFO noise before showing prompt.
    auto* const fr = reinterpret_cast<const volatile uint32_t*>(kUart0Fr);
    auto* const dr = reinterpret_cast<const volatile uint32_t*>(kUart0Dr);
    while ((*fr & kUartFrRxfe) == 0u) {
        (void)*dr;
    }

    const char* prompt = (env.machine == reloc::kMachineArm) ? "agy-arm:/# " : "agy-riscv:/# ";
    sh_printf(env, "\nInteractive Agy-ShLib shell ready on UART0 (115200 8N1). Type 'help'.\n");

    constexpr uint32_t kHistMax = 8u;
    constexpr uint32_t kLineMax = 200u;
    static char hist[kHistMax][kLineMax + 1u];
    uint32_t    hist_cnt = 0u;
    char        line[kLineMax + 1u];

    for (;;) {
        uint32_t len      = 0u;
        int      hist_pos = static_cast<int>(hist_cnt);
        line[0]           = '\0';
        sh_printf(env, "%s", prompt);

        for (;;) {
            const char c = uart0_getc_blocking();
            if (c == '\r' || c == '\n') {
                sh_printf(env, "\n");
                line[len] = '\0';
                break;
            }
            if (c == 0x03) { // Ctrl-C
                sh_printf(env, "^C\n");
                len     = 0u;
                line[0] = '\0';
                break;
            }
            if (c == 0x0C) { // Ctrl-L
                sh_printf(env, "\x1b[2J\x1b[H");
                redraw_prompt(env, prompt, line);
                continue;
            }
            if (c == 0x08 || c == 0x7F) { // Backspace / DEL
                if (len > 0u) {
                    line[--len] = '\0';
                    sh_printf(env, "\b \b");
                }
                continue;
            }
            if (c == 0x1B) { // Escape sequence (Up/Down history)
                const char c1 = uart0_getc_blocking();
                if (c1 == '[') {
                    const char c2 = uart0_getc_blocking();
                    if (c2 == 'A' && hist_pos > 0) { // Up
                        --hist_pos;
                        std::snprintf(line, sizeof(line), "%s", hist[hist_pos]);
                        len = static_cast<uint32_t>(std::strlen(line));
                        redraw_prompt(env, prompt, line);
                    } else if (c2 == 'B') { // Down
                        if (hist_pos + 1 < static_cast<int>(hist_cnt)) {
                            ++hist_pos;
                            std::snprintf(line, sizeof(line), "%s", hist[hist_pos]);
                            len = static_cast<uint32_t>(std::strlen(line));
                        } else {
                            hist_pos = static_cast<int>(hist_cnt);
                            len      = 0u;
                            line[0]  = '\0';
                        }
                        redraw_prompt(env, prompt, line);
                    }
                }
                continue;
            }
            if (c >= 0x20 && c < 0x7F && len < kLineMax) {
                line[len++] = c;
                line[len]   = '\0';
                sh_printf(env, "%c", c);
            }
        }

        if (len > 0u) {
            if (hist_cnt < kHistMax) {
                std::snprintf(hist[hist_cnt++], sizeof(hist[0]), "%s", line);
            } else {
                for (uint32_t i = 1u; i < kHistMax; ++i) {
                    std::memcpy(hist[i - 1u], hist[i], sizeof(hist[0]));
                }
                std::snprintf(hist[kHistMax - 1u], sizeof(hist[0]), "%s", line);
            }
            (void)shell_exec_line(env, line);
        }
    }
}

#else
void shell_run_uart0(shell_env&) noexcept {}
#endif

} // namespace agy
