#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "openhttp.h"

/*
 * libFuzzer harness. The first bytes select small limits and an optional
 * callback abort point. The remaining bytes are the request stream, and a
 * chunk schedule derived from the input decides how it is fed.
 *
 * Each input is parsed twice: once with the whole stream in a single feed and
 * once with the scheduled chunks. Both runs must agree on the final status,
 * error code, error offset, consumed count, and the number of non-body
 * callbacks and body bytes. The harness writes no files.
 */

#define FUZZ_CHECK(condition)                                               \
    do {                                                                    \
        if (!(condition)) {                                                 \
            fprintf(stderr, "fuzz check failed: %s at %s:%d\n", #condition, \
                    __FILE__, __LINE__);                                    \
            abort();                                                        \
        }                                                                   \
    } while (0)

struct run_state {
    size_t structural_calls;
    size_t abort_at;
    size_t requests;
    size_t headers;
    size_t headers_complete;
    size_t trailers;
    size_t messages;
    uint64_t body_bytes;
    size_t body_calls;
};

static enum oh_status count_structural(struct run_state *state)
{
    state->structural_calls++;
    if (state->abort_at != 0 && state->structural_calls == state->abort_at) {
        return OH_ABORTED;
    }
    return OH_OK;
}

static enum oh_status cb_request(void *context, const char *method,
                                 size_t method_len, const char *target,
                                 size_t target_len, const char *version,
                                 size_t version_len)
{
    struct run_state *state = context;
    FUZZ_CHECK(method != NULL && target != NULL && version != NULL);
    FUZZ_CHECK(method_len > 0 && target_len > 0 && version_len == 8);
    state->requests++;
    return count_structural(state);
}

static enum oh_status cb_header(void *context, const char *name,
                                size_t name_len, const char *value,
                                size_t value_len)
{
    struct run_state *state = context;
    FUZZ_CHECK(name != NULL && name_len > 0);
    FUZZ_CHECK(value != NULL || value_len == 0);
    state->headers++;
    return count_structural(state);
}

static enum oh_status cb_headers_complete(void *context,
                                          uint64_t content_length, int chunked)
{
    struct run_state *state = context;
    FUZZ_CHECK(!(chunked && content_length != 0));
    state->headers_complete++;
    return count_structural(state);
}

static enum oh_status cb_body(void *context, const char *data, size_t len)
{
    struct run_state *state = context;
    FUZZ_CHECK(data != NULL && len > 0);
    state->body_bytes += (uint64_t)len;
    state->body_calls++;
    return OH_OK;
}

static enum oh_status cb_trailer(void *context, const char *name,
                                 size_t name_len, const char *value,
                                 size_t value_len)
{
    struct run_state *state = context;
    FUZZ_CHECK(name != NULL && name_len > 0);
    FUZZ_CHECK(value != NULL || value_len == 0);
    state->trailers++;
    return count_structural(state);
}

static enum oh_status cb_message_complete(void *context)
{
    struct run_state *state = context;
    state->messages++;
    return count_structural(state);
}

struct run_result {
    enum oh_status feed_status;
    enum oh_status finish_status;
    struct oh_error error;
    uint64_t consumed;
    struct run_state state;
};

static void check_run_invariants(const struct run_result *result, size_t total)
{
    FUZZ_CHECK(result->consumed <= total);
    FUZZ_CHECK(result->error.offset == result->consumed);
    if (result->feed_status == OH_OK) {
        FUZZ_CHECK(result->error.code == OH_OK);
        FUZZ_CHECK(result->consumed == total);
    } else {
        FUZZ_CHECK(result->error.code == result->feed_status);
        FUZZ_CHECK(result->error.code != OH_OK);
    }
    if (result->feed_status == OH_OK && result->finish_status == OH_OK) {
        /* A cleanly finished stream has no open message. */
        FUZZ_CHECK(result->state.messages == result->state.requests);
    }
}

static struct run_result run_parser(const struct oh_options *options,
                                    const uint8_t *data, size_t size,
                                    const size_t *cuts, size_t cut_count,
                                    size_t abort_at)
{
    struct run_result result;
    memset(&result, 0, sizeof(result));
    result.state.abort_at = abort_at;

    struct oh_callbacks callbacks = {
        .on_request = cb_request,
        .on_header = cb_header,
        .on_headers_complete = cb_headers_complete,
        .on_body = cb_body,
        .on_message_complete = cb_message_complete,
        .on_trailer = cb_trailer,
    };
    struct oh_parser *parser = NULL;
    struct oh_error create_error;
    enum oh_status create_status = oh_parser_create(
        options, &callbacks, &result.state, &parser, &create_error);
    FUZZ_CHECK(create_status == OH_OK && parser != NULL);

    size_t pos = 0;
    result.feed_status = OH_OK;
    for (size_t i = 0; i <= cut_count && pos < size; i++) {
        size_t piece = size - pos;
        if (i < cut_count && cuts[i] < piece) {
            piece = cuts[i];
        }
        if (piece == 0) {
            continue;
        }
        result.feed_status = oh_parser_feed(parser, data + pos, piece);
        pos += piece;
        if (result.feed_status != OH_OK) {
            break;
        }
    }
    if (size == 0) {
        result.feed_status = oh_parser_feed(parser, NULL, 0);
    }

    /* Repeated feed after failure must keep the same status. */
    if (result.feed_status != OH_OK) {
        FUZZ_CHECK(oh_parser_feed(parser, "x", 1) == result.feed_status);
    }

    result.finish_status = oh_parser_finish(parser);
    if (result.feed_status != OH_OK) {
        FUZZ_CHECK(result.finish_status == result.feed_status);
    }
    FUZZ_CHECK(oh_parser_error(parser, &result.error) == OH_OK);
    result.consumed = oh_parser_bytes_consumed(parser);
    check_run_invariants(&result, size);

    oh_parser_destroy(parser);
    return result;
}

static uint32_t take_u32_option(const uint8_t *data, size_t size, size_t *pos,
                                uint32_t max_value)
{
    if (*pos >= size) {
        return 0;
    }
    return (uint32_t)data[(*pos)++] % (max_value + 1);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    /* Limits are kept small so the fuzzer reaches limit boundaries quickly. */
    size_t pos = 0;
    struct oh_options options;
    memset(&options, 0, sizeof(options));
    options.max_request_line = take_u32_option(data, size, &pos, 96);
    options.max_header_line = take_u32_option(data, size, &pos, 96);
    options.max_header_count = take_u32_option(data, size, &pos, 8);
    options.max_total_header_bytes = take_u32_option(data, size, &pos, 400);
    options.max_body_bytes = take_u32_option(data, size, &pos, 64);
    size_t abort_at = take_u32_option(data, size, &pos, 12);

    const uint8_t *stream = data + pos;
    size_t stream_size = size - pos;

    /* Chunk schedule: each byte is a cut length of 1..32 bytes. */
    size_t cuts[256];
    size_t cut_count = 0;
    size_t schedule_end = stream_size < 256 ? stream_size : 256;
    for (size_t i = 0; i < schedule_end && cut_count < 256; i++) {
        cuts[cut_count++] = (size_t)(stream[i] % 32) + 1;
    }

    struct run_result whole =
        run_parser(&options, stream, stream_size, NULL, 0, (size_t)abort_at);
    struct run_result split = run_parser(&options, stream, stream_size, cuts,
                                         cut_count, (size_t)abort_at);

    /* Split invariance: the chunking must not change the outcome. */
    FUZZ_CHECK(whole.feed_status == split.feed_status);
    FUZZ_CHECK(whole.finish_status == split.finish_status);
    FUZZ_CHECK(whole.error.code == split.error.code);
    FUZZ_CHECK(whole.consumed == split.consumed);
    FUZZ_CHECK(whole.state.requests == split.state.requests);
    FUZZ_CHECK(whole.state.headers == split.state.headers);
    FUZZ_CHECK(whole.state.headers_complete == split.state.headers_complete);
    FUZZ_CHECK(whole.state.trailers == split.state.trailers);
    FUZZ_CHECK(whole.state.messages == split.state.messages);
    FUZZ_CHECK(whole.state.body_bytes == split.state.body_bytes);
    return 0;
}
