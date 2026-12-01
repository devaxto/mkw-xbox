/* Per-program ownership and formatting for the native translator. */
#ifndef SM86_TRANSLATE_SUPPORT_H
#define SM86_TRANSLATE_SUPPORT_H
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
typedef struct StBlock StBlock;
typedef struct {
    StBlock *blocks;
    jmp_buf escape;
    char error[512];
    size_t bytes, peak;
} StContext;
typedef struct {
    StBlock *block;
    size_t used, bytes;
} StMark;
StMark st_mark(StContext *);
void st_restore(StContext *, StMark);
typedef struct {
    char *data;
    size_t size, capacity;
} StString;
void *st_alloc(StContext *, size_t);
void st_destroy(StContext *);
char *st_str(StContext *, const char *);
char *st_nstr(StContext *, const char *, size_t);
char *st_fmt(StContext *, const char *, ...);
_Noreturn void st_fail(StContext *, const char *, ...);
void st_append(StContext *, StString *, const char *);
void st_json_string(StContext *, StString *, const char *);
char *st_string_finish(StContext *, StString *);
uint32_t st_u32(const void *);
uint64_t st_u64(const void *);
#endif
