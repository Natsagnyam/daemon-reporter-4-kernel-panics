.\" Manpage for daemond_detector
.\" Contact: Natsagnyam NAMKHAI
.TH DAEMOND_DETECTOR 8 "November 2026" "Version 1.0" "System Administration & Runtime Diagnostics Manual"

.SH NAME
daemond_detector \- real-time out-of-process runtime fault, memory leak, and data race detector for native C applications

.SH SYNOPSIS
.B daemond_detector
.br
.B sudo ./build/daemond_detector

.SH DESCRIPTION
.B daemond_detector
is an external, zero-instrumentation Linux runtime monitoring daemon designed to observe native C applications from user space without requiring source code modifications or recompilation. By querying the Linux kernel's virtual filesystem (\fI/proc\fR), configuring silicon-level hardware RAM watchpoints via \fBperf_event_open\fR(2), and measuring high-resolution monotonic timestamps, it detects physical memory leaks (\fBRAM_LEAK\fR), concurrent thread data races (\fBRACE_COND\fR), out-of-bounds memory faults (\fBHARD_FAULT_OOB\fR), and kernel panic dispatches (\fBKERNEL_PANIC\fR).
.PP
Detected anomalies are serialized into a lock-free shared-memory ring buffer (\fI/dev/shm/daemond_fault_ring_v1\fR) and emitted as structured JSON lines to standard output for real-time visualization in \fBegui-viewer\fR.
.PP
.B IMPORTANT NOTE ON RACE CONDITION DETECTION:
Data races in C programs can be detected using \fBtwo complementary runtime mechanisms\fR:
.IP "1. External Runtime Monitoring (Zero-Instrumentation):" 4
Executed by \fBdaemond_detector\fR using per-thread hardware RAM watchpoints (\fBperf_event_open\fR) and \fBCLOCK_MONOTONIC\fR nanosecond touch-delay analysis (\fIdelay_ns == 0\fR). This works on standard production C binaries without compiler flags.
.IP "2. Compile-Time Instrumented Runtime Options (Sanitizers):" 4
When compiling C applications with GCC or Clang, passing \fB-fsanitize=thread\fR (ThreadSanitizer / TSan) or \fB-fsanitize=address\fR (AddressSanitizer / ASan + LeakSanitizer / LSan) links runtime interceptor libraries (\fIlibtsan.so\fR, \fIlibasan.so\fR) into the binary. These runtime libraries track every memory load/store and heap allocation during execution, reporting exact source file and line numbers to standard error. Users may configure runtime behavior via environment variables such as \fBTSAN_OPTIONS\fR and \fBASAN_OPTIONS\fR.

.SH THEORETICAL ARCHITECTURE & HOW IT WORKS

.SS 1. Out-of-Process Discovery vs. Compile-Time Instrumentation
Standard C compilers (\fBgcc\fR, \fBclang\fR) translate C source code into machine instructions ahead of time. Because heap lifetimes, pointer arithmetic, and thread scheduling interleavings depend on live runtime execution paths, a pure compiler cannot detect leaks, invalid pointers, or race conditions statically.
.PP
\fBdaemond_detector\fR solves this from the outside by treating the Linux kernel as an observation plane:
.IP \(bu 3
\fBProcess Enumeration (/proc/<pid>):\fR Iterates numeric directories in \fI/proc\fR, resolves the canonical executable path via \fBreadlink\fR(2) on \fI/proc/<pid>/exe\fR, and reads the task name from \fI/proc/<pid>/comm\fR.
.IP \(bu 3
\fBNative C Verification (/proc/<pid>/maps):\fR Inspects virtual memory areas (VMAs) to confirm the target links against the C standard library (\fIlibc.so\fR) while excluding desktop environments, shells, browsers, IDEs, and background OS daemons.

.SS 2. Physical Memory Leak Detection (RAM_LEAK)
Virtual memory allocations (\fBmalloc\fR(3)) do not immediately consume physical RAM until the CPU touches the allocated memory pages and triggers minor page faults.
.IP \(bu 3
\fBResident Set Size (RSS) Tracking:\fR \fBdaemond_detector\fR reads the second field of \fI/proc/<pid>/statm\fR, which reports the exact count of physical RAM pages currently mapped to the process.
.IP \(bu 3
\fBDelta Analysis:\fR Multiplying \fIrss_pages\fR by \fBsysconf(_SC_PAGESIZE)\fR (typically 4096 bytes) yields physical memory consumption in bytes. Whenever \fIrss_pages\fR increases monotonically above its previous high-water mark (\fIprev_rss_pages\fR), a \fBFAULT_RAM_LEAK\fR event is pushed to shared memory.

.SS 3. Silicon RAM Watchpoints & Cross-Thread Race Detection (RACE_COND)
On Linux, hardware data breakpoints are exposed through the \fBperf_event_open\fR(2) system call using \fBPERF_TYPE_BREAKPOINT\fR and \fBHW_BREAKPOINT_W\fR (write watchpoint).
.IP \(bu 3
\fBPer-TID Binding:\fR Because Linux hardware debug registers (\fIDR0\fR\-\fIDR3\fR on x86_64) are context-switched per kernel thread, \fBperf_event_open\fR does not inherit watchpoints across \fBpthread_create\fR(3). Therefore, \fBdaemond_detector\fR enumerates every active thread ID (\fBTID\fR) under \fI/proc/<pid>/task/<tid>\fR and registers an independent watchpoint file descriptor bound directly to each \fBTID\fR.
.IP \(bu 3
\fBHardware Trap Mechanism:\fR When a thread executes a store instruction to a watched virtual address (\fIbp_addr\fR), the CPU debug unit raises a debug exception (\fI#DB\fR). The kernel catches this trap and increments the per-TID perf event counter without halting the target thread.
.IP \(bu 3
\fBNanosecond Touch-Delay Calculus (delay_ns):\fR \fBdaemond_detector\fR polls the watchpoint counters via \fBread\fR(2) and samples \fBCLOCK_MONOTONIC\fR via \fBclock_gettime\fR(2). When two distinct threads (\fIlast_tid != current_tid\fR) write to the same RAM address:
.RS 6
.IP "\fBdelay_ns == 0:\fR" 14
Indicates overlapping, un-serialized concurrent writes across threads without mutual exclusion—classified and reported as \fBRACE_COND\fR.
.IP "\fBdelay_ns > 0:\fR" 14
Indicates temporal separation enforced by a synchronization primitive (such as \fBpthread_mutex_lock\fR, spinlocks, or atomic ordering).
.RE
.IP \(bu 3
\fBGraceful Fallback:\fR If kernel security policy (\fI/proc/sys/kernel/perf_event_paranoid\fR) denies unprivileged hardware watchpoints (\fBEACCES\fR/\fBEPERM\fR), the daemon seamlessly falls back to cross-process memory sampling via \fBprocess_vm_readv\fR(2).

.SS 4. Shared-Memory Ring Buffer IPC
Events are written into \fI/dev/shm/daemond_fault_ring_v1\fR using \fBshm_open\fR(3) and \fBmmap\fR(2). Each \fBfault_event_t\fR structure records the monotonic timestamp (\fItimestamp_ns\fR), \fIPID\fR, \fITID\fR, fault type enum, target memory address, application name, and diagnostic message.

.SH STEP-BY-STEP TEST INSTRUCTION MANUAL

.SS Step 1: Verify Kernel Perf Permissions
Hardware RAM watchpoints across external processes require appropriate \fIperf_event_paranoid\fR settings or \fBCAP_PERFMON\fR / \fBroot\fR privileges. Check the current kernel setting:
.PP
.RS 4
.nf
cat /proc/sys/kernel/perf_event_paranoid
.fi
.RE
.PP
If the value is greater than \fB1\fR (commonly \fB2\fR or \fB4\fR on Ubuntu), run \fBdaemond_detector\fR with \fBsudo\fR so per-TID \fBHW_BREAKPOINT_W\fR descriptors can attach cleanly.

.SS Step 2: Build the Detector and Test Suite
Navigate to the project root directory and compile both the daemon and the C test applications:
.PP
.RS 4
.nf
cd ~/daemon-reporter-4-kernel-panics
make -j"$(nproc)" build/daemond_detector
./setup_C_apps.sh
.fi
.RE

.SS Step 3: Launch the Standalone Detector & GUI Viewer
In Terminal 1, start the standalone monitoring stack (which launches \fBdaemond_detector\fR and \fBegui-viewer\fR):
.PP
.RS 4
.nf
./run_standalone.sh
.fi
.RE
.PP
(Or run \fBsudo ./build/daemond_detector\fR directly to enable full hardware RAM watchpoint privileges.)

.SS Step 4: Execute the Multi-Fault C Test Applications
In Terminal 2, run the test suite containing memory leak (\fBapp1\fR), data race (\fBapp2\fR), out-of-bounds hard fault (\fBapp3\fR), and kernel panic (\fBapp4_panic\fR) workloads:
.PP
.RS 4
.nf
./run_C_apps.sh
.fi
.RE

.SS Step 5: Verify Runtime Race Detection with Sanitizer Options
To observe compiler-assisted runtime race and leak detection alongside \fBdaemond_detector\fR, ensure your test binaries are compiled with \fB-fsanitize=thread\fR (for race conditions) or \fB-fsanitize=address\fR (for leaks and OOB accesses), and execute with clean runtime options:
.PP
.RS 4
.nf
TSAN_OPTIONS="halt_on_error=0:detect_leaks=0" ./build/app2
.fi
.RE
.PP
Inspect Terminal 2 for \fBWARNING: ThreadSanitizer: data race\fR stack traces showing the exact conflicting thread IDs and source line numbers, while simultaneously observing real-time \fBRACE_COND\fR, \fBRAM_LEAK\fR, \fBHARD_FAULT_OOB\fR, and \fBKERNEL_PANIC\fR cards in the \fBegui-viewer\fR window.

.SH FILES
.TP
.I src/daemon/daemond_detector.c
Core C source code for process discovery, per-TID watchpoint registration, and RSS monitoring.
.TP
.I /dev/shm/daemond_fault_ring_v1
POSIX shared-memory ring buffer transporting \fBfault_event_t\fR records to the viewer.
.TP
.I /proc/<pid>/exe, /proc/<pid>/comm, /proc/<pid>/statm, /proc/<pid>/task/<tid>
Linux kernel procfs interfaces queried during runtime inspection.

.SH SEE ALSO
.BR perf_event_open (2),
.BR clock_gettime (2),
.BR process_vm_readv (2),
.BR shm_open (3),
.BR proc (5)

.SH AUTHOR
Written by Natsagnyam NAMKHAI.