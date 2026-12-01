/* Hand-written SM86 decoding interface. No architecture specification at run time. */
#ifndef SM86_NATIVE_DECODE_H
#define SM86_NATIVE_DECODE_H
#include <stdint.h>
#define SM86_MAX_FIELDS 64
struct sm86_field {
    char name[80];
    uint64_t value[2];
    uint8_t width[2];
    uint8_t slots;
    char symbol[48]; /* first enum spelling; empty when the encoding has no symbol */
};
struct sm86_insn {
    char mnemonic[16];
    char cls[128];
    uint32_t count;
    struct sm86_field fields[SM86_MAX_FIELDS];
};
/* 1: instruction, 0: unrecognized/data. Output is caller-owned; calls are independent. */
int sm86_decode(uint64_t lo, uint64_t hi, struct sm86_insn *out);
#endif
