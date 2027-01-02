#include "load_report.hpp"
#include "mem_mgr.hpp"

#include <cstdarg>
#include <cstdio>

namespace agy {

namespace {

using ul = unsigned long;

__attribute__((format(printf, 2, 3))) void say(const load_report_env& env, const char* fmt, ...) noexcept {
    char    buf[160];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    env.write(env.ctx, buf);
}

const char* link_text(bool linked) noexcept { return linked ? "linked now, kept in the Flash" : "Flash cache hit"; }

/// Variables at a virtual address: where each page is. Neighbours share a line.
void virtual_data(const load_report_env& env, void* space, const char* what, uint32_t va, uint32_t bytes,
                  uint32_t first_values) noexcept {
    constexpr uint32_t kPage = flash_store::kSectorBytes;
    say(env, "    %s virtual 0x%08lX, %lu bytes\n", what, static_cast<ul>(va), static_cast<ul>(bytes));
    if (!env.page_of) return;
    for (uint32_t at = 0u; at < bytes;) {
        const page_place p = env.page_of(space, va + at);
        uint32_t         n = kPage;
        for (; at + n < bytes; n += kPage) {
            const page_place q = env.page_of(space, va + at + n);
            if (q.where != p.where || (p.where == page_place::sram && q.real != p.real + n)) break;
        }
        say(env, "           0x%08lX..0x%08lX real ", static_cast<ul>(va + at), static_cast<ul>(va + at + n - 1u));
        switch (p.where) {
        case page_place::sram:
            say(env, "SRAM 0x%08lX\n", static_cast<ul>(p.real));
            break;
        case page_place::not_read:
            say(env, "Flash 0x%08lX, goes to the SRAM at its first use\n", static_cast<ul>(first_values + at));
            break;
        case page_place::swap_fast: say(env, "PSRAM (swapped out)\n"); break;
        case page_place::swap_slow: say(env, "SD card (swapped out)\n"); break;
        default:                    say(env, "none\n"); break;
        }
        at += n;
    }
}

void code(const load_report_env& env, const reloc::obj_info& h) noexcept {
    say(env, "    code   Flash 0x%08lX, %lu bytes (real = virtual)\n",
        static_cast<ul>(h.code_run), static_cast<ul>(h.code_bytes));
}

} // namespace

void print_load_report(const flash_store& flash, const reloc::app_instance& app,
                       const reloc::load_info& load, const load_report_env& env) noexcept {
    if (!env.write || !app.active || !app.hdr) return;
    const auto& h = *app.hdr;

    say(env, "[load] app %s: %s\n", app.name, link_text(!app.cache_hit));
    code(env, h);
    if (h.data_bytes == 0u) {
        say(env, "    data   none\n");
    } else {
        const auto at = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(app.sram_globals));
        say(env, "    data   %s 0x%08lX, %lu bytes (real = virtual)\n",
            global_mem().is_ext(app.sram_globals) ? "PSRAM" : "SRAM", static_cast<ul>(at),
            static_cast<ul>(h.data_bytes));
    }
    for (uint32_t m = 0u; m < h.data_map_count && m < reloc::kMaxAppDataMaps; ++m) {
        virtual_data(env, app.tlb_space, "data used by libs:", h.data_map_va[m], h.data_map_bytes[m],
                     flash.xip_run_addr(app.extent_off + h.data_map_off[m]));
    }

    uint32_t hits = app.cache_hit ? 1u : 0u;
    for (uint32_t a = 0u; a < app.nlibs; ++a) {
        const auto& sh     = *app.libs[a];
        const bool  linked = ((load.linked_libs >> a) & 1u) != 0u;
        if (!linked) ++hits;
        say(env, "[load] lib %s: %s\n", sh.name(), link_text(linked));
        code(env, *sh.hdr);
        if (sh.hdr->share_bytes == 0u) {
            say(env, "    data   none\n");
        } else {
            virtual_data(env, app.tlb_space, "data  ", sh.hdr->data_run, sh.hdr->share_bytes,
                         flash.xip_run_addr(sh.extent_off + sh.hdr->template_off));
        }
    }

    const auto& l = load;
    say(env, "[load] caches used by this load:\n");
    say(env, "    Flash, linked copies    %lu of %lu found\n", static_cast<ul>(hits), static_cast<ul>(app.nlibs + 1u));
    if (l.card_cache_bytes > 0u) {
        say(env, "    SD card sectors         %lu KB in %s: %lu found, %lu read from the card\n",
            static_cast<ul>(l.card_cache_bytes / 1024u), l.card_cache_ext ? "PSRAM" : "SRAM",
            static_cast<ul>(l.card_hits), static_cast<ul>(l.card_reads));
    }
    say(env, "    symbol database         %lu of %lu names found\n", static_cast<ul>(l.db_hits),
        static_cast<ul>(l.db_lookups));
    say(env, "  caches used when it runs:\n");
    if (env.xip_cache_kb > 0u) {
        say(env, "    XIP cache of the chip   %lu KB, for code in the Flash and for PSRAM\n",
            static_cast<ul>(env.xip_cache_kb));
    }
    say(env, "    software TLB            %lu entries for each core, for virtual data\n",
        static_cast<ul>(env.tlb_entries));
}

void print_ambiguous(const reloc::ambiguity& w) noexcept {
    const bool app = w.user_kind == flash_kind::app;
    std::printf("[agy] warning: '%s'", w.symbol);
    if (w.more > 0u) std::printf(" and %lu more", static_cast<ul>(w.more));
    if (w.other[0] == '\0') {
        std::printf(" in '%s' and in the app itself: '%s' uses '%s'\n", w.used, w.user, w.used);
        return;
    }
    std::printf(" in '%s' and '%s': '%s' uses '%s'. To choose, %sname one in ( )\n", w.used, w.other, w.user, w.used,
                app ? "" : "flash-clear, then ");
}

} // namespace agy
