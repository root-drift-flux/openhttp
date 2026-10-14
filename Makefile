CC ?= gcc
AR ?= ar
CFLAGS ?= -std=c11 -Wall -Wextra -Wpedantic -g
CPPFLAGS ?=
LDFLAGS ?=
LDLIBS ?=
WERROR ?= 0

ifeq ($(WERROR),1)
WERROR_FLAGS = -Werror
else
WERROR_FLAGS =
endif

LIB_TARGET = libopenhttp.a
LIB_OBJS = openhttp.o
TEST_OBJS = tests/openhttp_test.o tests/test_openhttp.o
TEST_TARGET = test_openhttp

all: $(LIB_TARGET)

$(LIB_TARGET): $(LIB_OBJS)
	$(AR) rcs $@ $^

openhttp.o: openhttp.c openhttp.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WERROR_FLAGS) -c -o $@ $<

tests/openhttp_test.o: openhttp.c openhttp.h openhttp_internal.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WERROR_FLAGS) -DOPENHTTP_TESTING -I. -c -o $@ openhttp.c

tests/test_openhttp.o: tests/test_openhttp.c openhttp.h openhttp_internal.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WERROR_FLAGS) -DOPENHTTP_TESTING -I. -c -o $@ $<

$(TEST_TARGET): $(TEST_OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(TEST_OBJS) $(LDLIBS)

test: $(TEST_TARGET)
	./$(TEST_TARGET)

sanitize:
	$(MAKE) clean
	$(MAKE) CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -g -fsanitize=address,undefined" \
		LDFLAGS="-fsanitize=address,undefined" test
	$(MAKE) clean

werror:
	$(MAKE) clean
	$(MAKE) WERROR=1 test
	$(MAKE) clean

clean:
	rm -f $(LIB_TARGET) $(LIB_OBJS) $(TEST_TARGET) tests/openhttp_test.o \
		tests/test_openhttp.o

.PHONY: all test sanitize werror clean
