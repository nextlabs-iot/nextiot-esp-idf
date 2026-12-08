// NextIoT: data and commands over one MQTT connection instead of HTTPS
// requests. The broker knows the device by its ID and secret and lets it use
// only its own topics; NextIoT confirms every batch, so nothing is lost.

#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nextiot.h"

static bool beep(nextiot_command_t *command, void *context) {
    // Sound the buzzer here.
    return true;
}

void app_main(void) {
    nextiot_on_command("beep", beep, NULL, "Sounds the buzzer");
    ESP_ERROR_CHECK(nextiot_wifi_start("WIFI_NAME", "WIFI_PASSWORD"));

    nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();
    config.server_url = "https://iot.example.org/api/v1";  // time, updates, logs
    config.device_id = "DEVICE_ID";
    config.device_secret = "DEVICE_SECRET";
    config.mqtt_host = "iot.example.org";
    config.mqtt_port = 8883;  // TLS, checked like the server
    // config.mqtt_http_fallback = true;  // use HTTPS while the broker is down
    ESP_ERROR_CHECK(nextiot_start(&config));

    while (true) {
        nextiot_add_number("pressure", 1000 + esp_random() % 30, "hPa");
        nextiot_send();
        vTaskDelay(pdMS_TO_TICKS(15000));
    }
}
