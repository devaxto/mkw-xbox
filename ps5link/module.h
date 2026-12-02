// Turn lld's position-independent ELF into a PS5 module ELF (the step before self.c). See module.c.
#pragma once
#include <stddef.h>
#include <stdint.h>

// What a module the title may import from is called and exports: read from the SDK's link stub (.so).
typedef struct {
    char *soname;    // ".sprx" written as ".prx"
    char *module;    // the soname up to its first '.', also the library name
    char **exports;  // defined global or weak dynamic symbols, in table order
    size_t nexports;
} Ps5Stub;

int stub_read(const uint8_t *so, size_t n, Ps5Stub *out, char *err, size_t errn);
void stub_free(Ps5Stub *s);

typedef struct {
    const char *file_name;        // "eboot.elf"
    uint32_t module_sdk;          // e.g. 0x02000009
    uint32_t companion_sdk;       // e.g. 0x08050001
    const char *const *components;   // version records; NULL = "app_crt.o" then each needed module's soname
    size_t ncomponents;
} ModuleOptions;

// stubs: in the order a module is looked up (the first with a needed soname provides it). Returns a malloc'd
// module ELF, or NULL with a message in err.
uint8_t *module_write(const uint8_t *pie, size_t n, const Ps5Stub *stubs, size_t nstubs, const ModuleOptions *o,
                      size_t *out_n, char *err, size_t errn);
