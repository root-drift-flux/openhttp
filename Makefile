CC ?= gcc
AR ?= ar
CFLAGS ?= -std=c11 -Wall -Wextra -Wpedantic -g
CPPFLAGS ?=
LDFLAGS ?=
LDLIBS ?=
CLANG_FORMAT ?= clang-format
CLANG_TIDY ?= clang-tidy
WERROR ?= 0

ifeq ($(WERROR),1)
WERROR_FLAGS = -Werror
else
WERROR_FLAGS =
endif

# Stack protection for this project's own test binaries. The shipped library
# is built without it, so consumers choose hardening flags for their builds.
HARDEN_CFLAGS = -fstack-protector-strong

FORMAT_SOURCES = openhttp.c openhttp.h openhttp_internal.h \
	tests/test_openhttp.c tests/stress_openhttp.c \
	fuzz/fuzz_openhttp.c bench/bench_openhttp.c \
	tests/package/main.c tests/package/main.cpp

LIB_TARGET = libopenhttp.a
LIB_OBJS = openhttp.o
TEST_OBJS = tests/openhttp_test.o tests/test_openhttp.o
TEST_TARGET = test_openhttp
STRESS_TARGET = test_openhttp_stress
BENCH_TARGET = bench_openhttp
BENCH_CFLAGS ?= -std=c11 -Wall -Wextra -Wpedantic -O2 -g
BENCH_RUNS ?= 5
STRESS_ARGS ?=
FUZZ_CC ?= clang
FUZZ_CFLAGS ?= -std=c11 -Wall -Wextra -Wpedantic -g -O1 \
	-fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer
FUZZ_TARGET = fuzz_openhttp
FUZZ_TIME ?= 10
FUZZ_BUILD_CORPUS ?= .fuzz-corpus

all: $(LIB_TARGET)

$(LIB_TARGET): $(LIB_OBJS)
	$(AR) rcs $@ $^

openhttp.o: openhttp.c openhttp.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WERROR_FLAGS) -c -o $@ $<

tests/openhttp_test.o: openhttp.c openhttp.h openhttp_internal.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(HARDEN_CFLAGS) $(WERROR_FLAGS) -DOPENHTTP_TESTING -I. -c -o $@ openhttp.c

tests/test_openhttp.o: tests/test_openhttp.c openhttp.h openhttp_internal.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(HARDEN_CFLAGS) $(WERROR_FLAGS) -DOPENHTTP_TESTING -I. -c -o $@ $<

tests/stress_openhttp.o: tests/stress_openhttp.c openhttp.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(HARDEN_CFLAGS) $(WERROR_FLAGS) -I. -c -o $@ $<

$(TEST_TARGET): $(TEST_OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(TEST_OBJS) $(LDLIBS)

$(STRESS_TARGET): $(LIB_TARGET) tests/stress_openhttp.o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/stress_openhttp.o $(LIB_TARGET) $(LDLIBS)

$(BENCH_TARGET): bench/bench_openhttp.c openhttp.c openhttp.h
	$(CC) $(CPPFLAGS) $(BENCH_CFLAGS) $(WERROR_FLAGS) -I. \
		bench/bench_openhttp.c openhttp.c -o $@

test: $(TEST_TARGET)
	./$(TEST_TARGET)

stress: $(STRESS_TARGET)
	./$(STRESS_TARGET) $(STRESS_ARGS)

bench: $(BENCH_TARGET)
	./$(BENCH_TARGET) $(BENCH_RUNS)

fuzz:
	rm -rf $(FUZZ_BUILD_CORPUS)
	mkdir -p $(FUZZ_BUILD_CORPUS)
	cp fuzz/corpus/* $(FUZZ_BUILD_CORPUS)/
	$(FUZZ_CC) $(CPPFLAGS) $(FUZZ_CFLAGS) $(WERROR_FLAGS) -I. \
		fuzz/fuzz_openhttp.c openhttp.c -o $(FUZZ_TARGET)
	./$(FUZZ_TARGET) $(FUZZ_BUILD_CORPUS) -max_total_time=$(FUZZ_TIME)

memcheck: $(TEST_TARGET) $(STRESS_TARGET)
	valgrind --leak-check=full --error-exitcode=1 ./$(TEST_TARGET)
	valgrind --leak-check=full --error-exitcode=1 ./$(STRESS_TARGET) 0x12345678 2000

sanitize:
	$(MAKE) clean
	$(MAKE) CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -g -fsanitize=address,undefined" \
		LDFLAGS="-fsanitize=address,undefined" test stress; \
		status=$$?; $(MAKE) clean; exit $$status

format:
	$(CLANG_FORMAT) -i $(FORMAT_SOURCES)

format-check:
	$(CLANG_FORMAT) --dry-run --Werror $(FORMAT_SOURCES)

tidy:
	$(CLANG_TIDY) -quiet openhttp.c -- $(CPPFLAGS) $(CFLAGS) -I.
	$(CLANG_TIDY) -quiet tests/test_openhttp.c -- $(CPPFLAGS) $(CFLAGS) -DOPENHTTP_TESTING -I.
	$(CLANG_TIDY) -quiet tests/stress_openhttp.c -- $(CPPFLAGS) $(CFLAGS) -I.
	$(CLANG_TIDY) -quiet fuzz/fuzz_openhttp.c -- $(CPPFLAGS) $(CFLAGS) -I.
	$(CLANG_TIDY) -quiet bench/bench_openhttp.c -- $(CPPFLAGS) $(CFLAGS) -I.
	$(CLANG_TIDY) -quiet tests/package/main.c -- $(CPPFLAGS) $(CFLAGS) -I.
	$(CLANG_TIDY) -quiet tests/package/main.cpp -- -std=c++11 -I.

werror:
	$(MAKE) clean
	$(MAKE) WERROR=1 test
	$(MAKE) WERROR=1 $(STRESS_TARGET) $(BENCH_TARGET)
	$(MAKE) clean

clean:
	rm -f $(LIB_TARGET) $(LIB_OBJS) $(TEST_TARGET) $(STRESS_TARGET) \
		$(BENCH_TARGET) $(FUZZ_TARGET) tests/openhttp_test.o \
		tests/test_openhttp.o tests/stress_openhttp.o
	rm -rf $(FUZZ_BUILD_CORPUS)

.PHONY: all test stress bench fuzz memcheck sanitize format format-check \
	tidy werror clean
