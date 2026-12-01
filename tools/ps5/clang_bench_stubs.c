// libc functions LLVM links that a PS5 title's libc.prx does not export (the payload SDK's static libc has them).
// None is on a path the benchmark needs, so each says "not available" the way POSIX allows:
// getpwnam_r (`~user` in paths), posix_madvise (an advisory hint), sbrk (malloc statistics), strsignal (names).
#include <errno.h>
#include <pwd.h>
#include <stddef.h>
#include <stdint.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>


// The SDK's .so stubs name several of these too, so the linker would publish them as exports of the title, which
// ps5-native-tool refuses ("does not yet publish application exports"): build_clang_bench.py's version script keeps
// them local.

int getpwnam_r(const char *name, struct passwd *pwd, char *buf, size_t size, struct passwd **result) {
    (void)name, (void)pwd, (void)buf, (void)size;
    *result = NULL;
    return ENOENT;
}

int posix_madvise(void *addr, size_t len, int advice) {
    (void)addr, (void)len, (void)advice;
    return 0;
}

void *sbrk(intptr_t increment) {
    (void)increment;
    errno = ENOMEM;
    return (void *)-1;
}

char *strsignal(int sig) {
    (void)sig;
    return (char *)"signal";
}

// Declared by the SDK but exported by no module a title loads (link-title.sh: "null at run time"). The ones LLVM
// may really call get a working version: isatty (diagnostic colours), umask, mkstemp (temporary files).

int isatty(int fd) {
    (void)fd;
    errno = ENOTTY;
    return 0;
}

mode_t umask(mode_t mask) {
    (void)mask;
    return 022;
}

int mkstemp(char *template_) {
    size_t n = 0;
    while (template_[n]) n++;
    if (n < 6) { errno = EINVAL; return -1; }
    static const char digits[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    unsigned long seed = (unsigned long)time(NULL) ^ (unsigned long)(uintptr_t)template_;
    for (int attempt = 0; attempt < 100; attempt++) {
        for (size_t i = n - 6; i < n; i++) {
            seed = seed * 6364136223846793005ul + 1442695040888963407ul;
            template_[i] = digits[(seed >> 33) % 36];
        }
        int fd = open(template_, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    return -1;
}

int fchown(int fd, uid_t owner, gid_t group) { (void)fd, (void)owner, (void)group; return 0; }
pid_t fork(void) { errno = ENOSYS; return -1; }
pid_t setsid(void) { errno = EPERM; return -1; }
pid_t wait4(pid_t pid, int *status, int options, struct rusage *ru) {
    (void)pid, (void)status, (void)options, (void)ru;
    errno = ECHILD;
    return -1;
}
int statfs(const char *path, struct statfs *buf) { (void)path, (void)buf; errno = ENOSYS; return -1; }
int fstatfs(int fd, struct statfs *buf) { (void)fd, (void)buf; errno = ENOSYS; return -1; }
int link(const char *from, const char *to) { (void)from, (void)to; errno = EPERM; return -1; }
int symlink(const char *from, const char *to) { (void)from, (void)to; errno = EPERM; return -1; }
ssize_t readlink(const char *path, char *buf, size_t size) {
    (void)path, (void)buf, (void)size;
    errno = EINVAL;   // "not a symlink": the console's data partitions have none for us
    return -1;
}
// libc++ (linked by shaderc) imports it; no limit to report, which POSIX spells -1 with errno unchanged. Kept
// through a relocatable link's --gc-sections (ps5build/placeholder.py): libc++ joins only at the final link.
__attribute__((used, retain)) long pathconf(const char *path, int name) { (void)path, (void)name; return -1; }
