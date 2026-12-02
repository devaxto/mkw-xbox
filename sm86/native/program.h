/* The translator's compact program representation; memory belongs to its StContext. */
#ifndef SM86_NATIVE_PROGRAM_H
#define SM86_NATIVE_PROGRAM_H
#include "support.h"
typedef struct {
    const char *name, *symbols;
    uint64_t value[2];
    unsigned char width[2], slots;
} StField;
typedef struct {
    uint64_t lo, hi;
    size_t pc, count;
    const char *op, *cls;
    StField *fields;
} StInsn;
typedef struct {
    const char *stage, *sph_stage;
    uint32_t sph[32], shape[4];
    StInsn *insns;
    size_t count, trim_size;
    int has_sph;
} StProgram;
const char *st_sph_stage(const void *, size_t);
size_t st_trim(const void *, size_t, const char *stage);
void st_program_load(StContext *, StProgram *, const void *, size_t, const void *, size_t, const char *);
const StField *st_field(const StInsn *, const char *);
int64_t st_v(StContext *, const StInsn *, const char *);
int64_t st_vd(const StInsn *, const char *, int64_t);
int64_t st_sv(StContext *, const StInsn *, const char *);
const char *st_sym(StContext *, const StInsn *, const char *);
char *st_program_dump(StContext *, const StProgram *);
#endif
