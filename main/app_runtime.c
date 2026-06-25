#include "app_runtime.h"

#include <string.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "runtime";
static SemaphoreHandle_t s_lock;
static app_runtime_status_t s_status;

static uint32_t increment_boot_count(void)
{
    nvs_handle_t handle;
    uint32_t count = 0;
    esp_err_t err = nvs_open("runtime", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Cannot open boot counter: %s", esp_err_to_name(err));
        return 1;
    }
    err = nvs_get_u32(handle, "boot_count", &count);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Cannot read boot counter: %s", esp_err_to_name(err));
        count = 0;
    }
    count = count == UINT32_MAX ? 1 : count + 1;
    if (nvs_set_u32(handle, "boot_count", count) != ESP_OK || nvs_commit(handle) != ESP_OK) {
        ESP_LOGW(TAG, "Cannot persist boot counter");
    }
    nvs_close(handle);
    return count;
}

void app_runtime_init(bool usb_enabled)
{
    s_lock = xSemaphoreCreateMutex();
    s_status.boot_count = increment_boot_count();
    s_status.reset_reason = esp_reset_reason();
    s_status.usb_enabled = usb_enabled;
    s_status.usb_mode = usb_enabled ? APP_USB_MODE_STARTING : APP_USB_MODE_DISABLED;
    s_status.cpu_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
}

void app_runtime_set_usb_mode(app_usb_mode_t mode)
{
    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        s_status.usb_mode = mode;
        xSemaphoreGive(s_lock);
    }
}

void app_runtime_get_status(app_runtime_status_t *status)
{
    memset(status, 0, sizeof(*status));
    if (s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        *status = s_status;
        xSemaphoreGive(s_lock);
    }
    status->uptime_ms = (uint64_t)(esp_timer_get_time() / 1000);
    status->free_heap_bytes = esp_get_free_heap_size();
}

const char *app_runtime_reset_reason_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:
        return "power_on";
    case ESP_RST_EXT:
        return "external";
    case ESP_RST_SW:
        return "software";
    case ESP_RST_PANIC:
        return "panic";
    case ESP_RST_INT_WDT:
        return "interrupt_watchdog";
    case ESP_RST_TASK_WDT:
        return "task_watchdog";
    case ESP_RST_WDT:
        return "watchdog";
    case ESP_RST_DEEPSLEEP:
        return "deep_sleep";
    case ESP_RST_BROWNOUT:
        return "brownout";
    case ESP_RST_SDIO:
        return "sdio";
    case ESP_RST_USB:
        return "usb";
    case ESP_RST_JTAG:
        return "jtag";
    case ESP_RST_EFUSE:
        return "efuse";
    case ESP_RST_PWR_GLITCH:
        return "power_glitch";
    case ESP_RST_CPU_LOCKUP:
        return "cpu_lockup";
    default:
        return "unknown";
    }
}

const char *app_runtime_usb_mode_name(app_usb_mode_t mode)
{
    switch (mode) {
    case APP_USB_MODE_STARTING:
        return "starting";
    case APP_USB_MODE_READY:
        return "ready";
    case APP_USB_MODE_ERROR:
        return "error";
    default:
        return "disabled";
    }
}
