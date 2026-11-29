# daemon-reporter-4-kernel-panics (`daemond_detector`)

![daemon-detector-Natska](jpeg/daemon-detector-Natska.png)

External runtime fault monitor, sanitizer test harness, and `egui` telemetry viewer for native C applications on Linux.

## 1. Theoretical Foundations
- **Runtime vs. Static Compilation:** A compiler checks syntax, types, and static warnings ahead of execution, whereas heap leaks (`RAM_LEAK`), multi-threaded data races (`RACE_COND`), out-of-bounds/invalid pointer accesses (`HARD_FAULT_OOB`), and `KERNEL_PANIC` conditions depend on dynamic runtime execution state.
- **Compile-Time Sanitizers (ASan, LSan, TSan):** AddressSanitizer/LeakSanitizer and ThreadSanitizer use incompatible shadow-memory layouts (requiring separate binaries) and cannot catch kernel panics or monitor unmodified third-party binaries without recompilation.
- **External Zero-Instrumentation Monitoring (`daemond_detector`):** Scans `/proc/<pid>/exe` and `/proc/<pid>/comm`, monitors RSS growth via `/proc/<pid>/statm`, attaches per-thread hardware write watchpoints (`PERF_TYPE_BREAKPOINT` / `HW_BREAKPOINT_W`) via `perf_event_open(2)` across `/proc/<pid>/task/<tid>`, compares `CLOCK_MONOTONIC` nanosecond timestamps (`delay_ns == 0` vs. serialized `delay_ns > 0`), and publishes events to `/dev/shm/daemond_fault_ring_v1` for `egui-viewer`.

## 2. Step-by-Step Build & Test Instructions
1. Build core and sanitizer targets:
   `make -j"$(nproc)" && make sanitizers`
2. Check hardware watchpoint permissions:
   `cat /proc/sys/kernel/perf_event_paranoid`
3. Start the detector and `egui-viewer`:
   `./setup_standalone.sh && ./run_standalone.sh`
4. Run C and sanitizer test suites:
   `./setup_c_apps.sh && ./run_c_apps.sh`
   `TSAN_OPTIONS="halt_on_error=0:detect_leaks=0" ./build/app2_tsan`
5. Read the system manual page:
   `man daemond_detector`

## 3. Ubuntu Launchpad PPA (`noble`)
```bash
sudo add-apt-repository ppa:natska/kernel-panic-detector
sudo apt update
sudo apt install -y daemond-detector
man daemond_detector
