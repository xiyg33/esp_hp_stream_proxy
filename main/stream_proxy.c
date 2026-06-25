#include "stream_proxy.h"

#include <errno.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "esp_crc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/tcp.h"

#include "app_config.h"
#include "print_stream_validator.h"
#include "usb_printer.h"

static const char *TAG = "stream_proxy";

#define STREAM_GUARD_SIZE 16
#define STREAM_BLOCK_ALLOCATION_SIZE \
    (STREAM_GUARD_SIZE + APP_STREAM_BLOCK_SIZE + STREAM_GUARD_SIZE)

static const uint8_t s_head_guard[STREAM_GUARD_SIZE] = {
    0x53, 0x54, 0x52, 0x4d, 0xa5, 0x5a, 0xc3, 0x3c,
    0x96, 0x69, 0xf0, 0x0f, 0x12, 0x21, 0x78, 0x87,
};
static const uint8_t s_tail_guard[STREAM_GUARD_SIZE] = {
    0x87, 0x78, 0x21, 0x12, 0x0f, 0xf0, 0x69, 0x96,
    0x3c, 0xc3, 0x5a, 0xa5, 0x4d, 0x52, 0x54, 0x53,
};

typedef enum {
    STREAM_MSG_DATA,
    STREAM_MSG_EOF,
    STREAM_MSG_ABORT,
} stream_msg_type_t;

typedef enum {
    BLOCK_OWNER_FREE,
    BLOCK_OWNER_RECEIVING,
    BLOCK_OWNER_QUEUED,
    BLOCK_OWNER_SENDING,
} stream_block_owner_t;

typedef struct {
    uint8_t *allocation;
    uint8_t *payload;
    stream_block_owner_t owner;
    uint32_t job_id;
    uint32_t sequence;
    uint64_t stream_offset;
    size_t length;
    uint32_t crc32;
} stream_block_t;

typedef struct {
    stream_msg_type_t type;
    uint32_t job_id;
    uint8_t block_index;
    uint32_t block_sequence;
    size_t length;
} stream_msg_t;

typedef struct {
    int socket_fd;
    uint32_t job_id;
} stream_session_t;

typedef struct {
    uint32_t job_id;
    bool completed;
    char reason[96];
} stream_terminal_t;

static SemaphoreHandle_t s_lock;
static QueueHandle_t s_free_blocks;
static QueueHandle_t s_stream_queue;
static QueueHandle_t s_session_queue;
static QueueHandle_t s_terminal_queue;
static stream_block_t s_blocks[APP_STREAM_BLOCK_COUNT];
static stream_proxy_status_t s_status;
static int s_active_socket = -1;
static uint32_t s_next_job_id = 1;
static atomic_bool s_abort_requested;
static bool s_current_fault_latched;

static uint32_t rate_bps(uint64_t bytes, int64_t elapsed_us)
{
    if (elapsed_us <= 0) {
        return 0;
    }
    const uint64_t rate = bytes * 1000000ULL / (uint64_t)elapsed_us;
    return rate > UINT32_MAX ? UINT32_MAX : (uint32_t)rate;
}

static void request_abort(const char *reason, bool close_socket);

static void refresh_block_counts_locked(void)
{
    s_status.free_block_count = 0;
    s_status.receiving_block_count = 0;
    s_status.queued_block_count = 0;
    s_status.sending_block_count = 0;
    for (uint32_t i = 0; i < APP_STREAM_BLOCK_COUNT; i++) {
        switch (s_blocks[i].owner) {
        case BLOCK_OWNER_FREE:
            s_status.free_block_count++;
            break;
        case BLOCK_OWNER_RECEIVING:
            s_status.receiving_block_count++;
            break;
        case BLOCK_OWNER_QUEUED:
            s_status.queued_block_count++;
            break;
        case BLOCK_OWNER_SENDING:
            s_status.sending_block_count++;
            break;
        }
    }
}

static void latch_fault_locked(const char *reason, uint64_t stream_offset,
                               int32_t block_index, uint32_t block_sequence,
                               uint32_t expected_crc, uint32_t actual_crc,
                               const usb_printer_write_result_t *usb_result)
{
    if (s_current_fault_latched) {
        return;
    }
    s_current_fault_latched = true;
    s_status.fault_latched = true;
    s_status.fault_job_id = s_status.job_id;
    s_status.fault_stream_offset = stream_offset;
    s_status.fault_block_index = block_index;
    s_status.fault_block_sequence = block_sequence;
    s_status.fault_expected_crc32 = expected_crc;
    s_status.fault_actual_crc32 = actual_crc;
    s_status.fault_usb_requested_bytes =
        usb_result != NULL ? (uint32_t)usb_result->requested_bytes : 0;
    s_status.fault_usb_actual_bytes =
        usb_result != NULL ? (uint32_t)usb_result->actual_bytes : 0;
    s_status.usb_reset_attempted = usb_result != NULL && usb_result->reset_attempted;
    s_status.usb_reset_result =
        usb_result != NULL ? usb_result->reset_result : ESP_OK;
    snprintf(s_status.fault_reason, sizeof(s_status.fault_reason), "%s",
             reason != NULL ? reason : "stream_fault");
    snprintf(s_status.fault_usb_status, sizeof(s_status.fault_usb_status), "%s",
             usb_result == NULL
                 ? "not_applicable"
                 : (usb_result->transfer_submitted
                        ? usb_printer_transfer_status_name(usb_result->transfer_status)
                        : "not_submitted"));
}

static void latch_fault(const char *reason, uint64_t stream_offset,
                        int32_t block_index, uint32_t block_sequence,
                        uint32_t expected_crc, uint32_t actual_crc,
                        const usb_printer_write_result_t *usb_result)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        latch_fault_locked(reason, stream_offset, block_index, block_sequence,
                           expected_crc, actual_crc, usb_result);
        xSemaphoreGive(s_lock);
    }
}

static void write_guards(stream_block_t *block)
{
    memcpy(block->allocation, s_head_guard, STREAM_GUARD_SIZE);
    memcpy(block->payload + APP_STREAM_BLOCK_SIZE, s_tail_guard, STREAM_GUARD_SIZE);
}

static bool guards_valid(const stream_block_t *block)
{
    return memcmp(block->allocation, s_head_guard, STREAM_GUARD_SIZE) == 0 &&
           memcmp(block->payload + APP_STREAM_BLOCK_SIZE,
                  s_tail_guard, STREAM_GUARD_SIZE) == 0;
}

static bool transition_block(uint8_t index, stream_block_owner_t expected,
                             stream_block_owner_t next)
{
    bool valid = false;
    uint64_t offset = 0;
    uint32_t sequence = 0;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        if (index < APP_STREAM_BLOCK_COUNT) {
            offset = s_blocks[index].stream_offset;
            sequence = s_blocks[index].sequence;
        }
        if (index < APP_STREAM_BLOCK_COUNT && s_blocks[index].owner == expected) {
            s_blocks[index].owner = next;
            valid = true;
        } else {
            s_status.block_owner_errors++;
            latch_fault_locked("block_owner_error", offset,
                               index < APP_STREAM_BLOCK_COUNT ? index : -1,
                               sequence, 0, 0, NULL);
        }
        refresh_block_counts_locked();
        xSemaphoreGive(s_lock);
    }
    if (!valid) {
        request_abort("block_owner_error", true);
    }
    return valid;
}

static void record_integrity_fault(const char *reason, int32_t index,
                                   uint32_t sequence, uint64_t offset,
                                   uint32_t expected_crc, uint32_t actual_crc)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        if (strcmp(reason, "crc_mismatch") == 0) {
            s_status.crc_failures++;
        } else if (strcmp(reason, "guard_corruption") == 0) {
            s_status.guard_failures++;
        } else {
            s_status.sequence_failures++;
        }
        latch_fault_locked(reason, offset, index, sequence,
                           expected_crc, actual_crc, NULL);
        xSemaphoreGive(s_lock);
    }
    request_abort(reason, true);
}

static void update_current_fault_reset(bool attempted, esp_err_t result)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        if (s_current_fault_latched && s_status.fault_job_id == s_status.job_id) {
            s_status.usb_reset_attempted = attempted;
            s_status.usb_reset_result = result;
        }
        xSemaphoreGive(s_lock);
    }
}

static void update_printer_recovery(bool required, bool attempted,
                                    esp_err_t result, const char *state)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        s_status.printer_recovery_required = required;
        s_status.printer_recovery_attempted = attempted;
        s_status.printer_recovery_result = result;
        snprintf(s_status.printer_recovery_state,
                 sizeof(s_status.printer_recovery_state), "%s",
                 state != NULL ? state : (required ? "required" : "clean"));
        xSemaphoreGive(s_lock);
    }
}

static bool printer_recovery_is_required(void)
{
    bool required = false;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        required = s_status.printer_recovery_required;
        xSemaphoreGive(s_lock);
    }
    return required;
}

static bool perform_printer_recovery(bool reset_already_attempted,
                                     esp_err_t prior_reset_result,
                                     bool cycle_port)
{
    update_printer_recovery(true, true, ESP_FAIL, "recovering");
    const esp_err_t reset_result =
        reset_already_attempted ? prior_reset_result : usb_printer_abort_output();
    update_current_fault_reset(true, reset_result);

    usb_printer_write_result_t purge_result = {0};
    const esp_err_t purge_err = usb_printer_purge_language(&purge_result);
    if (cycle_port) {
        const esp_err_t cycle_err = usb_printer_cycle_port();
        if (cycle_err == ESP_OK) {
            update_printer_recovery(true, true, ESP_OK, "waiting_reenumeration");
            return true;
        }
        update_printer_recovery(true, true, cycle_err, "port_cycle_failed");
        return false;
    }
    if (purge_err == ESP_OK) {
        update_printer_recovery(false, true, ESP_OK, "clean");
        vTaskDelay(pdMS_TO_TICKS(APP_USB_LANGUAGE_PURGE_DELAY_MS));
        return true;
    }

    update_printer_recovery(true, true, purge_err, "purge_failed");
    return false;
}

static void set_state(const char *state, const char *wait_reason)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        if (state != NULL) {
            snprintf(s_status.stream_state, sizeof(s_status.stream_state), "%s", state);
        }
        snprintf(s_status.printer_wait_reason, sizeof(s_status.printer_wait_reason), "%s",
                 wait_reason != NULL ? wait_reason : "");
        xSemaphoreGive(s_lock);
    }
}

static void set_buffered_delta(int32_t delta)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        if (delta >= 0) {
            s_status.buffered_bytes += (uint32_t)delta;
        } else {
            const uint32_t amount = (uint32_t)(-delta);
            s_status.buffered_bytes =
                s_status.buffered_bytes > amount ? s_status.buffered_bytes - amount : 0;
        }
        xSemaphoreGive(s_lock);
    }
}

static void release_block(uint8_t index, stream_block_owner_t expected,
                          size_t buffered_length)
{
    if (!transition_block(index, expected, BLOCK_OWNER_FREE)) {
        return;
    }
    if (buffered_length > 0) {
        set_buffered_delta(-(int32_t)buffered_length);
    }
    s_blocks[index].job_id = 0;
    s_blocks[index].sequence = 0;
    s_blocks[index].stream_offset = 0;
    s_blocks[index].length = 0;
    s_blocks[index].crc32 = 0;
    write_guards(&s_blocks[index]);
    if (xQueueSend(s_free_blocks, &index, pdMS_TO_TICKS(1000)) != pdTRUE) {
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
            s_status.block_owner_errors++;
            latch_fault_locked("free_block_queue_overflow", 0, index, 0, 0, 0, NULL);
            refresh_block_counts_locked();
            xSemaphoreGive(s_lock);
        }
        request_abort("free_block_queue_overflow", true);
    }
}

static void request_abort(const char *reason, bool close_socket)
{
    int socket_fd = -1;
    atomic_store(&s_abort_requested, true);
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        latch_fault_locked(reason, s_status.usb_bytes_sent, -1, 0, 0, 0, NULL);
        snprintf(s_status.last_abort_reason, sizeof(s_status.last_abort_reason), "%s",
                 reason != NULL ? reason : "stream_aborted");
        snprintf(s_status.stream_state, sizeof(s_status.stream_state), "aborting");
        s_status.printer_wait_reason[0] = '\0';
        socket_fd = s_active_socket;
        xSemaphoreGive(s_lock);
    }
    if (close_socket && socket_fd >= 0) {
        shutdown(socket_fd, SHUT_RDWR);
    }
}

static bool acquire_free_block(uint8_t *index)
{
    while (!atomic_load(&s_abort_requested)) {
        if (xQueueReceive(s_free_blocks, index, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (!transition_block(*index, BLOCK_OWNER_FREE, BLOCK_OWNER_RECEIVING)) {
                return false;
            }
            s_blocks[*index].job_id = 0;
            s_blocks[*index].sequence = 0;
            s_blocks[*index].stream_offset = 0;
            s_blocks[*index].length = 0;
            s_blocks[*index].crc32 = 0;
            write_guards(&s_blocks[*index]);
            return true;
        }
        set_state("backpressure", "PSRAM buffer full; TCP receive is paused");
    }
    return false;
}

static void enqueue_message(stream_msg_type_t type, uint32_t job_id, uint8_t index,
                            uint32_t block_sequence, size_t length)
{
    stream_msg_t message = {
        .type = type,
        .job_id = job_id,
        .block_index = index,
        .block_sequence = block_sequence,
        .length = length,
    };
    if (type == STREAM_MSG_DATA) {
        set_buffered_delta((int32_t)length);
    }
    xQueueSend(s_stream_queue, &message, portMAX_DELAY);
}

static void update_receive_progress(uint64_t bytes, uint64_t *sample_bytes,
                                    int64_t *sample_time_us)
{
    const int64_t now_us = esp_timer_get_time();
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        s_status.tcp_bytes_received = bytes;
        s_status.receive_idle_ms = 0;
        if (*sample_time_us == 0) {
            *sample_bytes = 0;
            *sample_time_us = now_us;
        }
        if (now_us - *sample_time_us >= 500000) {
            s_status.receive_rate_bps =
                rate_bps(bytes - *sample_bytes, now_us - *sample_time_us);
            *sample_bytes = bytes;
            *sample_time_us = now_us;
        }
        xSemaphoreGive(s_lock);
    }
}

static void update_receive_idle(int64_t socket_idle_us)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        s_status.receive_idle_ms =
            socket_idle_us > 0 ? (uint32_t)(socket_idle_us / 1000) : 0;
        xSemaphoreGive(s_lock);
    }
}

static void update_send_progress(uint64_t bytes, uint64_t *sample_bytes, int64_t *sample_time_us)
{
    const int64_t now_us = esp_timer_get_time();
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        s_status.usb_bytes_sent = bytes;
        if (*sample_time_us == 0) {
            *sample_bytes = 0;
            *sample_time_us = now_us;
        }
        if (now_us - *sample_time_us >= 500000) {
            s_status.usb_send_rate_bps =
                rate_bps(bytes - *sample_bytes, now_us - *sample_time_us);
            *sample_bytes = bytes;
            *sample_time_us = now_us;
        }
        xSemaphoreGive(s_lock);
    }
}

static const char *printer_wait_reason(const usb_printer_status_t *usb)
{
    if (!usb->host_initialized) {
        return "USB Host is not initialized";
    }
    if (!usb->connected) {
        return "USB printer is not connected";
    }
    if (!usb->supported) {
        return "USB printer protocol is not supported";
    }
    if (!usb->printer_selected) {
        return "Printer is not selected";
    }
    if (usb->paper_empty) {
        return "Printer is out of paper";
    }
    if (!usb->printer_not_error) {
        return "Printer reports an error";
    }
    return "Printer is not ready";
}

static const char *active_printer_fault_reason(const usb_printer_status_t *usb)
{
    if (!usb->host_initialized || !usb->connected) {
        return "printer_disconnected_during_job";
    }
    if (!usb->supported) {
        return "printer_unsupported_during_job";
    }
    if (usb->paper_empty) {
        return "printer_paper_or_jam_during_job";
    }
    if (!usb->printer_not_error) {
        return "printer_error_during_job";
    }
    if (!usb->printer_selected) {
        return "printer_unselected_during_job";
    }
    return "printer_not_ready_during_job";
}

static bool wait_for_printer(bool job_started, uint64_t stream_offset,
                             bool *recovery_done)
{
    while (!atomic_load(&s_abort_requested)) {
        usb_printer_status_t usb = {0};
        usb_printer_get_status(&usb);
        if (usb.ready) {
            if (printer_recovery_is_required()) {
                set_state("recovering_printer",
                          "Clearing an incomplete printer language job");
                if (!perform_printer_recovery(false, ESP_OK, false)) {
                    latch_fault("printer_recovery_failed", stream_offset,
                                -1, 0, 0, 0, NULL);
                    request_abort("printer_recovery_failed", true);
                    if (recovery_done != NULL) {
                        *recovery_done = true;
                    }
                    return false;
                }
            }
            set_state("streaming", NULL);
            return true;
        }
        if (job_started) {
            const char *reason = active_printer_fault_reason(&usb);
            latch_fault(reason, stream_offset, -1, 0, 0, 0, NULL);
            request_abort(reason, true);
            perform_printer_recovery(false, ESP_OK, true);
            if (recovery_done != NULL) {
                *recovery_done = true;
            }
            return false;
        }
        set_state("waiting_printer", printer_wait_reason(&usb));
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    return false;
}

static void send_terminal(uint32_t job_id, bool completed, const char *reason)
{
    stream_terminal_t terminal = {
        .job_id = job_id,
        .completed = completed,
    };
    snprintf(terminal.reason, sizeof(terminal.reason), "%s", reason != NULL ? reason : "");
    xQueueSend(s_terminal_queue, &terminal, portMAX_DELAY);
}

static void sender_task(void *arg)
{
    (void)arg;
    uint32_t current_job = 0;
    uint32_t expected_sequence = 0;
    uint64_t expected_offset = 0;
    uint64_t bytes_sent = 0;
    uint64_t sample_bytes = 0;
    int64_t sample_time_us = 0;
    bool usb_failure_recovery_done = false;

    while (true) {
        stream_msg_t message;
        xQueueReceive(s_stream_queue, &message, portMAX_DELAY);
        if (current_job == 0) {
            current_job = message.job_id;
            expected_sequence = 0;
            expected_offset = 0;
            bytes_sent = 0;
            sample_bytes = 0;
            sample_time_us = 0;
            usb_failure_recovery_done = false;
            usb_printer_set_active_job(current_job);
        }

        if (message.type == STREAM_MSG_DATA) {
            if (!transition_block(message.block_index, BLOCK_OWNER_QUEUED,
                                  BLOCK_OWNER_SENDING)) {
                continue;
            }
            stream_block_t *block = &s_blocks[message.block_index];
            bool valid = !atomic_load(&s_abort_requested);
            if (valid &&
                (message.job_id != current_job || block->job_id != current_job ||
                 message.block_sequence != block->sequence ||
                 block->sequence != expected_sequence ||
                 block->stream_offset != expected_offset ||
                 message.length != block->length ||
                 block->length == 0 || block->length > APP_STREAM_BLOCK_SIZE)) {
                record_integrity_fault("sequence_or_length_mismatch", message.block_index,
                                       block->sequence, block->stream_offset, 0, 0);
                valid = false;
            }
            if (valid && !guards_valid(block)) {
                record_integrity_fault("guard_corruption", message.block_index,
                                       block->sequence, block->stream_offset, 0, 0);
                valid = false;
            }
            if (valid) {
                const uint32_t actual_crc =
                    esp_crc32_le(0, block->payload, (uint32_t)block->length);
                if (actual_crc != block->crc32) {
                    record_integrity_fault("crc_mismatch", message.block_index,
                                           block->sequence, block->stream_offset,
                                           block->crc32, actual_crc);
                    valid = false;
                }
            }

            size_t offset = 0;
            while (valid && offset < block->length) {
                if (atomic_load(&s_abort_requested) ||
                    !wait_for_printer(bytes_sent > 0,
                                      block->stream_offset + offset,
                                      &usb_failure_recovery_done)) {
                    break;
                }
                const size_t remaining = block->length - offset;
                const size_t chunk =
                    remaining > APP_USB_WRITE_CHUNK_SIZE ? APP_USB_WRITE_CHUNK_SIZE : remaining;
                usb_printer_write_result_t write_result = {0};
                if (usb_printer_write(block->payload + offset, chunk, &write_result) != ESP_OK) {
                    const char *failure_reason = "usb_bulk_out_failed";
                    if (!write_result.transfer_submitted) {
                        usb_printer_status_t usb = {0};
                        usb_printer_get_status(&usb);
                        if (!usb.ready) {
                            failure_reason = active_printer_fault_reason(&usb);
                        }
                    }
                    if (!write_result.reset_attempted) {
                        write_result.reset_result = usb_printer_abort_output();
                        write_result.reset_attempted = true;
                    }
                    const size_t confirmed =
                        write_result.actual_bytes < chunk ? write_result.actual_bytes : chunk;
                    latch_fault(failure_reason,
                                block->stream_offset + offset + confirmed,
                                message.block_index, block->sequence,
                                block->crc32, block->crc32, &write_result);
                    usb_failure_recovery_done = true;
                    request_abort(failure_reason, true);
                    perform_printer_recovery(true, write_result.reset_result, true);
                    break;
                }
                offset += chunk;
                bytes_sent += chunk;
                update_send_progress(bytes_sent, &sample_bytes, &sample_time_us);
            }
            if (valid && offset == block->length &&
                !atomic_load(&s_abort_requested)) {
                expected_sequence++;
                expected_offset += block->length;
            }
            release_block(message.block_index, BLOCK_OWNER_SENDING, block->length);
            continue;
        }

        if (message.type == STREAM_MSG_EOF && !atomic_load(&s_abort_requested)) {
            bool current_fault = false;
            bool block_pool_drained = false;
            uint64_t tcp_bytes_received = 0;
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
                refresh_block_counts_locked();
                tcp_bytes_received = s_status.tcp_bytes_received;
                current_fault = s_current_fault_latched;
                block_pool_drained =
                    s_status.free_block_count == APP_STREAM_BLOCK_COUNT &&
                    s_status.receiving_block_count == 0 &&
                    s_status.queued_block_count == 0 &&
                    s_status.sending_block_count == 0;
                s_status.byte_count_match =
                    tcp_bytes_received == bytes_sent &&
                    expected_offset == bytes_sent;
                xSemaphoreGive(s_lock);
            }
            const bool complete =
                message.job_id == current_job &&
                message.block_sequence == expected_sequence &&
                tcp_bytes_received == bytes_sent &&
                expected_offset == bytes_sent &&
                block_pool_drained && !current_fault;
            if (complete) {
                usb_printer_set_active_job(0);
                set_state("completed", NULL);
                send_terminal(message.job_id, true, "tcp_fin_and_usb_drained");
            } else {
                const char *failure_reason = "byte_count_mismatch";
                if (message.block_sequence != expected_sequence) {
                    failure_reason = "eof_sequence_mismatch";
                    record_integrity_fault("eof_sequence_mismatch", -1,
                                           message.block_sequence, expected_offset,
                                           0, 0);
                } else if (!block_pool_drained) {
                    failure_reason = "block_pool_not_drained";
                    latch_fault(failure_reason, expected_offset, -1,
                                expected_sequence, 0, 0, NULL);
                    request_abort(failure_reason, true);
                } else {
                    latch_fault(failure_reason, expected_offset, -1,
                                expected_sequence, 0, 0, NULL);
                    request_abort(failure_reason, true);
                }
                if (bytes_sent > 0 && !usb_failure_recovery_done) {
                    perform_printer_recovery(false, ESP_OK, true);
                    usb_failure_recovery_done = true;
                }
                usb_printer_set_active_job(0);
                send_terminal(message.job_id, false, failure_reason);
            }
            current_job = 0;
            continue;
        }

        if (message.type == STREAM_MSG_ABORT ||
            (message.type == STREAM_MSG_EOF && atomic_load(&s_abort_requested))) {
            if (bytes_sent > 0 && !usb_failure_recovery_done) {
                perform_printer_recovery(false, ESP_OK, true);
                usb_failure_recovery_done = true;
            }
            usb_printer_set_active_job(0);
            char reason[96] = "stream_aborted";
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
                snprintf(reason, sizeof(reason), "%s",
                         s_status.last_abort_reason[0] != '\0'
                             ? s_status.last_abort_reason
                             : "stream_aborted");
                xSemaphoreGive(s_lock);
            }
            send_terminal(message.job_id, false, reason);
            current_job = 0;
        }
    }
}

static void configure_client_socket(int socket_fd)
{
    const struct timeval timeout = {
        .tv_sec = APP_STREAM_SOCKET_POLL_MS / 1000,
        .tv_usec = (APP_STREAM_SOCKET_POLL_MS % 1000) * 1000,
    };
    setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    const int enabled = 1;
    const int idle = APP_STREAM_KEEPALIVE_IDLE_SECONDS;
    const int interval = APP_STREAM_KEEPALIVE_INTERVAL_SECONDS;
    const int count = APP_STREAM_KEEPALIVE_COUNT;
    setsockopt(socket_fd, SOL_SOCKET, SO_KEEPALIVE, &enabled, sizeof(enabled));
    setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    setsockopt(socket_fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
}

static void finish_session(const stream_terminal_t *terminal)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        s_status.active = false;
        s_status.fin_received = false;
        s_status.job_id = 0;
        s_status.buffered_bytes = 0;
        s_status.receive_rate_bps = 0;
        s_status.usb_send_rate_bps = 0;
        s_status.receive_idle_ms = 0;
        s_status.peer_address[0] = '\0';
        s_status.printer_wait_reason[0] = '\0';
        s_status.byte_count_match =
            s_status.tcp_bytes_received == s_status.usb_bytes_sent;
        snprintf(s_status.stream_state, sizeof(s_status.stream_state), "idle");
        if (terminal->completed) {
            s_status.completed_jobs++;
        } else {
            s_status.aborted_jobs++;
            snprintf(s_status.last_abort_reason, sizeof(s_status.last_abort_reason), "%s",
                     terminal->reason);
        }
        s_active_socket = -1;
        atomic_store(&s_abort_requested, false);
        xSemaphoreGive(s_lock);
    }
}

static void receiver_task(void *arg)
{
    (void)arg;
    while (true) {
        stream_session_t session;
        xQueueReceive(s_session_queue, &session, portMAX_DELAY);
        configure_client_socket(session.socket_fd);

        uint64_t received_bytes = 0;
        uint64_t sample_bytes = 0;
        int64_t sample_time_us = 0;
        int64_t socket_idle_us = 0;
        uint32_t next_block_sequence = 0;
        bool accepted = false;
        bool received_fin = false;
        bool rejected = false;
        char abort_reason[96] = "network_error";

        while (!atomic_load(&s_abort_requested) && !received_fin && !rejected) {
            uint8_t block_index = 0;
            if (!acquire_free_block(&block_index)) {
                break;
            }
            stream_block_t *block = &s_blocks[block_index];
            block->job_id = session.job_id;
            block->stream_offset = received_bytes;
            size_t block_len = 0;
            while (!atomic_load(&s_abort_requested) && !received_fin && !rejected &&
                   block_len < APP_STREAM_BLOCK_SIZE) {
                const int64_t recv_started_us = esp_timer_get_time();
                const int count = recv(session.socket_fd, block->payload + block_len,
                                       APP_STREAM_BLOCK_SIZE - block_len, 0);
                const int recv_errno = errno;
                const int64_t recv_elapsed_us = esp_timer_get_time() - recv_started_us;

                if (count > 0) {
                    socket_idle_us = 0;
                    block_len += (size_t)count;
                    received_bytes += (uint64_t)count;
                    if (!accepted) {
                        const print_stream_probe_result_t probe =
                            print_stream_probe(block->payload, block_len,
                                               block_len == APP_STREAM_BLOCK_SIZE);
                        if (probe == PRINT_STREAM_PROBE_REJECT_HTTP ||
                            probe == PRINT_STREAM_PROBE_REJECT_TLS) {
                            rejected = true;
                            snprintf(abort_reason, sizeof(abort_reason), "%s",
                                     print_stream_reject_reason(probe));
                            break;
                        }
                        accepted = probe == PRINT_STREAM_PROBE_ALLOWED;
                    }
                    update_receive_progress(received_bytes, &sample_bytes, &sample_time_us);
                    continue;
                }

                if (count == 0) {
                    received_fin = true;
                    if (!accepted && block_len > 0) {
                        const print_stream_probe_result_t probe =
                            print_stream_probe(block->payload, block_len, true);
                        if (probe == PRINT_STREAM_PROBE_REJECT_HTTP ||
                            probe == PRINT_STREAM_PROBE_REJECT_TLS) {
                            rejected = true;
                            snprintf(abort_reason, sizeof(abort_reason), "%s",
                                     print_stream_reject_reason(probe));
                        } else {
                            accepted = true;
                        }
                    }
                    break;
                }

                if (recv_errno == EAGAIN || recv_errno == EWOULDBLOCK) {
                    socket_idle_us += recv_elapsed_us;
                    update_receive_idle(socket_idle_us);
                    const int64_t timeout_us =
                        (received_bytes == 0 ? (int64_t)APP_STREAM_EMPTY_CONNECTION_TIMEOUT_MS
                                             : (int64_t)APP_STREAM_ACTIVE_IDLE_ABORT_MS) *
                        1000;
                    if (socket_idle_us >= timeout_us) {
                        snprintf(abort_reason, sizeof(abort_reason), "tcp_idle_without_fin");
                        latch_fault(abort_reason, received_bytes, -1,
                                    next_block_sequence, 0, 0, NULL);
                        request_abort(abort_reason, true);
                        break;
                    }
                    if (accepted && block_len > 0) {
                        break;
                    }
                    continue;
                }

                snprintf(abort_reason, sizeof(abort_reason), "tcp_receive_error");
                latch_fault(abort_reason, received_bytes, -1,
                            next_block_sequence, 0, 0, NULL);
                request_abort(abort_reason, false);
                break;
            }

            if (!atomic_load(&s_abort_requested) && !rejected && accepted && block_len > 0) {
                block->length = block_len;
                block->sequence = next_block_sequence;
                if (!guards_valid(block)) {
                    record_integrity_fault("guard_corruption", block_index,
                                           block->sequence, block->stream_offset, 0, 0);
                    release_block(block_index, BLOCK_OWNER_RECEIVING, 0);
                } else {
                    block->crc32 =
                        esp_crc32_le(0, block->payload, (uint32_t)block->length);
                    if (transition_block(block_index, BLOCK_OWNER_RECEIVING,
                                         BLOCK_OWNER_QUEUED)) {
                        enqueue_message(STREAM_MSG_DATA, session.job_id, block_index,
                                        block->sequence, block->length);
                        next_block_sequence++;
                    }
                }
            } else {
                release_block(block_index, BLOCK_OWNER_RECEIVING, 0);
            }
        }

        if (received_fin && accepted && received_bytes > 0 &&
            !atomic_load(&s_abort_requested) && !rejected) {
            if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
                s_status.fin_received = true;
                snprintf(s_status.stream_state, sizeof(s_status.stream_state), "draining");
                xSemaphoreGive(s_lock);
            }
            enqueue_message(STREAM_MSG_EOF, session.job_id, 0,
                            next_block_sequence, 0);
        } else {
            if (rejected) {
                latch_fault(abort_reason, received_bytes, -1,
                            next_block_sequence, 0, 0, NULL);
                request_abort(abort_reason, true);
            } else if (!atomic_load(&s_abort_requested)) {
                const char *reason = received_bytes == 0 ? "empty_connection" : abort_reason;
                latch_fault(reason, received_bytes, -1,
                            next_block_sequence, 0, 0, NULL);
                request_abort(reason, true);
            }
            enqueue_message(STREAM_MSG_ABORT, session.job_id, 0,
                            next_block_sequence, 0);
        }

        stream_terminal_t terminal;
        do {
            xQueueReceive(s_terminal_queue, &terminal, portMAX_DELAY);
        } while (terminal.job_id != session.job_id);
        shutdown(session.socket_fd, SHUT_RDWR);
        close(session.socket_fd);
        uint64_t usb_bytes_sent = 0;
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
            usb_bytes_sent = s_status.usb_bytes_sent;
            xSemaphoreGive(s_lock);
        }
        ESP_LOGI(TAG, "Job %" PRIu32 " %s: TCP=%" PRIu64 ", USB=%" PRIu64 ", reason=%s",
                 session.job_id, terminal.completed ? "completed" : "aborted",
                 received_bytes, usb_bytes_sent, terminal.reason);
        finish_session(&terminal);
    }
}

static void accept_task(void *arg)
{
    (void)arg;
    int listen_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_socket < 0) {
        ESP_LOGE(TAG, "socket failed, errno=%d", errno);
        vTaskDelete(NULL);
        return;
    }
    const int reuse = 1;
    setsockopt(listen_socket, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(APP_RAW_PRINT_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(listen_socket, (struct sockaddr *)&address, sizeof(address)) != 0 ||
        listen(listen_socket, 2) != 0) {
        ESP_LOGE(TAG, "bind/listen failed, errno=%d", errno);
        close(listen_socket);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Pure streaming RAW service listening on TCP %d", APP_RAW_PRINT_PORT);
    while (true) {
        struct sockaddr_storage peer = {0};
        socklen_t peer_len = sizeof(peer);
        const int client = accept(listen_socket, (struct sockaddr *)&peer, &peer_len);
        if (client < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        bool accepted = false;
        stream_session_t session = {.socket_fd = client};
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
            if (!s_status.active) {
                session.job_id = s_next_job_id++;
                if (s_next_job_id == 0) {
                    s_next_job_id = 1;
                }
                s_status.active = true;
                s_status.fin_received = false;
                s_status.job_id = session.job_id;
                s_status.tcp_bytes_received = 0;
                s_status.usb_bytes_sent = 0;
                s_status.buffered_bytes = 0;
                s_status.receive_rate_bps = 0;
                s_status.usb_send_rate_bps = 0;
                s_status.receive_idle_ms = 0;
                s_status.byte_count_match = true;
                s_status.printer_wait_reason[0] = '\0';
                snprintf(s_status.stream_state, sizeof(s_status.stream_state), "receiving");
                s_active_socket = client;
                s_current_fault_latched = false;
                atomic_store(&s_abort_requested, false);
                if (peer.ss_family == AF_INET) {
                    const struct sockaddr_in *peer4 = (const struct sockaddr_in *)&peer;
                    inet_ntoa_r(peer4->sin_addr, s_status.peer_address,
                                sizeof(s_status.peer_address));
                }
                accepted = true;
            } else {
                s_status.rejected_connections++;
            }
            xSemaphoreGive(s_lock);
        }

        if (accepted && xQueueSend(s_session_queue, &session, pdMS_TO_TICKS(1000)) == pdTRUE) {
            ESP_LOGI(TAG, "Accepted streaming job %" PRIu32, session.job_id);
        } else {
            shutdown(client, SHUT_RDWR);
            close(client);
            if (accepted && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
                s_status.active = false;
                s_status.job_id = 0;
                s_active_socket = -1;
                snprintf(s_status.stream_state, sizeof(s_status.stream_state), "idle");
                xSemaphoreGive(s_lock);
            }
        }
    }
}

esp_err_t stream_proxy_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_free_blocks = xQueueCreate(APP_STREAM_BLOCK_COUNT, sizeof(uint8_t));
    s_stream_queue = xQueueCreate(APP_STREAM_QUEUE_LENGTH, sizeof(stream_msg_t));
    s_session_queue = xQueueCreate(1, sizeof(stream_session_t));
    s_terminal_queue = xQueueCreate(1, sizeof(stream_terminal_t));
    if (s_lock == NULL || s_free_blocks == NULL || s_stream_queue == NULL ||
        s_session_queue == NULL || s_terminal_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    for (uint8_t i = 0; i < APP_STREAM_BLOCK_COUNT; i++) {
        s_blocks[i].allocation =
            heap_caps_malloc(STREAM_BLOCK_ALLOCATION_SIZE,
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_blocks[i].allocation == NULL) {
            ESP_LOGE(TAG, "Cannot allocate 1 MiB PSRAM stream buffer");
            for (uint8_t j = 0; j < i; j++) {
                heap_caps_free(s_blocks[j].allocation);
                s_blocks[j].allocation = NULL;
                s_blocks[j].payload = NULL;
            }
            return ESP_ERR_NO_MEM;
        }
        s_blocks[i].payload = s_blocks[i].allocation + STREAM_GUARD_SIZE;
        s_blocks[i].owner = BLOCK_OWNER_FREE;
        write_guards(&s_blocks[i]);
        xQueueSend(s_free_blocks, &i, 0);
    }
    s_status.buffer_capacity_bytes = APP_STREAM_CAPACITY_BYTES;
    s_status.byte_count_match = true;
    s_status.fault_block_index = -1;
    s_status.usb_reset_result = ESP_OK;
    s_status.printer_recovery_result = ESP_OK;
    snprintf(s_status.printer_recovery_state,
             sizeof(s_status.printer_recovery_state), "clean");
    snprintf(s_status.stream_state, sizeof(s_status.stream_state), "idle");
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        refresh_block_counts_locked();
        xSemaphoreGive(s_lock);
    }

    if (xTaskCreatePinnedToCore(sender_task, "stream_usb", 6144, NULL, 6, NULL, 1) != pdPASS ||
        xTaskCreatePinnedToCore(receiver_task, "stream_rx", 6144, NULL, 7, NULL, 1) != pdPASS ||
        xTaskCreatePinnedToCore(accept_task, "stream_accept", 4096, NULL, 5, NULL, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Allocated %u bytes PSRAM for pure streaming", APP_STREAM_CAPACITY_BYTES);
    return ESP_OK;
}

void stream_proxy_get_status(stream_proxy_status_t *status)
{
    memset(status, 0, sizeof(*status));
    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        refresh_block_counts_locked();
        *status = s_status;
        xSemaphoreGive(s_lock);
    }
    status->minimum_free_heap_bytes = esp_get_minimum_free_heap_size();
    status->minimum_internal_heap_bytes =
        (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    status->minimum_psram_free_bytes =
        (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

esp_err_t stream_proxy_cancel(uint32_t job_id)
{
    bool found = false;
    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        found = s_status.active && s_status.job_id == job_id && job_id != 0 &&
                strcmp(s_status.stream_state, "completed") != 0;
        xSemaphoreGive(s_lock);
    }
    if (!found) {
        return ESP_ERR_NOT_FOUND;
    }
    request_abort("canceled_by_user", true);
    return ESP_OK;
}
