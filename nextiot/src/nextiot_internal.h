#pragma once

// What the parts of the library share. Not part of the API.

#include <stdint.h>
#include <time.h>

#include <string>
#include <vector>

#include "esp_err.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nextiot.h"

namespace nextiot {

// ---------------------------------------------------------------------------
// Settings: NVS namespace "nextiot", the same keys as the Arduino library, so
// a device keeps its set-up when its firmware changes from one to the other.
// ---------------------------------------------------------------------------
namespace keys {
constexpr const char *kServer = "server_url";
constexpr const char *kDeviceId = "device_id";
constexpr const char *kSecret = "device_secret";
constexpr const char *kCa = "ca_pem";
constexpr const char *kCaRemote = "ca_remote";
constexpr const char *kMqttCa = "mqtt_ca";
constexpr const char *kMqttCaRemote = "mqtt_ca_remote";
constexpr const char *kWifiSsid = "wifi_ssid";
constexpr const char *kWifiPassword = "wifi_password";
constexpr const char *kConfig = "config";
constexpr const char *kOtaKeyId = "ota_key_id";
constexpr const char *kOtaPublicKey = "ota_pub_key";
constexpr const char *kOtaLastCheck = "ota_last";
constexpr const char *kOtaInterval = "ota_interval";
constexpr const char *kOtaPending = "ota_pending";
constexpr const char *kOutbox = "q_idf";  // one blob (NVS writes a blob atomically)
}  // namespace keys

namespace settings {
std::string get(const char *key, const std::string &fallback = "");
bool put(const char *key, const std::string &value);
bool remove(const char *key);
bool has(const char *key);
bool get_blob(const char *key, std::string &value);
esp_err_t put_blob(const char *key, const std::string &value);
// The value given in the code, saved; or what is saved when none was given.
std::string provision(const char *key, const char *given);
}  // namespace settings

// ---------------------------------------------------------------------------
// Protocol: pure functions, checked on the device by test_app.
// ---------------------------------------------------------------------------
enum class Receipt { None, Delivered, Refused };
// What NextIoT's answer says about the batch `batch_id` (see the Arduino
// library's nextiotReceipt for the rules).
Receipt read_receipt(const char *json, size_t length, const std::string &batch_id);

// The artifact `artifact_id` of a signed manifest (base64 JSON), if the
// manifest is for this release, build and project.
bool read_signed_artifact(const std::string &payload_base64, uint32_t release_id, uint32_t build_number,
                          uint32_t artifact_id, const std::string &project_key, std::string &sha256,
                          uint32_t &size_bytes);

time_t parse_http_date(const char *value);
std::string posix_zone(const std::string &zone);
// A millisecond time stamp where 0 means "not yet"; never ahead of the clock.
uint32_t stamp(uint32_t now_ms);
uint32_t now_ms();
bool decode_base64(const std::string &text, std::vector<uint8_t> &out);
std::string sha256_hex(const uint8_t *data, size_t length);
std::string sha256_hex(const std::string &text);
std::string normalize_pem(const std::string &pem);
uint32_t build_from_version(const std::string &version);
bool verify_ed25519(const std::string &public_key_base64, const std::string &payload_base64,
                    const std::string &signature_base64);
// A key offered beside a signature may be pinned only over verified HTTPS.
bool may_pin_offered_key(const std::string &url);
// NextIoT refused the request itself (gone, invalid, too large): sent again
// it gets the same answer. 401 (the secret), 408 and 429 (later) may change.
bool refused_for_good(int status);
// How much of a log line NextIoT takes: at most 1000 bytes, cut on a UTF-8
// character boundary.
size_t log_length(const std::string &text);
std::string json_string(const std::string &text);  // a JSON string literal
std::string trimmed(const std::string &text);
bool starts_with(const std::string &text, const char *prefix);

struct WifiChoice {
    std::string ssid;
    std::string password;
};
// A password belongs to its network (see the Arduino library's
// nextiotChooseWifi): an empty name uses the saved pair.
WifiChoice choose_wifi(const std::string &ssid, const std::string &password, const std::string &saved_ssid,
                       const std::string &saved_password, bool keep_saved_password);

// ---------------------------------------------------------------------------
// HTTP(S) to NextIoT.
// ---------------------------------------------------------------------------
struct HttpRequest {
    std::string url;
    std::string body;        // "" = GET
    std::string bearer;      // Authorization: Bearer ...
    bool device_headers = true;
    const char *ca_pem = nullptr;  // nullptr = certificate bundle
};

struct HttpResponse {
    int status = -1;  // negative: no answer
    std::string body;
    std::string date;
    std::string check_interval;
    std::string error;
};

HttpResponse http(const HttpRequest &request);
// The CA (or the certificate bundle) for an https:// URL.
void tls_config(esp_http_client_config_t &config, const std::string &url, const char *ca_pem);

// ---------------------------------------------------------------------------
// The client: one per device, shared by the parts below.
// ---------------------------------------------------------------------------
struct Command {
    std::string id;
    std::string name;
    std::string value_json;
    std::string value_text;
    std::string failure;
    bool answered = false;
};

struct Value {
    std::string key;
    std::string json;
};

struct LogLine {
    uint8_t level;
    time_t at;
    std::string message;
};

struct Client {
    // configuration (fixed after start)
    nextiot_config_t config{};
    std::string server_url, device_id, device_secret, ca_pem;
    std::string timezone = "UTC0", ntp_server = "pool.ntp.org";
    std::string mqtt_host, mqtt_ca_pem, mqtt_prefix = "nextiot/devices";
    std::string firmware_version, project_key, ota_key_id, ota_public_key;
    bool ready = false;
    bool started = false;

    // shared state, under `lock`
    SemaphoreHandle_t lock = nullptr;
    std::vector<Value> current, current_units, units;
    time_t current_at = 0;
    std::vector<std::string> queue;
    std::string pending_payload, pending_batch;
    uint16_t pending_count = 0;
    uint32_t pending_sent_at = 0, dropped = 0, batch_sequence = 0;
    std::string last_error, queue_error, last_transport;
    int last_status = 0;
    std::vector<LogLine> logs;
    bool flush_wanted = false;
    bool update_wanted = false;

    // the network
    volatile bool network_up = false;
    uint32_t online_since = 0;

    // the task
    TaskHandle_t task = nullptr;
};

Client &client();
SemaphoreHandle_t library_lock();
// nvs_flash_init, esp_netif_init and the default event loop, each skipped
// when the app did it already.
esp_err_t prepare_system();

// Under the client's lock.
struct Lock {
    Lock();
    ~Lock();
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
};

void set_error(const std::string &error);
std::string error();
// A request to NextIoT with the device's credentials; the clock is set from
// the answer's Date header.
HttpResponse post(const std::string &path, const std::string &body);
void wake();                 // the task looks at the outbox now
bool time_is_set();
std::string timestamp(time_t at);
void log_line(nextiot_log_level_t level, const std::string &message);
void flush_logs(bool force);
void use_ca(const std::string &pem);

// The parts, called from the library's task.
void control_start();
void control_online();
bool control_deliver(const std::string &json);  // a command that came over MQTT
void control_catalog_changed();
void report_state_values();  // the application's nextiot_on_report_state()

void mqtt_start();
bool mqtt_configured();
bool mqtt_connected();
bool mqtt_fallback();
size_t mqtt_room(const char *suffix);
bool mqtt_publish(const char *suffix, const std::string &payload);
void mqtt_poll_receipts();
bool mqtt_try_ca(const std::string &pem);
bool mqtt_encrypted();
std::string mqtt_error();
std::string mqtt_trust();
void mqtt_close();

void ota_start();
void ota_online();
void ota_always();
bool ota_enabled();
bool ota_check_now();
bool ota_command(Command &command, bool &ok);
bool ca_command(Command &command, bool &ok);
void ota_describe(std::string &commands);
void ota_sleeping(bool online);

void setup_always();
bool setup_portal_open();
bool wifi_managed();

// Commands: answer before something that does not return (an update, a
// restart); the result is not sent again.
void answer_now(Command &command, bool ok);
void core_receipt(const char *json, size_t length);
void core_uplink_connected();

}  // namespace nextiot
