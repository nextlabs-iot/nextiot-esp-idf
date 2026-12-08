// NextIoT: signed updates over the air. Upload a build in Firmware > the
// project; devices of that project download it, check its signature and
// SHA-256, and restart into it. A build that cannot reach NextIoT within 5
// minutes is rolled back to the one before.
//
// Give every build its own version: NextIoT offers only newer ones.

#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nextiot.h"

static bool update_now(nextiot_command_t *command, void *context) { return nextiot_check_update() == ESP_OK; }

void app_main(void) {
    nextiot_on_command("update_now", update_now, NULL, "Checks for a firmware update now");
    ESP_ERROR_CHECK(nextiot_wifi_start("WIFI_NAME", "WIFI_PASSWORD"));

    nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();
    config.server_url = "https://iot.example.org/api/v1";
    config.device_id = "DEVICE_ID";
    config.device_secret = "DEVICE_SECRET";
    config.firmware_version = "1.0.0";          // this build
    config.project_key = "PROJECT_DEVICE_KEY";  // Firmware > the project > Device key
    // The signing key is pinned the first time the server shows it over
    // verified HTTPS. To build it in instead: Firmware > Signing key.
    // config.ota_key_id = "...";
    // config.ota_public_key = "...";
    ESP_ERROR_CHECK(nextiot_start(&config));

    while (true) {
        nextiot_add_number("temperature", 20 + (esp_random() % 50) / 10.0, "C");
        nextiot_send();
        vTaskDelay(pdMS_TO_TICKS(60000));
    }
}
