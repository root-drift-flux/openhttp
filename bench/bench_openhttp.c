#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "openhttp.h"

#define MAX_RUNS 100

#define OPENHTTP_STRINGIFY_IMPL(value) #value
#define OPENHTTP_STRINGIFY(value) OPENHTTP_STRINGIFY_IMPL(value)

struct bench_result {
    double seconds;
    unsigned long long requests;
    unsigned long long bytes;
    unsigned long long checksum;
};

struct benchmark {
    const char *name;
    struct bench_result (*run)(void);
};

/* Counts callback work so the parser cannot be optimized away. */
struct counters {
    unsigned long long callbacks;
    unsigned long long body_bytes;
};

static void fail(const char *message)
{
    fprintf(stderr, "benchmark failure: %s\n", message);
    exit(1);
}

static void check_status(enum oh_status status)
{
    if (status != OH_OK) {
        fail("parser returned an error");
    }
}

static void *xmalloc(size_t size)
{
    void *ptr = malloc(size);
    if (ptr == NULL) {
        fail("out of memory");
    }
    return ptr;
}

/*
 * Checked appends for the fixed benchmark input buffers. Every write reports
 * an error instead of continuing, so a wrong size constant cannot silently
 * truncate the input or write past the buffer.
 */

static size_t append_fmt(unsigned char *out, size_t cap, size_t len,
                         const char *format, ...)
{
    va_list args;
    int written;

    if (len >= cap) {
        fail("benchmark input buffer too small");
    }
    va_start(args, format);
    written = vsnprintf((char *)out + len, cap - len, format, args);
    va_end(args);
    if (written < 0) {
        fail("benchmark formatting failed");
    }
    if ((size_t)written >= cap - len) {
        fail("benchmark input buffer too small");
    }
    return len + (size_t)written;
}

static size_t append_bytes(unsigned char *out, size_t cap, size_t len,
                           const void *src, size_t n)
{
    if (len > cap || n > cap - len) {
        fail("benchmark input buffer too small");
    }
    memcpy(out + len, src, n);
    return len + n;
}

static size_t append_fill(unsigned char *out, size_t cap, size_t len,
                          unsigned char byte, size_t n)
{
    if (len > cap || n > cap - len) {
        fail("benchmark input buffer too small");
    }
    memset(out + len, byte, n);
    return len + n;
}

static double now_seconds(void)
{
    struct timespec ts;
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC) {
        fail("timespec_get failed");
    }
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static enum oh_status b_request(void *context, const char *method,
                                size_t method_len, const char *target,
                                size_t target_len, const char *version,
                                size_t version_len)
{
    struct counters *c = context;
    (void)method;
    (void)method_len;
    (void)target;
    (void)target_len;
    (void)version;
    (void)version_len;
    c->callbacks++;
    return OH_OK;
}

static enum oh_status b_header(void *context, const char *name, size_t name_len,
                               const char *value, size_t value_len)
{
    struct counters *c = context;
    (void)name;
    (void)name_len;
    (void)value;
    (void)value_len;
    c->callbacks++;
    return OH_OK;
}

static enum oh_status b_headers_complete(void *context, uint64_t content_length,
                                         int chunked)
{
    struct counters *c = context;
    (void)content_length;
    (void)chunked;
    c->callbacks++;
    return OH_OK;
}

static enum oh_status b_body(void *context, const char *data, size_t len)
{
    struct counters *c = context;
    (void)data;
    c->body_bytes += len;
    return OH_OK;
}

static enum oh_status b_message_complete(void *context)
{
    struct counters *c = context;
    c->callbacks++;
    return OH_OK;
}

static enum oh_status b_trailer(void *context, const char *name,
                                size_t name_len, const char *value,
                                size_t value_len)
{
    struct counters *c = context;
    (void)name;
    (void)name_len;
    (void)value;
    (void)value_len;
    c->callbacks++;
    return OH_OK;
}

/* Runs one input repeatedly through a single parser, resetting between
 * messages. Each message in the input is parsed in one feed call. */
static struct bench_result run_repeated(const unsigned char *input,
                                        size_t input_len,
                                        unsigned long long messages_per_input,
                                        unsigned long long inputs,
                                        const struct oh_options *options)
{
    struct counters c = { 0, 0 };
    struct oh_callbacks callbacks = {
        .on_request = b_request,
        .on_header = b_header,
        .on_headers_complete = b_headers_complete,
        .on_body = b_body,
        .on_message_complete = b_message_complete,
        .on_trailer = b_trailer,
    };
    struct oh_parser *parser = NULL;
    check_status(oh_parser_create(options, &callbacks, &c, &parser, NULL));

    double start = now_seconds();
    for (unsigned long long i = 0; i < inputs; i++) {
        oh_parser_reset(parser);
        check_status(oh_parser_feed(parser, input, input_len));
        check_status(oh_parser_finish(parser));
    }
    double elapsed = now_seconds() - start;

    oh_parser_destroy(parser);
    /* Every input must have produced at least one callback per message. */
    if (c.callbacks < messages_per_input * inputs) {
        fail("callbacks missing");
    }
    struct bench_result result;
    result.seconds = elapsed;
    result.requests = messages_per_input * inputs;
    result.bytes = (unsigned long long)input_len * inputs;
    result.checksum = c.callbacks + c.body_bytes;
    return result;
}

static struct bench_result bench_minimal_get(void)
{
    static const unsigned char input[] = "GET / HTTP/1.1\r\n\r\n";
    return run_repeated(input, sizeof(input) - 1, 1, 200000, NULL);
}

static size_t build_typical(unsigned char *out, size_t cap)
{
    static const char *const names[] = { "Host",
                                         "User-Agent",
                                         "Accept",
                                         "Accept-Language",
                                         "Accept-Encoding",
                                         "Connection",
                                         "Cache-Control",
                                         "Pragma",
                                         "Referer",
                                         "Cookie",
                                         "X-Request-Id",
                                         "X-Forwarded-For",
                                         "DNT",
                                         "Upgrade-Insecure-Requests",
                                         "Sec-Fetch-Site",
                                         "Sec-Fetch-Mode" };
    size_t len = append_fmt(out, cap, 0, "GET /api/items?id=42 HTTP/1.1\r\n");
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        len = append_fmt(out, cap, len, "%s: value-%02u\r\n", names[i],
                         (unsigned)i);
    }
    return append_bytes(out, cap, len, "\r\n", 2);
}

static struct bench_result bench_typical_16_headers(void)
{
    unsigned char *input = xmalloc(1024);
    size_t input_len = build_typical(input, 1024);
    struct bench_result result = run_repeated(input, input_len, 1, 50000, NULL);
    free(input);
    return result;
}

static struct bench_result bench_large_headers(void)
{
    /* Eight 8000-byte header lines give 64000 bytes of header data, just under
     * the default 65536-byte total limit. */
    enum { LINES = 8, LINE_LEN = 8000 };
    size_t cap = 16 + (size_t)LINES * (LINE_LEN + 2) + 2 + 1;
    unsigned char *input = xmalloc(cap);
    size_t len = append_fmt(input, cap, 0, "GET / HTTP/1.1\r\n");
    for (unsigned i = 0; i < LINES; i++) {
        len = append_bytes(input, cap, len, "X-Large: ", 9);
        len = append_fill(input, cap, len, (unsigned char)('a' + (int)(i % 26)),
                          LINE_LEN - 9);
        len = append_bytes(input, cap, len, "\r\n", 2);
    }
    len = append_bytes(input, cap, len, "\r\n", 2);
    struct bench_result result = run_repeated(input, len, 1, 2000, NULL);
    free(input);
    return result;
}

static struct bench_result bench_fixed_body(void)
{
    enum { BODY = 65536 };
    size_t cap = 128 + BODY;
    unsigned char *input = xmalloc(cap);
    size_t len = append_fmt(input, cap, 0,
                            "POST /upload HTTP/1.1\r\n"
                            "Content-Length: %d\r\n\r\n",
                            BODY);
    len = append_fill(input, cap, len, 'b', BODY);
    struct bench_result result = run_repeated(input, len, 1, 2000, NULL);
    free(input);
    return result;
}

static struct bench_result bench_chunked_body(void)
{
    enum { BODY = 65536, CHUNK = 1024 };
    size_t cap = 128 + BODY + (BODY / CHUNK) * 8 + 16;
    unsigned char *input = xmalloc(cap);
    size_t len = append_fmt(input, cap, 0,
                            "POST /upload HTTP/1.1\r\n"
                            "Transfer-Encoding: chunked\r\n\r\n");
    for (unsigned i = 0; i < BODY / CHUNK; i++) {
        len = append_fmt(input, cap, len, "%x\r\n", (unsigned)CHUNK);
        len = append_fill(input, cap, len, 'c', CHUNK);
        len = append_bytes(input, cap, len, "\r\n", 2);
    }
    len = append_bytes(input, cap, len, "0\r\n\r\n", 5);
    struct bench_result result = run_repeated(input, len, 1, 2000, NULL);
    free(input);
    return result;
}

static int compare_double(const void *left, const void *right)
{
    double a = *(const double *)left;
    double b = *(const double *)right;
    return (a > b) - (a < b);
}

static const char *compiler_description(void)
{
#if defined(__clang__)
    return "Clang " __clang_version__;
#elif defined(_MSC_VER)
    return "MSVC " OPENHTTP_STRINGIFY(_MSC_VER);
#elif defined(__GNUC__)
    return "GCC " __VERSION__;
#else
    return "unknown";
#endif
}

static const char *optimization_status(void)
{
#if defined(__OPTIMIZE__)
    return "enabled";
#elif defined(__GNUC__) || defined(__clang__)
    return "disabled";
#else
    return "not reported";
#endif
}

int main(int argc, char **argv)
{
    int runs = 5;

    if (argc > 2) {
        fprintf(stderr, "usage: %s [runs]\n", argv[0]);
        return 1;
    }
    if (argc == 2) {
        char *end = NULL;
        long value = strtol(argv[1], &end, 10);
        if (argv[1][0] == '\0' || end == NULL || *end != '\0' || value < 1 ||
            value > MAX_RUNS) {
            fprintf(stderr, "invalid run count: %s\n", argv[1]);
            return 1;
        }
        runs = (int)value;
    }

    static const struct benchmark benchmarks[] = {
        { "minimal_get", bench_minimal_get },
        { "typical_16_headers", bench_typical_16_headers },
        { "large_headers", bench_large_headers },
        { "fixed_body_64k", bench_fixed_body },
        { "chunked_body_64k", bench_chunked_body },
    };

    printf("compiler: %s\n", compiler_description());
    printf("optimization: %s\n", optimization_status());
    printf("runs: %d (median)\n", runs);
    printf("%-20s %12s %12s %14s %12s\n", "benchmark", "median_ms", "requests",
           "requests/s", "MB/s");

    for (size_t b = 0; b < sizeof(benchmarks) / sizeof(benchmarks[0]); b++) {
        double seconds[MAX_RUNS];
        struct bench_result last = { 0.0, 0, 0, 0 };
        for (int run = 0; run < runs; run++) {
            last = benchmarks[b].run();
            seconds[run] = last.seconds;
        }
        qsort(seconds, (size_t)runs, sizeof(seconds[0]), compare_double);
        double median = seconds[runs / 2];
        double requests_per_sec =
            median > 0.0 ? (double)last.requests / median : 0.0;
        double mb_per_sec =
            median > 0.0 ? (double)last.bytes / median / 1e6 : 0.0;
        printf("%-20s %12.3f %12llu %14.0f %12.2f\n", benchmarks[b].name,
               median * 1000.0, last.requests, requests_per_sec, mb_per_sec);
        if (last.checksum == 0) {
            fail("benchmark checksum is zero");
        }
    }

    return 0;
}
