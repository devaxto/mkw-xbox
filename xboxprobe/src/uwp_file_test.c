// Exercise concurrent UWP positional reads against a synthetic sparse file.
#include <windows.h>
#include <winioctl.h>
#include <string.h>

#include "../../runtime/platform/platform.h"

static const uint64_t large_offset = (UINT64_C(1) << 32) + 37;
static const wchar_t path[] = L"uwp-file-test-\u00e0.bin";
static const char name_utf8[] = "uwp-file-test-\xc3\xa0.bin";

typedef struct {
    PlatFile *file;
    uint64_t offset;
    unsigned char expected;
    int passed;
} ReadContext;

static void CALLBACK read_repeatedly(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work) {
    (void)instance;
    (void)work;
    ReadContext *read = context;
    for (unsigned i = 0; i < 128; ++i) {
        unsigned char byte;
        if (plat_file_pread(read->file, &byte, 1, read->offset) != 1 || byte != read->expected) return;
    }
    read->passed = 1;
}

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "line %d: %s failed (Win32 error %lu)\n", __LINE__, #expr, GetLastError()); \
        goto cleanup; \
    } \
} while (0)

static int bench(PlatFile *file) {
    const unsigned reads = 100000;
    unsigned char data;
    LARGE_INTEGER start, end, frequency;
    if (!QueryPerformanceFrequency(&frequency) || !QueryPerformanceCounter(&start)) return 0;
    for (unsigned index = 0; index < reads; ++index) {
        if (plat_file_pread(file, &data, 1, 0) != 1 || data != 'L') return 0;
    }
    if (!QueryPerformanceCounter(&end)) return 0;
    double ns = (double)(end.QuadPart - start.QuadPart) * 1e9 / (double)frequency.QuadPart;
    printf("Cached positional reads: %.0f ns/read over %u reads\n", ns / reads, reads);
    return 1;
}

int main(int argc, char **argv) {
    int result = 1;
    PlatFile *file = NULL;
#ifndef UWP_FILE_BENCH_BASELINE
    PlatFile *again = NULL;
    const unsigned char *view = NULL;
#endif
    PTP_WORK low_work = NULL, high_work = NULL;
    HANDLE fixture = CreateFile2(path, GENERIC_WRITE, 0, CREATE_NEW, NULL);
    BOOL const created = fixture != INVALID_HANDLE_VALUE;
    CHECK(fixture != INVALID_HANDLE_VALUE);
    DWORD got;
    CHECK(DeviceIoControl(fixture, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &got, NULL));
    CHECK(WriteFile(fixture, "L", 1, &got, NULL) && got == 1);
    LARGE_INTEGER at = {.QuadPart = (LONGLONG)large_offset};
    CHECK(SetFilePointerEx(fixture, at, NULL, FILE_BEGIN));
    CHECK(WriteFile(fixture, "H", 1, &got, NULL) && got == 1);
    CloseHandle(fixture);
    fixture = INVALID_HANDLE_VALUE;

    CHECK(plat_file_open("uwp-file-test-missing.bin") == NULL);
    CHECK(plat_file_open("uwp-file-test-\xff.bin") == NULL);
    file = plat_file_open(name_utf8);
    CHECK(file);
    unsigned char data[2];
    CHECK(plat_file_pread(file, data, sizeof data, large_offset) == 1 && data[0] == 'H');
    CHECK(plat_file_pread(file, data, sizeof data, large_offset + 1) == 0);
    CHECK(plat_file_pread(file, data, sizeof data, large_offset + 4096) == 0);
    CHECK(plat_file_pread(file, NULL, 0, 0) == 0);
    CHECK(plat_file_pread(file, data, 1, UINT64_MAX) == -1);

    if (argc == 2 && !strcmp(argv[1], "--bench")) {
        CHECK(bench(file));
    }
    ReadContext low = {file, 0, 'L', 0}, high = {file, large_offset, 'H', 0};
    low_work = CreateThreadpoolWork(read_repeatedly, &low, NULL);
    high_work = CreateThreadpoolWork(read_repeatedly, &high, NULL);
    CHECK(low_work && high_work);
    SubmitThreadpoolWork(low_work);
    SubmitThreadpoolWork(high_work);
    WaitForThreadpoolWorkCallbacks(low_work, FALSE);
    WaitForThreadpoolWorkCallbacks(high_work, FALSE);
    CHECK(low.passed && high.passed);
#ifndef UWP_FILE_BENCH_BASELINE
    PlatFileId id, second_id;
    CHECK(plat_file_id(file, &id) && id.size == large_offset + 1);
    again = plat_file_open(name_utf8);
    CHECK(again && plat_file_id(again, &second_id));
    CHECK(id.volume == second_id.volume && id.file_id == second_id.file_id && id.size == second_id.size);
    plat_file_close(again);
    again = NULL;
    CHECK(!plat_file_id(NULL, &id) && !plat_file_map(NULL));
    view = plat_file_map(file);
    CHECK(view);
    plat_file_close(file);
    file = NULL;
    MEMORY_BASIC_INFORMATION region;
    CHECK(VirtualQuery(view, &region, sizeof region) && region.Protect == PAGE_READONLY);
    CHECK(view[0] == 'L' && view[large_offset] == 'H');
    puts("UWP file I/O: file identity and read-only mapping across the 4 GiB boundary passed");
#endif
    puts("UWP file I/O: UTF-8 paths, 64-bit offsets, short reads, EOF, and parallel reads passed");
    result = 0;

cleanup:
    if (low_work) CloseThreadpoolWork(low_work);
    if (high_work) CloseThreadpoolWork(high_work);
#ifndef UWP_FILE_BENCH_BASELINE
    if (view) UnmapViewOfFile(view);
    plat_file_close(again);
#endif
    plat_file_close(file);
    if (fixture != INVALID_HANDLE_VALUE) CloseHandle(fixture);
    if (created) DeleteFileW(path);
    return result;
}
