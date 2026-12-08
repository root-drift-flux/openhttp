#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "openhttp.h"

#if CHAR_BIT != 8
#error "openhttp requires 8-bit bytes"
#endif

#if !defined(UINT64_MAX)
#error "openhttp requires an exact 64-bit unsigned integer type"
#endif

#if SIZE_MAX < UINT32_MAX
#error "openhttp requires size_t to represent 32-bit sizes"
#endif

#define OH_DEFAULT_MAX_REQUEST_LINE UINT32_C(8192)
#define OH_DEFAULT_MAX_HEADER_LINE UINT32_C(8192)
#define OH_DEFAULT_MAX_HEADER_COUNT UINT32_C(100)
#define OH_DEFAULT_MAX_TOTAL_HEADER_BYTES UINT64_C(65536)
#define OH_DEFAULT_MAX_BODY_BYTES \
    (UINT64_C(64) * UINT64_C(1024) * UINT64_C(1024))

#ifdef OPENHTTP_TESTING
static int oh_test_failure_armed;
static size_t oh_test_successes_left;

void oh_test_fail_allocation_after(size_t successful_allocations)
{
    oh_test_failure_armed = 1;
    oh_test_successes_left = successful_allocations;
}

void oh_test_allow_all_allocations(void)
{
    oh_test_failure_armed = 0;
    oh_test_successes_left = 0;
}

static int oh_test_should_fail(void)
{
    if (!oh_test_failure_armed) {
        return 0;
    }
    if (oh_test_successes_left == 0) {
        oh_test_failure_armed = 0;
        return 1;
    }
    oh_test_successes_left--;
    return 0;
}

static void *oh_test_malloc(size_t size)
{
    return oh_test_should_fail() ? NULL : malloc(size);
}

#define OH_MALLOC(size) oh_test_malloc(size)
#define OH_FREE(ptr) free(ptr)
#else
#define OH_MALLOC(size) malloc(size)
#define OH_FREE(ptr) free(ptr)
#endif

enum oh_state {
    OH_STATE_COMPLETE = 0,
    OH_STATE_REQUEST_LINE,
    OH_STATE_HEADERS,
    OH_STATE_FIXED_BODY,
    OH_STATE_CHUNK_SIZE,
    OH_STATE_CHUNK_DATA,
    OH_STATE_CHUNK_DATA_CRLF,
    OH_STATE_TRAILERS,
    OH_STATE_FAILED
};

enum oh_request_part { OH_REQ_METHOD = 0, OH_REQ_TARGET, OH_REQ_VERSION };

struct oh_parser {
    struct oh_options options;
    struct oh_callbacks callbacks;
    void *context;
    char *line;
    size_t line_capacity;
    enum oh_state state;
    struct oh_error error;
    uint64_t bytes_consumed;

    uint64_t line_start;
    uint32_t line_len;
    int line_cr;
    uint64_t cr_offset; /* Offset of the pending CR while line_cr is set. */

    enum oh_request_part request_part;
    uint32_t method_len;
    uint32_t target_len;
    uint32_t version_pos;

    int has_colon;
    uint32_t header_name_len;

    uint32_t header_count;
    uint64_t total_header_bytes;
    uint64_t content_length;
    int content_length_seen;
    int transfer_encoding_seen;
    int chunked;
    uint64_t body_remaining;
    uint64_t total_body_bytes;

    uint64_t chunk_size;
    int chunk_has_digit;
};

static int is_tchar(unsigned char c)
{
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
        (c >= 'a' && c <= 'z')) {
        return 1;
    }
    switch (c) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
        return 1;
    default:
        return 0;
    }
}

static int is_ows(unsigned char c)
{
    return c == ' ' || c == '\t';
}

static int is_header_value_char(unsigned char c)
{
    return c == '\t' || (c >= 0x20 && c <= 0x7e) || c >= 0x80;
}

static int hex_value(unsigned char c)
{
    if (c >= '0' && c <= '9') {
        return (int)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (int)(c - 'a') + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return (int)(c - 'A') + 10;
    }
    return -1;
}

static int ascii_name_equal(const char *name, uint32_t name_len,
                            const char *literal, size_t literal_len)
{
    if ((size_t)name_len != literal_len) {
        return 0;
    }
    for (size_t i = 0; i < literal_len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c - 'A' + 'a');
        }
        if (c != (unsigned char)literal[i]) {
            return 0;
        }
    }
    return 1;
}

static enum oh_status fail(struct oh_parser *parser, enum oh_status code,
                           uint64_t offset)
{
    parser->state = OH_STATE_FAILED;
    parser->error.code = code;
    parser->error.offset = offset;
    parser->bytes_consumed = offset;
    return code;
}

static void reset_message(struct oh_parser *parser)
{
    parser->line_len = 0;
    parser->line_cr = 0;
    parser->line_start = 0;
    parser->request_part = OH_REQ_METHOD;
    parser->method_len = 0;
    parser->target_len = 0;
    parser->version_pos = 0;
    parser->has_colon = 0;
    parser->header_name_len = 0;
    parser->header_count = 0;
    parser->total_header_bytes = 0;
    parser->content_length = 0;
    parser->content_length_seen = 0;
    parser->transfer_encoding_seen = 0;
    parser->chunked = 0;
    parser->body_remaining = 0;
    parser->total_body_bytes = 0;
    parser->chunk_size = 0;
    parser->chunk_has_digit = 0;
}

static enum oh_status process_request_byte(struct oh_parser *parser,
                                           unsigned char c)
{
    uint64_t offset = parser->bytes_consumed;

    if (parser->line_len == 0) {
        parser->line_start = offset;
    }
    if (parser->line_len >= parser->options.max_request_line ||
        parser->total_header_bytes >= parser->options.max_total_header_bytes) {
        return fail(parser, OH_LIMIT_EXCEEDED, offset);
    }

    switch (parser->request_part) {
    case OH_REQ_METHOD:
        if (c == ' ') {
            if (parser->method_len == 0) {
                return fail(parser, OH_SYNTAX_ERROR, offset);
            }
            parser->request_part = OH_REQ_TARGET;
            parser->target_len = 0;
        } else if (is_tchar(c)) {
            parser->method_len++;
        } else {
            return fail(parser, OH_SYNTAX_ERROR, offset);
        }
        break;
    case OH_REQ_TARGET:
        if (c == ' ') {
            if (parser->target_len == 0) {
                return fail(parser, OH_SYNTAX_ERROR, offset);
            }
            parser->request_part = OH_REQ_VERSION;
            parser->version_pos = 0;
        } else if (c >= 0x21 && c <= 0x7e) {
            parser->target_len++;
        } else {
            return fail(parser, OH_SYNTAX_ERROR, offset);
        }
        break;
    case OH_REQ_VERSION:
        if (parser->version_pos >= 8 ||
            c != (unsigned char)"HTTP/1.1"[parser->version_pos]) {
            return fail(parser, OH_SYNTAX_ERROR, offset);
        }
        parser->version_pos++;
        break;
    }

    parser->line[parser->line_len] = (char)c;
    parser->line_len++;
    parser->total_header_bytes++;
    return OH_OK;
}

static enum oh_status process_header_byte(struct oh_parser *parser,
                                          unsigned char c)
{
    uint64_t offset = parser->bytes_consumed;

    if (parser->line_len == 0) {
        parser->line_start = offset;
        if (parser->header_count >= parser->options.max_header_count) {
            return fail(parser, OH_LIMIT_EXCEEDED, offset);
        }
    }
    if (parser->line_len >= parser->options.max_header_line ||
        parser->total_header_bytes >= parser->options.max_total_header_bytes) {
        return fail(parser, OH_LIMIT_EXCEEDED, offset);
    }

    if (!parser->has_colon) {
        if (c == ':') {
            if (parser->line_len == 0) {
                return fail(parser, OH_SYNTAX_ERROR, offset);
            }
            parser->header_name_len = parser->line_len;
            parser->has_colon = 1;
        } else if (!is_tchar(c)) {
            return fail(parser, OH_SYNTAX_ERROR, offset);
        }
    } else if (!is_header_value_char(c)) {
        return fail(parser, OH_SYNTAX_ERROR, offset);
    }

    parser->line[parser->line_len] = (char)c;
    parser->line_len++;
    parser->total_header_bytes++;
    return OH_OK;
}

/*
 * Chunk-size lines count against max_header_line like header lines, but their
 * digits are never stored: line_len counts the bytes before the CR and
 * restarts at every chunk-size line.
 */
static enum oh_status process_chunk_size_byte(struct oh_parser *parser,
                                              unsigned char c)
{
    int digit = hex_value(c);

    if (parser->line_len >= parser->options.max_header_line) {
        return fail(parser, OH_LIMIT_EXCEEDED, parser->bytes_consumed);
    }
    parser->line_len++;
    if (digit < 0) {
        return fail(parser, OH_SYNTAX_ERROR, parser->bytes_consumed);
    }
    if (parser->chunk_size > (UINT64_MAX - (uint64_t)digit) / 16) {
        return fail(parser, OH_SYNTAX_ERROR, parser->bytes_consumed);
    }
    parser->chunk_size = parser->chunk_size * 16 + (uint64_t)digit;
    parser->chunk_has_digit = 1;
    return OH_OK;
}

static void header_value_bounds(const struct oh_parser *parser,
                                uint32_t *out_start, uint32_t *out_end)
{
    uint32_t start = parser->header_name_len + 1;
    uint32_t end = parser->line_len;

    while (start < end && is_ows((unsigned char)parser->line[start])) {
        start++;
    }
    while (end > start && is_ows((unsigned char)parser->line[end - 1])) {
        end--;
    }
    *out_start = start;
    *out_end = end;
}

static enum oh_status finish_header_line(struct oh_parser *parser, int trailer,
                                         uint32_t *out_value_start,
                                         uint32_t *out_value_end)
{
    uint32_t value_start;
    uint32_t value_end;

    if (!parser->has_colon) {
        return fail(parser, OH_SYNTAX_ERROR, parser->cr_offset);
    }

    header_value_bounds(parser, &value_start, &value_end);
    *out_value_start = value_start;
    *out_value_end = value_end;

    if (trailer) {
        if (ascii_name_equal(parser->line, parser->header_name_len,
                             "content-length", sizeof("content-length") - 1) ||
            ascii_name_equal(parser->line, parser->header_name_len,
                             "transfer-encoding",
                             sizeof("transfer-encoding") - 1)) {
            return fail(parser, OH_SYNTAX_ERROR, parser->line_start);
        }
        return OH_OK;
    }

    if (ascii_name_equal(parser->line, parser->header_name_len,
                         "content-length", sizeof("content-length") - 1)) {
        if (parser->content_length_seen) {
            return fail(parser, OH_SYNTAX_ERROR, parser->line_start);
        }
        if (value_start == value_end) {
            return fail(parser, OH_SYNTAX_ERROR,
                        parser->line_start + parser->line_len);
        }
        uint64_t value = 0;
        for (uint32_t i = value_start; i < value_end; i++) {
            unsigned char c = (unsigned char)parser->line[i];
            if (c < '0' || c > '9') {
                return fail(parser, OH_SYNTAX_ERROR, parser->line_start + i);
            }
            uint64_t digit = (uint64_t)(c - '0');
            if (value > (UINT64_MAX - digit) / 10) {
                return fail(parser, OH_SYNTAX_ERROR, parser->line_start + i);
            }
            value = value * 10 + digit;
        }
        if (parser->transfer_encoding_seen) {
            return fail(parser, OH_SYNTAX_ERROR, parser->line_start);
        }
        if (value > parser->options.max_body_bytes) {
            return fail(parser, OH_LIMIT_EXCEEDED,
                        parser->line_start + value_start);
        }
        parser->content_length = value;
        parser->content_length_seen = 1;
    } else if (ascii_name_equal(parser->line, parser->header_name_len,
                                "transfer-encoding",
                                sizeof("transfer-encoding") - 1)) {
        static const char expected[] = "chunked";
        uint32_t value_len = value_end - value_start;

        if (parser->transfer_encoding_seen) {
            return fail(parser, OH_SYNTAX_ERROR, parser->line_start);
        }
        if (value_len == 0) {
            return fail(parser, OH_SYNTAX_ERROR,
                        parser->line_start + parser->line_len);
        }

        uint32_t common = value_len < (uint32_t)(sizeof(expected) - 1)
                              ? value_len
                              : (uint32_t)(sizeof(expected) - 1);
        for (uint32_t i = 0; i < common; i++) {
            unsigned char c = (unsigned char)parser->line[value_start + i];
            if (c >= 'A' && c <= 'Z') {
                c = (unsigned char)(c - 'A' + 'a');
            }
            if (c != (unsigned char)expected[i]) {
                return fail(parser, OH_SYNTAX_ERROR,
                            parser->line_start + value_start + i);
            }
        }
        if (value_len > (uint32_t)(sizeof(expected) - 1)) {
            return fail(parser, OH_SYNTAX_ERROR,
                        parser->line_start + value_start +
                            (uint32_t)(sizeof(expected) - 1));
        }
        if (value_len < (uint32_t)(sizeof(expected) - 1)) {
            return fail(parser, OH_SYNTAX_ERROR,
                        parser->line_start + parser->line_len);
        }
        if (parser->content_length_seen) {
            return fail(parser, OH_SYNTAX_ERROR, parser->line_start);
        }
        parser->transfer_encoding_seen = 1;
        parser->chunked = 1;
    }
    return OH_OK;
}

/*
 * The CR was counted when it arrived, and feed() has checked both that this
 * byte is the LF and that the counter cannot pass UINT64_MAX, so this only
 * advances the counter by one and cannot overflow.
 */
static void consume_crlf(struct oh_parser *parser, size_t *index)
{
    parser->bytes_consumed += 1;
    (*index)++;
    parser->line_cr = 0;
}

const char *oh_status_string(enum oh_status status)
{
    switch (status) {
    case OH_OK:
        return "ok";
    case OH_INCOMPLETE:
        return "incomplete";
    case OH_INVALID_ARGUMENT:
        return "invalid argument";
    case OH_OUT_OF_MEMORY:
        return "out of memory";
    case OH_SYNTAX_ERROR:
        return "syntax error";
    case OH_LIMIT_EXCEEDED:
        return "limit exceeded";
    case OH_ABORTED:
        return "aborted";
    default:
        return "unknown status";
    }
}

static void apply_option_defaults(const struct oh_options *input,
                                  struct oh_options *out)
{
    struct oh_options options = { 0, 0, 0, 0, 0 };

    if (input != NULL) {
        options = *input;
    }
    if (options.max_request_line == 0) {
        options.max_request_line = OH_DEFAULT_MAX_REQUEST_LINE;
    }
    if (options.max_header_line == 0) {
        options.max_header_line = OH_DEFAULT_MAX_HEADER_LINE;
    }
    if (options.max_header_count == 0) {
        options.max_header_count = OH_DEFAULT_MAX_HEADER_COUNT;
    }
    if (options.max_total_header_bytes == 0) {
        options.max_total_header_bytes = OH_DEFAULT_MAX_TOTAL_HEADER_BYTES;
    }
    if (options.max_body_bytes == 0) {
        options.max_body_bytes = OH_DEFAULT_MAX_BODY_BYTES;
    }
    *out = options;
}

enum oh_status oh_parser_create(const struct oh_options *options,
                                const struct oh_callbacks *callbacks,
                                void *context, struct oh_parser **out_parser,
                                struct oh_error *out_error)
{
    struct oh_options resolved;
    struct oh_parser *parser = NULL;
    enum oh_status status = OH_OK;

    if (out_parser == NULL) {
        status = OH_INVALID_ARGUMENT;
        goto out;
    }
    *out_parser = NULL;

    if (callbacks == NULL || callbacks->on_request == NULL ||
        callbacks->on_headers_complete == NULL ||
        callbacks->on_message_complete == NULL) {
        status = OH_INVALID_ARGUMENT;
        goto out;
    }

    apply_option_defaults(options, &resolved);

    uint32_t line_limit = resolved.max_request_line > resolved.max_header_line
                              ? resolved.max_request_line
                              : resolved.max_header_line;
    size_t line_capacity = (size_t)line_limit;

    parser = OH_MALLOC(sizeof(*parser));
    if (parser == NULL) {
        status = OH_OUT_OF_MEMORY;
        goto out;
    }
    parser->line = OH_MALLOC(line_capacity);
    if (parser->line == NULL) {
        OH_FREE(parser);
        status = OH_OUT_OF_MEMORY;
        goto out;
    }

    parser->options = resolved;
    parser->callbacks = *callbacks;
    parser->context = context != NULL ? context : callbacks->context;
    parser->line_capacity = line_capacity;
    parser->state = OH_STATE_COMPLETE;
    parser->error.code = OH_OK;
    parser->error.offset = 0;
    parser->bytes_consumed = 0;
    reset_message(parser);

    *out_parser = parser;
out:
    if (out_error != NULL) {
        out_error->code = status;
        out_error->offset = 0;
    }
    return status;
}

void oh_parser_destroy(struct oh_parser *parser)
{
    if (parser == NULL) {
        return;
    }
    OH_FREE(parser->line);
    OH_FREE(parser);
}

/*
 * Delivers the body bytes the input holds and advances the stream. In the body
 * states bytes are data, not line syntax, so no line parsing happens here.
 */
static enum oh_status consume_body(struct oh_parser *parser,
                                   const unsigned char *bytes, size_t size,
                                   size_t *index)
{
    enum oh_state state = parser->state;
    size_t take = size - *index;

    if (parser->body_remaining < (uint64_t)take) {
        take = (size_t)parser->body_remaining;
    }
    if (take == 0) {
        return fail(parser, OH_SYNTAX_ERROR, parser->bytes_consumed);
    }
    const char *body = (const char *)(bytes + *index);
    parser->body_remaining -= (uint64_t)take;
    parser->bytes_consumed += (uint64_t)take;
    *index += take;

    if (parser->callbacks.on_body != NULL &&
        parser->callbacks.on_body(parser->context, body, take) != OH_OK) {
        return fail(parser, OH_ABORTED, parser->bytes_consumed);
    }

    if (parser->body_remaining != 0) {
        return OH_OK;
    }
    if (state == OH_STATE_FIXED_BODY) {
        if (parser->callbacks.on_message_complete(parser->context) != OH_OK) {
            return fail(parser, OH_ABORTED, parser->bytes_consumed);
        }
        parser->state = OH_STATE_COMPLETE;
    } else {
        parser->state = OH_STATE_CHUNK_DATA_CRLF;
    }
    parser->line_len = 0;
    parser->line_cr = 0;
    return OH_OK;
}

/*
 * The empty line that ends the header or trailer section. Headers move to the
 * body framing the message selected; trailers complete the message.
 */
static enum oh_status finish_section(struct oh_parser *parser, int trailer,
                                     size_t *index)
{
    consume_crlf(parser, index);
    if (trailer) {
        if (parser->callbacks.on_message_complete(parser->context) != OH_OK) {
            return fail(parser, OH_ABORTED, parser->bytes_consumed);
        }
        parser->state = OH_STATE_COMPLETE;
        parser->line_len = 0;
        return OH_OK;
    }
    if (parser->callbacks.on_headers_complete(parser->context,
                                              parser->content_length,
                                              parser->chunked) != OH_OK) {
        return fail(parser, OH_ABORTED, parser->bytes_consumed);
    }
    if (parser->chunked) {
        parser->chunk_size = 0;
        parser->chunk_has_digit = 0;
        parser->line_start = parser->bytes_consumed;
        parser->state = OH_STATE_CHUNK_SIZE;
    } else if (parser->content_length > 0) {
        parser->body_remaining = parser->content_length;
        parser->state = OH_STATE_FIXED_BODY;
    } else {
        if (parser->callbacks.on_message_complete(parser->context) != OH_OK) {
            return fail(parser, OH_ABORTED, parser->bytes_consumed);
        }
        parser->state = OH_STATE_COMPLETE;
    }
    parser->line_len = 0;
    return OH_OK;
}

/*
 * Completes the line whose CR is pending. c must be the LF that ends it; any
 * other byte is a bare CR. Header and trailer lines share one tail, selected
 * by the trailer flag.
 */
static enum oh_status complete_line(struct oh_parser *parser, unsigned char c,
                                    size_t *index)
{
    if (c != '\n') {
        /* A bare CR is the offending byte. */
        return fail(parser, OH_SYNTAX_ERROR, parser->cr_offset);
    }
    switch (parser->state) {
    case OH_STATE_REQUEST_LINE: {
        if (parser->request_part != OH_REQ_VERSION ||
            parser->version_pos != 8) {
            return fail(parser, OH_SYNTAX_ERROR, parser->cr_offset);
        }
        consume_crlf(parser, index);
        const char *method = parser->line;
        const char *target = parser->line + parser->method_len + 1;
        const char *version =
            parser->line + parser->method_len + 1 + parser->target_len + 1;
        if (parser->callbacks.on_request(
                parser->context, method, parser->method_len, target,
                parser->target_len, version, 8) != OH_OK) {
            return fail(parser, OH_ABORTED, parser->bytes_consumed);
        }
        parser->state = OH_STATE_HEADERS;
        parser->line_len = 0;
        parser->has_colon = 0;
        parser->header_name_len = 0;
        return OH_OK;
    }
    case OH_STATE_HEADERS:
    case OH_STATE_TRAILERS: {
        int trailer = parser->state == OH_STATE_TRAILERS;
        uint32_t value_start;
        uint32_t value_end;
        enum oh_status status;

        if (parser->line_len == 0) {
            return finish_section(parser, trailer, index);
        }
        status = finish_header_line(parser, trailer, &value_start, &value_end);
        if (status != OH_OK) {
            return status;
        }
        consume_crlf(parser, index);
        parser->header_count++;
        oh_header_fn callback = trailer ? parser->callbacks.on_trailer
                                        : parser->callbacks.on_header;
        if (callback != NULL &&
            callback(parser->context, parser->line, parser->header_name_len,
                     parser->line + value_start,
                     (size_t)(value_end - value_start)) != OH_OK) {
            return fail(parser, OH_ABORTED, parser->bytes_consumed);
        }
        parser->line_len = 0;
        parser->has_colon = 0;
        parser->header_name_len = 0;
        return OH_OK;
    }
    case OH_STATE_CHUNK_SIZE: {
        if (!parser->chunk_has_digit) {
            return fail(parser, OH_SYNTAX_ERROR, parser->cr_offset);
        }
        if (parser->total_body_bytes > parser->options.max_body_bytes ||
            parser->chunk_size >
                parser->options.max_body_bytes - parser->total_body_bytes) {
            return fail(parser, OH_LIMIT_EXCEEDED, parser->line_start);
        }
        if (parser->chunk_size == 0) {
            consume_crlf(parser, index);
            parser->state = OH_STATE_TRAILERS;
            parser->line_len = 0;
            parser->has_colon = 0;
            parser->header_name_len = 0;
        } else {
            parser->total_body_bytes += parser->chunk_size;
            parser->body_remaining = parser->chunk_size;
            consume_crlf(parser, index);
            parser->state = OH_STATE_CHUNK_DATA;
            parser->line_len = 0;
        }
        return OH_OK;
    }
    case OH_STATE_CHUNK_DATA_CRLF: {
        consume_crlf(parser, index);
        parser->chunk_size = 0;
        parser->chunk_has_digit = 0;
        parser->line_start = parser->bytes_consumed;
        parser->state = OH_STATE_CHUNK_SIZE;
        parser->line_len = 0;
        return OH_OK;
    }
    default:
        return fail(parser, OH_SYNTAX_ERROR, parser->bytes_consumed);
    }
}

enum oh_status oh_parser_feed(struct oh_parser *parser, const void *data,
                              size_t size)
{
    if (parser == NULL) {
        return OH_INVALID_ARGUMENT;
    }
    if (data == NULL && size != 0) {
        return OH_INVALID_ARGUMENT;
    }
    if (parser->state == OH_STATE_FAILED) {
        return parser->error.code;
    }
    if (size == 0) {
        return OH_OK;
    }

    uint64_t room = UINT64_MAX - parser->bytes_consumed;
    if ((uint64_t)size > room) {
        return fail(parser, OH_LIMIT_EXCEEDED, parser->bytes_consumed);
    }

    const unsigned char *bytes = data;
    size_t i = 0;

    while (i < size) {
        if (parser->state == OH_STATE_COMPLETE) {
            reset_message(parser);
            parser->state = OH_STATE_REQUEST_LINE;
        }
        enum oh_state state = parser->state;
        enum oh_status status = OH_OK;

        if (state == OH_STATE_FIXED_BODY || state == OH_STATE_CHUNK_DATA) {
            status = consume_body(parser, bytes, size, &i);
            if (status != OH_OK) {
                return status;
            }
            continue;
        }

        unsigned char c = bytes[i];

        if (parser->line_cr) {
            status = complete_line(parser, c, &i);
            if (status != OH_OK) {
                return status;
            }
            continue;
        }

        if (c == '\r') {
            /* Counting the CR now keeps bytes_consumed exact when feed ends
             * before the LF arrives. */
            parser->line_cr = 1;
            parser->cr_offset = parser->bytes_consumed;
            parser->bytes_consumed++;
            i++;
            continue;
        }
        if (c == '\n') {
            return fail(parser, OH_SYNTAX_ERROR, parser->bytes_consumed);
        }

        switch (state) {
        case OH_STATE_REQUEST_LINE:
            status = process_request_byte(parser, c);
            break;
        case OH_STATE_HEADERS:
        case OH_STATE_TRAILERS:
            status = process_header_byte(parser, c);
            break;
        case OH_STATE_CHUNK_SIZE:
            status = process_chunk_size_byte(parser, c);
            break;
        default:
            /* Data-CRLF and other non-line states accept no plain byte. */
            return fail(parser, OH_SYNTAX_ERROR, parser->bytes_consumed);
        }
        if (status != OH_OK) {
            return status;
        }
        parser->bytes_consumed++;
        i++;
    }

    return OH_OK;
}

enum oh_status oh_parser_finish(struct oh_parser *parser)
{
    if (parser == NULL) {
        return OH_INVALID_ARGUMENT;
    }
    if (parser->state == OH_STATE_FAILED) {
        return parser->error.code;
    }
    if (parser->state == OH_STATE_COMPLETE) {
        return OH_OK;
    }
    return OH_INCOMPLETE;
}

void oh_parser_reset(struct oh_parser *parser)
{
    if (parser == NULL) {
        return;
    }
    reset_message(parser);
    parser->state = OH_STATE_COMPLETE;
    parser->error.code = OH_OK;
    parser->error.offset = 0;
    parser->bytes_consumed = 0;
}

enum oh_status oh_parser_error(const struct oh_parser *parser,
                               struct oh_error *out_error)
{
    if (parser == NULL || out_error == NULL) {
        return OH_INVALID_ARGUMENT;
    }
    if (parser->state == OH_STATE_FAILED) {
        *out_error = parser->error;
    } else {
        out_error->code = OH_OK;
        out_error->offset = parser->bytes_consumed;
    }
    return OH_OK;
}

uint64_t oh_parser_bytes_consumed(const struct oh_parser *parser)
{
    return parser == NULL ? 0 : parser->bytes_consumed;
}
