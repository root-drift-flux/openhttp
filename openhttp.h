#ifndef OPENHTTP_H
#define OPENHTTP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque incremental HTTP/1.1 request parser. */
struct oh_parser;

enum oh_status {
    OH_OK = 0,
    OH_INCOMPLETE = 1,
    OH_INVALID_ARGUMENT = -1,
    OH_OUT_OF_MEMORY = -2,
    OH_SYNTAX_ERROR = -3,
    OH_LIMIT_EXCEEDED = -4,
    OH_ABORTED = -5
};

struct oh_error {
    enum oh_status code;
    uint64_t offset; /* Zero-based absolute input stream byte offset. */
};

struct oh_options {
    uint32_t max_request_line; /* Bytes excluding CRLF; 0 = default. */
    /* Header, trailer and chunk-size lines, bytes excluding CRLF. */
    uint32_t max_header_line;        /* 0 = default. */
    uint32_t max_header_count;       /* Headers and trailers; 0 = default. */
    uint64_t max_total_header_bytes; /* Bytes; 0 = default. */
    uint64_t max_body_bytes;         /* 0 = default; UINT64_MAX = unlimited. */
};

/*
 * Callback slices are borrowed for the duration of the call only. Strings are
 * not NUL-terminated and lengths are exact. Returning OH_OK continues;
 * returning any other value is treated as OH_ABORTED.
 */
typedef enum oh_status (*oh_request_fn)(void *context, const char *method,
                                        size_t method_len, const char *target,
                                        size_t target_len, const char *version,
                                        size_t version_len);

typedef enum oh_status (*oh_header_fn)(void *context, const char *name,
                                       size_t name_len, const char *value,
                                       size_t value_len);

typedef enum oh_status (*oh_headers_complete_fn)(void *context,
                                                 uint64_t content_length,
                                                 int chunked);

typedef enum oh_status (*oh_body_fn)(void *context, const char *data,
                                     size_t len);

typedef enum oh_status (*oh_message_complete_fn)(void *context);

struct oh_callbacks {
    oh_request_fn on_request;                   /* Required. */
    oh_header_fn on_header;                     /* Optional. */
    oh_headers_complete_fn on_headers_complete; /* Required. */
    oh_body_fn on_body;                         /* Optional. */
    oh_message_complete_fn on_message_complete; /* Required. */
    oh_header_fn on_trailer;                    /* Optional. */
    void *context; /* Used when the create context argument is NULL. */
};

/*
 * Caller duties, which the parser does not perform:
 *
 * Host. The parser does not check the Host header field. RFC 9112 section 3.2
 * requires a server to answer 400 (Bad Request) to an HTTP/1.1 request that
 * has no Host field, more than one Host field, or a Host field with an invalid
 * value. The parser only frames messages, so the caller must make this check
 * in on_header or on_headers_complete before it acts on the request.
 *
 * Trailers. Trailer fields arrive after the body and are delivered only
 * through on_trailer. They must not be merged into the header fields, because
 * a field that arrives after the body must not change a decision made from the
 * headers.
 *
 * Target. The request target is passed through as received. It is not
 * percent-decoded, normalized, or checked against a path rule.
 */

/* Returns a stable string; unknown status values return "unknown status". */
const char *oh_status_string(enum oh_status status);

/*
 * Creates a parser and copies options and callbacks. options may be NULL for
 * defaults. out_parser must be non-NULL; out_error may be NULL. Required
 * callbacks must be non-NULL. On failure *out_parser is NULL, out_error (when
 * non-NULL) records the failure, and no memory is leaked. The callback context
 * is the context argument when non-NULL, otherwise callbacks->context.
 */
enum oh_status oh_parser_create(const struct oh_options *options,
                                const struct oh_callbacks *callbacks,
                                void *context, struct oh_parser **out_parser,
                                struct oh_error *out_error);

/*
 * Frees the parser. Passing NULL is allowed. Must not be called from inside a
 * callback of the same parser (see oh_parser_feed).
 */
void oh_parser_destroy(struct oh_parser *parser);

/*
 * Consumes input in order and invokes callbacks synchronously. data may be
 * NULL only when size is 0. Returns OH_OK when all bytes are consumed, or the
 * recorded failure status. After a failure, further feed calls return the
 * same failure until reset or destroy. Invalid arguments do not change state.
 * Body bytes can be delivered through on_body before a later syntax error in
 * the same message is found, so after an error the caller must discard the
 * message and everything it received for it.
 *
 * Calling oh_parser_feed, oh_parser_reset or oh_parser_destroy on the same
 * parser from inside a callback is unsupported. Calling oh_parser_destroy from
 * a callback is a use after free, because the parser is still running when the
 * callback returns.
 */
enum oh_status oh_parser_feed(struct oh_parser *parser, const void *data,
                              size_t size);

/*
 * Returns OH_OK when between messages, OH_INCOMPLETE when a message or line is
 * unfinished, or the stored failure status when the parser has failed.
 * Returns OH_INVALID_ARGUMENT when parser is NULL.
 */
enum oh_status oh_parser_finish(struct oh_parser *parser);

/*
 * Restores the initial state and resets the stream offset and error. Retains
 * buffers, options, callbacks, and context. Passing NULL is allowed. Calling
 * reset from inside a callback is unsupported (see oh_parser_feed).
 */
void oh_parser_reset(struct oh_parser *parser);

/*
 * Returns OH_OK and writes the recorded error, or OH_INVALID_ARGUMENT when
 * parser or out_error is NULL. When the parser has not failed, out_error
 * receives OH_OK and the bytes consumed so far.
 */
enum oh_status oh_parser_error(const struct oh_parser *parser,
                               struct oh_error *out_error);

/* Returns the bytes consumed so far, or 0 when parser is NULL. */
uint64_t oh_parser_bytes_consumed(const struct oh_parser *parser);

#ifdef __cplusplus
}
#endif

#endif
