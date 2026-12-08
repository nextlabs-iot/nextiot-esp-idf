// NextIoT: settings changed from NextIoT. The set_config command (the
// device's Commands tab, or an automation) saves {"key": value} pairs on the
// device; they are there after a restart too.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nextiot.h"

static volatile int interval_s = 30;

static void read_interval(void) {
    char text[16];
    if (nextiot_get_config("interval", text, sizeof(text)) == ESP_OK && atoi(text) >= 5) interval_s = atoi(text);
}

// Called for every key set_config changes.
static void on_config(const char *key, const char *value, void *context) {
    printf("setting %s = %s\n", key, value);
    if (strcmp(key, "interval") == 0) read_interval();
}

void app_main(void) {
    nextiot_on_config(on_config, NULL);
    ESP_ERROR_CHECK(nextiot_wifi_start("WIFI_NAME", "WIFI_PASSWORD"));
    nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();
    config.server_url = "https://iot.example.org/api/v1";
    config.device_id = "DEVICE_ID";
    config.device_secret = "DEVICE_SECRET";
    ESP_ERROR_CHECK(nextiot_start(&config));
    read_interval();  // what was saved before

    while (true) {
        nextiot_add_number("soil_moisture", 20 + esp_random() % 60, "%");
        nextiot_send();
        vTaskDelay(pdMS_TO_TICKS(interval_s * 1000));
    }
}
