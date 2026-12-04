// Verify the UWP thread, timing and synchronization ABI on Windows.
#include <stdatomic.h>
#include <stdio.h>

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

int main(void) {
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
