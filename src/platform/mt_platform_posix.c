#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "mt_platform.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

int mt_openat_retry(int dirfd, const char *path, int flags) {
    for (int attempt = 0;; attempt++) {
        int fd = openat(dirfd, path, flags, 0666);
        if (fd >= 0 || (errno != EMFILE && errno != ENFILE) ||
            attempt >= 500)
            return fd;
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
}

int mt_open_path_retry(int dirfd, const char *path, int flags) {
    if (!path) {
        errno = EINVAL;
        return -1;
    }
    size_t len = strlen(path);
    if (len == 0) {
        errno = ENOENT;
        return -1;
    }
    if (len < 4096)
        return mt_openat_retry(dirfd, path, flags);

    int cur;
    bool owned = false;
    const char *p = path;
    if (*p == '/') {
        int root_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
#ifdef O_PATH
        root_flags = O_PATH | O_DIRECTORY | O_CLOEXEC;
#endif
        cur = mt_openat_retry(AT_FDCWD, "/", root_flags);
        if (cur < 0)
            return -1;
        owned = true;
        while (*p == '/')
            p++;
    } else {
        cur = dirfd;
    }
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t clen = slash ? (size_t)(slash - p) : strlen(p);
        bool last = slash == NULL;
        if (clen > 0) {
            char *comp = malloc(clen + 1);
            if (!comp) {
                int e = errno;
                if (owned)
                    close(cur);
                errno = e;
                return -1;
            }
            memcpy(comp, p, clen);
            comp[clen] = '\0';
            int f;
            if (last) {
                f = mt_openat_retry(cur, comp, flags);
            } else {
                int df = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
#ifdef O_PATH
                df = O_PATH | O_DIRECTORY | O_CLOEXEC;
#endif
                f = mt_openat_retry(cur, comp, df);
            }
            free(comp);
            if (f < 0) {
                int e = errno;
                if (owned)
                    close(cur);
                errno = e;
                return -1;
            }
            if (last) {
                if (owned)
                    close(cur);
                return f;
            }
            if (owned)
                close(cur);
            cur = f;
            owned = true;
        }
        if (!slash)
            break;
        p = slash + 1;
        while (*p == '/')
            p++;
        if (*p == '\0') {
            int f = mt_openat_retry(cur, ".", flags);
            int e = errno;
            if (owned)
                close(cur);
            errno = e;
            return f;
        }
    }
    if (owned)
        close(cur);
    errno = ENOENT;
    return -1;
}

int mt_stat_path(const char *path, struct stat *st) {
    if (!path || !st) {
        errno = EINVAL;
        return -1;
    }
    if (strlen(path) < 4096)
        return stat(path, st);
    int flags = O_CLOEXEC;
#ifdef O_PATH
    flags |= O_PATH;
#else
    flags |= O_RDONLY | O_NOCTTY;
#endif
    int fd = mt_open_path_retry(AT_FDCWD, path, flags);
    if (fd < 0)
        return -1;
    int rc = fstat(fd, st);
    int e = errno;
    close(fd);
    errno = e;
    return rc;
}

ssize_t mt_getdents(int dirfd, void *buf, size_t cap) {
#ifdef SYS_getdents64
    long r = syscall(SYS_getdents64, dirfd, buf, cap);
    return (ssize_t)r;
#else
    (void)dirfd;
    (void)buf;
    (void)cap;
    errno = ENOSYS;
    return -1;
#endif
}

void mt_platform_init(void) {
}

uint64_t mt_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int mt_available_cpus(void) {
#if defined(CPU_COUNT) && !defined(__CPPCHECK__)
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        int n = CPU_COUNT(&set);
        if (n > 0)
            return n;
    }
#endif
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

const char *mt_home_dir(void) {
    const char *home = getenv("HOME");
    return home && *home ? home : "";
}

int mt_gethostname(char *buf, size_t cap) {
    if (!buf || cap == 0) {
        errno = EINVAL;
        return -1;
    }
    return gethostname(buf, cap);
}

struct mt_process {
    pid_t pid;
};

int mt_spawn(const char *const *argv, int stdin_fd, int *stdout_fd,
             struct mt_process **out_proc) {
    if (!argv || !argv[0] || !stdout_fd || !out_proc) {
        errno = EINVAL;
        return -1;
    }
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0)
        return -1;
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(pfd[0]);
        close(pfd[1]);
        errno = e;
        return -1;
    }
    if (pid == 0) {
        if (stdin_fd >= 0) {
            if (dup2(stdin_fd, STDIN_FILENO) < 0)
                _exit(127);
        } else {
            int dn = open("/dev/null", O_RDONLY);
            if (dn >= 0) {
                if (dup2(dn, STDIN_FILENO) < 0)
                    _exit(127);
                if (dn > 2)
                    close(dn);
            }
        }
        if (dup2(pfd[1], STDOUT_FILENO) < 0)
            _exit(127);
        close(pfd[0]);
        close(pfd[1]);
        execvp(argv[0], (char *const *)(uintptr_t)argv);
        _exit(127);
    }
    close(pfd[1]);
    struct mt_process *p = calloc(1, sizeof(*p));
    if (!p) {
        close(pfd[0]);
        waitpid(pid, NULL, 0);
        errno = ENOMEM;
        return -1;
    }
    p->pid = pid;
    *stdout_fd = pfd[0];
    *out_proc = p;
    return 0;
}

bool mt_process_wait(struct mt_process *p, int *exit_code) {
    if (!p)
        return false;
    int status = 0;
    while (waitpid(p->pid, &status, 0) < 0) {
        if (errno == EINTR)
            continue;
        if (exit_code)
            *exit_code = -1;
        return false;
    }
    if (WIFEXITED(status)) {
        if (exit_code)
            *exit_code = WEXITSTATUS(status);
        return true;
    }
    if (exit_code)
        *exit_code = -1;
    return false;
}

void mt_process_terminate(struct mt_process *p) {
    if (p && p->pid > 0)
        kill(p->pid, SIGTERM);
}

void mt_process_free(struct mt_process *p) {
    free(p);
}
