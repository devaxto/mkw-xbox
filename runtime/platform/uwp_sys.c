// UWP process/sys pieces of platform.h that win32_sys.c cannot compile under
// WINAPI_FAMILY_APP (Shell, desktop IPC, PDH). Enough for MKW_GPU=null boot.
#include <windows.h>
#include <bcrypt.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform.h"

int plat_setenv(const char *name, const char *value) {
    return _putenv_s(name, value ? value : "") == 0;
}

size_t plat_getenv(const char *name, char *out, size_t cap) {
    const char *v = getenv(name);
    if (!v) {
        if (out && cap) out[0] = 0;
        return 0;
    }
    size_t n = strlen(v);
    if (out && cap) {
        size_t copy = n + 1 < cap ? n : cap - 1;
        if (cap) {
            memcpy(out, v, copy);
            out[copy] = 0;
        }
    }
    return n;
}

void plat_exit(int code) { ExitProcess((UINT)code); }

uint32_t plat_process_id(void) { return GetCurrentProcessId(); }
int plat_process_alive(uint32_t pid) {
    (void)pid;
    return 0;
}
uint64_t plat_process_uptime_ns(void) {
    FILETIME creation, exit_t, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit_t, &kernel, &user)) return 0;
    ULARGE_INTEGER c = {.LowPart = creation.dwLowDateTime, .HighPart = creation.dwHighDateTime};
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER n = {.LowPart = now.dwLowDateTime, .HighPart = now.dwHighDateTime};
    return (n.QuadPart - c.QuadPart) * 100ull;
}
uint64_t plat_process_cpu_ns(void) { return 0; }
void plat_process_memory(uint64_t *resident, uint64_t *private_bytes) {
    if (resident) *resident = 0;
    if (private_bytes) *private_bytes = 0;
}

int plat_exe_path(char *out, size_t cap) {
    wchar_t w[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, w, MAX_PATH);
    if (!n || n >= MAX_PATH) return 0;
    return WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) > 0;
}
uintptr_t plat_exe_base(void) { return (uintptr_t)GetModuleHandleW(NULL); }
int plat_module_of(uintptr_t addr, char *name, size_t cap, uintptr_t *base) {
    (void)addr;
    if (name && cap) name[0] = 0;
    if (base) *base = 0;
    return 0;
}

void *plat_lib_open(const char *name) {
    (void)name;
    return NULL;
}
void *plat_lib_sym(void *lib, const char *name) {
    (void)lib;
    (void)name;
    return NULL;
}

int plat_random(void *buf, size_t n) {
    if (!buf || !n) return 0;
    // Linked via bcrypt.lib (windowsapp); wrong GetProcAddress ABI made GetInfo 11 fatal.
    return BCryptGenRandom(NULL, (PUCHAR)buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

uint64_t plat_unix_time_ns(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u = {.LowPart = ft.dwLowDateTime, .HighPart = ft.dwHighDateTime};
    return (u.QuadPart - 116444736000000000ull) * 100ull;
}
void plat_local_time(struct tm *out) {
    time_t t = time(NULL);
    localtime_s(out, &t);
}
int plat_localtime(time_t t, struct tm *out) { return localtime_s(out, &t) == 0; }
int plat_gmtime(time_t t, struct tm *out) { return gmtime_s(out, &t) == 0; }
int plat_time_zone(char *out, size_t cap) {
    if (out && cap) snprintf(out, cap, "UTC");
    return 1;
}
int plat_os_version(char *out, size_t cap) {
    if (out && cap) snprintf(out, cap, "UWP");
    return 1;
}
int plat_user_name(char *out, size_t cap) {
    if (out && cap) snprintf(out, cap, "xbox");
    return 1;
}
const char *plat_user_locale(void) { return "en-US"; }
const char *plat_ui_language(void) { return "en"; }
int plat_temp_dir(char *out, size_t cap) {
    wchar_t w[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, w);
    if (!n) return 0;
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL)) return 0;
    size_t len = strlen(out);
    while (len && (out[len - 1] == '\\' || out[len - 1] == '/')) out[--len] = 0;
    return 1;
}
int plat_stderr_path(char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    return 0;
}
int plat_font_path(const char *lang, char *out, size_t cap) {
    (void)lang;
    if (out && cap) out[0] = 0;
    return 0;
}

int plat_open_url(const char *url) {
    (void)url;
    return 0;
}
int plat_open_folder(const char *path) {
    (void)path;
    return 0;
}
int plat_clipboard_set(const char *utf8) {
    (void)utf8;
    return 0;
}
int plat_desktop_shortcut(const char *name, const char *exe, const char *dir, char *out, size_t cap) {
    (void)name;
    (void)exe;
    (void)dir;
    if (out && cap) out[0] = 0;
    return 0;
}
int plat_url_scheme(const char *scheme, const char *label, const char *exe, const char *arg) {
    (void)scheme;
    (void)label;
    (void)exe;
    (void)arg;
    return 0;
}

void plat_cpu_load(PlatLoad *l, float *total_pct, float *proc_pct, float *temp_c) {
    (void)l;
    if (total_pct) *total_pct = -1;
    if (proc_pct) *proc_pct = -1;
    if (temp_c) *temp_c = -1;
}
void plat_gpu_load(PlatLoad *l, float *load_pct, float *vram_used_mb) {
    (void)l;
    if (load_pct) *load_pct = -1;
    if (vram_used_mb) *vram_used_mb = -1;
}
uint64_t plat_gpu_vram_mib(uint32_t vendor, uint32_t device, const uint8_t *luid) {
    (void)vendor;
    (void)device;
    (void)luid;
    return 0;
}
uint64_t plat_gpu_process_vram_mib(void) { return 0; }

PlatIpc *plat_ipc_open(const char *name) {
    (void)name;
    return NULL;
}
void plat_ipc_close(PlatIpc *c) { (void)c; }
int plat_ipc_send(PlatIpc *c, const void *data, size_t n) {
    (void)c;
    (void)data;
    (void)n;
    return 0;
}
long plat_ipc_recv(PlatIpc *c, void *buf, size_t cap) {
    (void)c;
    (void)buf;
    (void)cap;
    return -1;
}

PlatLoad *plat_load_open(const uint8_t *gpu_luid) {
    (void)gpu_luid;
    return (PlatLoad *)(uintptr_t)1;  // non-NULL sentinel; load queries return -1
}
void plat_load_close(PlatLoad *l) { (void)l; }

int plat_run_self(const char *env_name, const char *env_value, char *out, size_t cap, uint32_t timeout_ms) {
    (void)env_name;
    (void)env_value;
    (void)timeout_ms;
    if (out && cap) out[0] = 0;
    return 0;
}

void plat_heap_stats(uint64_t *in_use, uint64_t *free_bytes, uint64_t *mapped) {
    if (in_use) *in_use = 0;
    if (free_bytes) *free_bytes = 0;
    if (mapped) *mapped = 0;
}
void plat_heap_trim(void) {}
int plat_heap_trim_available(void) { return 1; }
