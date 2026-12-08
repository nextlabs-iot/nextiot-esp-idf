// Data and commands over one MQTT connection (ESP-IDF's esp-mqtt).

#include <string.h>

#include "esp_crt_bundle.h"
#include "mqtt_client.h"
#include "nextiot_internal.h"

namespace nextiot {

namespace {

const int kBufferBytes = 4096;  // what NextIoT's broker takes in one message

esp_mqtt_client_handle_t handle = nullptr;
volatile bool connected = false;
bool configured = false;
std::string error_text;  // under the client's lock
std::string ca;          // the CA in use (empty: the bundle)
std::string uri, telemetry_ack_topic, commands_topic;
int command_subscription = -1, receipt_subscription = -1;
// A message larger than one MQTT_EVENT_DATA arrives in pieces.
std::string piece_topic, piece_data;

std::string topic(const char *suffix) {
    Client &c = client();
    return c.mqtt_prefix + "/" + c.device_id + "/" + suffix;
}

void set_mqtt_error(const std::string &text) {
    Lock lock;
    error_text = text;
    if (!text.empty()) client().last_error = text;
}

void deliver(const std::string &incoming, const std::string &data) {
    if (incoming == telemetry_ack_topic) {
        core_receipt(data.data(), data.size());
    } else if (incoming == commands_topic) {
        control_deliver(data);
    }
}

void on_event(void *, esp_event_base_t, int32_t id, void *data) {
    auto *event = static_cast<esp_mqtt_event_handle_t>(data);
    switch (static_cast<esp_mqtt_event_id_t>(id)) {
        case MQTT_EVENT_CONNECTED:
            command_subscription = esp_mqtt_client_subscribe(handle, commands_topic.c_str(), 1);
            receipt_subscription = esp_mqtt_client_subscribe(handle, telemetry_ack_topic.c_str(), 1);
            if (command_subscription < 0 || receipt_subscription < 0) {
                set_mqtt_error("MQTT subscription request failed");
            }
            break;
        case MQTT_EVENT_SUBSCRIBED:
            // Both granted: ready for data and commands.
            if (event->msg_id == receipt_subscription) {
                connected = true;
                set_mqtt_error("");
                core_uplink_connected();
            }
            break;
        case MQTT_EVENT_DISCONNECTED:
            connected = false;
            break;
        case MQTT_EVENT_ERROR:
            if (event->error_handle) {
                const esp_mqtt_error_codes_t *e = event->error_handle;
                if (e->error_type == MQTT_ERROR_TYPE_SUBSCRIBE_FAILED) {
                    connected = false;
                    set_mqtt_error("The broker refused this device's topics (check its MQTT access)");
                } else if (e->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
                    set_mqtt_error("The broker refused the device ID or secret (code " +
                                   std::to_string(e->connect_return_code) + ")");
                } else {
                    set_mqtt_error("MQTT connection failed (" + std::string(esp_err_to_name(e->esp_tls_last_esp_err)) +
                                   ")");
                }
            }
            break;
        case MQTT_EVENT_DATA:
            if (event->current_data_offset == 0) {
                piece_topic.assign(event->topic ? event->topic : "", event->topic_len);
                piece_data.clear();
            }
            if (event->total_data_len > kBufferBytes) break;  // not one of NextIoT's
            piece_data.append(event->data, event->data_len);
            if (event->current_data_offset + event->data_len >= event->total_data_len) {
                deliver(piece_topic, piece_data);
            }
            break;
        default:
            break;
    }
}

bool connect_with(const std::string &pem) {
    Client &c = client();
    esp_mqtt_client_config_t config = {};
    config.broker.address.uri = uri.c_str();
    if (c.config.mqtt_port != 1883) {
        if (!pem.empty()) config.broker.verification.certificate = pem.c_str();
        else config.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    }
    // The broker knows the device by its ID and secret, and lets it use only
    // its own topics.
    config.credentials.client_id = c.device_id.c_str();
    config.credentials.username = c.device_id.c_str();
    config.credentials.authentication.password = c.device_secret.c_str();
    config.session.keepalive = 30;
    config.buffer.size = kBufferBytes;
    config.buffer.out_size = kBufferBytes;
    config.network.reconnect_timeout_ms = 5000;
    handle = esp_mqtt_client_init(&config);
    if (!handle) {
        set_mqtt_error("Not enough memory for MQTT");
        return false;
    }
    esp_mqtt_client_register_event(handle, MQTT_EVENT_ANY, on_event, nullptr);
    return esp_mqtt_client_start(handle) == ESP_OK;
}

void stop() {
    if (!handle) return;
    esp_mqtt_client_stop(handle);
    esp_mqtt_client_destroy(handle);
    handle = nullptr;
    connected = false;
}

}  // namespace


void mqtt_start() {
    Client &c = client();
    if (c.mqtt_host.empty() || !c.ready) return;
    if (!c.config.mqtt_port) c.config.mqtt_port = 8883;
    // A CA changed from the console wins over the one built in.
    ca = settings::get(keys::kMqttCaRemote) == "1" ? settings::get(keys::kMqttCa)
                                                    : settings::provision(keys::kMqttCa, c.mqtt_ca_pem.c_str());
    uri = std::string(c.config.mqtt_port == 1883 ? "mqtt://" : "mqtts://") + c.mqtt_host + ":" +
          std::to_string(c.config.mqtt_port);
    commands_topic = topic("commands");
    telemetry_ack_topic = topic("telemetry/ack");
    configured = connect_with(ca);
}

bool mqtt_configured() { return configured; }
bool mqtt_connected() { return configured && connected; }
bool mqtt_fallback() { return client().config.mqtt_http_fallback; }
bool mqtt_encrypted() { return configured && client().config.mqtt_port != 1883; }

size_t mqtt_room(const char *suffix) {
    const size_t length = topic(suffix).size();
    return kBufferBytes > static_cast<int>(length + 7) ? kBufferBytes - length - 7 : 0;
}

bool mqtt_publish(const char *suffix, const std::string &payload) {
    if (!mqtt_connected()) return false;
    const int id = esp_mqtt_client_publish(handle, topic(suffix).c_str(), payload.data(),
                                           static_cast<int>(payload.size()), 0, 0);
    if (id < 0) {
        set_mqtt_error("MQTT publish failed; the batch is kept");
        return false;
    }
    return true;
}

void mqtt_poll_receipts() {}  // esp-mqtt delivers them on its own task

std::string mqtt_error() {
    Lock lock;
    return error_text;
}

std::string mqtt_trust() {
    if (!mqtt_encrypted()) return "";
    return ca.empty() ? "bundle" : sha256_hex(normalize_pem(ca));
}

void mqtt_close() { stop(); }

bool mqtt_try_ca(const std::string &pem) {
    if (!mqtt_encrypted()) return false;
    const std::string previous = ca;
    stop();
    ca = pem;
    connect_with(ca);
    // Kept only when the broker is verified with it within 15 s.
    const uint32_t started = now_ms();
    while (!connected && now_ms() - started < 15000) vTaskDelay(pdMS_TO_TICKS(100));
    if (!connected) {
        stop();
        ca = previous;
        connect_with(ca);
        return false;
    }
    if (pem.empty()) settings::remove(keys::kMqttCa);
    else settings::put(keys::kMqttCa, pem);
    settings::put(keys::kMqttCaRemote, "1");
    return true;
}

}  // namespace nextiot
