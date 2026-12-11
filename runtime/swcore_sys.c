// The OS calls rust/swcore (RUST=1) makes, in C: the Rust is no_std (one static library for the PC and the PS4,
// whose libc has no Rust std), and struct dirent / struct stat differ between the platforms' C libraries.
#include "platform.h"  // (Windows: pread)

#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef O_BINARY
#define O_BINARY 0
#endif

void *swsys_dir_open(const char *path) { return opendir(path); }
void swsys_dir_close(void *d) { closedir(d); }

// The next entry of d whose name doesn't start with '.': its name (NUL-terminated, cut to cap) and kind, following
// links as stat does (1 directory, 2 regular file with its size, 0 anything else). 0 = no more entries.
int swsys_dir_next(void *d, const char *dir, char *name, size_t cap, int *kind, uint64_t *size) {
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        size_t n = strlen(e->d_name);
        if (n + 1 > cap) continue;
        memcpy(name, e->d_name, n + 1);
        char path[4096];
        struct stat st;
        *kind = 0, *size = 0;
        if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, e->d_name) < sizeof path && stat(path, &st) == 0) {
            if (S_ISDIR(st.st_mode)) *kind = 1;
            else if (S_ISREG(st.st_mode)) *kind = 2, *size = (uint64_t)st.st_size;
        }
        return 1;
    }
    return 0;
}

int swsys_is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}
int swsys_open(const char *path) { return open(path, O_RDONLY | O_BINARY); }
void swsys_close(int fd) { close(fd); }
int64_t swsys_fd_size(int fd) {
    struct stat st;
    return fstat(fd, &st) == 0 ? (int64_t)st.st_size : -1;
}
int64_t swsys_pread(int fd, void *dst, uint64_t n, uint64_t off) { return pread(fd, dst, n, (off_t)off); }
void swsys_log(const char *msg) { fprintf(stderr, "%s\n", msg); }
