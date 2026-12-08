# NextIoT for ESP-IDF

[![CI](https://github.com/nextlabs-iot/nextiot-esp-idf/actions/workflows/ci.yml/badge.svg)](https://github.com/nextlabs-iot/nextiot-esp-idf/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/nextlabs-iot/nextiot-esp-idf?sort=semver)](https://github.com/nextlabs-iot/nextiot-esp-idf/releases)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

An ESP-IDF component that connects any ESP32 with Wi-Fi or Ethernet
(ESP32, -S2, -S3, -C2, -C3, -C5, -C6) to NextIoT. It sends timestamped
values, lets dashboard switches drive pins, runs commands, sends logs, takes
settings from the console, and installs signed firmware updates over the air.

It is the same library as NextIoT for Arduino, written for ESP-IDF: the same
rules, the same wire protocol and the same keys in NVS, so a board keeps its
set-up when it moves from one to the other. It uses only ESP-IDF's own
components (esp_http_client, esp-tls, mqtt, json, nvs_flash, app_update,
esp_http_server); nothing else to install.

```c
#include "nextiot.h"

void app_main(void) {
    nextiot_wifi_start("my-wifi", "my-password");

    nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();
    config.server_url = "https://iot.example.org/api/v1";
    config.device_id = "pump-001";
    config.device_secret = "DEVICE-SECRET";
    config.timezone = "UTC+4";
    nextiot_bind_output("led", 2, false, true);  // a dashboard switch on "led" drives GPIO 2
    ESP_ERROR_CHECK(nextiot_start(&config));

    while (true) {
        nextiot_add_number("temperature", 23.5, "C");
        nextiot_send();
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}
```

## Install

With the ESP-IDF component manager, in your project's `main/idf_component.yml`:

```yaml
dependencies:
  nextiot:
    git: https://github.com/nextlabs-iot/nextiot-esp-idf.git
    path: nextiot
    version: "0.6.0"
```

Or copy the [`nextiot`](nextiot) folder into your project's `components/`.

The full guide (connecting, the CA certificate, the outbox, commands,
updates over the air, the API) is [nextiot/README.md](nextiot/README.md);
the examples are in [nextiot/examples](nextiot/examples) and the on-board
tests in [test_app](test_app).

## License

MIT, see [LICENSE](LICENSE).
