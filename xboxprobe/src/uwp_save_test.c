// Verify the UWP save-file ABI and the failure path of an atomic replacement.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../runtime/platform/platform.h"

static const char name[] = "uwp-save-test/profile/\xc3\xa0.bin";
static const wchar_t wide_name[] = L"uwp-save-test\\profile\\\u00e0.bin";
static const uint8_t original[] = {0x13, 0, 0x34};
static const uint8_t replacement[] = {0, 1, 2, 0xff};

#define CHECK(expr) do { \
    if (!(expr)) { fprintf(stderr, "line %d: %s failed (Win32 %lu)\n", __LINE__, #expr, GetLastError()); goto cleanup; } \
} while (0)

static int matches(const uint8_t *expected, size_t count) {
    uint64_t size = 0;
    uint8_t *data = plat_file_read(name, &size);
    int ok = data && size == count && !memcmp(data, expected, count) && data[count] == 0;
    free(data);
    return ok;
}

int main(void) {
    int result = 1, owns_fixture = 0, owns_directory = 0;
    HANDLE blocker = INVALID_HANDLE_VALUE;
    CHECK(plat_dir_exists("."));
    CHECK(CreateDirectoryW(L"uwp-save-test", NULL));
    owns_directory = 1;
    plat_file_mkdir_p("uwp-save-test/profile/data/..");
    CHECK(plat_dir_exists("uwp-save-test/profile") && !plat_dir_exists("uwp-save-test/profile/data"));
    char full[2048], tiny[1];
    CHECK(plat_full_path(name, full, sizeof full) && strchr(full, ':'));
    CHECK(!plat_full_path(name, tiny, sizeof tiny));
    CHECK(!plat_file_exists(name) && plat_file_size(name) == -1);
    CHECK(plat_file_write_atomic(full, original, sizeof original));
    owns_fixture = 1;
    CHECK(plat_file_exists(name) && !plat_dir_exists(name));
    CHECK(plat_file_size(name) == sizeof original && plat_path_write_time(name) != 0);
    CHECK(matches(original, sizeof original));

    blocker = CreateFile2(wide_name, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, NULL);
    CHECK(blocker != INVALID_HANDLE_VALUE);
    CHECK(!plat_file_write_atomic(name, replacement, sizeof replacement));
    CHECK(matches(original, sizeof original));
    CloseHandle(blocker);
    blocker = INVALID_HANDLE_VALUE;
    // A retry uses the same temporary name. It succeeds only if failure cleaned it up.
    CHECK(plat_file_write_atomic(name, replacement, sizeof replacement));
    CHECK(matches(replacement, sizeof replacement));

    CHECK(!plat_file_write(name, NULL, 1));
    CHECK(matches(replacement, sizeof replacement));
    CHECK(plat_file_write_atomic(name, NULL, 0) && plat_file_size(name) == 0);
    uint64_t unused = 0;
    CHECK(plat_file_read(name, &unused) == NULL);
    CHECK(plat_file_write(name, original, sizeof original) && matches(original, sizeof original));

    puts("UWP saves: atomic creation, replacement, rollback, cleanup, and retry passed");
    result = 0;

cleanup:
    if (blocker != INVALID_HANDLE_VALUE) CloseHandle(blocker);
    if (owns_fixture) plat_file_delete(name);
    if (owns_directory) {
        RemoveDirectoryW(L"uwp-save-test\\profile");
        RemoveDirectoryW(L"uwp-save-test");
    }
    return result;
}
