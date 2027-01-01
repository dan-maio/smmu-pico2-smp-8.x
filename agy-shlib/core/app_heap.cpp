#include "app_heap.hpp"
#include "mem_mgr.hpp"
#include "../loader/agy_reloc.hpp"

#include <cstddef>

namespace agy {

namespace {

// A chunk: this header, then blocks without gaps up to its end. Places inside a
// chunk are offsets from its start; 0 = none.
struct chunk {
    chunk*   next;
    uint32_t bytes;
    uint32_t free_list; ///< First free block
    uint32_t used;      ///< Blocks in use
    uint32_t reserved;
};
struct block {
    uint32_t size;      ///< With this header; bit 0 = in use
    uint32_t prev;      ///< The block before it in memory
};
struct links { uint32_t next, prev; }; ///< In a free block, after its header

// What malloc and new promise: 8 bytes on Arm, 16 on RISC-V. Each block's size is
// a multiple of it, and the first one starts so that its memory is aligned.
constexpr uint32_t kAlign = alignof(std::max_align_t);
constexpr uint32_t kHead  = sizeof(block);
constexpr uint32_t kFirst = ((sizeof(chunk) + kHead + kAlign - 1u) & ~(kAlign - 1u)) - kHead;
constexpr uint32_t kMin   = kHead + sizeof(links);
constexpr uint32_t kGrow  = 8192u;

struct exit_node { exit_node* next; void (*fn)(void*); void* obj; };

struct heap {
    const void* space;
    chunk*      chunks;
    chunk*      first;  ///< The loader's block
    exit_node*  exits;
    uint32_t    used_bytes;
};

heap s_heaps[reloc::kMaxActiveApps]{};
void (*s_lock)()   = nullptr;
void (*s_unlock)() = nullptr;

struct guard {
    guard() noexcept { if (s_lock) s_lock(); }
    ~guard() noexcept { if (s_unlock) s_unlock(); }
};

block* blk(chunk* c, uint32_t at) noexcept { return reinterpret_cast<block*>(reinterpret_cast<uint8_t*>(c) + at); }
links* lnk(chunk* c, uint32_t at) noexcept { return reinterpret_cast<links*>(reinterpret_cast<uint8_t*>(c) + at + kHead); }

void list_add(chunk* c, uint32_t at) noexcept {
    lnk(c, at)->prev = 0u;
    lnk(c, at)->next = c->free_list;
    if (c->free_list) lnk(c, c->free_list)->prev = at;
    c->free_list = at;
}
void list_remove(chunk* c, uint32_t at) noexcept {
    const links l = *lnk(c, at);
    if (l.prev) lnk(c, l.prev)->next = l.next; else c->free_list = l.next;
    if (l.next) lnk(c, l.next)->prev = l.prev;
}

chunk* make_chunk(void* mem, uint32_t bytes) noexcept {
    if (!mem || bytes < kFirst + kMin) return nullptr;
    bytes = kFirst + ((bytes - kFirst) & ~(kAlign - 1u));
    if (bytes < kFirst + kMin) return nullptr;
    auto* c = static_cast<chunk*>(mem);
    *c = chunk{nullptr, bytes, 0u, 0u, 0u};
    *blk(c, kFirst) = block{bytes - kFirst, 0u};
    list_add(c, kFirst);
    return c;
}

heap* find(const void* space) noexcept {
    if (!space) return nullptr;
    for (auto& h : s_heaps) if (h.space == space) return &h;
    return nullptr;
}

void* take(heap& h, chunk* c, uint32_t need) noexcept {
    for (uint32_t at = c->free_list; at; at = lnk(c, at)->next) {
        block* b = blk(c, at);
        if (b->size < need) continue;
        list_remove(c, at);
        if (b->size - need >= kMin) {
            const uint32_t rest = at + need;
            *blk(c, rest) = block{b->size - need, at};
            if (rest + blk(c, rest)->size < c->bytes) blk(c, rest + blk(c, rest)->size)->prev = rest;
            list_add(c, rest);
            b->size = need;
        }
        h.used_bytes += b->size;
        b->size |= 1u;
        ++c->used;
        return reinterpret_cast<uint8_t*>(b) + kHead;
    }
    return nullptr;
}

void* alloc_l(heap& h, size_t n) noexcept {
    if (n > 0x7FFFFFF0u) return nullptr;
    uint32_t need = (static_cast<uint32_t>(n) + kHead + kAlign - 1u) & ~(kAlign - 1u);
    if (need < kMin) need = kMin;
    for (chunk* c = h.chunks; c; c = c->next) {
        if (void* p = take(h, c, need)) return p;
    }
    // A new chunk; if memory is short, only as much as is needed now.
    const uint32_t least = kFirst + need;
    uint32_t       bytes = least < kGrow ? kGrow : least;
    void*          mem   = global_mem().alloc(bytes, kAlign, mem_tier::any);
    if (!mem && bytes > least) mem = global_mem().alloc(bytes = least, kAlign, mem_tier::any);
    chunk* c = make_chunk(mem, bytes);
    if (!c) return nullptr;
    c->next  = h.chunks;
    h.chunks = c;
    return take(h, c, need);
}

bool free_l(heap& h, void* p) noexcept {
    const auto a = reinterpret_cast<uintptr_t>(p);
    for (chunk** pc = &h.chunks; *pc; pc = &(*pc)->next) {
        chunk* c = *pc;
        const auto base = reinterpret_cast<uintptr_t>(c);
        if (a < base + kFirst + kHead || a >= base + c->bytes) continue;
        uint32_t at = static_cast<uint32_t>(a - base) - kHead;
        block*   b  = blk(c, at);
        if (!(b->size & 1u)) return true; // Freed twice: nothing to do.
        b->size &= ~1u;
        h.used_bytes -= b->size;
        --c->used;
        const uint32_t after = at + b->size;
        if (after < c->bytes && !(blk(c, after)->size & 1u)) {
            list_remove(c, after);
            b->size += blk(c, after)->size;
        }
        if (at != kFirst && !(blk(c, b->prev)->size & 1u)) {
            const uint32_t before = b->prev;
            list_remove(c, before);
            blk(c, before)->size += b->size;
            at = before;
        }
        const uint32_t end = at + blk(c, at)->size;
        if (end < c->bytes) blk(c, end)->prev = at;
        list_add(c, at);
        if (c->used == 0u && c != h.first) {
            *pc = c->next;
            global_mem().free(c);
        }
        return true;
    }
    return false;
}

} // namespace

void app_heap_set_lock(void (*lock)(), void (*unlock)()) noexcept {
    s_lock   = lock;
    s_unlock = unlock;
}

bool app_heap_open(const void* space, void* first, uint32_t bytes) noexcept {
    guard g;
    if (!space || find(space)) return false;
    for (auto& h : s_heaps) {
        if (h.space) continue;
        h = heap{space, nullptr, nullptr, nullptr, 0u};
        h.chunks = h.first = make_chunk(first, bytes);
        return true;
    }
    return false;
}

void app_heap_close(const void* space) noexcept {
    guard g;
    heap* h = find(space);
    if (!h) return;
    for (chunk* c = h->chunks; c;) {
        chunk* next = c->next;
        if (c != h->first) global_mem().free(c);
        c = next;
    }
    *h = heap{};
}

void* app_heap_alloc(const void* space, size_t bytes) noexcept {
    {
        guard g;
        if (heap* h = find(space)) return alloc_l(*h, bytes);
    }
    return global_mem().alloc(bytes ? bytes : kAlign, kAlign, mem_tier::any);
}

void app_heap_free(void* p) noexcept {
    if (!p) return;
    {
        guard g;
        for (auto& h : s_heaps) if (h.space && free_l(h, p)) return;
    }
    global_mem().free(p);
}

uint32_t app_heap_used(const void* space) noexcept {
    guard g;
    const heap* h = find(space);
    return h ? h->used_bytes : 0u;
}

bool app_heap_atexit(const void* space, void (*fn)(void*), void* obj) noexcept {
    guard g;
    heap* h = find(space);
    auto* n = h ? static_cast<exit_node*>(alloc_l(*h, sizeof(exit_node))) : nullptr;
    if (!n) return false;
    *n = exit_node{h->exits, fn, obj};
    h->exits = n;
    return true;
}

void app_heap_run_atexit(const void* space) noexcept {
    for (;;) {
        exit_node n{};
        {
            guard g;
            heap* h = find(space);
            if (!h || !h->exits) return;
            n = *h->exits;
            void* node = h->exits;
            h->exits = n.next;
            (void)free_l(*h, node);
        }
        if (n.fn) n.fn(n.obj); // Without the lock: it frees memory.
    }
}

} // namespace agy
