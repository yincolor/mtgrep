#include "mt_thread.h"

#include <process.h>
#include <stdint.h>
#include <stdlib.h>

void mt_mutex_init(mt_mutex_t *m) {
    InitializeSRWLock(&m->impl);
}

void mt_mutex_destroy(mt_mutex_t *m) {
    (void)m;
}

void mt_mutex_lock(mt_mutex_t *m) {
    AcquireSRWLockExclusive(&m->impl);
}

void mt_mutex_unlock(mt_mutex_t *m) {
    ReleaseSRWLockExclusive(&m->impl);
}

void mt_cond_init(mt_cond_t *c) {
    InitializeConditionVariable(&c->impl);
}

void mt_cond_destroy(mt_cond_t *c) {
    (void)c;
}

void mt_cond_signal(mt_cond_t *c) {
    WakeConditionVariable(&c->impl);
}

void mt_cond_broadcast(mt_cond_t *c) {
    WakeAllConditionVariable(&c->impl);
}

void mt_cond_wait(mt_cond_t *c, mt_mutex_t *m) {
    SleepConditionVariableSRW(&c->impl, &m->impl, INFINITE, 0);
}

int mt_cond_timedwait_ms(mt_cond_t *c, mt_mutex_t *m, unsigned timeout_ms) {
    if (SleepConditionVariableSRW(&c->impl, &m->impl, timeout_ms, 0))
        return 0;
    return (int)GetLastError();
}

struct mt_win_start {
    void *(*fn)(void *);
    void *arg;
};

static unsigned __stdcall mt_win_thread_proc(void *p) {
    struct mt_win_start *s = (struct mt_win_start *)p;
    void *(*fn)(void *) = s->fn;
    void *arg = s->arg;
    free(s);
    fn(arg);
    return 0;
}

int mt_thread_create(mt_thread_t *t, void *(*fn)(void *), void *arg) {
    struct mt_win_start *s = (struct mt_win_start *)malloc(sizeof(*s));
    if (!s)
        return -1;
    s->fn = fn;
    s->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 0, mt_win_thread_proc, s, 0, NULL);
    if (!h) {
        free(s);
        return -1;
    }
    t->handle = (HANDLE)h;
    return 0;
}

void mt_thread_join(mt_thread_t *t) {
    if (!t->handle)
        return;
    WaitForSingleObject(t->handle, INFINITE);
    CloseHandle(t->handle);
    t->handle = NULL;
}

struct mt_win_once_ctx {
    void (*fn)(void);
};

static BOOL CALLBACK mt_win_once_cb(PINIT_ONCE once, PVOID param,
                                    PVOID *context) {
    (void)once;
    (void)context;
    struct mt_win_once_ctx *ctx = (struct mt_win_once_ctx *)param;
    ctx->fn();
    return TRUE;
}

void mt_once_call(mt_once_t *o, void (*fn)(void)) {
    struct mt_win_once_ctx ctx = {fn};
    InitOnceExecuteOnce(&o->impl, mt_win_once_cb, &ctx, NULL);
}

void mt_thread_yield(void) {
    SwitchToThread();
}

int mt_hardware_threads(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
}
