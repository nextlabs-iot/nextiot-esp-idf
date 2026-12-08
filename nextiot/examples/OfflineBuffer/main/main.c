// NextIoT: timestamps and the offline outbox. Every reading keeps the time it
// was measured; while the server cannot be reached it waits on the device
// (in flash, so a reset or power cut does not lose it) and goes out, oldest
// first, when the server is back.

#include <stdio.h>

#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nextiot.h"

void app_main(void) {
    ESP_ERROR_CHECK(nextiot_wifi_start("WIFI_NAME", "WIFI_PASSWORD"));
    nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();
    config.server_url = "https://iot.example.org/api/v1";
    config.device_id = "DEVICE_ID";
    config.device_secret = "DEVICE_SECRET";
    config.timezone = "UTC+4";
    config.queue_size = 50;       // readings kept; the oldest goes when full
    config.persist_queue = true;  // keep them in NVS across resets
    ESP_ERROR_CHECK(nextiot_start(&config));

    while (true) {
        nextiot_add_number("level", 50 + esp_random() % 50, "cm");
        nextiot_send();  // stamped now, sent when NextIoT can be reached

        nextiot_status_t status;
        nextiot_get_status(&status);
        printf("waiting: %u, dropped: %lu, %s\n", (unsigned)status.queued, (unsigned long)status.dropped,
               status.last_error[0] ? status.last_error : "all sent");
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
