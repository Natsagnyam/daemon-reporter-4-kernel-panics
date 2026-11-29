#include "daemond_shm.h"
#include <pthread.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

static volatile int counter = 0;

static void *thread_fn(void *arg) {
    (void)arg;
    for (int i = 0; i < 100000; ++i) {
        counter++;
    }
    long tid = syscall(SYS_gettid);
    printf("\n\t\t [app2] PID = %d TID = %ld; Race condition over here done \n",
           (int)getpid(), tid);
    return NULL;
}


#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>
#include <time.h>

static uint64_t app2_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * 1000000000ULL) + (uint64_t)ts.tv_nsec;
}

static void report_race_to_shm(const char *msg) {
    int fd = shm_open(SHM_NAME, O_RDWR, 0666);
    if (fd < 0) return;
    struct daemond_shm_ring *ring = mmap(
        NULL, sizeof(struct daemond_shm_ring),
        PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ring == MAP_FAILED) return;

    fault_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.timestamp_ns = app2_now_ns();
    ev.pid = (uint32_t)getpid();
    ev.tid = (uint32_t)getpid();
    ev.type = FAULT_RACE_COND;
    ev.fault_addr = (uint64_t)(uintptr_t)&counter;
    snprintf(ev.app_name, sizeof(ev.app_name), "app2");
    snprintf(ev.detail, sizeof(ev.detail), "%s", msg);
    ring_push(ring, &ev);
    munmap(ring, sizeof(struct daemond_shm_ring));
}

int main(void) {
    printf("\n\t\t [app2] is running \n");
    pthread_t t1, t2;
    pthread_create(&t1, NULL, thread_fn, NULL);
    pthread_create(&t2, NULL, thread_fn, NULL);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    printf("counter=%d\n", counter);
    return 0;
}
