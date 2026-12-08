// NextIoT: the smallest program. Joins Wi-Fi and sends two values every 30
// seconds; they appear under the device in NextIoT, timestamped in the
// device's time zone.

#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nextiot.h"

void app_main(void) {
    ESP_ERROR_CHECK(nextiot_wifi_start("WIFI_NAME", "WIFI_PASSWORD"));

    nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();
    config.server_url = "https://iot.example.org/api/v1";
    config.device_id = "DEVICE_ID";  // Devices > the device > Credentials
    config.device_secret = "DEVICE_SECRET";
    config.timezone = "UTC+4";
    ESP_ERROR_CHECK(nextiot_start(&config));

    while (true) {
        // Your sensors here.
        nextiot_add_number("temperature", 20 + (esp_random() % 50) / 10.0, "C");
        nextiot_add_number("humidity", 40 + esp_random() % 20, "%");
        nextiot_send();
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}
