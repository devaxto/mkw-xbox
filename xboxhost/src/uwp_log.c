// Minimal log helpers normally provided by runtime/core/boot/main.c.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

#include "host.h"
#include "platform/platform.h"
#include "sha256.h"

static char log_path[PLAT_PATH_MAX];
static HANDLE log_file = INVALID_HANDLE_VALUE;
unsigned rt_trace;

void uwp_log_set_path(char const *path) {
    if (!path || !*path) return;
    snprintf(log_path, sizeof log_path, "%s", path);
    if (log_file != INVALID_HANDLE_VALUE) {
        CloseHandle(log_file);
        log_file = INVALID_HANDLE_VALUE;
    }
    wchar_t wpath[PLAT_PATH_MAX];
    MultiByteToWideChar(CP_UTF8, 0, log_path, -1, wpath, PLAT_PATH_MAX);
    log_file = CreateFile2(wpath, GENERIC_WRITE, FILE_SHARE_READ, CREATE_ALWAYS, NULL);
}

static void log_write(char const *p, size_t n) {
    if (!p || !n) return;
    if (log_file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(log_file, p, (DWORD)n, &written, NULL);
    }
    fwrite(p, 1, n, stderr);
}

void rt_log_flush(void) {
    if (log_file != INVALID_HANDLE_VALUE) FlushFileBuffers(log_file);
    fflush(stderr);
}

void rt_log_raw(const char *p, size_t n) { log_write(p, n); }

void rt_logf(const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) log_write(buf, (size_t)(n < (int)sizeof buf ? n : (int)sizeof buf - 1));
}

void rt_vlogf(const char *fmt, va_list ap) {
    char buf[2048];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    if (n > 0) log_write(buf, (size_t)(n < (int)sizeof buf ? n : (int)sizeof buf - 1));
}

void rt_log(const char *fmt, ...) {
    log_write("[host] ", 7);
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) log_write(buf, (size_t)(n < (int)sizeof buf ? n : (int)sizeof buf - 1));
    log_write("\n", 1);
}

void rt_log_slow_stats(uint64_t *n, uint64_t *ns, uint64_t *max) {
    if (n) *n = 0;
    if (ns) *ns = 0;
    if (max) *max = 0;
}

const char *rt_log_path(void) {
    if (!log_path[0]) snprintf(log_path, sizeof log_path, "mkw.log");
    return log_path;
}

void rt_sha256(const void *p, size_t n, uint8_t out[32]) { sha256(p, n, out); }

uint64_t rt_ticks_real(void) { return plat_now_ns() / 100; }
uint64_t rt_ticks(void) { return rt_ticks_real(); }

void rt_udf(Cpu *c, uint64_t pc) {
    (void)c;
    rt_fatal("undefined instruction at %#llx", (unsigned long long)pc);
}
