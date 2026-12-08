// NextIoT: which server the device trusts. https is always verified:
//
//   ca_pem NULL      the server's certificate must chain to a public CA in
//                    ESP-IDF's certificate bundle (Let's Encrypt and the like).
//   ca_pem "..."     only that CA: a NextIoT with a certificate of its own
//                    (Certificates in the console shows it as PEM).
//
// The console's Certificates page can change the CA of a running device (the
// set_ca command, signed by the server); allow_ca_changes = false refuses it.

#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nextiot.h"

static const char SERVER_CA[] =
    "-----BEGIN CERTIFICATE-----\n"
    "...the CA that signed your NextIoT's certificate...\n"
    "-----END CERTIFICATE-----\n";

void app_main(void) {
    ESP_ERROR_CHECK(nextiot_wifi_start("WIFI_NAME", "WIFI_PASSWORD"));
    nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();
    config.server_url = "https://iot.example.org/api/v1";
    config.device_id = "DEVICE_ID";
    config.device_secret = "DEVICE_SECRET";
    config.ca_pem = SERVER_CA;  // NULL: the certificate bundle
    ESP_ERROR_CHECK(nextiot_start(&config));

    while (true) {
        nextiot_add_number("temperature", 20 + (esp_random() % 50) / 10.0, "C");
        nextiot_send();
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}
