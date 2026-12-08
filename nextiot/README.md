# NextIoT for ESP-IDF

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

## Contents

1. [How it works](#1-how-it-works)
2. [Install](#2-install)
3. [Quick start](#3-quick-start)
4. [What the device remembers](#4-what-the-device-remembers)
5. [Connecting: Wi-Fi, Ethernet, HTTP(S) or MQTT](#5-connecting-wi-fi-ethernet-https-or-mqtt)
6. [The CA certificate](#6-the-ca-certificate)
7. [Sending data](#7-sending-data)
8. [Time and time zones](#8-time-and-time-zones)
9. [Offline: the outbox](#9-offline-the-outbox)
10. [Commands and dashboard controls](#10-commands-and-dashboard-controls)
11. [Settings from the console](#11-settings-from-the-console)
12. [Logs](#12-logs)
13. [Updates over the air](#13-updates-over-the-air)
14. [One firmware for many devices](#14-one-firmware-for-many-devices)
15. [Battery devices: deep sleep](#15-battery-devices-deep-sleep)
16. [API reference](#16-api-reference)
17. [Size](#17-size)
18. [Troubleshooting](#18-troubleshooting)
19. [Limits](#19-limits)

## 1. How it works

`nextiot_start()` starts the library's own FreeRTOS task. Your code adds
values and sends them from any task; the library's task does the rest:

- notices when the network is up (any interface: Wi-Fi, Ethernet, PPP);
- sets the clock from NextIoT (or SNTP), and stamps every reading with the
  time it was taken;
- sends the outbox, oldest first, and keeps a reading until NextIoT confirms
  it;
- fetches commands (or gets them over MQTT), runs them and answers;
- sends heartbeats and logs, keeps MQTT connected, checks for updates.

Every `nextiot_` function may be called from any task. Command handlers run
in the library's task and may call any of them too.

## 2. Install

Requirements: ESP-IDF 5.1 or newer.

**With the component manager**, name the repository in your project's
`main/idf_component.yml`; `idf.py build` fetches it:

```yaml
dependencies:
  nextiot:
    git: https://github.com/nextlabs-iot/nextiot-esp-idf.git
    path: nextiot
    version: "0.6.0"
```

**Or by hand:**

1. Download the library from NextIoT (Libraries > NextIoT for ESP-IDF) or
   from the [releases](https://github.com/nextlabs-iot/nextiot-esp-idf/releases) and unzip it. It
   holds one folder, `nextiot`.
2. Put that folder in your project's `components/` folder:

   ```
   my_project/
     CMakeLists.txt
     main/
     components/
       nextiot/
   ```

   (Or keep it anywhere and name its parent in your project's CMakeLists:
   `set(EXTRA_COMPONENT_DIRS "path/to/folder-with-nextiot")`.)
3. `#include "nextiot.h"` where you use it. A `main` component without a
   `REQUIRES` line sees every component; one with it adds `nextiot`.

Each example (`examples/`) is a complete project that builds as it is:

```
cd nextiot/examples/SendData
idf.py set-target esp32c3
idf.py build flash monitor
```

### Partitions

Updates over the air need two app slots. The examples use the same table as
Arduino's default for 4 MB boards (`partitions.csv`: NVS 20 KB, two app
slots of 1.25 MB). A project of your own needs a table with `ota_0` and
`ota_1` (and `otadata`) for updates; everything else works with any table.

## 3. Quick start

1. In NextIoT, open **Devices**, add a device and open **Credentials**: the
   device ID and a secret.
2. Open `examples/SendData/main/main.c`, fill in the Wi-Fi, the server URL
   (yours, ending in `/api/v1`), the device ID and the secret.
3. `idf.py set-target <your chip>`, then `idf.py build flash monitor`.
4. The values appear on the device's page within a minute.

## 4. What the device remembers

Everything the library is given is kept in NVS (namespace `nextiot`), which
updates never overwrite:

| Kept | Given by | Key |
|---|---|---|
| Server URL, device ID, secret | config, console, phone | `server_url`, `device_id`, `device_secret` |
| CA for the server | `ca_pem`, console, phone, Certificates page | `ca_pem` |
| CA for the MQTT broker | `mqtt_ca_pem`, Certificates page | `mqtt_ca` |
| Wi-Fi network and password | `nextiot_wifi_start()`, console, phone | `wifi_ssid`, `wifi_password` |
| Settings from the console | `set_config` command | `config` |
| Output states | `nextiot_bind_output(..., restore_on_boot = true)` | `o_<key>` |
| Update signing key, check interval, pending boot | the update client | `ota_*` |
| The outbox (with `persist_queue`) | the library | `q_idf` |

The rule for every value in the config:

- **A value** is saved and used. It wins over a saved one.
- **`NULL` or `""`** means "use what this device has saved".

So a build with `NULL` works on any device that was set up once, and one
firmware serves a whole fleet (section 14).

The Wi-Fi password goes with its network: when the code names a network,
its password is used as given, and `NULL` means an open network, never "the
saved password". Only `nextiot_wifi_start(NULL, NULL)` uses the saved
network and its password.

`nextiot_start()` and `nextiot_wifi_start()` initialise NVS, esp_netif and
the default event loop unless your code did. An NVS that needs erasing
(`ESP_ERR_NVS_NO_FREE_PAGES`, `ESP_ERR_NVS_NEW_VERSION_FOUND`) is returned
to you: it holds more than NextIoT's settings, so erasing it is your call.

## 5. Connecting: Wi-Fi, Ethernet, HTTP(S) or MQTT

### The network

- `nextiot_wifi_start(ssid, password)` joins Wi-Fi and keeps it joined (a
  new try every 30 s). Optional.
- Or bring the network up yourself (Wi-Fi, Ethernet, PPP) as with any
  ESP-IDF program: the library uses whichever interface has an address. The
  setup page's own access point never counts as a network.

### HTTP(S) or MQTT

Over HTTP(S) (the default) data goes in one request per batch and commands
are fetched every `command_poll_interval_s` (5 s).

With `mqtt_host` set, data and commands share one MQTT connection (port
8883 with TLS, or 1883 unencrypted): commands arrive at once and NextIoT
confirms each batch on the device's `telemetry/ack` topic. The broker knows
the device by its ID and secret and lets it use only its own topics. The
server URL is still used for the clock, logs and updates.

`mqtt_http_fallback = true` sends over HTTP(S) while the broker cannot be
reached; off (the default), the outbox waits for MQTT.

## 6. The CA certificate

An `https://` server (and an MQTT broker on 8883) is always verified:

- **`ca_pem = NULL`**: the server's certificate must chain to a public CA in
  ESP-IDF's certificate bundle (menuconfig > Component config > mbedTLS >
  Certificate Bundle; on by default). A NextIoT behind Let's Encrypt needs
  nothing more.
- **`ca_pem = "-----BEGIN CERTIFICATE-----..."`**: only that CA. For a
  NextIoT with a certificate of its own; the console's **Certificates** page
  shows it as PEM.

`http://` is not encrypted: the device secret travels in clear text. Use it
only on a network you control.

The Certificates page can change the CA of running devices: the `set_ca`
command, whose certificate the device fetches signed with the update key and
keeps only after it verified the server with it. `allow_ca_changes = false`
refuses it. `nextiot ca` on the console sets one by hand.

## 7. Sending data

```c
nextiot_add_number("temperature", 23.5, "C");
nextiot_add_bool("door_open", false);
nextiot_add_string("mode", "eco");
nextiot_send();  // everything added since the last send, as one reading
```

`nextiot_send()` stamps the reading now and puts it in the outbox; the
library's task sends it. It does not wait for the network.

A reading taken earlier keeps its time:

```c
nextiot_add_number_at("level", 41.0, "cm", taken_at);  // seconds since 1970, UTC
```

### Units (optional)

The unit is optional. With one, NextIoT converts a different unit of the
same quantity to the metric's unit (°F to °C, for one).
`nextiot_set_unit("temperature", "C")` gives every reading of a key the same
unit without repeating it.

## 8. Time and time zones

The clock comes from NextIoT itself: the `Date` header of any answer, or
`/device-time`. If none comes within 20 s online, SNTP is asked
(`ntp_server`, `pool.ntp.org` when `NULL`; `""` never asks). Readings sent
before the clock is set are stamped by NextIoT when they arrive.

`timezone` sets the zone the times are written in: `"UTC+4"`, `"UTC-03:30"`,
`"+04:00"`, or a POSIX TZ string (`"CET-1CEST,M3.5.0,M10.5.0/3"`) for a
zone with summer time. The clock itself stays UTC.

## 9. Offline: the outbox

Readings wait on the device while NextIoT cannot be reached and go out,
oldest first, when it can, in batches of 20 (10 over MQTT). A reading leaves
the outbox only when NextIoT confirms it, so a lost answer means it is sent
again (NextIoT recognizes the batch).

- `queue_size` (50): readings kept; when full, the oldest goes and
  `dropped` counts it.
- `persist_queue = true`: the outbox is kept in NVS, so a reset, a power cut
  or deep sleep does not lose it. It is written as one blob: whole or not at
  all.
- `nextiot_flush(timeout_ms)` waits until NextIoT confirmed everything.

A reading NextIoT refuses (quarantined or rejected: a bad value, a metric
the device may not send) leaves the outbox and is counted as dropped, so one
bad reading never blocks the rest.

## 10. Commands and dashboard controls

A command is a name and an optional value, sent from a dashboard widget, the
device's Commands tab or an automation. The device runs it and answers
`ok` or `error` with a reason.

### Switches: `nextiot_bind_output`

```c
nextiot_bind_output("led", 2, false, true);  // key, GPIO, active low, keep state across restarts
```

makes the `set_led` command (`true`, `false` or `"toggle"`), drives the pin
and reports `led` back, so the switch shows the real state.

### Your own commands: `nextiot_on_command`

```c
static bool set_speed(nextiot_command_t *command, void *context) {
    const double value = nextiot_command_as_number(command);
    if (value < 0 || value > 100) {
        nextiot_command_fail(command, "Speed must be 0 to 100");
        return false;
    }
    // ...
    return true;
}

nextiot_on_command("set_speed", set_speed, NULL, "Fan speed, 0 to 100 %");
```

The value can be read as a number, a boolean (`"on"`, `1` count too), a
string, or the JSON itself (`nextiot_command_value_json`).

Register handlers and outputs before `nextiot_start()`, so a command that
was waiting on the server finds them.

### Built-in commands

| Command | Does |
|---|---|
| `report_state` | Sends the outputs' state and what `nextiot_on_report_state` adds |
| `set_config` | Saves `{"key": value}` settings (section 11) |
| `restart` | Restarts the device (only with `allow_remote_restart`) |
| `check_update` | Checks for an update now |
| `set_ca` | Changes the CA (from the Certificates page) |

The device lists its commands (with descriptions) to NextIoT, so the
console offers them by name.

## 11. Settings from the console

The `set_config` command saves `{"key": value}` pairs in NVS:

```c
static void on_config(const char *key, const char *value, void *context) { /* changed */ }
nextiot_on_config(on_config, NULL);

char interval[16];
if (nextiot_get_config("interval", interval, sizeof(interval)) == ESP_OK) { /* "30" */ }
```

## 12. Logs

```c
nextiot_log(NEXTIOT_LOG_WARN, "Current high: %d A", current);
```

Lines appear in the device's **Logs** tab (and on the console with
`log_to_console`). They go in one batch every 10 s (an error at once); while
offline the last 30 wait in RAM. A line is cut at 1000 bytes, where NextIoT
cuts it; an empty one is not sent.

## 13. Updates over the air

1. In NextIoT, **Firmware**: create a project. Its **Device key** goes into
   `project_key`.
2. Give the build a version: `firmware_version = "1.0.0"`. That turns
   updates on.
3. Upload a newer build (`build/<project>.bin`) as a new version of the
   project and start the rollout.

The device checks at start, when the network comes back and every 15
minutes (the project may change that). It downloads the build, checks its
Ed25519 signature and SHA-256, writes it to the other app slot and restarts
into it. It answers NextIoT once the new build runs.

With `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` (as in the examples), a build
that cannot reach NextIoT within 5 minutes, or that crashes before, is rolled
back to the one before, and NextIoT is told (`boot_failed`); the rollout
pauses.

The signing key: the first one the server presents over verified HTTPS is
pinned. To build it in instead, set `ota_key_id` and `ota_public_key`
(Firmware > Signing key); a key built in replaces a pinned one. Over plain
`http://` a key is never pinned, so updates there need it built in.

## 14. One firmware for many devices

The same `.bin` can go to every device when it carries no device's ID,
secret or Wi-Fi (`NULL` in the config). Each device gets its own values once
and keeps them:

- **The console** (`nextiot_setup_console()`): lines typed in `idf.py
  monitor`:

  ```
  nextiot wifi "Office Wi-Fi" password
  nextiot server https://iot.example.org/api/v1
  nextiot device pump-017 THE-DEVICE-SECRET
  nextiot restart
  ```

  `nextiot show` prints what the device has (never the secret); `nextiot ca`
  takes a CA pasted line by line; `nextiot reset` forgets everything.
  On a board whose USB port is the chip's own (ESP32-C3, -C6, -S3 ...), set
  `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y` so the console reads from it.
- **A phone** (`nextiot_setup_portal("NextIoT-Setup", NULL)`): a device that
  is not set up, or cannot reach its Wi-Fi for a minute, opens the Wi-Fi
  network "NextIoT-Setup". Join it; the setup page opens by itself (or
  browse to http://192.168.4.1). It closes when the device is online.

See `examples/OneFirmwareManyDevices`.

## 15. Battery devices: deep sleep

```c
config.persist_queue = true;
// ... start, add values, send ...
nextiot_flush(20000);
nextiot_sleep(15 * 60);
```

`nextiot_sleep()` sends the outbox, lets a due update check run, saves what
is left and deep-sleeps; the device starts again at `app_main`. It refuses
(and returns an error) when unconfirmed readings would be lost with RAM.

## 16. API reference

`include/nextiot.h` documents every function. In short:

| Function | |
|---|---|
| `nextiot_start(&config)` | Starts the library (config: `NEXTIOT_CONFIG_DEFAULT()` and your values) |
| `nextiot_add_number/bool/string`, `nextiot_send` | A reading |
| `nextiot_add_number_at` | A reading with its own time |
| `nextiot_set_unit` | The unit of a key |
| `nextiot_flush`, `nextiot_heartbeat`, `nextiot_discard_queued` | The outbox |
| `nextiot_log`, `nextiot_vlog` | Device logs |
| `nextiot_on_command`, `nextiot_command_*` | Commands |
| `nextiot_bind_output` | A pin on a dashboard switch |
| `nextiot_on_config`, `nextiot_get_config` | Settings from the console |
| `nextiot_on_report_state` | What `report_state` adds |
| `nextiot_check_update` | Check for an update now |
| `nextiot_get_status` | Ready, online, clock, MQTT, outbox, last error |
| `nextiot_timestamp` | A time as NextIoT writes it |
| `nextiot_sleep` | Deep sleep |
| `nextiot_wifi_start`, `nextiot_setup_portal`, `nextiot_setup_console`, `nextiot_forget_settings` | Network and set-up |

## 17. Size

What a program does not call is left out. With
`CONFIG_COMPILER_OPTIMIZATION_SIZE` (as in the examples) the
DashboardControls example is 1,031,824 bytes on an ESP32, and SendData
1,090,208 on an ESP32-C3 (RISC-V code is larger): most of it is Wi-Fi and
TLS, and a 1.25 MB app slot keeps about 200 KB for your code. The library's task takes 8 KB of stack
(`task_stack_bytes`); the signature check, the deepest part, leaves about
4 KB of it unused.

## 18. Troubleshooting

| `last_error` (`nextiot_get_status`) | Meaning |
|---|---|
| `Not set up: ...` | Server, ID or secret missing: give them in the config, the console or a phone |
| `The server URL must start with https:// or http://` | Fix the URL |
| `NextIoT refused the device ID or secret` | Wrong or revoked secret: issue a new one on the device page |
| `Could not reach the server (...)` | Network, address, or a CA that does not match the server |
| `MQTT connection failed (...)` | Broker unreachable or its certificate not verified |
| `The broker refused the device ID or secret (code 5)` | MQTT credentials refused |
| `The broker refused this device's topics ...` | The broker's access rules do not let this device subscribe |
| `Could not save the outbox to flash` | NVS full: a larger `nvs` partition, or a smaller `queue_size` |

`nextiot show` on the console prints the device's settings and its current
problem. The device page shows values, the command answers (Commands tab) and
the logs (Logs tab).

## 19. Limits

- Each remembered text value is up to about 4 KB (one NVS page): room for two
  root certificates of the usual size, not a long chain.
- The outbox blob needs free NVS: 50 readings of a few values are a few KB.
  The default 20 KB `nvs` partition holds Wi-Fi's own data too; give NVS
  more room for a large outbox.
- Waiting logs are kept in RAM only.
- A command's time to live is at most 3600 s.
- The radio sensors of the Arduino library (ESP-NOW) are not part of this
  component.
