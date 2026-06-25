#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    PRINT_STREAM_PROBE_NEED_MORE = 0,
    PRINT_STREAM_PROBE_ALLOWED,
    PRINT_STREAM_PROBE_REJECT_HTTP,
    PRINT_STREAM_PROBE_REJECT_TLS,
} print_stream_probe_result_t;

print_stream_probe_result_t print_stream_probe(const uint8_t *data, size_t len, bool final);
const char *print_stream_reject_reason(print_stream_probe_result_t result);
