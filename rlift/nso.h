// NSO loader: segments (LZ4 block), memory image, MOD0, dynamic info, symbols and relocations.
// C port of recomp/nso.py, which is the reference: rlift/check.py compares the two.
#pragma once

#include <stddef.h>
#include <stdint.h>

#define R_AARCH64_ABS64 257
#define R_AARCH64_GLOB_DAT 1025
#define R_AARCH64_JUMP_SLOT 1026
#define R_AARCH64_RELATIVE 1027

typedef struct {
    const char *name;   // points into the image (NUL-terminated there)
    uint8_t info;
    uint16_t shndx;
    uint64_t value, size;
} NsoSym;

typedef struct {
    uint64_t off;
    uint32_t type, sym;
    int64_t addend;
} NsoReloc;

typedef struct {
    char build_id[65];           // hex, trailing zero bytes dropped (nso.py: rstrip(b'\0').hex())
    uint8_t *image;              // text, rodata, data at their memory offsets; bss zeroed
    size_t size;                 // image size, rounded up to 4 KiB
    uint32_t text_off, text_size, rodata_off, rodata_size, data_off, data_size, bss_size;
    uint64_t dynamic, bss_start, bss_end, eh_start, eh_end, module_obj;
    NsoSym *syms;
    size_t nsyms;
    NsoReloc *relocs;
    size_t nrelocs;
} Nso;

// Loads path into n. Returns 0, or -1 with a message in err.
int nso_load(Nso *n, const char *path, char *err, size_t errlen);
void nso_free(Nso *n);
