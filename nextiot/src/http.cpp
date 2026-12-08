// HTTP(S) requests to NextIoT with esp_http_client.

#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "nextiot_internal.h"

namespace nextiot {

namespace {

const int kTimeoutMs = 15000;
const size_t kMostResponseBytes = 32 * 1024;

esp_err_t on_event(esp_http_client_event_t *event) {
    auto *response = static_cast<HttpResponse *>(event->user_data);
    if (event->event_id == HTTP_EVENT_ON_HEADER && response && event->header_key && event->header_value) {
        if (strcasecmp(event->header_key, "Date") == 0) response->date = event->header_value;
        if (strcasecmp(event->header_key, "X-NextIoT-Check-Interval") == 0) {
            response->check_interval = event->header_value;
        }
    }
    return ESP_OK;
}

}  // namespace


void tls_config(esp_http_client_config_t &config, const std::string &url, const char *ca_pem) {
    if (!starts_with(url, "https://")) return;
    if (ca_pem && ca_pem[0]) {
        config.cert_pem = ca_pem;
    } else {
        // Public CAs (menuconfig > mbedTLS > Certificate Bundle).
        config.crt_bundle_attach = esp_crt_bundle_attach;
    }
}


HttpResponse http(const HttpRequest &request) {
    HttpResponse response;
    esp_http_client_config_t config = {};
    config.url = request.url.c_str();
    config.timeout_ms = kTimeoutMs;
    config.event_handler = on_event;
    config.user_data = &response;
    config.method = request.body.empty() ? HTTP_METHOD_GET : HTTP_METHOD_POST;
    config.buffer_size = 2048;
    config.buffer_size_tx = 2048;
    config.keep_alive_enable = false;
    tls_config(config, request.url, request.ca_pem);

    esp_http_client_handle_t handle = esp_http_client_init(&config);
    if (!handle) {
        response.error = "Could not start an HTTP request (memory?)";
        return response;
    }
    if (!request.body.empty()) esp_http_client_set_header(handle, "Content-Type", "application/json");
    Client &c = client();
    if (request.device_headers) {
        esp_http_client_set_header(handle, "X-NextIoT-Device-Id", c.device_id.c_str());
        esp_http_client_set_header(handle, "X-NextIoT-Device-Secret", c.device_secret.c_str());
    }
    std::string authorization;
    if (!request.bearer.empty()) {
        authorization = "Bearer " + request.bearer;
        esp_http_client_set_header(handle, "Authorization", authorization.c_str());
    }

    esp_err_t err = esp_http_client_open(handle, static_cast<int>(request.body.size()));
    if (err == ESP_OK && !request.body.empty()) {
        const int written = esp_http_client_write(handle, request.body.data(), static_cast<int>(request.body.size()));
        if (written != static_cast<int>(request.body.size())) err = ESP_FAIL;
    }
    if (err == ESP_OK && esp_http_client_fetch_headers(handle) < 0) err = ESP_FAIL;
    if (err != ESP_OK) {
        response.status = -1;
        response.error = std::string("Could not reach the server (") + esp_err_to_name(err) + ")";
        esp_http_client_close(handle);
        esp_http_client_cleanup(handle);
        return response;
    }
    response.status = esp_http_client_get_status_code(handle);
    char buffer[512];
    while (true) {
        const int count = esp_http_client_read(handle, buffer, sizeof(buffer));
        if (count <= 0) break;
        if (response.body.size() + count > kMostResponseBytes) {
            response.error = "The server's answer is too long";
            break;
        }
        response.body.append(buffer, count);
    }
    esp_http_client_close(handle);
    esp_http_client_cleanup(handle);
    return response;
}

}  // namespace nextiot
