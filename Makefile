CC     ?= cc
CFLAGS ?= -std=c17 -Wall -Wextra -Werror -O2 -g

LOGIC_SRC := src/logic/logic.c
TEST_SRC  := tests/test_logic.c

.PHONY: all test asan clean

all: build/logic.o

build/logic.o: $(LOGIC_SRC) src/logic/logic.h
	@mkdir -p build
	$(CC) $(CFLAGS) -c $< -o $@

build/test_logic: $(LOGIC_SRC) $(TEST_SRC) src/logic/logic.h
	@mkdir -p build
	$(CC) $(CFLAGS) $(LOGIC_SRC) $(TEST_SRC) -o $@

test: build/test_logic
	./build/test_logic

asan:
	@mkdir -p build
	$(CC) $(CFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer \
		$(LOGIC_SRC) $(TEST_SRC) -o build/test_logic_asan
	./build/test_logic_asan

clean:
	rm -rf build
