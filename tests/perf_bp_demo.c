#define _GNU_SOURCE                  /* Enables GNU/Linux extensions such as syscall(), SYS_gettid, and pipe2/O_CLOEXEC helpers */
#include <linux/hw_breakpoint.h>       /* Defines HW_BREAKPOINT_W (write breakpoint), HW_BREAKPOINT_RW, and byte length constants */
#include <linux/perf_event.h>          /* Defines struct perf_event_attr, PERF_TYPE_BREAKPOINT, and PERF_FLAG_FD_CLOEXEC */
#include <pthread.h>                   /* Provides pthread_create, pthread_join, and pthread_t for multithreading */
#include <stdint.h>                    /* Provides fixed-width integer types like uint64_t and uintptr_t */
#include <stdio.h>                     /* Provides printf, perror, and fprintf for console output and diagnostics */
#include <stdlib.h>                    /* Provides standard utilities and exit/integer types */
#include <string.h>                    /* Provides memset to zero-initialize structs before setting fields */
#include <sys/ioctl.h>                 /* Provides ioctl() for starting/stopping/resetting perf file descriptors */
#include <sys/syscall.h>               /* Provides syscall() and SYS_gettid to query the kernel thread ID (TID) */
#include <time.h>                      /* Provides clock_gettime() and CLOCK_MONOTONIC for nanosecond delay measurement */
#include <unistd.h>                    /* Provides read(), close(), and pid_t */

#define ITERATIONS 50000               /* Number of increments performed by each worker thread (total expected = 100000) */

static volatile int shared_val = 0;    /* Shared RAM variable in data/BSS; volatile prevents compiler from caching it in a register */

typedef struct {
    int worker_id;                     /* Logical worker index (1 or 2) for readable messages */
    pid_t tid;                         /* Kernel thread ID (TID) of this specific pthread */
    int bp_fd;                         /* Perf hardware breakpoint file descriptor bound to this TID */
    uint64_t hits;                     /* Number of hardware write breakpoint hits recorded for this TID */
    uint64_t start_ns;                 /* Monotonic timestamp (ns) when this thread began its loop */
    uint64_t end_ns;                   /* Monotonic timestamp (ns) when this thread finished its loop */
    uint64_t last_hit_ns;              /* Monotonic timestamp (ns) captured at this thread's hit check */
} thread_ctx_t;

static long sys_perf_event_open(struct perf_event_attr *attr, pid_t pid,
                                int cpu, int group_fd, unsigned long flags) {
    return syscall(__NR_perf_event_open, attr, pid, cpu, group_fd, flags); /* Invokes the Linux perf_event_open system call directly */
}

static uint64_t now_ns(void) {
    struct timespec ts;                                                     /* Holds seconds and nanoseconds from clock_gettime */
    clock_gettime(CLOCK_MONOTONIC, &ts);                                    /* Reads monotonic clock (never jumps backward on wall-clock sync) */
    return ((uint64_t)ts.tv_sec * 1000000000ULL) + (uint64_t)ts.tv_nsec;     /* Converts time into a single 64-bit nanosecond value */
}

static int open_tid_write_breakpoint(void *addr, size_t len, pid_t target_tid) {
    struct perf_event_attr pe;                                              /* Configuration structure passed to the kernel for perf_event_open */
    memset(&pe, 0, sizeof(pe));                                             /* Zero all reserved/unused fields so the kernel rejects nothing unexpectedly */
    pe.type = PERF_TYPE_BREAKPOINT;                                         /* Request a hardware data/instruction breakpoint rather than a PMU counter */
    pe.size = sizeof(pe);                                                   /* Tell the kernel the exact struct size for ABI compatibility */
    pe.bp_type = HW_BREAKPOINT_W;                                           /* Trigger on writes (stores) to the watched memory address */
    pe.bp_addr = (uint64_t)(uintptr_t)addr;                                 /* Virtual memory address of the RAM location to watch (e.g., &shared_val) */
    pe.bp_len = len;                                                        /* Byte width watched at bp_addr (e.g., sizeof(shared_val) = 4 bytes) */
    pe.disabled = 0;                                                        /* Enable the breakpoint immediately once opened (can also start at 1 and ioctl enable) */

    /* Example per-TID breakpoint call inside a thread after start: */
    pid_t my_tid = (pid_t)syscall(SYS_gettid);                              /* Fetch calling thread's TID; use target_tid if opened from outside */
    (void)target_tid;                                                       /* Suppress unused-parameter warning in this per-thread registration helper */
    int fd = (int)sys_perf_event_open(&pe, my_tid, -1, -1, PERF_FLAG_FD_CLOEXEC); /* Bind hardware breakpoint to my_tid across any CPU (-1), close-on-exec */
    return fd;                                                              /* Return breakpoint file descriptor (>= 0 on success, -1 on error) */
}

static void *worker_fn(void *arg) {
    thread_ctx_t *ctx = (thread_ctx_t *)arg;                                /* Cast generic thread argument back to our per-thread context struct */
    ctx->tid = (pid_t)syscall(SYS_gettid);                                  /* Record this thread's actual Linux TID for cross-thread comparison */

    /* Example per-TID breakpoint call inside a thread after start: */
    pid_t my_tid = (pid_t)syscall(SYS_gettid);                              /* Get this running thread's TID right after thread startup */
    int fd = (int)sys_perf_event_open(&(struct perf_event_attr){           /* Open a hardware write breakpoint on &shared_val specifically for my_tid */
        .type = PERF_TYPE_BREAKPOINT,
        .size = sizeof(struct perf_event_attr),
        .bp_type = HW_BREAKPOINT_W,
        .bp_addr = (uint64_t)(uintptr_t)&shared_val,
        .bp_len = sizeof(shared_val),
        .disabled = 0
    }, my_tid, -1, -1, PERF_FLAG_FD_CLOEXEC);
    ctx->bp_fd = fd;                                                        /* Save the breakpoint fd so main() can read hits and close it cleanly */

    ctx->start_ns = now_ns();                                               /* Timestamp when this thread begins touching shared_val */
    for (int i = 0; i < ITERATIONS; ++i) {                                  /* Loop ITERATIONS times; without a mutex, concurrent threads race here */
        shared_val++;                                                       /* Unsynchronized read-modify-write on shared RAM -> potential race condition */
    }
    ctx->end_ns = now_ns();                                                 /* Timestamp when this thread finishes its loop */
    ctx->last_hit_ns = ctx->end_ns;                                         /* Record completion/last touch timestamp for overlap/delay inspection */

    if (ctx->bp_fd >= 0) {                                                  /* Only read the counter if perf_event_open succeeded */
        uint64_t count = 0;                                                 /* Holds the 64-bit hardware breakpoint hit count from the kernel */
        if (read(ctx->bp_fd, &count, sizeof(count)) == (ssize_t)sizeof(count)) { /* Read hit counter from breakpoint fd */
            ctx->hits = count;                                              /* Store total write breakpoint hits observed on this thread */
        }
    }

    printf("[worker %d] PID=%d TID=%d hits=%llu shared_val=%d\n",           /* Print per-thread summary after loop finishes */
           ctx->worker_id, (int)getpid(), (int)ctx->tid,
           (unsigned long long)ctx->hits, shared_val);
    fflush(stdout);                                                         /* Flush stdout immediately so lines do not stay buffered across threads */
    return NULL;                                                            /* Exit worker thread */
}

int main(void) {
    /* Optional check helper call showing standalone breakpoint setup function */
    int probe_check = open_tid_write_breakpoint((void *)&shared_val, sizeof(shared_val), getpid());
    if (probe_check >= 0) {
        close(probe_check);                                                 /* Close temporary probe fd; each worker opens its own per-TID fd */
    }

    pthread_t th1, th2;                                                     /* Thread handles for two concurrent workers */
    thread_ctx_t ctx1 = { .worker_id = 1, .bp_fd = -1 };                    /* Initialize context for worker 1 */
    thread_ctx_t ctx2 = { .worker_id = 2, .bp_fd = -1 };                    /* Initialize context for worker 2 */

    pthread_create(&th1, NULL, worker_fn, &ctx1);                           /* Spawn thread 1 to increment shared_val */
    pthread_create(&th2, NULL, worker_fn, &ctx2);                           /* Spawn thread 2 concurrently to increment shared_val */

    pthread_join(th1, NULL);                                                /* Wait for thread 1 to complete */
    pthread_join(th2, NULL);                                                /* Wait for thread 2 to complete */

    /* Measure time separation between the two threads' active RAM touch windows */
    uint64_t delay_ns = 0;                                                  /* Delay in nanoseconds between thread touch windows (0 => overlapping/simultaneous) */
    if (ctx1.end_ns < ctx2.start_ns) {                                      /* Thread 1 finished strictly before Thread 2 started (sequential/delayed) */
        delay_ns = ctx2.start_ns - ctx1.end_ns;
    } else if (ctx2.end_ns < ctx1.start_ns) {                               /* Thread 2 finished strictly before Thread 1 started (sequential/delayed) */
        delay_ns = ctx1.start_ns - ctx2.end_ns;
    } else {                                                                /* Their execution/touch windows overlap in time without serialization */
        delay_ns = 0;
    }

    int expected = ITERATIONS * 2;                                          /* Expected final counter if updates were serialized (100000) */
    if ((ctx1.tid != ctx2.tid) && (delay_ns == 0 || shared_val != expected)) { /* Flag race when distinct threads overlap (delay_ns == 0) or lose updates */
        printf("[RACE_COND] addr=%p tid1=%d tid2=%d delay_ns=%llu actual=%d expected=%d\n",
               (void *)&shared_val, (int)ctx1.tid, (int)ctx2.tid,
               (unsigned long long)delay_ns, shared_val, expected);
    } else {                                                                /* Non-overlapping / expected result treated as synchronized */
        printf("[SYNC_OK] addr=%p tid1=%d tid2=%d delay_ns=%llu actual=%d expected=%d\n",
               (void *)&shared_val, (int)ctx1.tid, (int)ctx2.tid,
               (unsigned long long)delay_ns, shared_val, expected);
    }

    if (ctx1.bp_fd >= 0) close(ctx1.bp_fd);                                 /* Clean up worker 1 breakpoint file descriptor */
    if (ctx2.bp_fd >= 0) close(ctx2.bp_fd);                                 /* Clean up worker 2 breakpoint file descriptor */
    return 0;                                                               /* Exit cleanly */
}

/*
gcc -O2 -Wall -Wextra -pthread perf_bp_demo.c -o perf_bp_demo
sudo ./perf_bp_demo
*/