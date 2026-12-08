/*
 * Staying awake and deep sleep.
 *
 * The helper lives on the car's 12 V battery, so it sleeps whenever nothing
 * needs it. It stays awake while:
 *   - the awake window runs (power-on / RST button: Wi-Fi for 10 minutes;
 *     a link frame from OVMS: 1 minute; an HTTP request: 5 minutes),
 *   - the module is being flashed,
 *   - a phone is connected to its access point.
 * In deep sleep every pin towards the module is isolated (high impedance).
 * It wakes on a low level on the link RX (OVMS starts talking). The RST
 * button restarts it, which opens the Wi-Fi window; BOOT does the same while
 * it is awake.
 *
 * Note: the DevKitC's power LED and USB-UART chip keep drawing a few mA in
 * deep sleep; remove the LED (or its resistor) on the board in the car.
 */
#include "driver/rtc_io.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "helper.h"

static const char *TAG = "power";

static const gpio_num_t k_isolate[] = { TGT_PIN_TX, TGT_PIN_RX, TGT_PIN_EN, TGT_PIN_IO0, LINK_PIN_TX };

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_awake_until;   // esp_timer time in µs
static volatile bool s_wifi_requested;

void power_request_wifi(uint32_t seconds)
{
    power_keep_awake(seconds);
    s_wifi_requested = true;
}

void power_keep_awake(uint32_t seconds)
{
    int64_t until = esp_timer_get_time() + (int64_t)seconds * 1000000;
    taskENTER_CRITICAL(&s_mux);
    if (seconds == 0 || until > s_awake_until) {
        s_awake_until = until;
    }
    taskEXIT_CRITICAL(&s_mux);
}

static bool woken_by_link(void)
{
    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1) {
        return (esp_sleep_get_ext1_wakeup_status() & BIT64(LINK_PIN_RX)) != 0;
    }
    return false;
}

void power_init(void)
{
    // Undo the isolation from the last deep sleep.
    for (size_t i = 0; i < sizeof(k_isolate) / sizeof(k_isolate[0]); i++) {
        rtc_gpio_hold_dis(k_isolate[i]);
        rtc_gpio_deinit(k_isolate[i]);
    }
    rtc_gpio_deinit(LINK_PIN_RX);
}

static void go_to_sleep(void)
{
    ESP_LOGI(TAG, "deep sleep");
    if (web_running()) {
        esp_wifi_stop();
    }
    target_release_pins();
    for (size_t i = 0; i < sizeof(k_isolate) / sizeof(k_isolate[0]); i++) {
        rtc_gpio_isolate(k_isolate[i]);
    }
    // Keep the RTC pull-up on the link RX so an idle (or unplugged) link stays high.
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
    rtc_gpio_init(LINK_PIN_RX);
    rtc_gpio_set_direction(LINK_PIN_RX, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en(LINK_PIN_RX);
    rtc_gpio_pulldown_dis(LINK_PIN_RX);
    // Only the link wakes it. Not BOOT: GPIO0 is a strapping pin, and held low
    // at the wake-up reset it could start the S3's own download mode. The RST
    // button is a normal reset and opens the Wi-Fi window instead.
    esp_sleep_enable_ext1_wakeup_io(BIT64(LINK_PIN_RX), ESP_EXT1_WAKEUP_ANY_LOW);
    esp_deep_sleep_start();
}

static bool ap_has_clients(void)
{
    wifi_sta_list_t list;
    return web_running() && esp_wifi_ap_get_sta_list(&list) == ESP_OK && list.num > 0;
}

void power_run(void)
{
    if (woken_by_link()) {
        power_keep_awake(AWAKE_AFTER_LINK_S);
    } else {
        power_keep_awake(AWAKE_AFTER_POWER_ON_S);
        web_start();
    }

    gpio_set_direction(BOOT_BUTTON_PIN, GPIO_MODE_INPUT);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (gpio_get_level(BOOT_BUTTON_PIN) == 0) {
            power_request_wifi(AWAKE_AFTER_POWER_ON_S);
        }
        if (s_wifi_requested) {
            s_wifi_requested = false;
            web_start();
        }
        if (target_busy() || ap_has_clients()) {
            power_keep_awake(30);
        }
        taskENTER_CRITICAL(&s_mux);
        bool expired = esp_timer_get_time() >= s_awake_until;
        taskEXIT_CRITICAL(&s_mux);
        if (expired && !target_busy()) {
            go_to_sleep();
        }
    }
}
