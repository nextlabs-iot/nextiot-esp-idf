// NextIoT: one firmware for a whole fleet, set up without changing code.
//
// The same .bin goes to every device, so it carries no device's ID, secret or
// Wi-Fi. Each device gets its own once, in either of two ways, and keeps them
// in NVS, which updates never touch:
//
//   The console (idf.py monitor):
//     nextiot wifi "Office Wi-Fi" password
//     nextiot server https://iot.example.org/api/v1
//     nextiot device pump-017 THE-DEVICE-SECRET
//     nextiot restart
//   (nextiot show prints what the device has.)
//
//   A phone: a device that is not set up, or cannot reach its Wi-Fi for a
//   minute, opens the Wi-Fi network "NextIoT-Setup". Join it; the setup page
//   opens by itself (or browse to http://192.168.4.1). Fill it in and save.

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nextiot.h"

void app_main(void) {
    ESP_ERROR_CHECK(nextiot_wifi_start(NULL, NULL));  // the saved network
    nextiot_setup_portal("NextIoT-Setup", NULL);      // the phone page
    nextiot_setup_console();                          // "nextiot ..." lines

    nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();  // everything saved
    config.firmware_version = "1.0.0";  // updates come from the device's project
    ESP_ERROR_CHECK(nextiot_start(&config));

    while (true) vTaskDelay(pdMS_TO_TICKS(1000));
}
