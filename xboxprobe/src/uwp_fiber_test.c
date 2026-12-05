// Reuse one native fiber on two Windows threads and verify its saved context.
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "../../runtime/platform/platform.h"

#define CHECK(expr) do { \
    if (!(expr)) { fprintf(stderr, "line %d: %s failed\n", __LINE__, #expr); exit(1); } \
} while (0)

enum { ROUND_DOWN = 0x2000, ROUND_UP = 0x4000 };

typedef struct {
    PlatFiber *base;
    PlatFiber *fiber;
    uint32_t first_thread;
    unsigned stage;
    DWORD cleanup_slot;
    unsigned cleaned_up;
} Context;

static VOID CALLBACK on_fiber_delete(void *opaque) {
    Context *context = opaque;
    ++context->cleaned_up;
}

static void fiber_entry(void *opaque) {
    Context *context = opaque;
    volatile uint64_t stack_marker = UINT64_C(0xb179868a823f663d);
    uint32_t control = plat_fp_get();
    plat_fp_set((control & ~PLAT_FP_RC_MASK) | ROUND_UP);
    CHECK(FlsSetValue(context->cleanup_slot, context));
    CHECK(plat_thread_id() == context->first_thread);
    context->stage = 1;
    plat_fiber_switch(context->base);

    CHECK(plat_thread_id() != context->first_thread);
    CHECK(stack_marker == UINT64_C(0xb179868a823f663d));
    CHECK((plat_fp_get() & PLAT_FP_RC_MASK) == ROUND_UP);
    CHECK(FlsGetValue(context->cleanup_slot) == context);
    context->stage = 2;
    plat_fiber_switch(context->base);
    abort();
}

static void resume_on_worker(void *opaque) {
    Context *context = opaque;
    context->base = plat_fiber_self();
    CHECK(context->base && context->stage == 1);
    uint32_t control = plat_fp_get();
    plat_fp_set((control & ~PLAT_FP_RC_MASK) | ROUND_DOWN);
    plat_fiber_switch(context->fiber);
    CHECK(context->stage == 2);
    CHECK((plat_fp_get() & PLAT_FP_RC_MASK) == ROUND_DOWN);
    plat_fp_set(control);
    plat_fiber_unself();
}

int main(void) {
    Context context = {0};
    context.base = plat_fiber_self();
    CHECK(context.base);
    context.fiber = plat_fiber_new(1u << 20, fiber_entry, &context);
    CHECK(context.fiber);
    context.first_thread = plat_thread_id();
    context.cleanup_slot = FlsAlloc(on_fiber_delete);
    CHECK(context.cleanup_slot != FLS_OUT_OF_INDEXES);

    uint32_t control = plat_fp_get();
    plat_fp_set(control & ~PLAT_FP_RC_MASK);
    plat_fiber_switch(context.fiber);
    CHECK(context.stage == 1);
    CHECK((plat_fp_get() & PLAT_FP_RC_MASK) == 0);
    plat_fp_set(control);
    plat_fiber_unself();

    PlatThread *worker = plat_thread_new(resume_on_worker, &context, "uwp-fiber-test");
    CHECK(worker && plat_thread_join_ns(worker, 2000000000));
    CHECK(context.stage == 2);
    plat_fiber_free(context.fiber);
    CHECK(context.cleaned_up == 1);
    CHECK(FlsFree(context.cleanup_slot));
    puts("UWP fibers: stack, MXCSR, migration between threads, and cleanup passed");
    return 0;
}
