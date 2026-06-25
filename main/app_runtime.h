#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_system.h"

typedef enum {
    APP_USB_MODE_DISABLED = 0,
    APP_USB_MODE_STARTING,
    APP_USB_MODE_READY,
    APP_USB_MODE_ERROR,
} app_usb_mode_t;

typedef struct {
    uint32_t boot_count;
    esp_reset_reason_t reset_reason;
    uint64_t uptime_ms;
    uint32_t free_heap_bytes;
    uint32_t cpu_mhz;
    bool usb_enabled;
    app_usb_mode_t usb_mode;
} app_runtime_status_t;

void app_runtime_init(bool usb_enabled);
void app_runtime_set_usb_mode(app_usb_mode_t mode);
void app_runtime_get_status(app_runtime_status_t *status);
const char *app_runtime_reset_reason_name(esp_reset_reason_t reason);
const char *app_runtime_usb_mode_name(app_usb_mode_t mode);
