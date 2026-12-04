// Positional reads for files accessible to the UWP app container.
#include <windows.h>
#include <stdlib.h>

#include "platform.h"

static PlatFile *open_read(const char *path, DWORD flags) {
    if (!path || !*path) return NULL;
    int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (!chars) return NULL;
    wchar_t *wide = malloc((size_t)chars * sizeof *wide);
    if (!wide) return NULL;
    HANDLE handle = INVALID_HANDLE_VALUE;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, chars)) {
        CREATEFILE2_EXTENDED_PARAMETERS options = {
            .dwSize = sizeof options,
            .dwFileAttributes = FILE_ATTRIBUTE_NORMAL,
            .dwFileFlags = FILE_FLAG_OVERLAPPED | flags,
        };
        handle = CreateFile2(wide, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, &options);
    }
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
