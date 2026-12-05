// UWP host threads, clocks, and synchronization for the platform.h ABI.
#include <windows.h>
#include <limits.h>
#include <process.h>
#include <stdlib.h>
#include <string.h>

#include "platform.h"

_Static_assert(sizeof(PlatMutex) == sizeof(SRWLOCK), "PlatMutex holds an SRW lock");
_Static_assert(sizeof(PlatCond) == sizeof(CONDITION_VARIABLE), "PlatCond holds a condition variable");

typedef struct {
    PlatThreadFn fn;
    void *arg;
} ThreadStart;

static unsigned __stdcall thread_main(void *opaque) {
    ThreadStart start = *(ThreadStart *)opaque;
    free(opaque);
    start.fn(start.arg);
    return 0;
}

PlatThread *plat_thread_new_ex(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    if (!fn) return NULL;
    ThreadStart *start = malloc(sizeof *start);
    if (!start) return NULL;
    *start = (ThreadStart){fn, arg};
    size_t reserve = stack ? stack : PLAT_STACK_DEFAULT;
    if (reserve > UINT_MAX) {
        free(start);
        return NULL;
    }
    HANDLE thread = (HANDLE)_beginthreadex(NULL, (unsigned)reserve, thread_main, start,
                                         STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!thread) {
        free(start);
        return NULL;
    }
    if (name) {
        wchar_t wide[64];
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wide, 64))
            SetThreadDescription(thread, wide);
    }
    return (PlatThread *)thread;
}

PlatThread *plat_thread_new(PlatThreadFn fn, void *arg, const char *name) {
    return plat_thread_new_ex(fn, arg, name, 0);
}

static DWORD timeout_ms(uint64_t ns) {
    if (ns == UINT64_MAX) return INFINITE;
    uint64_t ms = ns / 1000000 + (ns % 1000000 != 0);
    return ms >= INFINITE ? INFINITE - 1 : (DWORD)ms;
}

int plat_thread_join_ns(PlatThread *thread, uint64_t ns) {
    if (WaitForSingleObjectEx((HANDLE)thread, timeout_ms(ns), FALSE) != WAIT_OBJECT_0) return 0;
    CloseHandle((HANDLE)thread);
    return 1;
}

void plat_thread_join(PlatThread *thread) { (void)plat_thread_join_ns(thread, UINT64_MAX); }

void plat_thread_detach(PlatThread *thread) { CloseHandle((HANDLE)thread); }

int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    PlatThread *thread = plat_thread_new_ex(fn, arg, name, stack);
    if (!thread) return 0;
    plat_thread_detach(thread);
    return 1;
}

uint32_t plat_cpu_count(void) {
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    return system.dwNumberOfProcessors;
}

void plat_thread_priority(int prio) { SetThreadPriority(GetCurrentThread(), prio); }
void plat_thread_set_priority(PlatThread *thread, int prio) { SetThreadPriority((HANDLE)thread, prio); }
int plat_thread_priority_get(void) { return GetThreadPriority(GetCurrentThread()); }

uint32_t plat_thread_id(void) { return GetCurrentThreadId(); }

void plat_yield(void) { SwitchToThread(); }

static INIT_ONCE clock_once = INIT_ONCE_STATIC_INIT;
static uint64_t counter_hz;
static PlatScale clock_scale;

static BOOL CALLBACK init_clock(PINIT_ONCE once, void *parameter, void **context) {
    (void)once; (void)parameter; (void)context;
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    uint64_t hz = (uint64_t)frequency.QuadPart;
    clock_scale.q = 1000000000 / hz;
    // Divide the fractional part once, without the desktop toolchain's __udivti3.
    uint64_t remainder = 1000000000 % hz;
    uint64_t fraction = 0;
    for (unsigned bit = 0; bit < 64; ++bit) {
        uint64_t gap = hz - remainder;
        int carry = remainder >= gap;
        remainder = carry ? remainder - gap : remainder + remainder;
        fraction = (fraction << 1) | (unsigned)carry;
    }
    clock_scale.f = fraction;
    // Publish the scale before clock readers can skip the one-time Windows call.
    __atomic_store_n(&counter_hz, hz, __ATOMIC_RELEASE);
    return TRUE;
}

uint64_t plat_counter(void) {
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return (uint64_t)counter.QuadPart;
}

uint64_t plat_counter_hz(void) {
    uint64_t hz = __atomic_load_n(&counter_hz, __ATOMIC_ACQUIRE);
    if (hz) return hz;
    InitOnceExecuteOnce(&clock_once, init_clock, NULL, NULL);
    return __atomic_load_n(&counter_hz, __ATOMIC_ACQUIRE);
}

uint64_t plat_now_ns(void) {
    (void)plat_counter_hz();
    return plat_scaled(clock_scale, plat_counter());
}

void plat_timer_1ms(void) { (void)plat_counter_hz(); }

static INIT_ONCE timer_once = INIT_ONCE_STATIC_INIT;
static DWORD timer_slot;

static VOID CALLBACK close_timer(void *context) { CloseHandle((HANDLE)context); }

static BOOL CALLBACK init_timer_slot(PINIT_ONCE once, void *parameter, void **context) {
    (void)once; (void)parameter; (void)context;
    timer_slot = FlsAlloc(close_timer);
    return TRUE;
}

void plat_wait_ns(uint64_t ns) {
    if (!ns) return;
    BOOL cache = InitOnceExecuteOnce(&timer_once, init_timer_slot, NULL, NULL) && timer_slot != FLS_OUT_OF_INDEXES;
    HANDLE timer = cache ? FlsGetValue(timer_slot) : NULL;
    BOOL temporary = FALSE;
    if (!timer) {
        const DWORD access = TIMER_MODIFY_STATE | SYNCHRONIZE;
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, access);
        if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, access);
        temporary = timer && (!cache || !FlsSetValue(timer_slot, timer));
    }

    uint64_t start = plat_now_ns();
    uint64_t left = ns;
    do {
        LARGE_INTEGER due = {.QuadPart = -(LONGLONG)(left / 100 + (left % 100 != 0))};
        if (!timer || !SetWaitableTimerEx(timer, &due, 0, NULL, NULL, NULL, 0)
            || WaitForSingleObjectEx(timer, INFINITE, FALSE) != WAIT_OBJECT_0) {
            // Cap the coarse fallback so UINT64_MAX stays finite here.
            DWORD ms = timeout_ms(left);
            Sleep(ms == INFINITE ? INFINITE - 1 : ms);
        }
        uint64_t elapsed = plat_now_ns() - start;
        if (elapsed >= ns) break;
        left = ns - elapsed;
    } while (1);
    if (temporary) CloseHandle(timer);
}

void plat_sleep_ns(uint64_t ns) { plat_wait_ns(ns); }
void plat_sleep_ms(uint32_t ms) { plat_wait_ns((uint64_t)ms * 1000000); }

void plat_mutex_init(PlatMutex *m) { InitializeSRWLock((PSRWLOCK)m); }
void plat_mutex_lock(PlatMutex *m) { AcquireSRWLockExclusive((PSRWLOCK)m); }
void plat_mutex_lock_from(PlatMutex *m, uintptr_t ra) { (void)ra; plat_mutex_lock(m); }
int plat_mutex_trylock(PlatMutex *m) { return TryAcquireSRWLockExclusive((PSRWLOCK)m) != 0; }
void plat_mutex_unlock(PlatMutex *m) { ReleaseSRWLockExclusive((PSRWLOCK)m); }
void plat_mutex_lock_shared(PlatMutex *m) { AcquireSRWLockShared((PSRWLOCK)m); }
int plat_mutex_trylock_shared(PlatMutex *m) { return TryAcquireSRWLockShared((PSRWLOCK)m) != 0; }
void plat_mutex_unlock_shared(PlatMutex *m) { ReleaseSRWLockShared((PSRWLOCK)m); }

void plat_cond_init(PlatCond *c) { InitializeConditionVariable((PCONDITION_VARIABLE)c); }
int plat_cond_wait_ns(PlatCond *c, PlatMutex *m, uint64_t ns) {
    return SleepConditionVariableSRW((PCONDITION_VARIABLE)c, (PSRWLOCK)m, timeout_ms(ns), 0)
           || GetLastError() != ERROR_TIMEOUT;
}
void plat_cond_wait(PlatCond *c, PlatMutex *m) { (void)plat_cond_wait_ns(c, m, UINT64_MAX); }
void plat_cond_signal(PlatCond *c) { WakeConditionVariable((PCONDITION_VARIABLE)c); }
void plat_cond_broadcast(PlatCond *c) { WakeAllConditionVariable((PCONDITION_VARIABLE)c); }

int plat_cpu_cores(uint64_t *all, uint64_t *first) {
    uint32_t n = plat_cpu_count();
    uint64_t mask = n >= 64 ? ~0ull : (n ? (1ull << n) - 1 : 1);
    if (all) *all = mask;
    if (first) *first = mask;
    return n ? (int)n : 1;
}
uint64_t plat_cpu_core_of(int cpu) { return 1ull << (cpu & 63); }
uint64_t plat_cpu_fast(void) {
    uint64_t all = 0;
    plat_cpu_cores(&all, NULL);
    return all;
}
int plat_process_affinity(uint64_t mask) {
    (void)mask;
    return 0;
}
int plat_guest_affinity(uint64_t mask) {
    (void)mask;
    return 0;
}
uint64_t plat_thread_affinity(PlatThread *t, uint64_t mask) {
    (void)t;
    (void)mask;
    return 0;
}
void plat_thread_background(void) {}
uint64_t plat_thread_cpu_ns(uint32_t tid) {
    (void)tid;
    return 0;
}
uint64_t plat_self_cpu_ns(void) { return 0; }
int64_t plat_threads_cpu_ns_named(const char *name) {
    (void)name;
    return -1;
}
int plat_thread_priority_mode(int on) {
    (void)on;
    return -1;
}
int plat_tsc_clock_mode(int on) {
    (void)on;
    return 0;
}
void plat_cond_probe(void) {}
void plat_lock_prof_mode(int on) { (void)on; }
int plat_lock_fast_mode(int on) {
    (void)on;
    return 0;
}
int plat_lock_prio_inherit_mode(int mode) {
    (void)mode;
    return 0;
}
// plat_pw_* / plat_mem_pw_stats: provided by prot_watch.c under MKW_UWP_NATIVE.
uint64_t plat_mem_write_watch_hot_skips(int reset) {
    (void)reset;
    return 0;
}
int plat_lock_report(int holds, char *buf, int size) {
    (void)holds;
    if (buf && size) buf[0] = 0;
    return 0;
}

// Preemption: UWP allows SuspendThread/GetThreadContext on same-process threads.
PlatIntr *plat_intr_self(void) { return (PlatIntr *)(uintptr_t)GetCurrentThreadId(); }
void plat_intr_free(PlatIntr *t) { (void)t; }
int plat_intr_stop(PlatIntr *t, uint64_t *rip, uint64_t *rsp) {
    (void)t;
    if (rip) *rip = 0;
    if (rsp) *rsp = 0;
    return 0;  // no true stop yet — guest still progresses; D3D12 path can harden this
}
int plat_intr_resume(PlatIntr *t, uint64_t to) {
    (void)t;
    (void)to;
    return 0;
}

void plat_sample_add_self(const char *name) { (void)name; }
void plat_sample_remove_self(void) {}
int64_t plat_sample_cpu_named(const char *name) {
    (void)name;
    return -1;
}
uint64_t plat_sample_cpu_tid(uint32_t tid) {
    (void)tid;
    return 0;
}
int plat_sample_slot_name(int slot, char *out, size_t cap) {
    (void)slot;
    if (out && cap) out[0] = 0;
    return 0;
}
int plat_sample_self_name(char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    return 0;
}
int plat_mem_copy_guarded(void *dst, const void *src, size_t n) {
    memcpy(dst, src, n);
    return 1;
}
void plat_fault_guarded(void) {}
int plat_fault_step(void (*fn)(uint64_t arg), uint64_t arg) {
    (void)fn;
    (void)arg;
    return 0;
}
void plat_fault_step_arm(uint64_t *rflags) { (void)rflags; }
int plat_fault_step_trap(uint64_t *rflags) {
    (void)rflags;
    return 0;
}
int plat_fault_step_init(void) { return 0; }
int plat_fault_emulate_load(uint64_t fault_addr, int extra, int (*rd)(uint64_t ea, size_t n, void *dst)) {
    (void)fault_addr;
    (void)extra;
    (void)rd;
    return 0;
}
_Thread_local void *plat_fault_uc;
int plat_code_file_init(const char *path, uint64_t base) {
    (void)path;
    (void)base;
    return 0;
}
int plat_code_check(void) { return 0; }
