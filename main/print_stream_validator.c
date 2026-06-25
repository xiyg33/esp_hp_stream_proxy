#include "print_stream_validator.h"

#include <string.h>

static const char *const s_http_prefixes[] = {
    "GET ",
    "POST ",
    "PUT ",
    "DELETE ",
    "HEAD ",
    "OPTIONS ",
    "PATCH ",
    "CONNECT ",
    "TRACE ",
    "HTTP/",
    "PRI * HTTP/2.0",
};

static bool bytes_start_with(const uint8_t *data, size_t len, const char *prefix)
{
    const size_t prefix_len = strlen(prefix);
    return len >= prefix_len && memcmp(data, prefix, prefix_len) == 0;
}

static bool bytes_are_prefix_of(const uint8_t *data, size_t len, const char *prefix)
{
    const size_t prefix_len = strlen(prefix);
    return len < prefix_len && memcmp(data, prefix, len) == 0;
}

print_stream_probe_result_t print_stream_probe(const uint8_t *data, size_t len, bool final)
{
    if (data == NULL || len == 0) {
        return final ? PRINT_STREAM_PROBE_ALLOWED : PRINT_STREAM_PROBE_NEED_MORE;
    }

    bool partial_http_match = false;
    for (size_t i = 0; i < sizeof(s_http_prefixes) / sizeof(s_http_prefixes[0]); i++) {
        if (bytes_start_with(data, len, s_http_prefixes[i])) {
            return PRINT_STREAM_PROBE_REJECT_HTTP;
        }
        partial_http_match = partial_http_match || bytes_are_prefix_of(data, len, s_http_prefixes[i]);
    }

    if (len >= 2 && data[0] == 0x16 && data[1] == 0x03) {
        return PRINT_STREAM_PROBE_REJECT_TLS;
    }
    if (len == 1 && data[0] == 0x16 && !final) {
        return PRINT_STREAM_PROBE_NEED_MORE;
    }
    if (partial_http_match && !final) {
        return PRINT_STREAM_PROBE_NEED_MORE;
    }
    return PRINT_STREAM_PROBE_ALLOWED;
}

const char *print_stream_reject_reason(print_stream_probe_result_t result)
{
    switch (result) {
    case PRINT_STREAM_PROBE_REJECT_HTTP:
        return "Rejected HTTP/IPP data sent to RAW TCP 9100";
    case PRINT_STREAM_PROBE_REJECT_TLS:
        return "Rejected TLS data sent to RAW TCP 9100";
    default:
        return "";
    }
}
