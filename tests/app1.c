#define _POSIX_C_SOURCE 200809L
#include "daemond_shm.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * 1000000000ULL) + (uint64_t)ts.tv_nsec;
}

static unsigned long long read_mem_available_bytes(void) {
    FILE *fp = fopen("/proc/meminfo", "r");
    if (!fp) return 0ULL;
    char line[256];
    unsigned long long kb = 0ULL;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "MemAvailable:", 13) == 0) {
            if (sscanf(line + 13, "%llu", &kb) == 1) {
                break;
            }
        }
    }
    fclose(fp);
    return kb * 1024ULL;
}

static void format_eta(double seconds, char *out, size_t out_sz) {
    if (seconds <= 0.0) {
        snprintf(out, out_sz, "0s (memory full)");
        return;
    }
    unsigned long long total = (unsigned long long)seconds;
    unsigned long long days = total / 86400ULL;
    unsigned long long hours = (total % 86400ULL) / 3600ULL;
    unsigned long long mins = (total % 3600ULL) / 60ULL;
    unsigned long long secs = total % 60ULL;

    if (days > 0) {
        snprintf(out, out_sz, "%llud %lluh %llum %llus", days, hours, mins, secs);
    } else if (hours > 0) {
        snprintf(out, out_sz, "%lluh %llum %llus", hours, mins, secs);
    } else if (mins > 0) {
        snprintf(out, out_sz, "%llum %llus", mins, secs);
    } else {
        snprintf(out, out_sz, "%llus", secs);
    }
}

int main(void) {
    size_t step_bytes = 65536;     /* 64 KiB per tick */
    unsigned int sleep_sec = 1;    /* 1 second per tick */
    int max_ticks = 1;            /* Loop 10 times and stop automatically */

    const char *env_step = getenv("LEAK_STEP_KB");
    if (env_step && *env_step) {
        long kb = strtol(env_step, NULL, 10);
        if (kb > 0) step_bytes = (size_t)kb * 1024UL;
    }

    const char *env_sec = getenv("LEAK_INTERVAL_SEC");
    if (env_sec && *env_sec) {
        long sec = strtol(env_sec, NULL, 10);
        if (sec > 0) sleep_sec = (unsigned int)sec;
    }

    const char *env_ticks = getenv("LEAK_MAX_TICKS");
    if (env_ticks && *env_ticks) {
        long t = strtol(env_ticks, NULL, 10);
        if (t > 0) max_ticks = (int)t;
    }

    int fd = shm_open(SHM_NAME, O_RDWR, 0666);
    if (fd < 0) {
        perror("shm_open (is daemond running?)");
        return 1;
    }

    struct daemond_shm_ring *ring = mmap(
        NULL, sizeof(struct daemond_shm_ring),
        PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ring == MAP_FAILED) {
        perror("mmap");
        return 1;
    }

    unsigned long long leaked_total = 0ULL;
    struct timespec t_start, t_now;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    for (int iter = 1; iter <= max_ticks; ++iter) {
        unsigned char *chunk = (unsigned char *)malloc(step_bytes);
        if (!chunk) {
            fprintf(stderr, "[app1] malloc failed after leaking %llu bytes\n", leaked_total);
            break;
        }
        for (size_t i = 0; i < step_bytes; i += 4096) {
            chunk[i] = 0x5A;
        }
        leaked_total += step_bytes;

        clock_gettime(CLOCK_MONOTONIC, &t_now);
        double elapsed = (double)(t_now.tv_sec - t_start.tv_sec) +
                         (double)(t_now.tv_nsec - t_start.tv_nsec) / 1e9;
        if (elapsed < 0.001) elapsed = 0.001;

        double bytes_per_sec = (double)leaked_total / elapsed;
        unsigned long long avail = read_mem_available_bytes();
        char eta_buf[128];
        if (avail > 0 && bytes_per_sec > 0.0) {
            format_eta((double)avail / bytes_per_sec, eta_buf, sizeof(eta_buf));
        } else {
            snprintf(eta_buf, sizeof(eta_buf), "unknown");
        }

        char msg[256];
        snprintf(msg, sizeof(msg),
                 "[%d/%d] Mem leak will be full after %s (leaked=%llu B, rate=%.1f B/s)",
                 iter, max_ticks, eta_buf, leaked_total, bytes_per_sec);
        fprintf(stderr, "[app1] %s\n", msg);

        fault_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.timestamp_ns = now_ns();
        ev.pid = getpid();
        ev.tid = getpid();
        ev.type = FAULT_RAM_LEAK;
        ev.fault_addr = (uint64_t)(uintptr_t)chunk;
        snprintf(ev.app_name, sizeof(ev.app_name), "app1");
        snprintf(ev.detail, sizeof(ev.detail), "%s", msg);

        if (!ring_push(ring, &ev)) {
            fprintf(stderr, "[app1] SHM ring full\n");
        }

        if (iter < max_ticks) {
            sleep(sleep_sec);
        }
    }

    printf("[app1] Finished %d iterations and stopped.\n", max_ticks);
    return 0;
}
