// NextIoT: dashboard controls. A switch widget drives the LED pin
// (nextiot_bind_output makes the set_led command and reports the state back);
// a slider runs a command of your own; report_state sends what the device
// has now.

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nextiot.h"

#define LED_GPIO 2  // your board's LED (ESP32-C3 DevKitM: 8)

static double fan_speed = 0;

// A slider or number widget sends set_fan_speed with a value.
static bool set_fan_speed(nextiot_command_t *command, void *context) {
    const double value = nextiot_command_as_number(command);
    if (value < 0 || value > 100) {
        nextiot_command_fail(command, "Speed must be 0 to 100");
        return false;  // the console shows the reason
    }
    fan_speed = value;
    // Drive the fan here (LEDC PWM, for one).
    nextiot_add_number("fan_speed", fan_speed, "%");
    nextiot_send();
    return true;
}

// report_state (from the console, and after start): add what to report; the
// outputs bound below are added for you.
static void report_state(void *context) { nextiot_add_number("fan_speed", fan_speed, "%"); }

void app_main(void) {
    // Registered before start, so a command waiting on the server finds them.
    nextiot_bind_output("led", LED_GPIO, false, true);  // active high, state kept across restarts
    nextiot_on_command("set_fan_speed", set_fan_speed, NULL, "Fan speed, 0 to 100 %");
    nextiot_on_report_state(report_state, NULL);

    ESP_ERROR_CHECK(nextiot_wifi_start("WIFI_NAME", "WIFI_PASSWORD"));
    nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();
    config.server_url = "https://iot.example.org/api/v1";
    config.device_id = "DEVICE_ID";
    config.device_secret = "DEVICE_SECRET";
    config.command_poll_interval_s = 3;  // HTTP(S) only; MQTT gets commands at once
    ESP_ERROR_CHECK(nextiot_start(&config));

    while (true) vTaskDelay(pdMS_TO_TICKS(1000));
}
