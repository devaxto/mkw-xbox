// `rlift gen` as a library (gen.c): gen_main takes the command's arguments (argv[0] "rlift", argv[1] "gen").
#pragma once
#include <stddef.h>

int gen_main(int argc, char **argv);

// Hands every output file to `sink` instead of writing it: path as it would have been written, the text (owned by
// the generator, valid only during the call) and its length. Called from the worker threads at once, so the sink
// must be thread-safe; returns nonzero on failure. NULL restores writing files.
typedef int (*GenSink)(void *ctx, const char *path, const char *text, size_t len);
void gen_set_sink(GenSink sink, void *ctx);

// Called once discovery is done, before any chunk is made: the number of .c files the run will write (every module's
// chunks and its table). With the sink's ctx.
typedef void (*GenPlan)(void *ctx, long c_files);
void gen_set_plan(GenPlan plan);
