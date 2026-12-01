// Wrap a PS5 module ELF (module.c's output) in a fake-signed SELF, the container a jailbroken console loads as
// eboot.bin. See self.c for the layout.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t authority;          // program authority ID; 0x3100000000000002 = an application
    uint64_t app_version, fw_version;
} SelfOptions;

#define SELF_DEFAULT_AUTHORITY 0x3100000000000002ull

// Returns a malloc'd SELF in *out (size *out_n), or NULL with a message in err.
uint8_t *self_write(const uint8_t *elf, size_t n, const SelfOptions *o, size_t *out_n, char *err, size_t errn);
