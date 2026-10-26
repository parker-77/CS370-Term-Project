CC     ?= cc
CFLAGS ?= -std=c17 -Wall -Wextra -Werror -O2 -g
override CPPFLAGS += -Iconfig -D_POSIX_C_SOURCE=200809L
# macOS hides some POSIX.1-2008 calls (mkdtemp) under a strict _POSIX_C_SOURCE.
ifeq ($(shell uname -s),Darwin)
override CPPFLAGS += -D_DARWIN_C_SOURCE
endif

SAN := -O1 -fsanitize=address,undefined -fno-omit-frame-pointer

HDRS := $(wildcard src/*/*.h config/*.h)

# Each test links its own sources: SRC_<name> builds build/test_<name> from tests/test_<name>.c
SRC_logic    := src/logic/logic.c
SRC_logrec   := src/log/logrec.c
SRC_logstore := src/log/logrec.c src/log/logstore.c
SRC_logboot  := src/log/logrec.c src/log/logstore.c src/log/logboot.c
SRC_logsvc   := src/log/logrec.c src/log/logstore.c src/log/logsvc.c
TESTS        := logic logrec logstore logboot logsvc

.PHONY: all test asan clean

all: build/logic.o build/logrec.o build/logstore.o build/logboot.o build/logsvc.o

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

# Tests are rebuilt every time so a changed CPPFLAGS is honored.
# $(1) = test name  $(2) = binary suffix  $(3) = extra flags
define run_test
	$(CC) $(CPPFLAGS) $(CFLAGS) $(3) $(SRC_$(1)) tests/test_$(1).c -o build/test_$(1)$(2)
	./build/test_$(1)$(2)

endef

test:
	@mkdir -p build
	$(foreach t,$(TESTS),$(call run_test,$(t),,))

asan:
	@mkdir -p build
	$(foreach t,$(TESTS),$(call run_test,$(t),_asan,$(SAN)))

clean:
	rm -rf build
