/*
 * SOVS helper — flashes the OVMS module. See helper.h and README.md.
 */
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "nvs_flash.h"
#include "helper.h"

static const char *TAG = "helper";

void app_main(void)
{
    power_init();
    target_init();   // module pins high impedance as early as possible

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(store_init());
    link_start();

    const char *ssid, *pass;
    web_wifi_credentials(&ssid, &pass);
    ESP_LOGI(TAG, "SOVS helper %s — Wi-Fi \"%s\", password \"%s\"",
             esp_app_get_description()->version, ssid, pass);

    // Got this far: keep this build (a self update that crashes before here
    // is rolled back by the bootloader).
    esp_ota_mark_app_valid_cancel_rollback();

    power_run();
}
