// Commands, dashboard switches (outputs), settings from the console, the
// command catalog and command answers.

#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nextiot_internal.h"

struct nextiot_command {
    nextiot::Command command;
};

namespace nextiot {

namespace {

const uint32_t kCatalogRetryMs = 60000;
const uint32_t kAckRetryMs = 5000;
const size_t kRemembered = 16;
const size_t kInbox = 16;

struct Handler {
    std::string name;
    nextiot_command_handler_t handler;
    void *context;
    std::string description;
};

struct Output {
    std::string key;
    int gpio;
    bool active_low;
    bool restore;
    bool state;
};

struct Result {
    std::string id;
    bool ok;
    std::string message;
};

// Under the client's lock: changed from any task, used by the library's.
std::vector<Handler> handlers;
std::vector<Output> outputs;
std::vector<std::string> inbox;
nextiot_config_handler_t config_handler = nullptr;
void *config_context = nullptr;

// Only in the library's task.
std::vector<Result> seen, pending_acks;
uint32_t last_poll = 0, last_catalog_attempt = 0, last_ack_retry = 0;
bool catalog_sent = false, states_reported = false;

// "o_<key>", at most 15 characters (an NVS key).
std::string output_key(const std::string &key) { return ("o_" + key).substr(0, 15); }

void drive(const Output &output) {
    gpio_set_level(static_cast<gpio_num_t>(output.gpio), (output.state != output.active_low) ? 1 : 0);
}

void retry_acks() {
    Client &c = client();
    if (!c.network_up || pending_acks.empty() || (last_ack_retry && now_ms() - last_ack_retry < kAckRetryMs)) return;
    last_ack_retry = stamp(now_ms());
    const Result pending = pending_acks.front();
    std::string body = "{\"id\":" + json_string(pending.id) + ",\"status\":" + (pending.ok ? "\"ok\"" : "\"error\"");
    if (!pending.message.empty()) body += ",\"message\":" + json_string(pending.message);
    body += "}";
    if (mqtt_connected()) mqtt_publish("commands/ack", body);
    // A QoS-0 MQTT write cannot prove NextIoT saved it: HTTP says so.
    const HttpResponse response = post("/device-commands/" + pending.id + "/ack", body);
    const int status = response.status;
    if ((status >= 200 && status < 300) ||
        refused_for_good(status)) {
        // A 4xx other than those will never be taken (the command is gone):
        // dropped, or it would hold back every answer after it.
        pending_acks.erase(pending_acks.begin());
    }
}

void acknowledge(const std::string &id, bool ok, const std::string &message) {
    bool known = false;
    for (const Result &result : seen) known = known || result.id == id;
    if (!known) {
        seen.push_back(Result{id, ok, message});
        if (seen.size() > kRemembered) seen.erase(seen.begin());
    }
    for (const Result &result : pending_acks) {
        if (result.id == id) return;
    }
    pending_acks.push_back(Result{id, ok, message});
    if (pending_acks.size() > kRemembered) pending_acks.erase(pending_acks.begin());
    last_ack_retry = 0;
    retry_acks();
}

void report_state() {
    std::vector<Output> now;
    {
        Lock lock;
        now = outputs;
    }
    for (const Output &output : now) nextiot_add_bool(output.key.c_str(), output.state);
    report_state_values();
    nextiot_send();
}

void set_output(const std::string &key, bool on, bool report) {
    Output output;
    {
        Lock lock;
        Output *found = nullptr;
        for (Output &candidate : outputs) {
            if (candidate.key == key) found = &candidate;
        }
        if (!found) return;
        found->state = on;
        output = *found;
    }
    drive(output);
    if (output.restore) settings::put(output_key(key).c_str(), on ? "1" : "0");
    if (report) {
        nextiot_add_bool(key.c_str(), on);
        nextiot_send();
    }
}

void apply_config(const cJSON *values) {
    // Merged into what is stored: {key: JSON value}.
    cJSON *stored = cJSON_Parse(settings::get(keys::kConfig, "{}").c_str());
    if (!cJSON_IsObject(stored)) {
        cJSON_Delete(stored);
        stored = cJSON_CreateObject();
    }
    const cJSON *value = nullptr;
    cJSON_ArrayForEach(value, values) {
        cJSON *copy = cJSON_Duplicate(value, true);
        if (cJSON_HasObjectItem(stored, value->string)) {
            cJSON_ReplaceItemInObjectCaseSensitive(stored, value->string, copy);
        } else {
            cJSON_AddItemToObject(stored, value->string, copy);
        }
    }
    char *text = cJSON_PrintUnformatted(stored);
    if (text) settings::put(keys::kConfig, text);
    cJSON_free(text);
    cJSON_Delete(stored);
    nextiot_config_handler_t handler;
    void *context;
    {
        Lock lock;
        handler = config_handler;
        context = config_context;
    }
    if (!handler) return;
    cJSON_ArrayForEach(value, values) {
        std::string shown;
        if (cJSON_IsString(value)) {
            shown = value->valuestring;
        } else {
            char *json = cJSON_PrintUnformatted(value);
            shown = json ? json : "";
            cJSON_free(json);
        }
        handler(value->string, shown.c_str(), context);
    }
}

bool builtin(Command &command, const cJSON *value, bool &ok) {
    Client &c = client();
    if (command.name == "report_state") {
        report_state();
        ok = true;
        return true;
    }
    if (command.name == "set_config") {
        ok = cJSON_IsObject(value);
        if (ok) apply_config(value);
        else command.failure = "set_config needs {\"key\": value}";
        return true;
    }
    if (command.name == "restart") {
        if (!c.config.allow_remote_restart) {
            command.failure = "Remote restart is off on this device";
            ok = false;
            return true;
        }
        answer_now(command, true);
        flush_logs(true);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    }
    return false;
}

bool handle_output(Command &command, bool &ok) {
    std::string key;
    bool state = false;
    {
        Lock lock;
        for (const Output &output : outputs) {
            if (command.name == output.key || command.name == "set_" + output.key) {
                key = output.key;
                state = output.state;
            }
        }
    }
    if (key.empty()) return false;
    nextiot_command_t wrapper{command};
    const bool toggle = strcasecmp(command.value_text.c_str(), "toggle") == 0;
    set_output(key, toggle ? !state : nextiot_command_as_bool(&wrapper), true);
    ok = true;
    return true;
}

void run(const std::string &json) {
    cJSON *doc = cJSON_Parse(json.c_str());
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(doc, "id");
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(doc, "name");
    if (!cJSON_IsString(id) || !cJSON_IsString(name) || !id->valuestring[0] || !name->valuestring[0]) {
        cJSON_Delete(doc);
        return;
    }
    nextiot_command_t wrapper;
    Command &command = wrapper.command;
    command.id = id->valuestring;
    command.name = name->valuestring;
    for (const Result &result : seen) {
        // Delivered twice: the same answer again, not a second run.
        if (result.id == command.id) {
            acknowledge(result.id, result.ok, result.message);
            cJSON_Delete(doc);
            return;
        }
    }
    const cJSON *expires = cJSON_GetObjectItemCaseSensitive(doc, "expires_at");
    if (cJSON_IsNumber(expires) && expires->valuedouble > 0 && time_is_set() &&
        static_cast<double>(time(nullptr)) > expires->valuedouble) {
        acknowledge(command.id, false, "Arrived after it expired");
        cJSON_Delete(doc);
        return;
    }
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(doc, "value");
    char *value_json = value ? cJSON_PrintUnformatted(value) : nullptr;
    command.value_json = value_json ? value_json : "null";
    cJSON_free(value_json);
    command.value_text = cJSON_IsString(value) ? value->valuestring
                         : cJSON_IsNull(value) || !value ? ""
                                                         : command.value_json;

    bool ok = false, handled = false;
    nextiot_command_handler_t handler = nullptr;
    void *context = nullptr;
    {
        Lock lock;
        for (const Handler &entry : handlers) {
            if (entry.name == command.name) {
                handler = entry.handler;
                context = entry.context;
                handled = true;
            }
        }
    }
    if (handled) ok = handler ? handler(&wrapper, context) : false;
    if (!handled) handled = handle_output(command, ok);
    if (!handled) handled = builtin(command, value, ok);
    if (!handled) handled = ota_command(command, ok);
    if (!handled) handled = ca_command(command, ok);
    cJSON_Delete(doc);
    if (command.answered) return;  // answered before acting
    if (!handled) command.failure = "This device has no command \"" + command.name + "\"";
    acknowledge(command.id, handled && ok, command.failure);
}

void poll() {
    const HttpResponse response = post("/device-commands", "");
    if (response.status != 200) return;
    cJSON *doc = cJSON_Parse(response.body.c_str());
    const cJSON *command = nullptr;
    std::vector<std::string> commands;
    cJSON_ArrayForEach(command, cJSON_GetObjectItemCaseSensitive(doc, "commands")) {
        char *text = cJSON_PrintUnformatted(command);
        if (text) commands.push_back(text);
        cJSON_free(text);
    }
    cJSON_Delete(doc);
    for (const std::string &text : commands) run(text);
}

void describe_one(std::string &out, const std::string &name, const char *kind, const std::string &description,
                  const char *value = nullptr) {
    if (out.size() > 1) out += ",";
    out += "{\"name\":" + json_string(name) + ",\"kind\":" + json_string(kind);
    if (value) out += ",\"value\":" + json_string(value);
    if (!description.empty()) out += ",\"description\":" + json_string(description);
    out += "}";
}

bool send_catalog() {
    Client &c = client();
    std::string commands = "[";
    {
        Lock lock;
        for (const Handler &entry : handlers) describe_one(commands, entry.name, "custom", entry.description);
        for (const Output &output : outputs) {
            describe_one(commands, "set_" + output.key, "output",
                         "Turns \"" + output.key + "\" on or off (true, false, \"toggle\"); reports it back", "bool");
        }
    }
    describe_one(commands, "report_state", "builtin", "Reports the outputs' state now");
    describe_one(commands, "set_config", "builtin", "Saves settings on the device: {\"key\": value}");
    if (c.config.allow_remote_restart) describe_one(commands, "restart", "builtin", "Restarts the device");
    ota_describe(commands);
    commands += "]";
    // Which CA it verifies with, so the console can tell.
    std::string server;
    if (starts_with(c.server_url, "http://")) {
        server = "http";
    } else {
        Lock lock;
        server = c.ca_pem.empty() ? "bundle" : sha256_hex(normalize_pem(c.ca_pem));
    }
    std::string trust = "{\"server\":" + json_string(server);
    const std::string mqtt = mqtt_trust();
    if (!mqtt.empty()) trust += ",\"mqtt\":" + json_string(mqtt);
    trust += "}";
    const HttpResponse response = post("/device-commands/catalog", "{\"commands\":" + commands + ",\"trust\":" + trust + "}");
    return response.status >= 200 && response.status < 300;
}

}  // namespace


void answer_now(Command &command, bool ok) {
    if (command.answered) return;
    command.answered = true;
    acknowledge(command.id, ok, command.failure);
}

void control_start() {
    std::vector<Output> now;
    {
        Lock lock;
        for (Output &output : outputs) {
            output.state = output.restore && settings::get(output_key(output.key).c_str()) == "1";
        }
        now = outputs;
    }
    for (const Output &output : now) drive(output);
}

bool control_deliver(const std::string &json) {
    // Run from the library's task, not the MQTT task: a handler may send.
    {
        Lock lock;
        if (inbox.size() >= kInbox) inbox.erase(inbox.begin());
        inbox.push_back(json);
    }
    wake();
    return true;
}

void control_online() {
    Client &c = client();
    const uint32_t poll_ms = (c.config.command_poll_interval_s ? c.config.command_poll_interval_s : 5) * 1000UL;
    if ((!mqtt_configured() || (mqtt_fallback() && !mqtt_connected())) &&
        (last_poll == 0 || now_ms() - last_poll >= poll_ms)) {
        last_poll = stamp(now_ms());
        poll();
    }
    retry_acks();
    while (true) {
        std::string json;
        {
            Lock lock;
            if (inbox.empty()) break;
            json = inbox.front();
            inbox.erase(inbox.begin());
        }
        run(json);
    }
    if (!catalog_sent && (last_catalog_attempt == 0 || now_ms() - last_catalog_attempt >= kCatalogRetryMs)) {
        last_catalog_attempt = stamp(now_ms());
        catalog_sent = send_catalog();
    }
    bool any_output;
    {
        Lock lock;
        any_output = !outputs.empty();
    }
    if (!states_reported && any_output) {
        // So a dashboard shows what the outputs are after a restart.
        states_reported = true;
        report_state();
    }
}

void control_catalog_changed() { catalog_sent = false; }

}  // namespace nextiot


// ---------------------------------------------------------------------------
// The API
// ---------------------------------------------------------------------------

using namespace nextiot;

extern "C" esp_err_t nextiot_on_command(const char *name, nextiot_command_handler_t handler, void *context,
                                        const char *description) {
    if (!name || !name[0] || !handler) return ESP_ERR_INVALID_ARG;
    {
        Lock lock;
        bool replaced = false;
        for (Handler &entry : handlers) {
            if (entry.name == name) {  // the same name twice: the last one wins
                entry = Handler{name, handler, context, description ? description : ""};
                replaced = true;
            }
        }
        if (!replaced) handlers.push_back(Handler{name, handler, context, description ? description : ""});
    }
    control_catalog_changed();
    return ESP_OK;
}

extern "C" const char *nextiot_command_id(const nextiot_command_t *command) {
    return command ? command->command.id.c_str() : "";
}

extern "C" const char *nextiot_command_name(const nextiot_command_t *command) {
    return command ? command->command.name.c_str() : "";
}

extern "C" const char *nextiot_command_value_json(const nextiot_command_t *command) {
    return command ? command->command.value_json.c_str() : "null";
}

extern "C" bool nextiot_command_as_bool(const nextiot_command_t *command) {
    if (!command) return false;
    const std::string &json = command->command.value_json;
    if (json == "true") return true;
    if (json == "false" || json == "null") return false;
    const char *text = command->command.value_text.c_str();
    char *end = nullptr;
    const double number = strtod(text, &end);
    if (end && end != text && *end == '\0') return number != 0;
    return strcasecmp(text, "on") == 0 || strcasecmp(text, "true") == 0 || strcasecmp(text, "yes") == 0 ||
           strcmp(text, "1") == 0;
}

extern "C" double nextiot_command_as_number(const nextiot_command_t *command) {
    return command ? strtod(command->command.value_text.c_str(), nullptr) : 0;
}

extern "C" const char *nextiot_command_as_string(const nextiot_command_t *command) {
    return command ? command->command.value_text.c_str() : "";
}

extern "C" void nextiot_command_fail(nextiot_command_t *command, const char *reason) {
    if (command) command->command.failure = reason ? reason : "";
}

extern "C" esp_err_t nextiot_bind_output(const char *key, int gpio, bool active_low, bool restore_on_boot) {
    if (!key || !key[0] || !GPIO_IS_VALID_OUTPUT_GPIO(gpio)) return ESP_ERR_INVALID_ARG;
    Client &c = client();
    gpio_reset_pin(static_cast<gpio_num_t>(gpio));
    gpio_set_direction(static_cast<gpio_num_t>(gpio), GPIO_MODE_OUTPUT);
    Output output{key, gpio, active_low, restore_on_boot, false};
    // Bound after start: its last state comes back now.
    if (c.started && restore_on_boot) output.state = settings::get(output_key(key).c_str()) == "1";
    drive(output);
    {
        Lock lock;
        outputs.push_back(output);
    }
    control_catalog_changed();
    return ESP_OK;
}

extern "C" esp_err_t nextiot_on_config(nextiot_config_handler_t handler, void *context) {
    Lock lock;
    config_handler = handler;
    config_context = context;
    return ESP_OK;
}

extern "C" esp_err_t nextiot_get_config(const char *key, char *out, size_t out_size) {
    if (!key || !out || !out_size) return ESP_ERR_INVALID_ARG;
    out[0] = '\0';
    cJSON *stored = cJSON_Parse(settings::get(keys::kConfig, "{}").c_str());
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(stored, key);
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (value && !cJSON_IsNull(value)) {
        std::string text;
        if (cJSON_IsString(value)) {
            text = value->valuestring;
        } else {
            char *json = cJSON_PrintUnformatted(value);
            text = json ? json : "";
            cJSON_free(json);
        }
        err = strlcpy(out, text.c_str(), out_size) < out_size ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    cJSON_Delete(stored);
    return err;
}
