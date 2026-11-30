// The profile runtime's platform part for the PS5's instrumented runtime build (tools/ps5/build_game.py
// --pgo-gen-runtime, which defines MKW_PGO_GEN and links compiler-rt's InstrProfiling, InstrProfilingBuffer,
// InstrProfilingWriter and InstrProfilingInternal, built from LLVM 21.1.8's source for the console).
// Why our own: compiler-rt's InstrProfilingPlatformLinux.c (the ELF one, which __FreeBSD__ selects) does not build
// against the SDK's headers (ElfW for its build-id notes), and the host's prebuilt libclang_rt.profile-x86_64.a is
// glibc code built with a stack protector that reads its canary at %fs:0x28, which the console's TLS does not hold.
// What it does: the same as that file without the build ids. clang places the counters, data records and names in
// __llvm_prf_* sections on PS targets (no registration calls: llvm InstrProfiling.cpp needsRuntimeRegistration...),
// and lld defines __start_/__stop_ for every such section the image has; one that is not there (bitmaps without MC/DC,
// virtual tables without value profiling) is a weak null pair, an empty range.
// __llvm_profile_runtime: instrumented objects reference it so that a link pulls in the runtime's registration
// object (InstrProfilingRuntime.cpp, the atexit file write); here nothing writes at exit but pgo.c.
#if defined(MKW_PS5_NATIVE) && defined(MKW_PGO_GEN)
#include <stddef.h>
#include <stdint.h>

int __llvm_profile_runtime;

#define PGO_SECTION(name)                                                                     \
    extern char __start___llvm_prf_##name __attribute__((weak, visibility("hidden")));      \
    extern char __stop___llvm_prf_##name __attribute__((weak, visibility("hidden")))
PGO_SECTION(data);
PGO_SECTION(names);
PGO_SECTION(cnts);
PGO_SECTION(bits);
PGO_SECTION(vnds);
PGO_SECTION(vtab);
PGO_SECTION(vns);

const void *__llvm_profile_begin_data(void) { return &__start___llvm_prf_data; }
const void *__llvm_profile_end_data(void) { return &__stop___llvm_prf_data; }
const char *__llvm_profile_begin_names(void) { return &__start___llvm_prf_names; }
const char *__llvm_profile_end_names(void) { return &__stop___llvm_prf_names; }
char *__llvm_profile_begin_counters(void) { return &__start___llvm_prf_cnts; }
char *__llvm_profile_end_counters(void) { return &__stop___llvm_prf_cnts; }
char *__llvm_profile_begin_bitmap(void) { return &__start___llvm_prf_bits; }
char *__llvm_profile_end_bitmap(void) { return &__stop___llvm_prf_bits; }
void *__llvm_profile_begin_vnodes(void) { return &__start___llvm_prf_vnds; }
void *__llvm_profile_end_vnodes(void) { return &__stop___llvm_prf_vnds; }
const void *__llvm_profile_begin_vtables(void) { return &__start___llvm_prf_vtab; }
const void *__llvm_profile_end_vtables(void) { return &__stop___llvm_prf_vtab; }
const char *__llvm_profile_begin_vtabnames(void) { return &__start___llvm_prf_vns; }
const char *__llvm_profile_end_vtabnames(void) { return &__stop___llvm_prf_vns; }

// No build ids: llvm-profdata merges without them, and the profile is used against this same tree's sources.
struct ProfDataWriter;
int __llvm_write_binary_ids(struct ProfDataWriter *writer) {
    (void)writer;
    return 0;
}
#endif
