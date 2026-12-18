# openhttp

openhttp is a strict, incremental HTTP/1.1 request parser in C11. You feed it
bytes in any chunking, and it calls your callbacks as the request line, headers,
body and trailers become available. It never blocks and never does I/O.

It is built to reject ambiguous framing. Content-Length together with chunked
transfer coding is an error, as are duplicate length headers, bare LF and bare
CR line endings, and obs-fold continuation lines.

## Status

Version 2.0.0. The parser, tests, stress harness, libFuzzer harness, benchmark,
Makefile, CMake package and CI workflow are in this repository. Local checks are
described in [docs/TESTING.md](docs/TESTING.md), including what has not been
verified. Measured numbers are in [docs/BENCHMARKS.md](docs/BENCHMARKS.md).

## Scope

Supported: HTTP/1.1 requests with a request line, header fields, a body framed
by `Content-Length` or by `Transfer-Encoding: chunked`, and chunked trailers.
Pipelined requests are parsed one after another.

Not supported: HTTP/1.0, HTTP/0.9, HTTP/2, HTTP/3, responses, protocol upgrades,
chunk extensions (rejected), content decoding, multipart bodies, sockets, TLS,
and URI validation.

The caller must make three checks that the parser does not make, because it
only frames messages. First, the `Host` field must be present exactly once with
a valid value; RFC 9112 section 3.2 requires a 400 response otherwise, and only
the server knows its host names. Second, trailer fields must not be merged into
the header fields. Third, the request target is passed through as the raw bytes
received, not decoded or normalized. The comments in `openhttp.h` give the
details.

## Example

```c
#include <stdio.h>

#include "openhttp.h"

static enum oh_status on_request(void *context, const char *method,
                                 size_t method_len, const char *target,
                                 size_t target_len, const char *version,
                                 size_t version_len)
{
    (void)context;
    (void)version;
    (void)version_len;
    printf("%.*s %.*s\n", (int)method_len, method, (int)target_len, target);
    return OH_OK;
}

static enum oh_status on_headers_complete(void *context,
                                          uint64_t content_length, int chunked)
{
    (void)context;
    printf("content-length=%llu chunked=%d\n",
           (unsigned long long)content_length, chunked);
    return OH_OK;
}

static enum oh_status on_body(void *context, const char *data, size_t len)
{
    (void)context;
    fwrite(data, 1, len, stdout);
    return OH_OK;
}

static enum oh_status on_message_complete(void *context)
{
    (void)context;
    puts("message complete");
    return OH_OK;
}

int main(void)
{
    static const char request[] =
        "POST /submit HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello";
    struct oh_callbacks callbacks = {
        .on_request = on_request,
        .on_headers_complete = on_headers_complete,
        .on_body = on_body,
        .on_message_complete = on_message_complete,
    };

    struct oh_parser *parser = NULL;
    struct oh_error error;
    if (oh_parser_create(NULL, &callbacks, NULL, &parser, &error) != OH_OK) {
        return 1;
    }
    enum oh_status status = oh_parser_feed(parser, request, sizeof(request) - 1);
    if (status == OH_OK) {
        status = oh_parser_finish(parser);
    }
    if (status != OH_OK) {
        oh_parser_error(parser, &error);
        fprintf(stderr, "error %s at offset %llu\n", oh_status_string(status),
                (unsigned long long)error.offset);
    }
    oh_parser_destroy(parser);
    return status == OH_OK ? 0 : 1;
}
```

Callback slices are borrowed for the duration of the call. Strings are not
NUL-terminated, so use the lengths you are given. Returning anything other than
`OH_OK` from a callback aborts the parse with `OH_ABORTED`.

## Options and limits

Pass `NULL` for the defaults, or fill a `struct oh_options` and set any field to
0 to keep its default.

| Field | Default | Meaning |
| --- | --- | --- |
| `max_request_line` | 8192 | Request-line bytes, excluding CRLF. |
| `max_header_line` | 8192 | One header, trailer or chunk-size line, excluding CRLF. |
| `max_header_count` | 100 | Headers and trailers in one message. |
| `max_total_header_bytes` | 65536 | Request line plus all header and trailer lines. |
| `max_body_bytes` | 64 MiB | Content-Length value or total chunk bytes. `UINT64_MAX` disables it. |

The exact accounting and the error offset for each limit are in
[docs/DESIGN.md](docs/DESIGN.md).

## Building

With Make (`cc`, the system C compiler, by default):

```sh
make            # builds libopenhttp.a
make test       # unit tests
make stress     # randomized stress harness
make bench      # benchmark, 5 runs
make fuzz       # libFuzzer build (needs clang), FUZZ_TIME=10 by default
```

Other targets: `memcheck` (Valgrind), `sanitize` (ASan and UBSan), `werror`,
`format-check`, `format`, `tidy`, and `clean`.

With CMake:

```sh
cmake -S . -B build -DOPENHTTP_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix /path/to/prefix
```

CMake options: `OPENHTTP_BUILD_TESTS`, `OPENHTTP_BUILD_STRESS`,
`OPENHTTP_BUILD_BENCHMARKS`, `OPENHTTP_BUILD_FUZZER` (Clang only), and
`OPENHTTP_WARNINGS_AS_ERRORS`.

After installing, consume the library with:

```cmake
find_package(openhttp 2.0 CONFIG REQUIRED)
target_link_libraries(your_target PRIVATE openhttp::openhttp)
```

`tests/package` contains a C11 and a C++11 consumer that parse a request through
the installed package. The CI workflow has a job that builds them. That job has
not run on hosted runners yet.

## Repository layout

```text
openhttp.h, openhttp.c        public API and implementation
openhttp_internal.h           test hooks (only under OPENHTTP_TESTING)
tests/                        unit tests, stress harness, package consumers
fuzz/                         libFuzzer harness and seed corpus
bench/                        benchmark runner
cmake/                        package config template
docs/                         design, testing and benchmark documentation
LICENSE                       Unlicense text
```

## Needs improvement

- The test binaries are built with `-fstack-protector-strong`; MSVC enables
  `/GS` by default. The shipped library, the benchmark and the fuzz harness
  are left without it: consumers choose flags for the library,
  `docs/BENCHMARKS.md` pins the benchmark flags, and the fuzz harness already
  builds with AddressSanitizer and UBSan. `-D_FORTIFY_SOURCE` is not set
  because it requires optimization, and RELRO (`-Wl,-z,relro,-z,now`) is not
  set because it requires GNU ld.
- The `UINT32_MAX` line-limit path (a 4 GiB line buffer) is not exercised on 32-bit systems; allocation-failure tests cover its failure behavior instead.
- Windows and macOS behavior is validated only by CI, not on the development machine.

## Documentation

- [docs/DESIGN.md](docs/DESIGN.md): grammar, state machine, limits, error offsets
- [docs/TESTING.md](docs/TESTING.md): checks, coverage, breakage checks, gaps
- [docs/BENCHMARKS.md](docs/BENCHMARKS.md): workloads, input sizes, measured numbers

## License

This is free and unencumbered software released into the public domain under
the Unlicense. See [LICENSE](LICENSE).
