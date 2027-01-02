/*
 * SOVS helper — shared configuration and module interfaces.
 *
 * The helper sits permanently beside the OVMS module (LilyGo T-Call A7670E
 * V1.0). It keeps a module image in its own flash and writes it into the
 * module through the module's ROM serial bootloader (UART0 + EN + IO0), the
 * same way esptool / the macOS "Flash modul" does over USB. With the module's
 * USB cable in the S3's own USB port it does it over USB instead of the wires.
 *
 * Images reach the helper over its Wi-Fi access point (web page / HTTP API)
 * or over a UART link from OVMS itself (download over cellular).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_err.h"

// ---------------------------------------------------------------------------
// Wiring (ESP32-S3-DevKitC-1 → T-Call A7670E V1.0 header)
// ---------------------------------------------------------------------------
#define TGT_UART            UART_NUM_1
#define TGT_PIN_TX          GPIO_NUM_17   // → T-Call U0RXD (P2 pin 5)
#define TGT_PIN_RX          GPIO_NUM_18   // ← T-Call U0TXD (P2 pin 4)
#define TGT_PIN_EN          GPIO_NUM_4    // → T-Call RST/EN (P1 pin 2), open drain
#define TGT_PIN_IO0         GPIO_NUM_5    // → T-Call IO0 (P2 pin 14), open drain
#define TGT_BAUD_START      115200
#define TGT_BAUD_FAST       460800        // through the board's 470 Ω resistors

#define LINK_UART           UART_NUM_2
#define LINK_PIN_TX         GPIO_NUM_15   // → T-Call IO32 (OVMS link RX)
#define LINK_PIN_RX         GPIO_NUM_16   // ← T-Call IO33 (OVMS link TX), also wakes the helper
#define LINK_BAUD           460800

#define BOOT_BUTTON_PIN     GPIO_NUM_0    // "BOOT" button on the DevKitC

// ---------------------------------------------------------------------------
// Behaviour
// ---------------------------------------------------------------------------
#define AWAKE_AFTER_POWER_ON_S   600   // Wi-Fi window after power-on / RST / BOOT button
#define AWAKE_AFTER_LINK_S        60   // after the last frame from OVMS
#define AWAKE_AFTER_HTTP_S       300   // after the last HTTP request
#define WIFI_TX_POWER_QDBM        52   // 13 dBm: the module's 5 V rail is small
#define FLASH_ATTEMPTS             2   // whole-image retries on a failed write

// ---------------------------------------------------------------------------
// Image store (store.c)
// ---------------------------------------------------------------------------
typedef enum {
    PART_BOOTLOADER = 0,
    PART_TABLE      = 1,
    PART_APP        = 2,
    PART_COUNT
} part_id_t;

typedef struct {
    uint32_t magic;           // STORE_MAGIC when the entry is complete and verified
    uint32_t target_offset;   // where it goes in the module's flash
    uint32_t size;
    uint8_t  sha256[32];
    char     version[32];     // free text, e.g. the release tag
} part_info_t;

#define STORE_MAGIC 0x534F5653u   // "SOVS"

esp_err_t   store_init(void);
const char *store_part_name(part_id_t id);
bool        store_part_from_name(const char *name, part_id_t *id);
uint32_t    store_default_offset(part_id_t id);
uint32_t    store_max_size(part_id_t id);
bool        store_get(part_id_t id, part_info_t *out);          // true when complete
// Streaming upload of one part. expected_sha may be NULL (then it is computed only).
esp_err_t   store_begin(part_id_t id, uint32_t target_offset, uint32_t size,
                        const uint8_t *expected_sha, const char *version);
esp_err_t   store_write(part_id_t id, uint32_t offset, const void *data, size_t len);
uint32_t    store_received(part_id_t id);
// True when an unfinished upload of exactly this part is in progress (resume it).
bool        store_upload_matches(part_id_t id, uint32_t target_offset, uint32_t size, const uint8_t *sha);
esp_err_t   store_end(part_id_t id);
void        store_abort(void);
esp_err_t   store_read(part_id_t id, uint32_t offset, void *buf, size_t len);
esp_err_t   store_verify(part_id_t id);                         // re-hash from flash
void        store_clear(void);

// ---------------------------------------------------------------------------
// Flashing the module (target.c)
// ---------------------------------------------------------------------------
typedef enum {
    TGT_IDLE = 0,
    TGT_BUSY,
    TGT_DONE,
    TGT_FAILED,
} tgt_state_t;

typedef struct {
    tgt_state_t state;
    int         percent;
    char        message[96];
    uint32_t    flash_size;   // detected on the last connect, 0 if unknown
} tgt_status_t;

void      target_init(void);                  // releases all target pins
void      target_release_pins(void);
esp_err_t target_start_flash(void);           // async; ESP_ERR_INVALID_STATE if busy
esp_err_t target_start_check(void);           // connect and restart the module, writes nothing
esp_err_t target_start_reset(void);           // normal reboot of the module
void      target_get_status(tgt_status_t *out);
bool      target_busy(void);
size_t    target_bootlog(char *buf, size_t len); // module output after the last flash

// ---------------------------------------------------------------------------
// Wi-Fi access point + web page / HTTP API (web.c)
// ---------------------------------------------------------------------------
esp_err_t web_start(void);
bool      web_running(void);
void      web_wifi_credentials(const char **ssid, const char **password);

// ---------------------------------------------------------------------------
// UART link to OVMS (link.c)
// ---------------------------------------------------------------------------
void link_start(void);

// ---------------------------------------------------------------------------
// Staying awake / deep sleep (power.c)
// ---------------------------------------------------------------------------
void power_init(void);
void power_keep_awake(uint32_t seconds);      // extend the awake window
void power_request_wifi(uint32_t seconds);    // start the access point (from any task)
void power_run(void);                         // never returns

// ---------------------------------------------------------------------------
// Utilities (util.c)
// ---------------------------------------------------------------------------
void util_hex(const uint8_t *in, size_t len, char *out);          // out: 2*len+1
bool util_unhex(const char *in, uint8_t *out, size_t len);
void util_status_json(char *buf, size_t len);                     // shared by web + link
