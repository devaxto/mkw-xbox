// UWP implementation of the platform.h data-page primitives.
#include <windows.h>

#include "platform.h"

static void *page_address(uint64_t addr) {
    return (void *)(uintptr_t)addr;
}

int plat_mem_reserve(uint64_t addr, uint64_t n, int watch) {
    if (!addr || !n || watch) return 0;
    void *base = VirtualAllocFromApp(page_address(addr), n, MEM_RESERVE, PAGE_NOACCESS);
    if (!base) return 0;
    // Windows rounds down a misaligned address. The caller requires the exact address.
    if (base == page_address(addr)) return 1;
    VirtualFree(base, 0, MEM_RELEASE);
    return 0;
}

void *plat_mem_alloc(size_t n) {
    if (!n) return NULL;
    return VirtualAllocFromApp(NULL, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

int plat_mem_commit(uint64_t addr, size_t n) {
    if (!addr || !n) return 0;
    return VirtualAllocFromApp(page_address(addr), n, MEM_COMMIT, PAGE_READWRITE) != NULL;
}

int plat_mem_decommit(uint64_t addr, uint64_t n) {
    if (!addr || !n) return 0;
    return VirtualFree(page_address(addr), n, MEM_DECOMMIT) != 0;
}

int plat_mem_protect(uint64_t addr, uint64_t n, int prot) {
    if (!addr || !n || prot < PLAT_PROT_NONE || prot > PLAT_PROT_RW) return 0;
    DWORD old;
    DWORD protection = prot == PLAT_PROT_RW ? PAGE_READWRITE
                        : prot == PLAT_PROT_READ ? PAGE_READONLY : PAGE_NOACCESS;
    return VirtualProtectFromApp(page_address(addr), n, protection, &old) != 0;
}

int plat_mem_state(uint64_t addr, uint64_t limit, uint64_t *end) {
    MEMORY_BASIC_INFORMATION region;
    if (addr >= limit || !VirtualQuery(page_address(addr), &region, sizeof region)) {
        *end = limit;
        return PLAT_MEM_FREE;
    }
    uint64_t next = (uint64_t)(uintptr_t)region.BaseAddress + region.RegionSize;
    *end = next < limit ? next : limit;
    if (region.State == MEM_RESERVE) return PLAT_MEM_RESERVED;
    if (region.State != MEM_COMMIT) return PLAT_MEM_FREE;
    if (region.Protect & PAGE_GUARD) return PLAT_PROT_NONE;
    DWORD protection = region.Protect & 0xff;
    return protection == PAGE_READWRITE ? PLAT_PROT_RW
           : protection == PAGE_READONLY ? PLAT_PROT_READ : PLAT_PROT_NONE;
}
