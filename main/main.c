#include <assert.h>
#include <inttypes.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "app_config.h"
#include "app_runtime.h"
#include "stream_proxy.h"
#include "usb_printer.h"
#include "web_server.h"

static const char *TAG = "stream_main";

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *data)
{
    (void)arg;
    (void)base;
    if (event_id == WIFI_EVENT_AP_STACONNECTED && data != NULL) {
        const wifi_event_ap_staconnected_t *event = data;
        ESP_LOGI(TAG, "Station " MACSTR " connected, AID=%d",
                 MAC2STR(event->mac), event->aid);
    } else if (event_id == WIFI_EVENT_AP_STADISCONNECTED && data != NULL) {
        const wifi_event_ap_stadisconnected_t *event = data;
        ESP_LOGW(TAG, "Station " MACSTR " disconnected, AID=%d, reason=%d",
                 MAC2STR(event->mac), event->aid, event->reason);
    }
}

static void start_softap(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    assert(esp_netif_create_default_wifi_ap() != NULL);

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(
        WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(
        WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, wifi_event_handler, NULL));

    wifi_config_t config = {
        .ap = {
            .ssid = APP_AP_SSID,
            .password = APP_AP_PASSWORD,
            .ssid_len = sizeof(APP_AP_SSID) - 1,
            .channel = APP_AP_CHANNEL,
            .authmode = WIFI_AUTH_WPA2_PSK,
            .max_connection = APP_AP_MAX_CONNECTIONS,
            .pmf_cfg = {.capable = false, .required = false},
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &config));
    ESP_ERROR_CHECK(esp_wifi_disable_pmf_config(WIFI_IF_AP));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW20));
    ESP_ERROR_CHECK(esp_wifi_set_inactive_time(WIFI_IF_AP, APP_AP_INACTIVE_TIME_SECONDS));
    ESP_LOGI(TAG, "SoftAP \"%s\" ready at 192.168.4.1, max=%d",
             APP_AP_SSID, APP_AP_MAX_CONNECTIONS);
}

static void delayed_usb_start_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(10000));
    app_runtime_set_usb_mode(APP_USB_MODE_STARTING);
    const esp_err_t err = usb_printer_init();
    if (err == ESP_OK) {
        app_runtime_set_usb_mode(APP_USB_MODE_READY);
        ESP_LOGI(TAG, "USB Printer Host ready");
    } else {
        app_runtime_set_usb_mode(APP_USB_MODE_ERROR);
        ESP_LOGE(TAG, "USB Printer Host unavailable: %s", esp_err_to_name(err));
    }
    vTaskDelete(NULL);
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    app_runtime_init(true);
    app_runtime_status_t runtime;
    app_runtime_get_status(&runtime);
    ESP_LOGI(TAG, "Boot #%" PRIu32 ", reset=%s, cpu=%" PRIu32 " MHz, free_heap=%" PRIu32,
             runtime.boot_count, app_runtime_reset_reason_name(runtime.reset_reason),
             runtime.cpu_mhz, runtime.free_heap_bytes);

    start_softap();
    ESP_ERROR_CHECK(stream_proxy_start());
    ESP_ERROR_CHECK(web_server_start());
    if (xTaskCreate(delayed_usb_start_task, "usb_start", 4096, NULL, 3, NULL) != pdPASS) {
        app_runtime_set_usb_mode(APP_USB_MODE_ERROR);
        ESP_LOGE(TAG, "Cannot create delayed USB startup task");
    }
}
