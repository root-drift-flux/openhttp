#include <stdio.h>
#include <string.h>

#include <openhttp.h>

struct seen {
    int requests;
    int headers;
    int messages;
    size_t body_bytes;
    uint64_t content_length;
};

static enum oh_status on_request(void *context, const char *method,
                                 size_t method_len, const char *target,
                                 size_t target_len, const char *version,
                                 size_t version_len)
{
    struct seen *s = context;
    (void)target;
    (void)target_len;
    (void)version;
    (void)version_len;
    if (method_len == 4 && memcmp(method, "POST", 4) == 0) {
        s->requests++;
    }
    return OH_OK;
}

static enum oh_status on_header(void *context, const char *name,
                                size_t name_len, const char *value,
                                size_t value_len)
{
    struct seen *s = context;
    (void)name;
    (void)name_len;
    (void)value;
    (void)value_len;
    s->headers++;
    return OH_OK;
}

static enum oh_status on_headers_complete(void *context,
                                          uint64_t content_length, int chunked)
{
    struct seen *s = context;
    s->content_length = content_length;
    (void)chunked;
    return OH_OK;
}

static enum oh_status on_body(void *context, const char *data, size_t len)
{
    struct seen *s = context;
    (void)data;
    s->body_bytes += len;
    return OH_OK;
}

static enum oh_status on_message_complete(void *context)
{
    struct seen *s = context;
    s->messages++;
    return OH_OK;
}

int main(void)
{
    static const char request[] =
        "POST /consumer HTTP/1.1\r\nHost: example\r\nContent-Length: 3\r\n\r\n"
        "abc";
    struct seen s;
    memset(&s, 0, sizeof(s));

    struct oh_callbacks callbacks;
    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.on_request = on_request;
    callbacks.on_header = on_header;
    callbacks.on_headers_complete = on_headers_complete;
    callbacks.on_body = on_body;
    callbacks.on_message_complete = on_message_complete;
    callbacks.context = &s;

    struct oh_parser *parser = NULL;
    if (oh_parser_create(NULL, &callbacks, NULL, &parser, NULL) != OH_OK) {
        return 1;
    }
    int failed =
        oh_parser_feed(parser, request, sizeof(request) - 1) != OH_OK ||
        oh_parser_finish(parser) != OH_OK || s.requests != 1 ||
        s.headers != 2 || s.messages != 1 || s.body_bytes != 3 ||
        s.content_length != 3 ||
        oh_parser_bytes_consumed(parser) != sizeof(request) - 1;
    oh_parser_destroy(parser);
    if (failed) {
        fprintf(stderr, "openhttp C consumer failed\n");
        return 1;
    }
    puts("openhttp C consumer ok");
    return 0;
}
