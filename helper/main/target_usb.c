/*
 * The module over USB: the S3 is the USB host (its native "USB" port) and
 * talks to the USB-UART chip on the T-Call, like the Mac does.
 *
 * The T-Call A7670E V1.0 has a CH9102. It is a standard CDC-ACM device, which
 * esp-serial-flasher's own USB port does not know (it would send it the CH340
 * vendor commands), so this file has its own small port. CP210x and CH340/341
 * use Espressif's drivers.
 *
 * The USB host only runs between usb_target_open() and usb_target_close().
 */
#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp32_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "usb/cdc_acm_host.h"
#include "usb/usb_host.h"
#include "usb/vcp_ch34x.h"
#include "usb/vcp_cp210x.h"
#include "helper.h"
#include "target_usb.h"

static const char *TAG = "usb";

#define ATTACH_TIMEOUT_MS 2000   // no USB device after this: use the wires
#define VID_SILABS        0x10C4
#define VID_WCH           0x1A86

static cdc_acm_dev_hdl_t s_dev;
static StreamBufferHandle_t s_rx;
static SemaphoreHandle_t s_attached;   // a USB device has enumerated
static SemaphoreHandle_t s_lib_done;   // the USB library task has ended
static volatile uint16_t s_vid, s_pid;
static volatile bool s_gone;
static int64_t s_deadline;

static void lib_task(void *arg)
{
    (void)arg;
    bool no_clients = false, all_free = false;
    while (!no_clients || !all_free) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            no_clients = true;
            // ESP_OK: nothing left to free, so no ALL_FREE event will follow.
            all_free = usb_host_device_free_all() == ESP_OK;
        }
        if (flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) {
            all_free = true;
        }
    }
    xSemaphoreGive(s_lib_done);
    vTaskDelete(NULL);
}

static void on_new_device(usb_device_handle_t dev)
{
    const usb_device_desc_t *desc;
    if (usb_host_get_device_descriptor(dev, &desc) == ESP_OK) {
        s_vid = desc->idVendor;
        s_pid = desc->idProduct;
        xSemaphoreGive(s_attached);
    }
}

static bool on_data(const uint8_t *data, size_t len, void *arg)
{
    (void)arg;
    if (xStreamBufferSend(s_rx, data, len, 0) != len) {
        ESP_LOGW(TAG, "receive buffer full");
    }
    return true;
}

static void on_event(const cdc_acm_host_dev_event_data_t *event, void *arg)
{
    (void)arg;
    if (event->type == CDC_ACM_HOST_DEVICE_DISCONNECTED) {
        ESP_LOGW(TAG, "unplugged");
        s_gone = true;   // closed by usb_target_close()
    } else if (event->type == CDC_ACM_HOST_ERROR) {
        ESP_LOGW(TAG, "transfer error %d", event->data.error);
    }
}

static esp_err_t open_device(void)
{
    const cdc_acm_host_device_config_t cfg = {
        .connection_timeout_ms = 1000,
        .out_buffer_size = 4096,
        .in_buffer_size = 512,
        .event_cb = on_event,
        .data_cb = on_data,
    };
    if (s_vid == VID_SILABS) {
        return cp210x_vcp_open(s_pid, 0, &cfg, &s_dev);
    }
    if (s_vid == VID_WCH && (s_pid == CH340_PID || s_pid == CH340_PID_1 || s_pid == CH341_PID)) {
        return ch34x_vcp_open(s_pid, 0, &cfg, &s_dev);
    }
    return cdc_acm_host_open(s_vid, s_pid, 0, &cfg, &s_dev);   // CH9102 and other CDC-ACM chips
}

esp_err_t usb_target_open(void)
{
    s_vid = s_pid = 0;
    s_gone = false;
    if (!s_rx) {
        s_rx = xStreamBufferCreate(4096, 1);
        s_attached = xSemaphoreCreateBinary();
        s_lib_done = xSemaphoreCreateBinary();
        ESP_RETURN_ON_FALSE(s_rx && s_attached && s_lib_done, ESP_ERR_NO_MEM, TAG, "out of memory");
    }
    xSemaphoreTake(s_attached, 0);
    xStreamBufferReset(s_rx);

    const usb_host_config_t host = { .intr_flags = ESP_INTR_FLAG_LEVEL1 };
    ESP_RETURN_ON_ERROR(usb_host_install(&host), TAG, "USB host");
    if (xTaskCreate(lib_task, "usb_lib", 4096, NULL, 15, NULL) != pdPASS) {
        usb_host_uninstall();
        return ESP_ERR_NO_MEM;
    }
    const cdc_acm_host_driver_config_t driver = {
        .driver_task_stack_size = 4096,
        .driver_task_priority = 14,
        .xCoreID = tskNO_AFFINITY,
        .new_dev_cb = on_new_device,
    };
    // Without a client the library task never ends, so this one is fatal.
    ESP_ERROR_CHECK(cdc_acm_host_install(&driver));

    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (xSemaphoreTake(s_attached, pdMS_TO_TICKS(ATTACH_TIMEOUT_MS))) {
        err = open_device();
        if (err == ESP_OK) {
            // Both released, or the module would sit in reset; then 115200 8N1.
            err = cdc_acm_host_set_control_line_state(s_dev, false, false);
        }
        if (err == ESP_OK) {
            err = usb_target_set_baud(TGT_BAUD_START);
        }
        ESP_LOGI(TAG, "device %04x:%04x: %s", s_vid, s_pid, esp_err_to_name(err));
        if (err == ESP_ERR_NOT_FOUND) {
            err = ESP_ERR_NOT_SUPPORTED;   // something is plugged in, but not a serial chip
        }
    }
    if (err != ESP_OK) {
        usb_target_close();
    }
    return err;
}

void usb_target_close(void)
{
    if (s_dev) {
        cdc_acm_host_close(s_dev);
        s_dev = NULL;
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(cdc_acm_host_uninstall());
    // Bounded: a job that never ends would keep the helper awake on the car's battery.
    if (xSemaphoreTake(s_lib_done, pdMS_TO_TICKS(5000))) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(usb_host_uninstall());
    } else {
        ESP_LOGE(TAG, "USB host did not stop");
    }
}

void usb_target_id(uint16_t *vid, uint16_t *pid)
{
    *vid = s_vid;
    *pid = s_pid;
}

esp_err_t usb_target_set_baud(uint32_t baud)
{
    const cdc_acm_line_coding_t coding = { .dwDTERate = baud, .bDataBits = 8 };   // 8N1
    return s_gone ? ESP_FAIL : cdc_acm_host_line_coding_set(s_dev, &coding);
}

size_t usb_target_read(void *buf, size_t len, uint32_t timeout_ms)
{
    int64_t end = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    size_t got = 0;
    while (got < len) {
        int64_t left = end - esp_timer_get_time();
        // Short waits, so an unplugged cable ends the read.
        TickType_t wait = left <= 0 || s_gone ? 0 : pdMS_TO_TICKS(left > 100000 ? 100 : left / 1000);
        size_t n = xStreamBufferReceive(s_rx, (uint8_t *)buf + got, len - got, wait);
        got += n;
        if (n == 0 && (left <= 0 || s_gone)) {
            break;
        }
    }
    return got;
}

// ---------------------------------------------------------------------------
// Reset through DTR/RTS and the T-Call's two auto-reset transistors, as
// esptool does it: RTS alone pulls EN low, DTR alone pulls IO0 low.
// ---------------------------------------------------------------------------
static void lines(bool dtr, bool rts)
{
    if (!s_gone && cdc_acm_host_set_control_line_state(s_dev, dtr, rts) != ESP_OK) {
        ESP_LOGW(TAG, "DTR/RTS failed");
    }
}

void usb_target_reset(void)
{
    lines(false, true);
    vTaskDelay(pdMS_TO_TICKS(CONFIG_SERIAL_FLASHER_RESET_HOLD_TIME_MS));
    xStreamBufferReset(s_rx);
    lines(false, false);
}

// ---------------------------------------------------------------------------
// esp-serial-flasher port
// ---------------------------------------------------------------------------
static void port_enter_bootloader(esp_loader_port_t *port)
{
    (void)port;
    lines(false, true);
    vTaskDelay(pdMS_TO_TICKS(CONFIG_SERIAL_FLASHER_RESET_HOLD_TIME_MS));
    xStreamBufferReset(s_rx);
    lines(true, false);
    vTaskDelay(pdMS_TO_TICKS(CONFIG_SERIAL_FLASHER_BOOT_HOLD_TIME_MS));
    lines(false, false);
}

static void port_reset(esp_loader_port_t *port)
{
    (void)port;
    usb_target_reset();
}

static void port_start_timer(esp_loader_port_t *port, uint32_t ms)
{
    (void)port;
    s_deadline = esp_timer_get_time() + (int64_t)ms * 1000;
}

static uint32_t port_remaining(esp_loader_port_t *port)
{
    (void)port;
    int64_t left = (s_deadline - esp_timer_get_time()) / 1000;
    return left > 0 ? (uint32_t)left : 0;
}

static void port_delay(esp_loader_port_t *port, uint32_t ms)
{
    (void)port;
    vTaskDelay(pdMS_TO_TICKS(ms));
}

static esp_loader_error_t port_baud(esp_loader_port_t *port, uint32_t baud)
{
    (void)port;
    return usb_target_set_baud(baud) == ESP_OK ? ESP_LOADER_SUCCESS : ESP_LOADER_ERROR_FAIL;
}

static esp_loader_error_t port_write(esp_loader_port_t *port, const uint8_t *data, uint16_t size, uint32_t timeout)
{
    (void)port;
    if (s_gone) {
        return ESP_LOADER_ERROR_FAIL;
    }
    esp_err_t err = cdc_acm_host_data_tx_blocking(s_dev, data, size, timeout);
    return err == ESP_OK ? ESP_LOADER_SUCCESS
         : err == ESP_ERR_TIMEOUT ? ESP_LOADER_ERROR_TIMEOUT : ESP_LOADER_ERROR_FAIL;
}

static esp_loader_error_t port_read(esp_loader_port_t *port, uint8_t *data, uint16_t size, uint32_t timeout)
{
    (void)port;
    return usb_target_read(data, size, timeout) == size ? ESP_LOADER_SUCCESS : ESP_LOADER_ERROR_TIMEOUT;
}

// No init/deinit: the port lives from usb_target_open() to usb_target_close().
static const esp_loader_port_ops_t k_ops = {
    .enter_bootloader = port_enter_bootloader,
    .reset_target = port_reset,
    .start_timer = port_start_timer,
    .remaining_time = port_remaining,
    .delay_ms = port_delay,
    .change_transmission_rate = port_baud,
    .write = port_write,
    .read = port_read,
};

esp_loader_port_t *usb_target_port(void)
{
    static esp_loader_port_t port = { .ops = &k_ops };
    return &port;
}
