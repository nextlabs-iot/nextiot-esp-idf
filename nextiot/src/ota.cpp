// Signed updates over the air, and CA changes from the console (set_ca).

#include <string.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_flash.h"
#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "nextiot_internal.h"
#include "sdkconfig.h"

namespace nextiot {

namespace {

const uint32_t kHealthTimeoutMs = 5UL * 60UL * 1000UL;
const uint32_t kStallMs = 20000;

bool enabled = false;
uint32_t build_number = 0;
uint32_t interval_ms = 0, built_in_interval_ms = 0;
uint32_t next_check_at = 0, boot_at = 0;
bool checked_once = false, health_pending = true, looped = false;
std::string last_error;

std::string event_id(const char *kind) {
    char text[48];
    snprintf(text, sizeof(text), "%s-%08lx", kind, static_cast<unsigned long>(esp_random() & 0x7FFFFFFF));
    return text;
}

bool report(const std::string &id, uint32_t release_id, const char *type, const char *details_json = nullptr) {
    std::string body = "{\"event_id\":" + json_string(id) + ",\"release_id\":" + std::to_string(release_id) +
                       ",\"event_type\":" + json_string(type);
    if (details_json) body += std::string(",\"details\":") + details_json;
    body += "}";
    const HttpResponse response = post("/ota/events", body);
    return response.status >= 200 && response.status < 300;
}

// The key update manifests (and CAs) are signed with: the one given in the
// code, the pinned one, or (over verified HTTPS only) the first one offered.
bool verify_signed(const std::string &payload, const std::string &signature, const std::string &key_id,
                   const std::string &offered_key, std::string *error) {
    Client &c = client();
    const std::string id = !c.ota_key_id.empty() ? c.ota_key_id : settings::get(keys::kOtaKeyId);
    const std::string key = !c.ota_public_key.empty() ? c.ota_public_key : settings::get(keys::kOtaPublicKey);
    if (key.empty()) {
        // A signature cannot authenticate the key that arrived beside it.
        if (!may_pin_offered_key(c.server_url)) {
            if (error) *error = "The first signing key needs https:// or a key given in the code";
            return false;
        }
        if (offered_key.empty() || key_id.empty() || !verify_ed25519(offered_key, payload, signature)) return false;
        if (!settings::put(keys::kOtaKeyId, key_id) || !settings::put(keys::kOtaPublicKey, offered_key)) {
            if (error) *error = "Could not save the signing key";
            return false;
        }
        return true;
    }
    return key_id == id && verify_ed25519(key, payload, signature);
}

void apply_interval(const std::string &seconds_text, bool remember) {
    const long seconds = atol(seconds_text.c_str());
    if (seconds < 60) return;  // absent or nonsense: keep the current one
    if (static_cast<uint32_t>(seconds) * 1000UL == interval_ms) return;
    interval_ms = static_cast<uint32_t>(seconds) * 1000UL;
    if (remember) settings::put(keys::kOtaInterval, std::to_string(seconds));
}

void schedule_next() {
    const uint32_t jitter = interval_ms / 5;
    const int32_t offset = jitter ? static_cast<int32_t>(esp_random() % (jitter * 2 + 1)) - static_cast<int32_t>(jitter) : 0;
    next_check_at = now_ms() + interval_ms + offset;
}

bool confirm_boot(uint32_t release_id) {
    if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) return false;
    health_pending = false;
    return report(event_id("boot"), release_id, "boot_confirmed");
}

void settle_pending_boot() {
    const std::string pending = settings::get(keys::kOtaPending);
    const size_t separator = pending.find(':');
    if (separator == std::string::npos || separator == 0) return;
    const uint32_t release_id = strtoul(pending.substr(0, separator).c_str(), nullptr, 10);
    const uint32_t pending_build = strtoul(pending.substr(separator + 1).c_str(), nullptr, 10);
    // Still the old build: the new one never came up and the bootloader went
    // back to this one.
    const bool settled = pending_build == build_number ? confirm_boot(release_id)
                                                       : report(event_id("boot-failed"), release_id, "boot_failed");
    if (settled) settings::remove(keys::kOtaPending);
}

std::string origin(const std::string &url) {
    const size_t scheme = url.find("://");
    const size_t path = url.find('/', scheme == std::string::npos ? 0 : scheme + 3);
    return path == std::string::npos ? url : url.substr(0, path);
}

bool install(const std::string &body) {
    Client &c = client();
    cJSON *offer = cJSON_Parse(body.c_str());
    if (!cJSON_IsObject(offer)) {
        cJSON_Delete(offer);
        last_error = "The update answer could not be read";
        return false;
    }
    auto text = [&](const char *name) {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(offer, name);
        return std::string(cJSON_IsString(item) && item->valuestring ? item->valuestring : "");
    };
    auto number = [&](const char *name) {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(offer, name);
        return cJSON_IsNumber(item) && item->valuedouble >= 0 ? static_cast<uint32_t>(item->valuedouble) : 0u;
    };
    const std::string payload = text("manifest_payload"), signature = text("manifest_signature");
    const std::string key_id = text("signing_key_id"), offered_key = text("signing_public_key");
    const std::string action = text("action"), token = text("download_token");
    std::string download_url = text("download_url");
    const uint32_t release_id = number("release_id"), offered_build = number("build_number");
    const uint32_t artifact_id = number("artifact_id");
    cJSON_Delete(offer);

    if (!verify_signed(payload, signature, key_id, offered_key, &last_error)) {
        if (last_error.empty()) last_error = "The update's signature is not valid";
        report(event_id("signature"), release_id, "signature_failure");
        return false;
    }
    std::string expected_sha;
    uint32_t expected_size = 0;
    if (!read_signed_artifact(payload, release_id, offered_build, artifact_id, c.project_key, expected_sha,
                              expected_size)) {
        last_error = "The update offer does not match its signed manifest";
        report(event_id("manifest"), release_id, "download_failed", "{\"error_code\":\"artifact_not_in_manifest\"}");
        return false;
    }
    if (offered_build <= build_number && (action != "rollback" || !may_pin_offered_key(c.server_url))) {
        last_error = "An older build needs an explicit rollback over https://";
        return false;
    }
    if (!starts_with(download_url, "http://") && !starts_with(download_url, "https://")) {
        download_url = origin(c.server_url) + download_url;
    }
    if (!starts_with(download_url, (origin(c.server_url) + "/").c_str())) {
        last_error = "The download must stay on the configured server";
        return false;
    }

    const esp_partition_t *target = esp_ota_get_next_update_partition(nullptr);
    if (!target || expected_size > target->size) {
        last_error = "The update does not fit the update partition";
        report(event_id("install"), release_id, "install_failed", "{\"error_code\":\"no_space_for_update\"}");
        return false;
    }

    std::string ca;
    {
        Lock lock;
        ca = c.ca_pem;
    }
    esp_http_client_config_t config = {};
    config.url = download_url.c_str();
    config.timeout_ms = kStallMs;
    config.buffer_size = 4096;
    config.buffer_size_tx = 2048;
    tls_config(config, download_url, ca.empty() ? nullptr : ca.c_str());
    esp_http_client_handle_t http = esp_http_client_init(&config);
    if (!http) return false;
    const std::string authorization = "Bearer " + token;
    esp_http_client_set_header(http, "Authorization", authorization.c_str());
    esp_http_client_set_header(http, "X-NextIoT-Device-Id", c.device_id.c_str());
    esp_http_client_set_header(http, "X-NextIoT-Device-Secret", c.device_secret.c_str());
    if (esp_http_client_open(http, 0) != ESP_OK || esp_http_client_fetch_headers(http) < 0 ||
        esp_http_client_get_status_code(http) != 200) {
        const std::string details = "{\"error_code\":\"http_" + std::to_string(esp_http_client_get_status_code(http)) + "\"}";
        esp_http_client_cleanup(http);
        report(event_id("download"), release_id, "download_failed", details.c_str());
        return false;
    }
    report(event_id("download"), release_id, "download_started");

    esp_ota_handle_t ota = 0;
    if (esp_ota_begin(target, expected_size, &ota) != ESP_OK) {
        esp_http_client_cleanup(http);
        last_error = "Could not start writing the update";
        report(event_id("install"), release_id, "install_failed", "{\"error_code\":\"no_space_for_update\"}");
        return false;
    }
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    std::vector<char> buffer(2048);
    uint32_t remaining = expected_size;
    const char *failure = nullptr;
    while (remaining > 0) {
        const int wanted = remaining < buffer.size() ? static_cast<int>(remaining) : static_cast<int>(buffer.size());
        const int count = esp_http_client_read(http, buffer.data(), wanted);
        if (count <= 0) {
            failure = "{\"error_code\":\"connection_lost\"}";
            break;
        }
        mbedtls_sha256_update(&sha, reinterpret_cast<const uint8_t *>(buffer.data()), count);
        if (esp_ota_write(ota, buffer.data(), count) != ESP_OK) {
            failure = "{\"error_code\":\"flash_write_failed\"}";
            break;
        }
        remaining -= count;
    }
    esp_http_client_cleanup(http);
    uint8_t digest[32];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    if (failure) {
        esp_ota_abort(ota);
        report(event_id("download"), release_id, strstr(failure, "flash") ? "install_failed" : "download_failed", failure);
        return false;
    }
    report(event_id("downloaded"), release_id, "download_completed");
    static const char *const kDigits = "0123456789abcdef";
    std::string got;
    for (uint8_t byte : digest) {
        got += kDigits[byte >> 4];
        got += kDigits[byte & 15];
    }
    if (strcasecmp(got.c_str(), expected_sha.c_str()) != 0) {
        esp_ota_abort(ota);
        last_error = "The update's SHA-256 does not match";
        report(event_id("integrity"), release_id, "integrity_failure");
        return false;
    }
    report(event_id("install"), release_id, "install_started");
    if (esp_ota_end(ota) != ESP_OK || esp_ota_set_boot_partition(target) != ESP_OK) {
        last_error = "The update image was rejected";
        report(event_id("install"), release_id, "install_failed", "{\"error_code\":\"image_rejected\"}");
        return false;
    }
    report(event_id("installed"), release_id, "installed");
    settings::put(keys::kOtaPending, std::to_string(release_id) + ":" + std::to_string(offered_build));
    flush_logs(true);
    vTaskDelay(pdMS_TO_TICKS(250));
    esp_restart();
    return true;
}

}  // namespace


bool ota_enabled() { return enabled; }

void ota_start() {
    Client &c = client();
    if (!c.ota_key_id.empty() && !c.ota_public_key.empty()) {
        // Saved, so CA changes and later builds that do not give it use it.
        settings::put(keys::kOtaKeyId, c.ota_key_id);
        settings::put(keys::kOtaPublicKey, c.ota_public_key);
    }
    if (c.firmware_version.empty() || !c.ready) {
        // Updates off: an image installed some other way is confirmed, or the
        // bootloader would roll it back at the next restart.
        esp_ota_mark_app_valid_cancel_rollback();
        return;
    }
    enabled = true;
    build_number = build_from_version(c.firmware_version);
    built_in_interval_ms = (c.config.ota_check_interval_s ? c.config.ota_check_interval_s : 900) * 1000UL;
    interval_ms = built_in_interval_ms;
    apply_interval(settings::get(keys::kOtaInterval), false);
    boot_at = now_ms();
}

void ota_always() {
    // Runs offline too: a build that never gets online is the one to undo.
    if (!enabled || !health_pending || now_ms() - boot_at < kHealthTimeoutMs) return;
    health_pending = false;
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
}

void ota_online() {
    if (!enabled) return;
    Client &c = client();
    bool wanted;
    {
        Lock lock;
        wanted = c.update_wanted;
        c.update_wanted = false;
    }
    // After a deep-sleep wake, ota_sleeping() checks at the project's
    // interval instead of on every wake.
    const bool woke = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER;
    if (!woke) looped = true;
    if (wanted || (!woke && (!checked_once || static_cast<int32_t>(now_ms() - next_check_at) >= 0))) {
        checked_once = true;
        ota_check_now();
        schedule_next();
    }
}

bool ota_check_now() {
    Client &c = client();
    last_error.clear();
    const esp_app_desc_t *app = esp_app_get_description();
    uint32_t flash_bytes = 0;
    esp_flash_get_size(nullptr, &flash_bytes);
    std::string body = "{";
    if (!c.project_key.empty()) body += "\"project_key\":" + json_string(c.project_key) + ",";
    body += "\"current_version\":" + json_string(c.firmware_version) +
            ",\"current_build_number\":" + std::to_string(build_number) +
            ",\"platform\":\"esp32\",\"architecture\":" +
#if CONFIG_IDF_TARGET_ARCH_RISCV
            json_string("riscv") +
#else
            json_string("xtensa") +
#endif
            ",\"board\":" + json_string(CONFIG_IDF_TARGET) + ",\"hardware_revision\":\"\"" +
            ",\"capabilities\":{\"rollback_supported\":" +
#if CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
            "true" +
#else
            "false" +
#endif
            std::string(",\"flash_bytes\":") + std::to_string(flash_bytes) + ",\"idf_version\":" +
            json_string(app ? app->idf_ver : "") + "}}";
    const HttpResponse response = post("/ota/check", body);
    if (response.status == 200 || response.status == 204) {
        if (!response.check_interval.empty()) {
            apply_interval(response.check_interval, true);
        } else if (interval_ms != built_in_interval_ms) {
            // The project no longer sets one: back to what the firmware says.
            interval_ms = built_in_interval_ms;
            settings::remove(keys::kOtaInterval);
        }
        // An authenticated answer over TLS: this build's network works.
        settle_pending_boot();
        if (time_is_set()) settings::put(keys::kOtaLastCheck, std::to_string(static_cast<uint32_t>(time(nullptr))));
    }
    if (response.status == 204) return true;
    if (response.status != 200) {
        cJSON *doc = cJSON_Parse(response.body.c_str());
        const cJSON *detail = cJSON_GetObjectItemCaseSensitive(doc, "detail");
        last_error = cJSON_IsString(detail) ? detail->valuestring
                     : response.status < 0  ? response.error
                                            : "Update check answered " + std::to_string(response.status);
        cJSON_Delete(doc);
        set_error(last_error);
        return false;
    }
    const bool installed = install(response.body);
    if (!installed && !last_error.empty()) set_error(last_error);
    return installed;
}

bool ota_command(Command &command, bool &ok) {
    if (command.name != "check_update") return false;
    if (!enabled) {
        command.failure = "Updates are off on this device";
        ok = false;
        return true;
    }
    // Answered before checking: an update restarts the device.
    answer_now(command, true);
    ota_check_now();
    ok = true;
    return true;
}

void ota_describe(std::string &commands) {
    auto add = [&](const char *name, const char *description) {
        if (commands.size() > 1) commands += ",";
        commands += std::string("{\"name\":\"") + name + "\",\"kind\":\"builtin\",\"description\":" +
                    json_string(description) + "}";
    };
    if (enabled) add("check_update", "Checks for a firmware update now");
    if (client().config.allow_ca_changes) {
        add("set_ca", "Changes the CA the server (or broker) is verified with; sent from Certificates");
    }
}

void ota_sleeping(bool online) {
    if (!enabled || !online) return;
    const uint32_t now = static_cast<uint32_t>(time(nullptr));
    if (looped) return;  // a normal boot: checked when it came online
    // Checked at the project's interval, counted across sleeps.
    const uint32_t interval = strtoul(settings::get(keys::kOtaInterval, "900").c_str(), nullptr, 10);
    const uint32_t last = strtoul(settings::get(keys::kOtaLastCheck, "0").c_str(), nullptr, 10);
    if (!time_is_set() || last == 0 || now - last >= interval) ota_check_now();
}

bool ca_command(Command &command, bool &ok) {
    if (command.name != "set_ca") return false;
    Client &c = client();
    ok = false;
    if (!c.config.allow_ca_changes) {
        command.failure = "CA changes are off on this device";
        return true;
    }
    cJSON *value = cJSON_Parse(command.value_json.c_str());
    const cJSON *target_item = cJSON_GetObjectItemCaseSensitive(value, "target");
    const std::string target = cJSON_IsString(target_item) ? target_item->valuestring : "";
    cJSON_Delete(value);
    if (target != "server" && target != "mqtt") {
        command.failure = "set_ca needs a target: server or mqtt";
        return true;
    }
    if (target == "server" && starts_with(c.server_url, "http://")) {
        command.failure = "This device talks plain http://: there is no certificate to verify";
        return true;
    }
    if (target == "mqtt" && !mqtt_encrypted()) {
        command.failure = mqtt_configured() ? "MQTT on port 1883 is not encrypted: there is no CA to set"
                                            : "This device does not use MQTT";
        return true;
    }
    // The certificate comes signed from the server, whatever the command
    // said: only NextIoT can change what this device trusts.
    const HttpResponse response = post("/device-ca?command=" + command.id, "");
    if (response.status != 200) {
        command.failure = "Could not fetch the CA: " + error();
        return true;
    }
    cJSON *signed_ca = cJSON_Parse(response.body.c_str());
    auto field = [&](const cJSON *doc, const char *name) {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(doc, name);
        return std::string(cJSON_IsString(item) && item->valuestring ? item->valuestring : "");
    };
    const std::string payload = field(signed_ca, "payload");
    const bool valid = cJSON_IsObject(signed_ca) &&
                       verify_signed(payload, field(signed_ca, "signature"), field(signed_ca, "key_id"),
                                     field(signed_ca, "public_key"), nullptr);
    cJSON_Delete(signed_ca);
    if (!valid) {
        command.failure = "The CA is not signed with this device's update key";
        return true;
    }
    std::vector<uint8_t> raw;
    cJSON *ca = decode_base64(payload, raw) ? cJSON_ParseWithLength(reinterpret_cast<const char *>(raw.data()), raw.size())
                                            : nullptr;
    const bool meant = cJSON_IsObject(ca) && field(ca, "type") == "nextiot.ca" && field(ca, "device_id") == c.device_id &&
                       field(ca, "command") == command.id && field(ca, "target") == target;
    const std::string pem = normalize_pem(field(ca, "pem"));
    cJSON_Delete(ca);
    if (!meant) {
        command.failure = "The CA was meant for another device or command";
        return true;
    }
    if (target == "server") {
        // Tried before it is kept: a wrong CA would cut the device off.
        std::string previous;
        {
            Lock lock;
            previous = c.ca_pem;
        }
        use_ca(pem);
        if (post("/device-time", "").status <= 0) {
            use_ca(previous);
            command.failure = "The server could not be verified with the new CA; the old one is kept";
            return true;
        }
        if (pem.empty()) settings::remove(keys::kCa);
        else settings::put(keys::kCa, pem);
        settings::put(keys::kCaRemote, "1");
    } else if (!mqtt_try_ca(pem)) {
        command.failure = "The broker could not be verified with the new CA; the old one is kept";
        return true;
    }
    log_line(NEXTIOT_LOG_INFO, "CA for the " + target + (pem.empty() ? " removed: the certificate bundle is used" : " changed"));
    ok = true;
    return true;
}

}  // namespace nextiot


extern "C" esp_err_t nextiot_check_update(void) {
    using namespace nextiot;
    if (!ota_enabled()) return ESP_ERR_INVALID_STATE;
    {
        Lock lock;
        client().update_wanted = true;
    }
    wake();
    return ESP_OK;
}
