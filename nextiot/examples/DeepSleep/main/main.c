// NextIoT: a battery device. Wakes, measures, sends, and deep-sleeps; the
// readings wait in flash if the server cannot be reached and go with the
// next wake. Each wake starts again at app_main.

#include "esp_random.h"
#include "nextiot.h"

void app_main(void) {
    ESP_ERROR_CHECK(nextiot_wifi_start("WIFI_NAME", "WIFI_PASSWORD"));
    nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();
    config.server_url = "https://iot.example.org/api/v1";
    config.device_id = "DEVICE_ID";
    config.device_secret = "DEVICE_SECRET";
    config.persist_queue = true;     // needed: RAM is lost in deep sleep
    config.heartbeat_interval_s = 0; // the readings show it is alive
    ESP_ERROR_CHECK(nextiot_start(&config));

    nextiot_add_number("battery", 3.6 + (esp_random() % 50) / 100.0, "V");
    nextiot_send();
    nextiot_flush(20000);  // up to 20 s for NextIoT to confirm
    nextiot_sleep(15 * 60);  // does not return when it sleeps
    nextiot_log(NEXTIOT_LOG_ERROR, "Could not sleep");
}
