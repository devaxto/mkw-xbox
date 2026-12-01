// NUP v1 packages (functions nupk_*: the runtime has its own nup_open, runtime/sdk/fs/nup.c) (the MIT specification at github.com/a55uka/nup, SPEC.md), in C for the console build: reading a
// game's romfs.nup (as tools/ps5/nup_reader.py does) and writing spirv.nup (as tools/ps5/nup_writer.py does). See nup.c.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    char *path;          // relative to romfs/ or exefs/, '/'-separated
    uint64_t size, offset, extent;
    uint8_t sha256[32];
    uint8_t codec;       // 0 raw, 1 zstd
} NupEntry;

typedef struct {
    FILE *f;
    NupEntry *romfs, *exefs;   // the base package with its updates over it, in table order (an update's file
    size_t nromfs, nexefs;     // replaces the base's in place; new ones are appended)
} Nup;

// 0, or -1 with a message in err.
int nupk_open(Nup *n, const char *path, char *err, size_t errn);
void nupk_close(Nup *n);
// The file's bytes (decompressed, SHA-256 checked), malloc'd; NULL with a message in err.
uint8_t *nupk_read(Nup *n, const NupEntry *e, size_t *len, char *err, size_t errn);

typedef struct {
    const char *name;
    const void *data;
    size_t len;
} NupFile;

// One base package whose romfs/ holds `files` (one folder, sorted by name by the caller, as nup_writer.py's
// os.scandir order), stored raw; exefs/ empty. uuid: the superblock's 16 bytes (nup_writer.py writes a random one).
// Returns 0, or -1 with a message in err.
int nupk_write_flat(const char *out, const NupFile *files, size_t n, const uint8_t uuid[16], char *err, size_t errn);
