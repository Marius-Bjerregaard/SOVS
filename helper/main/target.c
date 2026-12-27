/*
 * Flashing the OVMS module through its ROM serial bootloader.
 *
 * The T-Call's own USB-UART chip (CH9102) stays connected to the same UART0
 * lines through 470 Ω resistors, and its auto-reset transistors stay on EN and
 * IO0 (both have 10 kΩ pull-ups). So the helper:
 *   - drives EN and IO0 open drain (only ever pulls them low),
 *   - drives its TX only while it is flashing,
 *   - leaves all four lines high impedance the rest of the time,
 * and USB flashing from the Mac keeps working as before.
 *
 * With the module's USB cable in the S3's own "USB" port, every job goes over
 * USB instead (target_usb.c) and the four lines are not touched.
 *
 * Every part is MD5-verified by the module after writing (esp-serial-flasher
 * does that in esp_loader_flash_finish). A failed write is retried with the
 * whole image; the image stays in the helper, so the module can always be
 * flashed again.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_loader.h"
#include "esp32_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "helper.h"
#include "target_usb.h"

static const char *TAG = "target";

static SemaphoreHandle_t s_lock;
static tgt_status_t s_status;
static char s_bootlog[2048];
static size_t s_bootlog_len;
static bool s_usb;    // this job goes over USB, not over the wires
static bool s_in_loader;   // the module may be in its ROM bootloader: restart it before leaving

static void set_status(tgt_state_t state, int percent, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void set_status(tgt_state_t state, int percent, const char *fmt, ...)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = state;
    if (percent >= 0) {
        s_status.percent = percent;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_status.message, sizeof(s_status.message), fmt, ap);
    va_end(ap);
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "%s", s_status.message);
}

static void release_pin(gpio_num_t pin)
{
    gpio_reset_pin(pin);
    gpio_set_pull_mode(pin, GPIO_FLOATING);
    gpio_set_direction(pin, GPIO_MODE_INPUT);
}

void target_release_pins(void)
{
    if (uart_is_driver_installed(TGT_UART)) {
        uart_driver_delete(TGT_UART);
    }
    release_pin(TGT_PIN_TX);
    release_pin(TGT_PIN_RX);
    release_pin(TGT_PIN_EN);
    release_pin(TGT_PIN_IO0);
}

static void drive_open_drain(gpio_num_t pin)
{
    gpio_reset_pin(pin);
    gpio_set_pull_mode(pin, GPIO_FLOATING);
    gpio_set_level(pin, 1);   // released before it becomes an output: no reset glitch
    gpio_set_direction(pin, GPIO_MODE_OUTPUT_OD);
}

// ---------------------------------------------------------------------------
// esp-serial-flasher port: the library's UART port, with our own pin set-up
// ---------------------------------------------------------------------------
static esp_loader_error_t port_init(esp_loader_port_t *port)
{
    esp32_port_t *p = container_of(port, esp32_port_t, port);
    uart_config_t cfg = {
        .baud_rate = (int)p->baud_rate,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    drive_open_drain(TGT_PIN_EN);
    drive_open_drain(TGT_PIN_IO0);
    // Strong TX: the CH9102 sits on the same line behind 470 Ω.
    gpio_set_drive_capability(TGT_PIN_TX, GPIO_DRIVE_CAP_3);
    if (uart_param_config(TGT_UART, &cfg) != ESP_OK
            || uart_set_pin(TGT_UART, TGT_PIN_TX, TGT_PIN_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK
            || uart_driver_install(TGT_UART, 4096, 0, 0, NULL, 0) != ESP_OK) {
        return ESP_LOADER_ERROR_FAIL;
    }
    return ESP_LOADER_SUCCESS;
}

static void port_deinit(esp_loader_port_t *port)
{
    (void)port;
    target_release_pins();
}

static esp_loader_port_ops_t s_ops;
static bool s_stub;   // flasher stub running (else the ROM loader: smaller blocks)

// ---------------------------------------------------------------------------
// Partition table check
// ---------------------------------------------------------------------------

// Finds the partition the app boots from (factory, else ota_0) in a binary
// partition table. Returns false when the table has none.
static bool table_app_slot(const uint8_t *table, size_t len, uint32_t *offset, uint32_t *size)
{
    bool found = false;
    for (size_t pos = 0; pos + 32 <= len; pos += 32) {
        const uint8_t *e = table + pos;
        if (e[0] != 0xAA || e[1] != 0x50) {
            break;   // end marker (0xFF…) or the MD5 entry (0xEB 0xEB)
        }
        uint8_t type = e[2], subtype = e[3];
        uint32_t off, sz;
        memcpy(&off, e + 4, 4);
        memcpy(&sz, e + 8, 4);
        if (type == 0x00 && (subtype == 0x00 || (subtype == 0x10 && !found))) {
            *offset = off;
            *size = sz;
            found = true;
            if (subtype == 0x00) {
                break;
            }
        }
    }
    return found;
}

// ---------------------------------------------------------------------------
// The flash job
// ---------------------------------------------------------------------------
static uint8_t s_buf[4096];

static const char *loader_err(esp_loader_error_t e)
{
    switch (e) {
    case ESP_LOADER_SUCCESS:            return "ok";
    case ESP_LOADER_ERROR_TIMEOUT:      return "timeout";
    case ESP_LOADER_ERROR_IMAGE_SIZE:   return "image too large for the module";
    case ESP_LOADER_ERROR_INVALID_MD5:  return "MD5 mismatch after writing";
    case ESP_LOADER_ERROR_INVALID_TARGET: return "unknown chip";
    case ESP_LOADER_ERROR_UNSUPPORTED_CHIP: return "unsupported chip";
    case ESP_LOADER_ERROR_INVALID_RESPONSE: return "invalid response";
    default:                            return "error";
    }
}

static esp_loader_error_t connect(esp_loader_t *loader, esp32_port_t *port)
{
    esp_loader_port_t *base = &port->port;
    memset(port, 0, sizeof(*port));
    port->port.ops = &s_ops;
    port->baud_rate = TGT_BAUD_START;
    port->uart_port = TGT_UART;
    port->uart_rx_pin = TGT_PIN_RX;
    port->uart_tx_pin = TGT_PIN_TX;
    port->reset_pin = TGT_PIN_EN;
    port->boot_pin = TGT_PIN_IO0;

    if (s_usb) {
        base = usb_target_port();
    }
    s_in_loader = true;
    esp_loader_error_t err = esp_loader_init_serial(loader, base);
    if (err != ESP_LOADER_SUCCESS) {
        return err;
    }
    esp_loader_connect_args_t args = ESP_LOADER_CONNECT_DEFAULT();
    err = esp_loader_connect_with_stub(loader, &args);
    s_stub = err == ESP_LOADER_SUCCESS;
    if (!s_stub) {
        ESP_LOGW(TAG, "stub connect failed (%s), trying the ROM loader", loader_err(err));
        err = esp_loader_connect(loader, &args);
    }
    if (err != ESP_LOADER_SUCCESS) {
        return err;
    }
    if (esp_loader_get_target(loader) != ESP32_CHIP) {
        return ESP_LOADER_ERROR_UNSUPPORTED_CHIP;   // the T-Call is a classic ESP32
    }
    if (esp_loader_change_transmission_rate(loader, TGT_BAUD_FAST) != ESP_LOADER_SUCCESS) {
        ESP_LOGW(TAG, "staying at %d baud", TGT_BAUD_START);
    }
    return ESP_LOADER_SUCCESS;
}

static esp_loader_error_t write_part(esp_loader_t *loader, part_id_t id, const part_info_t *info,
                                     uint32_t *done, uint32_t total)
{
    esp_loader_flash_cfg_t cfg = {
        .offset = info->target_offset,
        // The ROM wants 4-byte multiples; the pad bytes (0xFF) are erased flash anyway.
        .image_size = (info->size + 3) & ~3u,
        .block_size = s_stub ? sizeof(s_buf) : 1024,
    };
    esp_loader_error_t err = esp_loader_flash_start(loader, &cfg);
    if (err != ESP_LOADER_SUCCESS) {
        return err;
    }
    for (uint32_t off = 0; off < cfg.image_size; off += cfg.block_size) {
        uint32_t n = cfg.image_size - off < cfg.block_size ? cfg.image_size - off : cfg.block_size;
        memset(s_buf, 0xFF, n);
        uint32_t real = off < info->size ? (info->size - off < n ? info->size - off : n) : 0;
        if (real && store_read(id, off, s_buf, real) != ESP_OK) {
            return ESP_LOADER_ERROR_FAIL;
        }
        err = esp_loader_flash_write(loader, &cfg, s_buf, n);
        if (err != ESP_LOADER_SUCCESS) {
            return err;
        }
        *done += n;
        set_status(TGT_BUSY, 10 + (int)((uint64_t)*done * 85 / total), "writing %s", store_part_name(id));
    }
    set_status(TGT_BUSY, -1, "verifying %s", store_part_name(id));
    return esp_loader_flash_finish(loader, &cfg);
}

static void capture_bootlog(void)
{
    s_bootlog_len = 0;
    if (s_usb) {
        s_bootlog_len = usb_target_read(s_bootlog, sizeof(s_bootlog) - 1, 8000);
        s_bootlog[s_bootlog_len] = 0;
        return;
    }
    uart_config_t cfg = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    // Receive only: the helper's TX pin stays released.
    if (uart_param_config(TGT_UART, &cfg) != ESP_OK
            || uart_set_pin(TGT_UART, UART_PIN_NO_CHANGE, TGT_PIN_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK
            || uart_driver_install(TGT_UART, 4096, 0, 0, NULL, 0) != ESP_OK) {
        return;
    }
    TickType_t end = xTaskGetTickCount() + pdMS_TO_TICKS(8000);
    while (xTaskGetTickCount() < end && s_bootlog_len < sizeof(s_bootlog) - 1) {
        int n = uart_read_bytes(TGT_UART, (uint8_t *)s_bootlog + s_bootlog_len,
                                sizeof(s_bootlog) - 1 - s_bootlog_len, pdMS_TO_TICKS(200));
        if (n > 0) {
            s_bootlog_len += n;
        }
    }
    s_bootlog[s_bootlog_len] = 0;
    target_release_pins();
}

static const char *connect_error(esp_loader_error_t err)
{
    target_release_pins();
    if (err != ESP_LOADER_ERROR_TIMEOUT) {
        return "could not connect to the module";
    }
    return s_usb ? "module's USB chip found, but the module does not answer"
                 : "module does not answer (cable or wiring, or not powered?)";
}

static uint32_t detect_flash_size(esp_loader_t *loader)
{
    uint32_t size = 0;
    if (esp_loader_flash_detect_size(loader, &size) != ESP_LOADER_SUCCESS) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.flash_size = size;
    xSemaphoreGive(s_lock);
    return size;
}

static const char *flash_once(void)
{
    part_info_t parts[PART_COUNT];
    bool have[PART_COUNT];
    uint32_t total = 0;
    for (int i = 0; i < PART_COUNT; i++) {
        have[i] = store_get(i, &parts[i]);
        if (have[i]) {
            total += (parts[i].size + 3) & ~3u;
        }
    }
    if (!have[PART_APP]) {
        return "no app image in the helper";
    }

    set_status(TGT_BUSY, 2, "checking the stored image");
    for (int i = 0; i < PART_COUNT; i++) {
        if (have[i] && store_verify(i) != ESP_OK) {
            return "stored image is damaged; upload it again";
        }
    }

    set_status(TGT_BUSY, 5, "connecting to the module");
    esp_loader_t loader;
    esp32_port_t port;
    esp_loader_error_t err = connect(&loader, &port);
    if (err != ESP_LOADER_SUCCESS) {
        return connect_error(err);
    }

    uint32_t flash_size = detect_flash_size(&loader);

    // The app must land exactly on the partition it boots from and fit in it:
    // check against the uploaded table, or the one already in the module.
    static uint8_t table[0xC00];
    const char *problem = NULL;
    if (have[PART_TABLE]) {
        size_t n = parts[PART_TABLE].size < sizeof(table) ? parts[PART_TABLE].size : sizeof(table);
        memset(table, 0xFF, sizeof(table));
        if (store_read(PART_TABLE, 0, table, n) != ESP_OK) {
            problem = "cannot read the stored partition table";
        }
    } else if (esp_loader_flash_read(&loader, table, 0x8000, sizeof(table)) != ESP_LOADER_SUCCESS) {
        problem = "cannot read the module's partition table";
    }
    uint32_t app_off = 0, app_size = 0;
    if (!problem && !table_app_slot(table, sizeof(table), &app_off, &app_size)) {
        problem = "partition table has no app partition";
    } else if (!problem && parts[PART_APP].target_offset != app_off) {
        problem = "app offset does not match the partition table";
    } else if (!problem && parts[PART_APP].size > app_size) {
        problem = "app is larger than its partition";
    }
    for (int i = 0; !problem && i < PART_COUNT; i++) {
        if (have[i] && flash_size && parts[i].target_offset + parts[i].size > flash_size) {
            problem = "image does not fit the module's flash";
        }
    }
    if (problem) {
        // Nothing has been written yet: just restart the module as it was.
        esp_loader_reset_target(&loader);
        esp_loader_deinit(&loader);
        s_in_loader = false;
        return problem;
    }

    uint32_t done = 0;
    static const part_id_t order[] = { PART_BOOTLOADER, PART_TABLE, PART_APP };
    for (size_t k = 0; k < sizeof(order) / sizeof(order[0]) && err == ESP_LOADER_SUCCESS; k++) {
        if (have[order[k]]) {
            err = write_part(&loader, order[k], &parts[order[k]], &done, total);
            if (err != ESP_LOADER_SUCCESS) {
                ESP_LOGE(TAG, "%s: %s", store_part_name(order[k]), loader_err(err));
            }
        }
    }
    if (err != ESP_LOADER_SUCCESS) {
        esp_loader_deinit(&loader);
        return loader_err(err);
    }

    set_status(TGT_BUSY, 97, "restarting the module");
    if (s_usb) {
        usb_target_set_baud(TGT_BAUD_START);   // the speed of the module's console
    }
    esp_loader_reset_target(&loader);
    esp_loader_deinit(&loader);
    s_in_loader = false;
    capture_bootlog();
    return NULL;
}

// Picks USB when a serial chip is plugged into the S3's USB port, else the
// wires. Returns an error text, or NULL.
static const char *transport_open(void)
{
    set_status(TGT_BUSY, 0, "looking for the module on USB");
    esp_err_t err = usb_target_open();
    s_usb = err == ESP_OK;
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        return "the device on the USB port cannot be used";
    }
    return NULL;
}

static void restart_module(void)
{
    s_in_loader = false;
    if (s_usb) {
        usb_target_reset();
        return;
    }
    drive_open_drain(TGT_PIN_IO0);   // held high (released) so it boots normally
    drive_open_drain(TGT_PIN_EN);
    gpio_set_level(TGT_PIN_EN, 0);
    vTaskDelay(pdMS_TO_TICKS(150));
    gpio_set_level(TGT_PIN_EN, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
    target_release_pins();
}

// After a failed job the module is restarted, or it would stay in download
// mode (and offline) until someone power-cycles it.
static void transport_close(void)
{
    if (s_in_loader) {
        restart_module();
    }
    if (s_usb) {
        usb_target_close();
        s_usb = false;
    }
}

static void flash_task(void *arg)
{
    (void)arg;
    const char *error = NULL;
    for (int attempt = 1; attempt <= FLASH_ATTEMPTS; attempt++) {
        error = transport_open();
        if (error == NULL) {
            error = flash_once();
        }
        transport_close();
        if (error == NULL) {
            break;
        }
        ESP_LOGW(TAG, "attempt %d failed: %s", attempt, error);
        target_release_pins();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (error) {
        set_status(TGT_FAILED, -1, "%s", error);
    } else {
        set_status(TGT_DONE, 100, "module flashed and restarted");
    }
    vTaskDelete(NULL);
}

// Connects, reads the chip and flash size and restarts the module. Writes nothing.
static void check_task(void *arg)
{
    (void)arg;
    const char *error = transport_open();
    if (error == NULL) {
        esp_loader_t loader;
        esp32_port_t port;
        set_status(TGT_BUSY, 30, "connecting to the module");
        esp_loader_error_t err = connect(&loader, &port);
        if (err != ESP_LOADER_SUCCESS) {
            error = connect_error(err);
        } else {
            unsigned mb = detect_flash_size(&loader) / (1024 * 1024);
            esp_loader_reset_target(&loader);
            esp_loader_deinit(&loader);
            s_in_loader = false;
            if (s_usb) {
                uint16_t vid, pid;
                usb_target_id(&vid, &pid);
                set_status(TGT_BUSY, 90, "connection OK over USB (%04x:%04x), ESP32 with %u MB flash", vid, pid, mb);
            } else {
                set_status(TGT_BUSY, 90, "connection OK over the wires, ESP32 with %u MB flash", mb);
            }
        }
    }
    transport_close();
    if (error) {
        set_status(TGT_FAILED, -1, "%s", error);
    } else {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = TGT_DONE;   // keeps the message
        s_status.percent = 100;
        xSemaphoreGive(s_lock);
    }
    vTaskDelete(NULL);
}

static void reset_task(void *arg)
{
    (void)arg;
    const char *error = transport_open();
    if (error == NULL) {
        restart_module();
    }
    transport_close();
    set_status(error ? TGT_FAILED : TGT_IDLE, 0, "%s", error ? error : "module restarted");
    vTaskDelete(NULL);
}

static esp_err_t start(TaskFunction_t fn, const char *name)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = s_status.state == TGT_BUSY;
    if (!busy) {
        s_status.state = TGT_BUSY;
        s_status.percent = 0;
        strlcpy(s_status.message, "starting", sizeof(s_status.message));
    }
    xSemaphoreGive(s_lock);
    if (busy) {
        return ESP_ERR_INVALID_STATE;
    }
    store_abort();   // an unfinished upload must not change the image under us
    if (xTaskCreate(fn, name, 6144, NULL, 5, NULL) != pdPASS) {
        set_status(TGT_FAILED, -1, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void target_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_ops = esp32_uart_ops;
    s_ops.init = port_init;
    s_ops.deinit = port_deinit;
    target_release_pins();
    strlcpy(s_status.message, "idle", sizeof(s_status.message));
}

esp_err_t target_start_flash(void)
{
    return start(flash_task, "flash");
}

esp_err_t target_start_check(void)
{
    return start(check_task, "check");
}

esp_err_t target_start_reset(void)
{
    return start(reset_task, "reset");
}

void target_get_status(tgt_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_lock);
}

bool target_busy(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = s_status.state == TGT_BUSY;
    xSemaphoreGive(s_lock);
    return busy;
}

size_t target_bootlog(char *buf, size_t len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_bootlog_len < len ? s_bootlog_len : len;
    memcpy(buf, s_bootlog, n);
    xSemaphoreGive(s_lock);
    return n;
}
