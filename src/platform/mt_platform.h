#ifndef MT_PLATFORM_H
#define MT_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <direct.h>
#include <errno.h>

#if defined(_MSC_VER) && !defined(_SSIZE_T_DEFINED)
typedef intptr_t ssize_t;
#define _SSIZE_T_DEFINED 1
#endif
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef SIZE_MAX
#define SIZE_MAX ((size_t)-1)
#endif

#ifndef EINTR
#define EINTR 4
#endif
#ifndef ENOENT
#define ENOENT 2
#endif
#ifndef EIO
#define EIO 5
#endif
#ifndef EBADF
#define EBADF 9
#endif
#ifndef EAGAIN
#define EAGAIN 11
#endif
#ifndef ENOMEM
#define ENOMEM 12
#endif
#ifndef EACCES
#define EACCES 13
#endif
#ifndef EEXIST
#define EEXIST 17
#endif
#ifndef EXDEV
#define EXDEV 18
#endif
#ifndef ENOTDIR
#define ENOTDIR 20
#endif
#ifndef EISDIR
#define EISDIR 21
#endif
#ifndef EINVAL
#define EINVAL 22
#endif
#ifndef EMFILE
#define EMFILE 24
#endif
#ifndef ENFILE
#define ENFILE 23
#endif
#ifndef ENOSPC
#define ENOSPC 28
#endif
#ifndef EPIPE
#define EPIPE 32
#endif
#ifndef ENAMETOOLONG
#define ENAMETOOLONG 38
#endif
#ifndef ENOSYS
#define ENOSYS 40
#endif
#ifndef EILSEQ
#define EILSEQ 42
#endif
#ifndef E2BIG
#define E2BIG 7
#endif

/* Portable timestamp type: aliases struct timespec on POSIX and avoids
 * clashing with MSVC's own struct timespec definition on Windows. */
typedef struct mt_timespec {
    time_t tv_sec;
    long tv_nsec;
} mt_timespec;

/* Portable stat structure matching the fields used by mtgrep. */
struct mt_stat {
    int64_t st_size;
    int st_mode;
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_nlink;
    mt_timespec st_atim;
    mt_timespec st_mtim;
    mt_timespec st_ctim;
};

/* Use mt_stat instead of the CRT struct stat (which lacks st_mtim etc.). */
#define stat mt_stat

#ifndef S_IFLNK
#define S_IFLNK 0120000
#endif
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef S_ISFIFO
#define S_ISFIFO(m) (((m) & _S_IFMT) == _S_IFIFO)
#endif
#ifndef S_ISCHR
#define S_ISCHR(m) (((m) & _S_IFMT) == _S_IFCHR)
#endif
#ifndef S_ISBLK
#define S_ISBLK(m) 0
#endif
#ifndef S_ISLNK
#define S_ISLNK(m) (((m) & _S_IFMT) == S_IFLNK)
#endif

/* We use our own flag values on Windows and translate them in the platform
 * layer.  Define after <fcntl.h> so they do not depend on MSVC extensions. */
#undef O_RDONLY
#undef O_WRONLY
#undef O_RDWR
#undef O_CREAT
#undef O_TRUNC
#undef O_APPEND
#undef O_BINARY
#undef O_CLOEXEC
#undef O_NOCTTY
#undef O_DIRECTORY
#undef O_PATH
#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_RDWR 0x0002
#define O_CREAT 0x0100
#define O_TRUNC 0x0200
#define O_APPEND 0x0400
#define O_BINARY 0x8000
#define O_CLOEXEC 0x10000
#define O_NOCTTY 0x20000
#define O_DIRECTORY 0x40000
#define O_PATH 0x80000

#ifndef AT_FDCWD
#define AT_FDCWD (-100)
#endif
#ifndef AT_SYMLINK_NOFOLLOW
#define AT_SYMLINK_NOFOLLOW 0x100
#endif

#ifndef DT_UNKNOWN
#define DT_UNKNOWN 0
#define DT_FIFO 1
#define DT_CHR 2
#define DT_DIR 4
#define DT_BLK 6
#define DT_REG 8
#define DT_LNK 10
#define DT_SOCK 12
#endif

struct mt_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[1];
};

/* MSVC-compatible string/stdio shims. */
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#define strtok_r strtok_s
#define getcwd _getcwd
#define isatty mt_isatty
#define open mt_open_fd
#define close mt_close_fd
#define read mt_read_fd
#define write mt_write_fd
#define lseek mt_lseek_fd
#define pread mt_pread_fd
#define dup mt_dup_fd
#define dup2 mt_dup2_fd
#define fstat mt_fstat
#define lstat mt_lstat
#define fstatat mt_fstatat
#define getline mt_getline

static inline void *mt_memrchr(const void *s, int c, size_t n) {
    const unsigned char *p = (const unsigned char *)s;
    while (n > 0) {
        n--;
        if (p[n] == (unsigned char)c)
            return (void *)(p + n);
    }
    return NULL;
}
#define memrchr mt_memrchr

static inline size_t mt_strnlen(const char *s, size_t n) {
    size_t i = 0;
    while (i < n && s[i] != '\0')
        i++;
    return i;
}
#define strnlen mt_strnlen

#else /* POSIX */

#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <dirent.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef DT_UNKNOWN
#define DT_UNKNOWN 0
#define DT_FIFO 1
#define DT_CHR 2
#define DT_DIR 4
#define DT_BLK 6
#define DT_REG 8
#define DT_LNK 10
#define DT_SOCK 12
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif

typedef struct timespec mt_timespec;

struct mt_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[1];
};

#define mt_open_fd open
#define mt_close_fd close
#define mt_read_fd read
#define mt_write_fd write
#define mt_lseek_fd lseek
#define mt_pread_fd pread
#define mt_dup_fd dup
#define mt_dup2_fd dup2
#define mt_isatty isatty
#define mt_fstat fstat
#define mt_lstat lstat
#define mt_fstatat fstatat
#define mt_getline getline
#define mt_stat stat

#endif /* _WIN32 */

/* Filesystem and platform helpers implemented per platform. */
int mt_openat_retry(int dirfd, const char *path, int flags);
int mt_open_path_retry(int dirfd, const char *path, int flags);
int mt_stat_path(const char *path, struct stat *st);
ssize_t mt_getdents(int dirfd, void *buf, size_t cap);

void mt_platform_init(void);
uint64_t mt_monotonic_ns(void);
int mt_available_cpus(void);
const char *mt_home_dir(void);
int mt_gethostname(char *buf, size_t cap);

/* Process spawning abstraction (replaces fork/exec/pipes). */
struct mt_process;
int mt_spawn(const char *const *argv, int stdin_fd, int *stdout_fd,
             struct mt_process **out_proc);
bool mt_process_wait(struct mt_process *p, int *exit_code);
void mt_process_terminate(struct mt_process *p);
void mt_process_free(struct mt_process *p);

#ifdef _WIN32
ssize_t mt_getline(char **lineptr, size_t *n, FILE *stream);
int mt_open_fd(const char *path, int flags);
int mt_close_fd(int fd);
ssize_t mt_read_fd(int fd, void *buf, size_t n);
ssize_t mt_write_fd(int fd, const void *buf, size_t n);
int64_t mt_lseek_fd(int fd, int64_t off, int whence);
ssize_t mt_pread_fd(int fd, void *buf, size_t n, uint64_t off);
int mt_dup_fd(int fd);
int mt_dup2_fd(int oldfd, int newfd);
int mt_isatty(int fd);
int mt_stat(const char *path, struct mt_stat *st);
int mt_lstat(const char *path, struct mt_stat *st);
int mt_fstat(int fd, struct mt_stat *st);
int mt_fstatat(int dirfd, const char *name, struct mt_stat *st, int flags);
#endif

#endif /* MT_PLATFORM_H */
