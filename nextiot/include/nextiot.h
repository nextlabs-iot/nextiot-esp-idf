#pragma once

// NextIoT for ESP-IDF: connect an ESP32 (any of the family) to NextIoT.
//
//   #include "nextiot.h"
//
//   void app_main(void) {
//       nextiot_wifi_start("WIFI_NAME", "WIFI_PASSWORD");  // or your own Wi-Fi/Ethernet
//       nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();
//       config.server_url = "https://iot.example.org/api/v1";
//       config.device_id = "pump-001";
//       config.device_secret = "DEVICE_SECRET";
//       ESP_ERROR_CHECK(nextiot_start(&config));
//       while (true) {
//           nextiot_add_number("temperature", 23.5, "C");
//           nextiot_send();
//           vTaskDelay(pdMS_TO_TICKS(30000));
//       }
//   }
//
// The library runs in its own task: it notices when the network is up (any
// interface: Wi-Fi, Ethernet, PPP), sets the clock from NextIoT, sends the
// outbox, heartbeats and logs, runs commands, keeps MQTT connected and
// checks for updates. Every function here may be called from any task.
//
// It uses only ESP-IDF's own components (esp_http_client, esp-tls, mqtt,
// json, nvs_flash, app_update, esp_http_server).

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NEXTIOT_VERSION "0.6.0"

typedef enum {
    NEXTIOT_LOG_DEBUG = 0,
    NEXTIOT_LOG_INFO = 1,
    NEXTIOT_LOG_WARN = 2,
    NEXTIOT_LOG_ERROR = 3,
} nextiot_log_level_t;

typedef struct {
    // ---- Server and identity ------------------------------------------------
    // NULL or "" takes what this device has saved (from an earlier build, the
    // setup console or the phone setup page), so one firmware serves a fleet.
    // A value given here is saved.
    const char *server_url;     // "https://iot.example.org/api/v1"
    const char *device_id;      // Devices > the device > Credentials
    const char *device_secret;

    // ---- TLS ----------------------------------------------------------------
    // The CA that signed the server's certificate (PEM). NULL: the server is
    // checked against ESP-IDF's certificate bundle (public CAs, see
    // menuconfig > mbedTLS > Certificate Bundle). https is always verified.
    const char *ca_pem;

    // ---- Time ---------------------------------------------------------------
    // The zone times are written in: "UTC+4", "UTC-03:30", "+04:00" or a POSIX
    // TZ string ("CET-1CEST,M3.5.0,M10.5.0/3"). NULL: UTC.
    const char *timezone;
    // Asked only if NextIoT gives no time within 20 s online. NULL:
    // pool.ntp.org; "": never.
    const char *ntp_server;

    // ---- Data ---------------------------------------------------------------
    uint32_t heartbeat_interval_s;  // 0: no heartbeat
    uint16_t queue_size;            // readings kept while offline; 0: 50
    // Keep the outbox in flash (NVS) across resets and deep sleep.
    bool persist_queue;
    // Print log lines (nextiot_log) on the console too.
    bool log_to_console;

    // ---- Commands -----------------------------------------------------------
    // How often commands are fetched over HTTP(S) (not with MQTT). 0: 5 s.
    uint32_t command_poll_interval_s;
    // Let the "restart" command restart the device.
    bool allow_remote_restart;

    // ---- MQTT (optional) ----------------------------------------------------
    // A broker host turns MQTT on for data and commands.
    const char *mqtt_host;
    uint16_t mqtt_port;              // 0: 8883 (TLS); 1883 is not encrypted
    const char *mqtt_ca_pem;         // NULL: the same rule as ca_pem
    const char *mqtt_topic_prefix;   // NULL: "nextiot/devices"
    // While the broker cannot be reached, send data and fetch commands over
    // HTTP(S) instead. Off: the outbox waits for MQTT.
    bool mqtt_http_fallback;

    // ---- Updates over the air (optional) ------------------------------------
    // This build's version ("1.2.3") turns signed updates on.
    const char *firmware_version;
    const char *project_key;         // Firmware > the project > Device key
    // The key updates are signed with. NULL (the usual case): the first one
    // the server presents over verified HTTPS is pinned.
    const char *ota_key_id;
    const char *ota_public_key;      // base64, 32 bytes
    uint32_t ota_check_interval_s;   // 0: 900 (the project may change it)
    // Let the console change the CA this device verifies with (set_ca).
    bool allow_ca_changes;

    // ---- The library's task -------------------------------------------------
    uint32_t task_stack_bytes;  // 0: 8192
    uint8_t task_priority;      // 0: 5
} nextiot_config_t;

#define NEXTIOT_CONFIG_DEFAULT() \
    { \
        .server_url = NULL, .device_id = NULL, .device_secret = NULL, .ca_pem = NULL, \
        .timezone = NULL, .ntp_server = NULL, .heartbeat_interval_s = 60, .queue_size = 50, \
        .persist_queue = false, .log_to_console = true, .command_poll_interval_s = 5, \
        .allow_remote_restart = false, .mqtt_host = NULL, .mqtt_port = 8883, .mqtt_ca_pem = NULL, \
        .mqtt_topic_prefix = NULL, .mqtt_http_fallback = false, .firmware_version = NULL, \
        .project_key = NULL, .ota_key_id = NULL, .ota_public_key = NULL, .ota_check_interval_s = 900, \
        .allow_ca_changes = true, .task_stack_bytes = 8192, .task_priority = 5, \
    }

// Starts the library's task. It initialises NVS, esp_netif and the default
// event loop unless the app did; an NVS that needs erasing (ESP_ERR_NVS_NO_
// FREE_PAGES, ESP_ERR_NVS_NEW_VERSION_FOUND) is returned for the app to
// erase. ESP_ERR_INVALID_STATE: already started. The device keeps running when it
// is not set up yet: nextiot_get_status() says why.
esp_err_t nextiot_start(const nextiot_config_t *config);

// ---- Data -------------------------------------------------------------------
// Queue a value, stamped now; nextiot_send() puts everything added into the
// outbox and the library's task sends it. `unit` is optional (NULL): a
// different unit of the same quantity is converted by NextIoT.
esp_err_t nextiot_add_number(const char *key, double value, const char *unit);
esp_err_t nextiot_add_bool(const char *key, bool value);
esp_err_t nextiot_add_string(const char *key, const char *value);
// A value measured at `measured_at` (seconds since 1970, UTC): readings
// taken offline keep their real time. Goes into the outbox at once.
esp_err_t nextiot_add_number_at(const char *key, double value, const char *unit, time_t measured_at);
// The unit every reading of `key` is in (optional).
esp_err_t nextiot_set_unit(const char *key, const char *unit);
esp_err_t nextiot_send(void);
// Waits until NextIoT confirmed everything in the outbox: ESP_OK, or
// ESP_ERR_TIMEOUT (it stays in the outbox).
esp_err_t nextiot_flush(uint32_t timeout_ms);
esp_err_t nextiot_heartbeat(void);
// Drop everything waiting in the outbox (counted as dropped).
esp_err_t nextiot_discard_queued(void);

// ---- Logs (the device's Logs tab) ------------------------------------------
void nextiot_log(nextiot_log_level_t level, const char *format, ...) __attribute__((format(printf, 2, 3)));
void nextiot_vlog(nextiot_log_level_t level, const char *format, va_list args);

// ---- Commands ---------------------------------------------------------------
typedef struct nextiot_command nextiot_command_t;
// Return true when it worked; call nextiot_command_fail() to say why not.
// Handlers run in the library's task and may call any nextiot_ function.
typedef bool (*nextiot_command_handler_t)(nextiot_command_t *command, void *context);

esp_err_t nextiot_on_command(const char *name, nextiot_command_handler_t handler, void *context,
                             const char *description);
const char *nextiot_command_id(const nextiot_command_t *command);
const char *nextiot_command_name(const nextiot_command_t *command);
// The value as JSON ("true", "21.5", "\"eco\"", "{...}", "null").
const char *nextiot_command_value_json(const nextiot_command_t *command);
// The value read the usual ways ("on", "off", 1 and 0 are booleans too).
bool nextiot_command_as_bool(const nextiot_command_t *command);
double nextiot_command_as_number(const nextiot_command_t *command);
const char *nextiot_command_as_string(const nextiot_command_t *command);
void nextiot_command_fail(nextiot_command_t *command, const char *reason);

// A dashboard switch: set_<key> drives `gpio` and reports the state back.
esp_err_t nextiot_bind_output(const char *key, int gpio, bool active_low, bool restore_on_boot);

// Settings from the console (set_config {"key": value}), kept in NVS.
typedef void (*nextiot_config_handler_t)(const char *key, const char *value, void *context);
esp_err_t nextiot_on_config(nextiot_config_handler_t handler, void *context);
// ESP_ERR_NOT_FOUND when not set; ESP_ERR_INVALID_SIZE when `out` is short.
esp_err_t nextiot_get_config(const char *key, char *out, size_t out_size);

// Called by report_state (and after start): add the values to report.
typedef void (*nextiot_state_reporter_t)(void *context);
esp_err_t nextiot_on_report_state(nextiot_state_reporter_t reporter, void *context);

// ---- Updates ----------------------------------------------------------------
// Check for an update now (from the library's task).
esp_err_t nextiot_check_update(void);

// ---- State ------------------------------------------------------------------
typedef struct {
    bool ready;            // server, device and secret known
    bool network_up;
    bool time_set;
    bool mqtt_connected;
    bool setup_portal_open;
    size_t queued;         // readings waiting for NextIoT
    uint32_t dropped;      // readings dropped (outbox full or refused)
    int last_status;       // last HTTP status (negative: no answer)
    char transport[8];     // what carried the last confirmed batch
    char last_error[192];  // "" when all is well
} nextiot_status_t;

esp_err_t nextiot_get_status(nextiot_status_t *status);
// Now (at == 0) or `at` as "2026-10-15T14:05:00+04:00"; 0 while the clock
// is not set. Returns the length written.
size_t nextiot_timestamp(time_t at, char *out, size_t out_size);

// ---- Battery devices --------------------------------------------------------
// Send the outbox, let an update check run when due, and deep-sleep for
// `seconds` (the device restarts at app_main). Returns an error instead of
// sleeping with unconfirmed readings in a RAM outbox.
esp_err_t nextiot_sleep(uint32_t seconds);

// ---- Network and setup (optional) ------------------------------------------
// Joins Wi-Fi and keeps it joined. ssid NULL or "": the network this device
// has saved; password NULL or "": an open network. Saved for the next start.
esp_err_t nextiot_wifi_start(const char *ssid, const char *password);
// A Wi-Fi network named `ap_name` with a setup page at http://192.168.4.1
// (every address leads there): opens while the device is not set up, or
// when its Wi-Fi has been down for a minute. Needs nextiot_wifi_start().
esp_err_t nextiot_setup_portal(const char *ap_name, const char *ap_password);
// Setup lines on the console: "nextiot show", "nextiot wifi <name> <pw>",
// "nextiot server <url>", "nextiot device <id> <secret>", "nextiot ca",
// "nextiot reset", "nextiot restart".
esp_err_t nextiot_setup_console(void);
// Forget the server, device, secret, CA and Wi-Fi saved on this device.
esp_err_t nextiot_forget_settings(void);

#ifdef __cplusplus
}
#endif
