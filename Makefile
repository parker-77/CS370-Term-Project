CC     ?= cc
CFLAGS ?= -std=c17 -Wall -Wextra -Werror -O2 -g
override CPPFLAGS += -Iconfig

LOGIC_SRC := src/logic/logic.c
LOGIC_HDR := src/logic/logic.h config/logic_config.h
TEST_SRC  := tests/test_logic.c

.PHONY: all test asan clean

all: build/logic.o

build/logic.o: $(LOGIC_SRC) $(LOGIC_HDR)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

# Always rebuilt so a changed CPPFLAGS (e.g. -DLOGIC_DEFAULT_WINDOW_S=45) is honored.
test:
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LOGIC_SRC) $(TEST_SRC) -o build/test_logic
	./build/test_logic

asan:
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer \
		$(LOGIC_SRC) $(TEST_SRC) -o build/test_logic_asan
	./build/test_logic_asan

clean:
	rm -rf build
