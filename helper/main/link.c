/*
 * UART link to OVMS (T-Call IO33 → helper GPIO16, helper GPIO15 → T-Call IO32).
 *
 * OVMS downloads a release over cellular and streams it to the helper with
 * this protocol, then asks the helper to flash it. See helper/README.md for
 * the frame format and commands. The helper only ever answers; every frame
 * from OVMS gets exactly one reply (type | 0x80).
 *
 * A falling edge on GPIO16 wakes the helper from deep sleep; bytes sent while
 * it boots are lost, so OVMS repeats PING until it gets an answer.
 */
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "helper.h"

static const char *TAG = "link";

#define SYNC1        0xA5
#define SYNC2        0x5A
#define MAX_PAYLOAD  (4096 + 8)

enum {
    CMD_PING  = 0x01,
    CMD_WIFI  = 0x02,
    CMD_BEGIN = 0x10,
    CMD_DATA  = 0x11,
    CMD_END   = 0x12,
    CMD_FLASH = 0x20,
    CMD_RESET = 0x21,
    CMD_CLEAR = 0x22,
    CMD_SLEEP = 0x30,
};

enum {
    ST_OK       = 0,
    ST_BUSY     = 1,
    ST_BAD      = 2,   // malformed or not accepted
    ST_CHECKSUM = 3,   // sha256 mismatch
    ST_OFFSET   = 4,   // DATA at the wrong offset: resume at the returned value
    ST_ERROR    = 5,
};

// CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) over type, length and payload.
static uint16_t crc16(uint16_t crc, const uint8_t *p, size_t n)
{
    while (n--) {
        crc ^= (uint16_t)(*p++) << 8;
        for (int i = 0; i < 8; i++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void send_frame(uint8_t type, const uint8_t *payload, uint16_t len)
{
    uint8_t head[5] = { SYNC1, SYNC2, type, (uint8_t)len, (uint8_t)(len >> 8) };
    uint16_t crc = crc16(0xFFFF, head + 2, 3);
    crc = crc16(crc, payload, len);
    uint8_t tail[2] = { (uint8_t)crc, (uint8_t)(crc >> 8) };
    uart_write_bytes(LINK_UART, head, sizeof(head));
    if (len) {
        uart_write_bytes(LINK_UART, payload, len);
    }
    uart_write_bytes(LINK_UART, tail, sizeof(tail));
}

static void reply(uint8_t cmd, uint8_t status, const void *extra, size_t extra_len)
{
    static uint8_t buf[1100];
    if (extra_len > sizeof(buf) - 1) {
        extra_len = sizeof(buf) - 1;
    }
    buf[0] = status;
    if (extra_len) {
        memcpy(buf + 1, extra, extra_len);
    }
    send_frame(cmd | 0x80, buf, 1 + extra_len);
}

static void reply_offset(uint8_t cmd, uint8_t status, uint32_t value)
{
    uint8_t v[4];
    put32(v, value);
    reply(cmd, status, v, 4);
}

static uint8_t status_of(esp_err_t err)
{
    switch (err) {
    case ESP_OK:                  return ST_OK;
    case ESP_ERR_INVALID_STATE:   return ST_BUSY;
    case ESP_ERR_INVALID_CRC:     return ST_CHECKSUM;
    case ESP_ERR_INVALID_ARG:
    case ESP_ERR_INVALID_SIZE:
    case ESP_ERR_INVALID_VERSION: return ST_BAD;
    default:                      return ST_ERROR;
    }
}

// The part the current BEGIN/DATA/END sequence is about.
static part_id_t s_part = PART_APP;

static void handle(uint8_t cmd, const uint8_t *p, uint16_t len)
{
    switch (cmd) {
    case CMD_PING: {
        static char json[1024];
        util_status_json(json, sizeof(json));
        reply(cmd, ST_OK, json, strlen(json));
        break;
    }
    case CMD_WIFI: {
        // u16 minutes (0 = default window). Answers "ssid\0password\0".
        uint16_t minutes = len >= 2 ? (uint16_t)(p[0] | p[1] << 8) : 0;
        power_keep_awake(minutes ? minutes * 60u : AWAKE_AFTER_POWER_ON_S);
        esp_err_t err = web_start();
        const char *ssid, *pass;
        web_wifi_credentials(&ssid, &pass);
        char out[64];
        size_t a = strlen(ssid) + 1, b = strlen(pass) + 1;
        memcpy(out, ssid, a);
        memcpy(out + a, pass, b);
        reply(cmd, err == ESP_OK ? ST_OK : ST_ERROR, out, a + b);
        break;
    }
    case CMD_BEGIN: {
        // part u8, offset u32, size u32, sha256[32], version (rest, optional)
        if (len < 41 || p[0] >= PART_COUNT) {
            reply_offset(cmd, ST_BAD, 0);
            break;
        }
        part_id_t id = p[0];
        uint32_t offset = get32(p + 1), size = get32(p + 5);
        const uint8_t *sha = p + 9;
        s_part = id;
        if (store_upload_matches(id, offset, size, sha)) {
            // Same image as the unfinished upload: carry on where it stopped.
            reply_offset(cmd, ST_OK, store_received(id));
            break;
        }
        char version[32] = {0};
        size_t vlen = len - 41 < sizeof(version) - 1 ? len - 41 : sizeof(version) - 1;
        memcpy(version, p + 41, vlen);
        esp_err_t err = store_begin(id, offset, size, sha, version);
        reply_offset(cmd, status_of(err), 0);
        break;
    }
    case CMD_DATA: {
        // offset u32, data
        if (len < 5) {
            reply_offset(cmd, ST_BAD, store_received(s_part));
            break;
        }
        esp_err_t err = store_write(s_part, get32(p), p + 4, len - 4);
        uint8_t st = err == ESP_ERR_INVALID_ARG ? ST_OFFSET : status_of(err);
        reply_offset(cmd, st, store_received(s_part));
        break;
    }
    case CMD_END:
        reply(cmd, status_of(store_end(s_part)), NULL, 0);
        break;
    case CMD_FLASH:
        reply(cmd, status_of(target_start_flash()), NULL, 0);
        break;
    case CMD_RESET:
        reply(cmd, status_of(target_start_reset()), NULL, 0);
        break;
    case CMD_CLEAR:
        if (target_busy()) {
            reply(cmd, ST_BUSY, NULL, 0);
        } else {
            store_clear();
            reply(cmd, ST_OK, NULL, 0);
        }
        break;
    case CMD_SLEEP:
        reply(cmd, ST_OK, NULL, 0);
        uart_wait_tx_done(LINK_UART, pdMS_TO_TICKS(100));
        power_keep_awake(0);
        return;   // no keep-awake for this frame
    default:
        reply(cmd, ST_BAD, NULL, 0);
        break;
    }
    power_keep_awake(AWAKE_AFTER_LINK_S);
}

static void link_task(void *arg)
{
    static uint8_t frame[5 + MAX_PAYLOAD + 2];
    size_t have = 0, need = 5;
    for (;;) {
        // A gap of 200 ms inside a frame throws the partial frame away.
        int n = uart_read_bytes(LINK_UART, frame + have, need - have, pdMS_TO_TICKS(200));
        if (n <= 0) {
            have = 0;
            need = 5;
            continue;
        }
        have += n;
        // Hunt for the sync bytes.
        while (have >= 1 && frame[0] != SYNC1) {
            memmove(frame, frame + 1, --have);
        }
        if (have >= 2 && frame[1] != SYNC2) {
            memmove(frame, frame + 1, --have);
            continue;
        }
        if (have < need) {
            continue;
        }
        uint16_t len = frame[3] | frame[4] << 8;
        if (len > MAX_PAYLOAD) {
            have = 0;
            need = 5;
            continue;
        }
        if (need == 5) {
            need = 5 + len + 2;
            if (have < need) {
                continue;
            }
        }
        uint16_t crc = crc16(0xFFFF, frame + 2, 3 + len);
        uint16_t got = frame[5 + len] | frame[6 + len] << 8;
        if (crc == got) {
            handle(frame[2], frame + 5, len);
        } else {
            ESP_LOGW(TAG, "bad CRC on frame 0x%02x", frame[2]);
        }
        have = 0;
        need = 5;
    }
}

void link_start(void)
{
    uart_config_t cfg = {
        .baud_rate = LINK_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    // Pull-up on RX: a link that is not wired (or OVMS not running) must not
    // look like traffic or wake the helper.
    gpio_set_pull_mode(LINK_PIN_RX, GPIO_PULLUP_ONLY);
    ESP_ERROR_CHECK(uart_param_config(LINK_UART, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(LINK_UART, LINK_PIN_TX, LINK_PIN_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    ESP_ERROR_CHECK(uart_driver_install(LINK_UART, 2 * (MAX_PAYLOAD + 16), 2048, 0, NULL, 0));
    xTaskCreate(link_task, "link", 6144, NULL, 6, NULL);
}
