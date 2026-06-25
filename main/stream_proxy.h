#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    bool active;
    bool fin_received;
    uint32_t job_id;
    uint64_t tcp_bytes_received;
    uint64_t usb_bytes_sent;
    uint32_t buffered_bytes;
    uint32_t buffer_capacity_bytes;
    uint32_t receive_rate_bps;
    uint32_t usb_send_rate_bps;
    uint32_t receive_idle_ms;
    uint32_t rejected_connections;
    uint32_t completed_jobs;
    uint32_t aborted_jobs;
    uint32_t minimum_free_heap_bytes;
    uint32_t minimum_internal_heap_bytes;
    uint32_t minimum_psram_free_bytes;
    uint32_t free_block_count;
    uint32_t receiving_block_count;
    uint32_t queued_block_count;
    uint32_t sending_block_count;
    uint32_t block_owner_errors;
    uint32_t crc_failures;
    uint32_t guard_failures;
    uint32_t sequence_failures;
    bool byte_count_match;
    bool fault_latched;
    uint32_t fault_job_id;
    uint64_t fault_stream_offset;
    int32_t fault_block_index;
    uint32_t fault_block_sequence;
    uint32_t fault_expected_crc32;
    uint32_t fault_actual_crc32;
    uint32_t fault_usb_requested_bytes;
    uint32_t fault_usb_actual_bytes;
    bool usb_reset_attempted;
    int32_t usb_reset_result;
    bool printer_recovery_required;
    bool printer_recovery_attempted;
    int32_t printer_recovery_result;
    char peer_address[48];
    char stream_state[40];
    char printer_wait_reason[96];
    char last_abort_reason[96];
    char fault_reason[96];
    char fault_usb_status[32];
    char printer_recovery_state[32];
} stream_proxy_status_t;

esp_err_t stream_proxy_start(void);
void stream_proxy_get_status(stream_proxy_status_t *status);
esp_err_t stream_proxy_cancel(uint32_t job_id);
