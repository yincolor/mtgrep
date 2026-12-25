#ifndef MT_THREAD_H
#define MT_THREAD_H

/* Small thread/primitive abstraction used by mtgrep.
 *
 * POSIX implementation lives in src/platform/mt_thread_posix.c, Windows
 * implementation in src/platform/mt_thread_win32.c.  Keeping these types in
 * a public header is required because some mtgrep structures embed a mutex.
 */

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

struct mt_mutex {
    SRWLOCK impl;
};

struct mt_cond {
    CONDITION_VARIABLE impl;
};

struct mt_thread {
    HANDLE handle;
};

struct mt_once {
    INIT_ONCE impl;
};

#define MT_ONCE_INIT { INIT_ONCE_STATIC_INIT }

#else

#include <pthread.h>

struct mt_mutex {
    pthread_mutex_t impl;
};

struct mt_cond {
    pthread_cond_t impl;
};

struct mt_thread {
    pthread_t impl;
};

struct mt_once {
    pthread_once_t impl;
};

#define MT_ONCE_INIT { PTHREAD_ONCE_INIT }

#endif

typedef struct mt_mutex mt_mutex_t;
typedef struct mt_cond mt_cond_t;
typedef struct mt_thread mt_thread_t;
typedef struct mt_once mt_once_t;

void mt_mutex_init(mt_mutex_t *m);
void mt_mutex_destroy(mt_mutex_t *m);
void mt_mutex_lock(mt_mutex_t *m);
void mt_mutex_unlock(mt_mutex_t *m);

void mt_cond_init(mt_cond_t *c);
void mt_cond_destroy(mt_cond_t *c);
void mt_cond_signal(mt_cond_t *c);
void mt_cond_broadcast(mt_cond_t *c);
void mt_cond_wait(mt_cond_t *c, mt_mutex_t *m);
/* Returns 0 when signalled, non-zero on timeout/error.  Callers must still
 * re-check their predicate in a loop (spurious wakeups are allowed). */
int mt_cond_timedwait_ms(mt_cond_t *c, mt_mutex_t *m, unsigned timeout_ms);

/* Returns 0 on success, non-zero on failure. */
int mt_thread_create(mt_thread_t *t, void *(*fn)(void *), void *arg);
void mt_thread_join(mt_thread_t *t);

void mt_once_call(mt_once_t *o, void (*fn)(void));
void mt_thread_yield(void);
int mt_hardware_threads(void);

#endif /* MT_THREAD_H */
