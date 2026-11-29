CC      ?= gcc
CARGO   ?= cargo
CFLAGS  ?= -O2 -g -Wall -Wextra
CPPFLAGS += -Iinclude -Isrc/common
LDFLAGS ?=

SAN_BASE_CFLAGS ?= -O1 -g -fno-omit-frame-pointer -Wall -Wextra -Iinclude -Isrc/common

C_TARGETS := \
	build/daemond_detector \
	build/libdaemond_hook.so \
	build/daemond-egui \
	build/app1 \
	build/app2 \
	build/app3 \
	build/app4_panic

SAN_TARGETS := \
	build/app1_asan \
	build/app1_lsan \
	build/app2_tsan \
	build/app3_asan

all: $(C_TARGETS)

build/daemond_detector: src/daemon/daemond_detector.c include/daemond_shm.h
	@mkdir -p build
	$(CC) -O2 -std=c11 -Wall -Wextra -pthread -Iinclude -Isrc/common src/daemon/daemond_detector.c -lrt -o build/daemond_detector

build/libdaemond_hook.so: src/interceptor/libdaemond_hook.c include/daemond_shm.h
	@mkdir -p build
	$(CC) $(CFLAGS) $(CPPFLAGS) -fPIC -shared src/interceptor/libdaemond_hook.c -o build/libdaemond_hook.so -ldl -lrt

build/daemond-egui: src/egui/egui_bridge.c include/daemond_shm.h
	@mkdir -p build
	$(CC) $(CFLAGS) $(CPPFLAGS) src/egui/egui_bridge.c -o build/daemond-egui -lrt

build/app1: tests/app1.c build/libdaemond_hook.so include/daemond_shm.h
	@mkdir -p build
	./wrappers/daemond-cc-mem tests/app1.c -o build/app1

build/app2: tests/app2.c build/libdaemond_hook.so include/daemond_shm.h
	@mkdir -p build
	./wrappers/daemond-cc-race tests/app2.c -lpthread -o build/app2

build/app3: tests/app3.c build/libdaemond_hook.so include/daemond_shm.h
	@mkdir -p build
	$(CC) -O1 -g -fno-omit-frame-pointer -Iinclude -Isrc/common -Lbuild -Wl,-rpath,$(CURDIR)/build -Wl,--no-as-needed tests/app3.c -ldaemond_hook -o build/app3

build/app4_panic: tests/app4_panic.c include/daemond_shm.h
	@mkdir -p build
	$(CC) $(CFLAGS) $(CPPFLAGS) tests/app4_panic.c -o build/app4_panic -lrt

# AddressSanitizer (memory leaks + out-of-bounds / memory faults)
asan: build/app1_asan build/app3_asan

build/app1_asan: tests/app1.c include/daemond_shm.h
	@mkdir -p build
	$(CC) $(SAN_BASE_CFLAGS) -fsanitize=address tests/app1.c -o build/app1_asan $(LDFLAGS) -fsanitize=address

build/app3_asan: tests/app3.c include/daemond_shm.h
	@mkdir -p build
	$(CC) $(SAN_BASE_CFLAGS) -fsanitize=address tests/app3.c -o build/app3_asan $(LDFLAGS) -fsanitize=address

# LeakSanitizer (memory leak focus)
lsan: build/app1_lsan

build/app1_lsan: tests/app1.c include/daemond_shm.h
	@mkdir -p build
	$(CC) $(SAN_BASE_CFLAGS) -fsanitize=leak tests/app1.c -o build/app1_lsan $(LDFLAGS) -fsanitize=leak

# ThreadSanitizer (data race conditions; separate binary from ASan/LSan)
tsan: build/app2_tsan

build/app2_tsan: tests/app2.c include/daemond_shm.h
	@mkdir -p build
	$(CC) $(SAN_BASE_CFLAGS) -fsanitize=thread -pthread tests/app2.c -o build/app2_tsan $(LDFLAGS) -fsanitize=thread -pthread

sanitizers: asan lsan tsan

egui-rust:
	$(CARGO) build --release --manifest-path egui-viewer/Cargo.toml

egui-run:
	$(CARGO) run --manifest-path egui-viewer/Cargo.toml

clean:
	rm -rf build

install: all
	install -d $(DESTDIR)$(PREFIX)/usr/bin $(DESTDIR)$(PREFIX)/usr/lib $(DESTDIR)$(PREFIX)/usr/share/man/man1 $(DESTDIR)$(PREFIX)/usr/share/man/man8
	install -m 0755 build/daemond_detector build/daemond-egui build/app1 build/app2 build/app3 build/app4_panic $(DESTDIR)$(PREFIX)/usr/bin/
	install -m 0644 build/libdaemond_hook.so $(DESTDIR)$(PREFIX)/usr/lib/
	install -m 0644 man/daemond.1 $(DESTDIR)$(PREFIX)/usr/share/man/man1/daemond.1
	ln -sf daemond.1 $(DESTDIR)$(PREFIX)/usr/share/man/man1/daemon-reporter-4-kernel-panics.1
	@if [ -f man/daemond_detector.8 ]; then \
		install -m 0644 man/daemond_detector.8 $(DESTDIR)$(PREFIX)/usr/share/man/man8/daemond_detector.8; \
	fi

.PHONY: all asan lsan tsan sanitizers clean egui-rust egui-run install