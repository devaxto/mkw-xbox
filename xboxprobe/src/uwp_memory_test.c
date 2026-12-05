// Run the UWP data-page contract against the Windows host, using synthetic pages.
#include <windows.h>

#include "../../runtime/platform/platform.h"

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "line %d: %s failed (Win32 error %lu)\n", __LINE__, #expr, GetLastError()); \
        return 1; \
    } \
} while (0)

int main(void) {
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    size_t page = system.dwPageSize;
    size_t span = system.dwAllocationGranularity;
    CHECK(page > 0 && span / page >= 4);

    void *candidate = VirtualAllocFromApp(NULL, span, MEM_RESERVE, PAGE_NOACCESS);
    CHECK(candidate != NULL);
    CHECK(VirtualFree(candidate, 0, MEM_RELEASE));
    uint64_t base = (uint64_t)(uintptr_t)candidate;
    uint64_t end;

    CHECK(!plat_mem_reserve(base, span, 1));
    CHECK(!plat_mem_reserve(base + 1, page, 0));
    CHECK(plat_mem_reserve(base, span, 0));
    CHECK(!plat_mem_reserve(base, span, 0));
    CHECK(plat_mem_state(base, base + span, &end) == PLAT_MEM_RESERVED && end == base + span);
    CHECK(!plat_mem_commit(base, 0));
    CHECK(!plat_mem_decommit(base, 0));

    CHECK(plat_mem_commit(base, page * 2));
    unsigned char *data = candidate;
    CHECK(data[0] == 0 && data[page] == 0);
    data[0] = 0x3c;
    data[page] = 0xa5;
    CHECK(plat_mem_protect(base, page, PLAT_PROT_READ));
    CHECK(plat_mem_state(base, base + span, &end) == PLAT_PROT_READ && end == base + page);
    CHECK(data[0] == 0x3c);
    CHECK(plat_mem_commit(base + page * 3, page));
    uint64_t runs[2][2];
    CHECK(plat_mem_populated(base + 3, span - 3, runs, 1) == 1);
    CHECK(runs[0][0] == base + 3 && runs[0][1] == base + page * 2);
    CHECK(plat_mem_populated(base, span, runs, 2) == 2);
    CHECK(runs[0][0] == base && runs[0][1] == base + page * 2);
    CHECK(runs[1][0] == base + page * 3 && runs[1][1] == base + page * 4);
    CHECK(plat_mem_populated(UINT64_MAX - 1, 4, runs, 2) == UINT64_MAX);
    CHECK(plat_mem_state(base + page, base + page + 1, &end) == PLAT_PROT_RW && end == base + page + 1);
    CHECK(plat_mem_protect(base, page, PLAT_PROT_NONE));
    CHECK(plat_mem_state(base, base + span, &end) == PLAT_PROT_NONE && end == base + page);
    CHECK(plat_mem_populated(base, span, runs, 2) == 2 && runs[0][0] == base + page);
    CHECK(plat_mem_decommit(base, page));
    CHECK(plat_mem_state(base, base + span, &end) == PLAT_MEM_RESERVED && end == base + page);
    CHECK(plat_mem_commit(base, page));
    CHECK(data[0] == 0 && data[page] == 0xa5);
    CHECK(VirtualFree(candidate, 0, MEM_RELEASE));

    void *scratch = plat_mem_alloc(page);
    CHECK(scratch && *(unsigned char *)scratch == 0);
    CHECK(VirtualFree(scratch, 0, MEM_RELEASE));
    puts("UWP memory: exact reservation, page states, protection, region scans, and zero-fill passed");
    return 0;
}
