#include "mt_thread.h"

#include <errno.h>
#include <time.h>
#include <sched.h>
#include <unistd.h>

void mt_mutex_init(mt_mutex_t *m) {
    pthread_mutex_init(&m->impl, NULL);
}

void mt_mutex_destroy(mt_mutex_t *m) {
    pthread_mutex_destroy(&m->impl);
}

void mt_mutex_lock(mt_mutex_t *m) {
    pthread_mutex_lock(&m->impl);
}

void mt_mutex_unlock(mt_mutex_t *m) {
    pthread_mutex_unlock(&m->impl);
}

void mt_cond_init(mt_cond_t *c) {
    pthread_cond_init(&c->impl, NULL);
}

void mt_cond_destroy(mt_cond_t *c) {
    pthread_cond_destroy(&c->impl);
}

void mt_cond_signal(mt_cond_t *c) {
    pthread_cond_signal(&c->impl);
}

void mt_cond_broadcast(mt_cond_t *c) {
    pthread_cond_broadcast(&c->impl);
}

void mt_cond_wait(mt_cond_t *c, mt_mutex_t *m) {
    pthread_cond_wait(&c->impl, &m->impl);
}

int mt_cond_timedwait_ms(mt_cond_t *c, mt_mutex_t *m, unsigned timeout_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(timeout_ms / 1000u);
    ts.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    return pthread_cond_timedwait(&c->impl, &m->impl, &ts);
}

int mt_thread_create(mt_thread_t *t, void *(*fn)(void *), void *arg) {
    return pthread_create(&t->impl, NULL, fn, arg);
}

void mt_thread_join(mt_thread_t *t) {
    pthread_join(t->impl, NULL);
}

void mt_once_call(mt_once_t *o, void (*fn)(void)) {
    pthread_once(&o->impl, fn);
}

void mt_thread_yield(void) {
    sched_yield();
}

int mt_hardware_threads(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}
