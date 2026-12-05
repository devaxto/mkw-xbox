// File I/O within the UWP app container's access rules.
#include <windows.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "platform.h"

static wchar_t *wide_path(const char *path) {
    if (!path || !*path) return NULL;
    int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (!chars) return NULL;
    wchar_t *wide = malloc((size_t)chars * sizeof *wide);
    if (!wide) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, chars)) return wide;
    free(wide);
    return NULL;
}

static wchar_t *absolute_path(const char *path) {
    wchar_t *wide = wide_path(path);
    if (!wide) return NULL;
    DWORD capacity = GetFullPathNameW(wide, 0, NULL, NULL);
    wchar_t *full = capacity ? malloc((size_t)capacity * sizeof *full) : NULL;
    if (full) {
        DWORD length = GetFullPathNameW(wide, capacity, full, NULL);
        if (!length || length >= capacity) {
            free(full);
            full = NULL;
        }
    }
    free(wide);
    return full;
}

int plat_full_path(const char *path, char *out, size_t cap) {
    if (!out || !cap) return 0;
    wchar_t *full = absolute_path(path);
    if (!full) return 0;
    int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, full, -1, out,
                                    cap > INT_MAX ? INT_MAX : (int)cap, NULL, NULL);
    free(full);
    return count != 0;
}

void plat_file_mkdir_p(const char *path) {
    wchar_t *full = absolute_path(path);
    if (!full) return;
    // Access to an ancestor may fail inside the app container while LocalState is writable.
    // Continue down the normalized path so those inaccessible prefixes do not block it.
    for (wchar_t *part = full + 1; *part; ++part) {
        if (*part == L'\\' || *part == L'/') {
            wchar_t separator = *part;
            *part = 0;
            CreateDirectoryW(full, NULL);
            *part = separator;
        }
    }
    CreateDirectoryW(full, NULL);
    free(full);
}

static PlatFile *open_read(const char *path, DWORD flags) {
    wchar_t *wide = wide_path(path);
    if (!wide) return NULL;
    CREATEFILE2_EXTENDED_PARAMETERS options = {
        .dwSize = sizeof options,
        .dwFileAttributes = FILE_ATTRIBUTE_NORMAL,
        .dwFileFlags = FILE_FLAG_OVERLAPPED | flags,
    };
    HANDLE handle = CreateFile2(wide, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, &options);
    free(wide);
    return handle == INVALID_HANDLE_VALUE ? NULL : (PlatFile *)handle;
}

PlatFile *plat_file_open(const char *path) { return open_read(path, 0); }

PlatFile *plat_file_open_unbuffered(const char *path) { return open_read(path, FILE_FLAG_NO_BUFFERING); }

void plat_file_close(PlatFile *f) {
    if (f) CloseHandle((HANDLE)f);
}

// A positional read waits before returning, so one event can serve its fiber's
// sequential reads. The FLS destructor closes it when the fiber or thread exits.
static INIT_ONCE read_event_once = INIT_ONCE_STATIC_INIT;
static DWORD read_event_slot;

static VOID CALLBACK close_read_event(void *value) {
    CloseHandle((HANDLE)value);
}

static BOOL CALLBACK init_read_event_slot(PINIT_ONCE once, void *parameter, void **context) {
    (void)once;
    (void)parameter;
    (void)context;
    read_event_slot = FlsAlloc(close_read_event);
    return TRUE;
}

static HANDLE read_event(int *temporary) {
    BOOL can_cache = InitOnceExecuteOnce(&read_event_once, init_read_event_slot, NULL, NULL)
                     && read_event_slot != FLS_OUT_OF_INDEXES;
    HANDLE event = can_cache ? FlsGetValue(read_event_slot) : NULL;
    if (event) {
        *temporary = 0;
        return event;
    }
    event = CreateEventExW(NULL, NULL, CREATE_EVENT_MANUAL_RESET, EVENT_MODIFY_STATE | SYNCHRONIZE);
    *temporary = !event || !can_cache || !FlsSetValue(read_event_slot, event);
    return event;
}

int64_t plat_file_pread(PlatFile *f, void *buf, uint32_t n, uint64_t off) {
    if (!f || off > INT64_MAX) return -1;
    if (!n) return 0;
    int temporary;
    HANDLE event = read_event(&temporary);
    if (!event) return -1;
    // Each outstanding read owns its event and offset, even when readers share a file.
    OVERLAPPED operation = {
        .Offset = (DWORD)off,
        .OffsetHigh = (DWORD)(off >> 32),
        .hEvent = event,
    };
    BOOL ok = ReadFile((HANDLE)f, buf, n, NULL, &operation);
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    DWORD got = 0;
    if (ok || error == ERROR_IO_PENDING) {
        ok = GetOverlappedResult((HANDLE)f, &operation, &got, TRUE);
        error = ok ? ERROR_SUCCESS : GetLastError();
    }
    if (temporary) CloseHandle(event);
    if (ok) return got;
    return error == ERROR_HANDLE_EOF ? 0 : error == ERROR_NOACCESS ? -2 : -1;
}

int plat_file_id(PlatFile *file, PlatFileId *out) {
    if (!file || !out) return 0;
    HANDLE handle = (HANDLE)file;
    FILE_ID_INFO id;
    FILE_STANDARD_INFO standard;
    FILE_BASIC_INFO basic;
    if (!GetFileInformationByHandleEx(handle, FileIdInfo, &id, sizeof id)
        || !GetFileInformationByHandleEx(handle, FileStandardInfo, &standard, sizeof standard)
        || !GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof basic)) return 0;

    // FileIdInfo can report 128 bits. Fold both halves into the existing 64-bit platform ABI.
    uint64_t halves[2];
    memcpy(halves, id.FileId.Identifier, sizeof halves);
    *out = (PlatFileId){id.VolumeSerialNumber, halves[0] ^ ((halves[1] << 1) | (halves[1] >> 63)),
                        (uint64_t)standard.EndOfFile.QuadPart, (uint64_t)basic.LastWriteTime.QuadPart,
                        (uint64_t)basic.CreationTime.QuadPart};
    return 1;
}

const void *plat_file_map(PlatFile *file) {
    if (!file) return NULL;
    HANDLE mapping = CreateFileMappingFromApp((HANDLE)file, NULL, PAGE_READONLY, 0, NULL);
    if (!mapping) return NULL;
    const void *view = MapViewOfFileFromApp(mapping, FILE_MAP_READ, 0, 0);
    CloseHandle(mapping);
    return view;  // The mapped view keeps the file mapping alive after either handle closes.
}


static int attributes(const char *path, WIN32_FILE_ATTRIBUTE_DATA *out) {
    wchar_t *wide = wide_path(path);
    if (!wide) return 0;
    int ok = GetFileAttributesExW(wide, GetFileExInfoStandard, out);
    free(wide);
    return ok;
}

int plat_file_exists(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA info;
    return attributes(path, &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
}

int plat_dir_exists(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA info;
    return attributes(path, &info) && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
}

int64_t plat_file_size(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (!attributes(path, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return -1;
    return (int64_t)(((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow);
}

uint64_t plat_path_write_time(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (!attributes(path, &info)) return 0;
    return ((uint64_t)info.ftLastWriteTime.dwHighDateTime << 32) | info.ftLastWriteTime.dwLowDateTime;
}

uint8_t *plat_file_read(const char *path, uint64_t *size) {
    PlatFile *file = plat_file_open(path);
    if (!file) return NULL;
    LARGE_INTEGER bytes;
    uint8_t *data = NULL;
    if (GetFileSizeEx((HANDLE)file, &bytes) && bytes.QuadPart > 0 && bytes.QuadPart < (1ll << 30)) {
        uint32_t n = (uint32_t)bytes.QuadPart;
        data = malloc((size_t)n + 1);
        if (data && plat_file_pread(file, data, n, 0) != n) {
            free(data);
            data = NULL;
        }
        if (data) {
            data[n] = 0;
            *size = n;
        }
    }
    plat_file_close(file);
    return data;
}

static int write_all(HANDLE file, const void *data, size_t n) {
    const uint8_t *next = data;
    const DWORD chunk_limit = 16u << 20;
    while (n) {
        DWORD amount = n > chunk_limit ? chunk_limit : (DWORD)n;
        DWORD written = 0;
        if (!WriteFile(file, next, amount, &written, NULL) || !written) return 0;
        next += written;
        n -= written;
    }
    return 1;
}

int plat_file_write(const char *path, const void *data, size_t n) {
    if (n && !data) return 0;
    wchar_t *wide = wide_path(path);
    if (!wide) return 0;
    HANDLE file = CreateFile2(wide, GENERIC_WRITE, 0, CREATE_ALWAYS, NULL);
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return 0;
    int ok = write_all(file, data, n);
    CloseHandle(file);
    return ok;
}

static int replace(const wchar_t *from, const wchar_t *to) {
    return MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

int plat_file_replace(const char *from, const char *to) {
    wchar_t *source = wide_path(from), *destination = wide_path(to);
    int ok = source && destination && replace(source, destination);
    free(destination);
    free(source);
    return ok;
}

int plat_file_write_atomic(const char *path, const void *data, size_t n) {
    if (n && !data) return 0;
    wchar_t *wide = wide_path(path);
    if (!wide) return 0;
    size_t capacity = wcslen(wide) + 32;  // Two 32-bit decimal IDs, separators, suffix and NUL.
    wchar_t *temporary = malloc(capacity * sizeof *temporary);
    int ok = 0;
    if (temporary) {
        int length = swprintf(temporary, capacity, L"%ls.%lu.%lu.tmp", wide,
                              GetCurrentProcessId(), GetCurrentThreadId());
        if (length > 0 && (size_t)length < capacity) {
            HANDLE file = CreateFile2(temporary, GENERIC_WRITE, 0, CREATE_NEW, NULL);
            if (file != INVALID_HANDLE_VALUE) {
                ok = write_all(file, data, n) && FlushFileBuffers(file);
                CloseHandle(file);
                ok = ok && replace(temporary, wide);
                if (!ok) DeleteFileW(temporary);
            }
        }
        free(temporary);
    }
    free(wide);
    return ok;
}

void plat_file_delete(const char *path) {
    wchar_t *wide = wide_path(path);
    if (!wide) return;
    DeleteFileW(wide);
    free(wide);
}

int plat_file_sync(FILE *f) { return f && fflush(f) == 0; }
int plat_file_set_readonly(const char *path, int on) {
    (void)path;
    (void)on;
    return 0;
}
int plat_file_lock(const char *path) {
    (void)path;
    return -1;
}
int plat_file_list(const char *dir, const char *ext, int (*cb)(const char *name, void *ctx), void *ctx) {
    (void)dir;
    (void)ext;
    (void)cb;
    (void)ctx;
    return 0;
}
PlatFile *plat_file_scratch(const char *dir) {
    (void)dir;
    return NULL;
}
PlatAppend *plat_append_open(const char *path) {
    (void)path;
    return NULL;
}
int plat_append_write(PlatAppend *f, const void *data, size_t n) {
    (void)f;
    (void)data;
    (void)n;
    return 0;
}
void plat_append_sync(PlatAppend *f) { (void)f; }

static DWORD last_fs_error;

int64_t plat_file_pwrite(PlatFile *f, const void *buf, uint32_t n, uint64_t off) {
    if (!f || off > INT64_MAX) return -1;
    if (!n) return 0;
    int temporary;
    HANDLE event = read_event(&temporary);
    if (!event) return -1;
    OVERLAPPED operation = {
        .Offset = (DWORD)off,
        .OffsetHigh = (DWORD)(off >> 32),
        .hEvent = event,
    };
    BOOL ok = WriteFile((HANDLE)f, buf, n, NULL, &operation);
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    DWORD put = 0;
    if (ok || error == ERROR_IO_PENDING) {
        ok = GetOverlappedResult((HANDLE)f, &operation, &put, TRUE);
        error = ok ? ERROR_SUCCESS : GetLastError();
    }
    if (temporary) CloseHandle(event);
    last_fs_error = error;
    return ok ? (int64_t)put : -1;
}
int plat_file_set_size(PlatFile *f, uint64_t size) {
    if (!f) return PLAT_FS_ERROR;
    FILE_END_OF_FILE_INFO eof = {.EndOfFile.QuadPart = (LONGLONG)size};
    BOOL ok = SetFileInformationByHandle((HANDLE)f, FileEndOfFileInfo, &eof, sizeof eof);
    last_fs_error = GetLastError();
    return ok ? PLAT_FS_OK : PLAT_FS_ERROR;
}
int plat_file_fsync(PlatFile *f) {
    if (!f) return 0;
    BOOL ok = FlushFileBuffers((HANDLE)f);
    last_fs_error = GetLastError();
    return ok != 0;
}

int plat_fs_kind(const char *path) {
    if (plat_dir_exists(path)) return PLAT_FS_DIR;
    if (plat_file_exists(path)) return PLAT_FS_FILE;
    return PLAT_FS_MISSING;
}
int plat_fs_mkdir(const char *path) {
    wchar_t *wide = wide_path(path);
    if (!wide) return PLAT_FS_ERROR;
    BOOL ok = CreateDirectoryW(wide, NULL);
    last_fs_error = GetLastError();
    free(wide);
    if (ok) return PLAT_FS_OK;
    return last_fs_error == ERROR_ALREADY_EXISTS ? PLAT_FS_EXISTS : PLAT_FS_ERROR;
}
int plat_fs_os_error(void) { return (int)last_fs_error; }
int plat_fs_rmdir(const char *path) {
    wchar_t *wide = wide_path(path);
    if (!wide) return PLAT_FS_ERROR;
    BOOL ok = RemoveDirectoryW(wide);
    last_fs_error = GetLastError();
    // Read-only dirs (save copies) refuse RemoveDirectoryW until FILE_ATTRIBUTE_READONLY is cleared.
    if (!ok && last_fs_error == ERROR_ACCESS_DENIED) {
        SetFileAttributesW(wide, FILE_ATTRIBUTE_NORMAL);
        ok = RemoveDirectoryW(wide);
        last_fs_error = GetLastError();
    }
    free(wide);
    return ok ? PLAT_FS_OK : PLAT_FS_ERROR;
}
int plat_fs_unlink(const char *path) {
    wchar_t *wide = wide_path(path);
    if (!wide) return PLAT_FS_ERROR;
    BOOL ok = DeleteFileW(wide);
    last_fs_error = GetLastError();
    if (!ok && (last_fs_error == ERROR_ACCESS_DENIED || last_fs_error == ERROR_SHARING_VIOLATION)) {
        SetFileAttributesW(wide, FILE_ATTRIBUTE_NORMAL);
        ok = DeleteFileW(wide);
        last_fs_error = GetLastError();
    }
    free(wide);
    return ok ? PLAT_FS_OK : PLAT_FS_ERROR;
}
int plat_fs_rename(const char *from, const char *to, int durable) {
    (void)durable;
    return plat_file_replace(from, to) ? PLAT_FS_OK : PLAT_FS_ERROR;
}
int plat_fs_link(const char *existing, const char *path) {
    (void)existing;
    (void)path;
    return PLAT_FS_ERROR;
}
int plat_fs_links(const char *path) {
    (void)path;
    return 0;
}
void plat_fs_sync_dir(const char *path) { (void)path; }
void plat_fs_busy_reason(const char *dir, char *out, size_t cap) {
    (void)dir;
    if (out && cap) out[0] = 0;
}
static int list_kind(const WIN32_FIND_DATAW *fd) {
    DWORD a = fd->dwFileAttributes;
    if ((a & FILE_ATTRIBUTE_REPARSE_POINT) &&
        (fd->dwReserved0 == IO_REPARSE_TAG_SYMLINK || fd->dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT))
        return PLAT_FS_LINK;
    return (a & FILE_ATTRIBUTE_DIRECTORY) ? PLAT_FS_DIR : PLAT_FS_FILE;
}

// Real directory listing (FindFirstFileExFromAppW): the previous stub returned OK with zero
// entries, so remove_tree thought save-tx/work was empty and hit ERROR_DIR_NOT_EMPTY (145).
int plat_fs_list(const char *dir, int (*cb)(const char *name, int kind, uint64_t size, void *ctx), void *ctx) {
    wchar_t *wide = wide_path(dir);
    if (!wide) {
        last_fs_error = ERROR_INVALID_NAME;
        return PLAT_FS_ERROR;
    }
    size_t n = wcslen(wide);
    wchar_t *pat = malloc((n + 3) * sizeof *pat);
    if (!pat) {
        free(wide);
        last_fs_error = ERROR_NOT_ENOUGH_MEMORY;
        return PLAT_FS_ERROR;
    }
    memcpy(pat, wide, n * sizeof *pat);
    pat[n] = L'\\';
    pat[n + 1] = L'*';
    pat[n + 2] = 0;
    free(wide);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExFromAppW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    free(pat);
    if (h == INVALID_HANDLE_VALUE) {
        last_fs_error = GetLastError();
        return last_fs_error == ERROR_FILE_NOT_FOUND ? PLAT_FS_OK : PLAT_FS_ERROR;
    }
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        char name[1024];
        if (!WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, (int)sizeof name, NULL, NULL)) continue;
        uint64_t size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        if (!cb(name, list_kind(&fd), size, ctx)) break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return PLAT_FS_OK;
}
PlatFile *plat_fs_create(const char *path, int *err) {
    wchar_t *wide = wide_path(path);
    if (!wide) {
        if (err) *err = PLAT_FS_ERROR;
        return NULL;
    }
    CREATEFILE2_EXTENDED_PARAMETERS options = {
        .dwSize = sizeof options,
        .dwFileAttributes = FILE_ATTRIBUTE_NORMAL,
        .dwFileFlags = FILE_FLAG_OVERLAPPED,
    };
    HANDLE handle = CreateFile2(wide, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, CREATE_NEW, &options);
    last_fs_error = GetLastError();
    free(wide);
    if (handle == INVALID_HANDLE_VALUE) {
        if (err) *err = last_fs_error == ERROR_FILE_EXISTS || last_fs_error == ERROR_ALREADY_EXISTS ? PLAT_FS_EXISTS
                                                                                                    : PLAT_FS_ERROR;
        return NULL;
    }
    if (err) *err = PLAT_FS_OK;
    return (PlatFile *)handle;
}
PlatFile *plat_fs_open(const char *path, int write, int *err) {
    wchar_t *wide = wide_path(path);
    if (!wide) {
        if (err) *err = PLAT_FS_ERROR;
        return NULL;
    }
    CREATEFILE2_EXTENDED_PARAMETERS options = {
        .dwSize = sizeof options,
        .dwFileAttributes = FILE_ATTRIBUTE_NORMAL,
        .dwFileFlags = FILE_FLAG_OVERLAPPED,
    };
    DWORD access = write ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
    HANDLE handle = CreateFile2(wide, access, FILE_SHARE_READ, write ? OPEN_ALWAYS : OPEN_EXISTING, &options);
    last_fs_error = GetLastError();
    free(wide);
    if (handle == INVALID_HANDLE_VALUE) {
        if (err) *err = PLAT_FS_ERROR;
        return NULL;
    }
    if (err) *err = PLAT_FS_OK;
    return (PlatFile *)handle;
}
int plat_fs_list_names(const char *dir, int (*cb)(const char *name, int kind, uint64_t size, void *ctx), void *ctx) {
    return plat_fs_list(dir, cb, ctx);
}
