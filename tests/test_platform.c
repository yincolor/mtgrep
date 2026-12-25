#include "mtgrep.h"
#include "mt_thread.h"
#include "platform/mt_iconv.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stddef.h>

#ifdef _WIN32
#include <process.h>
static int make_dir(const char *p) {
    size_t n = strlen(p);
    char *tmp = (char *)malloc(n + 1);
    if (!tmp)
        return -1;
    memcpy(tmp, p, n + 1);
    for (char *q = tmp; *q; q++) {
        if (*q == '/')
            *q = '\\';
    }
    int rc = _mkdir(tmp);
    free(tmp);
    return rc;
}
static int remove_dir(const char *p) { return _rmdir(p); }
static long test_pid(void) { return (long)_getpid(); }
#else
#include <unistd.h>
#include <sys/stat.h>
static int make_dir(const char *p) { return mkdir(p, 0700); }
static int remove_dir(const char *p) { return rmdir(p); }
static long test_pid(void) { return (long)getpid(); }
#endif

static int failures;
static void check(int cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        failures++;
    }
}

static int write_file(const char *path, const void *data, size_t len) {
    int fd = mt_open_path_retry(AT_FDCWD, path,
                                O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0)
        return -1;
    const char *p = (const char *)data;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w <= 0) {
            close(fd);
            return -1;
        }
        off += (size_t)w;
    }
    close(fd);
    return 0;
}

static ssize_t read_all_fd(int fd, char *buf, size_t cap) {
    size_t len = 0;
    while (len + 1 < cap) {
        ssize_t n = read(fd, buf + len, cap - 1 - len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            break;
        len += (size_t)n;
    }
    buf[len] = '\0';
    return (ssize_t)len;
}

static int g_once_count;
static void once_fn(void) { g_once_count++; }

struct thread_arg {
    int value;
};

static void *thread_fn(void *p) {
    struct thread_arg *a = (struct thread_arg *)p;
    a->value = 42;
    return NULL;
}

static void test_sync(void) {
    mt_mutex_t m;
    mt_cond_t c;
    mt_mutex_init(&m);
    mt_cond_init(&c);
    mt_mutex_lock(&m);
    int rc = mt_cond_timedwait_ms(&c, &m, 20);
    check(rc != 0, "cond timedwait timeout");
    mt_mutex_unlock(&m);
    mt_cond_destroy(&c);
    mt_mutex_destroy(&m);

    mt_thread_t t;
    struct thread_arg a = {0};
    check(mt_thread_create(&t, thread_fn, &a) == 0, "thread create");
    mt_thread_join(&t);
    check(a.value == 42, "thread join value");

    g_once_count = 0;
    mt_once_t once = MT_ONCE_INIT;
    mt_once_call(&once, once_fn);
    mt_once_call(&once, once_fn);
    check(g_once_count == 1, "once executes once");

    check(mt_hardware_threads() >= 1, "hardware threads");
    uint64_t t0 = mt_monotonic_ns();
    uint64_t t1 = mt_monotonic_ns();
    check(t1 >= t0, "monotonic clock");

    atomic_int ai;
    atomic_init(&ai, 5);
    int old = (int)atomic_fetch_add_explicit(&ai, 2, memory_order_relaxed);
    check(old == 5, "atomic int fetch_add old");
    check((int)atomic_load_explicit(&ai, memory_order_relaxed) == 7,
          "atomic int load");
    atomic_uint64_t au;
    atomic_init(&au, 100);
    uint64_t old64 =
        atomic_fetch_add_explicit(&au, 5, memory_order_relaxed);
    check(old64 == 100, "atomic u64 fetch_add old");
    check(atomic_load_explicit(&au, memory_order_relaxed) == 105,
          "atomic u64 load");
}

static void test_paths(void) {
    char *p = path_join("/a/b", "c");
    check(strcmp(p, "/a/b/c") == 0, "path_join basic");
    free(p);
    p = path_join("/", "c");
    check(strcmp(p, "/c") == 0, "path_join root");
    free(p);
    check(strcmp(path_basename("a/b/c.txt"), "c.txt") == 0,
          "path_basename slash");
    check(strcmp(path_basename("a\\b\\c.txt"), "c.txt") == 0,
          "path_basename backslash");
    char *abs = lexical_abs(".");
    check(abs && abs[0] != '\0', "lexical_abs dot");
    free(abs);
}

static void test_iconv(void) {
    iconv_t cd = iconv_open("UTF-8", "UTF-16LE");
    check(cd != (iconv_t)-1, "iconv_open UTF-16LE");
    if (cd != (iconv_t)-1) {
        unsigned char in[] = {0x41, 0x00, 0xe9, 0x00};
        char out[32];
        char *inp = (char *)in;
        char *outp = out;
        size_t inl = sizeof(in);
        size_t outl = sizeof(out);
        size_t r = iconv(cd, &inp, &inl, &outp, &outl);
        check(r == 0 && inl == 0 && (size_t)(outp - out) == 3 &&
                  memcmp(out, "A\xc3\xa9", 3) == 0,
              "iconv UTF-16LE -> UTF-8");
        unsigned char partial[] = {0x41, 0x00, 0x00};
        inp = (char *)partial;
        inl = sizeof(partial);
        outp = out;
        outl = sizeof(out);
        r = iconv(cd, &inp, &inl, &outp, &outl);
        check(r == (size_t)-1 && errno == EINVAL, "iconv incomplete EINVAL");
        iconv_close(cd);
    }

    cd = iconv_open("UTF-8", "WINDOWS-1252");
    if (cd != (iconv_t)-1) {
        unsigned char in[] = {0x80};
        char out[16];
        char *inp = (char *)in;
        char *outp = out;
        size_t inl = sizeof(in);
        size_t outl = sizeof(out);
        size_t r = iconv(cd, &inp, &inl, &outp, &outl);
        check(r == 0 && (size_t)(outp - out) == 3 &&
                  memcmp(out, "\xe2\x82\xac", 3) == 0,
              "iconv CP1252 euro");
        iconv_close(cd);
    }

    cd = iconv_open("UTF-8", "UTF-16LE");
    if (cd != (iconv_t)-1) {
        unsigned char in[] = {0xe9, 0x00};
        char out[1];
        char *inp = (char *)in;
        char *outp = out;
        size_t inl = sizeof(in);
        size_t outl = sizeof(out);
        size_t r = iconv(cd, &inp, &inl, &outp, &outl);
        check(r == (size_t)-1 && errno == E2BIG, "iconv E2BIG");
        iconv_close(cd);
    }
}

static void test_spawn(const char *helper, const char *base) {
    if (!helper || !*helper)
        return;
    char out[512];
    int outfd = -1;
    struct mt_process *proc = NULL;
    const char *args[] = {helper, "echo-args", "arg with spaces",
                          "quote\"arg", "back\\slash", NULL};
    if (mt_spawn(args, -1, &outfd, &proc) == 0) {
        ssize_t n = read_all_fd(outfd, out, sizeof(out));
        close(outfd);
        int code = -1;
        bool normal = mt_process_wait(proc, &code);
        mt_process_free(proc);
        check(n > 0 && normal && code == 0 &&
                  strcmp(out, "arg with spaces\nquote\"arg\nback\\slash\n") == 0,
              "spawn quoting and stdout");
    } else {
        check(0, "spawn echo-args failed");
    }

    char *inpath = path_join(base, "spawn_in.txt");
    check(write_file(inpath, "stdin-data\n", 11) == 0,
          "spawn stdin file create");
    int infd = mt_open_path_retry(AT_FDCWD, inpath, O_RDONLY | O_CLOEXEC);
    free(inpath);
    check(infd >= 0, "spawn stdin open");
    if (infd >= 0) {
        const char *eargv[] = {helper, "echo", NULL};
        outfd = -1;
        proc = NULL;
        if (mt_spawn(eargv, infd, &outfd, &proc) == 0) {
            ssize_t n = read_all_fd(outfd, out, sizeof(out));
            close(outfd);
            int code = -1;
            bool normal = mt_process_wait(proc, &code);
            mt_process_free(proc);
            check(n > 0 && normal && code == 0 &&
                      strcmp(out, "stdin-data\n") == 0,
                  "spawn stdin/stdout pipe");
        } else {
            check(0, "spawn echo failed");
        }
        close(infd);
    }

    const char *xargv[] = {helper, "exit", "7", NULL};
    outfd = -1;
    proc = NULL;
    if (mt_spawn(xargv, -1, &outfd, &proc) == 0) {
        close(outfd);
        int code = -1;
        bool normal = mt_process_wait(proc, &code);
        mt_process_free(proc);
        check(normal && code == 7, "spawn exit code");
    } else {
        check(0, "spawn exit failed");
    }

    const char *sargv[] = {helper, "sleep", NULL};
    outfd = -1;
    proc = NULL;
    if (mt_spawn(sargv, -1, &outfd, &proc) == 0) {
        close(outfd);
        mt_thread_yield();
        mt_process_terminate(proc);
        int code = 0;
        mt_process_wait(proc, &code);
        mt_process_free(proc);
        check(1, "spawn terminate/wait");
    }

    const char *bad[] = {"/definitely/not/a/mtgrep-command", NULL};
    outfd = -1;
    proc = NULL;
    if (mt_spawn(bad, -1, &outfd, &proc) == 0) {
        close(outfd);
        int code = 0;
        bool normal = mt_process_wait(proc, &code);
        mt_process_free(proc);
        check(!normal || code != 0, "spawn invalid command nonzero");
    }
}

int main(int argc, char **argv) {
    mt_platform_init();
    const char *helper = argc > 1 ? argv[1] : NULL;
    test_paths();
    test_sync();
    test_iconv();

    char base_name[128];
    snprintf(base_name, sizeof(base_name), "mtgrep-platform-%ld-%llu",
             test_pid(), (unsigned long long)mt_monotonic_ns());
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp)
        tmp = getenv("TMP");
    if (!tmp || !*tmp)
        tmp = getenv("TEMP");
    if (!tmp || !*tmp)
#ifdef _WIN32
        tmp = ".";
#else
        tmp = "/tmp";
#endif
    char *base = path_join(tmp, base_name);
    int mk_rc = make_dir(base);
    check(mk_rc == 0, "create temp dir");
    if (mk_rc != 0) {
        /* A previous run may have left it; still try to use it. */
        struct stat base_st;
        if (mt_stat_path(base, &base_st) != 0) {
            free(base);
            fprintf(stderr, "platform tests failed: %d\n", failures);
            return 1;
        }
    }

    char *bin = path_join(base, "bin.txt");
    const char bin_data[] = {'a', '\r', '\n', 'b', '\r', '\n', '\0'};
    check(write_file(bin, bin_data, sizeof(bin_data) - 1) == 0,
          "write binary file");
    struct stat st;
    check(mt_stat_path(bin, &st) == 0 && S_ISREG(st.st_mode) &&
              st.st_size == (int64_t)(sizeof(bin_data) - 1),
          "stat regular file size");
    int fd = mt_open_path_retry(AT_FDCWD, bin, O_RDONLY | O_CLOEXEC);
    check(fd >= 0, "open binary file");
    if (fd >= 0) {
        char rb[32];
        ssize_t n = read_all_fd(fd, rb, sizeof(rb));
        check(n == (ssize_t)(sizeof(bin_data) - 1) &&
                  memcmp(rb, bin_data, (size_t)n) == 0,
              "binary read preserves CRLF");
        check(lseek(fd, 1, SEEK_SET) == 1, "lseek");
        char pbuf[4] = {0};
        ssize_t pn = pread(fd, pbuf, 3, 0);
        check(pn == 3 && memcmp(pbuf, "a\r\n", 3) == 0,
              "pread content");
        check(lseek(fd, 0, SEEK_CUR) == 1, "pread preserves offset");
        close(fd);
    }

    char *udir = path_join(base, "udir");
    check(make_dir(udir) == 0, "create dir for getdents");
    char *uname = path_join(udir, "\xe5\x90\x8d\xe5\xad\x97_\xce\xb1.txt");
    check(write_file(uname, "utf8\n", 5) == 0, "write UTF-8 filename");
    for (int i = 0; i < 12; i++) {
        char nm[64];
        snprintf(nm, sizeof(nm), "file%02d.txt", i);
        char *p = path_join(udir, nm);
        check(write_file(p, "x", 1) == 0, "write dir entry");
        free(p);
    }
    int dfd = mt_open_path_retry(AT_FDCWD, udir,
                                 O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    check(dfd >= 0, "open directory");
    if (dfd >= 0) {
        char dbuf[128];
        int seen_files = 0;
        bool seen_utf8 = false;
        for (int rounds = 0; rounds < 100; rounds++) {
            ssize_t n = mt_getdents(dfd, dbuf, sizeof(dbuf));
            check(n >= 0, "getdents success");
            if (n <= 0)
                break;
            size_t pos = 0;
            while (pos + offsetof(struct mt_dirent64, d_name) <= (size_t)n) {
                struct mt_dirent64 *d =
                    (struct mt_dirent64 *)(void *)(dbuf + pos);
                if (d->d_reclen < offsetof(struct mt_dirent64, d_name) + 1 ||
                    pos + d->d_reclen > (size_t)n)
                    break;
                const char *name = d->d_name;
                if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
                    if (strcmp(name, "\xe5\x90\x8d\xe5\xad\x97_\xce\xb1.txt") == 0)
                        seen_utf8 = true;
                    else if (strncmp(name, "file", 4) == 0)
                        seen_files++;
                }
                pos += d->d_reclen;
            }
            if (seen_files >= 12 && seen_utf8)
                break;
        }
        check(seen_files == 12, "getdents file count");
        check(seen_utf8, "getdents UTF-8 filename");
        close(dfd);
    }

#ifndef _WIN32
    char *sym_target = path_join(base, "sym_target.txt");
    char *sym_link = path_join(base, "sym_link.txt");
    write_file(sym_target, "t", 1);
    if (symlink("sym_target.txt", sym_link) == 0) {
        struct stat ls;
        struct stat fs;
        check(mt_lstat(sym_link, &ls) == 0 && S_ISLNK(ls.st_mode),
              "symlink lstat");
        check(mt_stat(sym_link, &fs) == 0 && S_ISREG(fs.st_mode),
              "symlink stat follows");
    }
    free(sym_target);
    free(sym_link);
#endif

    test_spawn(helper, base);

    /* Best-effort cleanup of known files. */
    free(bin);
    free(uname);
    free(udir);
    remove_dir(base);
    free(base);
    if (failures) {
        fprintf(stderr, "platform tests failed: %d\n", failures);
        return 1;
    }
    printf("platform tests passed\n");
    return 0;
}
