// SPDX-License-Identifier: Apache-2.0
// findyourframe: kids' explorer camera ("Pokedex") for ESP-Mosaico.
#include "app.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "iris_ota_support.h"
#include "nvs_flash.h"

static const char *TAG = "findyourframe";

void app_main(void)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_boot_probe());
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "App NVS needs repair (%s)", esp_err_to_name(err));
    }
    /* Keep Vibe Mode recovery + app updates reachable over USB no matter what the app does. */
    iris_ota_support_start();

    ESP_LOGI(TAG, "findyourframe starting");
    fyf_app_run();
}
