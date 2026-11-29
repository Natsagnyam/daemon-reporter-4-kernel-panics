#define _POSIX_C_SOURCE 200809L          /* Enables POSIX.1-2008 standard declarations such as nanosleep and sigaction */
#define _GNU_SOURCE                      /* Enables GNU/Linux extensions including syscall() and SYS_gettid */
#include "daemond_shm.h"                 /* Brings in shared-memory ring buffer layout, fault types, and ring helpers */

#include <dirent.h>                      /* Provides opendir(), readdir(), and closedir() for scanning /proc directories */
#include <errno.h>                       /* Provides errno and error codes such as EACCES and EPERM */
#include <fcntl.h>                       /* Provides open flags like O_CREAT and O_RDWR for shared memory */
#include <linux/hw_breakpoint.h>         /* Defines hardware watchpoint constants: HW_BREAKPOINT_W and byte lengths */
#include <linux/perf_event.h>            /* Defines struct perf_event_attr, PERF_TYPE_BREAKPOINT, and flags */
#include <signal.h>                      /* Provides signal(), sig_atomic_t, SIGINT, and SIGTERM for clean shutdown */
#include <stdbool.h>                     /* Provides standard boolean type bool with true and false */
#include <stdint.h>                      /* Provides fixed-width integers like uint64_t and uintptr_t */
#include <stdio.h>                       /* Provides FILE, fopen(), fgets(), fscanf(), snprintf(), and printf() */
#include <stdlib.h>                      /* Provides strtol() and general utility support */
#include <string.h>                      /* Provides memset(), strcmp(), strncmp(), strstr(), and strrchr() */
#include <sys/mman.h>                    /* Provides mmap(), PROT_READ, PROT_WRITE, MAP_SHARED, and shm_open() */
#include <sys/syscall.h>                 /* Provides syscall() and kernel system call numbers */
#include <sys/uio.h>                     /* Provides struct iovec and process_vm_readv() for cross-process reads */
#include <time.h>                        /* Provides clock_gettime(), CLOCK_MONOTONIC, nanosleep(), and timespec */
#include <unistd.h>                      /* Provides read(), close(), readlink(), sysconf(), getpid(), and pid_t */

#define MAX_PROCS          128           /* Maximum number of tracked C processes simultaneously */
#define MAX_TIDS           64            /* Maximum number of threads (TIDs) tracked per C process */
#define MAX_WATCH_ADDRS    4             /* Maximum number of watched RAM addresses per C process */
#define MAX_PROBES         64            /* Maximum number of writable RAM probe slots per C process */

typedef struct {                         /* Tracks per-thread watchpoint state for one TID inside a target process */
    bool active;                         /* True when this TID slot is currently in use */
    pid_t tid;                           /* Linux kernel thread ID (TID) */
    char tcomm[64];                      /* Thread name read from /proc/<pid>/task/<tid>/comm */
    int watch_fd[MAX_WATCH_ADDRS];       /* File descriptors returned by perf_event_open for each watched address */
    uint64_t prev_hits[MAX_WATCH_ADDRS]; /* Previous write hit count read from each watch_fd */
    uint64_t last_touch_ns;              /* Most recent CLOCK_MONOTONIC timestamp (ns) recorded for this TID */
} tid_watch_t;

typedef struct {                         /* Tracks shared RAM probe state at a specific virtual memory address */
    uintptr_t addr;                      /* Aligned virtual address in the target process's address space */
    pid_t last_tid;                      /* Thread ID that most recently touched/hit this address */
    uint64_t last_touch_ns;              /* Monotonic timestamp (ns) of the most recent touch on this address */
    uint64_t last_word;                  /* Last 64-bit word sampled from this address */
    uint64_t last_total_hits;            /* Cumulative watchpoint/probe hit counter for this address */
    bool has_sample;                     /* True once at least one baseline sample has been recorded */
} ram_probe_t;

typedef struct {                         /* Tracks full monitoring state for a single discovered C application */
    bool active;                         /* True while this process slot is active */
    pid_t pid;                           /* Process ID (TGID) of the C application */
    char app_name[64];                   /* Display name derived from /proc/<pid>/exe basename or comm */
    char exe_path[256];                  /* Resolved executable path from /proc/<pid>/exe */
    long prev_rss_pages;                 /* Previous resident memory size in OS pages from /proc/<pid>/statm */
    int thread_count;                    /* Current count of live threads in /proc/<pid>/task */
    int watch_count;                     /* Number of active hardware watch addresses in watch_addrs */
    uintptr_t watch_addrs[MAX_WATCH_ADDRS]; /* Writable RAM addresses targeted by hardware watchpoints */
    bool perf_available;                 /* False if kernel denies perf_event_open (EACCES/EPERM) */
    tid_watch_t tids[MAX_TIDS];          /* Table of per-thread watchpoint descriptors */
    ram_probe_t probes[MAX_PROBES];      /* Table of sampled RAM probe addresses */
    int probe_count;                     /* Number of populated entries in probes */
    int race_reported_count;             /* Number of race events emitted so far for this process */
} proc_watch_t;

static volatile sig_atomic_t g_running = 1; /* Flag controlled by SIGINT/SIGTERM to stop the main loop cleanly */

static void on_sig(int sig) {            /* Signal handler invoked when Ctrl+C or SIGTERM arrives */
    (void)sig;                           /* Explicitly mark unused signal number to avoid compiler warnings */
    g_running = 0;                       /* Request graceful termination of the daemon loop */
}

static long sys_perf_event_open(struct perf_event_attr *attr, pid_t pid,
                                int cpu, int group_fd, unsigned long flags) {
    return syscall(__NR_perf_event_open, attr, pid, cpu, group_fd, flags); /* Direct wrapper for perf_event_open syscall */
}

static uint64_t now_ns(void) {           /* Returns current monotonic time in nanoseconds */
    struct timespec ts;                  /* Holds seconds and nanoseconds */
    clock_gettime(CLOCK_MONOTONIC, &ts); /* Reads CLOCK_MONOTONIC, immune to wall-clock adjustments */
    return ((uint64_t)ts.tv_sec * 1000000000ULL) + (uint64_t)ts.tv_nsec; /* Converts to single uint64_t nanosecond value */
}

static struct daemond_shm_ring *init_shm(void) { /* Creates and maps the shared-memory ring buffer for UI/reporters */
    int fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666); /* Open or create /dev/shm/daemond_fault_ring_v1 */
    if (fd < 0) return NULL;             /* Return NULL if shared memory object cannot be opened */

    if (ftruncate(fd, (off_t)sizeof(struct daemond_shm_ring)) != 0) { /* Size shared memory to ring struct size */
        close(fd);                       /* Close fd before returning failure */
        return NULL;                     /* Return NULL on resize failure */
    }

    void *ptr = mmap(NULL, sizeof(struct daemond_shm_ring),
                     PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); /* Map ring buffer into daemon address space */
    close(fd);                           /* File descriptor is no longer needed after mmap() */
    if (ptr == MAP_FAILED) return NULL;  /* Return NULL if mapping failed */

    memset(ptr, 0, sizeof(struct daemond_shm_ring)); /* Zero-initialize ring head, tail, and event slots */
    return (struct daemond_shm_ring *)ptr; /* Return typed pointer to shared ring buffer */
}

static void push_event(struct daemond_shm_ring *ring, fault_type_t type,
                       pid_t pid, pid_t tid, const char *app,
                       uint64_t addr, const char *detail) { /* Builds and enqueues one fault_event_t record */
    if (!ring) return;                   /* Do nothing if ring pointer is NULL */
    fault_event_t ev;                    /* Local event structure before copying into shared ring */
    memset(&ev, 0, sizeof(ev));          /* Clear all bytes of event record */
    ev.timestamp_ns = now_ns();          /* Stamp event with monotonic nanosecond time */
    ev.pid = (int32_t)pid;               /* Store process ID */
    ev.tid = (int32_t)tid;               /* Store thread ID */
    ev.type = type;                      /* Store fault classification (RAM_LEAK, RACE_COND, etc.) */
    ev.fault_addr = (uintptr_t)addr;     /* Store associated memory address or byte size */
    snprintf(ev.app_name, sizeof(ev.app_name), "%s", app); /* Copy C application name safely */
    snprintf(ev.detail, sizeof(ev.detail), "%s", detail ? detail : ""); /* Copy human-readable event message */
    ring_push(ring, &ev);                /* Push event into shared-memory ring buffer */
}

static bool is_digits(const char *s) {   /* Checks whether string s consists solely of ASCII digits (for PIDs/TIDs) */
    if (!s || !*s) return false;         /* Empty or NULL string is not a numeric ID */
    for (const char *p = s; *p; ++p) {   /* Iterate across each character */
        if (*p < '0' || *p > '9') return false; /* Reject non-digit characters */
    }
    return true;                         /* All characters are digits */
}

static void trim_newline(char *s) {      /* Strips trailing '\n' and '\r' characters from /proc strings */
    if (!s) return;                      /* Guard against NULL string */
    size_t len = strlen(s);              /* Measure current string length */
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) { /* Loop while trailing newline exists */
        s[--len] = '\0';                 /* Replace newline with NUL terminator */
    }
}

static const char *path_basename(const char *path) { /* Extracts file name after the final '/' in a path */
    if (!path || !*path) return "";      /* Return empty string for NULL/empty path */
    const char *slash = strrchr(path, '/'); /* Find last slash separator */
    return slash ? (slash + 1) : path;   /* Return substring after slash, or whole string if no slash */
}

/* Filters out daemond itself, OS/kernel threads, desktop shells, browsers, IDEs, and runtimes */
static bool is_excluded_process(pid_t pid, const char *name, const char *exe_path) {
    if (pid <= 1 || pid == getpid()) return true; /* Skip PID 0/1 and skip this detector process itself */

    const char *base = path_basename(exe_path); /* Extract executable file name from resolved /proc/<pid>/exe */

    static const char *const exact_excluded[] = { /* Exact names of non-target OS, desktop, IDE, and browser processes */
        "daemond_detector", "daemond-egui-ru", "daemond-panic-reporter",
        "systemd", "systemd-journald", "systemd-udevd", "systemd-logind", "systemd-oomd",
        "kthreadd", "rcu_gp", "rcu_par_gp", "kworker", "ksoftirqd", "migration",
        "bash", "sh", "dash", "zsh", "fish", "sudo", "su", "env", "timeout", "make",
        "gnome-shell", "gnome-terminal.real", "gnome-terminal-server", "gjs-console",
        "Xorg", "Xwayland", "pipewire", "wireplumber", "pulseaudio",
        "firmware-notifier", "snapd", "NetworkManager", "containerd-shim", "dockerd",
        "code", "chrome", "firefox", "python3", "node", "java", "perl", "ruby", "cat", "dbus-daemon"
    };

    for (size_t i = 0; i < sizeof(exact_excluded) / sizeof(exact_excluded[0]); ++i) { /* Compare against exclusion list */
        if (strcmp(name, exact_excluded[i]) == 0 || strcmp(base, exact_excluded[i]) == 0) {
            return true;                 /* Excluded system/desktop/browser/IDE/runtime process */
        }
    }

    static const char *const prefix_excluded[] = { /* Prefix patterns for background workers and language servers */
        "kworker/", "rcu", "gnome-", "gvfs", "xdg-", "ibus-", "at-spi",
        "cpptools", "copilot", "clangd", "rust-analyzer", "chrome", "firefox", "snap", "gsd-", "dconf", 
        "mutter", "tracker", "evolution", "update-notifier", "goa-", "gdm-", "gcr-"
    };

    for (size_t i = 0; i < sizeof(prefix_excluded) / sizeof(prefix_excluded[0]); ++i) { /* Check prefixes */
        size_t plen = strlen(prefix_excluded[i]); /* Length of prefix */
        if (strncmp(name, prefix_excluded[i], plen) == 0 ||
            strncmp(base, prefix_excluded[i], plen) == 0) {
            return true;                 /* Excluded background/IDE/desktop process */
        }
    }

    return false;                        /* Process passes exclusion filter */
}

/* Verifies that the process is a native C/C++ binary linked against libc */
static bool is_native_c_process(pid_t pid, const char *exe_path) {
    if (!exe_path[0]) return false;      /* Require a resolved executable path */
    if (strncmp(exe_path, "/snap/", 6) == 0 || strncmp(exe_path, "/usr/lib/snapd", 14) == 0) {
        return false;                    /* Ignore snap-packaged desktop/runtime binaries */
    }

    char maps_path[128];                 /* Buffer for /proc/<pid>/maps path */
    snprintf(maps_path, sizeof(maps_path), "/proc/%d/maps", (int)pid); /* Format maps path */
    FILE *fm = fopen(maps_path, "r");    /* Open memory map table of the process */
    if (!fm) return false;               /* Cannot inspect maps if permission denied or process exited */

    bool has_libc = false;               /* Tracks whether libc shared library is mapped */
    char line[512];                      /* Line buffer for reading /proc/<pid>/maps */
    while (fgets(line, sizeof(line), fm)) { /* Read one VMA mapping line at a time */
        if (strstr(line, "/libc.so") != NULL || strstr(line, "libc-") != NULL) {
            has_libc = true;             /* Found C standard library mapping */
            break;                       /* Stop scanning once libc is confirmed */
        }
    }
    fclose(fm);                          /* Close /proc/<pid>/maps */
    return has_libc;                     /* True only for processes backed by C runtime/libc */
}

/* Resolves target C application name and current RSS pages from /proc/<pid> */
static bool resolve_c_app_info(pid_t pid, char *out_name, size_t name_sz,
                               char *out_exe, size_t exe_sz, long *rss_pages) {
    char exe_link[128];                  /* Path to /proc/<pid>/exe symlink */
    snprintf(exe_link, sizeof(exe_link), "/proc/%d/exe", (int)pid); /* Format symlink path */
    ssize_t nlink = readlink(exe_link, out_exe, exe_sz - 1); /* Resolve actual binary path on disk */
    if (nlink > 0) {                     /* Symlink target read succeeded */
        out_exe[nlink] = '\0';           /* NUL-terminate resolved executable string */
        char *deleted = strstr(out_exe, " (deleted)"); /* Strip " (deleted)" suffix if binary was rebuilt */
        if (deleted) *deleted = '\0';    /* Terminate before " (deleted)" */
    } else {
        out_exe[0] = '\0';               /* Empty path if readlink failed */
    }

    char comm_path[128];                 /* Path to /proc/<pid>/comm */
    char comm[64] = {0};                 /* Kernel task/process name buffer */
    snprintf(comm_path, sizeof(comm_path), "/proc/%d/comm", (int)pid); /* Format comm path */
    FILE *fc = fopen(comm_path, "r");    /* Open /proc/<pid>/comm */
    if (!fc) return false;               /* Process may have exited */
    if (!fgets(comm, sizeof(comm), fc)) { /* Read process name */
        fclose(fc);                      /* Close file on read failure */
        return false;                    /* Treat unreadable process as non-target */
    }
    fclose(fc);                          /* Close /proc/<pid>/comm */
    trim_newline(comm);                  /* Remove trailing newline */
    if (!comm[0]) return false;          /* Reject empty process name */

    const char *base = path_basename(out_exe); /* Prefer full binary name from /proc/<pid>/exe */
    if (base[0] != '\0') {               /* Use executable basename if available */
        snprintf(out_name, name_sz, "%s", base);
    } else {                             /* Fallback to /proc/<pid>/comm */
        snprintf(out_name, name_sz, "%s", comm);
    }

    if (is_excluded_process(pid, comm, out_exe)) return false; /* Filter out non-target processes */
    if (!is_native_c_process(pid, out_exe)) return false;      /* Keep only C/libc native processes */

    char statm_path[128];                /* Path to /proc/<pid>/statm */
    snprintf(statm_path, sizeof(statm_path), "/proc/%d/statm", (int)pid); /* Format statm path */
    FILE *fm = fopen(statm_path, "r");   /* Open memory statistics file */
    if (!fm) return false;               /* Return false if unreadable */
    long sz = 0, rss = 0;                /* Total virtual pages and resident set pages */
    if (fscanf(fm, "%ld %ld", &sz, &rss) != 2) { /* Parse first two fields (size and resident) */
        fclose(fm);                      /* Close file on parse failure */
        return false;                    /* Return false */
    }
    (void)sz;                            /* Virtual size not used directly here */
    fclose(fm);                          /* Close /proc/<pid>/statm */

    *rss_pages = rss;                    /* Output resident pages */
    return (rss > 0);                    /* Only monitor processes with active resident memory */
}

static void read_tid_comm(pid_t pid, pid_t tid, char *buf, size_t sz) { /* Reads per-thread name */
    char path[160];                      /* Path to /proc/<pid>/task/<tid>/comm */
    snprintf(path, sizeof(path), "/proc/%d/task/%d/comm", (int)pid, (int)tid); /* Format thread comm path */
    FILE *f = fopen(path, "r");          /* Open thread comm file */
    if (!f) {                            /* Thread may have exited concurrently */
        buf[0] = '\0';                   /* Empty name on error */
        return;                          /* Return */
    }
    if (!fgets(buf, (int)sz, f)) {       /* Read thread name */
        buf[0] = '\0';                   /* Empty name on read failure */
    } else {
        trim_newline(buf);               /* Strip trailing newline */
    }
    fclose(f);                           /* Close thread comm file */
}

static int open_tid_ram_watch(uintptr_t addr, pid_t tid) { /* Opens a per-TID hardware write watchpoint */
    if (addr == 0 || (addr % sizeof(uint64_t)) != 0) return -1; /* Require aligned non-zero address */

    struct perf_event_attr pe;           /* Perf event configuration struct */
    memset(&pe, 0, sizeof(pe));          /* Zero all fields before populating */
    pe.type = PERF_TYPE_BREAKPOINT;      /* Hardware address watchpoint event type */
    pe.size = sizeof(pe);                /* Exact struct size for kernel ABI */
    pe.bp_type = HW_BREAKPOINT_W;        /* Trigger counter on memory writes (stores) */
    pe.bp_addr = (uint64_t)addr;         /* Target virtual address in RAM */
    pe.bp_len = HW_BREAKPOINT_LEN_8;     /* Watch an 8-byte aligned word */
    pe.disabled = 0;                     /* Enable watchpoint immediately upon open */

    return (int)sys_perf_event_open(&pe, tid, -1, -1, PERF_FLAG_FD_CLOEXEC); /* Bind to tid across CPUs */
}

static void close_tid_watches(tid_watch_t *tw) { /* Closes all watchpoint fds for one thread */
    for (int w = 0; w < MAX_WATCH_ADDRS; ++w) { /* Loop through watch slots */
        if (tw->watch_fd[w] >= 0) {      /* If fd is open */
            close(tw->watch_fd[w]);      /* Close kernel perf fd */
            tw->watch_fd[w] = -1;        /* Mark fd slot closed */
        }
        tw->prev_hits[w] = 0;            /* Reset previous hit count */
    }
}

static void release_proc_watches(proc_watch_t *st) { /* Releases all per-TID watchpoints for a process */
    for (int t = 0; t < MAX_TIDS; ++t) {   /* Loop through all TID slots */
        if (st->tids[t].active) {        /* If thread slot is active */
            close_tid_watches(&st->tids[t]); /* Close its watchpoint descriptors */
            st->tids[t].active = false;  /* Mark thread slot inactive */
        }
    }
}

/* Discovers all live TIDs for a C process and attaches per-TID RAM watchpoints */
static void sync_threads_and_watches(proc_watch_t *st, uint64_t t_ns) {
    char task_path[128];                 /* Path to /proc/<pid>/task */
    snprintf(task_path, sizeof(task_path), "/proc/%d/task", (int)st->pid); /* Format task directory path */
    DIR *tdir = opendir(task_path);      /* Open task directory */
    if (!tdir) return;                   /* Return if process exited */

    int count = 0;                       /* Active thread counter */
    struct dirent *tent;                 /* Directory entry pointer */
    while ((tent = readdir(tdir)) != NULL) { /* Iterate over all entries in /proc/<pid>/task */
        if (!is_digits(tent->d_name)) continue; /* Skip "." and ".." */
        pid_t tid = (pid_t)strtol(tent->d_name, NULL, 10); /* Parse thread ID */
        ++count;                         /* Increment live thread count */

        int slot = -1;                   /* Matching or free slot index */
        for (int i = 0; i < MAX_TIDS; ++i) { /* Search existing TID table */
            if (st->tids[i].active && st->tids[i].tid == tid) {
                slot = i;                /* Found existing entry for this TID */
                break;                   /* Stop searching */
            }
            if (!st->tids[i].active && slot < 0) {
                slot = i;                /* Remember first free slot */
            }
        }
        if (slot < 0) continue;          /* Skip if TID table is full */

        tid_watch_t *tw = &st->tids[slot]; /* Point to selected TID watch entry */
        if (!tw->active || tw->tid != tid) { /* Initialize new thread entry */
            close_tid_watches(tw);       /* Ensure no stale fds remain open */
            memset(tw, 0, sizeof(*tw));  /* Zero thread watch struct */
            for (int w = 0; w < MAX_WATCH_ADDRS; ++w) tw->watch_fd[w] = -1; /* Initialize fds to -1 */
            tw->active = true;           /* Mark slot active */
            tw->tid = tid;               /* Record TID */
            tw->last_touch_ns = t_ns;    /* Initialize timestamp */
            read_tid_comm(st->pid, tid, tw->tcomm, sizeof(tw->tcomm)); /* Read thread name */
        }

        if (st->watch_count > 0 && st->perf_available) { /* Attempt to open RAM watchpoints */
            for (int w = 0; w < st->watch_count; ++w) { /* For each watched address */
                if (tw->watch_fd[w] < 0) { /* Open if not yet opened */
                    int fd = open_tid_ram_watch(st->watch_addrs[w], tid); /* Register per-TID watchpoint */
                    if (fd >= 0) {       /* Success */
                        tw->watch_fd[w] = fd; /* Store watchpoint fd */
                    } else if (errno == EACCES || errno == EPERM) { /* Insufficient privilege */
                        st->perf_available = false; /* Avoid repeated failed syscalls */
                        break;           /* Exit watch loop for this thread */
                    }
                }
            }
        }
    }
    closedir(tdir);                      /* Close /proc/<pid>/task directory */
    st->thread_count = count;            /* Save total thread count */
}

/* Collects aligned writable RAM addresses from /proc/<pid>/maps for watching and probing */
static void collect_ram_probes(proc_watch_t *st) {
    char path[128];                      /* Path to /proc/<pid>/maps */
    snprintf(path, sizeof(path), "/proc/%d/maps", (int)st->pid); /* Format maps path */
    FILE *f = fopen(path, "r");          /* Open memory map file */
    if (!f) return;                      /* Return if unreadable */

    int prev_count = st->probe_count;    /* Preserve previous probe count */
    ram_probe_t prev_probes[MAX_PROBES]; /* Temporary copy of previous probe states */
    if (prev_count > 0) {                /* Copy existing probe history if present */
        memcpy(prev_probes, st->probes, sizeof(prev_probes));
    }

    st->probe_count = 0;                 /* Reset active probe count */
    st->watch_count = 0;                 /* Reset active watch address count */

    char line[512];                      /* Buffer for each mapping line */
    while (st->probe_count < MAX_PROBES && fgets(line, sizeof(line), f)) { /* Scan mappings */
        unsigned long long s_addr = 0, e_addr = 0; /* Start and end virtual addresses */
        char perms[8] = {0};             /* Permission flags string (e.g. rw-p) */
        if (sscanf(line, "%llx-%llx %7s", &s_addr, &e_addr, perms) == 3) { /* Parse VMA header */
            if (strchr(perms, 'r') && strchr(perms, 'w') && (e_addr - s_addr) >= 64) { /* Readable+writable */
                uintptr_t aligned_start = ((uintptr_t)s_addr + 7U) & ~(uintptr_t)7U; /* Align to 8 bytes */
                if (aligned_start + sizeof(uint64_t) <= (uintptr_t)e_addr) { /* Ensure 8 bytes fit in VMA */
                    if (st->watch_count < MAX_WATCH_ADDRS) { /* Add to hardware watch list */
                        st->watch_addrs[st->watch_count++] = aligned_start;
                    }

                    ram_probe_t *p = &st->probes[st->probe_count]; /* Next probe slot */
                    memset(p, 0, sizeof(*p)); /* Zero slot */
                    p->addr = aligned_start; /* Store watched address */

                    for (int old = 0; old < prev_count; ++old) { /* Restore prior sample if same address */
                        if (prev_probes[old].addr == aligned_start) {
                            p->has_sample = prev_probes[old].has_sample;
                            p->last_tid = prev_probes[old].last_tid;
                            p->last_touch_ns = prev_probes[old].last_touch_ns;
                            p->last_word = prev_probes[old].last_word;
                            p->last_total_hits = prev_probes[old].last_total_hits;
                            break;       /* Match found */
                        }
                    }
                    st->probe_count++;   /* Increment probe count */
                }
            }
        }
    }
    fclose(f);                           /* Close /proc/<pid>/maps */
}

/* Compares touch timestamps across distinct TIDs: delay_ns == 0 signals un-serialized race */
static void record_touch_and_check_delay(struct daemond_shm_ring *ring,
                                         proc_watch_t *st, ram_probe_t *p,
                                         pid_t tid, uint64_t touch_ns,
                                         uint64_t word, uint64_t hits,
                                         const char *mode) {
    if (p->has_sample && p->last_tid != 0 && p->last_tid != tid) { /* Different thread accessed same RAM */
        uint64_t delay_ns = (touch_ns >= p->last_touch_ns) /* Non-negative nanosecond gap */
            ? (touch_ns - p->last_touch_ns)
            : 0ULL;

        if (delay_ns == 0ULL && st->race_reported_count < 8) { /* Zero nanosecond delay indicates race */
            char msg[256];               /* Diagnostic text for UI and stdout */
            snprintf(msg, sizeof(msg),
                     "[RACE:%s] %s pid=%d tid=%d threads=%d addr=0x%llx delay_ns=0 hits=%llu (prev_tid=%d)",
                     mode, st->app_name, (int)st->pid, (int)tid, st->thread_count,
                     (unsigned long long)p->addr, (unsigned long long)hits,
                     (int)p->last_tid);
            push_event(ring, FAULT_RACE_COND, st->pid, tid, st->app_name,
                       (uint64_t)p->addr, msg); /* Send RACE_COND event to shared ring */
            st->race_reported_count++;   /* Cap per-process spam */
        } else {
            (void)delay_ns;              /* delay_ns > 0 indicates serialized access (lock/mutex/ordering) */
        }
    }

    p->has_sample = true;                /* Mark probe as having valid history */
    p->last_tid = tid;                   /* Update last touching TID */
    p->last_touch_ns = touch_ns;         /* Update last touch timestamp */
    p->last_word = word;                 /* Update last observed value */
    p->last_total_hits = hits;           /* Update cumulative hit counter */
}

/* Reads per-TID RAM watchpoint counters and samples target RAM words */
static void check_ram_watches_and_delay(struct daemond_shm_ring *ring,
                                        proc_watch_t *st, uint64_t scan_ns) {
    if (st->thread_count < 2) return;    /* Multi-thread race checks require at least 2 threads */
    collect_ram_probes(st);              /* Refresh writable mappings and watch targets */
    if (st->probe_count == 0) return;    /* Nothing to probe if no writable mappings exist */

    for (int t = 0; t < MAX_TIDS; ++t) {   /* Check every tracked thread */
        tid_watch_t *tw = &st->tids[t];  /* Thread watch entry */
        if (!tw->active) continue;       /* Skip inactive thread slots */

        for (int w = 0; w < st->watch_count && w < MAX_WATCH_ADDRS; ++w) { /* Check each watch address */
            uintptr_t w_addr = st->watch_addrs[w]; /* Watched virtual address */
            ram_probe_t *p = NULL;       /* Matching probe record */
            for (int i = 0; i < st->probe_count; ++i) { /* Locate probe for w_addr */
                if (st->probes[i].addr == w_addr) {
                    p = &st->probes[i];  /* Found probe */
                    break;               /* Stop searching */
                }
            }
            if (!p) continue;            /* Skip if probe missing */

            uint64_t word = 0;           /* Sampled 64-bit value from target process */
            struct iovec local_iov = { .iov_base = &word, .iov_len = sizeof(word) }; /* Local buffer */
            struct iovec remote_iov = { .iov_base = (void *)w_addr, .iov_len = sizeof(word) }; /* Remote addr */
            (void)process_vm_readv(st->pid, &local_iov, 1, &remote_iov, 1, 0); /* Read remote word */

            if (tw->watch_fd[w] >= 0) {  /* Hardware watchpoint fd is active for this TID */
                uint64_t hits = 0;       /* Counter read from perf fd */
                if (read(tw->watch_fd[w], &hits, sizeof(hits)) == (ssize_t)sizeof(hits)) { /* Read hits */
                    uint64_t hit_ns = now_ns(); /* Capture monotonic timestamp at read */
                    if (hits > tw->prev_hits[w]) { /* New writes occurred on this TID */
                        uint64_t delta_hits = hits - tw->prev_hits[w]; /* New write count */
                        tw->prev_hits[w] = hits; /* Update stored hit count */
                        tw->last_touch_ns = hit_ns; /* Update thread touch timestamp */
                        record_touch_and_check_delay(ring, st, p, tw->tid,
                                                     hit_ns, word,
                                                     p->last_total_hits + delta_hits,
                                                     "watchpoint"); /* Evaluate race delay */
                    }
                }
            } else if (p->has_sample && word != p->last_word) { /* Fallback value-change check */
                record_touch_and_check_delay(ring, st, p, tw->tid,
                                             scan_ns, word, p->last_total_hits + 1,
                                             "ram-probe");
            } else if (!p->has_sample) { /* First baseline sample */
                p->has_sample = true;
                p->last_tid = tw->tid;
                p->last_touch_ns = scan_ns;
                p->last_word = word;
            }
        }
    }
}

static proc_watch_t *get_slot(proc_watch_t *table, pid_t pid) { /* Finds or allocates a process slot */
    int free_idx = -1;                   /* First unused slot index */
    for (int i = 0; i < MAX_PROCS; ++i) { /* Scan process table */
        if (table[i].active && table[i].pid == pid) return &table[i]; /* Existing process entry */
        if (!table[i].active && free_idx < 0) free_idx = i; /* Remember first empty slot */
    }
    if (free_idx >= 0) {                 /* Initialize new process entry */
        memset(&table[free_idx], 0, sizeof(proc_watch_t));
        table[free_idx].active = true;
        table[free_idx].pid = pid;
        table[free_idx].perf_available = true;
        for (int t = 0; t < MAX_TIDS; ++t) { /* Initialize all TID watch fds to -1 */
            for (int w = 0; w < MAX_WATCH_ADDRS; ++w) {
                table[free_idx].tids[t].watch_fd[w] = -1;
            }
        }
        return &table[free_idx];         /* Return newly initialized slot */
    }
    return NULL;                         /* Table full */
}

/* Scans /proc for target C applications, checks threads/races, and tracks RSS growth */
static int scan_targets(struct daemond_shm_ring *ring, proc_watch_t *table) {
    DIR *dir = opendir("/proc");         /* Open /proc root directory */
    if (!dir) return 0;                  /* Return 0 if /proc cannot be opened */

    long page_sz = sysconf(_SC_PAGESIZE); /* Query OS page size in bytes */
    if (page_sz <= 0) page_sz = 4096;    /* Fallback to 4096 bytes if needed */

    int active_targets = 0;              /* Count of matching C apps seen in this scan */
    struct dirent *ent;                  /* Directory entry pointer */
    while ((ent = readdir(dir)) != NULL) { /* Iterate over /proc entries */
        if (!is_digits(ent->d_name)) continue; /* Only numeric entries are PIDs */
        pid_t pid = (pid_t)strtol(ent->d_name, NULL, 10); /* Convert PID string to pid_t */

        char app_name[64];               /* Resolved C application name */
        char exe_path[256];              /* Resolved executable path */
        long rss_pages = 0;              /* Current RSS pages */
        if (!resolve_c_app_info(pid, app_name, sizeof(app_name),
                                exe_path, sizeof(exe_path), &rss_pages)) {
            continue;                    /* Skip non-C or excluded processes */
        }
        ++active_targets;                /* Increment active target count */

        proc_watch_t *st = get_slot(table, pid); /* Get tracking struct for this PID */
        if (!st) continue;               /* Skip if process table is full */

        uint64_t t_ns = now_ns();        /* Current monotonic timestamp */
        snprintf(st->app_name, sizeof(st->app_name), "%s", app_name); /* Store app name */
        snprintf(st->exe_path, sizeof(st->exe_path), "%s", exe_path); /* Store exe path */

        if (st->watch_count == 0) {      /* Collect watch addresses on first sight */
            collect_ram_probes(st);
        }
        sync_threads_and_watches(st, t_ns); /* Refresh TIDs and per-TID watchpoints */
        if (st->thread_count >= 2) {     /* Run race timing checks when multi-threaded */
            check_ram_watches_and_delay(ring, st, t_ns);
        }

        unsigned long long rss_bytes =
            (unsigned long long)rss_pages * (unsigned long long)page_sz; /* Convert RSS pages to bytes */

        if (st->prev_rss_pages == 0) {   /* Record baseline RSS on first observation */
            st->prev_rss_pages = rss_pages;
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "[%s] pid=%d threads=%d initial RSS=%llu B",
                     st->app_name, (int)pid, st->thread_count, rss_bytes);
            push_event(ring, FAULT_RAM_LEAK, pid, pid, st->app_name,
                       (uint64_t)rss_bytes, msg);
        } else if (rss_pages > st->prev_rss_pages) { /* RSS grew since previous scan */
            long delta_pages = rss_pages - st->prev_rss_pages;
            unsigned long long step_bytes =
                (unsigned long long)delta_pages * (unsigned long long)page_sz;
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "[%s] pid=%d threads=%d RSS +%llu B (total=%llu B)",
                     st->app_name, (int)pid, st->thread_count, step_bytes, rss_bytes);
            push_event(ring, FAULT_RAM_LEAK, pid, pid, st->app_name,
                       (uint64_t)rss_bytes, msg);
            st->prev_rss_pages = rss_pages; /* Update stored RSS baseline */
        }
    }

    closedir(dir);                       /* Close /proc directory */
    return active_targets;               /* Return count of active C targets */
}

static void emit_event_json(const fault_event_t *ev) { /* Prints events from ring as JSON lines */
    const char *tag = "UNKNOWN";         /* Readable fault category string */
    if (ev->type == FAULT_RAM_LEAK)     tag = "RAM_LEAK";
    if (ev->type == FAULT_RACE_COND)    tag = "RACE_COND";
    if (ev->type == FAULT_OOB_HARD)     tag = "HARD_FAULT_OOB";
    if (ev->type == FAULT_CPU_HOG)      tag = "CPU_LEAK";
    if (ev->type == FAULT_KERNEL_PANIC) tag = "KERNEL_PANIC";

    printf("{\"ts\":%llu,\"pid\":%d,\"tid\":%d,\"app\":\"%s\",\"type\":\"%s\",\"addr\":\"0x%llx\",\"msg\":\"%s\"}\n",
           (unsigned long long)ev->timestamp_ns, (int)ev->pid, (int)ev->tid,
           ev->app_name, tag, (unsigned long long)ev->fault_addr, ev->detail);
    fflush(stdout);                      /* Flush immediately to terminal */
}

int main(void) {                         /* Entry point for daemond_detector daemon */
    signal(SIGINT, on_sig);              /* Handle Ctrl+C */
    signal(SIGTERM, on_sig);             /* Handle termination signal */

    struct daemond_shm_ring *ring = init_shm(); /* Initialize shared memory ring buffer */
    if (!ring) {                         /* Abort if shared memory setup failed */
        perror("daemond_detector: shm_open failed");
        return 1;
    }

    static proc_watch_t procs[MAX_PROCS]; /* Static process tracking table (no heap allocation) */
    fault_event_t ev;                    /* Popped event buffer */
    struct timespec fast_sleep = {0, 1000000L};  /* 1 ms sleep when target C apps are running */
    struct timespec idle_sleep = {0, 10000000L}; /* 10 ms sleep when no target C apps are active */

    while (g_running) {                  /* Main daemon monitoring loop */
        int active = scan_targets(ring, procs); /* Scan /proc for C apps and check faults */

        while (ring_pop(ring, &ev)) {    /* Drain any queued events from ring */
            emit_event_json(&ev);         /* Print JSON line to stdout */
        }

        nanosleep(active > 0 ? &fast_sleep : &idle_sleep, NULL); /* Pace polling loop */
    }

    for (int i = 0; i < MAX_PROCS; ++i) { /* Clean up open per-TID watchpoint fds on exit */
        if (procs[i].active) release_proc_watches(&procs[i]);
    }
    shm_unlink(SHM_NAME);                /* Remove shared memory object on clean shutdown */
    return 0;                            /* Exit cleanly */
}
