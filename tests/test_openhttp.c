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

/* Copies n bytes without a NUL terminator. Used for binary fixture buffers. */
static void put_bytes(void *dst, const char *src, size_t n)
{
    unsigned char *out = dst;
    for (size_t i = 0; i < n; i++) {
        out[i] = (unsigned char)src[i];
    }
}

#define REQUIRE(condition)                                             \
    do {                                                               \
        if (!(condition)) {                                            \
            fprintf(stderr, "check failed: %s at %s:%d\n", #condition, \
                    __FILE__, __LINE__);                               \
            abort();                                                   \
        }                                                              \
    } while (0)

enum event_kind {
    EV_REQUEST,
    EV_HEADER,
    EV_HEADERS_COMPLETE,
    EV_BODY,
    EV_MESSAGE_COMPLETE,
    EV_TRAILER
};

struct capture_event {
    enum event_kind kind;
    char *parts[3];
    size_t lens[3];
    uint64_t number;
    int flag;
};

struct capture {
    struct capture_event *events;
    size_t count;
    size_t capacity;
    unsigned char *body;
    size_t body_len;
    size_t body_capacity;
    int calls;
    int abort_at;
    enum oh_status abort_status;
    int aborted;
    int bad_body;
    void *expected_context;
    int context_mismatch;
};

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

static void capture_init(struct capture *cap)
{
    memset(cap, 0, sizeof(*cap));
    cap->abort_status = OH_ABORTED;
    cap->expected_context = cap;
}

static void capture_clear(struct capture *cap)
{
    for (size_t i = 0; i < cap->count; i++) {
        for (int part = 0; part < 3; part++) {
            free(cap->events[i].parts[part]);
        }
    }
    free(cap->events);
    free(cap->body);
    int abort_at = cap->abort_at;
    enum oh_status abort_status = cap->abort_status;
    void *expected_context = cap->expected_context;
    memset(cap, 0, sizeof(*cap));
    cap->abort_at = abort_at;
    cap->abort_status = abort_status;
    cap->expected_context = expected_context;
}

static void capture_destroy(struct capture *cap)
{
    capture_clear(cap);
}

static struct capture_event *add_event(struct capture *cap,
                                       enum event_kind kind)
{
    if (cap->count == cap->capacity) {
        size_t next = cap->capacity == 0 ? 16 : cap->capacity * 2;
        cap->events = xrealloc(cap->events, next * sizeof(*cap->events));
        cap->capacity = next;
    }
    struct capture_event *event = &cap->events[cap->count++];
    memset(event, 0, sizeof(*event));
    event->kind = kind;
    return event;
}

static void set_event_part(struct capture_event *event, int index,
                           const char *data, size_t len)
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

static void append_body(struct capture *cap, const char *data, size_t len)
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

/* True when the captured body begins with the expected bytes. A NULL body or a
 * body shorter than len is a mismatch, never a read. */
static int body_starts_with(const struct capture *cap, const char *expected,
                            size_t len)
{
    return cap->body != NULL && cap->body_len >= len &&
           memcmp(cap->body, expected, len) == 0;
}

static int check_callback_start(struct capture *cap, void *context)
{
    if (context == cap->expected_context) {
        return 1;
    }
    cap->context_mismatch = 1;
    return 0;
}

static enum oh_status check_callback_abort(struct capture *cap)
{
    cap->calls++;
    if (cap->abort_at > 0 && cap->calls == cap->abort_at) {
        cap->aborted = 1;
        return cap->abort_status;
    }
    return OH_OK;
}

static enum oh_status cap_on_request(void *context, const char *method,
                                     size_t method_len, const char *target,
                                     size_t target_len, const char *version,
                                     size_t version_len)
{
    struct capture *cap = context;
    if (!check_callback_start(cap, context)) {
        return OH_ABORTED;
    }
    REQUIRE(method != NULL || method_len == 0);
    REQUIRE(target != NULL || target_len == 0);
    REQUIRE(version != NULL || version_len == 0);
    struct capture_event *event = add_event(cap, EV_REQUEST);
    set_event_part(event, 0, method, method_len);
    set_event_part(event, 1, target, target_len);
    set_event_part(event, 2, version, version_len);
    return check_callback_abort(cap);
}

static enum oh_status cap_on_header(void *context, const char *name,
                                    size_t name_len, const char *value,
                                    size_t value_len)
{
    struct capture *cap = context;
    if (!check_callback_start(cap, context)) {
        return OH_ABORTED;
    }
    REQUIRE(name != NULL || name_len == 0);
    REQUIRE(value != NULL || value_len == 0);
    struct capture_event *event = add_event(cap, EV_HEADER);
    set_event_part(event, 0, name, name_len);
    set_event_part(event, 1, value, value_len);
    return check_callback_abort(cap);
}

static enum oh_status
cap_on_headers_complete(void *context, uint64_t content_length, int chunked)
{
    struct capture *cap = context;
    if (!check_callback_start(cap, context)) {
        return OH_ABORTED;
    }
    struct capture_event *event = add_event(cap, EV_HEADERS_COMPLETE);
    event->number = content_length;
    event->flag = chunked;
    return check_callback_abort(cap);
}

static enum oh_status cap_on_body(void *context, const char *data, size_t len)
{
    struct capture *cap = context;
    if (!check_callback_start(cap, context)) {
        return OH_ABORTED;
    }
    if (len == 0 || data == NULL) {
        cap->bad_body = 1;
    }
    append_body(cap, data, len);
    struct capture_event *event = add_event(cap, EV_BODY);
    event->number = len;
    return check_callback_abort(cap);
}

static enum oh_status cap_on_message_complete(void *context)
{
    struct capture *cap = context;
    if (!check_callback_start(cap, context)) {
        return OH_ABORTED;
    }
    add_event(cap, EV_MESSAGE_COMPLETE);
    return check_callback_abort(cap);
}

static enum oh_status cap_on_trailer(void *context, const char *name,
                                     size_t name_len, const char *value,
                                     size_t value_len)
{
    struct capture *cap = context;
    if (!check_callback_start(cap, context)) {
        return OH_ABORTED;
    }
    REQUIRE(name != NULL || name_len == 0);
    REQUIRE(value != NULL || value_len == 0);
    struct capture_event *event = add_event(cap, EV_TRAILER);
    set_event_part(event, 0, name, name_len);
    set_event_part(event, 1, value, value_len);
    return check_callback_abort(cap);
}

static struct oh_callbacks capture_callbacks(void)
{
    struct oh_callbacks callbacks = { cap_on_request,
                                      cap_on_header,
                                      cap_on_headers_complete,
                                      cap_on_body,
                                      cap_on_message_complete,
                                      cap_on_trailer,
                                      NULL };
    return callbacks;
}

static struct oh_parser *create_with_capture(const struct oh_options *options,
                                             struct capture *cap)
{
    struct oh_callbacks callbacks = capture_callbacks();
    struct oh_parser *parser = NULL;
    struct oh_error error;
    error.code = OH_SYNTAX_ERROR;
    error.offset = 999;
    enum oh_status status =
        oh_parser_create(options, &callbacks, cap, &parser, &error);
    REQUIRE(status == OH_OK);
    REQUIRE(parser != NULL);
    REQUIRE(error.code == OH_OK);
    REQUIRE(error.offset == 0);
    return parser;
}

static int events_equal(const struct capture_event *a,
                        const struct capture_event *b)
{
    if (a->kind != b->kind) {
        return 0;
    }
    if (a->kind == EV_HEADERS_COMPLETE) {
        return a->number == b->number && a->flag == b->flag;
    }
    if (a->kind == EV_MESSAGE_COMPLETE || a->kind == EV_BODY) {
        return 1;
    }
    int part_count = a->kind == EV_REQUEST ? 3 : 2;
    for (int i = 0; i < part_count; i++) {
        if (a->lens[i] != b->lens[i]) {
            return 0;
        }
        if (a->lens[i] != 0 &&
            (a->parts[i] == NULL || b->parts[i] == NULL ||
             memcmp(a->parts[i], b->parts[i], a->lens[i]) != 0)) {
            return 0;
        }
    }
    return 1;
}

static int captures_equal(const struct capture *a, const struct capture *b)
{
    if (a->bad_body || b->bad_body || a->context_mismatch ||
        b->context_mismatch) {
        return 0;
    }
    if (a->body_len != b->body_len) {
        return 0;
    }
    if (a->body_len != 0 && (a->body == NULL || b->body == NULL ||
                             memcmp(a->body, b->body, a->body_len) != 0)) {
        return 0;
    }
    size_t ia = 0;
    size_t ib = 0;
    for (;;) {
        while (ia < a->count && a->events[ia].kind == EV_BODY) {
            ia++;
        }
        while (ib < b->count && b->events[ib].kind == EV_BODY) {
            ib++;
        }
        if (ia == a->count || ib == b->count) {
            return ia == a->count && ib == b->count;
        }
        if (!events_equal(&a->events[ia], &b->events[ib])) {
            return 0;
        }
        ia++;
        ib++;
    }
}

static void expect_part(const struct capture_event *event, int index,
                        const char *expected, size_t expected_len)
{
    REQUIRE(event->lens[index] == expected_len);
    if (expected_len != 0) {
        REQUIRE(expected != NULL);
        REQUIRE(event->parts[index] != NULL);
        REQUIRE(memcmp(event->parts[index], expected, expected_len) == 0);
    }
}

static void expect_request_event(const struct capture *cap, size_t index,
                                 const char *method, const char *target,
                                 const char *version)
{
    REQUIRE(index < cap->count);
    const struct capture_event *event = &cap->events[index];
    REQUIRE(event->kind == EV_REQUEST);
    expect_part(event, 0, method, strlen(method));
    expect_part(event, 1, target, strlen(target));
    expect_part(event, 2, version, strlen(version));
}

static void expect_slice_event(const struct capture *cap, size_t index,
                               enum event_kind kind, const char *name,
                               size_t name_len, const char *value,
                               size_t value_len)
{
    REQUIRE(index < cap->count);
    const struct capture_event *event = &cap->events[index];
    REQUIRE(event->kind == kind);
    expect_part(event, 0, name, name_len);
    expect_part(event, 1, value, value_len);
}

static void expect_error_run(const char *name, const struct oh_options *options,
                             const char *data, size_t len,
                             enum oh_status expected, uint64_t expected_offset)
{
    (void)name;
    struct capture cap;
    capture_init(&cap);
    struct oh_parser *parser = create_with_capture(options, &cap);
    enum oh_status status = oh_parser_feed(parser, data, len);
    if (status != expected) {
        fprintf(stderr, "unexpected feed status: %s\n", name);
    }
    REQUIRE(status == expected);
    struct oh_error error;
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

static void expect_ok_run(const char *name, const struct oh_options *options,
                          const char *data, size_t len, struct capture *out_cap)
{
    struct capture local;
    struct capture *cap = out_cap != NULL ? out_cap : &local;
    if (out_cap == NULL) {
        capture_init(cap);
    }
    struct oh_parser *parser = create_with_capture(options, cap);
    enum oh_status status = oh_parser_feed(parser, data, len);
    if (status != OH_OK) {
        fprintf(stderr, "unexpected feed error for %s: %d\n", name,
                (int)status);
    }
    REQUIRE(status == OH_OK);
    struct oh_error error;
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

static size_t index_of(const char *data, size_t len, const char *needle)
{
    size_t needle_len = strlen(needle);
    REQUIRE(needle_len > 0);
    REQUIRE(needle_len <= len);
    REQUIRE(data != NULL);
    for (size_t i = 0; i + needle_len <= len; i++) {
        if (memcmp(data + i, needle, needle_len) == 0) {
            return i;
        }
    }
    fprintf(stderr, "substring not found: %s\n", needle);
    abort();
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
    REQUIRE(strcmp(oh_status_string((enum oh_status)42), /* NOLINT */
                   "unknown status") == 0);
    REQUIRE(strcmp(oh_status_string((enum oh_status) - 99), /* NOLINT */
                   "unknown status") == 0);
}

static void test_valid_grammar(void)
{
    struct capture cap;
    capture_init(&cap);

    static const char minimal[] = "GET / HTTP/1.1\r\n\r\n";
    expect_ok_run("minimal", NULL, minimal, sizeof(minimal) - 1, &cap);
    REQUIRE(cap.count == 3);
    expect_request_event(&cap, 0, "GET", "/", "HTTP/1.1");
    REQUIRE(cap.events[1].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[1].number == 0 && cap.events[1].flag == 0);
    REQUIRE(cap.events[2].kind == EV_MESSAGE_COMPLETE);
    REQUIRE(cap.body_len == 0);
    capture_clear(&cap);

    static const char headers[] = "POST /a/b?x=1 HTTP/1.1\r\n"
                                  "Host: example.com\r\n"
                                  "X-Empty:\r\n"
                                  "X-OWS: \t  spaced value \t \r\n"
                                  "X-Mixed-Case: MiXeD\r\n"
                                  "X-Colons:::\r\n"
                                  "X-Only-OWS: \t  \r\n"
                                  "X-Obs: \x80\xff\xc3\xa9\r\n"
                                  "\r\n";
    expect_ok_run("headers", NULL, headers, sizeof(headers) - 1, &cap);
    REQUIRE(cap.count == 1 + 7 + 2);
    expect_request_event(&cap, 0, "POST", "/a/b?x=1", "HTTP/1.1");
    expect_slice_event(&cap, 1, EV_HEADER, "Host", 4, "example.com", 11);
    expect_slice_event(&cap, 2, EV_HEADER, "X-Empty", 7, "", 0);
    expect_slice_event(&cap, 3, EV_HEADER, "X-OWS", 5, "spaced value", 12);
    expect_slice_event(&cap, 4, EV_HEADER, "X-Mixed-Case", 12, "MiXeD", 5);
    expect_slice_event(&cap, 5, EV_HEADER, "X-Colons", 8, "::", 2);
    expect_slice_event(&cap, 6, EV_HEADER, "X-Only-OWS", 10, "", 0);
    expect_slice_event(&cap, 7, EV_HEADER, "X-Obs", 5, "\x80\xff\xc3\xa9", 4);
    REQUIRE(cap.events[8].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[9].kind == EV_MESSAGE_COMPLETE);
    capture_clear(&cap);

    char method[128];
    const char *tchars = "!#$%&'*+-.^_`|~0123456789"
                         "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    size_t tlen = strlen(tchars);
    REQUIRE(tlen + 1 <= sizeof(method));
    memcpy(method, tchars, tlen);
    method[tlen] = '\0';
    char target[128];
    size_t target_len = 0;
    for (unsigned c = 0x21; c <= 0x7e; c++) {
        target[target_len++] = (char)c;
    }
    target[target_len] = '\0';
    char line[512];
    int written =
        snprintf(line, sizeof(line), "%s %s HTTP/1.1\r\n\r\n", method, target);
    REQUIRE(written > 0 && (size_t)written < sizeof(line));
    expect_ok_run("tchar-variants", NULL, line, (size_t)written, &cap);
    REQUIRE(cap.count == 3);
    expect_request_event(&cap, 0, method, target, "HTTP/1.1");
    capture_clear(&cap);

    static const char zero_length[] =
        "POST /z HTTP/1.1\r\nContent-Length: 0\r\n\r\n";
    expect_ok_run("cl-zero", NULL, zero_length, sizeof(zero_length) - 1, &cap);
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
    expect_ok_run("pipelined", NULL, pipelined, sizeof(pipelined) - 1, &cap);
    REQUIRE(cap.body_len == 3);
    REQUIRE(body_starts_with(&cap, "abc", 3));
    size_t event_index = 0;
    expect_request_event(&cap, event_index++, "GET", "/1", "HTTP/1.1");
    expect_slice_event(&cap, event_index++, EV_HEADER, "Host", 4, "a", 1);
    REQUIRE(cap.events[event_index].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[event_index].number == 0 &&
            cap.events[event_index].flag == 0);
    event_index++;
    REQUIRE(cap.events[event_index++].kind == EV_MESSAGE_COMPLETE);
    expect_request_event(&cap, event_index++, "GET", "/2", "HTTP/1.1");
    expect_slice_event(&cap, event_index++, EV_HEADER, "Content-Length", 14,
                       "3", 1);
    REQUIRE(cap.events[event_index].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[event_index].number == 3 &&
            cap.events[event_index].flag == 0);
    event_index++;
    REQUIRE(cap.events[event_index].kind == EV_BODY);
    REQUIRE(cap.events[event_index].number == 3);
    event_index++;
    REQUIRE(cap.events[event_index++].kind == EV_MESSAGE_COMPLETE);
    expect_request_event(&cap, event_index++, "GET", "/3", "HTTP/1.1");
    REQUIRE(cap.events[event_index].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[event_index].number == 0 &&
            cap.events[event_index].flag == 0);
    event_index++;
    REQUIRE(cap.events[event_index++].kind == EV_MESSAGE_COMPLETE);
    REQUIRE(event_index == cap.count);
    capture_clear(&cap);

    static const char chunked_trailers[] = "POST /up HTTP/1.1\r\n"
                                           "Transfer-Encoding: ChUnKeD\r\n"
                                           "\r\n"
                                           "4\r\nWiki\r\n"
                                           "5\r\npedia\r\n"
                                           "0\r\n"
                                           "X-Trailer: yes\r\n"
                                           "X-Empty-Trailer:\r\n"
                                           "\r\n";
    expect_ok_run("chunked-trailers", NULL, chunked_trailers,
                  sizeof(chunked_trailers) - 1, &cap);
    REQUIRE(cap.body_len == 9);
    REQUIRE(body_starts_with(&cap, "Wikipedia", 9));
    event_index = 0;
    expect_request_event(&cap, event_index++, "POST", "/up", "HTTP/1.1");
    expect_slice_event(&cap, event_index++, EV_HEADER, "Transfer-Encoding", 17,
                       "ChUnKeD", 7);
    REQUIRE(cap.events[event_index].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[event_index].number == 0 &&
            cap.events[event_index].flag == 1);
    event_index++;
    int body_events = 0;
    while (event_index < cap.count && cap.events[event_index].kind == EV_BODY) {
        REQUIRE(cap.events[event_index].number > 0);
        body_events++;
        event_index++;
    }
    REQUIRE(body_events == 2);
    expect_slice_event(&cap, event_index++, EV_TRAILER, "X-Trailer", 9, "yes",
                       3);
    expect_slice_event(&cap, event_index++, EV_TRAILER, "X-Empty-Trailer", 15,
                       "", 0);
    REQUIRE(cap.events[event_index++].kind == EV_MESSAGE_COMPLETE);
    REQUIRE(event_index == cap.count);
    capture_clear(&cap);

    static const char chunked_final[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n";
    expect_ok_run("chunked-final", NULL, chunked_final,
                  sizeof(chunked_final) - 1, &cap);
    REQUIRE(cap.body_len == 0);
    REQUIRE(cap.count == 4);
    expect_request_event(&cap, 0, "POST", "/", "HTTP/1.1");
    REQUIRE(cap.events[2].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[2].flag == 1);
    REQUIRE(cap.events[3].kind == EV_MESSAGE_COMPLETE);
    capture_clear(&cap);

    static const char chunked_zeros[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0004\r\ntest\r\n000\r\n\r\n";
    expect_ok_run("chunked-leading-zeroes", NULL, chunked_zeros,
                  sizeof(chunked_zeros) - 1, &cap);
    REQUIRE(cap.body_len == 4);
    REQUIRE(body_starts_with(&cap, "test", 4));
    capture_clear(&cap);

    static const char split_body[] =
        "POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\n";
    struct oh_parser *parser = create_with_capture(NULL, &cap);
    REQUIRE(oh_parser_feed(parser, split_body, sizeof(split_body) - 1) ==
            OH_OK);
    REQUIRE(oh_parser_feed(parser, "he", 2) == OH_OK);
    REQUIRE(oh_parser_feed(parser, "llo", 3) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(cap.body_len == 5);
    REQUIRE(body_starts_with(&cap, "hello", 5));
    REQUIRE(cap.count == 6);
    REQUIRE(cap.events[3].kind == EV_BODY && cap.events[3].number == 2);
    REQUIRE(cap.events[4].kind == EV_BODY && cap.events[4].number == 3);
    REQUIRE(cap.events[5].kind == EV_MESSAGE_COMPLETE);
    oh_parser_destroy(parser);
    capture_clear(&cap);

    /* Optional callbacks may be NULL. */
    static const char optional[] =
        "POST / HTTP/1.1\r\nContent-Length: 2\r\nX-A: b\r\n\r\nhi";
    struct oh_callbacks optional_callbacks = { cap_on_request,
                                               NULL,
                                               cap_on_headers_complete,
                                               NULL,
                                               cap_on_message_complete,
                                               NULL,
                                               NULL };
    parser = NULL;
    struct oh_error create_error;
    REQUIRE(oh_parser_create(NULL, &optional_callbacks, &cap, &parser,
                             &create_error) == OH_OK);
    REQUIRE(oh_parser_feed(parser, optional, sizeof(optional) - 1) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(cap.count == 3);
    expect_request_event(&cap, 0, "POST", "/", "HTTP/1.1");
    REQUIRE(cap.events[1].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[1].number == 2 && cap.events[1].flag == 0);
    REQUIRE(cap.events[2].kind == EV_MESSAGE_COMPLETE);
    oh_parser_destroy(parser);
    capture_clear(&cap);

    /* Trailer callback is optional: trailers are validated and discarded. */
    static const char discarded_trailer[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "1\r\nx\r\n0\r\nX-T: y\r\n\r\n";
    struct oh_callbacks no_trailer = capture_callbacks();
    no_trailer.on_trailer = NULL;
    parser = NULL;
    REQUIRE(oh_parser_create(NULL, &no_trailer, &cap, &parser, &create_error) ==
            OH_OK);
    REQUIRE(oh_parser_feed(parser, discarded_trailer,
                           sizeof(discarded_trailer) - 1) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(cap.body_len == 1 && cap.body[0] == 'x');
    REQUIRE(cap.count == 5);
    REQUIRE(cap.events[0].kind == EV_REQUEST);
    REQUIRE(cap.events[1].kind == EV_HEADER);
    REQUIRE(cap.events[2].kind == EV_HEADERS_COMPLETE);
    REQUIRE(cap.events[3].kind == EV_BODY);
    REQUIRE(cap.events[4].kind == EV_MESSAGE_COMPLETE);
    oh_parser_destroy(parser);
    capture_destroy(&cap);
}

static void test_invalid_grammar(void)
{
    static const char *name;
    (void)name;

#define EXPECT_ERR(label, options, data, expected, offset) \
    expect_error_run(label, options, data, sizeof(data) - 1, expected, offset)

    EXPECT_ERR("leading-space", NULL, " GET / HTTP/1.1\r\n\r\n",
               OH_SYNTAX_ERROR, 0);
    EXPECT_ERR("empty-method", NULL, " / HTTP/1.1\r\n\r\n", OH_SYNTAX_ERROR, 0);
    EXPECT_ERR("bad-method-char", NULL, "GE(T / HTTP/1.1\r\n\r\n",
               OH_SYNTAX_ERROR, 2);
    EXPECT_ERR("double-space", NULL, "GET  / HTTP/1.1\r\n\r\n", OH_SYNTAX_ERROR,
               4);
    EXPECT_ERR("empty-target", NULL, "GET  HTTP/1.1\r\n\r\n", OH_SYNTAX_ERROR,
               4);
    EXPECT_ERR("bad-version", NULL, "GET / HTTP/1.0\r\n\r\n", OH_SYNTAX_ERROR,
               13);
    EXPECT_ERR("lower-version", NULL, "GET / http/1.1\r\n\r\n", OH_SYNTAX_ERROR,
               6);
    EXPECT_ERR("extra-space-after-version", NULL, "GET / HTTP/1.1 \r\n\r\n",
               OH_SYNTAX_ERROR, 14);
    EXPECT_ERR("missing-version", NULL, "GET / \r\n\r\n", OH_SYNTAX_ERROR, 6);
    EXPECT_ERR("lf-only", NULL, "GET / HTTP/1.1\n\n", OH_SYNTAX_ERROR, 14);
    EXPECT_ERR("bare-cr-request", NULL, "GET / HTTP/1.1\rX", OH_SYNTAX_ERROR,
               14);
    EXPECT_ERR("folded-space", NULL, "GET / HTTP/1.1\r\nX: a\r\n b\r\n\r\n",
               OH_SYNTAX_ERROR, 22);
    EXPECT_ERR("folded-tab", NULL, "GET / HTTP/1.1\r\nX: a\r\n\tb\r\n\r\n",
               OH_SYNTAX_ERROR, 22);
    EXPECT_ERR("bad-header-name", NULL, "GET / HTTP/1.1\r\nBad Name: x\r\n\r\n",
               OH_SYNTAX_ERROR, 19);
    EXPECT_ERR("empty-header-name", NULL, "GET / HTTP/1.1\r\n: x\r\n\r\n",
               OH_SYNTAX_ERROR, 16);
    EXPECT_ERR("missing-colon", NULL, "GET / HTTP/1.1\r\nNoColon\r\n\r\n",
               OH_SYNTAX_ERROR, 23);
    EXPECT_ERR("bare-cr-header", NULL, "GET / HTTP/1.1\r\nX: a\rY\r\n\r\n",
               OH_SYNTAX_ERROR, 20);
    EXPECT_ERR("bare-lf-header", NULL, "GET / HTTP/1.1\r\nX: a\n\r\n",
               OH_SYNTAX_ERROR, 20);

    static const char target_nul[] = "GET /\0x HTTP/1.1\r\n\r\n";
    expect_error_run("target-nul", NULL, target_nul, sizeof(target_nul) - 1,
                     OH_SYNTAX_ERROR, 5);
    static const char target_del[] = "GET /\x7fx HTTP/1.1\r\n\r\n";
    expect_error_run("target-del", NULL, target_del, sizeof(target_del) - 1,
                     OH_SYNTAX_ERROR, 5);
    static const char value_nul[] = "GET / HTTP/1.1\r\nX: a\0b\r\n\r\n";
    expect_error_run("value-nul", NULL, value_nul, sizeof(value_nul) - 1,
                     OH_SYNTAX_ERROR, 20);
    static const char value_del[] = "GET / HTTP/1.1\r\nX: a\x7f"
                                    "b\r\n\r\n";
    expect_error_run("value-del", NULL, value_del, sizeof(value_del) - 1,
                     OH_SYNTAX_ERROR, 20);
    static const char value_ctl[] = "GET / HTTP/1.1\r\nX: a\x01"
                                    "b\r\n\r\n";
    expect_error_run("value-ctl", NULL, value_ctl, sizeof(value_ctl) - 1,
                     OH_SYNTAX_ERROR, 20);

    static const char duplicate_cl[] = "POST / HTTP/1.1\r\n"
                                       "Content-Length: 1\r\n"
                                       "Content-Length: 1\r\n"
                                       "\r\n";
    EXPECT_ERR("duplicate-cl", NULL, duplicate_cl, OH_SYNTAX_ERROR, 36);

    static const char cl_empty[] = "POST / HTTP/1.1\r\nContent-Length:\r\n\r\n";
    EXPECT_ERR("cl-empty", NULL, cl_empty, OH_SYNTAX_ERROR, 32);
    static const char cl_sign[] =
        "POST / HTTP/1.1\r\nContent-Length: +5\r\n\r\n";
    EXPECT_ERR("cl-sign", NULL, cl_sign, OH_SYNTAX_ERROR, 33);
    static const char cl_space[] =
        "POST / HTTP/1.1\r\nContent-Length: 1 2\r\n\r\n";
    EXPECT_ERR("cl-space", NULL, cl_space, OH_SYNTAX_ERROR, 34);
    static const char cl_alpha[] =
        "POST / HTTP/1.1\r\nContent-Length: 12x\r\n\r\n";
    EXPECT_ERR("cl-alpha", NULL, cl_alpha, OH_SYNTAX_ERROR, 35);
    static const char cl_overflow[] =
        "POST / HTTP/1.1\r\nContent-Length: 18446744073709551616\r\n\r\n";
    EXPECT_ERR("cl-overflow", NULL, cl_overflow, OH_SYNTAX_ERROR, 52);

    static const char duplicate_te[] = "POST / HTTP/1.1\r\n"
                                       "Transfer-Encoding: chunked\r\n"
                                       "Transfer-Encoding: chunked\r\n"
                                       "\r\n";
    EXPECT_ERR("duplicate-te", NULL, duplicate_te, OH_SYNTAX_ERROR, 45);

    static const char te_gzip[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: gzip\r\n\r\n";
    EXPECT_ERR("te-gzip", NULL, te_gzip, OH_SYNTAX_ERROR, 36);
    static const char te_list[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked, gzip\r\n\r\n";
    EXPECT_ERR("te-list", NULL, te_list, OH_SYNTAX_ERROR, 43);
    static const char te_params[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked;q=1\r\n\r\n";
    EXPECT_ERR("te-params", NULL, te_params, OH_SYNTAX_ERROR, 43);
    static const char te_empty[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding:\r\n\r\n";
    EXPECT_ERR("te-empty", NULL, te_empty, OH_SYNTAX_ERROR, 35);

    static const char cl_then_te[] = "POST / HTTP/1.1\r\n"
                                     "Content-Length: 0\r\n"
                                     "Transfer-Encoding: chunked\r\n"
                                     "\r\n";
    EXPECT_ERR("cl-then-te", NULL, cl_then_te, OH_SYNTAX_ERROR, 36);
    static const char te_then_cl[] = "POST / HTTP/1.1\r\n"
                                     "Transfer-Encoding: chunked\r\n"
                                     "Content-Length: 0\r\n"
                                     "\r\n";
    EXPECT_ERR("te-then-cl", NULL, te_then_cl, OH_SYNTAX_ERROR, 45);

    static const char chunked_prefix[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    enum { CHUNK_BASE = 47 };
    REQUIRE(sizeof(chunked_prefix) - 1 == CHUNK_BASE);

    static const char chunk_ext[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "4;foo=bar\r\n";
    EXPECT_ERR("chunk-ext", NULL, chunk_ext, OH_SYNTAX_ERROR, 48);
    static const char chunk_bad_hex[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "g\r\n";
    EXPECT_ERR("chunk-bad-hex", NULL, chunk_bad_hex, OH_SYNTAX_ERROR, 47);
    static const char chunk_space[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "4 \r\n";
    EXPECT_ERR("chunk-space", NULL, chunk_space, OH_SYNTAX_ERROR, 48);
    static const char chunk_plus[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "+4\r\n";
    EXPECT_ERR("chunk-plus", NULL, chunk_plus, OH_SYNTAX_ERROR, 47);
    static const char chunk_overflow[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "10000000000000000\r\n";
    EXPECT_ERR("chunk-overflow", NULL, chunk_overflow, OH_SYNTAX_ERROR, 63);
    static const char chunk_empty_line[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n\r\n";
    EXPECT_ERR("chunk-empty-line", NULL, chunk_empty_line, OH_SYNTAX_ERROR, 47);
    static const char chunk_bare_lf[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "4\n";
    EXPECT_ERR("chunk-bare-lf", NULL, chunk_bare_lf, OH_SYNTAX_ERROR, 48);
    static const char chunk_missing_crlf[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "1\r\nAX";
    EXPECT_ERR("chunk-missing-crlf", NULL, chunk_missing_crlf, OH_SYNTAX_ERROR,
               51);
    static const char chunk_bare_cr[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "1\r\nA\rX";
    EXPECT_ERR("chunk-bare-cr", NULL, chunk_bare_cr, OH_SYNTAX_ERROR, 51);
    static const char chunk_bare_lf_data[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "1\r\nA\n";
    EXPECT_ERR("chunk-bare-lf-data", NULL, chunk_bare_lf_data, OH_SYNTAX_ERROR,
               51);

    static const char bad_trailer_name[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\nBad Name: x\r\n\r\n";
    EXPECT_ERR("bad-trailer-name", NULL, bad_trailer_name, OH_SYNTAX_ERROR, 53);
    static const char trailer_cl[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\nContent-Length: 1\r\n\r\n";
    EXPECT_ERR("trailer-cl", NULL, trailer_cl, OH_SYNTAX_ERROR, 50);
    static const char trailer_te[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\nTransfer-Encoding: chunked\r\n\r\n";
    EXPECT_ERR("trailer-te", NULL, trailer_te, OH_SYNTAX_ERROR, 50);
    static const char trailer_folded[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\n x: y\r\n\r\n";
    EXPECT_ERR("trailer-folded", NULL, trailer_folded, OH_SYNTAX_ERROR, 50);
    static const char trailer_missing_colon[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\nBadTrailer\r\n\r\n";
    EXPECT_ERR("trailer-missing-colon", NULL, trailer_missing_colon,
               OH_SYNTAX_ERROR, 60);

    static const char short_body[] =
        "POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\nabc";
    {
        struct capture cap;
        capture_init(&cap);
        struct oh_parser *parser = create_with_capture(NULL, &cap);
        REQUIRE(oh_parser_feed(parser, short_body, sizeof(short_body) - 1) ==
                OH_OK);
        REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
        struct oh_error error;
        REQUIRE(oh_parser_error(parser, &error) == OH_OK);
        REQUIRE(error.code == OH_OK);
        REQUIRE(error.offset == sizeof(short_body) - 1);
        REQUIRE(oh_parser_bytes_consumed(parser) == sizeof(short_body) - 1);
        REQUIRE(cap.count == 4);
        REQUIRE(cap.events[3].kind == EV_BODY);
        REQUIRE(cap.events[3].number == 3);
        REQUIRE(!cap.aborted);
        oh_parser_destroy(parser);
        capture_destroy(&cap);
    }

    static const char long_body[] =
        "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\nabcd";
    {
        struct capture cap;
        capture_init(&cap);
        struct oh_parser *parser = create_with_capture(NULL, &cap);
        REQUIRE(oh_parser_feed(parser, long_body, sizeof(long_body) - 1) ==
                OH_OK);
        REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
        REQUIRE(cap.body_len == 3);
        REQUIRE(body_starts_with(&cap, "abc", 3));
        REQUIRE(cap.count == 5);
        REQUIRE(cap.events[3].kind == EV_BODY);
        REQUIRE(cap.events[4].kind == EV_MESSAGE_COMPLETE);
        REQUIRE(oh_parser_bytes_consumed(parser) == sizeof(long_body) - 1);
        oh_parser_destroy(parser);
        capture_destroy(&cap);
    }

    static const char long_body_bad_next[] =
        "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc\x01";
    {
        struct oh_options options = { 0, 0, 0, 0, 0 };
        expect_error_run("long-body-bad-next", &options, long_body_bad_next,
                         sizeof(long_body_bad_next) - 1, OH_SYNTAX_ERROR,
                         sizeof(long_body_bad_next) - 2);
    }

    /* Errors on each line-ending path. */
    static const char header_after_lf[] = "GET / HTTP/1.1\n";
    EXPECT_ERR("request-lf", NULL, header_after_lf, OH_SYNTAX_ERROR, 14);
    static const char bad_method_ctl[] = "GE\x01T / HTTP/1.1\r\n\r\n";
    EXPECT_ERR("method-ctl", NULL, bad_method_ctl, OH_SYNTAX_ERROR, 2);
    static const char bad_trailer_value[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\nX-T: a\x01"
        "b\r\n\r\n";
    EXPECT_ERR("trailer-value", NULL, bad_trailer_value, OH_SYNTAX_ERROR, 56);
#undef EXPECT_ERR
}

static void test_limits_and_boundaries(void)
{

    /* Request line boundary and boundary+1 with configured limit. */
    {
        struct oh_options options = { 0, 0, 0, 0, 0 };
        options.max_request_line = 32;
        char line[64];
        /* Target length 19 gives a request line of 32 bytes. */
        static const char target19[] = "aaaaaaaaaaaaaaaaaaa";
        int written =
            snprintf(line, sizeof(line), "GET %s HTTP/1.1\r\n\r\n", target19);
        REQUIRE(written == 36);
        expect_ok_run("request-line-exact", &options, line, (size_t)written,
                      NULL);

        static const char target20[] = "aaaaaaaaaaaaaaaaaaaa";
        written =
            snprintf(line, sizeof(line), "GET %s HTTP/1.1\r\n\r\n", target20);
        REQUIRE(written == 37);
        expect_error_run("request-line-plus1", &options, line, (size_t)written,
                         OH_LIMIT_EXCEEDED, 32);
    }

    /* Default request line limit 8192 and boundary+1. */
    {
        enum { TARGET_LEN = 8192 - 13 };
        char *line = xmalloc((size_t)TARGET_LEN + 32);
        put_bytes(line, "GET ", 4);
        memset(line + 4, 'a', TARGET_LEN);
        put_bytes(line + 4 + TARGET_LEN, " HTTP/1.1\r\n\r\n", 13);
        size_t len = 4 + TARGET_LEN + 13;
        expect_ok_run("default-request-line-exact", NULL, line, len, NULL);

        char *longer = xmalloc((size_t)TARGET_LEN + 33);
        put_bytes(longer, "GET ", 4);
        memset(longer + 4, 'a', TARGET_LEN + 1);
        put_bytes(longer + 4 + TARGET_LEN + 1, " HTTP/1.1\r\n\r\n", 13);
        expect_error_run("default-request-line-plus1", NULL, longer, len + 1,
                         OH_LIMIT_EXCEEDED, 8192);
        free(line);
        free(longer);
    }

    /* Header line boundary and boundary+1. */
    {
        struct oh_options options = { 0, 0, 0, 0, 0 };
        options.max_header_line = 8;
        char data[128];
        int written =
            snprintf(data, sizeof(data), "GET / HTTP/1.1\r\nA: 12345\r\n\r\n");
        REQUIRE(written > 0);
        expect_ok_run("header-line-exact", &options, data, (size_t)written,
                      NULL);
        written =
            snprintf(data, sizeof(data), "GET / HTTP/1.1\r\nA: 123456\r\n\r\n");
        REQUIRE(written > 0);
        expect_error_run("header-line-plus1", &options, data, (size_t)written,
                         OH_LIMIT_EXCEEDED, 24);
    }

    /* Default header line limit 8192 and boundary+1. */
    {
        enum { VALUE_LEN = 8192 - 3 };
        size_t prefix_len = sizeof("GET / HTTP/1.1\r\nA: ") - 1;
        size_t total = prefix_len + VALUE_LEN + 4;
        char *data = xmalloc(total);
        put_bytes(data, "GET / HTTP/1.1\r\nA: ", prefix_len);
        memset(data + prefix_len, 'v', VALUE_LEN);
        put_bytes(data + prefix_len + VALUE_LEN, "\r\n\r\n", 4);
        expect_ok_run("default-header-line-exact", NULL, data, total, NULL);

        char *longer = xmalloc(total + 1);
        put_bytes(longer, "GET / HTTP/1.1\r\nA: ", prefix_len);
        memset(longer + prefix_len, 'v', VALUE_LEN + 1);
        put_bytes(longer + prefix_len + VALUE_LEN + 1, "\r\n\r\n", 4);
        expect_error_run("default-header-line-plus1", NULL, longer, total + 1,
                         OH_LIMIT_EXCEEDED, 16 + 8192);
        free(data);
        free(longer);
    }

    /* Header count boundary and boundary+1, including trailers. */
    {
        struct oh_options options = { 0, 0, 0, 0, 0 };
        options.max_header_count = 2;
        static const char two_headers[] =
            "GET / HTTP/1.1\r\nA: 1\r\nB: 2\r\n\r\n";
        expect_ok_run("header-count-exact", &options, two_headers,
                      sizeof(two_headers) - 1, NULL);
        static const char three_headers[] =
            "GET / HTTP/1.1\r\nA: 1\r\nB: 2\r\nC: 3\r\n\r\n";
        expect_error_run("header-count-plus1", &options, three_headers,
                         sizeof(three_headers) - 1, OH_LIMIT_EXCEEDED, 28);

        struct oh_options options3 = { 0, 0, 3, 0, 0 };
        static const char one_header_one_trailer[] =
            "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\nX-A: 1\r\n\r\n"
            "0\r\nX-T: 1\r\n\r\n";
        expect_ok_run("trailer-count-exact", &options3, one_header_one_trailer,
                      sizeof(one_header_one_trailer) - 1, NULL);

        static const char two_headers_one_trailer[] =
            "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\nX-A: 1\r\n"
            "X-B: 2\r\n\r\n0\r\nX-T: 1\r\n\r\n";
        size_t trailer_offset =
            index_of(two_headers_one_trailer,
                     sizeof(two_headers_one_trailer) - 1, "X-T");
        expect_error_run("trailer-count-plus1", &options3,
                         two_headers_one_trailer,
                         sizeof(two_headers_one_trailer) - 1, OH_LIMIT_EXCEEDED,
                         trailer_offset);

        /* Header count resets between pipelined messages. */
        static const char pipelined_two_each[] =
            "GET /1 HTTP/1.1\r\nA: 1\r\nB: 2\r\n\r\n"
            "GET /2 HTTP/1.1\r\nC: 3\r\nD: 4\r\n\r\n";
        expect_ok_run("pipelined-count-reset", &options, pipelined_two_each,
                      sizeof(pipelined_two_each) - 1, NULL);
    }

    /* Default header count 100 and boundary+1. */
    {
        enum { DEFAULT_COUNT = 100 };
        size_t line_len = sizeof("X: 1\r\n") - 1;
        size_t prefix_len = sizeof("GET / HTTP/1.1\r\n") - 1;
        /* 100 header lines then the terminating CRLF: 16 + 100 * 6 + 2 bytes.
         */
        size_t count100 = prefix_len + (size_t)DEFAULT_COUNT * line_len + 2;
        char *data = xmalloc(count100 + line_len);
        put_bytes(data, "GET / HTTP/1.1\r\n", prefix_len);
        for (int i = 0; i < DEFAULT_COUNT; i++) {
            put_bytes(data + prefix_len + (size_t)i * line_len, "X: 1\r\n",
                      line_len);
        }
        put_bytes(data + prefix_len + (size_t)DEFAULT_COUNT * line_len, "\r\n",
                  2);
        expect_ok_run("default-header-count-exact", NULL, data, count100, NULL);

        /* 101st header line starts at 16 + 100 * 6 = 616. */
        size_t total = count100 - 2 + line_len;
        put_bytes(data + count100 - 2, "X: 1\r\n", line_len);
        put_bytes(data + total - 2, "\r\n", 2);
        uint64_t expected = (uint64_t)prefix_len + 100 * line_len;
        REQUIRE(expected == 616);
        expect_error_run("default-header-count-plus1", NULL, data, total,
                         OH_LIMIT_EXCEEDED, expected);
        free(data);
    }

    /* Total header bytes boundary and boundary+1. */
    {
        struct oh_options options = { 0, 0, 0, 0, 0 };
        options.max_total_header_bytes = 18;
        static const char exact_total[] = "GET / HTTP/1.1\r\nA: b\r\n\r\n";
        expect_ok_run("total-bytes-exact", &options, exact_total,
                      sizeof(exact_total) - 1, NULL);
        static const char over_total[] = "GET / HTTP/1.1\r\nA: bc\r\n\r\n";
        expect_error_run("total-bytes-plus1", &options, over_total,
                         sizeof(over_total) - 1, OH_LIMIT_EXCEEDED, 20);

        /* Total header bytes include raw OWS in header lines. */
        struct oh_options raw_options = { 0, 0, 0, 0, 0 };
        raw_options.max_total_header_bytes = 18;
        static const char ows_over[] = "GET / HTTP/1.1\r\nX: a \r\n\r\n";
        expect_error_run("total-bytes-raw-ows", &raw_options, ows_over,
                         sizeof(ows_over) - 1, OH_LIMIT_EXCEEDED, 20);
        raw_options.max_total_header_bytes = 19;
        expect_ok_run("total-bytes-raw-ows-exact", &raw_options, ows_over,
                      sizeof(ows_over) - 1, NULL);

        /* Trailers count against total header bytes as well. */
        static const char trailer_total[] =
            "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
            "0\r\nT: 1\r\n\r\n";
        size_t trailer_start =
            index_of(trailer_total, sizeof(trailer_total) - 1, "T: 1");
        struct oh_options trailer_options = { 0, 0, 0, 0, 0 };
        /* Request line 15 + Transfer-Encoding header 26 = 41. */
        trailer_options.max_total_header_bytes = 41 + 4;
        expect_ok_run("trailer-total-exact", &trailer_options, trailer_total,
                      sizeof(trailer_total) - 1, NULL);
        trailer_options.max_total_header_bytes = 41 + 3;
        expect_error_run("trailer-total-plus1", &trailer_options, trailer_total,
                         sizeof(trailer_total) - 1, OH_LIMIT_EXCEEDED,
                         trailer_start + 3);
    }

    /* Default total header bytes limit 65536 and boundary+1. */
    {
        enum { LINE_LEN = 8192 };
        /* 7 lines of 8192 plus 8178 gives 57344 + 8178 = 65522. */
        size_t prefix_len = sizeof("GET / HTTP/1.1\r\n") - 1;
        size_t eighth = 65536 - 14 - 7 * LINE_LEN;
        REQUIRE(eighth == 8178);
        size_t total =
            prefix_len + 7 * (size_t)(LINE_LEN + 2) + (eighth + 2) + 2;
        char *data = xmalloc(total);
        size_t pos = 0;
        put_bytes(data + pos, "GET / HTTP/1.1\r\n", prefix_len);
        pos += prefix_len;
        for (int i = 0; i < 7; i++) {
            put_bytes(data + pos, "A: ", 3);
            memset(data + pos + 3, 'x', LINE_LEN - 3);
            pos += LINE_LEN;
            data[pos++] = '\r';
            data[pos++] = '\n';
        }
        put_bytes(data + pos, "B: ", 3);
        memset(data + pos + 3, 'y', eighth - 3);
        pos += eighth;
        data[pos++] = '\r';
        data[pos++] = '\n';
        data[pos++] = '\r';
        data[pos++] = '\n';
        REQUIRE(pos == total);
        expect_ok_run("default-total-bytes-exact", NULL, data, total, NULL);

        size_t over_total =
            prefix_len + 7 * (size_t)(LINE_LEN + 2) + (eighth + 1 + 2) + 2;
        char *over = xmalloc(over_total);
        pos = 0;
        put_bytes(over + pos, "GET / HTTP/1.1\r\n", prefix_len);
        pos += prefix_len;
        for (int i = 0; i < 7; i++) {
            put_bytes(over + pos, "A: ", 3);
            memset(over + pos + 3, 'x', LINE_LEN - 3);
            pos += LINE_LEN;
            over[pos++] = '\r';
            over[pos++] = '\n';
        }
        put_bytes(over + pos, "B: ", 3);
        memset(over + pos + 3, 'y', eighth + 1 - 3);
        pos += eighth + 1;
        over[pos++] = '\r';
        over[pos++] = '\n';
        over[pos++] = '\r';
        over[pos++] = '\n';
        REQUIRE(pos == over_total);
        uint64_t expected_offset =
            (uint64_t)prefix_len + 7 * (uint64_t)(LINE_LEN + 2) + eighth;
        expect_error_run("default-total-bytes-plus1", NULL, over, over_total,
                         OH_LIMIT_EXCEEDED, expected_offset);
        free(data);
        free(over);
    }

    /* Content-Length body limit boundary, boundary+1, and default. */
    {
        struct oh_options options = { 0, 0, 0, 0, 0 };
        options.max_body_bytes = 5;
        static const char body5[] =
            "POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\nabcde";
        expect_ok_run("body-limit-exact", &options, body5, sizeof(body5) - 1,
                      NULL);
        static const char body6[] =
            "POST / HTTP/1.1\r\nContent-Length: 6\r\n\r\n";
        expect_error_run("body-limit-plus1", &options, body6, sizeof(body6) - 1,
                         OH_LIMIT_EXCEEDED, 33);
        static const char zeros_body5[] =
            "POST / HTTP/1.1\r\nContent-Length: 00005\r\n\r\nabcde";
        expect_ok_run("body-limit-leading-zeroes", &options, zeros_body5,
                      sizeof(zeros_body5) - 1, NULL);
    }
    {
        static const char default_exact[] =
            "POST / HTTP/1.1\r\nContent-Length: 67108864\r\n\r\n";
        struct capture cap;
        capture_init(&cap);
        struct oh_parser *parser = create_with_capture(NULL, &cap);
        REQUIRE(oh_parser_feed(parser, default_exact,
                               sizeof(default_exact) - 1) == OH_OK);
        REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
        REQUIRE(oh_parser_bytes_consumed(parser) == sizeof(default_exact) - 1);
        oh_parser_destroy(parser);
        capture_destroy(&cap);

        static const char default_over[] =
            "POST / HTTP/1.1\r\nContent-Length: 67108865\r\n\r\n";
        expect_error_run("default-body-limit-plus1", NULL, default_over,
                         sizeof(default_over) - 1, OH_LIMIT_EXCEEDED, 33);
    }
    {
        struct oh_options options = { 0, 0, 0, 0, UINT64_MAX };
        static const char unlimited[] =
            "POST / HTTP/1.1\r\nContent-Length: 18446744073709551615\r\n\r\n";
        struct capture cap;
        capture_init(&cap);
        struct oh_parser *parser = create_with_capture(&options, &cap);
        REQUIRE(oh_parser_feed(parser, unlimited, sizeof(unlimited) - 1) ==
                OH_OK);
        REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
        oh_parser_destroy(parser);
        capture_destroy(&cap);

        static const char overflow[] =
            "POST / HTTP/1.1\r\nContent-Length: 18446744073709551616\r\n\r\n";
        expect_error_run("unlimited-cl-overflow", &options, overflow,
                         sizeof(overflow) - 1, OH_SYNTAX_ERROR, 52);
    }

    /* Chunked body limit: exact, boundary+1, multi-chunk and trailer count. */
    {
        struct oh_options options = { 0, 0, 0, 0, 0 };
        options.max_body_bytes = 5;
        static const char exact_chunk[] =
            "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
            "5\r\nhello\r\n0\r\n\r\n";
        expect_ok_run("chunk-body-limit-exact", &options, exact_chunk,
                      sizeof(exact_chunk) - 1, NULL);
        static const char over_chunk[] =
            "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
            "6\r\n";
        expect_error_run("chunk-body-limit-plus1", &options, over_chunk,
                         sizeof(over_chunk) - 1, OH_LIMIT_EXCEEDED, 47);
        static const char multi_exact[] =
            "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
            "2\r\nab\r\n3\r\ncde\r\n0\r\n\r\n";
        expect_ok_run("chunk-body-multi-exact", &options, multi_exact,
                      sizeof(multi_exact) - 1, NULL);

        static const char multi_over[] =
            "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
            "3\r\nabc\r\n3\r\n";
        struct capture cap;
        capture_init(&cap);
        struct oh_parser *parser = create_with_capture(&options, &cap);
        enum oh_status status =
            oh_parser_feed(parser, multi_over, sizeof(multi_over) - 1);
        REQUIRE(status == OH_LIMIT_EXCEEDED);
        struct oh_error error;
        REQUIRE(oh_parser_error(parser, &error) == OH_OK);
        REQUIRE(error.code == OH_LIMIT_EXCEEDED);
        REQUIRE(error.offset == 55);
        REQUIRE(oh_parser_bytes_consumed(parser) == 55);
        REQUIRE(cap.body_len == 3);
        REQUIRE(body_starts_with(&cap, "abc", 3));
        /* REQUEST, HEADER(Transfer-Encoding), HEADERS_COMPLETE, BODY. */
        REQUIRE(cap.count == 4);
        oh_parser_destroy(parser);
        capture_destroy(&cap);

        static const char unlimited_chunk[] =
            "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
            "FFFFFFFFFFFFFFFF\r\n";
        struct oh_options unlimited = { 0, 0, 0, 0, UINT64_MAX };
        capture_init(&cap);
        parser = create_with_capture(&unlimited, &cap);
        REQUIRE(oh_parser_feed(parser, unlimited_chunk,
                               sizeof(unlimited_chunk) - 1) == OH_OK);
        REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
        oh_parser_destroy(parser);
        capture_destroy(&cap);
    }

    /* All-zero options select defaults; NULL options behave identically. */
    {
        struct oh_options zero = { 0, 0, 0, 0, 0 };
        enum { TARGET_LEN = 8192 - 13 };
        char *line = xmalloc((size_t)TARGET_LEN + 32);
        put_bytes(line, "GET ", 4);
        memset(line + 4, 'a', TARGET_LEN);
        put_bytes(line + 4 + TARGET_LEN, " HTTP/1.1\r\n\r\n", 13);
        expect_ok_run("zero-options-defaults", &zero, line, 4 + TARGET_LEN + 13,
                      NULL);
        free(line);
    }
}

struct sweep_sample {
    const char *name;
    const char *data;
    size_t len;
    int has_options;
    struct oh_options options;
    enum oh_status expected_feed;
    enum oh_status expected_finish;
};

static void run_sweep_sample(const struct sweep_sample *sample)
{
    const struct oh_options *options =
        sample->has_options ? &sample->options : NULL;
    struct capture baseline;
    capture_init(&baseline);
    struct oh_parser *parser = create_with_capture(options, &baseline);
    enum oh_status feed_status =
        oh_parser_feed(parser, sample->data, sample->len);
    enum oh_status finish_status = oh_parser_finish(parser);
    struct oh_error error;
    REQUIRE(oh_parser_error(parser, &error) == OH_OK);
    uint64_t consumed = oh_parser_bytes_consumed(parser);

    if (feed_status != sample->expected_feed ||
        finish_status != sample->expected_finish) {
        fprintf(stderr, "sweep sample %s: feed %d finish %d\n", sample->name,
                (int)feed_status, (int)finish_status);
    }
    REQUIRE(feed_status == sample->expected_feed);
    REQUIRE(finish_status == sample->expected_finish);
    if (feed_status != OH_OK) {
        REQUIRE(error.code == feed_status);
        REQUIRE(error.offset == consumed);
        REQUIRE(oh_parser_finish(parser) == feed_status);
        REQUIRE(oh_parser_feed(parser, "x", 1) == feed_status);
    } else if (finish_status == OH_OK) {
        REQUIRE(error.code == OH_OK);
        REQUIRE(error.offset == consumed);
        REQUIRE(consumed == sample->len);
    } else {
        REQUIRE(finish_status == OH_INCOMPLETE);
        REQUIRE(error.code == OH_OK);
        REQUIRE(error.offset == consumed);
        REQUIRE(consumed <= sample->len);
    }
    oh_parser_destroy(parser);

    /* One byte at a time. */
    {
        struct capture split_cap;
        capture_init(&split_cap);
        parser = create_with_capture(options, &split_cap);
        feed_status = OH_OK;
        for (size_t i = 0; i < sample->len; i++) {
            feed_status = oh_parser_feed(parser, sample->data + i, 1);
            if (feed_status != OH_OK) {
                break;
            }
        }
        REQUIRE(feed_status == sample->expected_feed);
        finish_status = oh_parser_finish(parser);
        REQUIRE(finish_status == sample->expected_finish);
        REQUIRE(oh_parser_error(parser, &error) == OH_OK);
        REQUIRE(captures_equal(&baseline, &split_cap));
        if (sample->expected_feed != OH_OK) {
            REQUIRE(error.code == sample->expected_feed);
            REQUIRE(error.offset == consumed);
            REQUIRE(oh_parser_bytes_consumed(parser) == consumed);
        } else {
            REQUIRE(error.code == OH_OK);
            REQUIRE(error.offset == oh_parser_bytes_consumed(parser));
            REQUIRE(oh_parser_bytes_consumed(parser) == consumed);
        }
        oh_parser_destroy(parser);
        capture_destroy(&split_cap);
    }

    /* Every single split point in two chunks. */
    for (size_t split = 0; split <= sample->len; split++) {
        struct capture split_cap;
        capture_init(&split_cap);
        parser = create_with_capture(options, &split_cap);
        const void *first = split == 0 ? NULL : sample->data;
        feed_status = oh_parser_feed(parser, first, split);
        if (feed_status == OH_OK) {
            size_t rest = sample->len - split;
            const void *second = rest == 0 ? NULL : sample->data + split;
            feed_status = oh_parser_feed(parser, second, rest);
        }
        if (feed_status != sample->expected_feed) {
            fprintf(stderr, "split %zu failed for %s\n", split, sample->name);
        }
        REQUIRE(feed_status == sample->expected_feed);
        finish_status = oh_parser_finish(parser);
        REQUIRE(finish_status == sample->expected_finish);
        REQUIRE(oh_parser_error(parser, &error) == OH_OK);
        if (sample->expected_feed != OH_OK) {
            REQUIRE(error.code == sample->expected_feed);
            REQUIRE(error.offset == consumed);
            REQUIRE(oh_parser_bytes_consumed(parser) == consumed);
        } else {
            REQUIRE(error.code == OH_OK);
            REQUIRE(error.offset == oh_parser_bytes_consumed(parser));
            REQUIRE(oh_parser_bytes_consumed(parser) == consumed);
        }
        if (!captures_equal(&baseline, &split_cap)) {
            fprintf(stderr, "split %zu trace mismatch for %s\n", split,
                    sample->name);
        }
        REQUIRE(captures_equal(&baseline, &split_cap));
        oh_parser_destroy(parser);
        capture_destroy(&split_cap);
    }

    capture_destroy(&baseline);
}

static void test_split_boundary_sweep(void)
{
    static const char value_nul[] = "GET / HTTP/1.1\r\nX: a\0b\r\n\r\n";
    static const char value_del[] = "GET / HTTP/1.1\r\nX: a\x7f"
                                    "b\r\n\r\n";
    static const char cl_overflow[] =
        "POST / HTTP/1.1\r\nContent-Length: 18446744073709551616\r\n\r\n";

#define PLAIN(n, d, f, g)                               \
    {                                                   \
        n, d, sizeof(d) - 1, 0, { 0, 0, 0, 0, 0 }, f, g \
    }
    static const struct sweep_sample samples[] = {
        PLAIN("minimal", "GET / HTTP/1.1\r\n\r\n", OH_OK, OH_OK),
        PLAIN("headers",
              "POST /a HTTP/1.1\r\nHost: x\r\nX-OWS: \t v \t\r\nX-E:\r\n\r\n",
              OH_OK, OH_OK),
        PLAIN("obs-text", "GET / HTTP/1.1\r\nX: \x80\xff\r\n\r\n", OH_OK,
              OH_OK),
        PLAIN("cl-body", "POST / HTTP/1.1\r\nContent-Length: 4\r\n\r\nbody",
              OH_OK, OH_OK),
        PLAIN("cl-zero", "POST / HTTP/1.1\r\nContent-Length: 0\r\n\r\n", OH_OK,
              OH_OK),
        PLAIN("chunked-trailers",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
              "2\r\nab\r\n1\r\nc\r\n0\r\nX-T: y\r\n\r\n",
              OH_OK, OH_OK),
        PLAIN("chunked-final",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
              OH_OK, OH_OK),
        PLAIN("chunked-zeros",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
              "0002\r\nhi\r\n000\r\n\r\n",
              OH_OK, OH_OK),
        PLAIN("pipelined",
              "GET /1 HTTP/1.1\r\nHost: a\r\n\r\n"
              "GET /2 HTTP/1.1\r\nContent-Length: 2\r\n\r\nok",
              OH_OK, OH_OK),
        PLAIN("leading-space", " GET / HTTP/1.1\r\n\r\n", OH_SYNTAX_ERROR,
              OH_SYNTAX_ERROR),
        PLAIN("bad-version", "GET / HTTP/1.0\r\n\r\n", OH_SYNTAX_ERROR,
              OH_SYNTAX_ERROR),
        PLAIN("lf-only", "GET / HTTP/1.1\n\n", OH_SYNTAX_ERROR,
              OH_SYNTAX_ERROR),
        PLAIN("bare-cr", "GET / HTTP/1.1\rX", OH_SYNTAX_ERROR, OH_SYNTAX_ERROR),
        PLAIN("folded", "GET / HTTP/1.1\r\nX: a\r\n b\r\n\r\n", OH_SYNTAX_ERROR,
              OH_SYNTAX_ERROR),
        { "value-nul",
          value_nul,
          sizeof(value_nul) - 1,
          0,
          { 0, 0, 0, 0, 0 },
          OH_SYNTAX_ERROR,
          OH_SYNTAX_ERROR },
        { "value-del",
          value_del,
          sizeof(value_del) - 1,
          0,
          { 0, 0, 0, 0, 0 },
          OH_SYNTAX_ERROR,
          OH_SYNTAX_ERROR },
        PLAIN("missing-colon", "GET / HTTP/1.1\r\nNoColon\r\n\r\n",
              OH_SYNTAX_ERROR, OH_SYNTAX_ERROR),
        PLAIN("duplicate-cl",
              "POST / HTTP/1.1\r\nContent-Length: 1\r\n"
              "Content-Length: 1\r\n\r\n",
              OH_SYNTAX_ERROR, OH_SYNTAX_ERROR),
        PLAIN("duplicate-te",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n"
              "Transfer-Encoding: chunked\r\n\r\n",
              OH_SYNTAX_ERROR, OH_SYNTAX_ERROR),
        PLAIN("te-list",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked, gzip\r\n\r\n",
              OH_SYNTAX_ERROR, OH_SYNTAX_ERROR),
        PLAIN("cl-te-conflict",
              "POST / HTTP/1.1\r\nContent-Length: 0\r\n"
              "Transfer-Encoding: chunked\r\n\r\n",
              OH_SYNTAX_ERROR, OH_SYNTAX_ERROR),
        { "cl-overflow",
          cl_overflow,
          sizeof(cl_overflow) - 1,
          0,
          { 0, 0, 0, 0, 0 },
          OH_SYNTAX_ERROR,
          OH_SYNTAX_ERROR },
        PLAIN("chunk-ext",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n4;x\r\n",
              OH_SYNTAX_ERROR, OH_SYNTAX_ERROR),
        PLAIN("chunk-bad-hex",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\nz\r\n",
              OH_SYNTAX_ERROR, OH_SYNTAX_ERROR),
        PLAIN("chunk-overflow",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
              "10000000000000000\r\n",
              OH_SYNTAX_ERROR, OH_SYNTAX_ERROR),
        PLAIN("chunk-missing-crlf",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nAX",
              OH_SYNTAX_ERROR, OH_SYNTAX_ERROR),
        PLAIN("trailer-cl",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
              "0\r\nContent-Length: 1\r\n\r\n",
              OH_SYNTAX_ERROR, OH_SYNTAX_ERROR),
        PLAIN("trailer-bad-name",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
              "0\r\nBad Name: x\r\n\r\n",
              OH_SYNTAX_ERROR, OH_SYNTAX_ERROR),
        PLAIN("partial-request", "GET / HTTP/1.1\r", OH_OK, OH_INCOMPLETE),
        PLAIN("partial-header", "GET / HTTP/1.1\r\nHost: a", OH_OK,
              OH_INCOMPLETE),
        PLAIN("partial-fixed-body",
              "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\nab", OH_OK,
              OH_INCOMPLETE),
        PLAIN("partial-chunk-size",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n3", OH_OK,
              OH_INCOMPLETE),
        PLAIN("partial-chunk-data",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nab",
              OH_OK, OH_INCOMPLETE),
        PLAIN("partial-chunk-crlf",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r",
              OH_OK, OH_INCOMPLETE),
        PLAIN("partial-trailers",
              "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
              "0\r\nX-T: y\r\n",
              OH_OK, OH_INCOMPLETE),
        { "line-limit",
          "GET /aaaaaaaaaaaaaaaaaaaaaaaa HTTP/1.1\r\n\r\n",
          sizeof("GET /aaaaaaaaaaaaaaaaaaaaaaaa HTTP/1.1\r\n\r\n") - 1,
          1,
          { 30, 0, 0, 0, 0 },
          OH_LIMIT_EXCEEDED,
          OH_LIMIT_EXCEEDED },
        { "count-limit",
          "GET / HTTP/1.1\r\nA: 1\r\nB: 2\r\n\r\n",
          sizeof("GET / HTTP/1.1\r\nA: 1\r\nB: 2\r\n\r\n") - 1,
          1,
          { 0, 0, 1, 0, 0 },
          OH_LIMIT_EXCEEDED,
          OH_LIMIT_EXCEEDED },
        { "body-limit",
          "POST / HTTP/1.1\r\nContent-Length: 4\r\n\r\n",
          sizeof("POST / HTTP/1.1\r\nContent-Length: 4\r\n\r\n") - 1,
          1,
          { 0, 0, 0, 0, 3 },
          OH_LIMIT_EXCEEDED,
          OH_LIMIT_EXCEEDED },
        { "total-limit",
          "GET / HTTP/1.1\r\nA: 1234567890\r\n\r\n",
          sizeof("GET / HTTP/1.1\r\nA: 1234567890\r\n\r\n") - 1,
          1,
          { 0, 0, 0, 24, 0 },
          OH_LIMIT_EXCEEDED,
          OH_LIMIT_EXCEEDED },
        { "unlimited-chunk-overflow",
          "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
          "10000000000000000\r\n",
          sizeof("POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
                 "10000000000000000\r\n") -
              1,
          1,
          { 0, 0, 0, 0, UINT64_MAX },
          OH_SYNTAX_ERROR,
          OH_SYNTAX_ERROR },
        /* A second chunk of UINT64_MAX after a non-zero total must fail at
         * the chunk-size line, not wrap the running total. */
        { "chunk-total-wrap",
          "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
          "1\r\nx\r\nFFFFFFFFFFFFFFFF\r\n",
          sizeof("POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
                 "1\r\nx\r\nFFFFFFFFFFFFFFFF\r\n") -
              1,
          1,
          { 0, 0, 0, 0, UINT64_MAX },
          OH_LIMIT_EXCEEDED,
          OH_LIMIT_EXCEEDED },
    };
#undef PLAIN

    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
        run_sweep_sample(&samples[i]);
    }
}

static void test_callbacks_and_abort(void)
{
    static const char request[] =
        "POST /x HTTP/1.1\r\nHost: a\r\nContent-Length: 3\r\n\r\nabc";
    static const char pipelined[] =
        "POST /x HTTP/1.1\r\nHost: a\r\nContent-Length: 3\r\n\r\nabc"
        "GET /2 HTTP/1.1\r\n\r\n";
    size_t request_len = sizeof(request) - 1;
    size_t pipelined_len = sizeof(pipelined) - 1;

    for (int abort_at = 1; abort_at <= 6; abort_at++) {
        struct capture cap;
        capture_init(&cap);
        cap.abort_at = abort_at;
        cap.abort_status = (abort_at % 2 == 0) ? OH_SYNTAX_ERROR : OH_ABORTED;
        struct oh_parser *parser = create_with_capture(NULL, &cap);
        enum oh_status status =
            oh_parser_feed(parser, pipelined, pipelined_len);
        REQUIRE(cap.aborted);
        REQUIRE(status == OH_ABORTED);
        struct oh_error error;
        REQUIRE(oh_parser_error(parser, &error) == OH_OK);
        REQUIRE(error.code == OH_ABORTED);
        uint64_t consumed = oh_parser_bytes_consumed(parser);
        REQUIRE(error.offset == consumed);
        REQUIRE(consumed <= request_len);
        REQUIRE(consumed > 0);
        REQUIRE(oh_parser_feed(parser, "Z", 1) == OH_ABORTED);
        REQUIRE(oh_parser_finish(parser) == OH_ABORTED);
        REQUIRE(oh_parser_error(parser, &error) == OH_OK);
        REQUIRE(error.code == OH_ABORTED && error.offset == consumed);
        REQUIRE(oh_parser_bytes_consumed(parser) == consumed);

        oh_parser_reset(parser);
        REQUIRE(oh_parser_error(parser, &error) == OH_OK);
        REQUIRE(error.code == OH_OK && error.offset == 0);
        REQUIRE(oh_parser_bytes_consumed(parser) == 0);
        REQUIRE(oh_parser_finish(parser) == OH_OK);

        cap.abort_at = 0;
        cap.abort_status = OH_ABORTED;
        capture_clear(&cap);
        REQUIRE(oh_parser_feed(parser, request, request_len) == OH_OK);
        REQUIRE(oh_parser_finish(parser) == OH_OK);
        REQUIRE(cap.count == 6);
        REQUIRE(cap.body_len == 3);
        oh_parser_destroy(parser);
        capture_destroy(&cap);
    }

    /* Abort at each chunked callback, including trailers. */
    static const char chunked[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "1\r\na\r\n0\r\nX-T: v\r\n\r\n";
    struct capture full;
    capture_init(&full);
    struct oh_parser *parser = create_with_capture(NULL, &full);
    REQUIRE(oh_parser_feed(parser, chunked, sizeof(chunked) - 1) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    int total_calls = full.calls;
    /* request, header, headers-complete, body, trailer, message-complete. */
    REQUIRE(total_calls == 6);
    REQUIRE(full.events[0].kind == EV_REQUEST);
    REQUIRE(full.events[1].kind == EV_HEADER);
    REQUIRE(full.events[2].kind == EV_HEADERS_COMPLETE);
    REQUIRE(full.events[3].kind == EV_BODY);
    REQUIRE(full.events[4].kind == EV_TRAILER);
    REQUIRE(full.events[5].kind == EV_MESSAGE_COMPLETE);
    REQUIRE(full.count == 6);
    oh_parser_destroy(parser);
    capture_destroy(&full);

    for (int abort_at = 1; abort_at <= total_calls; abort_at++) {
        struct capture cap;
        capture_init(&cap);
        cap.abort_at = abort_at;
        parser = create_with_capture(NULL, &cap);
        enum oh_status status =
            oh_parser_feed(parser, chunked, sizeof(chunked) - 1);
        REQUIRE(cap.aborted);
        REQUIRE(status == OH_ABORTED);
        struct oh_error error;
        REQUIRE(oh_parser_error(parser, &error) == OH_OK);
        REQUIRE(error.code == OH_ABORTED);
        REQUIRE(error.offset == oh_parser_bytes_consumed(parser));
        REQUIRE(oh_parser_finish(parser) == OH_ABORTED);
        oh_parser_reset(parser);
        REQUIRE(oh_parser_finish(parser) == OH_OK);
        oh_parser_destroy(parser);
        capture_destroy(&cap);
    }

    /* Abort stops before later pipelined bytes are consumed. */
    struct capture cap;
    capture_init(&cap);
    cap.abort_at = 2;
    parser = create_with_capture(NULL, &cap);
    REQUIRE(oh_parser_feed(parser, pipelined, pipelined_len) == OH_ABORTED);
    struct oh_error error;
    REQUIRE(oh_parser_error(parser, &error) == OH_OK);
    /* The header callback runs after "Host: a\r\n" (9 bytes) is consumed, and
     * the request line ("POST /x HTTP/1.1\r\n", 18 bytes) came before it. */
    size_t header_end =
        index_of(pipelined, pipelined_len, "Host: a") + strlen("Host: a\r\n");
    REQUIRE(header_end == 27);
    REQUIRE(error.code == OH_ABORTED);
    REQUIRE(error.offset == header_end);
    REQUIRE(cap.count == 2);
    REQUIRE(cap.events[0].kind == EV_REQUEST);
    REQUIRE(cap.events[1].kind == EV_HEADER);
    oh_parser_destroy(parser);
    capture_destroy(&cap);
}

static void test_finish_and_partial(void)
{
    static const char request_line[] = "GET / HTTP/1.1\r\n";
    static const char headers[] = "GET / HTTP/1.1\r\nHost: a\r\n";
    static const char fixed_prefix[] =
        "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\nab";
    static const char chunk_prefix[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    enum { CHUNK_BASE = 47 };

    struct capture cap;
    capture_init(&cap);
    struct oh_parser *parser = create_with_capture(NULL, &cap);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(oh_parser_bytes_consumed(parser) == 0);

    REQUIRE(oh_parser_feed(parser, "GET / HTTP/1.1\r", 15) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
    struct oh_error error;
    REQUIRE(oh_parser_error(parser, &error) == OH_OK);
    /* All 15 bytes are accepted incrementally, including the pending CR. */
    REQUIRE(error.code == OH_OK && error.offset == 15);
    REQUIRE(oh_parser_bytes_consumed(parser) == 15);
    REQUIRE(oh_parser_feed(parser, "\n\r\n", 3) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(oh_parser_bytes_consumed(parser) == 18);
    oh_parser_reset(parser);
    capture_clear(&cap);

    REQUIRE(oh_parser_feed(parser, request_line, sizeof(request_line) - 1) ==
            OH_OK);
    REQUIRE(oh_parser_feed(parser, "Host: a", 7) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
    REQUIRE(oh_parser_feed(parser, "\r\n\r\n", 4) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(cap.count == 4);
    oh_parser_reset(parser);
    capture_clear(&cap);

    REQUIRE(oh_parser_feed(parser, fixed_prefix, sizeof(fixed_prefix) - 1) ==
            OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
    REQUIRE(cap.body_len == 2);
    REQUIRE(oh_parser_feed(parser, "c", 1) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(cap.body_len == 3 && body_starts_with(&cap, "abc", 3));
    oh_parser_reset(parser);
    capture_clear(&cap);

    REQUIRE(oh_parser_feed(parser, chunk_prefix, CHUNK_BASE) == OH_OK);
    REQUIRE(oh_parser_feed(parser, "3", 1) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
    REQUIRE(oh_parser_feed(parser, "\r\nab", 4) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
    REQUIRE(oh_parser_feed(parser, "c\r", 2) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
    REQUIRE(oh_parser_feed(parser, "\n0\r\n", 4) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
    REQUIRE(oh_parser_feed(parser, "\r\n", 2) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(cap.body_len == 3 && body_starts_with(&cap, "abc", 3));
    oh_parser_reset(parser);
    capture_clear(&cap);

    REQUIRE(oh_parser_feed(parser, chunk_prefix, CHUNK_BASE) == OH_OK);
    /* "0\r\nX-T: y\r\n" is 11 bytes: 3 for the chunk line and 8 for the
     * trailer line. */
    REQUIRE(oh_parser_feed(parser, "0\r\nX-T: y\r\n", 11) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_INCOMPLETE);
    REQUIRE(oh_parser_feed(parser, "\r\n", 2) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    /* REQUEST, HEADER, HEADERS_COMPLETE, TRAILER, MESSAGE_COMPLETE. */
    REQUIRE(cap.count == 5);
    REQUIRE(cap.events[3].kind == EV_TRAILER);
    REQUIRE(cap.events[4].kind == EV_MESSAGE_COMPLETE);
    oh_parser_reset(parser);
    capture_clear(&cap);

    REQUIRE(oh_parser_feed(parser, headers, sizeof(headers) - 1) == OH_OK);
    REQUIRE(oh_parser_feed(parser, "\r\n", 2) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    oh_parser_destroy(parser);
    capture_destroy(&cap);

    /* Finish after failure returns the stored error without changing it. */
    capture_init(&cap);
    parser = create_with_capture(NULL, &cap);
    REQUIRE(oh_parser_feed(parser, "GET / HTTP/1.0\r\n\r\n", 18) ==
            OH_SYNTAX_ERROR);
    REQUIRE(oh_parser_finish(parser) == OH_SYNTAX_ERROR);
    REQUIRE(oh_parser_finish(parser) == OH_SYNTAX_ERROR);
    oh_parser_destroy(parser);
    capture_destroy(&cap);
}

static void test_null_arguments_and_lifecycle(void)
{
    struct capture cap;
    capture_init(&cap);
    struct oh_callbacks callbacks = capture_callbacks();
    struct oh_options options = { 0, 0, 0, 0, 0 };
    options.max_request_line = 40;
    struct oh_parser *parser = NULL;
    struct oh_error error;

    REQUIRE(oh_parser_create(NULL, &callbacks, &cap, NULL, &error) ==
            OH_INVALID_ARGUMENT);
    REQUIRE(error.code == OH_INVALID_ARGUMENT && error.offset == 0);
    REQUIRE(oh_parser_create(NULL, NULL, &cap, &parser, &error) ==
            OH_INVALID_ARGUMENT);
    REQUIRE(parser == NULL);
    REQUIRE(error.code == OH_INVALID_ARGUMENT && error.offset == 0);
    struct oh_callbacks missing = callbacks;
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
    struct oh_callbacks bad_callbacks = callbacks;
    bad_callbacks.on_request = NULL;
    REQUIRE(oh_parser_create(&options, &bad_callbacks, &cap, &parser, &error) ==
            OH_INVALID_ARGUMENT);
    REQUIRE(parser == NULL);
    REQUIRE(oh_parser_create(NULL, &callbacks, &cap, &parser, &error) == OH_OK);
    REQUIRE(parser != NULL);
    oh_parser_destroy(parser);
    capture_clear(&cap);

    struct oh_callbacks good = capture_callbacks();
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
    struct capture cap_a;
    struct capture cap_b;
    capture_init(&cap_a);
    capture_init(&cap_b);
    struct oh_callbacks ctx_cb = capture_callbacks();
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

static void test_allocation_failures(void)
{
    struct capture cap;
    capture_init(&cap);
    struct oh_callbacks callbacks = capture_callbacks();
    struct oh_parser *parser = (struct oh_parser *)&cap;
    struct oh_error error;
    error.code = OH_OK;
    error.offset = 99;

    oh_test_fail_allocation_after(0);
    REQUIRE(oh_parser_create(NULL, &callbacks, &cap, &parser, &error) ==
            OH_OUT_OF_MEMORY);
    REQUIRE(parser == NULL);
    REQUIRE(error.code == OH_OUT_OF_MEMORY && error.offset == 0);

    error.code = OH_OK;
    error.offset = 99;
    oh_test_fail_allocation_after(1);
    REQUIRE(oh_parser_create(NULL, &callbacks, &cap, &parser, &error) ==
            OH_OUT_OF_MEMORY);
    REQUIRE(parser == NULL);
    REQUIRE(error.code == OH_OUT_OF_MEMORY && error.offset == 0);

    /* OOM with out_error NULL still fails cleanly. */
    oh_test_fail_allocation_after(0);
    REQUIRE(oh_parser_create(NULL, &callbacks, &cap, &parser, NULL) ==
            OH_OUT_OF_MEMORY);
    REQUIRE(parser == NULL);

    oh_test_allow_all_allocations();
    REQUIRE(oh_parser_create(NULL, &callbacks, &cap, &parser, &error) == OH_OK);
    REQUIRE(parser != NULL);
    REQUIRE(error.code == OH_OK && error.offset == 0);

    /* Feed, getters, finish, reset, and destroy do not allocate. */
    oh_test_fail_allocation_after(0);
    static const char minimal[] = "GET / HTTP/1.1\r\n\r\n";
    REQUIRE(oh_parser_feed(parser, minimal, sizeof(minimal) - 1) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(oh_parser_error(parser, &error) == OH_OK);
    REQUIRE(error.code == OH_OK && error.offset == sizeof(minimal) - 1);
    REQUIRE(oh_parser_bytes_consumed(parser) == sizeof(minimal) - 1);
    oh_parser_reset(parser);
    REQUIRE(oh_parser_feed(parser, minimal, sizeof(minimal) - 1) == OH_OK);
    oh_parser_destroy(parser);
    oh_test_allow_all_allocations();
    capture_destroy(&cap);

    /* Invalid arguments do not allocate either. */
    oh_test_fail_allocation_after(0);
    REQUIRE(oh_parser_create(NULL, NULL, &cap, &parser, &error) ==
            OH_INVALID_ARGUMENT);
    oh_test_allow_all_allocations();
}

struct probe {
    int headers;
    int messages;
    int name_ok;
    int value_ok;
    uint64_t content_length;
    int chunked;
    size_t body;
};

static enum oh_status probe_body(void *context, const char *data, size_t len)
{
    struct probe *p = context;
    (void)data;
    p->body += len;
    return OH_OK;
}

static enum oh_status probe_request(void *context, const char *method,
                                    size_t method_len, const char *target,
                                    size_t target_len, const char *version,
                                    size_t version_len)
{
    (void)context;
    (void)method;
    (void)method_len;
    (void)target;
    (void)target_len;
    (void)version;
    (void)version_len;
    return OH_OK;
}

static enum oh_status probe_header(void *context, const char *name,
                                   size_t name_len, const char *value,
                                   size_t value_len)
{
    struct probe *p = context;
    p->headers++;
    if (name_len == 14 && name != NULL &&
        memcmp(name, "Content-Lengtx", 14) == 0) {
        p->name_ok = 1;
    }
    if (value_len == 1 && value[0] == '5') {
        p->value_ok = 1;
    }
    return OH_OK;
}

static enum oh_status
probe_headers_complete(void *context, uint64_t content_length, int chunked)
{
    struct probe *p = context;
    p->content_length = content_length;
    p->chunked = chunked;
    return OH_OK;
}

static enum oh_status probe_message_complete(void *context)
{
    struct probe *p = context;
    p->messages++;
    return OH_OK;
}

/* Reachable error and callback paths that the grammar tests do not reach. */
static void test_reachable_error_paths(void)
{
    /*
     * Same length as "content-length" (14 bytes) but different bytes. The
     * header is ordinary, so it is delivered and no body is framed.
     */
    static const char near_miss[] =
        "GET / HTTP/1.1\r\nContent-Lengtx: 5\r\n\r\n";
    struct probe p;
    memset(&p, 0, sizeof(p));
    struct oh_callbacks callbacks;
    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.on_request = probe_request;
    callbacks.on_header = probe_header;
    callbacks.on_headers_complete = probe_headers_complete;
    callbacks.on_message_complete = probe_message_complete;
    callbacks.context = &p;
    struct oh_parser *parser = NULL;
    REQUIRE(oh_parser_create(NULL, &callbacks, NULL, &parser, NULL) == OH_OK);
    REQUIRE(oh_parser_feed(parser, near_miss, sizeof(near_miss) - 1) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(p.headers == 1 && p.name_ok && p.value_ok);
    REQUIRE(p.content_length == 0 && p.chunked == 0);
    REQUIRE(p.messages == 1);
    oh_parser_destroy(parser);

    /*
     * "POST / HTTP/1.1" is 15 bytes plus CRLF, so the header line starts at 17.
     * "Transfer-Encoding: chunk" is 17 + 2 + 5 = 24 bytes, so its CR is at
     * offset 17 + 24 = 41. "chunk" is a proper prefix of "chunked".
     */
    static const char te_prefix[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunk\r\n\r\n";
    expect_error_run("te-prefix", NULL, te_prefix, sizeof(te_prefix) - 1,
                     OH_SYNTAX_ERROR, 41);

    /*
     * Lowercase hex digits in a chunk size. "a" is 10, so the chunk carries the
     * ten bytes 0123456789 before its CRLF.
     */
    static const char lower_hex[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "a\r\n0123456789\r\n0\r\n\r\n";
    struct probe q;
    memset(&q, 0, sizeof(q));
    callbacks.context = &q;
    callbacks.on_body = probe_body;
    parser = NULL;
    REQUIRE(oh_parser_create(NULL, &callbacks, NULL, &parser, NULL) == OH_OK);
    REQUIRE(oh_parser_feed(parser, lower_hex, sizeof(lower_hex) - 1) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(q.chunked == 1 && q.body == 10 && q.messages == 1);
    oh_parser_destroy(parser);

    /*
     * "GET / HTTP/1.1" is 14 bytes, then CRLF (16) and the empty line's CRLF
     * (18). The message completes with no body, and the callback aborts there.
     */
    static const char no_body[] = "GET / HTTP/1.1\r\n\r\n";
    struct capture cap;
    capture_init(&cap);
    cap.abort_at =
        3; /* request (1), headers complete (2), message complete (3) */
    struct oh_parser *aborting = create_with_capture(NULL, &cap);
    REQUIRE(oh_parser_feed(aborting, no_body, sizeof(no_body) - 1) ==
            OH_ABORTED);
    REQUIRE(cap.aborted);
    REQUIRE(cap.calls == 3);
    struct oh_error error;
    REQUIRE(oh_parser_error(aborting, &error) == OH_OK);
    REQUIRE(error.code == OH_ABORTED && error.offset == 18);
    REQUIRE(oh_parser_bytes_consumed(aborting) == 18);
    oh_parser_destroy(aborting);
    capture_destroy(&cap);
}

/*
 * An empty chunk-size line after a complete chunk must not end the body. Its
 * CR is at offset 53: the header block is 47 bytes, "1\r\nA\r\n" is 6 bytes, so
 * the empty line starts at 53. The check runs at every split and byte by byte.
 */
static void test_empty_chunk_line_after_chunk(void)
{
    static const char data[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "1\r\nA\r\n\r\n\r\n";
    const size_t len = sizeof(data) - 1;
    const uint64_t offset = 53;

    expect_error_run("empty-chunk-line-after-chunk", NULL, data, len,
                     OH_SYNTAX_ERROR, offset);

    for (size_t split = 0; split <= len; split++) {
        struct capture cap;
        capture_init(&cap);
        struct oh_parser *parser = create_with_capture(NULL, &cap);
        enum oh_status status = oh_parser_feed(parser, data, split);
        if (status == OH_OK) {
            status = oh_parser_feed(parser, data + split, len - split);
        }
        REQUIRE(status == OH_SYNTAX_ERROR);
        REQUIRE(oh_parser_finish(parser) == OH_SYNTAX_ERROR);
        struct oh_error error;
        REQUIRE(oh_parser_error(parser, &error) == OH_OK);
        REQUIRE(error.code == OH_SYNTAX_ERROR && error.offset == offset);
        REQUIRE(oh_parser_bytes_consumed(parser) == offset);
        oh_parser_destroy(parser);
        capture_destroy(&cap);
    }

    struct capture cap;
    capture_init(&cap);
    struct oh_parser *parser = create_with_capture(NULL, &cap);
    enum oh_status status = OH_OK;
    for (size_t i = 0; i < len && status == OH_OK; i++) {
        status = oh_parser_feed(parser, data + i, 1);
    }
    REQUIRE(status == OH_SYNTAX_ERROR);
    struct oh_error error;
    REQUIRE(oh_parser_error(parser, &error) == OH_OK);
    REQUIRE(error.code == OH_SYNTAX_ERROR && error.offset == offset);
    oh_parser_destroy(parser);
    capture_destroy(&cap);
}

/*
 * Trailers count toward max_header_count with the header fields. Here the
 * Transfer-Encoding header is one line, so two trailers reach the limit of 3
 * and a third trailer must fail. "POST / HTTP/1.1\r\n" (17) plus the
 * Transfer-Encoding line with CRLF (28) plus the empty line (2) is 47 bytes,
 * "0\r\n" adds 3 to reach 50, "X: 1\r\n" and "Y: 2\r\n" add 6 each to reach 62.
 */
static void test_trailer_count_limit(void)
{
    struct oh_options opts;
    memset(&opts, 0, sizeof(opts));
    opts.max_header_count = 3;

    static const char exact[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\nX: 1\r\nY: 2\r\n\r\n";
    struct capture cap;
    capture_init(&cap);
    struct oh_parser *parser = create_with_capture(&opts, &cap);
    REQUIRE(oh_parser_feed(parser, exact, sizeof(exact) - 1) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(oh_parser_bytes_consumed(parser) == sizeof(exact) - 1);
    REQUIRE(cap.calls > 0);
    oh_parser_destroy(parser);
    capture_destroy(&cap);

    static const char over[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "0\r\nX: 1\r\nY: 2\r\nZ: 3\r\n\r\n";
    expect_error_run("trailer-count-over-two", &opts, over, sizeof(over) - 1,
                     OH_LIMIT_EXCEEDED, 62);
}

/*
 * The chunk-size line is bounded by max_header_line, counting digits and not
 * CRLF. The count restarts for every chunk. Each stream below starts its
 * chunk-size line at offset 47, after the 47-byte header block.
 */
static void test_chunk_size_line_limit(void)
{
    static const char head[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    const size_t head_len = sizeof(head) - 1;
    static char buf[8300];

    /* Default limit of 8192: 8192 digits, the last one being 1, is accepted. */
    memcpy(buf, head, head_len);
    memset(buf + head_len, '0', 8191);
    put_bytes(buf + head_len + 8191, "1\r\nA\r\n0\r\n\r\n",
              sizeof("1\r\nA\r\n0\r\n\r\n") - 1);
    size_t len = head_len + 8191 + (sizeof("1\r\nA\r\n0\r\n\r\n") - 1);
    struct capture cap;
    capture_init(&cap);
    struct oh_parser *parser = create_with_capture(NULL, &cap);
    REQUIRE(oh_parser_feed(parser, buf, len) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(oh_parser_bytes_consumed(parser) == len);
    oh_parser_destroy(parser);
    capture_destroy(&cap);

    /* 8193 digits: the 8193rd digit at offset 47 + 8192 = 8239 is over. */
    memcpy(buf, head, head_len);
    memset(buf + head_len, '0', 8192);
    put_bytes(buf + head_len + 8192, "1\r\nA\r\n0\r\n\r\n",
              sizeof("1\r\nA\r\n0\r\n\r\n") - 1);
    len = head_len + 8192 + (sizeof("1\r\nA\r\n0\r\n\r\n") - 1);
    expect_error_run("chunk-size-default-plus1", NULL, buf, len,
                     OH_LIMIT_EXCEEDED, head_len + 8192);

    /*
     * max_header_line = 26. The Transfer-Encoding line is exactly 26 bytes, so
     * it is accepted. Each chunk-size line has 20 digits, so 40 digits are read
     * in total and the count must restart for the second chunk.
     */
    struct oh_options small;
    memset(&small, 0, sizeof(small));
    small.max_header_line = 26;
    memcpy(buf, head, head_len);
    size_t pos = head_len;
    for (int i = 0; i < 2; i++) {
        memset(buf + pos, '0', 19);
        pos += 19;
        buf[pos++] = '1';
        put_bytes(buf + pos, "\r\n", 2);
        pos += 2;
        buf[pos++] = (char)('A' + i);
        put_bytes(buf + pos, "\r\n", 2);
        pos += 2;
    }
    put_bytes(buf + pos, "0\r\n\r\n", 5);
    pos += 5;
    capture_init(&cap);
    parser = create_with_capture(&small, &cap);
    REQUIRE(oh_parser_feed(parser, buf, pos) == OH_OK);
    REQUIRE(oh_parser_finish(parser) == OH_OK);
    REQUIRE(oh_parser_bytes_consumed(parser) == pos);
    oh_parser_destroy(parser);
    capture_destroy(&cap);

    /* 27 digits: the 27th, at offset 47 + 26 = 73, is over the limit. */
    memcpy(buf, head, head_len);
    memset(buf + head_len, '0', 26);
    put_bytes(buf + head_len + 26, "1\r\nA\r\n0\r\n\r\n",
              sizeof("1\r\nA\r\n0\r\n\r\n") - 1);
    len = head_len + 26 + (sizeof("1\r\nA\r\n0\r\n\r\n") - 1);
    expect_error_run("chunk-size-27-digits", &small, buf, len,
                     OH_LIMIT_EXCEEDED, head_len + 26);
}

/*
 * Framing and header-injection vectors that a request smuggling attack relies
 * on. Each entry gives the exact status and offset, counted by hand from the
 * byte layout: the request line is 17 bytes with CRLF, and the
 * Transfer-Encoding header block up to the first chunk-size line is 47 bytes.
 * body_bytes is the body delivered before the error, which is 0 unless the
 * error comes after chunk data has been delivered. Each vector is checked as a
 * whole buffer, split at every position, and byte by byte. No message-complete
 * callback may fire.
 */
struct smuggling_vector {
    const char *name;
    const char *data;
    size_t len;
    enum oh_status status;
    uint64_t offset;
    size_t body_bytes;
};

static int captured_message_complete(const struct capture *cap)
{
    for (size_t i = 0; i < cap->count; i++) {
        if (cap->events[i].kind == EV_MESSAGE_COMPLETE) {
            return 1;
        }
    }
    return 0;
}

static void check_vector_result(const char *phase,
                                const struct smuggling_vector *v,
                                struct oh_parser *parser,
                                const struct capture *cap,
                                enum oh_status status)
{
    struct oh_error error;
    error.code = OH_OK;
    error.offset = 0;
    REQUIRE(oh_parser_error(parser, &error) == OH_OK);
    if (status != v->status || oh_parser_finish(parser) != v->status ||
        error.code != v->status || error.offset != v->offset ||
        oh_parser_bytes_consumed(parser) != v->offset ||
        cap->body_len != v->body_bytes || captured_message_complete(cap)) {
        fprintf(stderr,
                "framing vector %s (%s): status %d, error %d at offset %" PRIu64
                " (expected %d at %" PRIu64 "), body %zu (expected %zu)\n",
                v->name, phase, (int)status, (int)error.code, error.offset,
                (int)v->status, v->offset, cap->body_len, v->body_bytes);
    }
    REQUIRE(status == v->status);
    REQUIRE(oh_parser_finish(parser) == v->status);
    REQUIRE(error.code == v->status);
    REQUIRE(error.offset == v->offset);
    REQUIRE(oh_parser_bytes_consumed(parser) == v->offset);
    REQUIRE(cap->body_len == v->body_bytes);
    REQUIRE(!captured_message_complete(cap));
}

static void test_framing_vectors(void)
{
    static const char dup_cl_different[] =
        "POST / HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\n";
    static const char cl_comma[] =
        "POST / HTTP/1.1\r\nContent-Length: 5, 5\r\n\r\n";
    static const char cl_minus[] =
        "POST / HTTP/1.1\r\nContent-Length: -5\r\n\r\n";
    static const char cl_hex[] =
        "POST / HTTP/1.1\r\nContent-Length: 0x5\r\n\r\n";
    static const char cl_inner_space[] =
        "POST / HTTP/1.1\r\nContent-Length: 5 5\r\n\r\n";
    static const char te_chunked_chunked[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked, chunked\r\n\r\n";
    static const char te_gzip_then_chunked[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: gzip, chunked\r\n\r\n";
    static const char te_xchunked[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: xchunked\r\n\r\n";
    static const char te_chunked_vt[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\x0b\r\n\r\n";
    static const char te_space_before_colon[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding : chunked\r\n\r\n";
    static const char nul_in_name[] = "POST / HTTP/1.1\r\nX\0: a\r\n\r\n";
    static const char chunk_hex_prefix[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0x5\r\n";
    static const char chunk_leading_space[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n 5\r\n";
    static const char chunk_bare_cr_size[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n4\rX";
    static const char chunk_data_longer[] =
        "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
        "1\r\nAB\r\n0\r\n\r\n";

#define FRAMING_VECTOR(name_, data_, offset_, body_)                     \
    {                                                                    \
        name_, data_, sizeof(data_) - 1, OH_SYNTAX_ERROR, offset_, body_ \
    }
    static const struct smuggling_vector table[] = {
        FRAMING_VECTOR("duplicate-cl-different", dup_cl_different, 36, 0),
        FRAMING_VECTOR("cl-comma", cl_comma, 34, 0),
        FRAMING_VECTOR("cl-minus", cl_minus, 33, 0),
        FRAMING_VECTOR("cl-hex", cl_hex, 34, 0),
        FRAMING_VECTOR("cl-inner-space", cl_inner_space, 34, 0),
        FRAMING_VECTOR("te-chunked-chunked", te_chunked_chunked, 43, 0),
        FRAMING_VECTOR("te-gzip-then-chunked", te_gzip_then_chunked, 36, 0),
        FRAMING_VECTOR("te-xchunked", te_xchunked, 36, 0),
        FRAMING_VECTOR("te-chunked-vertical-tab", te_chunked_vt, 43, 0),
        FRAMING_VECTOR("te-space-before-colon", te_space_before_colon, 34, 0),
        FRAMING_VECTOR("nul-in-header-name", nul_in_name, 18, 0),
        FRAMING_VECTOR("chunk-size-hex-prefix", chunk_hex_prefix, 48, 0),
        FRAMING_VECTOR("chunk-size-leading-space", chunk_leading_space, 47, 0),
        FRAMING_VECTOR("chunk-size-bare-cr", chunk_bare_cr_size, 48, 0),
        FRAMING_VECTOR("chunk-data-longer-than-size", chunk_data_longer, 51, 1),
    };
#undef FRAMING_VECTOR

    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        const struct smuggling_vector *v = &table[i];
        struct capture cap;
        struct oh_parser *parser;
        enum oh_status status;

        capture_init(&cap);
        parser = create_with_capture(NULL, &cap);
        status = oh_parser_feed(parser, v->data, v->len);
        check_vector_result("whole", v, parser, &cap, status);
        oh_parser_destroy(parser);
        capture_destroy(&cap);

        for (size_t split = 0; split <= v->len; split++) {
            capture_init(&cap);
            parser = create_with_capture(NULL, &cap);
            status = oh_parser_feed(parser, v->data, split);
            if (status == OH_OK) {
                status =
                    oh_parser_feed(parser, v->data + split, v->len - split);
            }
            check_vector_result("split", v, parser, &cap, status);
            oh_parser_destroy(parser);
            capture_destroy(&cap);
        }

        capture_init(&cap);
        parser = create_with_capture(NULL, &cap);
        status = OH_OK;
        for (size_t j = 0; j < v->len && status == OH_OK; j++) {
            status = oh_parser_feed(parser, v->data + j, 1);
        }
        check_vector_result("byte", v, parser, &cap, status);
        oh_parser_destroy(parser);
        capture_destroy(&cap);
    }
}

int main(void)
{
    test_status_strings();
    test_valid_grammar();
    test_invalid_grammar();
    test_limits_and_boundaries();
    test_split_boundary_sweep();
    test_callbacks_and_abort();
    test_reachable_error_paths();
    test_finish_and_partial();
    test_null_arguments_and_lifecycle();
    test_allocation_failures();
    test_empty_chunk_line_after_chunk();
    test_trailer_count_limit();
    test_chunk_size_line_limit();
    test_framing_vectors();
    puts("all parser unit tests passed");
    return 0;
}
