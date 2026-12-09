CC     ?= cc
CFLAGS ?= -std=c17 -Wall -Wextra -Werror -O2 -g
override CPPFLAGS += -Iconfig -D_POSIX_C_SOURCE=200809L
# macOS hides some POSIX.1-2008 calls (mkdtemp) under a strict _POSIX_C_SOURCE.
ifeq ($(shell uname -s),Darwin)
override CPPFLAGS += -D_DARWIN_C_SOURCE
endif
# make HEARTBEAT_LOG_MS=N: bouquetd and logicd log their heartbeat every N ms
# instead of hourly (soak dry runs). Run make clean first: objects don't track it.
ifdef HEARTBEAT_LOG_MS
override CPPFLAGS += -DSUP_HEARTBEAT_LOG_MS=$(HEARTBEAT_LOG_MS) -DLOGICD_HEARTBEAT_LOG_MS=$(HEARTBEAT_LOG_MS)
endif

SAN := -O1 -fsanitize=undefined -fno-omit-frame-pointer

HDRS := $(wildcard src/*/*.h config/*.h)

# logd and its socket tests need Linux (signalfd, accept4, AF_UNIX SOCK_SEQPACKET).
# On a Mac, `make linux-test` runs them in a container.
LOGD_SRC := src/common/daemon.c src/log/logd.c src/log/logsvc.c src/log/logstore.c src/log/logboot.c src/log/logrec.c
IPC_SRC  := src/log/logrec.c src/log/logstore.c src/log/logclient.c tests/test_logipc.c
CHILD_SRC := src/sup/child.c
BOUQUETD_SRC := src/common/daemon.c src/sup/bouquetd.c src/sup/child.c src/sup/restart.c
LOGICD_SRC := src/common/daemon.c src/logic/logicd.c src/logic/logic.c src/ipc/msg.c src/log/logclient.c src/log/logrec.c
DOCKER_IMAGE ?= bouquet-test

# Each test links its own sources: SRC_<name> builds build/test_<name> from tests/test_<name>.c
SRC_logic    := src/logic/logic.c
SRC_logrec   := src/log/logrec.c
SRC_logstore := src/log/logrec.c src/log/logstore.c
SRC_logboot  := src/log/logrec.c src/log/logstore.c src/log/logboot.c
SRC_logsvc   := src/log/logrec.c src/log/logstore.c src/log/logsvc.c
SRC_msg      := src/log/logrec.c src/ipc/msg.c
SRC_restart  := src/sup/restart.c
TESTS        := logic logrec logstore logboot logsvc msg restart

# Everything `make check` runs (see the native/Docker section below).
CHECK_TARGETS := all test asan ipc-test ipc-asan logicd-test logicd-asan child-test child-asan \
                 supervisor-test supervisor-asan memcheck
DOCKER_TARGETS := $(CHECK_TARGETS) check

.PHONY: all test asan memcheck clean ipc-test ipc-asan logicd-test logicd-asan child-test child-asan supervisor-test supervisor-asan docker-image linux-test check help $(addprefix docker-,$(CHECK_TARGETS)) docker-check

all: build/logic.o build/logrec.o build/logstore.o build/logboot.o build/logsvc.o build/logclient.o build/msg.o build/restart.o
ifeq ($(shell uname -s),Linux)
all: build/logd build/logicd build/bouquetd
endif

build/logic.o: src/logic/logic.c $(HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/logrec.o: src/log/logrec.c $(HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/logstore.o: src/log/logstore.c $(HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/logboot.o: src/log/logboot.c $(HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/logsvc.o: src/log/logsvc.c $(HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/logclient.o: src/log/logclient.c $(HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/restart.o: src/sup/restart.c $(HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/msg.o: src/ipc/msg.c $(HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/logd: $(LOGD_SRC) $(HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LOGD_SRC) -o $@

build/logicd: $(LOGICD_SRC) $(HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LOGICD_SRC) -o $@

# bouquetd links libsystemd for sd_notify (apt install libsystemd-dev).
build/bouquetd: $(BOUQUETD_SRC) $(HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(BOUQUETD_SRC) -o $@ -lsystemd

# Tests are rebuilt every time so a changed CPPFLAGS is honored.
# $(1) = test name  $(2) = binary suffix  $(3) = extra flags
define run_test
	$(CC) $(CPPFLAGS) $(FLAGS_$(1)) $(CFLAGS) $(3) $(SRC_$(1)) tests/test_$(1).c -o build/test_$(1)$(2)
	./build/test_$(1)$(2)

endef

test:
	@mkdir -p build
	$(foreach t,$(TESTS),$(call run_test,$(t),,))

asan:
	@mkdir -p build
	$(foreach t,$(TESTS),$(call run_test,$(t),_asan,$(SAN)))

# valgrind over the portable test binaries (Linux; `make linux-test` runs it in the container).
# FUZZ_ITERS is small because valgrind is slow.
memcheck:
	@mkdir -p build
	$(foreach t,$(TESTS),$(CC) $(CPPFLAGS) $(FLAGS_$(t)) $(CFLAGS) $(SRC_$(t)) tests/test_$(t).c -o build/test_$(t)_vg && \
		FUZZ_ITERS=60 valgrind -q --error-exitcode=99 --leak-check=full --errors-for-leak-kinds=all ./build/test_$(t)_vg && ) true

# One-time (needs network): the test image with libsystemd-dev and valgrind.
docker-image:
	docker build -t $(DOCKER_IMAGE) docker/

# Linux only. logd_test is built with the sync-failure hook the production binary lacks.
ipc-test:
	@mkdir -p build
	$(CC) $(CPPFLAGS) -DLOGD_TEST_HOOKS $(CFLAGS) $(LOGD_SRC) -o build/logd_test
	$(CC) $(CPPFLAGS) $(CFLAGS) $(IPC_SRC) -o build/test_logipc
	./build/test_logipc ./build/logd_test

ipc-asan:
	@mkdir -p build
	$(CC) $(CPPFLAGS) -DLOGD_TEST_HOOKS $(CFLAGS) $(SAN) $(LOGD_SRC) -o build/logd_test_asan
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SAN) $(IPC_SRC) -o build/test_logipc_asan
	./build/test_logipc_asan ./build/logd_test_asan

# child.c: command lines, fork/exec hygiene. Linux only.
child-test:
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/fakechild.c -o build/fakechild
	$(CC) $(CPPFLAGS) $(CFLAGS) $(CHILD_SRC) tests/test_child.c -o build/test_child
	./build/test_child ./build/fakechild

child-asan:
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SAN) tests/fakechild.c -o build/fakechild_asan
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SAN) $(CHILD_SRC) tests/test_child.c -o build/test_child_asan
	./build/test_child_asan ./build/fakechild_asan

# bouquetd supervising fakechild stand-ins. Linux only.
supervisor-test:
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/fakechild.c -o build/fakechild
	$(CC) $(CPPFLAGS) $(CFLAGS) $(BOUQUETD_SRC) -o build/bouquetd -lsystemd
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/test_bouquetd.c -o build/test_bouquetd
	./build/test_bouquetd ./build/bouquetd ./build/fakechild

supervisor-asan:
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SAN) tests/fakechild.c -o build/fakechild_asan
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SAN) $(BOUQUETD_SRC) -o build/bouquetd_asan -lsystemd
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SAN) tests/test_bouquetd.c -o build/test_bouquetd_asan
	./build/test_bouquetd_asan ./build/bouquetd_asan ./build/fakechild_asan

# Fork+exec the real logd and logicd with heartbeat pipes and fake sensors. Linux only.
logicd-test:
	@mkdir -p build
	$(CC) $(CPPFLAGS) -DLOGD_TEST_HOOKS $(CFLAGS) $(LOGD_SRC) -o build/logd_test
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LOGICD_SRC) -o build/logicd
	$(CC) $(CPPFLAGS) $(CFLAGS) src/logic/logic.c src/ipc/msg.c src/log/logrec.c tests/test_logicd.c -o build/test_logicd
	./build/test_logicd ./build/logd_test ./build/logicd

logicd-asan:
	@mkdir -p build
	$(CC) $(CPPFLAGS) -DLOGD_TEST_HOOKS $(CFLAGS) $(SAN) $(LOGD_SRC) -o build/logd_test_asan
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SAN) $(LOGICD_SRC) -o build/logicd_asan
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SAN) src/logic/logic.c src/ipc/msg.c src/log/logrec.c tests/test_logicd.c -o build/test_logicd_asan
	./build/test_logicd_asan ./build/logd_test_asan ./build/logicd_asan

# ---- native or Docker ---------------------------------------------------------
#
# Every target above runs natively. Linux-only ones (ipc-*, logicd-*, child-*,
# supervisor-*, and the daemons in `all`) need Linux, so on a Mac run them in the
# container instead: `make docker-<target>` runs `make <target>` in a fresh copy
# of the tree inside $(DOCKER_IMAGE), e.g.
#
#     make docker-asan            make docker-supervisor-test       make docker-check
#
# `make check` is the whole suite natively (Linux); `make docker-check` is the same
# in the container. The project is mounted read-only and copied, so nothing is
# written to the host and Mac-built objects are never reused.

ifeq ($(shell uname -s),Linux)
check:
	@set -e; for t in $(CHECK_TARGETS); do $(MAKE) $$t; done
else
check:
	@echo "make check needs Linux; use 'make docker-check' (or 'make test' / 'make asan' natively)"
	@false
endif

$(addprefix docker-,$(DOCKER_TARGETS)): docker-%:
	docker run --rm -v "$(CURDIR)":/src:ro -w /work $(DOCKER_IMAGE) \
		sh -c 'cp -r /src/. /work && make clean && make $*'

# Old name for docker-check.
linux-test: docker-check

help:
	@echo "native:  make [all|test|asan|memcheck|check]            (check = everything, Linux only)"
	@echo "         make [ipc|logicd|child|supervisor]-[test|asan]  (Linux only)"
	@echo "docker:  make docker-<any of the above>                  e.g. make docker-asan"
	@echo "         make docker-image                               build the test image once"
	@echo "install: sudo make install [PREFIX=/usr/local] [DESTDIR=]  (Linux)"
	@echo "         sudo make install-ui                            bouquetctl + the LAN page"
	@echo "soak:    make soakcheck [SOAK_SECS=3600]                   (on the Pi, live sensors)"
	@echo "         make soak48 [SOAK48_SECS=172800] [SOAK48_OUT=soak48] [SOAK48_LOAD_SECS=3600] [SOAK48_TRIALS='PAID UNPAID PAID'] (installed box; evidence in soak48/)"
	@echo "         make pollbench [BENCH_MODES='irq poll=1 poll=10 poll=50'] [BENCH_PULSES=200] [BENCH_IDLE_SECS=300] (evaluation #4; jumper pin 13 to 15, PIR unplugged)"
	@echo "run:     make run                                        build all, run the box here (Ctrl-C stops)"
	@echo "         sudo bouquetctl start|stop|restart               on the Pi, through systemd"
	@echo "all commands: COMMANDS.md"

clean:
	rm -rf build

# ---- sensors: pird and scaled ---------------------------------------------------
#
# The daemons need libgpiod: v1 (Raspberry Pi OS Bookworm) or v2 (Trixie), picked
# by pkg-config. Without libgpiod-dev they are skipped; their logic tests still
# run in test / asan / memcheck, and sensor-test checks their side of the logicd
# protocol (Linux only).

PKG_CONFIG    ?= pkg-config
GPIOD_VERSION := $(shell $(PKG_CONFIG) --modversion libgpiod 2>/dev/null)
GPIOD_MAJOR   := $(firstword $(subst ., ,$(GPIOD_VERSION)))
GPIO_SRC      := $(if $(filter 1,$(GPIOD_MAJOR)),src/drv/gpio_line_v1.c,$(if $(filter 2,$(GPIOD_MAJOR)),src/drv/gpio_line_v2.c))
GPIOD_LIBS    := $(if $(GPIO_SRC),$(shell $(PKG_CONFIG) --cflags --libs libgpiod))

SENSOR_SRC := src/sensors/sensord_common.c src/common/daemon.c src/ipc/msg.c src/log/logrec.c
PIRD_SRC   := $(SENSOR_SRC) src/sensors/pird.c src/sensors/pir_logic.c \
              src/sensors/state_file.c $(GPIO_SRC)
SCALED_SRC := $(SENSOR_SRC) src/sensors/scaled.c src/sensors/scale_logic.c \
              src/sensors/state_file.c src/drv/hx711.c $(GPIO_SRC)

SRC_pir_logic   := src/sensors/pir_logic.c
SRC_scale_logic := src/sensors/scale_logic.c
SRC_state_file  := src/sensors/state_file.c
TESTS         += pir_logic scale_logic state_file
CHECK_TARGETS += sensor-test sensor-asan

.PHONY: sensors sensor-test sensor-asan gpiod-check

ifeq ($(shell uname -s),Linux)
all: sensors
endif

ifneq ($(GPIO_SRC),)
sensors: build/pird build/scaled
else
sensors:
	@echo "pird/scaled skipped: libgpiod-dev not found by pkg-config"
endif

# Building a daemon directly without libgpiod fails here, not with a linker error.
gpiod-check:
ifeq ($(GPIO_SRC),)
	@echo "pird/scaled need libgpiod-dev and pkg-config: sudo apt install libgpiod-dev pkg-config" >&2
	@false
endif

build/pird: $(PIRD_SRC) $(HDRS) | gpiod-check
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(PIRD_SRC) -o $@ $(GPIOD_LIBS)

build/scaled: $(SCALED_SRC) $(HDRS) | gpiod-check
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SCALED_SRC) -o $@ $(GPIOD_LIBS)

# Evaluation #4 bench tool (tools/pirbench.c): drives the PIR input, times pird.
build/pirbench: tools/pirbench.c $(GPIO_SRC) $(HDRS) | gpiod-check
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) tools/pirbench.c $(GPIO_SRC) -o $@ $(GPIOD_LIBS)

.PHONY: pirbench
pirbench: build/pirbench

SENSORD_TEST_SRC := $(SENSOR_SRC) tests/test_sensord.c

sensor-test:
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SENSORD_TEST_SRC) -o build/test_sensord
	./build/test_sensord

sensor-asan:
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SAN) $(SENSORD_TEST_SRC) -o build/test_sensord_asan
	./build/test_sensord_asan

# ---- install (Linux, on the Pi) -------------------------------------------------
#
# sudo make install, then: sudo systemctl enable --now bouquetd
# Installs the daemons into $(BINDIR) and the unit into $(UNITDIR). DESTDIR stages
# the whole tree elsewhere (no systemctl call then).

PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin
UNITDIR ?= /etc/systemd/system
DAEMONS := build/bouquetd build/logd build/logicd build/pird build/scaled

.PHONY: install

install: $(DAEMONS) deploy/bouquetd.service
	install -d "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(UNITDIR)"
	install -m 0755 $(DAEMONS) "$(DESTDIR)$(BINDIR)/"
	sed 's|@BINDIR@|$(BINDIR)|g' deploy/bouquetd.service > build/bouquetd.service
	install -m 0644 build/bouquetd.service "$(DESTDIR)$(UNITDIR)/bouquetd.service"
	@if [ -z "$(DESTDIR)" ] && command -v systemctl >/dev/null; then systemctl daemon-reload; fi
	@echo "installed; start with: sudo systemctl enable --now bouquetd"

# ---- soak (on the Pi, live sensors) ---------------------------------------------
#
# make soakcheck [SOAK_SECS=3600]: runs bouquetd with every daemon for SOAK_SECS,
# kill -9s scaled at 1/3 and pird at 2/3, samples RSS/fds every 60 s, then checks
# the log for detection, restart and recovery. Evidence goes to build/soak/<time>/.
# Stop the production service first: sudo systemctl stop bouquetd.
# Not part of `check`: it needs the hardware and takes an hour.

SOAK_SECS ?= 3600

.PHONY: soakcheck

ifeq ($(shell uname -s),Linux)
soakcheck: build/bouquetd build/logd build/logicd build/pird build/scaled
	SOAK_SECS=$(SOAK_SECS) bash tools/soakcheck.sh "$(CURDIR)/build"
else
soakcheck:
	@echo "make soakcheck runs on the Pi (Linux, live sensors)"
	@false
endif

# make soak48 [SOAK48_SECS=172800] [SOAK48_OUT=soak48] [SOAK48_LOAD_SECS=3600]: the 48 h soak on the
# INSTALLED box (sudo make install install-ui first), recorded as evidence in
# $(SOAK48_OUT)/: logd's raw log byte-for-byte, readable copies, the journal and a
# PASS/FAIL summary. Runs under systemd-run so it outlives the SSH session; asks
# for sudo once. Dry run: make soak48 SOAK48_SECS=900 SOAK48_OUT=build/soak48-dry

SOAK48_SECS ?= 172800
SOAK48_OUT  ?= soak48
SOAK48_LOAD_SECS ?= 3600
SOAK48_TRIALS ?= PAID UNPAID PAID

.PHONY: soak48

ifeq ($(shell uname -s),Linux)
soak48: build/bouquetd build/logd build/logicd build/pird build/scaled build/bouquetctl
	sudo systemd-run --unit=bouquet-soak48 --collect -p WorkingDirectory="$(CURDIR)" \
		-E SOAK_SECS=$(SOAK48_SECS) -E SOAK_LOAD_SECS=$(SOAK48_LOAD_SECS) -E SOAK_TRIALS="$(SOAK48_TRIALS)" -E SOAK_OUT="$(abspath $(SOAK48_OUT))" \
		-E SOAK_USER="$$(id -un)" -E BINDIR="$(BINDIR)" \
		-E SOAK_HB_SECS=$(if $(HEARTBEAT_LOG_MS),$$(( $(HEARTBEAT_LOG_MS) / 1000 )),3600) \
		/bin/bash "$(CURDIR)/tools/soak48.sh" "$(CURDIR)/build"
	@echo "soak48 running in the background as bouquet-soak48 ($(SOAK48_SECS) s)"
	@echo "  follow:  journalctl -u bouquet-soak48 -f"
	@echo "  result:  $(SOAK48_OUT)/summary.txt when it finishes"
	@echo "  abort:   sudo systemctl stop bouquet-soak48"
else
soak48:
	@echo "make soak48 runs on the Pi (Linux, installed bouquetd.service)"
	@false
endif

# make pollbench: evaluation #4, interrupt-driven vs polling pird, on the Pi with
# the PIR unplugged and a jumper from pin 13 (GPIO27) to pin 15 (GPIO22). Stops
# the box for the run and restarts it after. Evidence in $(BENCH_OUT)/.
BENCH_MODES     ?= irq poll=1 poll=10 poll=50
BENCH_PULSES    ?= 200
BENCH_IDLE_SECS ?= 300
BENCH_OUT       ?= pollbench

.PHONY: pollbench
ifeq ($(shell uname -s),Linux)
pollbench: build/pird build/pirbench build/bouquetctl
	sudo systemd-run --unit=bouquet-pollbench --collect -p WorkingDirectory="$(CURDIR)" \
		-E BENCH_MODES="$(BENCH_MODES)" -E BENCH_PULSES=$(BENCH_PULSES) \
		-E BENCH_IDLE_SECS=$(BENCH_IDLE_SECS) -E BENCH_OUT="$(abspath $(BENCH_OUT))" \
		-E BENCH_USER="$$(id -un)" /bin/bash "$(CURDIR)/tools/pollbench.sh" "$(CURDIR)/build"
	@echo "pollbench running in the background as bouquet-pollbench"
	@echo "  follow:  journalctl -u bouquet-pollbench -f"
	@echo "  result:  $(BENCH_OUT)/REPORT.md when it finishes"
	@echo "  abort:   sudo systemctl stop bouquet-pollbench (the box is restarted)"
else
pollbench:
	@echo "make pollbench runs on the Pi (Linux, libgpiod, the jumper fitted)"
	@false
endif

# make plots SOAK=dir: redraw a soak's SVGs (dir/plots/) from its samples, phases,
# heartbeats and latency. make plot-test: the plotter against a small fixture,
# each SVG parsed back as XML. Python (tools/ only); not part of make test.
SOAK ?= soak48
PLOT_FIXTURE := tests/fixtures/soak-mini

.PHONY: plots plot-test
plots:
	python3 -I tools/plot_soak.py "$(SOAK)"

plot-test:
	rm -rf build/plot-test && mkdir -p build && cp -R $(PLOT_FIXTURE) build/plot-test
	python3 -I tools/plot_soak.py build/plot-test
	python3 -I -c 'import sys, xml.etree.ElementTree as ET; \
		[ET.parse("build/plot-test/plots/" + n + ".svg") for n in ("rss", "cpu", "latency")]; \
		print("plot-test: rss.svg, cpu.svg, latency.svg parse as XML")'
	rm -rf build/plot-bench && cp -R tests/fixtures/bench-mini build/plot-bench
	python3 -I tools/plot_soak.py --bench build/plot-bench
	python3 -I -c 'import xml.etree.ElementTree as ET; \
		[ET.parse("build/plot-bench/plots/" + n + ".svg") for n in ("bench-latency", "bench-idle")]; \
		print("plot-test: bench-latency.svg, bench-idle.svg parse as XML")'

# ---- interface: bouquetctl and the LAN status page (ui/, C17) --------------------
#
# Outside the supervisor (DESIGN.md, failure row 21), no graded mechanism.
# Read-only, except bouquetctl start/stop/restart, which only ask systemd, and
# tare/calibrate, which run scaled's or pird's own calibration mode. ui/bouquet_web.c is the product's only networking code; the
# ui_boundary test checks that. The ui tests run in test / asan / memcheck.

DATADIR ?= /var/lib/bouquet
UI_SRC  := src/log/logrec.c ui/uilog.c ui/uisys.c ui/uimodel.c ui/uitext.c ui/uijson.c ui/uihtml.c
UI_HDRS := $(wildcard ui/*.h)

SRC_ui_log      := src/log/logrec.c src/log/logstore.c src/log/logboot.c ui/uilog.c
SRC_ui_sys      := src/log/logrec.c ui/uilog.c ui/uisys.c
SRC_ui_model    := src/log/logrec.c ui/uilog.c ui/uisys.c ui/uimodel.c
SRC_ui_cli      := $(UI_SRC) ui/bouquetctl.c
SRC_ui_web      := $(UI_SRC) ui/bouquet_web.c
SRC_ui_boundary :=
FLAGS_ui_cli    := -DUI_NO_MAIN
FLAGS_ui_web    := -DUI_NO_MAIN
TESTS           += ui_log ui_sys ui_model ui_cli ui_web ui_boundary

.PHONY: ui install-ui

ifeq ($(shell uname -s),Linux)
all: ui
endif

ui: build/bouquetctl build/bouquet_web

# tare/calibrate run scaled and pird from where `make install` put them.
build/bouquetctl: $(UI_SRC) ui/bouquetctl.c $(HDRS) $(UI_HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) -DUI_BIN_DIR='"$(BINDIR)"' $(CFLAGS) $(UI_SRC) ui/bouquetctl.c -o $@

build/bouquet_web: $(UI_SRC) ui/bouquet_web.c $(HDRS) $(UI_HDRS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(UI_SRC) ui/bouquet_web.c -o $@

# sudo make install-ui, then: sudo systemctl enable --now bouquet-ui
# Also creates group "bouquet" and makes $(DATADIR) setgid bouquet, so the page
# (user bouquet-ui, created here, in that group) can read logd's 0640 files. Add yourself to the
# group (sudo usermod -aG bouquet $$USER) to run bouquetctl without sudo.
install-ui: build/bouquetctl build/bouquet_web deploy/bouquet-ui.service
	install -d "$(DESTDIR)$(BINDIR)" "$(DESTDIR)$(UNITDIR)"
	install -m 0755 build/bouquetctl build/bouquet_web "$(DESTDIR)$(BINDIR)/"
	sed 's|@BINDIR@|$(BINDIR)|g' deploy/bouquet-ui.service > build/bouquet-ui.service
	install -m 0644 build/bouquet-ui.service "$(DESTDIR)$(UNITDIR)/bouquet-ui.service"
	@if [ -z "$(DESTDIR)" ]; then \
		getent group bouquet >/dev/null || groupadd --system bouquet; \
		getent passwd bouquet-ui >/dev/null || \
			useradd --system --no-create-home --shell /usr/sbin/nologin -g bouquet bouquet-ui; \
		if [ -d "$(DATADIR)" ]; then \
			chgrp bouquet "$(DATADIR)" && chmod g+rxs "$(DATADIR)" && \
			find "$(DATADIR)" -maxdepth 1 -type f \( -name 'seg-*.log' -o -name boot.state \) \
				-exec chgrp bouquet {} + -exec chmod g+r {} + ; \
		else echo "$(DATADIR) does not exist yet: run make install-ui again once it does"; fi; \
		if command -v systemctl >/dev/null; then systemctl daemon-reload; fi; \
	fi
	@echo "installed; start with: sudo systemctl enable --now bouquet-ui (http://<pi>:8370/)"

# ---- run: build everything, then run the whole box in the foreground (Linux) ----
#
# make run [RUN_BIND=0.0.0.0] [RUN_PORT=8370] [RUN_DATA=run/data] [RUN_SOCK=...]
# bouquetd (which starts logd, logicd and, if built, scaled and pird) and the
# LAN page, from build/, without systemd and without root: the log goes to
# $(RUN_DATA), the sockets to $(RUN_SOCK) (Linux filesystem: Unix sockets do not
# work on a Windows drive under WSL). Ctrl-C stops both. Off the Pi the sensor
# daemons report faults (no hardware). If bouquet's unit is installed but stopped,
# the page finds this bouquetd in /proc and reports it as running outside systemd
# (DEGRADED, daemon states inferred); with no unit installed it reports the core
# as down. `bouquetctl events --data-dir $(RUN_DATA)` reads the log either way.
# On the Pi use the units instead: sudo bouquetctl start.

RUN_BIND ?= 127.0.0.1
RUN_PORT ?= 8370
RUN_DATA ?= run/data
RUN_SOCK ?= /tmp/bouquet-run-$(shell id -u)
COMMA    := ,
RUN_ONLY := logd,logicd$(if $(GPIO_SRC),$(COMMA)scaled$(COMMA)pird)

.PHONY: run

run: all
	@mkdir -p "$(RUN_DATA)" "$(RUN_SOCK)"
	@echo "bouquet box: running $(RUN_ONLY) and the LAN page; Ctrl-C stops everything"
	@echo "  page: http://$(RUN_BIND):$(RUN_PORT)/   log: $(RUN_DATA)   sockets: $(RUN_SOCK)"
	@echo "  see events: ./build/bouquetctl events --data-dir $(RUN_DATA)"
	@core=; web=; \
	stop() { trap '' INT TERM; kill -TERM $$web $$core 2>/dev/null; wait; exit 0; }; \
	trap stop INT TERM; \
	./build/bouquetd --bindir build --rundir "$(RUN_SOCK)" --datadir "$(RUN_DATA)" --only $(RUN_ONLY) & core=$$!; \
	./build/bouquet_web --bind $(RUN_BIND) --port $(RUN_PORT) --data-dir "$(RUN_DATA)" & web=$$!; \
	wait
