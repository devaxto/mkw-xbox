// On-device smoke of runtime/platform/uwp_mem.c (+ win32_mem_scan.c) under MKW_UWP_NATIVE.
#include <stdio.h>
#include <string.h>
#include <windows.h>

#include "platform.h"

// Desktop guest placement from recomp/layout.py (module / kernel / hostfn bases).
// Keep these as uint64_t constants — a C enum truncates above 32-bit.
static uint64_t const kGuestModuleBase = 0x7000000000ull;
static uint64_t const kGuestKernelBase = 0x7010000000ull;
static uint64_t const kGuestHostfnBase = 0x7020000000ull;
static size_t const kGuestProbeSpan = 2u << 20;  // 2 MiB, layout ALIGN

static int try_reserve(uint64_t base, size_t span, char *line, size_t cap, char const *tag) {
    if (!plat_mem_reserve(base, span, 0)) {
        snprintf(line, cap, "guest_%s_reserve=fail win32=%lu\n", tag, GetLastError());
        return 0;
    }
    uint64_t end = 0;
    int const state = plat_mem_state(base, base + span, &end);
    VirtualFree((void *)(uintptr_t)base, 0, MEM_RELEASE);
    if (state != PLAT_MEM_RESERVED || end != base + span) {
        snprintf(line, cap, "guest_%s_reserve=bad_state state=%d end=0x%llx\n", tag, state,
                 (unsigned long long)end);
        return 0;
    }
    snprintf(line, cap, "guest_%s_reserve=ok base=0x%llx span=%zu\n", tag, (unsigned long long)base, span);
    return 1;
}

int uwp_guest_layout_smoke(char *out, size_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;
    char line[192];
    size_t used = 0;
    int ok = 1;
    struct {
        uint64_t base;
        char const *tag;
    } const windows[] = {
        {kGuestModuleBase, "module"},
        {kGuestKernelBase, "kernel"},
        {kGuestHostfnBase, "hostfn"},
    };
    used += (size_t)snprintf(out + used, cap - used,
                             "guest_layout_profile=desktop\n"
                             "guest_commit_budget_bytes=5368709120\n");
    for (size_t i = 0; i < sizeof windows / sizeof windows[0]; ++i) {
        if (!try_reserve(windows[i].base, kGuestProbeSpan, line, sizeof line, windows[i].tag)) ok = 0;
        used += (size_t)snprintf(out + used, cap > used ? cap - used : 0, "%s", line);
        if (used >= cap) break;
    }
    snprintf(out + used, cap > used ? cap - used : 0, "guest_layout_smoke=%s\n", ok ? "ok" : "fail");
    return ok;
}

static PlatMutex g_lock = PLAT_MUTEX_INIT;
static PlatCond g_changed = PLAT_COND_INIT;
static uint32_t g_worker_id;
static int g_exiting;

static void sync_worker(void *arg) {
    (void)arg;
    plat_mutex_lock(&g_lock);
    g_worker_id = plat_thread_id();
    plat_cond_broadcast(&g_changed);
    while (!g_exiting) plat_cond_wait(&g_changed, &g_lock);
    plat_mutex_unlock(&g_lock);
}

// Probe a Switch 2 .nup dump: magic, size, layered title id/version (TOC only — no zstd).
static int probe_nup(char const *path, char *line, size_t cap) {
    if (!plat_file_exists(path)) {
        snprintf(line, cap, "dump_try=%s missing\n", path);
        return 0;
    }
    int64_t size = plat_file_size(path);
    PlatFile *file = plat_file_open(path);
    if (!file) {
        snprintf(line, cap, "dump_try=%s open_fail\n", path);
        return 0;
    }
    uint8_t head[12] = {0};
    int64_t got = plat_file_pread(file, head, sizeof head, 0);
    if (got != (int64_t)sizeof head || memcmp(head, "NUP\x01", 4) != 0) {
        plat_file_close(file);
        snprintf(line, cap, "dump_try=%s not_nup size=%lld\n", path, (long long)size);
        return 0;
    }
    uint32_t toc = 0;
    memcpy(&toc, head + 8, 4);
    uint8_t th[0x30] = {0};
    got = plat_file_pread(file, th, sizeof th, toc);
    if (got != (int64_t)sizeof th || memcmp(th, "TOC\x01", 4) != 0) {
        plat_file_close(file);
        snprintf(line, cap, "dump_try=%s bad_toc\n", path);
        return 0;
    }
    uint32_t nt = 0;
    memcpy(&nt, th + 4, 4);
    if (!nt || nt > 16) {
        plat_file_close(file);
        snprintf(line, cap, "dump_try=%s bad_title_count=%u\n", path, nt);
        return 0;
    }
    // Titles at TOC+0x30, 0x40 bytes each: u64 id, …, u32 version at +0x14.
    uint8_t title[0x40] = {0};
    uint64_t bestId = 0;
    uint32_t bestVer = 0;
    for (uint32_t i = 0; i < nt; ++i) {
        got = plat_file_pread(file, title, sizeof title, (uint64_t)toc + 0x30 + (uint64_t)i * 0x40);
        if (got != (int64_t)sizeof title) {
            plat_file_close(file);
            snprintf(line, cap, "dump_try=%s title_read_fail\n", path);
            return 0;
        }
        uint64_t id = 0;
        uint32_t ver = 0;
        memcpy(&id, title, 8);
        memcpy(&ver, title + 0x14, 4);
        if (ver >= bestVer) {
            bestVer = ver;
            bestId = id;
        }
    }
    plat_file_close(file);
    snprintf(line, cap,
             "dump_path=%s\n"
             "dump_bytes=%lld\n"
             "dump_titles=%u\n"
             "dump_title_id=%016llx\n"
             "dump_version=%u\n"
             "dump_nup=ok\n",
             path, (long long)size, nt, (unsigned long long)bestId, bestVer);
    return 1;
}

int uwp_dump_smoke(char const *local_dir, char *out, size_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;
    char candidates[4][520];
    int n = 0;
    if (local_dir && *local_dir) {
        snprintf(candidates[n++], sizeof candidates[0], "%s\\mkw.nup", local_dir);
        snprintf(candidates[n++], sizeof candidates[0],
                 "%s\\Mario Kart World + Update 1.8.0.nup", local_dir);
    }
    // DevelopmentFiles copy from tools/xbox/push-game.ps1 (needs readable path on Dev Mode Game).
    snprintf(candidates[n++], sizeof candidates[0], "D:\\DevelopmentFiles\\mkw\\mkw.nup");
    snprintf(candidates[n++], sizeof candidates[0], "\\\\?\\D:\\DevelopmentFiles\\mkw\\mkw.nup");

    char line[640];
    size_t used = 0;
    used += (size_t)snprintf(out + used, cap - used, "dump_search=1\n");
    for (int i = 0; i < n; ++i) {
        if (probe_nup(candidates[i], line, sizeof line)) {
            used += (size_t)snprintf(out + used, cap > used ? cap - used : 0, "%s", line);
            return 1;
        }
        used += (size_t)snprintf(out + used, cap > used ? cap - used : 0, "%s", line);
        if (used >= cap) break;
    }
    snprintf(out + used, cap > used ? cap - used : 0, "dump_nup=missing\n");
    return 0;
}

int uwp_fs_smoke(char const *local_dir, char *out, size_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;
    if (!local_dir || !*local_dir) {
        snprintf(out, cap, "uwp_fs_smoke=fail_no_dir\n");
        return 0;
    }
    char path[520];
    char tmp[540];
    int const n = snprintf(path, sizeof path, "%s\\uwp-fs-smoke.bin", local_dir);
    if (n <= 0 || (size_t)n >= sizeof path) {
        snprintf(out, cap, "uwp_fs_smoke=fail_path\n");
        return 0;
    }
    static char const payload[] = "mkw-uwp-fs-ok";
    plat_file_delete(path);
    if (!plat_file_write(path, payload, sizeof payload - 1)) {
        snprintf(out, cap, "uwp_fs_smoke=fail_write\n");
        return 0;
    }
    if (!plat_file_exists(path) || plat_file_size(path) != (int64_t)(sizeof payload - 1)) {
        plat_file_delete(path);
        snprintf(out, cap, "uwp_fs_smoke=fail_meta\n");
        return 0;
    }
    PlatFile *file = plat_file_open(path);
    if (!file) {
        plat_file_delete(path);
        snprintf(out, cap, "uwp_fs_smoke=fail_open\n");
        return 0;
    }
    char buf[32] = {0};
    int64_t got = plat_file_pread(file, buf, sizeof buf, 0);
    plat_file_close(file);
    if (got != (int64_t)(sizeof payload - 1) || memcmp(buf, payload, sizeof payload - 1) != 0) {
        plat_file_delete(path);
        snprintf(out, cap, "uwp_fs_smoke=fail_read\n");
        return 0;
    }
    snprintf(tmp, sizeof tmp, "%s\\uwp-fs-smoke-atomic.bin", local_dir);
    if (!plat_file_write_atomic(tmp, payload, sizeof payload - 1) || !plat_file_exists(tmp)) {
        plat_file_delete(path);
        plat_file_delete(tmp);
        snprintf(out, cap, "uwp_fs_smoke=fail_atomic\n");
        return 0;
    }
    plat_file_delete(path);
    plat_file_delete(tmp);
    snprintf(out, cap, "uwp_fs_smoke=ok\n");
    return 1;
}

int uwp_sync_smoke(char *out, size_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;
    if (!plat_counter_hz() || !plat_cpu_count()) {
        snprintf(out, cap, "uwp_sync_smoke=fail_clock\n");
        return 0;
    }
    uint64_t now = plat_now_ns();
    plat_wait_ns(2000000);
    if (plat_now_ns() - now < 2000000) {
        snprintf(out, cap, "uwp_sync_smoke=fail_wait\n");
        return 0;
    }

    g_worker_id = 0;
    g_exiting = 0;
    PlatThread *thread = plat_thread_new(sync_worker, NULL, "uwp-sync-smoke");
    if (!thread) {
        snprintf(out, cap, "uwp_sync_smoke=fail_thread\n");
        return 0;
    }
    plat_mutex_lock(&g_lock);
    while (!g_worker_id && plat_cond_wait_ns(&g_changed, &g_lock, 2000000000)) {
    }
    int const ok = g_worker_id && g_worker_id != plat_thread_id();
    g_exiting = 1;
    plat_cond_signal(&g_changed);
    plat_mutex_unlock(&g_lock);
    plat_thread_join(thread);
    if (!ok) {
        snprintf(out, cap, "uwp_sync_smoke=fail_worker\n");
        return 0;
    }
    snprintf(out, cap, "uwp_sync_smoke=ok\nuwp_sync_cpus=%u\n", plat_cpu_count());
    return 1;
}

int uwp_plat_smoke(char *out, size_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;

    SYSTEM_INFO system;
    GetSystemInfo(&system);
    size_t page = system.dwPageSize;
    size_t span = system.dwAllocationGranularity;
    if (!page || span / page < 4) {
        snprintf(out, cap, "uwp_plat_smoke=fail_page_size\n");
        return 0;
    }

    void *candidate = VirtualAllocFromApp(NULL, span, MEM_RESERVE, PAGE_NOACCESS);
    if (!candidate) {
        snprintf(out, cap, "uwp_plat_smoke=fail_probe_reserve win32=%lu\n", GetLastError());
        return 0;
    }
    if (!VirtualFree(candidate, 0, MEM_RELEASE)) {
        snprintf(out, cap, "uwp_plat_smoke=fail_probe_free win32=%lu\n", GetLastError());
        return 0;
    }
    uint64_t base = (uint64_t)(uintptr_t)candidate;
    uint64_t end = 0;

    if (plat_mem_reserve(base, span, 1)) goto fail;
    if (plat_mem_reserve(base + 1, page, 0)) goto fail;
    if (!plat_mem_reserve(base, span, 0)) goto fail;
    if (plat_mem_reserve(base, span, 0)) goto fail;
    if (plat_mem_state(base, base + span, &end) != PLAT_MEM_RESERVED || end != base + span) goto fail;
    if (!plat_mem_commit(base, page * 2)) goto fail;

    unsigned char *data = (unsigned char *)candidate;
    if (data[0] != 0 || data[page] != 0) goto fail;
    data[0] = 0x3c;
    data[page] = 0xa5;
    if (!plat_mem_protect(base, page, PLAT_PROT_READ)) goto fail;
    if (plat_mem_state(base, base + span, &end) != PLAT_PROT_READ || end != base + page) goto fail;
    if (data[0] != 0x3c) goto fail;
    if (!plat_mem_commit(base + page * 3, page)) goto fail;

    uint64_t runs[2][2];
    if (plat_mem_populated(base + 3, span - 3, runs, 1) != 1) goto fail;
    if (runs[0][0] != base + 3 || runs[0][1] != base + page * 2) goto fail;
    if (plat_mem_populated(base, span, runs, 2) != 2) goto fail;
    if (runs[0][0] != base || runs[0][1] != base + page * 2) goto fail;
    if (runs[1][0] != base + page * 3 || runs[1][1] != base + page * 4) goto fail;
    if (plat_mem_populated(UINT64_MAX - 1, 4, runs, 2) != UINT64_MAX) goto fail;

    if (!plat_mem_protect(base, page, PLAT_PROT_NONE)) goto fail;
    if (!plat_mem_decommit(base, page)) goto fail;
    if (plat_mem_state(base, base + span, &end) != PLAT_MEM_RESERVED || end != base + page) goto fail;
    if (!plat_mem_commit(base, page)) goto fail;
    if (data[0] != 0 || data[page] != 0xa5) goto fail;
    if (!VirtualFree(candidate, 0, MEM_RELEASE)) goto fail;

    void *scratch = plat_mem_alloc(page);
    if (!scratch || *(unsigned char *)scratch != 0) goto fail;
    VirtualFree(scratch, 0, MEM_RELEASE);

    snprintf(out, cap,
             "uwp_plat_smoke=ok\n"
             "uwp_plat_page_bytes=%zu\n"
             "uwp_plat_granularity_bytes=%zu\n",
             page, span);
    return 1;

fail:
    VirtualFree(candidate, 0, MEM_RELEASE);
    snprintf(out, cap, "uwp_plat_smoke=fail win32=%lu\n", GetLastError());
    return 0;
}
