// What the device remembers, in NVS namespace "nextiot".

#include "nvs.h"
#include "nextiot_internal.h"

namespace nextiot {
namespace settings {

namespace {
const char *const kNamespace = "nextiot";
}  // namespace


std::string get(const char *key, const std::string &fallback) {
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READONLY, &handle) != ESP_OK) return fallback;
    size_t length = 0;
    std::string value = fallback;
    if (nvs_get_str(handle, key, nullptr, &length) == ESP_OK && length > 0) {
        std::string text(length, '\0');
        if (nvs_get_str(handle, key, &text[0], &length) == ESP_OK) {
            text.resize(length ? length - 1 : 0);  // without the terminating 0
            value = text;
        }
    }
    nvs_close(handle);
    return value;
}


bool put(const char *key, const std::string &value) {
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READWRITE, &handle) != ESP_OK) return false;
    // Rewriting the same value would only wear the flash.
    size_t length = 0;
    bool same = false;
    if (nvs_get_str(handle, key, nullptr, &length) == ESP_OK && length == value.size() + 1) {
        std::string text(length, '\0');
        same = nvs_get_str(handle, key, &text[0], &length) == ESP_OK && text.compare(0, value.size(), value) == 0;
    }
    const bool saved = same || (nvs_set_str(handle, key, value.c_str()) == ESP_OK && nvs_commit(handle) == ESP_OK);
    nvs_close(handle);
    return saved;
}


bool remove(const char *key) {
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READWRITE, &handle) != ESP_OK) return true;  // nothing saved yet
    const esp_err_t err = nvs_erase_key(handle, key);
    const bool removed = err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && nvs_commit(handle) == ESP_OK);
    nvs_close(handle);
    return removed;
}


bool has(const char *key) {
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READONLY, &handle) != ESP_OK) return false;
    nvs_type_t type;
    const bool found = nvs_find_key(handle, key, &type) == ESP_OK;
    nvs_close(handle);
    return found;
}


bool get_blob(const char *key, std::string &value) {
    value.clear();
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READONLY, &handle) != ESP_OK) return false;
    size_t length = 0;
    bool found = nvs_get_blob(handle, key, nullptr, &length) == ESP_OK;
    if (found && length) {
        value.resize(length);
        found = nvs_get_blob(handle, key, &value[0], &length) == ESP_OK;
        if (!found) value.clear();
    }
    nvs_close(handle);
    return found;
}


esp_err_t put_blob(const char *key, const std::string &value) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    // NVS replaces a blob only once the new one is written, so a reset never
    // leaves half of it. That needs room for two copies; without it the
    // stored one goes first (a reset just then loses it).
    err = nvs_set_blob(handle, key, value.data(), value.size());
    if (err == ESP_ERR_NVS_NOT_ENOUGH_SPACE && nvs_erase_key(handle, key) == ESP_OK) {
        err = nvs_set_blob(handle, key, value.data(), value.size());
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}


std::string provision(const char *key, const char *given) {
    if (!given || !given[0]) return get(key);
    put(key, given);
    return given;
}

}  // namespace settings
}  // namespace nextiot
