#include "web_server.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_netif.h"
#include "esp_wifi.h"

#include "app_config.h"
#include "app_runtime.h"
#include "stream_proxy.h"
#include "usb_printer.h"

static const char *TAG = "web";
static httpd_handle_t s_server;

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");

typedef struct {
    app_runtime_status_t runtime;
    stream_proxy_status_t stream;
    usb_printer_status_t usb;
    wifi_sta_list_t stations;
    esp_netif_ip_info_t ip;
    char json[4096];
} status_context_t;

static void json_string(httpd_req_t *req, const char *text)
{
    char output[128];
    size_t used = 0;
    output[used++] = '"';
    for (const unsigned char *p = (const unsigned char *)text; *p != '\0'; p++) {
        char escaped[7];
        size_t length = 0;
        if (*p == '"' || *p == '\\') {
            escaped[0] = '\\';
            escaped[1] = (char)*p;
            length = 2;
        } else if (*p < 0x20) {
            snprintf(escaped, sizeof(escaped), "\\u%04x", *p);
            length = 6;
        } else if (*p >= 0x80) {
            escaped[0] = '?';
            length = 1;
        } else {
            escaped[0] = (char)*p;
            length = 1;
        }
        if (used + length > sizeof(output)) {
            httpd_resp_send_chunk(req, output, used);
            used = 0;
        }
        memcpy(output + used, escaped, length);
        used += length;
    }
    if (used == sizeof(output)) {
        httpd_resp_send_chunk(req, output, used);
        used = 0;
    }
    output[used++] = '"';
    httpd_resp_send_chunk(req, output, used);
}

static esp_err_t json_error(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send_chunk(req, "{\"ok\":false,\"error\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, message);
    httpd_resp_send_chunk(req, "}", 1);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t root_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)index_html_start, index_html_end - index_html_start);
}

static esp_err_t status_handler(httpd_req_t *req)
{
    status_context_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        return json_error(req, "503 Service Unavailable", "Cannot allocate status context");
    }
    app_runtime_get_status(&ctx->runtime);
    stream_proxy_get_status(&ctx->stream);
    usb_printer_get_status(&ctx->usb);
    esp_wifi_ap_get_sta_list(&ctx->stations);
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (netif != NULL) {
        esp_netif_get_ip_info(netif, &ctx->ip);
    }

    snprintf(ctx->json, sizeof(ctx->json),
             "{\"ssid\":\"%s\",\"ip\":\"" IPSTR "\",\"clients\":%u,\"max_clients\":%u,"
             "\"raw_port\":%u,\"uptime_ms\":%" PRIu64 ",\"boot_count\":%" PRIu32 ","
             "\"reset_reason\":\"%s\",\"free_heap_bytes\":%" PRIu32 ",\"cpu_mhz\":%" PRIu32 ","
             "\"usb_mode\":\"%s\",\"active\":%s,\"active_job\":%" PRIu32 ","
             "\"fin_received\":%s,\"tcp_bytes_received\":%" PRIu64 ","
             "\"usb_bytes_sent\":%" PRIu64 ",\"buffered_bytes\":%" PRIu32 ","
             "\"buffer_capacity_bytes\":%" PRIu32 ",\"receive_rate_bps\":%" PRIu32 ","
             "\"usb_send_rate_bps\":%" PRIu32 ",\"receive_idle_ms\":%" PRIu32 ","
             "\"rejected_connections\":%" PRIu32 ",\"completed_jobs\":%" PRIu32 ","
             "\"aborted_jobs\":%" PRIu32 ",\"minimum_free_heap_bytes\":%" PRIu32 ","
             "\"minimum_internal_heap_bytes\":%" PRIu32 ","
             "\"minimum_psram_free_bytes\":%" PRIu32 ","
             "\"free_block_count\":%" PRIu32 ",\"receiving_block_count\":%" PRIu32 ","
             "\"queued_block_count\":%" PRIu32 ",\"sending_block_count\":%" PRIu32 ","
             "\"block_owner_errors\":%" PRIu32 ",\"crc_failures\":%" PRIu32 ","
             "\"guard_failures\":%" PRIu32 ",\"sequence_failures\":%" PRIu32 ","
             "\"byte_count_match\":%s,\"fault_latched\":%s,"
             "\"fault_job_id\":%" PRIu32 ",\"fault_stream_offset\":%" PRIu64 ","
             "\"fault_block_index\":%" PRId32 ",\"fault_block_sequence\":%" PRIu32 ","
             "\"fault_expected_crc32\":%" PRIu32 ",\"fault_actual_crc32\":%" PRIu32 ","
             "\"fault_usb_requested_bytes\":%" PRIu32 ","
             "\"fault_usb_actual_bytes\":%" PRIu32 ","
             "\"usb_reset_attempted\":%s,\"usb_reset_result\":%" PRId32 ","
             "\"printer_recovery_required\":%s,"
             "\"printer_recovery_attempted\":%s,"
             "\"printer_recovery_result\":%" PRId32 ","
             "\"usb_host\":%s,\"printer_connected\":%s,"
             "\"printer_supported\":%s,\"printer_ready\":%s,\"printer_selected\":%s,"
             "\"paper_empty\":%s,\"printer_not_error\":%s,\"vid\":%u,\"pid\":%u,"
             "\"protocol\":%u,\"bulk_out\":%u,\"bulk_in\":%u,\"port_status\":%u,"
             "\"usb_last_requested_bytes\":%" PRIu32 ","
             "\"usb_last_actual_bytes\":%" PRIu32 ","
             "\"usb_last_reset_attempted\":%s,\"usb_last_reset_result\":%" PRId32 ","
             "\"stream_state\":",
             APP_AP_SSID, IP2STR(&ctx->ip.ip), ctx->stations.num, APP_AP_MAX_CONNECTIONS,
             APP_RAW_PRINT_PORT, ctx->runtime.uptime_ms, ctx->runtime.boot_count,
             app_runtime_reset_reason_name(ctx->runtime.reset_reason),
             ctx->runtime.free_heap_bytes, ctx->runtime.cpu_mhz,
             app_runtime_usb_mode_name(ctx->runtime.usb_mode),
             ctx->stream.active ? "true" : "false", ctx->stream.job_id,
             ctx->stream.fin_received ? "true" : "false", ctx->stream.tcp_bytes_received,
             ctx->stream.usb_bytes_sent, ctx->stream.buffered_bytes,
             ctx->stream.buffer_capacity_bytes, ctx->stream.receive_rate_bps,
             ctx->stream.usb_send_rate_bps, ctx->stream.receive_idle_ms,
             ctx->stream.rejected_connections, ctx->stream.completed_jobs,
             ctx->stream.aborted_jobs, ctx->stream.minimum_free_heap_bytes,
             ctx->stream.minimum_internal_heap_bytes,
             ctx->stream.minimum_psram_free_bytes,
             ctx->stream.free_block_count, ctx->stream.receiving_block_count,
             ctx->stream.queued_block_count, ctx->stream.sending_block_count,
             ctx->stream.block_owner_errors, ctx->stream.crc_failures,
             ctx->stream.guard_failures, ctx->stream.sequence_failures,
             ctx->stream.byte_count_match ? "true" : "false",
             ctx->stream.fault_latched ? "true" : "false",
             ctx->stream.fault_job_id, ctx->stream.fault_stream_offset,
             ctx->stream.fault_block_index, ctx->stream.fault_block_sequence,
             ctx->stream.fault_expected_crc32, ctx->stream.fault_actual_crc32,
             ctx->stream.fault_usb_requested_bytes,
             ctx->stream.fault_usb_actual_bytes,
             ctx->stream.usb_reset_attempted ? "true" : "false",
             ctx->stream.usb_reset_result,
             ctx->stream.printer_recovery_required ? "true" : "false",
             ctx->stream.printer_recovery_attempted ? "true" : "false",
             ctx->stream.printer_recovery_result,
             ctx->usb.host_initialized ? "true" : "false",
             ctx->usb.connected ? "true" : "false", ctx->usb.supported ? "true" : "false",
             ctx->usb.ready ? "true" : "false", ctx->usb.printer_selected ? "true" : "false",
             ctx->usb.paper_empty ? "true" : "false",
             ctx->usb.printer_not_error ? "true" : "false", ctx->usb.vid, ctx->usb.pid,
             ctx->usb.protocol, ctx->usb.bulk_out_endpoint, ctx->usb.bulk_in_endpoint,
             ctx->usb.port_status, ctx->usb.last_requested_bytes,
             ctx->usb.last_actual_bytes,
             ctx->usb.last_reset_attempted ? "true" : "false",
             ctx->usb.last_reset_result);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send_chunk(req, ctx->json, HTTPD_RESP_USE_STRLEN);
    json_string(req, ctx->stream.stream_state);
    httpd_resp_send_chunk(req, ",\"receive_peer\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, ctx->stream.peer_address);
    httpd_resp_send_chunk(req, ",\"printer_wait_reason\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, ctx->stream.printer_wait_reason);
    httpd_resp_send_chunk(req, ",\"last_abort_reason\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, ctx->stream.last_abort_reason);
    httpd_resp_send_chunk(req, ",\"fault_reason\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, ctx->stream.fault_reason);
    httpd_resp_send_chunk(req, ",\"fault_usb_status\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, ctx->stream.fault_usb_status);
    httpd_resp_send_chunk(req, ",\"usb_reset_result_name\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, esp_err_to_name(ctx->stream.usb_reset_result));
    httpd_resp_send_chunk(req, ",\"printer_recovery_state\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, ctx->stream.printer_recovery_state);
    httpd_resp_send_chunk(req, ",\"printer_recovery_result_name\":",
                          HTTPD_RESP_USE_STRLEN);
    json_string(req, esp_err_to_name(ctx->stream.printer_recovery_result));
    httpd_resp_send_chunk(req, ",\"usb_state\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, ctx->usb.state);
    httpd_resp_send_chunk(req, ",\"usb_error\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, ctx->usb.error);
    httpd_resp_send_chunk(req, ",\"usb_speed\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, ctx->usb.speed);
    httpd_resp_send_chunk(req, ",\"usb_last_transfer_status\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, ctx->usb.last_transfer_status);
    httpd_resp_send_chunk(req, ",\"usb_last_reset_result_name\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, esp_err_to_name(ctx->usb.last_reset_result));
    httpd_resp_send_chunk(req, ",\"device_id\":", HTTPD_RESP_USE_STRLEN);
    json_string(req, ctx->usb.device_id);
    httpd_resp_send_chunk(req, "}", 1);
    const esp_err_t err = httpd_resp_send_chunk(req, NULL, 0);
    free(ctx);
    return err;
}

static esp_err_t cancel_handler(httpd_req_t *req)
{
    char query[64];
    char value[24];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "id", value, sizeof(value)) != ESP_OK) {
        return json_error(req, "400 Bad Request", "Missing job id");
    }
    char *end = NULL;
    const unsigned long id = strtoul(value, &end, 10);
    if (id == 0 || end == value || *end != '\0' || id > UINT32_MAX) {
        return json_error(req, "400 Bad Request", "Invalid job id");
    }
    if (stream_proxy_cancel((uint32_t)id) != ESP_OK) {
        return json_error(req, "404 Not Found", "Active job not found");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t web_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;
    config.core_id = 1;
    config.stack_size = 12288;
    config.max_uri_handlers = 4;
    config.max_open_sockets = 5;
    config.recv_wait_timeout = 3;
    config.send_wait_timeout = 3;
    ESP_RETURN_ON_ERROR(httpd_start(&s_server, &config), TAG, "HTTP server start failed");

    const httpd_uri_t root = {.uri = "/", .method = HTTP_GET, .handler = root_handler};
    const httpd_uri_t status = {.uri = "/api/status", .method = HTTP_GET, .handler = status_handler};
    const httpd_uri_t cancel = {
        .uri = "/api/jobs/cancel", .method = HTTP_POST, .handler = cancel_handler};
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &root), TAG, "register root failed");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &status), TAG, "register status failed");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &cancel), TAG, "register cancel failed");
    ESP_LOGI(TAG, "Management page: http://192.168.4.1/");
    return ESP_OK;
}
