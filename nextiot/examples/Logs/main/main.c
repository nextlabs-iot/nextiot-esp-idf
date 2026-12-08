// NextIoT: device logs. nextiot_log() lines appear in the device's Logs tab
// (and on the console); they are sent in batches and wait while offline.

#include "esp_random.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nextiot.h"

void app_main(void) {
    ESP_ERROR_CHECK(nextiot_wifi_start("WIFI_NAME", "WIFI_PASSWORD"));
    nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();
    config.server_url = "https://iot.example.org/api/v1";
    config.device_id = "DEVICE_ID";
    config.device_secret = "DEVICE_SECRET";
    ESP_ERROR_CHECK(nextiot_start(&config));

    nextiot_log(NEXTIOT_LOG_INFO, "Started (reset reason %d)", (int)esp_reset_reason());
    while (true) {
        const int current = esp_random() % 20;
        nextiot_add_number("current", current, "A");
        nextiot_send();
        if (current > 16) nextiot_log(NEXTIOT_LOG_WARN, "Current high: %d A", current);
        if (current > 18) nextiot_log(NEXTIOT_LOG_ERROR, "Overcurrent, motor stopped");
        vTaskDelay(pdMS_TO_TICKS(20000));
    }
}
