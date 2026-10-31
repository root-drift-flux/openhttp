#include <cstddef>
#include <cstdio>
#include <cstring>
#include <stdint.h>

#include <openhttp.h>

namespace {

struct seen {
    int requests;
    int headers;
    int messages;
    std::size_t body_bytes;
    uint64_t content_length;
};

} // namespace

extern "C" {

static oh_status on_request(void *context, const char *method,
                            std::size_t method_len, const char *target,
                            std::size_t target_len, const char *version,
                            std::size_t version_len)
{
    seen *s = static_cast<seen *>(context);
    (void)target;
    (void)target_len;
    (void)version;
    (void)version_len;
    if (method_len == 4 && std::memcmp(method, "POST", 4) == 0) {
        s->requests++;
    }
    return OH_OK;
}

static oh_status on_header(void *context, const char *name,
                           std::size_t name_len, const char *value,
                           std::size_t value_len)
{
    seen *s = static_cast<seen *>(context);
    (void)name;
    (void)name_len;
    (void)value;
    (void)value_len;
    s->headers++;
    return OH_OK;
}

static oh_status on_headers_complete(void *context, uint64_t content_length,
                                     int chunked)
{
    seen *s = static_cast<seen *>(context);
    s->content_length = content_length;
    (void)chunked;
    return OH_OK;
}

static oh_status on_body(void *context, const char *data, std::size_t len)
{
    seen *s = static_cast<seen *>(context);
    (void)data;
    s->body_bytes += len;
    return OH_OK;
}

static oh_status on_message_complete(void *context)
{
    seen *s = static_cast<seen *>(context);
    s->messages++;
    return OH_OK;
}

} // extern "C"

int main()
{
    static const char request[] =
        "POST /consumer HTTP/1.1\r\nHost: example\r\nContent-Length: 3\r\n\r\n"
        "abc";
    seen s = { 0, 0, 0, 0, 0 };

    oh_callbacks callbacks = {};
    callbacks.on_request = on_request;
    callbacks.on_header = on_header;
    callbacks.on_headers_complete = on_headers_complete;
    callbacks.on_body = on_body;
    callbacks.on_message_complete = on_message_complete;
    callbacks.context = &s;

    oh_parser *parser = nullptr;
    if (oh_parser_create(nullptr, &callbacks, nullptr, &parser, nullptr) !=
        OH_OK) {
        return 1;
    }
    const bool failed =
        oh_parser_feed(parser, request, sizeof(request) - 1) != OH_OK ||
        oh_parser_finish(parser) != OH_OK || s.requests != 1 ||
        s.headers != 2 || s.messages != 1 || s.body_bytes != 3 ||
        s.content_length != 3 ||
        oh_parser_bytes_consumed(parser) != sizeof(request) - 1;
    oh_parser_destroy(parser);
    if (failed) {
        std::fprintf(stderr, "openhttp C++ consumer failed\n");
        return 1;
    }
    std::puts("openhttp C++ consumer ok");
    return 0;
}
