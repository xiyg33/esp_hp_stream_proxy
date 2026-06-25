#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "usb/usb_types_stack.h"

typedef struct {
    esp_err_t error;
    usb_transfer_status_t transfer_status;
    size_t requested_bytes;
    size_t actual_bytes;
    bool transfer_submitted;
    bool reset_attempted;
    esp_err_t reset_result;
} usb_printer_write_result_t;

typedef struct {
    bool host_initialized;
    bool connected;
    bool supported;
    bool ready;
    bool printer_selected;
    bool paper_empty;
    bool printer_not_error;
    uint16_t vid;
    uint16_t pid;
    uint8_t interface_number;
    uint8_t alternate_setting;
    uint8_t protocol;
    uint8_t bulk_out_endpoint;
    uint8_t bulk_in_endpoint;
    uint8_t port_status;
    uint32_t active_job_id;
    uint32_t last_requested_bytes;
    uint32_t last_actual_bytes;
    bool last_reset_attempted;
    int32_t last_reset_result;
    char speed[16];
    char state[32];
    char device_id[512];
    char error[96];
    char last_transfer_status[32];
} usb_printer_status_t;

esp_err_t usb_printer_init(void);
void usb_printer_get_status(usb_printer_status_t *status);
esp_err_t usb_printer_write(const uint8_t *data, size_t len,
                            usb_printer_write_result_t *result);
esp_err_t usb_printer_soft_reset(void);
esp_err_t usb_printer_abort_output(void);
esp_err_t usb_printer_purge_language(usb_printer_write_result_t *result);
esp_err_t usb_printer_cycle_port(void);
void usb_printer_set_active_job(uint32_t job_id);
const char *usb_printer_transfer_status_name(usb_transfer_status_t status);
