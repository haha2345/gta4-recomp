#pragma once
#include <pthread.h>
#include <stdint.h>

/* Caller holds the semaphore mutex. Shutdown still broadcasts separately. */
static inline int gta4_sem_release_locked(pthread_cond_t *cv, int32_t *count,
                                           int32_t maximum, int32_t credits) {
    if (credits <= 0 || (int64_t)*count + credits > maximum) return 0;
    *count += credits;
    if (credits == 1) pthread_cond_signal(cv);
    else pthread_cond_broadcast(cv);
    return 1;
}

/* A timed-out waiter can consume a signal without consuming its credit. */
static inline void gta4_sem_timeout_locked(pthread_cond_t *cv, int32_t count) {
    if (count > 0) pthread_cond_signal(cv);
}
