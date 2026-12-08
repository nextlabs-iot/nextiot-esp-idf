// The core: the library's task, the network, the clock, values, the outbox,
// heartbeats, logs, state and deep sleep.

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "cJSON.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nextiot_internal.h"

namespace nextiot {

namespace {

const char *const TAG = "nextiot";
const uint32_t kLoopMs = 50;
const uint32_t kQueueRetryMs = 30000;
const uint32_t kReceiptWaitMs = 1500;
const uint32_t kTimeSyncRetryMs = 30000;
const uint32_t kNtpFallbackMs = 20000;
const uint32_t kLogFlushMs = 10000;
const time_t kClockDriftSeconds = 2;
const size_t kSamplesPerRequest = 20;
const size_t kSamplesPerMessage = 10;
const size_t kLogLines = 30;
const char *const kLevelNames[] = {"debug", "info", "warn", "error"};
const char *const kSaveError = "Could not save the outbox to flash";

uint32_t last_queue_retry = 0, last_heartbeat = 0, last_time_sync = 0, last_log_flush = 0;
bool heartbeat_sent = false, retry_queue = false, ntp_started = false;
volatile uint32_t sleep_seconds = 0;
SemaphoreHandle_t sleep_done = nullptr;
esp_err_t sleep_result = ESP_OK;
nextiot_state_reporter_t state_reporter = nullptr;
void *state_reporter_context = nullptr;

bool ip_of(esp_netif_t *netif, void *) {
    // The setup page's access point has an address too, but leads nowhere.
    if (esp_netif_get_flags(netif) & ESP_NETIF_DHCP_SERVER) return false;
    esp_netif_ip_info_t info;
    return esp_netif_is_netif_up(netif) && esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0;
}

bool any_network() { return esp_netif_find_if(ip_of, nullptr) != nullptr; }

void on_ip_event(void *, esp_event_base_t, int32_t id, void *) {
    Client &c = client();
    if (id == IP_EVENT_STA_GOT_IP || id == IP_EVENT_ETH_GOT_IP || id == IP_EVENT_PPP_GOT_IP) {
        c.network_up = true;
    } else {
        // Another interface may still have its address.
        c.network_up = any_network();
    }
    wake();
}

std::string number_json(double value) {
    char text[32];
    snprintf(text, sizeof(text), "%.10g", value);
    return text;
}

std::string unit_for(const std::string &key) {
    for (const Value &entry : client().units) {
        if (entry.key == key) return entry.json;
    }
    return "";
}

// {"measured_at":...,"metrics":{...},"units":{...}}
std::string sample_json(const std::string &stamp, const std::vector<Value> &metrics, const std::vector<Value> &units) {
    std::string out = "{";
    if (!stamp.empty()) out += "\"measured_at\":" + json_string(stamp) + ",";
    out += "\"metrics\":{";
    for (size_t i = 0; i < metrics.size(); ++i) {
        if (i) out += ",";
        out += json_string(metrics[i].key) + ":" + metrics[i].json;
    }
    out += "}";
    bool any = false;
    for (const Value &unit : units) {
        if (unit.json.empty()) continue;
        out += any ? "," : ",\"units\":{";
        any = true;
        out += json_string(unit.key) + ":" + json_string(unit.json);
    }
    if (any) out += "}";
    out += "}";
    return out;
}

size_t queued_locked() {
    Client &c = client();
    return c.queue.size() + c.pending_count + (c.current.empty() ? 0 : 1);
}

void trim_queue_locked() {
    Client &c = client();
    const size_t limit = c.config.queue_size ? c.config.queue_size : 50;
    while (!c.queue.empty() && c.queue.size() + c.pending_count > limit) {
        c.queue.erase(c.queue.begin());  // never a batch waiting for its receipt
        ++c.dropped;
        c.queue_error = "Outbox full: oldest unsent reading dropped";
        c.last_error = c.queue_error;
    }
}

bool save_queue_locked() {
    Client &c = client();
    if (!c.config.persist_queue || !c.started) return true;
    std::string json = "{\"device\":" + json_string(c.device_id) + ",\"queue\":[";
    for (size_t i = 0; i < c.queue.size(); ++i) {
        if (i) json += ",";
        json += c.queue[i];
    }
    json += "],\"pending\":" + json_string(c.pending_payload) + ",\"count\":" + std::to_string(c.pending_count) +
            ",\"batch\":" + json_string(c.pending_batch) + ",\"dropped\":" + std::to_string(c.dropped) + "}";
    // Replaced whole or not at all while NVS has room for two copies.
    if (settings::put_blob(keys::kOutbox, json) != ESP_OK) {
        c.queue_error = kSaveError;
        c.last_error = c.queue_error;
        return false;
    }
    if (c.queue_error == kSaveError) c.queue_error.clear();
    return true;
}

// A board that ran the Arduino library keeps its settings, not its outbox:
// that is text in chunks ("q<bank>_<n>"), and the space goes back to NVS.
void drop_arduino_outbox() {
    for (int bank = 0; bank < 2; ++bank) {
        const std::string prefix = "q" + std::to_string(bank) + "_";
        for (int i = 0; i < 1024; ++i) {
            const std::string key = prefix + std::to_string(i);
            if (!settings::has(key.c_str())) break;
            settings::remove(key.c_str());
        }
        settings::remove((prefix + "count").c_str());
        settings::remove((prefix + "sha").c_str());
    }
    settings::remove("q_bank");
}

void restore_queue() {
    Client &c = client();
    drop_arduino_outbox();
    if (!c.config.persist_queue) return;
    std::string json;
    if (!settings::get_blob(keys::kOutbox, json) || json.empty()) return;
    cJSON *doc = cJSON_ParseWithLength(json.data(), json.size());
    const cJSON *device = cJSON_GetObjectItemCaseSensitive(doc, "device");
    if (!cJSON_IsObject(doc) || !cJSON_IsString(device) || c.device_id != device->valuestring) {
        c.queue_error = cJSON_IsObject(doc) ? "Outbox belongs to another device identity" : "Stored outbox is unreadable";
        cJSON_Delete(doc);
        return;
    }
    const cJSON *sample = nullptr;
    cJSON_ArrayForEach(sample, cJSON_GetObjectItemCaseSensitive(doc, "queue")) {
        if (!cJSON_IsObject(sample)) continue;
        char *text = cJSON_PrintUnformatted(sample);
        if (text) c.queue.push_back(text);
        cJSON_free(text);
    }
    const cJSON *pending = cJSON_GetObjectItemCaseSensitive(doc, "pending");
    const cJSON *batch = cJSON_GetObjectItemCaseSensitive(doc, "batch");
    const cJSON *count = cJSON_GetObjectItemCaseSensitive(doc, "count");
    const cJSON *dropped = cJSON_GetObjectItemCaseSensitive(doc, "dropped");
    if (cJSON_IsNumber(count) && count->valuedouble >= 1 && cJSON_IsString(pending) && cJSON_IsString(batch)) {
        // The batch must still be what its count says, or it is not sent.
        cJSON *payload = cJSON_Parse(pending->valuestring);
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(payload, "batch_id");
        const int samples = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(payload, "samples"));
        if (cJSON_IsString(id) && strcmp(id->valuestring, batch->valuestring) == 0 &&
            samples == static_cast<int>(count->valuedouble)) {
            c.pending_payload = pending->valuestring;
            c.pending_batch = batch->valuestring;
            c.pending_count = static_cast<uint16_t>(samples);
        } else {
            c.queue_error = "Stored pending batch is unreadable";
        }
        cJSON_Delete(payload);
    }
    if (cJSON_IsNumber(dropped)) c.dropped = static_cast<uint32_t>(dropped->valuedouble);
    cJSON_Delete(doc);
    retry_queue = queued_locked() > 0;
    trim_queue_locked();
}

void stamp_current_locked() {
    Client &c = client();
    if (c.current.empty()) return;
    // A unit given with the value wins over the one set for the key.
    std::vector<Value> units;
    for (const Value &value : c.current) {
        std::string unit = unit_for(value.key);
        for (const Value &given : c.current_units) {
            if (given.key == value.key) unit = given.json;
        }
        units.push_back(Value{value.key, unit});
    }
    c.queue.push_back(sample_json(timestamp(c.current_at ? c.current_at : time(nullptr)), c.current, units));
    c.current.clear();
    c.current_units.clear();
    c.current_at = 0;
    trim_queue_locked();
    save_queue_locked();
}

esp_err_t add_value(const char *key, const std::string &json, const char *unit) {
    if (!key || !key[0]) return ESP_ERR_INVALID_ARG;
    Client &c = client();
    if (!c.started) return ESP_ERR_INVALID_STATE;
    Lock lock;
    if (c.current.empty()) c.current_at = time(nullptr);
    bool found = false;
    for (Value &value : c.current) {
        if (value.key == key) {
            value.json = json;
            found = true;
            break;
        }
    }
    if (!found) c.current.push_back(Value{key, json});
    if (unit && unit[0]) {
        for (Value &given : c.current_units) {
            if (given.key == key) {
                given.json = unit;
                return ESP_OK;
            }
        }
        c.current_units.push_back(Value{key, unit});
    }
    return ESP_OK;
}

void accept_pending_locked(const char *transport) {
    Client &c = client();
    c.last_transport = transport;
    c.pending_payload.clear();
    c.pending_batch.clear();
    c.pending_count = 0;
    c.pending_sent_at = 0;
    retry_queue = !c.queue.empty();
    c.queue_error.clear();
    c.last_error.clear();
    save_queue_locked();
}

void refuse_pending_locked() {
    // NextIoT keeps the batch under Telemetry > Problems; sending it again
    // would bring the same answer and hold back everything after it.
    Client &c = client();
    c.dropped += c.pending_count;
    c.queue_error = "NextIoT refused batch " + c.pending_batch + " (see Telemetry > Problems); its readings are dropped";
    c.last_error = c.queue_error;
    c.pending_payload.clear();
    c.pending_batch.clear();
    c.pending_count = 0;
    c.pending_sent_at = 0;
    retry_queue = !c.queue.empty();
    save_queue_locked();
}

char hex_digit(uint32_t value) { return "0123456789abcdef"[value & 15]; }

std::string hex(uint32_t value) {
    std::string out;
    do {
        out.insert(out.begin(), hex_digit(value));
        value >>= 4;
    } while (value);
    return out;
}

// Sends what the outbox holds. True when NextIoT confirmed all of it.
bool flush_queue() {
    Client &c = client();
    if (!c.ready) return false;
    if (!c.network_up) {
        Lock lock;
        c.last_error = "The network is down; the outbox waits";
        retry_queue = queued_locked() > 0;
        return false;
    }
    {
        Lock lock;
        stamp_current_locked();
    }
    bool over_mqtt = mqtt_connected();
    const size_t room = over_mqtt ? mqtt_room("telemetry") : 0;
    {
        Lock lock;
        // Finish an HTTP-sized batch over HTTP rather than wedge it in the
        // smaller MQTT buffer.
        if (over_mqtt && c.pending_count && c.pending_payload.size() > room && mqtt_fallback()) over_mqtt = false;
        if (mqtt_configured() && !over_mqtt && !mqtt_fallback()) {
            const std::string why = mqtt_error();
            c.last_error = why.empty() ? "MQTT disconnected; the outbox waits for it" : why;
            retry_queue = true;
            return false;
        }
    }
    const size_t per_message = over_mqtt ? kSamplesPerMessage : kSamplesPerRequest;
    while (true) {
        std::string payload, batch;
        {
            Lock lock;
            if (!c.pending_count && c.queue.empty()) break;
            if (!c.pending_count) {
                // Kept across retries, so a lost answer cannot store it twice.
                c.pending_batch = c.device_id + "-" + hex(now_ms()) + "-" + hex(esp_random() & 0x7FFFFFFF) + "-" +
                                  std::to_string(++c.batch_sequence);
                const std::string head = "{\"batch_id\":" + json_string(c.pending_batch) + ",\"samples\":";
                size_t size = head.size() + 3;
                size_t count = 0;
                const size_t most = c.queue.size() < per_message ? c.queue.size() : per_message;
                while (count < most) {
                    const size_t grow = c.queue[count].size() + (count ? 1 : 0);
                    if (over_mqtt && size + grow > room) break;
                    size += grow;
                    ++count;
                }
                if (!count) {
                    c.queue.erase(c.queue.begin());
                    ++c.dropped;
                    c.pending_batch.clear();
                    c.queue_error = "A reading is larger than an MQTT message; dropped";
                    c.last_error = c.queue_error;
                    retry_queue = !c.queue.empty();
                    save_queue_locked();
                    return false;
                }
                c.pending_payload = head + "[";
                for (size_t i = 0; i < count; ++i) {
                    if (i) c.pending_payload += ",";
                    c.pending_payload += c.queue[i];
                }
                c.pending_payload += "]}";
                c.pending_count = static_cast<uint16_t>(count);
                c.queue.erase(c.queue.begin(), c.queue.begin() + count);
                if (!save_queue_locked()) return false;
            }
            if (over_mqtt && c.pending_sent_at && now_ms() - c.pending_sent_at < kQueueRetryMs) {
                c.last_error = c.queue_error.empty() ? "Waiting for NextIoT's MQTT receipt" : c.queue_error;
                return false;
            }
            payload = c.pending_payload;
            batch = c.pending_batch;
        }

        if (over_mqtt) {
            if (!mqtt_publish("telemetry", payload)) {
                Lock lock;
                const std::string why = mqtt_error();
                c.last_error = why.empty() ? "MQTT publish failed; the batch is kept" : why;
            } else {
                {
                    Lock lock;
                    c.pending_sent_at = stamp(now_ms());
                    c.last_error = c.queue_error.empty() ? "Waiting for NextIoT's MQTT receipt" : c.queue_error;
                }
                // The receipt arrives on the MQTT task (core_receipt).
                const uint32_t since = now_ms();
                bool confirmed = false;
                while (mqtt_connected() && now_ms() - since < kReceiptWaitMs) {
                    {
                        Lock lock;
                        confirmed = c.pending_batch != batch;
                    }
                    if (confirmed) break;
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
                if (confirmed) continue;
            }
            Lock lock;
            retry_queue = true;
            last_queue_retry = now_ms();
            return false;
        }

        const HttpResponse response = post("/telemetry/ingest/http", payload);
        const Receipt verdict = response.status >= 200 && response.status < 300
                                    ? read_receipt(response.body.data(), response.body.size(), batch)
                                    : Receipt::None;
        Lock lock;
        if (c.pending_batch != batch) continue;  // settled meanwhile (MQTT came back)
        if (verdict == Receipt::Refused) {
            refuse_pending_locked();
            continue;  // the readings after it go now
        }
        if (verdict != Receipt::Delivered) {
            c.queue_error = response.status >= 200 && response.status < 300 ? "NextIoT did not confirm the batch; it is kept"
                                                                             : c.last_error;
            c.last_error = c.queue_error;
            retry_queue = true;
            last_queue_retry = now_ms();
            return false;
        }
        accept_pending_locked(starts_with(c.server_url, "https://") ? "https" : "http");
    }
    Lock lock;
    retry_queue = false;
    if (c.queue_error.empty()) c.last_error.clear();
    return true;
}

void start_ntp() {
    ntp_started = true;
    Client &c = client();
    if (c.ntp_server.empty()) return;
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(c.ntp_server.c_str());
    config.start = true;
    esp_netif_sntp_init(&config);
}

void keep_clock() {
    if (time_is_set()) return;
    // Ask NextIoT when nothing else was sent yet (an MQTT device may never
    // make another HTTP request).
    if (last_time_sync == 0 || now_ms() - last_time_sync >= kTimeSyncRetryMs) {
        last_time_sync = stamp(now_ms());
        post("/device-time", "");
    }
    Client &c = client();
    if (!time_is_set() && !ntp_started && c.online_since && now_ms() - c.online_since >= kNtpFallbackMs) start_ntp();
}

void take_server_time(const std::string &date) {
    const time_t server = parse_http_date(date.c_str());
    if (!server) return;
    const time_t now = time(nullptr);
    const time_t drift = now > server ? now - server : server - now;
    if (time_is_set() && drift < kClockDriftSeconds) return;
    struct timeval tv = {server, 0};
    settimeofday(&tv, nullptr);
}

void go_to_sleep() {
    // In the library's task: what nextiot_sleep() asked for.
    Client &c = client();
    const uint32_t seconds = sleep_seconds;
    sleep_seconds = 0;
    const uint32_t started = now_ms();
    while (!c.network_up && now_ms() - started < 10000) {
        setup_always();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    const bool online = c.ready && c.network_up;
    if (online) {
        keep_clock();
        flush_queue();
        flush_logs(true);
        mqtt_close();
    }
    ota_sleeping(online);
    {
        Lock lock;
        stamp_current_locked();
        if (queued_locked() && !c.config.persist_queue) {
            c.last_error = "Sleep refused: unconfirmed readings in a RAM outbox (turn persist_queue on)";
            sleep_result = ESP_ERR_INVALID_STATE;
            xSemaphoreGive(sleep_done);
            return;
        }
        if (!save_queue_locked()) {
            sleep_result = ESP_FAIL;
            xSemaphoreGive(sleep_done);
            return;
        }
    }
    esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(seconds) * 1000000ULL);
    esp_deep_sleep_start();
}

void task_main(void *) {
    Client &c = client();
    control_start();
    ota_start();
    bool mqtt_started = false;
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kLoopMs));
        if (sleep_seconds) go_to_sleep();
        setup_always();
        ota_always();
        if (!c.ready || !c.network_up) {
            c.online_since = 0;
            continue;
        }
        if (!c.online_since) c.online_since = stamp(now_ms());
        if (!mqtt_started) {
            // Once there is a network; esp-mqtt reconnects on its own after.
            mqtt_started = true;
            mqtt_start();
        }
        keep_clock();
        control_online();
        ota_online();
        const uint32_t heartbeat_ms = c.config.heartbeat_interval_s * 1000UL;
        if (heartbeat_ms && (!heartbeat_sent || now_ms() - last_heartbeat >= heartbeat_ms)) {
            // Stamped first, so an unreachable server is tried again at the
            // next interval rather than on every pass.
            last_heartbeat = now_ms();
            heartbeat_sent = true;
            nextiot_heartbeat();
        }
        bool wanted;
        {
            Lock lock;
            wanted = c.flush_wanted;
            c.flush_wanted = false;
        }
        if (wanted || (retry_queue && now_ms() - last_queue_retry >= kQueueRetryMs)) {
            last_queue_retry = now_ms();
            flush_queue();
        }
        flush_logs(false);
    }
}

}  // namespace


Client &client() {
    static Client instance;
    return instance;
}

// Made on first use, so handlers may be registered before nextiot_start.
// Recursive: a function that locks may call another that does.
SemaphoreHandle_t library_lock() {
    static StaticSemaphore_t buffer;
    static portMUX_TYPE guard = portMUX_INITIALIZER_UNLOCKED;
    Client &c = client();
    if (!c.lock) {
        portENTER_CRITICAL(&guard);
        if (!c.lock) c.lock = xSemaphoreCreateRecursiveMutexStatic(&buffer);
        portEXIT_CRITICAL(&guard);
    }
    return c.lock;
}

Lock::Lock() { xSemaphoreTakeRecursive(library_lock(), portMAX_DELAY); }
Lock::~Lock() { xSemaphoreGiveRecursive(client().lock); }

void set_error(const std::string &error) {
    Lock lock;
    client().last_error = error;
}

std::string error() {
    Lock lock;
    return client().last_error;
}

void wake() {
    TaskHandle_t task = client().task;
    if (task) xTaskNotifyGive(task);
}

bool time_is_set() { return time(nullptr) > 1600000000; }

std::string timestamp(time_t at) {
    char text[40];
    const size_t length = nextiot_timestamp(at, text, sizeof(text));
    return std::string(text, length);
}

HttpResponse post(const std::string &path, const std::string &body) {
    Client &c = client();
    HttpRequest request;
    request.url = c.server_url + path;
    request.body = body;
    std::string ca;
    {
        Lock lock;
        ca = c.ca_pem;
    }
    request.ca_pem = ca.empty() ? nullptr : ca.c_str();
    HttpResponse response = http(request);
    if (!response.date.empty()) take_server_time(response.date);
    Lock lock;
    c.last_status = response.status;
    if (response.status >= 200 && response.status < 300) {
        if (c.queue_error.empty()) c.last_error.clear();
    } else if (response.status == 401) {
        c.last_error = "NextIoT refused the device ID or secret";
    } else if (response.status == 429) {
        c.last_error = "Sending too often: NextIoT asked to slow down";
    } else if (response.status < 0) {
        c.last_error = response.error;
    } else {
        c.last_error = "NextIoT answered " + std::to_string(response.status);
    }
    return response;
}

void use_ca(const std::string &pem) {
    Lock lock;
    client().ca_pem = pem;
}

void log_line(nextiot_log_level_t level, const std::string &message) {
    Client &c = client();
    const uint8_t index = level > NEXTIOT_LOG_ERROR ? static_cast<uint8_t>(NEXTIOT_LOG_INFO) : static_cast<uint8_t>(level);
    if (c.config.log_to_console) {
        if (index == NEXTIOT_LOG_ERROR) ESP_LOGE(TAG, "%s", message.c_str());
        else if (index == NEXTIOT_LOG_WARN) ESP_LOGW(TAG, "%s", message.c_str());
        else if (index == NEXTIOT_LOG_INFO) ESP_LOGI(TAG, "%s", message.c_str());
        else ESP_LOGD(TAG, "%s", message.c_str());
    }
    // NextIoT refuses an empty line; a long one is cut where NextIoT cuts it.
    if (message.empty()) return;
    {
        Lock lock;
        c.logs.push_back(LogLine{index, time(nullptr), message.substr(0, log_length(message))});
        if (c.logs.size() > kLogLines) c.logs.erase(c.logs.begin());
    }
    if (index == NEXTIOT_LOG_ERROR) {
        // Sent at once, from the library's task.
        last_log_flush = 0;
        wake();
    }
}

void flush_logs(bool force) {
    Client &c = client();
    if (!c.ready || !c.network_up) return;
    std::string body;
    size_t sent;
    {
        Lock lock;
        if (c.logs.empty()) return;
        const bool urgent = c.logs.back().level == NEXTIOT_LOG_ERROR;
        if (!force && !urgent && last_log_flush && now_ms() - last_log_flush < kLogFlushMs) return;
        body = "{\"entries\":[";
        for (size_t i = 0; i < c.logs.size(); ++i) {
            const LogLine &line = c.logs[i];
            if (i) body += ",";
            body += "{\"level\":" + json_string(kLevelNames[line.level]) + ",\"message\":" + json_string(line.message);
            const std::string at = timestamp(line.at);
            if (!at.empty()) body += ",\"at\":" + json_string(at);
            body += "}";
        }
        body += "]}";
        sent = c.logs.size();
    }
    last_log_flush = stamp(now_ms());
    const HttpResponse response = post("/device-logs", body);
    if ((response.status >= 200 && response.status < 300) || refused_for_good(response.status)) {
        // Only what was sent: a line logged meanwhile goes next time. A batch
        // refused for good goes too, or it would hold back every log after.
        Lock lock;
        c.logs.erase(c.logs.begin(), c.logs.begin() + (sent < c.logs.size() ? sent : c.logs.size()));
    }
}

void core_receipt(const char *json, size_t length) {
    Client &c = client();
    Lock lock;
    if (!c.pending_count) return;
    switch (read_receipt(json, length, c.pending_batch)) {
        case Receipt::Delivered: accept_pending_locked("mqtt"); break;
        case Receipt::Refused: refuse_pending_locked(); break;
        case Receipt::None: break;
    }
}

void core_uplink_connected() {
    // A batch waiting for its receipt goes again.
    {
        Lock lock;
        client().pending_sent_at = 0;
        client().flush_wanted = queued_locked() > 0;
    }
    wake();
}

void report_state_values() {
    if (state_reporter) state_reporter(state_reporter_context);
}

}  // namespace nextiot


// ---------------------------------------------------------------------------
// The API
// ---------------------------------------------------------------------------

using namespace nextiot;

esp_err_t nextiot::prepare_system() {
    // A full or newer NVS is the app's to erase (it holds more than NextIoT).
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;
    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    err = esp_event_loop_create_default();
    return err == ESP_ERR_INVALID_STATE ? ESP_OK : err;
}

extern "C" esp_err_t nextiot_start(const nextiot_config_t *config) {
    if (!config) return ESP_ERR_INVALID_ARG;
    Client &c = client();
    if (c.started) return ESP_ERR_INVALID_STATE;
    const esp_err_t prepared = prepare_system();
    if (prepared != ESP_OK) return prepared;
    c.config = *config;
    library_lock();
    sleep_done = xSemaphoreCreateBinary();
    if (!c.lock || !sleep_done) return ESP_ERR_NO_MEM;

    // Given values are saved; missing ones come from what the device saved.
    c.server_url = trimmed(settings::provision(keys::kServer, config->server_url));
    while (!c.server_url.empty() && c.server_url.back() == '/') c.server_url.pop_back();
    c.device_id = settings::provision(keys::kDeviceId, config->device_id);
    c.device_secret = settings::provision(keys::kSecret, config->device_secret);
    // A CA changed from the console wins over the one built in.
    c.ca_pem = settings::get(keys::kCaRemote) == "1" ? settings::get(keys::kCa)
                                                     : settings::provision(keys::kCa, config->ca_pem);
    if (config->timezone) c.timezone = posix_zone(config->timezone);
    if (config->ntp_server) c.ntp_server = config->ntp_server;
    if (config->mqtt_host) c.mqtt_host = config->mqtt_host;
    if (config->mqtt_ca_pem) c.mqtt_ca_pem = config->mqtt_ca_pem;
    if (config->mqtt_topic_prefix && config->mqtt_topic_prefix[0]) c.mqtt_prefix = config->mqtt_topic_prefix;
    if (config->firmware_version) c.firmware_version = config->firmware_version;
    if (config->project_key) c.project_key = config->project_key;
    if (config->ota_key_id) c.ota_key_id = config->ota_key_id;
    if (config->ota_public_key) c.ota_public_key = config->ota_public_key;
    // Only how times are written; the clock itself stays UTC.
    setenv("TZ", c.timezone.c_str(), 1);
    tzset();

    if (c.server_url.empty() || c.device_id.empty() || c.device_secret.empty()) {
        c.last_error = "Not set up: give the server URL, device ID and secret (or use the setup console or page)";
    } else if (!starts_with(c.server_url, "https://") && !starts_with(c.server_url, "http://")) {
        c.last_error = "The server URL must start with https:// or http://";
    } else {
        c.ready = true;
    }
    c.started = true;
    restore_queue();

    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_ip_event, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_ip_event, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, on_ip_event, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_GOT_IP, on_ip_event, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_LOST_IP, on_ip_event, nullptr);
    c.network_up = any_network();

    const uint32_t stack = config->task_stack_bytes ? config->task_stack_bytes : 8192;
    const UBaseType_t priority = config->task_priority ? config->task_priority : 5;
    if (xTaskCreate(task_main, "nextiot", stack, nullptr, priority, &c.task) != pdPASS) return ESP_ERR_NO_MEM;
    if (!c.ready) ESP_LOGW(TAG, "%s", c.last_error.c_str());
    return ESP_OK;
}

extern "C" esp_err_t nextiot_add_number(const char *key, double value, const char *unit) {
    if (!isfinite(value)) {
        if (client().started) set_error("Non-finite sensor value refused");
        return ESP_ERR_INVALID_ARG;
    }
    return add_value(key, number_json(value), unit);
}

extern "C" esp_err_t nextiot_add_bool(const char *key, bool value) {
    return add_value(key, value ? "true" : "false", nullptr);
}

extern "C" esp_err_t nextiot_add_string(const char *key, const char *value) {
    return add_value(key, json_string(value ? value : ""), nullptr);
}

extern "C" esp_err_t nextiot_add_number_at(const char *key, double value, const char *unit, time_t measured_at) {
    Client &c = client();
    if (!key || !key[0] || !isfinite(value)) return ESP_ERR_INVALID_ARG;
    if (!c.started) return ESP_ERR_INVALID_STATE;
    Lock lock;
    const std::string named = unit && unit[0] ? std::string(unit) : unit_for(key);
    c.queue.push_back(sample_json(measured_at > 1600000000 ? timestamp(measured_at) : std::string(),
                                  {Value{key, number_json(value)}}, {Value{key, named}}));
    trim_queue_locked();
    save_queue_locked();
    return ESP_OK;
}

extern "C" esp_err_t nextiot_set_unit(const char *key, const char *unit) {
    Client &c = client();
    if (!key || !key[0]) return ESP_ERR_INVALID_ARG;
    Lock lock;
    for (Value &entry : c.units) {
        if (entry.key == key) {
            entry.json = unit ? unit : "";
            return ESP_OK;
        }
    }
    c.units.push_back(Value{key, unit ? unit : ""});
    return ESP_OK;
}

extern "C" esp_err_t nextiot_send(void) {
    Client &c = client();
    if (!c.started) return ESP_ERR_INVALID_STATE;
    {
        Lock lock;
        stamp_current_locked();
        if (!queued_locked()) return ESP_ERR_NOT_FOUND;
        c.flush_wanted = true;
    }
    wake();
    return ESP_OK;
}

extern "C" esp_err_t nextiot_flush(uint32_t timeout_ms) {
    Client &c = client();
    if (!c.started) return ESP_ERR_INVALID_STATE;
    nextiot_send();
    const uint32_t started = now_ms();
    while (true) {
        {
            Lock lock;
            if (!queued_locked()) return ESP_OK;
        }
        if (now_ms() - started >= timeout_ms) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

extern "C" esp_err_t nextiot_heartbeat(void) {
    esp_err_t err = nextiot_add_bool("heartbeat", true);
    return err == ESP_OK ? nextiot_send() : err;
}

extern "C" esp_err_t nextiot_discard_queued(void) {
    Client &c = client();
    if (!c.started) return ESP_ERR_INVALID_STATE;
    Lock lock;
    c.dropped += queued_locked();
    c.current.clear();
    c.current_units.clear();
    c.queue.clear();
    c.pending_payload.clear();
    c.pending_batch.clear();
    c.pending_count = 0;
    c.pending_sent_at = 0;
    retry_queue = false;
    save_queue_locked();
    return ESP_OK;
}

extern "C" void nextiot_vlog(nextiot_log_level_t level, const char *format, va_list args) {
    char text[256];
    vsnprintf(text, sizeof(text), format ? format : "", args);
    log_line(level, text);
}

extern "C" void nextiot_log(nextiot_log_level_t level, const char *format, ...) {
    va_list args;
    va_start(args, format);
    nextiot_vlog(level, format, args);
    va_end(args);
}

extern "C" esp_err_t nextiot_on_report_state(nextiot_state_reporter_t reporter, void *context) {
    state_reporter = reporter;
    state_reporter_context = context;
    return ESP_OK;
}

extern "C" esp_err_t nextiot_get_status(nextiot_status_t *status) {
    if (!status) return ESP_ERR_INVALID_ARG;
    Client &c = client();
    memset(status, 0, sizeof(*status));
    if (!c.started) return ESP_ERR_INVALID_STATE;
    status->network_up = c.network_up;
    status->time_set = time_is_set();
    status->mqtt_connected = mqtt_connected();
    status->setup_portal_open = setup_portal_open();
    Lock lock;
    status->ready = c.ready;
    status->queued = queued_locked();
    status->dropped = c.dropped;
    status->last_status = c.last_status;
    strlcpy(status->transport, c.last_transport.c_str(), sizeof(status->transport));
    strlcpy(status->last_error, c.last_error.c_str(), sizeof(status->last_error));
    return ESP_OK;
}

extern "C" size_t nextiot_timestamp(time_t at, char *out, size_t out_size) {
    if (!out || !out_size) return 0;
    out[0] = '\0';
    if (at == 0) at = time(nullptr);
    if (at < 1600000000) return 0;
    struct tm local;
    localtime_r(&at, &local);
    char text[40];
    const size_t length = strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S%z", &local);
    if (length < 5) return 0;
    // RFC 3339 wants "+04:00"; strftime gives "+0400".
    std::string value(text, length);
    value.insert(value.size() - 2, ":");
    return strlcpy(out, value.c_str(), out_size) < out_size ? value.size() : out_size - 1;
}

extern "C" esp_err_t nextiot_sleep(uint32_t seconds) {
    Client &c = client();
    if (!c.started) return ESP_ERR_INVALID_STATE;
    if (xTaskGetCurrentTaskHandle() == c.task) return ESP_ERR_INVALID_STATE;  // not from a command handler
    sleep_result = ESP_OK;
    sleep_seconds = seconds ? seconds : 1;
    wake();
    // Back here only when sleep was refused.
    xSemaphoreTake(sleep_done, portMAX_DELAY);
    return sleep_result;
}
