// Enumerate readable virtual-memory regions on desktop Windows and UWP.
#include <windows.h>

#include "platform.h"

// The committed, readable runs of [addr, addr + n): Linux lists the pages that hold data (PAGEMAP_SCAN), Windows has
// no such query, but the guest's memory is committed when first touched (plat_mem_lazy_hook), so a committed page is
// one the game or the runtime used. A committed page never written reads as zeros, as a Linux page never touched. It
// lets frame capture (gfx/cap) enumerate readable backing on Windows.
uint64_t plat_mem_populated(uint64_t addr, uint64_t n, uint64_t (*runs)[2], uint64_t max) {
    if (!n || !max) return 0;
    if (!runs || n > UINT64_MAX - addr) return UINT64_MAX;
    uint64_t got = 0;
    uint64_t end = addr + n;
    for (uint64_t at = addr; at < end;) {
        MEMORY_BASIC_INFORMATION region;
        if (!VirtualQuery((void *)(uintptr_t)at, &region, sizeof region)) return UINT64_MAX;
        uint64_t next = (uint64_t)(uintptr_t)region.BaseAddress + region.RegionSize;
        if (next <= at) return UINT64_MAX;
        if (next > end) next = end;
        DWORD protection = region.Protect & 0xff;
        if (region.State == MEM_COMMIT && !(region.Protect & PAGE_GUARD)
            && (protection == PAGE_READWRITE || protection == PAGE_READONLY)) {
            if (got && runs[got - 1][1] == at) {
                runs[got - 1][1] = next;
            } else {
                if (got == max) break;
                runs[got][0] = at;
                runs[got][1] = next;
                ++got;
            }
        }
        at = next;
    }
    return got;
}
