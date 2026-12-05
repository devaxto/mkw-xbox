// UWP implementation of the platform.h data-page primitives.
// Write-watch uses prot_watch (page protection) because VirtualAllocFromApp has
// no MEM_WRITE_WATCH. Faults go through a vectored handler like win32_mem.c.
#include <windows.h>
// UWP SDK headers omit the VEH prototypes; the APIs exist in the Universal CRT/kernelbase.
#ifndef AddVectoredExceptionHandler
WINBASEAPI PVOID WINAPI AddVectoredExceptionHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER Handler);
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform.h"
#include "prot_watch.h"

enum { PG = 4096 };

static void *page_address(uint64_t addr) { return (void *)(uintptr_t)addr; }

static int uwp_pw_protect(uint64_t addr, size_t size, int rw) {
    DWORD old;
    DWORD prot = rw ? PAGE_READWRITE : PAGE_READONLY;
    return VirtualProtectFromApp(page_address(addr), size, prot, &old) != 0;
}

static int uwp_pw_state(uint64_t addr) {
    MEMORY_BASIC_INFORMATION region;
    if (!VirtualQuery(page_address(addr), &region, sizeof region)) return 0;
    if (region.State != MEM_COMMIT) return 0;
    DWORD protection = region.Protect & 0xff;
    return protection == PAGE_READWRITE ? 1 : 0;
}

static void uwp_pw_ensure(void) {
    static volatile LONG done;
    if (!InterlockedExchange(&done, 1)) prot_watch_init(PG, uwp_pw_protect, uwp_pw_state);
}

int plat_mem_reserve(uint64_t addr, uint64_t n, int watch) {
    if (!addr || !n) return 0;
    uwp_pw_ensure();
    void *base = VirtualAllocFromApp(page_address(addr), n, MEM_RESERVE, PAGE_NOACCESS);
    if (!base) return 0;
    if (base != page_address(addr)) {
        VirtualFree(base, 0, MEM_RELEASE);
        return 0;
    }
    if (watch) prot_watch_reserve(addr, n);
    return 1;
}

void *plat_mem_alloc(size_t n) {
    if (!n) return NULL;
    return VirtualAllocFromApp(NULL, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

void plat_mem_census_log(const char *tag) { (void)tag; }

int plat_mem_commit(uint64_t addr, size_t n) {
    if (!addr || !n) return 0;
    int ok = VirtualAllocFromApp(page_address(addr), n, MEM_COMMIT, PAGE_READWRITE) != NULL;
    if (ok) prot_watch_touch(addr, n);
    return ok;
}

int plat_mem_decommit(uint64_t addr, uint64_t n) {
    if (!addr || !n) return 0;
    return VirtualFree(page_address(addr), n, MEM_DECOMMIT) != 0;
}

int plat_mem_protect(uint64_t addr, uint64_t n, int prot) {
    if (!addr || !n || prot < PLAT_PROT_NONE || prot > PLAT_PROT_RW) return 0;
    if (prot == PLAT_PROT_RW) {
        for (uint64_t p = addr; p < addr + n; p += PG) {
            int want = prot_watch_is_armed(p) ? PAGE_READONLY : PAGE_READWRITE;
            DWORD old;
            if (!VirtualProtectFromApp(page_address(p), PG, want, &old)) return 0;
        }
        return 1;
    }
    DWORD old;
    DWORD protection = prot == PLAT_PROT_READ ? PAGE_READONLY : PAGE_NOACCESS;
    return VirtualProtectFromApp(page_address(addr), n, protection, &old) != 0;
}

int plat_mem_drop(uint64_t addr, uint64_t n) {
    (void)addr;
    (void)n;
    return 0;
}
int plat_mem_poke(uint64_t addr, const void *src, size_t n) {
    (void)addr;
    (void)src;
    (void)n;
    return 0;
}
int plat_mem_peek(void *dst, uint64_t addr, size_t n) {
    memcpy(dst, (const void *)(uintptr_t)addr, n);
    return 1;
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

int plat_mem_written_any(uint64_t addr, uint64_t n) {
    return prot_watch_dirty(addr, n);
}

uint64_t plat_mem_written(uint64_t addr, uint64_t n, uint64_t *pages, uint64_t max, int reset) {
    return prot_watch_written(addr, n, pages, max, reset, NULL);
}

size_t plat_mem_watch_page(void) {
    uwp_pw_ensure();
    return PG;
}

static int (*fault_hook)(uint64_t addr);
static int (*lazy_hook)(uint64_t addr, int write);
static int (*watch_fn)(uint64_t addr, uint64_t rip);

static LONG CALLBACK fault_veh(EXCEPTION_POINTERS *ep) {
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t addr = (uint64_t)er->ExceptionInformation[1];
    ULONG_PTR kind = er->ExceptionInformation[0];
    if (kind <= 1 && lazy_hook && lazy_hook(addr, kind == 1)) return EXCEPTION_CONTINUE_EXECUTION;
    if (kind == 1 && prot_watch_fault(addr)) return EXCEPTION_CONTINUE_EXECUTION;
    if (kind != 1) return EXCEPTION_CONTINUE_SEARCH;
    if (watch_fn && watch_fn(addr, (uint64_t)ep->ContextRecord->Rip)) return EXCEPTION_CONTINUE_EXECUTION;
    return fault_hook && fault_hook(addr) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

static void fault_install(void) {
    static volatile LONG done;
    if (!InterlockedExchange(&done, 1)) AddVectoredExceptionHandler(1, fault_veh);
}

_Thread_local int plat_fault_write;
_Thread_local uint64_t plat_fault_pc, plat_fault_ret;

void plat_mem_lazy_hook(int (*fn)(uint64_t addr, int write)) {
    lazy_hook = fn;
    fault_install();
}
void plat_mem_fault_hook(int (*fn)(uint64_t addr)) {
    fault_hook = fn;
    fault_install();
}
void plat_mem_watch_hook(int (*fn)(uint64_t addr, uint64_t rip)) {
    watch_fn = fn;
    fault_install();
}

void plat_mem_thaw_hook(void (*fn)(uint64_t addr, size_t n)) { (void)fn; }
void plat_mem_early_hold_hook(void (*fn)(uint64_t addr, size_t n)) { (void)fn; }
void plat_mem_frozen_hook(int (*fn)(uint64_t addr)) { (void)fn; }
void plat_mem_frozen_ms_hook(uint32_t (*fn)(uint64_t addr)) { (void)fn; }

void plat_mem_name(const void *p, size_t n, const char *name) {
    (void)p;
    (void)n;
    (void)name;
}
void plat_mem_info(float *used_mb, float *total_mb, float *proc_mb) {
    if (used_mb) *used_mb = 0;
    if (total_mb) *total_mb = 0;
    if (proc_mb) *proc_mb = 0;
}
int64_t plat_mem_resident(const void *p, size_t n) {
    (void)p;
    (void)n;
    return -1;
}
int plat_mem_replace_anon(uint64_t addr, uint64_t n) {
    (void)addr;
    (void)n;
    return 0;
}
int plat_mem_guest_slab_mode(int on) {
    (void)on;
    return -1;
}
void plat_mem_guest_slab_trim(void) {}
uint64_t plat_mem_release_backing(uint64_t addr, uint64_t size, PlatBackingDiscarded discarded) {
    (void)addr;
    (void)size;
    (void)discarded;
    return 0;
}
uint64_t plat_mem_release_zero_backing(uint64_t addr, uint64_t size) {
    (void)addr;
    (void)size;
    return 0;
}
int plat_mem_readable(uint64_t addr, uint64_t n) {
    for (uint64_t a = addr, end = addr + n; a < end || a == addr;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(page_address(a), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return 0;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
        a = (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (a >= end) return 1;
    }
    return 1;
}
uint64_t plat_mem_write_watch_faults(int reset) { return prot_watch_faults(reset); }
uint64_t plat_mem_write_watch_repeats(int reset) { return prot_watch_repeat_faults(reset); }
int plat_mem_watch_info(uint64_t addr) { return prot_watch_page_info(addr); }
void plat_mem_gpu_import(uint64_t addr, size_t n, int on) { prot_watch_gpu_import(addr, n, on); }

size_t plat_mem_early_page_size(void) { return PG; }
int plat_mem_back(uint64_t addr, size_t n) {
    (void)addr;
    (void)n;
    return 1;
}
int plat_mem_back_hold(uint64_t addr, size_t n) {
    (void)addr;
    (void)n;
    return 1;
}
void plat_mem_back_release(uint64_t addr, size_t n) {
    (void)addr;
    (void)n;
}
int plat_mem_read(uint64_t addr, void *out, size_t n) {
    memcpy(out, (const void *)(uintptr_t)addr, n);
    return 1;
}
uint64_t plat_mem_dmem_avail(void) { return UINT64_MAX; }
uint64_t plat_mem_dmem_free_total(void) { return UINT64_MAX; }
int plat_mem_dmem_zone_mode(int on) {
    (void)on;
    return -1;
}
void *plat_aligned_alloc(size_t size, size_t align) { return _aligned_malloc(size, align); }
void plat_aligned_free(void *p) { _aligned_free(p); }

static void (*crash_fn)(const PlatCrash *c);
void plat_crash_hook(void (*fn)(const PlatCrash *c)) { crash_fn = fn; }
int plat_shadow_stack(void) { return -1; }
void plat_reexec(void) {
    // UWP cannot CreateProcess the package the way desktop does; fail loudly.
    fprintf(stderr, "FATAL: plat_reexec is unavailable under UWP\n");
    ExitProcess(70);
}
int plat_guard_run(void (*fn)(void *arg), void *arg, PlatCrash *why) {
    (void)why;
    fn(arg);
    return 1;
}
void plat_guard_fault(int sig, uintptr_t rip, int access, uint64_t addr) {
    (void)sig;
    (void)rip;
    (void)access;
    (void)addr;
}
