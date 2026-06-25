#include "usb_printer.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_check.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb/usb_host.h"

#include "app_config.h"

#define USB_PRINTER_CLASS 0x07
#define USB_PRINTER_SUBCLASS 0x01
#define USB_PRINTER_PROTOCOL_UNIDIRECTIONAL 0x01
#define USB_PRINTER_PROTOCOL_BIDIRECTIONAL 0x02
#define USB_PRINTER_PROTOCOL_1284_4 0x03

#define USB_PRINTER_REQ_GET_DEVICE_ID 0x00
#define USB_PRINTER_REQ_GET_PORT_STATUS 0x01
#define USB_PRINTER_REQ_SOFT_RESET 0x02

#define USB_PORT_STATUS_NOT_ERROR BIT3
#define USB_PORT_STATUS_SELECTED BIT4
#define USB_PORT_STATUS_PAPER_EMPTY BIT5

#define USB_HOST_READY_BIT BIT0
#define USB_HOST_FAILED_BIT BIT1
#define USB_CONTROL_TIMEOUT_MS 5000
#define USB_DEVICE_SCAN_INTERVAL_MS 1000

static const uint8_t s_language_purge_sequence[] =
    "\x1b%-12345X@PJL\r\n"
    "@PJL RESET\r\n"
    "\x1b%-12345X";

typedef enum {
    USB_COMMAND_WRITE,
    USB_COMMAND_SOFT_RESET,
    USB_COMMAND_ABORT,
    USB_COMMAND_PORT_CYCLE,
} usb_command_type_t;

typedef struct {
    usb_command_type_t type;
    const uint8_t *data;
    size_t len;
    esp_err_t result;
    usb_printer_write_result_t write_result;
    bool allow_not_ready;
    SemaphoreHandle_t done;
} usb_command_t;

typedef struct {
    bool valid;
    uint8_t interface_number;
    uint8_t alternate_setting;
    uint8_t protocol;
    uint8_t out_ep;
    uint8_t in_ep;
    uint16_t out_mps;
    uint16_t in_mps;
} printer_interface_t;

static const char *TAG = "usb_printer";
static SemaphoreHandle_t s_status_lock;
static SemaphoreHandle_t s_submit_lock;
static SemaphoreHandle_t s_command_done;
static QueueHandle_t s_command_queue;
static EventGroupHandle_t s_host_events;
static usb_printer_status_t s_status;

static usb_host_client_handle_t s_client;
static usb_device_handle_t s_device;
static uint8_t s_new_device_address;
static bool s_device_gone;
static bool s_interface_claimed;
static uint8_t s_configuration_value;
static uint8_t s_interface_number;
static uint8_t s_out_endpoint;
static uint8_t s_in_endpoint;
static uint16_t s_in_transfer_size;
static usb_transfer_t *s_out_transfer;
static usb_transfer_t *s_in_transfer;
static usb_command_t *s_active_command;
static usb_command_t *s_abort_command;
static usb_command_t *s_recovery_write_command;
static bool s_out_in_flight;
static bool s_in_in_flight;
static bool s_output_recovery_pending;
static bool s_report_transfer_error;
static bool s_report_disconnect;
static esp_err_t s_output_recovery_result;
static int64_t s_out_deadline_us;
static int64_t s_next_status_query_us;
static int64_t s_port_power_on_deadline_us;
static bool s_port_power_cycle_pending;
static uint8_t s_port_power_on_attempts;
static atomic_bool s_force_status_query;

static bool s_control_done;
static usb_transfer_status_t s_control_status;

const char *usb_printer_transfer_status_name(usb_transfer_status_t status)
{
    switch (status) {
    case USB_TRANSFER_STATUS_COMPLETED:
        return "completed";
    case USB_TRANSFER_STATUS_ERROR:
        return "error";
    case USB_TRANSFER_STATUS_TIMED_OUT:
        return "timed_out";
    case USB_TRANSFER_STATUS_CANCELED:
        return "canceled";
    case USB_TRANSFER_STATUS_STALL:
        return "stall";
    case USB_TRANSFER_STATUS_OVERFLOW:
        return "overflow";
    case USB_TRANSFER_STATUS_SKIPPED:
        return "skipped";
    case USB_TRANSFER_STATUS_NO_DEVICE:
        return "no_device";
    default:
        return "unknown";
    }
}

static void status_error(const char *message)
{
    if (s_status_lock != NULL && xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        snprintf(s_status.error, sizeof(s_status.error), "%s", message);
        xSemaphoreGive(s_status_lock);
    }
}

static void status_state(const char *state)
{
    if (s_status_lock != NULL && xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        snprintf(s_status.state, sizeof(s_status.state), "%s", state);
        xSemaphoreGive(s_status_lock);
    }
}

static void complete_command(usb_command_t *command, esp_err_t result)
{
    if (command == NULL) {
        return;
    }
    command->result = result;
    xSemaphoreGive(command->done);
}

static void update_write_status(const usb_printer_write_result_t *result)
{
    if (result == NULL || s_status_lock == NULL ||
        xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return;
    }
    s_status.last_requested_bytes = (uint32_t)result->requested_bytes;
    s_status.last_actual_bytes = (uint32_t)result->actual_bytes;
    s_status.last_reset_attempted = result->reset_attempted;
    s_status.last_reset_result = result->reset_result;
    snprintf(s_status.last_transfer_status, sizeof(s_status.last_transfer_status), "%s",
             result->transfer_submitted
                 ? usb_printer_transfer_status_name(result->transfer_status)
                 : "not_submitted");
    xSemaphoreGive(s_status_lock);
}

static void update_reset_status(bool attempted, esp_err_t result)
{
    if (s_status_lock == NULL ||
        xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return;
    }
    s_status.last_reset_attempted = attempted;
    s_status.last_reset_result = result;
    xSemaphoreGive(s_status_lock);
}

static const char *speed_name(usb_speed_t speed)
{
    switch (speed) {
    case USB_SPEED_LOW:
        return "low";
    case USB_SPEED_FULL:
        return "full";
    case USB_SPEED_HIGH:
        return "high";
    default:
        return "unknown";
    }
}

static void control_transfer_cb(usb_transfer_t *transfer)
{
    s_control_status = transfer->status;
    s_control_done = true;
}

static esp_err_t control_request(uint8_t request, bool direction_in, uint16_t length,
                                 uint8_t *response, size_t response_size, size_t *response_len)
{
    if (s_device == NULL || s_device_gone) {
        return ESP_ERR_INVALID_STATE;
    }
    const usb_device_desc_t *device_desc = NULL;
    ESP_RETURN_ON_ERROR(usb_host_get_device_descriptor(s_device, &device_desc), TAG,
                        "get device descriptor failed");

    usb_transfer_t *transfer = NULL;
    const size_t data_stage_size =
        direction_in ? usb_round_up_to_mps(length, device_desc->bMaxPacketSize0) : length;
    ESP_RETURN_ON_ERROR(
        usb_host_transfer_alloc(USB_SETUP_PACKET_SIZE + data_stage_size, 0, &transfer), TAG,
        "control transfer allocation failed");

    usb_setup_packet_t *setup = (usb_setup_packet_t *)transfer->data_buffer;
    setup->bmRequestType = (direction_in ? USB_BM_REQUEST_TYPE_DIR_IN : USB_BM_REQUEST_TYPE_DIR_OUT) |
                           USB_BM_REQUEST_TYPE_TYPE_CLASS | USB_BM_REQUEST_TYPE_RECIP_INTERFACE;
    setup->bRequest = request;
    setup->wValue = 0;
    setup->wIndex = s_interface_number;
    if (request == USB_PRINTER_REQ_GET_DEVICE_ID) {
        setup->wIndex |= (uint16_t)s_configuration_value << 8;
    }
    setup->wLength = length;

    transfer->num_bytes = USB_SETUP_PACKET_SIZE + data_stage_size;
    transfer->device_handle = s_device;
    transfer->bEndpointAddress = 0;
    transfer->callback = control_transfer_cb;
    transfer->context = NULL;

    s_control_done = false;
    esp_err_t err = usb_host_transfer_submit_control(s_client, transfer);
    const int64_t deadline = esp_timer_get_time() + (int64_t)USB_CONTROL_TIMEOUT_MS * 1000;
    while (err == ESP_OK && !s_control_done && esp_timer_get_time() < deadline) {
        err = usb_host_client_handle_events(s_client, pdMS_TO_TICKS(100));
        if (err == ESP_ERR_TIMEOUT) {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK && !s_control_done) {
        status_error("USB control request timed out");
        /*
         * A transfer object cannot be freed while in flight. Keep it allocated
         * if the Host stack did not deliver a terminal callback.
         */
        return ESP_ERR_TIMEOUT;
    }
    if (err == ESP_OK && s_control_status == USB_TRANSFER_STATUS_COMPLETED) {
        const size_t actual = transfer->actual_num_bytes > USB_SETUP_PACKET_SIZE
                                  ? transfer->actual_num_bytes - USB_SETUP_PACKET_SIZE
                                  : 0;
        if (response != NULL && response_size > 0) {
            const size_t copy_len = actual < response_size ? actual : response_size;
            memcpy(response, transfer->data_buffer + USB_SETUP_PACKET_SIZE, copy_len);
            if (response_len != NULL) {
                *response_len = copy_len;
            }
        }
    } else if (err == ESP_OK) {
        err = ESP_FAIL;
    }
    usb_host_transfer_free(transfer);
    return err;
}

static void update_port_status(uint8_t port_status)
{
    if (xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return;
    }
    s_status.port_status = port_status;
    s_status.printer_not_error = (port_status & USB_PORT_STATUS_NOT_ERROR) != 0;
    s_status.printer_selected = (port_status & USB_PORT_STATUS_SELECTED) != 0;
    s_status.paper_empty = (port_status & USB_PORT_STATUS_PAPER_EMPTY) != 0;
    s_status.ready = s_status.supported && s_status.printer_not_error &&
                     s_status.printer_selected && !s_status.paper_empty;
    snprintf(s_status.state, sizeof(s_status.state), "%s", s_status.ready ? "ready" : "paused");
    xSemaphoreGive(s_status_lock);
}

static uint32_t port_status_interval_ms(void)
{
    uint32_t interval_ms = APP_USB_PORT_STATUS_INTERVAL_MS;
    if (s_status_lock != NULL &&
        xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        if (s_status.active_job_id != 0) {
            interval_ms = APP_USB_ACTIVE_PORT_STATUS_INTERVAL_MS;
        }
        xSemaphoreGive(s_status_lock);
    }
    return interval_ms;
}

static void query_device_id(void)
{
    uint8_t device_id[1024] = {0};
    size_t id_len = 0;
    char id_text[sizeof(s_status.device_id)] = "";
    if (control_request(USB_PRINTER_REQ_GET_DEVICE_ID, true, sizeof(device_id),
                        device_id, sizeof(device_id), &id_len) == ESP_OK &&
        id_len >= 2) {
        size_t declared = ((size_t)device_id[0] << 8) | device_id[1];
        declared = declared >= 2 ? declared - 2 : 0;
        if (declared > id_len - 2) {
            declared = id_len - 2;
        }
        if (declared >= sizeof(id_text)) {
            declared = sizeof(id_text) - 1;
        }
        size_t output_len = 0;
        bool previous_space = true;
        for (size_t i = 0; i < declared && output_len < sizeof(id_text) - 1; i++) {
            const unsigned char byte = device_id[i + 2];
            const char safe = byte >= 0x20 && byte <= 0x7e ? (char)byte : ' ';
            if (safe == ' ' && previous_space) {
                continue;
            }
            id_text[output_len++] = safe;
            previous_space = safe == ' ';
        }
        while (output_len > 0 && id_text[output_len - 1] == ' ') {
            output_len--;
        }
        id_text[output_len] = '\0';
    }
    if (xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        snprintf(s_status.device_id, sizeof(s_status.device_id), "%s", id_text);
        xSemaphoreGive(s_status_lock);
    }
}

static void refresh_port_status(void)
{
    uint8_t port_status = 0;
    size_t port_len = 0;
    esp_err_t err =
        control_request(USB_PRINTER_REQ_GET_PORT_STATUS, true, 1, &port_status, 1, &port_len);
    if (err == ESP_OK && port_len == 1) {
        update_port_status(port_status);
    } else if (err != ESP_OK && !s_device_gone) {
        status_error("Cannot read printer port status");
    }
    s_next_status_query_us =
        esp_timer_get_time() + (int64_t)port_status_interval_ms() * 1000;
}

static bool evaluate_interface(const usb_config_desc_t *config, const usb_intf_desc_t *intf,
                               int intf_offset, printer_interface_t *candidate)
{
    if (intf->bInterfaceClass != USB_PRINTER_CLASS ||
        intf->bInterfaceSubClass != USB_PRINTER_SUBCLASS ||
        (intf->bInterfaceProtocol != USB_PRINTER_PROTOCOL_UNIDIRECTIONAL &&
         intf->bInterfaceProtocol != USB_PRINTER_PROTOCOL_BIDIRECTIONAL)) {
        return false;
    }

    printer_interface_t found = {
        .interface_number = intf->bInterfaceNumber,
        .alternate_setting = intf->bAlternateSetting,
        .protocol = intf->bInterfaceProtocol,
    };
    for (int i = 0; i < intf->bNumEndpoints; i++) {
        int offset = intf_offset;
        const usb_ep_desc_t *ep =
            usb_parse_endpoint_descriptor_by_index(intf, i, config->wTotalLength, &offset);
        if (ep == NULL || USB_EP_DESC_GET_XFERTYPE(ep) != USB_TRANSFER_TYPE_BULK) {
            continue;
        }
        if (USB_EP_DESC_GET_EP_DIR(ep)) {
            found.in_ep = ep->bEndpointAddress;
            found.in_mps = USB_EP_DESC_GET_MPS(ep);
        } else {
            found.out_ep = ep->bEndpointAddress;
            found.out_mps = USB_EP_DESC_GET_MPS(ep);
        }
    }
    found.valid = found.out_ep != 0 &&
                  (found.protocol != USB_PRINTER_PROTOCOL_BIDIRECTIONAL || found.in_ep != 0);
    if (!found.valid) {
        return false;
    }
    if (!candidate->valid || found.protocol > candidate->protocol) {
        *candidate = found;
    }
    return true;
}

static bool find_printer_interface(const usb_config_desc_t *config, printer_interface_t *candidate,
                                   bool *saw_1284_4)
{
    memset(candidate, 0, sizeof(*candidate));
    *saw_1284_4 = false;
    const usb_standard_desc_t *desc = (const usb_standard_desc_t *)config;
    int offset = 0;
    while ((desc = usb_parse_next_descriptor(desc, config->wTotalLength, &offset)) != NULL) {
        if (desc->bDescriptorType != USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            continue;
        }
        const usb_intf_desc_t *intf = (const usb_intf_desc_t *)desc;
        if (intf->bInterfaceClass == USB_PRINTER_CLASS &&
            intf->bInterfaceSubClass == USB_PRINTER_SUBCLASS &&
            intf->bInterfaceProtocol == USB_PRINTER_PROTOCOL_1284_4) {
            *saw_1284_4 = true;
        }
        evaluate_interface(config, intf, offset, candidate);
    }
    return candidate->valid;
}

static void in_transfer_cb(usb_transfer_t *transfer)
{
    s_in_in_flight = false;
    /* Pure streaming mode does not parse printer Bulk IN responses. */
    if (s_device != NULL && !s_device_gone && s_in_endpoint != 0) {
        transfer->num_bytes = s_in_transfer_size;
        if (usb_host_transfer_submit(transfer) == ESP_OK) {
            s_in_in_flight = true;
        }
    }
}

static void out_transfer_cb(usb_transfer_t *transfer)
{
    s_out_in_flight = false;
    usb_command_t *command = s_active_command;
    s_active_command = NULL;
    if (command == NULL) {
        return;
    }
    command->write_result.transfer_submitted = true;
    command->write_result.transfer_status = transfer->status;
    command->write_result.requested_bytes = transfer->num_bytes;
    command->write_result.actual_bytes = transfer->actual_num_bytes;

    if (!s_output_recovery_pending &&
        transfer->status == USB_TRANSFER_STATUS_COMPLETED &&
        transfer->actual_num_bytes == transfer->num_bytes) {
        command->write_result.error = ESP_OK;
        update_write_status(&command->write_result);
        complete_command(command, ESP_OK);
        return;
    }

    esp_err_t result = s_output_recovery_pending ? s_output_recovery_result : ESP_FAIL;
    if (!s_output_recovery_pending) {
        if (transfer->status == USB_TRANSFER_STATUS_NO_DEVICE) {
            result = ESP_ERR_INVALID_STATE;
        } else if (transfer->status == USB_TRANSFER_STATUS_TIMED_OUT) {
            result = ESP_ERR_TIMEOUT;
        }
        s_output_recovery_pending = true;
        s_output_recovery_result = result;
        s_report_transfer_error = true;
    }
    command->write_result.error = result;
    s_recovery_write_command = command;
}

static void request_output_recovery(esp_err_t result)
{
    if (s_output_recovery_pending) {
        return;
    }
    s_output_recovery_pending = true;
    s_output_recovery_result = result;
    if (s_device != NULL && s_out_endpoint != 0 && s_out_in_flight) {
        usb_host_endpoint_halt(s_device, s_out_endpoint);
        usb_host_endpoint_flush(s_device, s_out_endpoint);
    }
}

static void finish_output_recovery(void)
{
    if (!s_output_recovery_pending || s_out_in_flight) {
        return;
    }
    bool reset_attempted = false;
    esp_err_t reset_result = ESP_ERR_INVALID_STATE;
    if (s_device != NULL && !s_device_gone && s_interface_claimed && s_out_endpoint != 0) {
        usb_host_endpoint_halt(s_device, s_out_endpoint);
        usb_host_endpoint_flush(s_device, s_out_endpoint);
        usb_host_endpoint_clear(s_device, s_out_endpoint);
        reset_attempted = true;
        reset_result = control_request(USB_PRINTER_REQ_SOFT_RESET, false, 0, NULL, 0, NULL);
    }
    if (s_recovery_write_command != NULL) {
        s_recovery_write_command->write_result.reset_attempted = reset_attempted;
        s_recovery_write_command->write_result.reset_result = reset_result;
        update_write_status(&s_recovery_write_command->write_result);
        complete_command(s_recovery_write_command,
                         s_recovery_write_command->write_result.error);
        s_recovery_write_command = NULL;
    }
    if (s_abort_command != NULL) {
        update_reset_status(reset_attempted, reset_result);
        complete_command(s_abort_command, reset_result);
        s_abort_command = NULL;
    }
    s_output_recovery_pending = false;
}

static void detach_device(void)
{
    if (s_device == NULL || s_out_in_flight || s_in_in_flight) {
        return;
    }
    if (s_active_command != NULL) {
        complete_command(s_active_command, ESP_ERR_INVALID_STATE);
        s_active_command = NULL;
    }
    if (s_recovery_write_command != NULL) {
        s_recovery_write_command->write_result.error = ESP_ERR_INVALID_STATE;
        s_recovery_write_command->write_result.reset_attempted = false;
        s_recovery_write_command->write_result.reset_result = ESP_ERR_INVALID_STATE;
        update_write_status(&s_recovery_write_command->write_result);
        complete_command(s_recovery_write_command, ESP_ERR_INVALID_STATE);
        s_recovery_write_command = NULL;
    }
    if (s_abort_command != NULL) {
        complete_command(s_abort_command, ESP_ERR_INVALID_STATE);
        s_abort_command = NULL;
    }
    if (s_interface_claimed) {
        usb_host_interface_release(s_client, s_device, s_interface_number);
        s_interface_claimed = false;
    }
    usb_host_device_close(s_client, s_device);
    s_device = NULL;
    s_device_gone = false;
    s_configuration_value = 0;
    s_interface_number = 0;
    s_out_endpoint = 0;
    s_in_endpoint = 0;
    s_output_recovery_pending = false;

    if (xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        const bool host_initialized = s_status.host_initialized;
        memset(&s_status, 0, sizeof(s_status));
        s_status.host_initialized = host_initialized;
        snprintf(s_status.state, sizeof(s_status.state), "host_ready_no_device");
        snprintf(s_status.error, sizeof(s_status.error),
                 "USB Host ready; no USB device detected");
        xSemaphoreGive(s_status_lock);
    }
    ESP_LOGW(TAG, "USB printer disconnected");
}

static esp_err_t attach_device(uint8_t address)
{
    if (s_device != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    status_state("enumerating");
    ESP_LOGI(TAG, "Opening USB device at address %u", address);
    ESP_RETURN_ON_ERROR(usb_host_device_open(s_client, address, &s_device), TAG, "open device failed");

    const usb_device_desc_t *device_desc = NULL;
    const usb_config_desc_t *config = NULL;
    usb_device_info_t device_info = {0};
    esp_err_t err = usb_host_get_device_descriptor(s_device, &device_desc);
    if (err == ESP_OK) {
        err = usb_host_get_active_config_descriptor(s_device, &config);
    }
    if (err == ESP_OK) {
        usb_host_device_info(s_device, &device_info);
    }

    printer_interface_t intf = {0};
    bool saw_1284_4 = false;
    if (err != ESP_OK || !find_printer_interface(config, &intf, &saw_1284_4)) {
        if (xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
            s_status.connected = true;
            s_status.supported = false;
            s_status.vid = device_desc != NULL ? device_desc->idVendor : 0;
            s_status.pid = device_desc != NULL ? device_desc->idProduct : 0;
            snprintf(s_status.speed, sizeof(s_status.speed), "%s", speed_name(device_info.speed));
            snprintf(s_status.state, sizeof(s_status.state), "unsupported");
            snprintf(s_status.error, sizeof(s_status.error), "%s",
                     saw_1284_4 ? "IEEE 1284.4 printer protocol is not supported"
                                : "Connected USB device has no supported Printer Class interface");
            xSemaphoreGive(s_status_lock);
        }
        ESP_LOGE(TAG, "%s",
                 saw_1284_4 ? "USB printer only exposes unsupported IEEE 1284.4 protocol"
                            : "USB device has no supported Printer Class interface");
        return ESP_ERR_NOT_SUPPORTED;
    }

    err = usb_host_interface_claim(s_client, s_device, intf.interface_number, intf.alternate_setting);
    if (err != ESP_OK) {
        usb_host_device_close(s_client, s_device);
        s_device = NULL;
        return err;
    }
    s_interface_claimed = true;
    s_configuration_value = config->bConfigurationValue;
    s_interface_number = intf.interface_number;
    s_out_endpoint = intf.out_ep;
    s_in_endpoint = intf.in_ep;
    s_in_transfer_size = intf.in_mps > 0 ? usb_round_up_to_mps(512, intf.in_mps) : 0;

    if (s_out_transfer == NULL) {
        err = usb_host_transfer_alloc(APP_USB_WRITE_CHUNK_SIZE, 0, &s_out_transfer);
    }
    if (err == ESP_OK && intf.in_ep != 0 && s_in_transfer == NULL) {
        err = usb_host_transfer_alloc(s_in_transfer_size, 0, &s_in_transfer);
    }
    if (err != ESP_OK) {
        status_error("Cannot allocate USB transfer");
        usb_host_interface_release(s_client, s_device, intf.interface_number);
        s_interface_claimed = false;
        usb_host_device_close(s_client, s_device);
        s_device = NULL;
        return err;
    }

    s_out_transfer->device_handle = s_device;
    s_out_transfer->bEndpointAddress = intf.out_ep;
    s_out_transfer->callback = out_transfer_cb;
    if (s_in_transfer != NULL && intf.in_ep != 0) {
        s_in_transfer->device_handle = s_device;
        s_in_transfer->bEndpointAddress = intf.in_ep;
        s_in_transfer->callback = in_transfer_cb;
    }

    if (xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        s_status.connected = true;
        s_status.supported = true;
        s_status.ready = false;
        s_status.vid = device_desc->idVendor;
        s_status.pid = device_desc->idProduct;
        s_status.interface_number = intf.interface_number;
        s_status.alternate_setting = intf.alternate_setting;
        s_status.protocol = intf.protocol;
        s_status.bulk_out_endpoint = intf.out_ep;
        s_status.bulk_in_endpoint = intf.in_ep;
        snprintf(s_status.speed, sizeof(s_status.speed), "%s", speed_name(device_info.speed));
        snprintf(s_status.state, sizeof(s_status.state), "enumerating");
        s_status.error[0] = '\0';
        xSemaphoreGive(s_status_lock);
    }

    query_device_id();
    refresh_port_status();
    if (s_in_transfer != NULL && intf.in_ep != 0) {
        s_in_transfer->num_bytes = s_in_transfer_size;
        if (usb_host_transfer_submit(s_in_transfer) == ESP_OK) {
            s_in_in_flight = true;
        } else {
            status_error("Cannot start USB Bulk IN status channel");
        }
    }
    ESP_LOGI(TAG, "Printer ready: VID=%04x PID=%04x speed=%s protocol=%u OUT=0x%02x IN=0x%02x",
             device_desc->idVendor, device_desc->idProduct, speed_name(device_info.speed),
             intf.protocol, intf.out_ep, intf.in_ep);
    return ESP_OK;
}

static void client_event_cb(const usb_host_client_event_msg_t *event, void *arg)
{
    (void)arg;
    if (event->event == USB_HOST_CLIENT_EVENT_NEW_DEV && s_device == NULL) {
        s_new_device_address = event->new_dev.address;
    } else if (event->event == USB_HOST_CLIENT_EVENT_DEV_GONE &&
               event->dev_gone.dev_hdl == s_device) {
        s_device_gone = true;
        s_report_disconnect = true;
    }
}

static void process_command(usb_command_t *command)
{
    if (command->type == USB_COMMAND_WRITE) {
        command->write_result.requested_bytes = command->len;
        command->write_result.actual_bytes = 0;
        command->write_result.transfer_submitted = false;
        command->write_result.transfer_status = USB_TRANSFER_STATUS_ERROR;
        command->write_result.reset_attempted = false;
        command->write_result.reset_result = ESP_OK;
        bool printer_ready = false;
        if (s_status_lock != NULL &&
            xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
            printer_ready = s_status.ready;
            xSemaphoreGive(s_status_lock);
        }
        if (s_device == NULL || s_device_gone || s_out_transfer == NULL ||
            s_active_command != NULL || command->len > APP_USB_WRITE_CHUNK_SIZE ||
            (!command->allow_not_ready && !printer_ready)) {
            command->write_result.error = ESP_ERR_INVALID_STATE;
            update_write_status(&command->write_result);
            complete_command(command, ESP_ERR_INVALID_STATE);
            return;
        }
        memcpy(s_out_transfer->data_buffer, command->data, command->len);
        s_out_transfer->num_bytes = command->len;
        s_out_transfer->flags = 0;
        s_active_command = command;
        s_out_in_flight = true;
        s_out_deadline_us = esp_timer_get_time() + (int64_t)APP_USB_WRITE_TIMEOUT_MS * 1000;
        esp_err_t err = usb_host_transfer_submit(s_out_transfer);
        if (err != ESP_OK) {
            s_out_in_flight = false;
            s_active_command = NULL;
            command->write_result.error = err;
            update_write_status(&command->write_result);
            complete_command(command, err);
        }
    } else if (command->type == USB_COMMAND_ABORT) {
        if (s_active_command != NULL || s_out_in_flight) {
            if (s_abort_command != NULL) {
                complete_command(command, ESP_ERR_INVALID_STATE);
            } else {
                s_abort_command = command;
                request_output_recovery(ESP_ERR_INVALID_STATE);
            }
        } else {
            s_output_recovery_pending = true;
            s_output_recovery_result = ESP_ERR_INVALID_STATE;
            s_abort_command = command;
        }
    } else if (command->type == USB_COMMAND_SOFT_RESET) {
        if (s_device == NULL || s_device_gone || !s_interface_claimed || s_out_in_flight) {
            complete_command(command, ESP_ERR_INVALID_STATE);
            return;
        }
        complete_command(command,
                         control_request(USB_PRINTER_REQ_SOFT_RESET, false, 0, NULL, 0, NULL));
    } else if (command->type == USB_COMMAND_PORT_CYCLE) {
        if (s_port_power_cycle_pending || s_out_in_flight) {
            complete_command(command, ESP_ERR_INVALID_STATE);
            return;
        }
        const esp_err_t err = usb_host_lib_set_root_port_power(false);
        if (err == ESP_OK) {
            s_port_power_cycle_pending = true;
            s_port_power_on_attempts = 0;
            s_port_power_on_deadline_us =
                esp_timer_get_time() + (int64_t)APP_USB_PORT_POWER_CYCLE_MS * 1000;
            if (xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
                s_status.connected = false;
                s_status.ready = false;
                snprintf(s_status.state, sizeof(s_status.state), "port_cycling");
                xSemaphoreGive(s_status_lock);
            }
        }
        complete_command(command, err);
    }
}

static void usb_client_task(void *arg)
{
    (void)arg;
    const usb_host_client_config_t config = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };
    ESP_ERROR_CHECK(usb_host_client_register(&config, &s_client));
    int64_t next_device_scan_us = 0;

    while (true) {
        esp_err_t err = usb_host_client_handle_events(s_client, pdMS_TO_TICKS(20));
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "client event error: %s", esp_err_to_name(err));
        }
        if (s_out_in_flight && esp_timer_get_time() >= s_out_deadline_us) {
            status_error("USB Bulk OUT timed out");
            status_state("transfer_error");
            request_output_recovery(ESP_ERR_TIMEOUT);
        }
        if (s_report_transfer_error) {
            s_report_transfer_error = false;
            status_error("USB Bulk OUT transfer failed");
            status_state("transfer_error");
        }
        if (s_report_disconnect) {
            s_report_disconnect = false;
            if (xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
                s_status.connected = false;
                s_status.ready = false;
                snprintf(s_status.state, sizeof(s_status.state), "disconnected");
                xSemaphoreGive(s_status_lock);
            }
        }
        finish_output_recovery();
        if (s_port_power_cycle_pending &&
            esp_timer_get_time() >= s_port_power_on_deadline_us) {
            const esp_err_t power_err = usb_host_lib_set_root_port_power(true);
            if (power_err == ESP_OK) {
                s_port_power_cycle_pending = false;
                status_state("waiting_reenumeration");
            } else {
                s_port_power_on_attempts++;
                if (s_port_power_on_attempts >= 20) {
                    s_port_power_cycle_pending = false;
                    status_state("port_cycle_error");
                    status_error("Cannot restore USB root port power");
                } else {
                    s_port_power_on_deadline_us =
                        esp_timer_get_time() + 100000;
                }
            }
        }
        if (s_device_gone) {
            detach_device();
        }
        const int64_t now_us = esp_timer_get_time();
        if (s_device == NULL && s_new_device_address == 0 && now_us >= next_device_scan_us) {
            uint8_t addresses[4] = {0};
            int address_count = 0;
            const esp_err_t scan_err =
                usb_host_device_addr_list_fill(sizeof(addresses), addresses, &address_count);
            if (scan_err == ESP_OK && address_count > 0) {
                s_new_device_address = addresses[0];
                ESP_LOGI(TAG, "USB device discovered by address scan at address %u",
                         s_new_device_address);
            } else if (scan_err != ESP_OK) {
                ESP_LOGW(TAG, "USB device address scan failed: %s", esp_err_to_name(scan_err));
            }
            next_device_scan_us =
                now_us + (int64_t)USB_DEVICE_SCAN_INTERVAL_MS * 1000;
        }
        if (s_new_device_address != 0 && s_device == NULL) {
            const uint8_t address = s_new_device_address;
            s_new_device_address = 0;
            ESP_LOGI(TAG, "USB new device detected at address %u", address);
            const esp_err_t attach_err = attach_device(address);
            if (attach_err != ESP_OK) {
                if (attach_err != ESP_ERR_NOT_SUPPORTED) {
                    char message[96];
                    snprintf(message, sizeof(message), "USB device attach failed: %s",
                             esp_err_to_name(attach_err));
                    status_error(message);
                    ESP_LOGE(TAG, "%s", message);
                }
            }
        }

        const bool force_status_query =
            atomic_exchange(&s_force_status_query, false);
        if (s_device != NULL && !s_device_gone && s_interface_claimed && !s_out_in_flight &&
            (force_status_query || esp_timer_get_time() >= s_next_status_query_us)) {
            refresh_port_status();
        }
        usb_command_t *command = NULL;
        if (xQueueReceive(s_command_queue, &command, 0) == pdTRUE) {
            process_command(command);
        }
    }
}

static void usb_daemon_task(void *arg)
{
    (void)arg;
    const usb_host_config_t config = {
        .skip_phy_setup = false,
        .root_port_unpowered = false,
        .intr_flags = ESP_INTR_FLAG_LOWMED,
        .peripheral_map = BIT0,
    };
    esp_err_t err = usb_host_install(&config);
    if (err == ESP_OK) {
        if (xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
            s_status.host_initialized = true;
            snprintf(s_status.state, sizeof(s_status.state), "host_ready_no_device");
            snprintf(s_status.error, sizeof(s_status.error),
                     "USB Host ready; no USB device detected");
            xSemaphoreGive(s_status_lock);
        }
        ESP_LOGI(TAG, "USB Host ready; waiting for a device on GPIO19 D-/GPIO20 D+");
        xEventGroupSetBits(s_host_events, USB_HOST_READY_BIT);
        while (true) {
            uint32_t flags = 0;
            usb_host_lib_handle_events(portMAX_DELAY, &flags);
        }
    } else {
        status_error("USB Host initialization failed");
        status_state("error");
        ESP_LOGE(TAG, "USB Host install failed: %s", esp_err_to_name(err));
        xEventGroupSetBits(s_host_events, USB_HOST_FAILED_BIT);
    }
    vTaskDelete(NULL);
}

esp_err_t usb_printer_init(void)
{
    s_status_lock = xSemaphoreCreateMutex();
    s_submit_lock = xSemaphoreCreateMutex();
    s_command_done = xSemaphoreCreateBinary();
    s_command_queue = xQueueCreate(4, sizeof(usb_command_t *));
    s_host_events = xEventGroupCreate();
    if (s_status_lock == NULL || s_submit_lock == NULL || s_command_done == NULL ||
        s_command_queue == NULL || s_host_events == NULL) {
        return ESP_ERR_NO_MEM;
    }
    status_error("Waiting for USB printer");
    status_state("starting");
    if (xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        snprintf(s_status.last_transfer_status, sizeof(s_status.last_transfer_status), "none");
        s_status.last_reset_result = ESP_OK;
        xSemaphoreGive(s_status_lock);
    }
    if (xTaskCreatePinnedToCore(usb_daemon_task, "usb_host", 4096, NULL, 3, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    EventBits_t bits = xEventGroupWaitBits(
        s_host_events, USB_HOST_READY_BIT | USB_HOST_FAILED_BIT, pdFALSE, pdFALSE,
        pdMS_TO_TICKS(5000));
    if ((bits & USB_HOST_READY_BIT) == 0) {
        return (bits & USB_HOST_FAILED_BIT) != 0 ? ESP_FAIL : ESP_ERR_TIMEOUT;
    }
    if (xTaskCreatePinnedToCore(usb_client_task, "usb_printer", 8192, NULL, 4, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void usb_printer_get_status(usb_printer_status_t *status)
{
    memset(status, 0, sizeof(*status));
    if (s_status_lock != NULL && xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        *status = s_status;
        xSemaphoreGive(s_status_lock);
    }
}

static esp_err_t submit_command(usb_command_type_t type, const uint8_t *data, size_t len,
                                bool allow_not_ready,
                                usb_printer_write_result_t *write_result)
{
    if (s_command_queue == NULL || s_submit_lock == NULL || s_command_done == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_submit_lock, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    xSemaphoreTake(s_command_done, 0);
    usb_command_t command = {
        .type = type,
        .data = data,
        .len = len,
        .result = ESP_FAIL,
        .allow_not_ready = allow_not_ready,
        .done = s_command_done,
    };
    usb_command_t *command_ptr = &command;
    if (xQueueSend(s_command_queue, &command_ptr, pdMS_TO_TICKS(2000)) != pdTRUE) {
        xSemaphoreGive(s_submit_lock);
        return ESP_ERR_TIMEOUT;
    }
    if (s_client != NULL) {
        usb_host_client_unblock(s_client);
    }
    xSemaphoreTake(s_command_done, portMAX_DELAY);
    const esp_err_t result = command.result;
    if (write_result != NULL) {
        *write_result = command.write_result;
    }
    xSemaphoreGive(s_submit_lock);
    return result;
}

esp_err_t usb_printer_write(const uint8_t *data, size_t len,
                            usb_printer_write_result_t *result)
{
    if (data == NULL || len == 0 || len > APP_USB_WRITE_CHUNK_SIZE) {
        return ESP_ERR_INVALID_ARG;
    }
    if (result != NULL) {
        memset(result, 0, sizeof(*result));
        result->error = ESP_FAIL;
        result->transfer_status = USB_TRANSFER_STATUS_ERROR;
        result->requested_bytes = len;
        result->reset_result = ESP_OK;
    }
    return submit_command(USB_COMMAND_WRITE, data, len, false, result);
}

esp_err_t usb_printer_soft_reset(void)
{
    return submit_command(USB_COMMAND_SOFT_RESET, NULL, 0, false, NULL);
}

esp_err_t usb_printer_abort_output(void)
{
    return submit_command(USB_COMMAND_ABORT, NULL, 0, false, NULL);
}

esp_err_t usb_printer_purge_language(usb_printer_write_result_t *result)
{
    return submit_command(USB_COMMAND_WRITE, s_language_purge_sequence,
                          sizeof(s_language_purge_sequence) - 1, true, result);
}

esp_err_t usb_printer_cycle_port(void)
{
    return submit_command(USB_COMMAND_PORT_CYCLE, NULL, 0, false, NULL);
}

void usb_printer_set_active_job(uint32_t job_id)
{
    if (s_status_lock != NULL && xSemaphoreTake(s_status_lock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        s_status.active_job_id = job_id;
        xSemaphoreGive(s_status_lock);
    }
    atomic_store(&s_force_status_query, true);
    if (s_client != NULL) {
        usb_host_client_unblock(s_client);
    }
}
