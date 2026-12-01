// Definitions a title with the console build needs that no console module exports: weak hooks of lld and zstd which
// would otherwise stay imports that are null at run time (prepare_ps5.py's null-import check refuses them). Marked
// retain: the relocatable link (--gc-sections) runs before the libraries that refer to them join, and would drop them.
#define KEEP __attribute__((used, retain, visibility("hidden")))

// lld's code reads llvm::parallel::threadIndex, an `extern thread_local`; for those the compiler calls a weak "TLS
// init" hook when it exists. The variable has no dynamic initializer, so the hook has nothing to run.
KEEP void _ZTHN4llvm8parallel11threadIndexE(void) {}

// zstd's tracing hooks (lib/common/zstd_trace.h), weak in libzstd.a: begin returning 0 means "not traced", so end is
// never called. Weak here too: the runtime (in the placeholder) defines its own, the test title has none.
#undef KEEP
#define KEEP __attribute__((used, retain, weak, visibility("hidden")))
KEEP unsigned long long ZSTD_trace_decompress_begin(const void *dctx) {
    (void)dctx;
    return 0;
}
KEEP void ZSTD_trace_decompress_end(unsigned long long ctx, const void *trace) { (void)ctx, (void)trace; }
KEEP unsigned long long ZSTD_trace_compress_begin(const void *cctx) {
    (void)cctx;
    return 0;
}
KEEP void ZSTD_trace_compress_end(unsigned long long ctx, const void *trace) { (void)ctx, (void)trace; }
