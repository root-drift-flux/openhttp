#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "openhttp.h"

/*
 * Long randomized stress test. A generator emits many pipelined valid requests
 * (Content-Length and chunked bodies, trailers) while recording the exact trace
 * the parser must produce. The wire stream is fed in random chunk sizes,
 * including byte-at-a-time, and the observed trace must match the model byte
 * for byte. The parser is reset and reused between streams.
 */

#define STRESS_DEFAULT_REQUESTS 2000UL
#define STRESS_STREAMS 16u

struct buffer {
    unsigned char *data;
    size_t len;
    size_t cap;
};

static uint32_t stress_seed;

#define CHECK(condition)                                                    \
    do {                                                                    \
        if (!(condition)) {                                                 \
            fprintf(stderr,                                                 \
                    "stress failure (seed 0x%08" PRIx32 "): %s at %s:%d\n", \
                    stress_seed, #condition, __FILE__, __LINE__);           \
            abort();                                                        \
        }                                                                   \
    } while (0)

enum {
    EV_REQUEST = 1,
    EV_HEADER,
    EV_HEADERS_COMPLETE,
    EV_BODY,
    EV_TRAILER,
    EV_MESSAGE_COMPLETE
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

static void buf_reserve(struct buffer *b, size_t extra)
{
    if (b->len + extra <= b->cap) {
        return;
    }
    size_t next = b->cap == 0 ? 4096 : b->cap;
    while (next < b->len + extra) {
        CHECK(next <= SIZE_MAX / 2);
        next *= 2;
    }
    unsigned char *grown = realloc(b->data, next);
    CHECK(grown != NULL);
    b->data = grown;
    b->cap = next;
}

static void buf_bytes(struct buffer *b, const void *src, size_t len)
{
    buf_reserve(b, len);
    if (len > 0) {
        memcpy(b->data + b->len, src, len);
    }
    b->len += len;
}

static void buf_u32(struct buffer *b, uint32_t value)
{
    unsigned char raw[4];
    raw[0] = (unsigned char)(value & 0xffu);
    raw[1] = (unsigned char)((value >> 8) & 0xffu);
    raw[2] = (unsigned char)((value >> 16) & 0xffu);
    raw[3] = (unsigned char)((value >> 24) & 0xffu);
    buf_bytes(b, raw, sizeof(raw));
}

static void buf_event(struct buffer *b, int kind, const void *a, size_t alen,
                      const void *c, size_t clen)
{
    unsigned char tag = (unsigned char)kind;
    buf_bytes(b, &tag, 1);
    buf_u32(b, (uint32_t)alen);
    buf_bytes(b, a, alen);
    buf_u32(b, (uint32_t)clen);
    buf_bytes(b, c, clen);
}

static uint32_t next_random(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static uint32_t rand_below(uint32_t *state, uint32_t bound)
{
    return next_random(state) % bound;
}

/*
 * Canonical trace state shared by the model and the parser callbacks. Body
 * bytes are accumulated and emitted as one EV_BODY event before any trailer
 * or message completion, so chunking does not change the trace.
 */
struct trace_state {
    struct buffer trace;
    struct buffer body_acc;
};

static void flush_body(struct trace_state *t)
{
    if (t->body_acc.len > 0) {
        buf_event(&t->trace, EV_BODY, NULL, 0, t->body_acc.data,
                  t->body_acc.len);
        t->body_acc.len = 0;
    }
}

static enum oh_status on_request(void *context, const char *method,
                                 size_t method_len, const char *target,
                                 size_t target_len, const char *version,
                                 size_t version_len)
{
    struct trace_state *t = context;
    buf_event(&t->trace, EV_REQUEST, method, method_len, target, target_len);
    buf_event(&t->trace, EV_REQUEST, version, version_len, NULL, 0);
    return OH_OK;
}

static enum oh_status on_header(void *context, const char *name,
                                size_t name_len, const char *value,
                                size_t value_len)
{
    struct trace_state *t = context;
    buf_event(&t->trace, EV_HEADER, name, name_len, value, value_len);
    return OH_OK;
}

static enum oh_status on_headers_complete(void *context,
                                          uint64_t content_length, int chunked)
{
    struct trace_state *t = context;
    unsigned char raw[9];
    for (int i = 0; i < 8; i++) {
        raw[i] = (unsigned char)((content_length >> (8 * i)) & 0xffu);
    }
    raw[8] = chunked ? 1 : 0;
    buf_event(&t->trace, EV_HEADERS_COMPLETE, raw, sizeof(raw), NULL, 0);
    return OH_OK;
}

static enum oh_status on_body(void *context, const char *data, size_t len)
{
    struct trace_state *t = context;
    CHECK(len > 0);
    buf_bytes(&t->body_acc, data, len);
    return OH_OK;
}

static enum oh_status on_trailer(void *context, const char *name,
                                 size_t name_len, const char *value,
                                 size_t value_len)
{
    struct trace_state *t = context;
    flush_body(t);
    buf_event(&t->trace, EV_TRAILER, name, name_len, value, value_len);
    return OH_OK;
}

static enum oh_status on_message_complete(void *context)
{
    struct trace_state *t = context;
    flush_body(t);
    buf_event(&t->trace, EV_MESSAGE_COMPLETE, NULL, 0, NULL, 0);
    return OH_OK;
}

static void random_token(uint32_t *state, char *out, size_t min_len,
                         size_t max_len)
{
    size_t len = min_len + rand_below(state, (uint32_t)(max_len - min_len + 1));
    for (size_t i = 0; i < len; i++) {
        out[i] = (char)('a' + rand_below(state, 26));
    }
    out[len] = '\0';
}

/* Appends one generated request to the wire stream and the expected trace. */
static void generate_request(uint32_t *state, struct buffer *wire,
                             struct trace_state *expect)
{
    static const char *const methods[] = { "GET", "POST", "PUT", "DELETE" };
    static const char *const names[] = { "Host", "X-Alpha", "Accept",
                                         "User-Agent", "X-Beta" };
    char target[48];
    char value[32];

    const char *method = methods[rand_below(state, 4)];
    random_token(state, target, 1, 40);
    char target_line[64];
    snprintf(target_line, sizeof(target_line), "/%s", target);

    buf_bytes(wire, method, strlen(method));
    buf_bytes(wire, " ", 1);
    buf_bytes(wire, target_line, strlen(target_line));
    buf_bytes(wire, " HTTP/1.1\r\n", 11);
    buf_event(&expect->trace, EV_REQUEST, method, strlen(method), target_line,
              strlen(target_line));
    buf_event(&expect->trace, EV_REQUEST, "HTTP/1.1", 8, NULL, 0);

    uint32_t header_count = rand_below(state, 5);
    for (uint32_t i = 0; i < header_count; i++) {
        const char *name = names[rand_below(state, 5)];
        random_token(state, value, 0, 20);
        /* Random OWS around the value must be trimmed by the parser. */
        buf_bytes(wire, name, strlen(name));
        buf_bytes(wire, ":", 1);
        buf_bytes(wire, " \t", 2);
        buf_bytes(wire, value, strlen(value));
        buf_bytes(wire, "\t ", 2);
        buf_bytes(wire, "\r\n", 2);
        buf_event(&expect->trace, EV_HEADER, name, strlen(name), value,
                  strlen(value));
    }

    uint32_t kind = rand_below(state, 3);
    if (kind == 0) {
        /* No body: headers complete with content_length 0, chunked 0. */
        unsigned char raw[9];
        memset(raw, 0, sizeof(raw));
        buf_bytes(wire, "\r\n", 2);
        buf_event(&expect->trace, EV_HEADERS_COMPLETE, raw, sizeof(raw), NULL,
                  0);
        flush_body(expect);
        buf_event(&expect->trace, EV_MESSAGE_COMPLETE, NULL, 0, NULL, 0);
        return;
    }

    if (kind == 1) {
        /* Content-Length body, possibly zero length. */
        uint32_t length = rand_below(state, 300);
        char cl_line[64];
        char cl_value[16];
        snprintf(cl_value, sizeof(cl_value), "%08" PRIu32, length);
        snprintf(cl_line, sizeof(cl_line), "Content-Length: %s\r\n", cl_value);
        buf_bytes(wire, cl_line, strlen(cl_line));
        buf_bytes(wire, "\r\n", 2);
        unsigned char *body = xmalloc(length > 0 ? length : 1);
        for (uint32_t i = 0; i < length; i++) {
            body[i] = (unsigned char)(rand_below(state, 256));
        }
        unsigned char raw[9];
        for (int i = 0; i < 8; i++) {
            raw[i] = (unsigned char)(((uint64_t)length >> (8 * i)) & 0xffu);
        }
        raw[8] = 0;
        buf_event(&expect->trace, EV_HEADER, "Content-Length", 14, cl_value,
                  strlen(cl_value));
        buf_event(&expect->trace, EV_HEADERS_COMPLETE, raw, sizeof(raw), NULL,
                  0);
        buf_bytes(wire, body, length);
        if (length > 0) {
            buf_bytes(&expect->body_acc, body, length);
        }
        free(body);
        flush_body(expect);
        buf_event(&expect->trace, EV_MESSAGE_COMPLETE, NULL, 0, NULL, 0);
        return;
    }

    /* Chunked body with optional trailers. */
    buf_bytes(wire, "Transfer-Encoding: chunked\r\n\r\n", 30);
    buf_event(&expect->trace, EV_HEADER, "Transfer-Encoding", 17, "chunked", 7);
    unsigned char raw[9];
    memset(raw, 0, sizeof(raw));
    raw[8] = 1;
    buf_event(&expect->trace, EV_HEADERS_COMPLETE, raw, sizeof(raw), NULL, 0);

    uint32_t chunks = rand_below(state, 5);
    for (uint32_t c = 0; c < chunks; c++) {
        uint32_t size = 1 + rand_below(state, 100);
        char size_line[24];
        /* Leading zeros are allowed in chunk sizes. */
        snprintf(size_line, sizeof(size_line), "%s%" PRIx32 "\r\n",
                 rand_below(state, 2) ? "000" : "", size);
        buf_bytes(wire, size_line, strlen(size_line));
        for (uint32_t i = 0; i < size; i++) {
            unsigned char byte = (unsigned char)rand_below(state, 256);
            buf_bytes(wire, &byte, 1);
            buf_bytes(&expect->body_acc, &byte, 1);
        }
        buf_bytes(wire, "\r\n", 2);
    }
    buf_bytes(wire, "0\r\n", 3);
    uint32_t trailers = rand_below(state, 3);
    for (uint32_t i = 0; i < trailers; i++) {
        char trailer_name[16];
        snprintf(trailer_name, sizeof(trailer_name), "X-T%u", (unsigned)i);
        random_token(state, value, 1, 12);
        buf_bytes(wire, trailer_name, strlen(trailer_name));
        buf_bytes(wire, ": ", 2);
        buf_bytes(wire, value, strlen(value));
        buf_bytes(wire, "\r\n", 2);
        flush_body(expect);
        buf_event(&expect->trace, EV_TRAILER, trailer_name,
                  strlen(trailer_name), value, strlen(value));
    }
    buf_bytes(wire, "\r\n", 2);
    flush_body(expect);
    buf_event(&expect->trace, EV_MESSAGE_COMPLETE, NULL, 0, NULL, 0);
}

static void run_stream(uint32_t stream_seed, unsigned long requests,
                       struct oh_parser *parser,
                       struct trace_state *actual_state)
{
    uint32_t state = stream_seed;
    struct buffer wire = { NULL, 0, 0 };
    struct trace_state expect = { { NULL, 0, 0 }, { NULL, 0, 0 } };

    for (unsigned long i = 0; i < requests; i++) {
        generate_request(&state, &wire, &expect);
    }

    oh_parser_reset(parser);
    actual_state->trace.len = 0;
    actual_state->body_acc.len = 0;

    size_t pos = 0;
    while (pos < wire.len) {
        size_t remaining = wire.len - pos;
        /* Mix byte-at-a-time feeds with larger segments. */
        size_t piece =
            rand_below(&state, 4) == 0 ? 1 : 1 + rand_below(&state, 64);
        if (piece > remaining) {
            piece = remaining;
        }
        CHECK(oh_parser_feed(parser, wire.data + pos, piece) == OH_OK);
        pos += piece;
    }
    CHECK(oh_parser_finish(parser) == OH_OK);
    CHECK(oh_parser_bytes_consumed(parser) == wire.len);
    struct oh_error error;
    CHECK(oh_parser_error(parser, &error) == OH_OK);
    CHECK(error.code == OH_OK);
    CHECK(error.offset == wire.len);

    /* Both traces must exist and be non-empty before they are compared, so the
     * comparison never reads through a NULL pointer. Every generated stream
     * has at least one request, so an empty trace is a failure. */
    CHECK(expect.trace.data != NULL && expect.trace.len > 0);
    CHECK(actual_state->trace.data != NULL && actual_state->trace.len > 0);
    CHECK(actual_state->trace.len == expect.trace.len);
    CHECK(memcmp(actual_state->trace.data, expect.trace.data,
                 expect.trace.len) == 0);

    free(wire.data);
    free(expect.trace.data);
    free(expect.body_acc.data);
}

int main(int argc, char **argv)
{
    uint32_t seed = UINT32_C(0x9e3779b9);
    unsigned long requests = STRESS_DEFAULT_REQUESTS;

    if (argc > 3) {
        fprintf(stderr, "usage: %s [seed [requests]]\n", argv[0]);
        return 1;
    }
    if (argc >= 2) {
        char *end = NULL;
        unsigned long long value = strtoull(argv[1], &end, 0);
        if (argv[1][0] == '\0' || end == NULL || *end != '\0' || value == 0 ||
            value > UINT32_MAX) {
            fprintf(stderr, "invalid seed: %s\n", argv[1]);
            return 1;
        }
        seed = (uint32_t)value;
    }
    if (argc == 3) {
        char *end = NULL;
        unsigned long value = strtoul(argv[2], &end, 0);
        if (argv[2][0] == '\0' || end == NULL || *end != '\0' || value == 0) {
            fprintf(stderr, "invalid request count: %s\n", argv[2]);
            return 1;
        }
        requests = value;
    }

    stress_seed = seed;
    struct oh_callbacks callbacks = {
        .on_request = on_request,
        .on_header = on_header,
        .on_headers_complete = on_headers_complete,
        .on_body = on_body,
        .on_message_complete = on_message_complete,
        .on_trailer = on_trailer,
    };
    struct trace_state actual = { { NULL, 0, 0 }, { NULL, 0, 0 } };
    callbacks.context = &actual;

    /* Create and destroy repeatedly to exercise the lifecycle; reuse one
     * parser across streams to exercise reset. */
    struct oh_parser *parser = NULL;
    CHECK(oh_parser_create(NULL, &callbacks, NULL, &parser, NULL) == OH_OK);
    uint32_t state = seed;
    for (unsigned stream = 0; stream < STRESS_STREAMS; stream++) {
        uint32_t stream_seed = next_random(&state);
        if (stream_seed == 0) {
            stream_seed = 1;
        }
        run_stream(stream_seed, requests / STRESS_STREAMS + 1, parser, &actual);
    }
    oh_parser_destroy(parser);
    free(actual.trace.data);
    free(actual.body_acc.data);

    for (unsigned round = 0; round < 1000; round++) {
        struct oh_parser *short_lived = NULL;
        CHECK(oh_parser_create(NULL, &callbacks, NULL, &short_lived, NULL) ==
              OH_OK);
        oh_parser_destroy(short_lived);
    }

    printf("stress test passed (seed 0x%08" PRIx32 ", requests %lu)\n", seed,
           requests);
    return 0;
}
