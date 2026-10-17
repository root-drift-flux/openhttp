#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "openhttp.h"
#include "openhttp_internal.h"










#define REQUIRE(condition)                                             \
    do {                                                               \
        if (!(condition)) {                                            \
            fprintf(stderr, "check failed: %s at %s:%d\n", #condition, \
                    __FILE__, __LINE__);                               \
            abort();                                                   \
        }                                                              \
    } while (0)

typedef enum {
    EV_REQUEST,
    EV_HEADER,
    EV_HEADERS_COMPLETE,
    EV_BODY,
    EV_MESSAGE_COMPLETE,
    EV_TRAILER
} event_kind;

typedef struct {
    event_kind kind;
    char *parts[3];
    size_t lens[3];
    uint64_t number;
    int flag;
} capture_event;

typedef struct {
    capture_event *events;
    size_t count;
    size_t capacity;
    unsigned char *body;
    size_t body_len;
    size_t body_capacity;
    int calls;
    int abort_at;
    oh_status abort_status;
    int aborted;
    int bad_body;
    void *expected_context;
    int context_mismatch;
} capture;

static void *xmalloc(size_t size)
{
    void *ptr = malloc(size);
    if (ptr == NULL) {
        fprintf(stderr, "out of memory\n");
        abort();
    }
    return ptr;
}

static void *xrealloc(void *ptr, size_t size)
{
    void *next = realloc(ptr, size);
    if (next == NULL) {
        fprintf(stderr, "out of memory\n");
        abort();
    }
    return next;
}

static void capture_init(capture *cap)
{
    memset(cap, 0, sizeof(*cap));
    cap->abort_status = OH_ABORTED;
    cap->expected_context = cap;
}

static void capture_clear(capture *cap)
{
    for (size_t i = 0; i < cap->count; i++) {
        for (int part = 0; part < 3; part++) {
            free(cap->events[i].parts[part]);
        }
    }
    free(cap->events);
    free(cap->body);
    int abort_at = cap->abort_at;
    oh_status abort_status = cap->abort_status;
    void *expected_context = cap->expected_context;
    memset(cap, 0, sizeof(*cap));
    cap->abort_at = abort_at;
    cap->abort_status = abort_status;
    cap->expected_context = expected_context;
}

static void capture_destroy(capture *cap)
{
    capture_clear(cap);
}

static capture_event *add_event(capture *cap, event_kind kind)
{
    if (cap->count == cap->capacity) {
        size_t next = cap->capacity == 0 ? 16 : cap->capacity * 2;
        cap->events = xrealloc(cap->events, next * sizeof(*cap->events));
        cap->capacity = next;
    }
    capture_event *event = &cap->events[cap->count++];
    memset(event, 0, sizeof(*event));
    event->kind = kind;
    return event;
}

static void set_event_part(capture_event *event, int index, const char *data,
                           size_t len)
{
    REQUIRE(index >= 0 && index < 3);
    if (len == 0) {
        event->parts[index] = NULL;
        event->lens[index] = 0;
        return;
    }
    REQUIRE(data != NULL);
    char *copy = xmalloc(len);
    memcpy(copy, data, len);
    event->parts[index] = copy;
    event->lens[index] = len;
}

static void append_body(capture *cap, const char *data, size_t len)
{
    REQUIRE(len > 0);
    REQUIRE(data != NULL);
    if (cap->body_len + len > cap->body_capacity) {
        size_t next = cap->body_capacity == 0 ? 64 : cap->body_capacity;
        while (next < cap->body_len + len) {
            next *= 2;
        }
        cap->body = xrealloc(cap->body, next);
        cap->body_capacity = next;
    }
    memcpy(cap->body + cap->body_len, data, len);
    cap->body_len += len;
}

static int check_callback_start(capture *cap, void *context)
{
    if (context == cap->expected_context) {
        return 1;
    }
    cap->context_mismatch = 1;
    return 0;
}

static oh_status check_callback_abort(capture *cap)
{
    cap->calls++;
    if (cap->abort_at > 0 && cap->calls == cap->abort_at) {
        cap->aborted = 1;
        return cap->abort_status;
    }
    return OH_OK;
}

static oh_status cap_on_request(void *context, const char *method,
                                size_t method_len, const char *target,
                                size_t target_len, const char *version,
                                size_t version_len)
{
    capture *cap = context;
    if (!check_callback_start(cap, context)) {
        return OH_ABORTED;
    }
    REQUIRE(method != NULL || method_len == 0);
    REQUIRE(target != NULL || target_len == 0);
    REQUIRE(version != NULL || version_len == 0);
    capture_event *event = add_event(cap, EV_REQUEST);
    set_event_part(event, 0, method, method_len);
    set_event_part(event, 1, target, target_len);
    set_event_part(event, 2, version, version_len);
    return check_callback_abort(cap);
}

static oh_status cap_on_header(void *context, const char *name, size_t name_len,
                               const char *value, size_t value_len)
{
    capture *cap = context;
    if (!check_callback_start(cap, context)) {
        return OH_ABORTED;
    }
    REQUIRE(name != NULL || name_len == 0);
    REQUIRE(value != NULL || value_len == 0);
    capture_event *event = add_event(cap, EV_HEADER);
    set_event_part(event, 0, name, name_len);
    set_event_part(event, 1, value, value_len);
    return check_callback_abort(cap);
}

static oh_status cap_on_headers_complete(void *context, uint64_t content_length,
                                         int chunked)
{
    capture *cap = context;
    if (!check_callback_start(cap, context)) {
        return OH_ABORTED;
    }
    capture_event *event = add_event(cap, EV_HEADERS_COMPLETE);
    event->number = content_length;
    event->flag = chunked;
    return check_callback_abort(cap);
}

static oh_status cap_on_body(void *context, const char *data, size_t len)
{
    capture *cap = context;
    if (!check_callback_start(cap, context)) {
        return OH_ABORTED;
    }
    if (len == 0 || data == NULL) {
        cap->bad_body = 1;
    }
    append_body(cap, data, len);
    capture_event *event = add_event(cap, EV_BODY);
    event->number = len;
    return check_callback_abort(cap);
}

static oh_status cap_on_message_complete(void *context)
{
    capture *cap = context;
    if (!check_callback_start(cap, context)) {
        return OH_ABORTED;
    }
    add_event(cap, EV_MESSAGE_COMPLETE);
    return check_callback_abort(cap);
}

static oh_status cap_on_trailer(void *context, const char *name,
                                size_t name_len, const char *value,
                                size_t value_len)
{
    capture *cap = context;
    if (!check_callback_start(cap, context)) {
        return OH_ABORTED;
    }
    REQUIRE(name != NULL || name_len == 0);
    REQUIRE(value != NULL || value_len == 0);
    capture_event *event = add_event(cap, EV_TRAILER);
    set_event_part(event, 0, name, name_len);
    set_event_part(event, 1, value, value_len);
    return check_callback_abort(cap);
}

static oh_callbacks capture_callbacks(void)
{
    oh_callbacks callbacks = { cap_on_request,
                               cap_on_header,
                               cap_on_headers_complete,
                               cap_on_body,
                               cap_on_message_complete,
                               cap_on_trailer,
                               NULL };
    return callbacks;
}

static oh_parser *create_with_capture(const oh_options *options, capture *cap)
{
    oh_callbacks callbacks = capture_callbacks();
    oh_parser *parser = NULL;
    oh_error error;
    error.code = OH_SYNTAX_ERROR;
    error.offset = 999;
    oh_status status =
        oh_parser_create(options, &callbacks, cap, &parser, &error);
    REQUIRE(status == OH_OK);
    REQUIRE(parser != NULL);
    REQUIRE(error.code == OH_OK);
    REQUIRE(error.offset == 0);
    return parser;
}

























































static void expect_part(const capture_event *event, int index,
                        const char *expected, size_t expected_len)
{
    REQUIRE(event->lens[index] == expected_len);
    if (expected_len != 0) {
        REQUIRE(expected != NULL);
        REQUIRE(memcmp(event->parts[index], expected, expected_len) == 0);
    }
}

static void expect_request_event(const capture *cap, size_t index,
                                 const char *method, const char *target,
                                 const char *version)
{
    REQUIRE(index < cap->count);
    const capture_event *event = &cap->events[index];
    REQUIRE(event->kind == EV_REQUEST);
    expect_part(event, 0, method, strlen(method));
    expect_part(event, 1, target, strlen(target));
    expect_part(event, 2, version, strlen(version));
}

static void expect_slice_event(const capture *cap, size_t index,
                               event_kind kind, const char *name,
                               size_t name_len, const char *value,
                               size_t value_len)
{
    REQUIRE(index < cap->count);
    const capture_event *event = &cap->events[index];
    REQUIRE(event->kind == kind);
    expect_part(event, 0, name, name_len);
    expect_part(event, 1, value, value_len);
}

static void expect_error_run(const char *name, const oh_options *options,
                             const char *data, size_t len, oh_status expected,
                             uint64_t expected_offset)
{
    (void)name;
    capture cap;
    capture_init(&cap);
    oh_parser *parser = create_with_capture(options, &cap);
    oh_status status = oh_parser_feed(parser, data, len);
    if (status != expected) {
        fprintf(stderr, "unexpected feed status: %s\n", name);
    }
    REQUIRE(status == expected);
    oh_error error;
    REQUIRE(oh_parser_error(parser, &error) == OH_OK);
    if (error.code != expected || error.offset != expected_offset) {
        fprintf(stderr,
                "unexpected error for %s: code %d offset %" PRIu64
                " expected %d offset %" PRIu64 "\n",
                name, (int)error.code, error.offset, (int)expected,
                expected_offset);
    }
    REQUIRE(error.code == expected);
    REQUIRE(error.offset == expected_offset);
    REQUIRE(oh_parser_bytes_consumed(parser) == expected_offset);
    REQUIRE(oh_parser_feed(parser, "x", 1) == expected);
    REQUIRE(oh_parser_finish(parser) == expected);
    REQUIRE(oh_parser_error(parser, &error) == OH_OK);
    REQUIRE(error.code == expected);
    REQUIRE(error.offset == expected_offset);
    REQUIRE(oh_parser_bytes_consumed(parser) == expected_offset);
    oh_parser_destroy(parser);
    capture_destroy(&cap);
}

static void expect_ok_run(const char *name, const oh_options *options,
                          const char *data, size_t len, capture *out_cap)
{
    capture local;
    capture *cap = out_cap != NULL ? out_cap : &local;
    if (out_cap == NULL) {
        capture_init(cap);
    }
    oh_parser *parser = create_with_capture(options, cap);
    oh_status status = oh_parser_feed(parser, data, len);
    if (status != OH_OK) {
        fprintf(stderr, "unexpected feed error for %s: %d\n", name,
                (int)status);
    }
    REQUIRE(status == OH_OK);
    oh_error error;
    REQUIRE(oh_parser_error(parser, &error) == OH_OK);
    REQUIRE(error.code == OH_OK);
    REQUIRE(error.offset == len);
    REQUIRE(oh_parser_bytes_consumed(parser) == len);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    oh_parser_destroy(parser);
    if (out_cap == NULL) {
        capture_destroy(&local);
    }
}














static void test_status_strings(void)
{
    REQUIRE(strcmp(oh_status_string(OH_OK), "ok") == 0);
    REQUIRE(strcmp(oh_status_string(OH_INCOMPLETE), "incomplete") == 0);
    REQUIRE(strcmp(oh_status_string(OH_INVALID_ARGUMENT), "invalid argument") ==
            0);
    REQUIRE(strcmp(oh_status_string(OH_OUT_OF_MEMORY), "out of memory") == 0);
    REQUIRE(strcmp(oh_status_string(OH_SYNTAX_ERROR), "syntax error") == 0);
    REQUIRE(strcmp(oh_status_string(OH_LIMIT_EXCEEDED), "limit exceeded") == 0);
    REQUIRE(strcmp(oh_status_string(OH_ABORTED), "aborted") == 0);
    REQUIRE(strcmp(oh_status_string((oh_status)42), /* NOLINT */
                   "unknown status") == 0);
    REQUIRE(strcmp(oh_status_string((oh_status)-99), /* NOLINT */
                   "unknown status") == 0);
}









































































































































































































































































































































































































































































































































































































































































































































































































































































typedef struct {
    const char *name;
    const char *data;
    size_t len;
    int has_options;
    oh_options options;
    oh_status expected_feed;
    oh_status expected_finish;
} sweep_sample;






































































































































































































































































































































































































































































































static void test_null_arguments_and_lifecycle(void)
{
    capture cap;
    capture_init(&cap);
    oh_callbacks callbacks = capture_callbacks();
    oh_options options = { 0, 0, 0, 0, 0 };
    options.max_request_line = 40;
    oh_parser *parser = NULL;
    oh_error error;

    REQUIRE(oh_parser_create(NULL, &callbacks, &cap, NULL, &error) ==
            OH_INVALID_ARGUMENT);
    REQUIRE(error.code == OH_INVALID_ARGUMENT && error.offset == 0);
    REQUIRE(oh_parser_create(NULL, NULL, &cap, &parser, &error) ==
            OH_INVALID_ARGUMENT);
    REQUIRE(parser == NULL);
    REQUIRE(error.code == OH_INVALID_ARGUMENT && error.offset == 0);
    oh_callbacks missing = callbacks;
    missing.on_request = NULL;
    REQUIRE(oh_parser_create(NULL, &missing, &cap, &parser, &error) ==
            OH_INVALID_ARGUMENT);
    REQUIRE(parser == NULL);
    missing = callbacks;
    missing.on_headers_complete = NULL;
    REQUIRE(oh_parser_create(NULL, &missing, &cap, &parser, &error) ==
            OH_INVALID_ARGUMENT);
    missing = callbacks;
    missing.on_message_complete = NULL;
    REQUIRE(oh_parser_create(NULL, &missing, &cap, &parser, &error) ==
            OH_INVALID_ARGUMENT);
    REQUIRE(oh_parser_create(NULL, &callbacks, &cap, &parser, NULL) == OH_OK);
    REQUIRE(parser != NULL);

    REQUIRE(oh_parser_feed(NULL, "x", 1) == OH_INVALID_ARGUMENT);
    REQUIRE(oh_parser_feed(parser, NULL, 1) == OH_INVALID_ARGUMENT);
    REQUIRE(oh_parser_feed(parser, NULL, 0) == OH_OK);
    REQUIRE(oh_parser_finish(NULL) == OH_INVALID_ARGUMENT);
    REQUIRE(oh_parser_error(NULL, &error) == OH_INVALID_ARGUMENT);
    REQUIRE(oh_parser_error(parser, NULL) == OH_INVALID_ARGUMENT);
    REQUIRE(oh_parser_error(parser, &error) == OH_OK);
    REQUIRE(error.code == OH_OK && error.offset == 0);
    REQUIRE(oh_parser_bytes_consumed(NULL) == 0);
    REQUIRE(oh_parser_bytes_consumed(parser) == 0);
    oh_parser_reset(NULL);
    oh_parser_destroy(NULL);

    /* Invalid feed arguments do not poison the parser. */
    static const char minimal[] = "GET / HTTP/1.1\r\n\r\n";
    REQUIRE(oh_parser_feed(parser, minimal, sizeof(minimal) - 1) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(oh_parser_feed(parser, NULL, 1) == OH_INVALID_ARGUMENT);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    oh_parser_reset(parser);
    REQUIRE(oh_parser_finish(parser) == OH_OK);

    /* Reset clears error state and keeps configured options. */
    REQUIRE(oh_parser_feed(parser, "GET / HTTP/1.0\r\n\r\n", 18) ==
            OH_SYNTAX_ERROR);
    oh_parser_reset(parser);
    REQUIRE(oh_parser_error(parser, &error) == OH_OK);
    REQUIRE(error.code == OH_OK && error.offset == 0);
    REQUIRE(oh_parser_bytes_consumed(parser) == 0);
    REQUIRE(oh_parser_feed(parser, minimal, sizeof(minimal) - 1) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);

    /* A parser created with max_request_line = 40 must keep that limit after
     * reset. The request line "GET /" + 30 a's + " HTTP/1.1" is 44 bytes, so
     * the 41st byte (zero-based offset 40) exceeds the limit. */
    oh_parser_destroy(parser);
    REQUIRE(oh_parser_create(&options, &callbacks, &cap, &parser, &error) ==
            OH_OK);
    char too_long[64];
    int written =
        snprintf(too_long, sizeof(too_long), "GET /%.*s HTTP/1.1\r\n\r\n", 30,
                 "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    REQUIRE(written > 0);
    REQUIRE(oh_parser_feed(parser, too_long, (size_t)written) ==
            OH_LIMIT_EXCEEDED);
    REQUIRE(oh_parser_error(parser, &error) == OH_OK);
    REQUIRE(error.code == OH_LIMIT_EXCEEDED);
    REQUIRE(error.offset == 40);
    oh_parser_reset(parser);
    REQUIRE(oh_parser_feed(parser, minimal, sizeof(minimal) - 1) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);

    /* Reset retains options; copy of options/callbacks at create. */
    oh_parser_destroy(parser);
    capture_clear(&cap);

    options.max_request_line = 1;
    oh_callbacks bad_callbacks = callbacks;
    bad_callbacks.on_request = NULL;
    REQUIRE(oh_parser_create(&options, &bad_callbacks, &cap, &parser, &error) ==
            OH_INVALID_ARGUMENT);
    REQUIRE(parser == NULL);
    REQUIRE(oh_parser_create(NULL, &callbacks, &cap, &parser, &error) == OH_OK);
    REQUIRE(parser != NULL);
    oh_parser_destroy(parser);
    capture_clear(&cap);

    oh_callbacks good = capture_callbacks();
    options.max_request_line = 40;
    REQUIRE(oh_parser_create(&options, &good, &cap, &parser, &error) == OH_OK);
    REQUIRE(parser != NULL);
    options.max_request_line = 1;
    good.on_request = NULL;
    oh_parser_reset(parser);
    REQUIRE(oh_parser_feed(parser, minimal, sizeof(minimal) - 1) == OH_OK);
    oh_parser_destroy(parser);
    capture_destroy(&cap);

    /* Context argument takes precedence; callbacks.context is the fallback. */
    capture cap_a;
    capture cap_b;
    capture_init(&cap_a);
    capture_init(&cap_b);
    oh_callbacks ctx_cb = capture_callbacks();
    ctx_cb.context = &cap_b;
    REQUIRE(oh_parser_create(NULL, &ctx_cb, &cap_a, &parser, &error) == OH_OK);
    REQUIRE(oh_parser_feed(parser, minimal, sizeof(minimal) - 1) == OH_OK);
    REQUIRE(cap_a.count == 3);
    REQUIRE(cap_b.count == 0);
    oh_parser_destroy(parser);
    capture_clear(&cap_a);
    capture_clear(&cap_b);

    ctx_cb.context = &cap_b;
    REQUIRE(oh_parser_create(NULL, &ctx_cb, NULL, &parser, &error) == OH_OK);
    REQUIRE(oh_parser_feed(parser, minimal, sizeof(minimal) - 1) == OH_OK);
    REQUIRE(cap_b.count == 3);
    REQUIRE(cap_a.count == 0);
    oh_parser_destroy(parser);
    capture_destroy(&cap_a);
    capture_destroy(&cap_b);
}

























































typedef struct {
    int headers;
    int messages;
    int name_ok;
    int value_ok;
    uint64_t content_length;
    int chunked;
    size_t body;
} probe;

/*
 * Request line: a minimal request, pipelined requests, the request-line limit,
 * and the request-line grammar errors. Only input that every later stage keeps
 * valid is used here.
 */
static void test_request_line_stage(void)
{
    static const char minimal[] = "GET / HTTP/1.1\r\n\r\n";
    capture cap;
    capture_init(&cap);
    expect_ok_run("stage-a-minimal", NULL, minimal, sizeof(minimal) - 1, &cap);
    REQUIRE(cap.count == 3);
    expect_request_event(&cap, 0, "GET", "/", "HTTP/1.1");
    REQUIRE(cap.events[1].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[1].number == 0 && cap.events[1].flag == 0);
    REQUIRE(cap.events[2].kind == EV_MESSAGE_COMPLETE);
    capture_clear(&cap);

    static const char pipelined[] =
        "GET /1 HTTP/1.1\r\n\r\nOPTIONS * HTTP/1.1\r\n\r\n";
    expect_ok_run("stage-a-pipelined", NULL, pipelined,
                  sizeof(pipelined) - 1, &cap);
    REQUIRE(cap.count == 6);
    expect_request_event(&cap, 0, "GET", "/1", "HTTP/1.1");
    expect_request_event(&cap, 3, "OPTIONS", "*", "HTTP/1.1");
    capture_clear(&cap);

    /* The request line is 14 bytes; the limit is exact at 14 and 13 fails. */
    oh_options exact;
    memset(&exact, 0, sizeof(exact));
    exact.max_request_line = 14;
    expect_ok_run("stage-a-request-line-exact", &exact, minimal,
                  sizeof(minimal) - 1, NULL);
    oh_options small;
    memset(&small, 0, sizeof(small));
    small.max_request_line = 13;
    expect_error_run("stage-a-request-line-over", &small, minimal,
                     sizeof(minimal) - 1, OH_LIMIT_EXCEEDED, 13);

    static const char leading_space[] = " GET / HTTP/1.1\r\n\r\n";
    expect_error_run("stage-a-leading-space", NULL, leading_space,
                     sizeof(leading_space) - 1, OH_SYNTAX_ERROR, 0);
    static const char bad_method[] = "GE(T / HTTP/1.1\r\n\r\n";
    expect_error_run("stage-a-bad-method", NULL, bad_method,
                     sizeof(bad_method) - 1, OH_SYNTAX_ERROR, 2);
    static const char double_space[] = "GET  / HTTP/1.1\r\n\r\n";
    expect_error_run("stage-a-double-space", NULL, double_space,
                     sizeof(double_space) - 1, OH_SYNTAX_ERROR, 4);
    static const char bad_version[] = "GET / HTTP/1.0\r\n\r\n";
    expect_error_run("stage-a-bad-version", NULL, bad_version,
                     sizeof(bad_version) - 1, OH_SYNTAX_ERROR, 13);
    static const char lf_only[] = "GET / HTTP/1.1\n\n";
    expect_error_run("stage-a-lf-only", NULL, lf_only, sizeof(lf_only) - 1,
                     OH_SYNTAX_ERROR, 14);
    static const char bare_cr[] = "GET / HTTP/1.1\rX";
    expect_error_run("stage-a-bare-cr", NULL, bare_cr, sizeof(bare_cr) - 1,
                     OH_SYNTAX_ERROR, 14);
}

/*
 * Header fields: names, optional whitespace, an empty value, obs-text bytes,
 * the header count and line limits, and the header grammar errors. The
 * Content-Length and Transfer-Encoding headers are not used here because a
 * later stage gives them meaning.
 */
static void test_header_fields_stage(void)
{
    static const char headers[] = "GET / HTTP/1.1\r\n"
                                  "Host: example.com\r\n"
                                  "X-Empty:\r\n"
                                  "X-OWS: \t  spaced value \t \r\n"
                                  "X-Obs: \x80\xff\xc3\xa9\r\n"
                                  "\r\n";
    capture cap;
    capture_init(&cap);
    expect_ok_run("stage-b-headers", NULL, headers, sizeof(headers) - 1, &cap);
    REQUIRE(cap.count == 7);
    expect_request_event(&cap, 0, "GET", "/", "HTTP/1.1");
    expect_slice_event(&cap, 1, EV_HEADER, "Host", 4, "example.com", 11);
    expect_slice_event(&cap, 2, EV_HEADER, "X-Empty", 7, "", 0);
    expect_slice_event(&cap, 3, EV_HEADER, "X-OWS", 5, "spaced value", 12);
    expect_slice_event(&cap, 4, EV_HEADER, "X-Obs", 5, "\x80\xff\xc3\xa9", 4);
    REQUIRE(cap.events[5].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[6].kind == EV_MESSAGE_COMPLETE);
    capture_clear(&cap);

    /* Two headers with max_header_count = 1: the second header fails at 22. */
    oh_options count;
    memset(&count, 0, sizeof(count));
    count.max_header_count = 1;
    static const char two_headers[] = "GET / HTTP/1.1\r\nA: 1\r\nB: 2\r\n\r\n";
    expect_error_run("stage-b-header-count", &count, two_headers,
                     sizeof(two_headers) - 1, OH_LIMIT_EXCEEDED, 22);

    /* "X-A: 0123456789" is 15 bytes: limit 14 fails at offset 16 + 14 = 30. */
    oh_options line;
    memset(&line, 0, sizeof(line));
    line.max_header_line = 14;
    static const char long_line[] = "GET / HTTP/1.1\r\nX-A: 0123456789\r\n\r\n";
    expect_error_run("stage-b-header-line", &line, long_line,
                     sizeof(long_line) - 1, OH_LIMIT_EXCEEDED, 30);
    line.max_header_line = 15;
    expect_ok_run("stage-b-header-line-exact", &line, long_line,
                  sizeof(long_line) - 1, NULL);

    static const char folded_space[] =
        "GET / HTTP/1.1\r\nX: a\r\n b\r\n\r\n";
    expect_error_run("stage-b-folded", NULL, folded_space,
                     sizeof(folded_space) - 1, OH_SYNTAX_ERROR, 22);
    static const char bad_name[] = "GET / HTTP/1.1\r\nBad Name: x\r\n\r\n";
    expect_error_run("stage-b-bad-name", NULL, bad_name, sizeof(bad_name) - 1,
                     OH_SYNTAX_ERROR, 19);
    static const char empty_name[] = "GET / HTTP/1.1\r\n: x\r\n\r\n";
    expect_error_run("stage-b-empty-name", NULL, empty_name,
                     sizeof(empty_name) - 1, OH_SYNTAX_ERROR, 16);
    static const char no_colon[] = "GET / HTTP/1.1\r\nNoColon\r\n\r\n";
    expect_error_run("stage-b-no-colon", NULL, no_colon,
                     sizeof(no_colon) - 1, OH_SYNTAX_ERROR, 23);
    static const char bare_cr_value[] = "GET / HTTP/1.1\r\nX: a\rY\r\n\r\n";
    expect_error_run("stage-b-bare-cr", NULL, bare_cr_value,
                     sizeof(bare_cr_value) - 1, OH_SYNTAX_ERROR, 20);
    static const char bare_lf_value[] = "GET / HTTP/1.1\r\nX: a\n\r\n";
    expect_error_run("stage-b-bare-lf", NULL, bare_lf_value,
                     sizeof(bare_lf_value) - 1, OH_SYNTAX_ERROR, 20);
    static const char value_nul[] = "GET / HTTP/1.1\r\nX: a\0b\r\n\r\n";
    expect_error_run("stage-b-value-nul", NULL, value_nul,
                     sizeof(value_nul) - 1, OH_SYNTAX_ERROR, 20);
    static const char value_del[] = "GET / HTTP/1.1\r\nX: a\x7f"
                                    "b\r\n\r\n";
    expect_error_run("stage-b-value-del", NULL, value_del,
                     sizeof(value_del) - 1, OH_SYNTAX_ERROR, 20);
}

/*
 * Content-Length bodies: zero length, a body split over feeds, pipelined
 * messages, the body limit, the Content-Length grammar errors, a short body,
 * and optional callbacks.
 */
static void test_content_length_stage(void)
{
    static const char zero_length[] =
        "POST /z HTTP/1.1\r\nContent-Length: 0\r\n\r\n";
    capture cap;
    capture_init(&cap);
    expect_ok_run("stage-c-cl-zero", NULL, zero_length,
                  sizeof(zero_length) - 1, &cap);
    REQUIRE(cap.count == 4);
    expect_request_event(&cap, 0, "POST", "/z", "HTTP/1.1");
    expect_slice_event(&cap, 1, EV_HEADER, "Content-Length", 14, "0", 1);
    REQUIRE(cap.events[2].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[2].number == 0 && cap.events[2].flag == 0);
    REQUIRE(cap.events[3].kind == EV_MESSAGE_COMPLETE);
    REQUIRE(cap.body_len == 0);
    capture_clear(&cap);

    static const char pipelined[] =
        "GET /1 HTTP/1.1\r\nHost: a\r\n\r\n"
        "GET /2 HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc"
        "GET /3 HTTP/1.1\r\n\r\n";
    expect_ok_run("stage-c-pipelined", NULL, pipelined, sizeof(pipelined) - 1,
                  &cap);
    REQUIRE(cap.count == 12);
    REQUIRE(cap.body_len == 3);
    REQUIRE(memcmp(cap.body, "abc", 3) == 0);
    expect_request_event(&cap, 0, "GET", "/1", "HTTP/1.1");
    expect_slice_event(&cap, 1, EV_HEADER, "Host", 4, "a", 1);
    REQUIRE(cap.events[2].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[3].kind == EV_MESSAGE_COMPLETE);
    expect_request_event(&cap, 4, "GET", "/2", "HTTP/1.1");
    expect_slice_event(&cap, 5, EV_HEADER, "Content-Length", 14, "3", 1);
    REQUIRE(cap.events[6].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[6].number == 3 && cap.events[6].flag == 0);
    REQUIRE(cap.events[7].kind == EV_BODY && cap.events[7].number == 3);
    REQUIRE(cap.events[8].kind == EV_MESSAGE_COMPLETE);
    expect_request_event(&cap, 9, "GET", "/3", "HTTP/1.1");
    REQUIRE(cap.events[10].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[10].number == 0 && cap.events[10].flag == 0);
    REQUIRE(cap.events[11].kind == EV_MESSAGE_COMPLETE);
    capture_clear(&cap);

    static const char split_body[] =
        "POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\n";
    oh_parser *parser = create_with_capture(NULL, &cap);
    REQUIRE(oh_parser_feed(parser, split_body, sizeof(split_body) - 1) ==
            OH_OK);
    REQUIRE(oh_parser_feed(parser, "he", 2) == OH_OK);
    REQUIRE(oh_parser_feed(parser, "llo", 3) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(cap.body_len == 5);
    REQUIRE(memcmp(cap.body, "hello", 5) == 0);
    REQUIRE(cap.count == 6);
    REQUIRE(cap.events[3].kind == EV_BODY && cap.events[3].number == 2);
    REQUIRE(cap.events[4].kind == EV_BODY && cap.events[4].number == 3);
    REQUIRE(cap.events[5].kind == EV_MESSAGE_COMPLETE);
    oh_parser_destroy(parser);
    capture_clear(&cap);

    /* A body of 3 against max_body_bytes = 2 fails at the value, offset 33. */
    oh_options body;
    memset(&body, 0, sizeof(body));
    body.max_body_bytes = 2;
    static const char over_limit[] =
        "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc";
    expect_error_run("stage-c-body-limit", &body, over_limit,
                     sizeof(over_limit) - 1, OH_LIMIT_EXCEEDED, 33);

    static const char duplicate_cl[] = "POST / HTTP/1.1\r\n"
                                       "Content-Length: 1\r\n"
                                       "Content-Length: 1\r\n"
                                       "\r\n";
    expect_error_run("stage-c-duplicate-cl", NULL, duplicate_cl,
                     sizeof(duplicate_cl) - 1, OH_SYNTAX_ERROR, 36);
    static const char cl_empty[] =
        "POST / HTTP/1.1\r\nContent-Length:\r\n\r\n";
    expect_error_run("stage-c-cl-empty", NULL, cl_empty, sizeof(cl_empty) - 1,
                     OH_SYNTAX_ERROR, 32);
    static const char cl_sign[] =
        "POST / HTTP/1.1\r\nContent-Length: +5\r\n\r\n";
    expect_error_run("stage-c-cl-sign", NULL, cl_sign, sizeof(cl_sign) - 1,
                     OH_SYNTAX_ERROR, 33);
    static const char cl_overflow[] =
        "POST / HTTP/1.1\r\nContent-Length: 18446744073709551616\r\n\r\n";
    expect_error_run("stage-c-cl-overflow", NULL, cl_overflow,
                     sizeof(cl_overflow) - 1, OH_SYNTAX_ERROR, 52);

    static const char short_body[] =
        "POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\nabc";
    parser = create_with_capture(NULL, &cap);
    REQUIRE(oh_parser_feed(parser, short_body, sizeof(short_body) - 1) ==
            OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
    REQUIRE(oh_parser_bytes_consumed(parser) == sizeof(short_body) - 1);
    oh_parser_destroy(parser);
    capture_destroy(&cap);
}

/*
 * Chunked bodies and trailers: a chunked message with trailers, a zero-size
 * chunk with no trailers, leading zeros in a chunk size, and the chunk and
 * trailer grammar errors. Offsets are counted from the 47-byte header block.
 */
static void test_chunked_stage(void)
{
    static const char chunked_trailers[] = "POST /up HTTP/1.1\r\n"
                                           "Transfer-Encoding: ChUnKeD\r\n"
                                           "\r\n"
                                           "4\r\nWiki\r\n"
                                           "5\r\npedia\r\n"
                                           "0\r\n"
                                           "X-Trailer: yes\r\n"
                                           "X-Empty-Trailer:\r\n"
                                           "\r\n";
    capture cap;
    capture_init(&cap);
    expect_ok_run("stage-d-trailers", NULL, chunked_trailers,
                  sizeof(chunked_trailers) - 1, &cap);
    REQUIRE(cap.body_len == 9);
    REQUIRE(memcmp(cap.body, "Wikipedia", 9) == 0);
    REQUIRE(cap.count == 8);
    expect_request_event(&cap, 0, "POST", "/up", "HTTP/1.1");
    expect_slice_event(&cap, 1, EV_HEADER, "Transfer-Encoding", 17, "ChUnKeD",
                       7);
    REQUIRE(cap.events[2].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[2].flag == 1);
    REQUIRE(cap.events[3].kind == EV_BODY && cap.events[3].number == 4);
    REQUIRE(cap.events[4].kind == EV_BODY && cap.events[4].number == 5);
    expect_slice_event(&cap, 5, EV_TRAILER, "X-Trailer", 9, "yes", 3);
    expect_slice_event(&cap, 6, EV_TRAILER, "X-Empty-Trailer", 15, "", 0);
    REQUIRE(cap.events[7].kind == EV_MESSAGE_COMPLETE);
    capture_clear(&cap);

    static const char chunked_zeros[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0004\r\ntest\r\n000\r\n\r\n";
    expect_ok_run("stage-d-leading-zeros", NULL, chunked_zeros,
                  sizeof(chunked_zeros) - 1, &cap);
    REQUIRE(cap.body_len == 4);
    REQUIRE(memcmp(cap.body, "test", 4) == 0);
    capture_clear(&cap);

    static const char chunk_ext[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "4;foo=bar\r\n";
    expect_error_run("stage-d-chunk-ext", NULL, chunk_ext,
                     sizeof(chunk_ext) - 1, OH_SYNTAX_ERROR, 48);
    static const char chunk_bad_hex[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "g\r\n";
    expect_error_run("stage-d-chunk-bad-hex", NULL, chunk_bad_hex,
                     sizeof(chunk_bad_hex) - 1, OH_SYNTAX_ERROR, 47);
    static const char chunk_empty_line[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n\r\n";
    expect_error_run("stage-d-chunk-empty-line", NULL, chunk_empty_line,
                     sizeof(chunk_empty_line) - 1, OH_SYNTAX_ERROR, 47);
    static const char chunk_overflow[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "10000000000000000\r\n";
    expect_error_run("stage-d-chunk-overflow", NULL, chunk_overflow,
                     sizeof(chunk_overflow) - 1, OH_SYNTAX_ERROR, 63);
    static const char chunk_bare_cr[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "1\r\nA\rX";
    expect_error_run("stage-d-chunk-bare-cr", NULL, chunk_bare_cr,
                     sizeof(chunk_bare_cr) - 1, OH_SYNTAX_ERROR, 51);
    static const char bad_trailer_name[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\nBad Name: x\r\n\r\n";
    expect_error_run("stage-d-bad-trailer-name", NULL, bad_trailer_name,
                     sizeof(bad_trailer_name) - 1, OH_SYNTAX_ERROR, 53);
    static const char trailer_cl[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\nContent-Length: 1\r\n\r\n";
    expect_error_run("stage-d-trailer-cl", NULL, trailer_cl,
                     sizeof(trailer_cl) - 1, OH_SYNTAX_ERROR, 50);
    static const char trailer_missing_colon[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\nBadTrailer\r\n\r\n";
    expect_error_run("stage-d-trailer-missing-colon", NULL,
                     trailer_missing_colon, sizeof(trailer_missing_colon) - 1,
                     OH_SYNTAX_ERROR, 60);
}

int main(void)
{
    test_status_strings();
    test_null_arguments_and_lifecycle();
    test_request_line_stage();
    test_header_fields_stage();
    test_content_length_stage();
    test_chunked_stage();
    puts("all parser unit tests passed");
    return 0;
}
