// Verify the UWP thread, timing and synchronization ABI on Windows.
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../runtime/platform/platform.h"

#define CHECK(expr) do { \
    if (!(expr)) { fprintf(stderr, "line %d: %s failed\n", __LINE__, #expr); return 1; } \
} while (0)

static PlatMutex lock = PLAT_MUTEX_INIT;
static PlatCond changed = PLAT_COND_INIT;
static uint32_t worker_id;
static int exiting;
static _Atomic unsigned detached_runs;

static void worker(void *arg) {
    (void)arg;
    plat_mutex_lock(&lock);
    worker_id = plat_thread_id();
    plat_cond_broadcast(&changed);
    while (!exiting) plat_cond_wait(&changed, &lock);
    plat_mutex_unlock(&lock);
}

static void detached(void *arg) {
    (void)arg;
    atomic_fetch_add_explicit(&detached_runs, 1, memory_order_release);
}

static int compare_times(const void *a, const void *b) {
    double left = *(const double *)a, right = *(const double *)b;
    return (left > right) - (left < right);
}

static int clock_bench(void) {
    enum { SAMPLES = 7, CALLS = 1000000 };
    double ns_per_call[SAMPLES];
    uint64_t hz = plat_counter_hz();
    CHECK(hz);
    for (unsigned sample = 0; sample < SAMPLES; ++sample) {
        uint64_t last = 0, start = plat_counter();
        for (unsigned index = 0; index < CALLS; ++index) {
            uint64_t now = plat_now_ns();
            CHECK(now >= last);
            last = now;
        }
        ns_per_call[sample] = (double)(plat_counter() - start) * 1e9 / hz / CALLS;
    }
    qsort(ns_per_call, SAMPLES, sizeof ns_per_call[0], compare_times);
    printf("UWP QPC: %.2f ns/call median, %u batches of %u calls\n", ns_per_call[SAMPLES / 2], (unsigned)SAMPLES, (unsigned)CALLS);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--clock-bench")) return clock_bench();
    CHECK(plat_counter_hz() != 0 && plat_cpu_count() != 0);
    uint64_t now = plat_now_ns();
    plat_wait_ns(2000000);
    CHECK(plat_now_ns() - now >= 2000000);
    now = plat_now_ns();
    plat_sleep_ms(2);
    CHECK(plat_now_ns() - now >= 2000000);

    CHECK(plat_mutex_trylock_shared(&lock));
    plat_mutex_unlock_shared(&lock);
    CHECK(plat_mutex_trylock(&lock));
    CHECK(!plat_cond_wait_ns(&changed, &lock, 1000000));
    plat_mutex_unlock(&lock);

    PlatThread *thread = plat_thread_new(worker, NULL, "uwp-sync-test");
    CHECK(thread);
    CHECK(!plat_thread_join_ns(thread, 1000000));
    plat_mutex_lock(&lock);
    while (!worker_id && plat_cond_wait_ns(&changed, &lock, 2000000000)) {}
    CHECK(worker_id && worker_id != plat_thread_id());
    exiting = 1;
    plat_cond_signal(&changed);
    plat_mutex_unlock(&lock);
    CHECK(plat_thread_join_ns(thread, 2000000000));

    for (unsigned i = 0; i < 16; ++i) CHECK(plat_thread_spawn(detached, NULL, NULL, 0));
    uint64_t const deadline = plat_now_ns() + 2000000000;
    while (atomic_load_explicit(&detached_runs, memory_order_acquire) < 16 && plat_now_ns() < deadline)
        plat_wait_ns(1000000);
    CHECK(atomic_load_explicit(&detached_runs, memory_order_acquire) == 16);
    puts("UWP sync: clock, waits, reader-writer locks, conditions, join and detach passed");
    return 0;
}
