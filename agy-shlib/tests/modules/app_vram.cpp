// 1 MB of virtual memory, more than the chip's SRAM: written, then read back.
#include "../../examples/agy_rt.h"
int main(int, char**) {
    constexpr uint32_t n = 262144u;
    auto* p = static_cast<uint32_t*>(tlb_vmalloc(n * 4u));
    if (!p) return 1;
    for (uint32_t i = 0u; i < n; i += 16u) p[i] = i * 2654435761u;
    uint32_t bad = 0u;
    for (uint32_t i = 0u; i < n; i += 16u) bad += p[i] != i * 2654435761u;
    tlb_vfree(p);
    return bad ? 2 : 0;
}
