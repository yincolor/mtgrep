#include "mt_platform.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <wchar.h>

/* ------------------------------------------------------------------ */
/* UTF-8 <-> UTF-16 helpers                                           */
/* ------------------------------------------------------------------ */

static wchar_t *wide_from_utf8(const char *s) {
    if (!s)
        return NULL;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (n <= 0) {
        cp = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(cp, flags, s, -1, NULL, 0);
    }
    if (n <= 0)
        return NULL;
    wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!w)
        return NULL;
    if (MultiByteToWideChar(cp, flags, s, -1, w, n) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}

static wchar_t *wide_path_from_utf8(const char *path) {
    wchar_t *w = wide_from_utf8(path);
    if (!w)
        return NULL;
    for (wchar_t *p = w; *p; p++) {
        if (*p == L'/')
            *p = L'\\';
    }
    size_t len = wcslen(w);
    if (len < 240)
        return w;
    wchar_t *full = _wfullpath(NULL, w, 0);
    if (full) {
        free(w);
        w = full;
        len = wcslen(w);
    }
    if (len >= 240) {
        bool unc = len >= 2 && w[0] == L'\\' && w[1] == L'\\';
        size_t prefix = unc ? 8 : 4;
        wchar_t *out = (wchar_t *)malloc((prefix + len + 1) * sizeof(wchar_t));
        if (out) {
            if (unc) {
                memcpy(out, L"\\\\?\\UNC\\", 8 * sizeof(wchar_t));
                wcscpy(out + 8, w + 2);
            } else {
                memcpy(out, L"\\\\?\\", 4 * sizeof(wchar_t));
                wcscpy(out + 4, w);
            }
        }
        free(w);
        w = out;
    }
    return w;
}

static char *utf8_from_wide(const wchar_t *ws) {
    if (!ws)
        return NULL;
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
    if (n <= 0)
        return NULL;
    char *s = (char *)malloc((size_t)n);
    if (!s)
        return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, ws, -1, s, n, NULL, NULL) <= 0) {
        free(s);
        return NULL;
    }
    return s;
}

static int errno_from_win(DWORD e) {
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_NAME:
        return ENOENT;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
        return EACCES;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
        return EEXIST;
    case ERROR_INVALID_HANDLE:
        return EBADF;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return ENOMEM;
    case ERROR_DIRECTORY:
        return ENOTDIR;
    case ERROR_FILENAME_EXCED_RANGE:
        return ENAMETOOLONG;
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:
        return EPIPE;
    default:
        return EIO;
    }
}

static int errno_from_windows_last(void) {
    return errno_from_win(GetLastError());
}

/* ------------------------------------------------------------------ */
/* Directory-handle table (synthetic dirfd values)                    */
/* ------------------------------------------------------------------ */

#define WIN_DIR_ID_BASE 0x40000000

struct win_dir {
    bool used;
    char *path;
    HANDLE find;
    WIN32_FIND_DATAW data;
    bool has_pending;
    bool eof;
};

static INIT_ONCE g_dir_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_dir_cs;
static struct win_dir *g_dirs;
static size_t g_dirs_cap;

static BOOL CALLBACK dir_once_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&g_dir_cs);
    return TRUE;
}

static void dir_lock(void) {
    InitOnceExecuteOnce(&g_dir_once, dir_once_cb, NULL, NULL);
    EnterCriticalSection(&g_dir_cs);
}

static void dir_unlock(void) {
    LeaveCriticalSection(&g_dir_cs);
}

static struct win_dir *dir_from_id_locked(int fd) {
    if (fd < WIN_DIR_ID_BASE)
        return NULL;
    size_t idx = (size_t)(fd - WIN_DIR_ID_BASE);
    if (idx >= g_dirs_cap || !g_dirs[idx].used)
        return NULL;
    return &g_dirs[idx];
}

static int dir_alloc(const char *path) {
    size_t idx = SIZE_MAX;
    dir_lock();
    for (size_t i = 0; i < g_dirs_cap; i++) {
        if (!g_dirs[i].used) {
            idx = i;
            break;
        }
    }
    if (idx == SIZE_MAX) {
        size_t ncap = g_dirs_cap ? g_dirs_cap * 2 : 16;
        struct win_dir *nd = (struct win_dir *)realloc(
            g_dirs, ncap * sizeof(*nd));
        if (!nd) {
            dir_unlock();
            errno = ENOMEM;
            return -1;
        }
        memset(nd + g_dirs_cap, 0, (ncap - g_dirs_cap) * sizeof(*nd));
        idx = g_dirs_cap;
        g_dirs = nd;
        g_dirs_cap = ncap;
    }
    char *copy = _strdup(path);
    if (!copy) {
        dir_unlock();
        errno = ENOMEM;
        return -1;
    }
    memset(&g_dirs[idx], 0, sizeof(g_dirs[idx]));
    g_dirs[idx].used = true;
    g_dirs[idx].path = copy;
    g_dirs[idx].find = INVALID_HANDLE_VALUE;
    dir_unlock();
    return (int)(WIN_DIR_ID_BASE + (int)idx);
}

/* ------------------------------------------------------------------ */
/* File and stat primitives                                           */
/* ------------------------------------------------------------------ */

static int open_fd_internal(const char *path, int flags) {
    if (!path || !*path) {
        errno = ENOENT;
        return -1;
    }
    wchar_t *wp = wide_path_from_utf8(path);
    if (!wp) {
        errno = ENOENT;
        return -1;
    }
    int crt = _O_BINARY | _O_NOINHERIT;
    int acc = flags & 3;
    if (acc == O_WRONLY)
        crt |= _O_WRONLY;
    else if (acc == O_RDWR)
        crt |= _O_RDWR;
    else
        crt |= _O_RDONLY;
    if (flags & O_CREAT)
        crt |= _O_CREAT;
    if (flags & O_TRUNC)
        crt |= _O_TRUNC;
    if (flags & O_APPEND)
        crt |= _O_APPEND;
    int fd = _wopen(wp, crt, _S_IREAD | _S_IWRITE);
    int e = errno;
    free(wp);
    if (fd < 0)
        errno = e;
    return fd;
}

int mt_open_fd(const char *path, int flags) {
    return open_fd_internal(path, flags);
}

int mt_close_fd(int fd) {
    if (fd >= WIN_DIR_ID_BASE) {
        dir_lock();
        struct win_dir *d = dir_from_id_locked(fd);
        if (d) {
            if (d->find != INVALID_HANDLE_VALUE)
                FindClose(d->find);
            free(d->path);
            memset(d, 0, sizeof(*d));
        }
        dir_unlock();
        return 0;
    }
    return _close(fd);
}

ssize_t mt_read_fd(int fd, void *buf, size_t n) {
    if (fd >= WIN_DIR_ID_BASE) {
        errno = EBADF;
        return -1;
    }
    unsigned int cnt = n > 0x7fffffffu ? 0x7fffffffu : (unsigned int)n;
    int r = _read(fd, buf, cnt);
    return (ssize_t)r;
}

ssize_t mt_write_fd(int fd, const void *buf, size_t n) {
    if (fd >= WIN_DIR_ID_BASE) {
        errno = EBADF;
        return -1;
    }
    unsigned int cnt = n > 0x7fffffffu ? 0x7fffffffu : (unsigned int)n;
    int r = _write(fd, buf, cnt);
    return (ssize_t)r;
}

int64_t mt_lseek_fd(int fd, int64_t off, int whence) {
    if (fd >= WIN_DIR_ID_BASE) {
        errno = EBADF;
        return -1;
    }
    return (int64_t)_lseeki64(fd, off, whence);
}

ssize_t mt_pread_fd(int fd, void *buf, size_t n, uint64_t off) {
    if (fd >= WIN_DIR_ID_BASE) {
        errno = EBADF;
        return -1;
    }
    int64_t saved = _lseeki64(fd, 0, SEEK_CUR);
    if (saved < 0)
        return -1;
    if (_lseeki64(fd, (int64_t)off, SEEK_SET) < 0) {
        int e = errno;
        _lseeki64(fd, saved, SEEK_SET);
        errno = e;
        return -1;
    }
    size_t done = 0;
    while (done < n) {
        int r = _read(fd, (char *)buf + done,
                      (unsigned int)((n - done) > 0x7fffffffu
                                         ? 0x7fffffffu
                                         : (n - done)));
        if (r < 0) {
            int e = errno;
            _lseeki64(fd, saved, SEEK_SET);
            errno = e;
            return -1;
        }
        if (r == 0)
            break;
        done += (size_t)r;
    }
    _lseeki64(fd, saved, SEEK_SET);
    return (ssize_t)done;
}

int mt_dup_fd(int fd) {
    int r = _dup(fd);
    if (r >= 0)
        _setmode(r, _O_BINARY);
    return r;
}

int mt_dup2_fd(int oldfd, int newfd) {
    return _dup2(oldfd, newfd);
}

int mt_isatty(int fd) {
    if (fd >= WIN_DIR_ID_BASE)
        return 0;
    return _isatty(fd);
}

ssize_t mt_getline(char **lineptr, size_t *n, FILE *stream) {
    if (!lineptr || !n || !stream)
        return -1;
    if (!*lineptr || *n == 0) {
        size_t cap = 128;
        char *p = (char *)malloc(cap);
        if (!p)
            return -1;
        *lineptr = p;
        *n = cap;
    }
    size_t len = 0;
    int c = EOF;
    while ((c = fgetc(stream)) != EOF) {
        if (len + 2 > *n) {
            size_t nc = *n * 2;
            if (nc < len + 2)
                nc = len + 2;
            char *p = (char *)realloc(*lineptr, nc);
            if (!p)
                return -1;
            *lineptr = p;
            *n = nc;
        }
        (*lineptr)[len++] = (char)c;
        if (c == '\n')
            break;
    }
    if (len == 0 && c == EOF)
        return -1;
    (*lineptr)[len] = '\0';
    return (ssize_t)len;
}

static void timespec_from_filetime(const FILETIME *ft, mt_timespec *ts) {
    ULARGE_INTEGER u;
    u.LowPart = ft->dwLowDateTime;
    u.HighPart = ft->dwHighDateTime;
    uint64_t ticks = (uint64_t)u.QuadPart;
    if (ticks < 116444736000000000ull) {
        ts->tv_sec = 0;
        ts->tv_nsec = 0;
        return;
    }
    ticks -= 116444736000000000ull;
    ts->tv_sec = (time_t)(ticks / 10000000ull);
    ts->tv_nsec = (long)((ticks % 10000000ull) * 100ull);
}

static void fill_ids_from_path(const wchar_t *wp, bool follow,
                               struct mt_stat *st) {
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
    if (!follow)
        flags |= FILE_FLAG_OPEN_REPARSE_POINT;
    HANDLE h = CreateFileW(wp, FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE |
                               FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, flags, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return;
    BY_HANDLE_FILE_INFORMATION info;
    if (GetFileInformationByHandle(h, &info)) {
        st->st_dev = (uint64_t)info.dwVolumeSerialNumber;
        st->st_ino = ((uint64_t)info.nFileIndexHigh << 32) |
                     (uint64_t)info.nFileIndexLow;
        st->st_nlink = (uint32_t)info.nNumberOfLinks;
        timespec_from_filetime(&info.ftLastAccessTime, &st->st_atim);
        timespec_from_filetime(&info.ftLastWriteTime, &st->st_mtim);
        timespec_from_filetime(&info.ftCreationTime, &st->st_ctim);
    }
    CloseHandle(h);
}

static int stat_common(const char *path, bool follow, struct mt_stat *st) {
    if (!path || !st) {
        errno = EINVAL;
        return -1;
    }
    if (!*path) {
        errno = ENOENT;
        return -1;
    }
    wchar_t *wp = wide_path_from_utf8(path);
    if (!wp) {
        errno = ENOENT;
        return -1;
    }
    WIN32_FILE_ATTRIBUTE_DATA fad;
    BOOL have_fad = GetFileAttributesExW(wp, GetFileExInfoStandard, &fad);
    DWORD attrs = have_fad ? fad.dwFileAttributes : GetFileAttributesW(wp);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        int e = errno_from_windows_last();
        free(wp);
        errno = e;
        return -1;
    }
    memset(st, 0, sizeof(*st));
    bool is_reparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    if ((!follow && is_reparse) || attrs & FILE_ATTRIBUTE_DIRECTORY) {
        st->st_size = have_fad
                          ? (((int64_t)fad.nFileSizeHigh << 32) |
                             (int64_t)fad.nFileSizeLow)
                          : 0;
        if (attrs & FILE_ATTRIBUTE_DIRECTORY)
            st->st_mode = _S_IFDIR | 0755;
        else if (!follow && is_reparse)
            st->st_mode = S_IFLNK | 0777;
        else
            st->st_mode = _S_IFREG | 0644;
        if (have_fad) {
            timespec_from_filetime(&fad.ftLastAccessTime, &st->st_atim);
            timespec_from_filetime(&fad.ftLastWriteTime, &st->st_mtim);
            timespec_from_filetime(&fad.ftCreationTime, &st->st_ctim);
        }
        st->st_nlink = 1;
        fill_ids_from_path(wp, follow, st);
        free(wp);
        return 0;
    }
    struct _stat64 crt;
    if (_wstat64(wp, &crt) != 0) {
        int e = errno;
        free(wp);
        errno = e;
        return -1;
    }
    st->st_size = (int64_t)crt.st_size;
    st->st_mode = (int)crt.st_mode;
    st->st_atim.tv_sec = crt.st_atime;
    st->st_mtim.tv_sec = crt.st_mtime;
    st->st_ctim.tv_sec = crt.st_ctime;
    st->st_nlink = 1;
    fill_ids_from_path(wp, follow, st);
    free(wp);
    return 0;
}

int mt_stat(const char *path, struct mt_stat *st) {
    return stat_common(path, true, st);
}

int mt_lstat(const char *path, struct mt_stat *st) {
    return stat_common(path, false, st);
}

int mt_fstat(int fd, struct mt_stat *st) {
    if (fd >= WIN_DIR_ID_BASE) {
        dir_lock();
        struct win_dir *d = dir_from_id_locked(fd);
        if (!d) {
            dir_unlock();
            errno = EBADF;
            return -1;
        }
        char *path = _strdup(d->path);
        dir_unlock();
        if (!path) {
            errno = ENOMEM;
            return -1;
        }
        int rc = stat_common(path, true, st);
        free(path);
        return rc;
    }
    struct _stat64 crt;
    if (_fstat64(fd, &crt) != 0)
        return -1;
    memset(st, 0, sizeof(*st));
    st->st_size = (int64_t)crt.st_size;
    st->st_mode = (int)crt.st_mode;
    st->st_atim.tv_sec = crt.st_atime;
    st->st_mtim.tv_sec = crt.st_mtime;
    st->st_ctim.tv_sec = crt.st_ctime;
    st->st_nlink = 1;
    intptr_t os = _get_osfhandle(fd);
    if (os != -1) {
        BY_HANDLE_FILE_INFORMATION info;
        if (GetFileInformationByHandle((HANDLE)os, &info)) {
            st->st_dev = (uint64_t)info.dwVolumeSerialNumber;
            st->st_ino = ((uint64_t)info.nFileIndexHigh << 32) |
                         (uint64_t)info.nFileIndexLow;
            st->st_nlink = (uint32_t)info.nNumberOfLinks;
            timespec_from_filetime(&info.ftLastAccessTime, &st->st_atim);
            timespec_from_filetime(&info.ftLastWriteTime, &st->st_mtim);
            timespec_from_filetime(&info.ftCreationTime, &st->st_ctim);
        }
    }
    return 0;
}

static char *join_dir_path(const char *base, const char *path) {
    if (!base || !*base)
        return _strdup(path);
    size_t bl = strlen(base);
    size_t pl = strlen(path);
    char *out = (char *)malloc(bl + pl + 2);
    if (!out)
        return NULL;
    memcpy(out, base, bl);
    size_t pos = bl;
    if (bl > 0 && base[bl - 1] != '/' && base[bl - 1] != '\\')
        out[pos++] = '/';
    memcpy(out + pos, path, pl + 1);
    return out;
}

static int dirfd_base_path_locked(int dirfd, const char *name,
                                  char **out_path) {
    if (dirfd >= WIN_DIR_ID_BASE) {
        struct win_dir *d = dir_from_id_locked(dirfd);
        if (!d) {
            errno = EBADF;
            return -1;
        }
        *out_path = join_dir_path(d->path, name);
        if (!*out_path) {
            errno = ENOMEM;
            return -1;
        }
        return 0;
    }
    if (dirfd == AT_FDCWD || dirfd < 0) {
        *out_path = _strdup(name);
        if (!*out_path) {
            errno = ENOMEM;
            return -1;
        }
        return 0;
    }
    errno = EBADF;
    return -1;
}

int mt_fstatat(int dirfd, const char *name, struct mt_stat *st, int flags) {
    if (!name) {
        errno = EINVAL;
        return -1;
    }
    char *path = NULL;
    dir_lock();
    int rc = dirfd_base_path_locked(dirfd, name, &path);
    dir_unlock();
    if (rc != 0)
        return -1;
    rc = stat_common(path, (flags & AT_SYMLINK_NOFOLLOW) == 0, st);
    int e = errno;
    free(path);
    errno = e;
    return rc;
}

int mt_openat_retry(int dirfd, const char *path, int flags) {
    if (!path || !*path) {
        errno = ENOENT;
        return -1;
    }
    if (dirfd >= WIN_DIR_ID_BASE) {
        char *full = NULL;
        dir_lock();
        int rc = dirfd_base_path_locked(dirfd, path, &full);
        dir_unlock();
        if (rc != 0)
            return -1;
        int out = mt_open_path_retry(AT_FDCWD, full, flags);
        int e = errno;
        free(full);
        errno = e;
        return out;
    }
    return mt_open_path_retry(dirfd, path, flags);
}

int mt_open_path_retry(int dirfd, const char *path, int flags) {
    if (!path || !*path) {
        errno = ENOENT;
        return -1;
    }
    char *base = NULL;
    if (dirfd >= WIN_DIR_ID_BASE) {
        dir_lock();
        int rc = dirfd_base_path_locked(dirfd, path, &base);
        dir_unlock();
        if (rc != 0)
            return -1;
        path = base;
    }
    int result = -1;
    if (flags & O_DIRECTORY) {
        struct mt_stat st;
        if (mt_stat(path, &st) != 0) {
            result = -1;
        } else if (!S_ISDIR(st.st_mode)) {
            errno = ENOTDIR;
            result = -1;
        } else {
            result = dir_alloc(path);
        }
    } else {
        result = open_fd_internal(path, flags);
    }
    int e = errno;
    free(base);
    errno = e;
    return result;
}

int mt_stat_path(const char *path, struct mt_stat *st) {
    return mt_stat(path, st);
}

/* ------------------------------------------------------------------ */
/* Directory enumeration                                              */
/* ------------------------------------------------------------------ */

static unsigned char dtype_from_attrs(DWORD attrs) {
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT)
        return DT_LNK;
    if (attrs & FILE_ATTRIBUTE_DIRECTORY)
        return DT_DIR;
    return DT_REG;
}

ssize_t mt_getdents(int dirfd, void *buf, size_t cap) {
    if (dirfd < WIN_DIR_ID_BASE) {
        errno = EBADF;
        return -1;
    }
    dir_lock();
    struct win_dir *d = dir_from_id_locked(dirfd);
    if (!d) {
        dir_unlock();
        errno = EBADF;
        return -1;
    }
    if (d->find == INVALID_HANDLE_VALUE && !d->eof) {
        size_t pl = strlen(d->path);
        char *pat = (char *)malloc(pl + 3);
        if (!pat) {
            dir_unlock();
            errno = ENOMEM;
            return -1;
        }
        memcpy(pat, d->path, pl);
        if (pl > 0 && d->path[pl - 1] != '/' && d->path[pl - 1] != '\\')
            pat[pl++] = '/';
        pat[pl++] = '*';
        pat[pl] = '\0';
        wchar_t *wp = wide_path_from_utf8(pat);
        free(pat);
        if (!wp) {
            dir_unlock();
            errno = ENOENT;
            return -1;
        }
        d->find = FindFirstFileW(wp, &d->data);
        DWORD err = GetLastError();
        free(wp);
        if (d->find == INVALID_HANDLE_VALUE) {
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_NO_MORE_FILES) {
                d->eof = true;
                dir_unlock();
                return 0;
            }
            dir_unlock();
            errno = errno_from_win(err);
            return -1;
        }
        d->has_pending = true;
    }
    size_t pos = 0;
    while (pos + offsetof(struct mt_dirent64, d_name) + 1 <= cap) {
        if (!d->has_pending) {
            if (d->eof || d->find == INVALID_HANDLE_VALUE)
                break;
            if (!FindNextFileW(d->find, &d->data)) {
                DWORD err = GetLastError();
                if (err == ERROR_NO_MORE_FILES) {
                    d->eof = true;
                }
                FindClose(d->find);
                d->find = INVALID_HANDLE_VALUE;
                break;
            }
            d->has_pending = true;
        }
        if (!d->has_pending)
            break;
        char *name = utf8_from_wide(d->data.cFileName);
        if (!name) {
            d->has_pending = false;
            continue;
        }
        size_t nl = strlen(name);
        size_t reclen = offsetof(struct mt_dirent64, d_name) + nl + 1;
        reclen = (reclen + 7) & ~(size_t)7;
        if (pos + reclen > cap) {
            free(name);
            break;
        }
        struct mt_dirent64 *de =
            (struct mt_dirent64 *)(void *)((char *)buf + pos);
        de->d_ino = 0;
        de->d_off = 0;
        de->d_reclen = (unsigned short)reclen;
        de->d_type = dtype_from_attrs(d->data.dwFileAttributes);
        memcpy(de->d_name, name, nl + 1);
        if (reclen > offsetof(struct mt_dirent64, d_name) + nl + 1) {
            memset(de->d_name + nl + 1, 0,
                   reclen - offsetof(struct mt_dirent64, d_name) - nl - 1);
        }
        free(name);
        pos += reclen;
        d->has_pending = false;
    }
    dir_unlock();
    return (ssize_t)pos;
}

/* ------------------------------------------------------------------ */
/* Time, CPU count, misc                                              */
/* ------------------------------------------------------------------ */

void mt_platform_init(void) {
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
}

uint64_t mt_monotonic_ns(void) {
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (freq.QuadPart == 0)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    uint64_t f = (uint64_t)freq.QuadPart;
    uint64_t c = (uint64_t)now.QuadPart;
    if (f == 0)
        return 0;
    uint64_t sec = c / f;
    uint64_t rem = c % f;
    return sec * 1000000000ull + (rem * 1000000000ull) / f;
}

int mt_available_cpus(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
}

const char *mt_home_dir(void) {
    const char *home = getenv("HOME");
    if (home && *home)
        return home;
    home = getenv("USERPROFILE");
    return home && *home ? home : "";
}

int mt_gethostname(char *buf, size_t cap) {
    if (!buf || cap == 0) {
        errno = EINVAL;
        return -1;
    }
    DWORD n = (DWORD)(cap > 0xffffffffu ? 0xffffffffu : cap);
    if (!GetComputerNameA(buf, &n)) {
        buf[0] = '\0';
        return -1;
    }
    if (n >= cap)
        n = (DWORD)(cap - 1);
    buf[n] = '\0';
    return 0;
}

/* ------------------------------------------------------------------ */
/* Process spawning                                                   */
/* ------------------------------------------------------------------ */

struct mt_process {
    HANDLE hprocess;
};

struct wbuf {
    wchar_t *p;
    size_t len;
    size_t cap;
};

static bool wbuf_reserve(struct wbuf *b, size_t add) {
    if (b->len + add + 1 <= b->cap)
        return true;
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->len + add + 1)
        nc *= 2;
    wchar_t *np = (wchar_t *)realloc(b->p, nc * sizeof(wchar_t));
    if (!np)
        return false;
    b->p = np;
    b->cap = nc;
    return true;
}

static bool wbuf_char(struct wbuf *b, wchar_t c) {
    if (!wbuf_reserve(b, 1))
        return false;
    b->p[b->len++] = c;
    b->p[b->len] = L'\0';
    return true;
}

static bool append_quoted_arg(struct wbuf *b, const char *arg, bool is_exe) {
    wchar_t *w = wide_from_utf8(arg);
    if (!w)
        return false;
    if (is_exe) {
        for (wchar_t *p = w; *p; p++) {
            if (*p == L'/')
                *p = L'\\';
        }
    }
    bool quote = *w == L'\0' || wcspbrk(w, L" \t\n\v\"") != NULL;
    bool ok = true;
    if (quote)
        ok = wbuf_char(b, L'"');
    for (const wchar_t *p = w; ok && *p != L'\0'; p++) {
        size_t slashes = 0;
        while (*p == L'\\') {
            slashes++;
            p++;
        }
        if (*p == L'\0') {
            size_t nslash = quote ? slashes * 2 : slashes;
            for (size_t i = 0; i < nslash && ok; i++)
                ok = wbuf_char(b, L'\\');
            break;
        }
        if (*p == L'"') {
            for (size_t i = 0; i < slashes * 2 + 1 && ok; i++)
                ok = wbuf_char(b, L'\\');
            if (ok)
                ok = wbuf_char(b, L'"');
        } else {
            for (size_t i = 0; i < slashes && ok; i++)
                ok = wbuf_char(b, L'\\');
            if (ok)
                ok = wbuf_char(b, *p);
        }
    }
    if (ok && quote)
        ok = wbuf_char(b, L'"');
    free(w);
    return ok;
}

static bool build_cmdline(const char *const *argv, struct wbuf *b) {
    for (size_t i = 0; argv[i]; i++) {
        if (i > 0 && !wbuf_char(b, L' '))
            return false;
        if (!append_quoted_arg(b, argv[i], i == 0))
            return false;
    }
    return b->p != NULL;
}

static HANDLE open_nul_read(bool inheritable) {
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = inheritable ? TRUE : FALSE;
    return CreateFileW(L"NUL", GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}

int mt_spawn(const char *const *argv, int stdin_fd, int *stdout_fd,
             struct mt_process **out_proc) {
    if (!argv || !argv[0] || !stdout_fd || !out_proc) {
        errno = EINVAL;
        return -1;
    }
    struct wbuf cmd = {0};
    if (!build_cmdline(argv, &cmd)) {
        free(cmd.p);
        errno = ENOMEM;
        return -1;
    }
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE child_in = INVALID_HANDLE_VALUE;
    HANDLE nul_in = INVALID_HANDLE_VALUE;
    if (stdin_fd >= 0) {
        intptr_t os = _get_osfhandle(stdin_fd);
        if (os != -1) {
            DuplicateHandle(GetCurrentProcess(), (HANDLE)os,
                            GetCurrentProcess(), &child_in, 0, TRUE,
                            DUPLICATE_SAME_ACCESS);
        }
        if (child_in == INVALID_HANDLE_VALUE) {
            nul_in = open_nul_read(true);
            child_in = nul_in;
        }
    } else {
        nul_in = open_nul_read(true);
        child_in = nul_in;
    }
    if (child_in == INVALID_HANDLE_VALUE) {
        int e = errno_from_windows_last();
        free(cmd.p);
        errno = e;
        return -1;
    }

    HANDLE out_read = INVALID_HANDLE_VALUE;
    HANDLE out_write = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&out_read, &out_write, &sa, 0)) {
        int e = errno_from_windows_last();
        if (child_in != INVALID_HANDLE_VALUE && child_in != nul_in)
            CloseHandle(child_in);
        if (nul_in != INVALID_HANDLE_VALUE)
            CloseHandle(nul_in);
        free(cmd.p);
        errno = e;
        return -1;
    }
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);

    HANDLE child_err = INVALID_HANDLE_VALUE;
    HANDLE parent_err = GetStdHandle(STD_ERROR_HANDLE);
    if (parent_err && parent_err != INVALID_HANDLE_VALUE) {
        DuplicateHandle(GetCurrentProcess(), parent_err,
                        GetCurrentProcess(), &child_err, 0, TRUE,
                        DUPLICATE_SAME_ACCESS);
    }
    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = child_in;
    si.hStdOutput = out_write;
    si.hStdError = child_err != INVALID_HANDLE_VALUE ? child_err : parent_err;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    BOOL ok = CreateProcessW(NULL, cmd.p, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    DWORD err = GetLastError();
    free(cmd.p);
    CloseHandle(out_write);
    if (child_in != INVALID_HANDLE_VALUE && child_in != nul_in)
        CloseHandle(child_in);
    if (nul_in != INVALID_HANDLE_VALUE)
        CloseHandle(nul_in);
    if (child_err != INVALID_HANDLE_VALUE)
        CloseHandle(child_err);
    if (!ok) {
        CloseHandle(out_read);
        errno = errno_from_win(err);
        return -1;
    }
    CloseHandle(pi.hThread);
    int crtfd = _open_osfhandle((intptr_t)out_read,
                                _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (crtfd < 0) {
        int e = errno;
        CloseHandle(out_read);
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hProcess);
        errno = e;
        return -1;
    }
    struct mt_process *p = (struct mt_process *)calloc(1, sizeof(*p));
    if (!p) {
        _close(crtfd);
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hProcess);
        errno = ENOMEM;
        return -1;
    }
    p->hprocess = pi.hProcess;
    *stdout_fd = crtfd;
    *out_proc = p;
    return 0;
}

bool mt_process_wait(struct mt_process *p, int *exit_code) {
    if (!p || !p->hprocess)
        return false;
    DWORD wait = WaitForSingleObject(p->hprocess, INFINITE);
    if (wait != WAIT_OBJECT_0) {
        if (exit_code)
            *exit_code = -1;
        return false;
    }
    DWORD code = 0;
    if (!GetExitCodeProcess(p->hprocess, &code)) {
        if (exit_code)
            *exit_code = -1;
        return false;
    }
    if (exit_code)
        *exit_code = (int)code;
    return true;
}

void mt_process_terminate(struct mt_process *p) {
    if (p && p->hprocess)
        TerminateProcess(p->hprocess, 1);
}

void mt_process_free(struct mt_process *p) {
    if (!p)
        return;
    if (p->hprocess)
        CloseHandle(p->hprocess);
    free(p);
}
