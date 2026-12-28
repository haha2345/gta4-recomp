#include "../runtime/win32/semaphore_wake.h"
#include <assert.h>
#include <stdio.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t available = PTHREAD_COND_INITIALIZER;
static pthread_cond_t progress = PTHREAD_COND_INITIALIZER;
static int ready, completed, stop, simulate_timeout;
static int32_t count;

static void *worker(void *arg) {
    (void)arg;
    pthread_mutex_lock(&lock);
    ++ready;
    pthread_cond_signal(&progress);
    while (!stop) {
        while (!count && !stop) pthread_cond_wait(&available, &lock);
        if (stop) break;
        if (simulate_timeout) {
            simulate_timeout = 0;
            gta4_sem_timeout_locked(&available, count);
            break;
        }
        if (--count == 0) pthread_cond_signal(&progress);
        ++completed;
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

int main(void) {
    pthread_t workers[6];
    alarm(30);
    pthread_mutex_lock(&lock);
    count = INT32_MAX;
    assert(!gta4_sem_release_locked(&available, &count, INT32_MAX, 1));
    assert(!gta4_sem_release_locked(&available, &count, INT32_MAX, -1));
    assert(count == INT32_MAX);
    count = 0;
    for (int i = 0; i < 6; ++i)
        if (pthread_create(&workers[i], NULL, worker, NULL)) return 1;
    while (ready != 6) pthread_cond_wait(&progress, &lock);
    simulate_timeout = 1;
    for (int i = 0; i < 4000; ++i) {
        int batch = (i & 1) ? 4 : 1;
        if (!gta4_sem_release_locked(&available, &count, 4, batch)) return 1;
        while (count) pthread_cond_wait(&progress, &lock);
    }
    assert(completed == 10000 && !simulate_timeout);
    stop = 1;
    pthread_cond_broadcast(&available);
    pthread_mutex_unlock(&lock);
    for (int i = 0; i < 6; ++i)
        if (pthread_join(workers[i], NULL)) return 1;
    puts("10000 semaphore credits, timeout handoff and shutdown: PASS");
}
