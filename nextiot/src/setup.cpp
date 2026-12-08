// Optional: joining Wi-Fi, the phone setup page and the setup console.

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nextiot_internal.h"

namespace nextiot {

namespace {

const char *const TAG = "nextiot";
const uint32_t kWifiRetryMs = 30000;
const uint32_t kWifiSlowRetryMs = 60000;  // while the setup page is open
const uint32_t kWifiGiveUpMs = 60000;     // then the setup page opens

// What "reset" forgets: the connection, and where the CAs came from.
const char *const kConnectionKeys[] = {keys::kServer,  keys::kDeviceId,     keys::kSecret,
                                       keys::kCa,      keys::kCaRemote,     keys::kMqttCa,
                                       keys::kMqttCaRemote, keys::kWifiSsid, keys::kWifiPassword};

bool managed = false;
std::string ssid, password;
esp_netif_t *sta = nullptr, *ap = nullptr;
volatile bool sta_connected = false;
uint32_t down_since = 0, last_attempt = 0;
bool portal_enabled = false, portal_open = false;
uint32_t portal_tried_at = 0;
std::string portal_name = "NextIoT-Setup", portal_password;
httpd_handle_t web = nullptr;
volatile bool dns_running = false;
TaskHandle_t dns_task = nullptr;
bool restart_requested = false;

void on_wifi_event(void *, esp_event_base_t base, int32_t id, void *) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        sta_connected = false;
        if (!down_since) down_since = stamp(now_ms());
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        sta_connected = true;
        down_since = 0;
    }
}

void connect() {
    last_attempt = now_ms();
    wifi_config_t config = {};
    strlcpy(reinterpret_cast<char *>(config.sta.ssid), ssid.c_str(), sizeof(config.sta.ssid));
    strlcpy(reinterpret_cast<char *>(config.sta.password), password.c_str(), sizeof(config.sta.password));
    // An open network needs no minimum security.
    config.sta.threshold.authmode = password.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    esp_wifi_disconnect();
    esp_wifi_set_config(WIFI_IF_STA, &config);
    esp_wifi_connect();
}

std::string escape_html(const std::string &text) {
    std::string out;
    for (char c : text) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out += c;
        }
    }
    return out;
}

// A form field of an application/x-www-form-urlencoded body.
std::string form_value(const std::string &body, const char *name) {
    const std::string wanted = std::string(name) + "=";
    size_t start = 0;
    while (start < body.size()) {
        size_t end = body.find('&', start);
        if (end == std::string::npos) end = body.size();
        if (body.compare(start, wanted.size(), wanted) == 0) {
            std::string value;
            for (size_t i = start + wanted.size(); i < end; ++i) {
                if (body[i] == '+') {
                    value += ' ';
                } else if (body[i] == '%' && i + 2 < end) {
                    value += static_cast<char>(strtol(body.substr(i + 1, 2).c_str(), nullptr, 16));
                    i += 2;
                } else {
                    value += body[i];
                }
            }
            return value;
        }
        start = end + 1;
    }
    return "";
}

bool form_has(const std::string &body, const char *name) {
    const std::string wanted = std::string(name) + "=";
    return body.compare(0, wanted.size(), wanted) == 0 || body.find("&" + wanted) != std::string::npos;
}

esp_err_t page(httpd_req_t *request) {
    Client &c = client();
    std::string html =
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'><title>NextIoT setup</title><style>"
        "body{font-family:system-ui,sans-serif;max-width:480px;margin:0 auto;padding:16px;color:#1f2937}"
        "h1{font-size:20px}label{display:block;margin:14px 0 4px;font-size:14px;font-weight:600}"
        "input,textarea{width:100%;box-sizing:border-box;padding:10px;font-size:16px;border:1px solid #cbd5e1;border-radius:8px}"
        "textarea{height:120px;font-family:monospace;font-size:12px}small{color:#64748b}"
        "button{margin-top:20px;width:100%;padding:12px;font-size:16px;border:0;border-radius:8px;background:#2563eb;color:#fff}"
        "</style></head><body><h1>NextIoT setup</h1><p><small>Device ";
    html += escape_html(c.device_id.empty() ? "(not set)" : c.device_id);
    html += ". Leave a field empty to keep what the device has.</small></p>";
    const std::string problem = error();
    if (!c.ready && !problem.empty()) html += "<p><small>Problem: " + escape_html(problem) + "</small></p>";
    html += "<form method='post' action='/save'><label>Wi-Fi name</label><input name='wifi_ssid' value='" +
            escape_html(ssid) +
            "'><label>Wi-Fi password</label><input name='wifi_password' type='password' autocomplete='off'>"
            "<label><input type='checkbox' name='wifi_open' value='1' style='width:auto'> Open network (no password)</label>"
            "<label>NextIoT server</label><input name='server_url' placeholder='https://iot.example.org/api/v1' value='" +
            escape_html(c.server_url) + "'><label>Device ID</label><input name='device_id' value='" +
            escape_html(c.device_id) +
            "'><label>Device secret</label><input name='device_secret' type='password' autocomplete='off'>"
            "<label>CA certificate <small>(optional)</small></label>"
            "<textarea name='ca_pem' placeholder='-----BEGIN CERTIFICATE-----'></textarea>"
            "<button type='submit'>Save and restart</button></form></body></html>";
    httpd_resp_set_type(request, "text/html");
    return httpd_resp_send(request, html.data(), static_cast<ssize_t>(html.size()));
}

esp_err_t save(httpd_req_t *request) {
    if (request->content_len > 8192) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Too long");
    std::string body(request->content_len, '\0');
    size_t got = 0;
    while (got < body.size()) {
        const int count = httpd_req_recv(request, &body[got], body.size() - got);
        if (count <= 0) return ESP_FAIL;
        got += count;
    }
    const std::string server = trimmed(form_value(body, keys::kServer));
    if (!server.empty() && !starts_with(server, "https://") && !starts_with(server, "http://")) {
        const char *answer = "<!doctype html><meta name='viewport' content='width=device-width'>"
                             "<p style='font-family:system-ui;padding:16px'>The server must start with https:// or "
                             "http://. <a href='/'>Back</a></p>";
        httpd_resp_set_status(request, "400 Bad Request");
        httpd_resp_set_type(request, "text/html");
        return httpd_resp_sendstr(request, answer);
    }
    for (const char *key : {keys::kServer, keys::kDeviceId, keys::kSecret, keys::kCa}) {
        const std::string value = trimmed(form_value(body, key));
        if (!value.empty()) settings::put(key, value);
    }
    const std::string new_ssid = trimmed(form_value(body, keys::kWifiSsid));
    if (!new_ssid.empty()) {
        // An empty password keeps the saved one only for the same network and
        // only while "open network" is not ticked.
        const WifiChoice choice =
            choose_wifi(new_ssid, trimmed(form_value(body, keys::kWifiPassword)), settings::get(keys::kWifiSsid),
                        settings::get(keys::kWifiPassword), !form_has(body, "wifi_open"));
        settings::put(keys::kWifiSsid, new_ssid);
        if (choice.password.empty()) settings::remove(keys::kWifiPassword);
        else settings::put(keys::kWifiPassword, choice.password);
    }
    httpd_resp_set_type(request, "text/html");
    httpd_resp_sendstr(request, "<!doctype html><meta name='viewport' content='width=device-width'>"
                                "<p style='font-family:system-ui;padding:16px'>Saved. The device restarts and joins "
                                "your Wi-Fi.</p>");
    restart_requested = true;
    return ESP_OK;
}

esp_err_t elsewhere(httpd_req_t *request, httpd_err_code_t) {
    // Every address leads to the form, so a phone shows it by itself.
    httpd_resp_set_status(request, "302 Found");
    httpd_resp_set_hdr(request, "Location", "http://192.168.4.1/");
    httpd_resp_send(request, nullptr, 0);
    return ESP_OK;
}

// Answers every name with the device's address (the "captive portal").
void dns_main(void *) {
    const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(53);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    timeval timeout = {1, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    if (sock < 0 || bind(sock, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
        if (sock >= 0) close(sock);
        dns_task = nullptr;
        vTaskDelete(nullptr);
        return;
    }
    uint8_t packet[512];
    while (dns_running) {
        sockaddr_in from = {};
        socklen_t from_length = sizeof(from);
        const int length = recvfrom(sock, packet, sizeof(packet) - 16, 0, reinterpret_cast<sockaddr *>(&from), &from_length);
        if (length < 12 || (packet[2] & 0x80)) continue;  // not a query
        // The question ends at its zero label, then type and class.
        int end = 12;
        while (end < length && packet[end]) end += packet[end] + 1;
        end += 5;
        if (end > length) continue;
        packet[2] = 0x81;  // a response, recursion desired
        packet[3] = 0x80;  // recursion available, no error
        packet[6] = 0;
        packet[7] = 1;  // one answer
        packet[8] = packet[9] = packet[10] = packet[11] = 0;
        const uint8_t answer[] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1};
        memcpy(packet + end, answer, sizeof(answer));
        sendto(sock, packet, end + sizeof(answer), 0, reinterpret_cast<sockaddr *>(&from), from_length);
    }
    close(sock);
    dns_task = nullptr;
    vTaskDelete(nullptr);
}

void open_portal() {
    if (portal_open) return;
    portal_tried_at = stamp(now_ms());
    if (!ap) ap = esp_netif_create_default_wifi_ap();
    wifi_config_t config = {};
    strlcpy(reinterpret_cast<char *>(config.ap.ssid), portal_name.c_str(), sizeof(config.ap.ssid));
    config.ap.ssid_len = static_cast<uint8_t>(strlen(reinterpret_cast<char *>(config.ap.ssid)));
    strlcpy(reinterpret_cast<char *>(config.ap.password), portal_password.c_str(), sizeof(config.ap.password));
    config.ap.authmode = portal_password.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    config.ap.max_connection = 4;
    config.ap.channel = 0;
    // Say so when the radio will not start it, rather than claim a network
    // nobody can see.
    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK || esp_wifi_set_config(WIFI_IF_AP, &config) != ESP_OK) {
        esp_wifi_set_mode(WIFI_MODE_STA);
        set_error("Could not open the setup network \"" + portal_name + "\"");
        return;
    }
    httpd_config_t web_config = HTTPD_DEFAULT_CONFIG();
    web_config.lru_purge_enable = true;
    if (httpd_start(&web, &web_config) == ESP_OK) {
        httpd_uri_t root = {};
        root.uri = "/";
        root.method = HTTP_GET;
        root.handler = page;
        httpd_register_uri_handler(web, &root);
        httpd_uri_t store = {};
        store.uri = "/save";
        store.method = HTTP_POST;
        store.handler = save;
        httpd_register_uri_handler(web, &store);
        httpd_register_err_handler(web, HTTPD_404_NOT_FOUND, elsewhere);
    }
    dns_running = true;
    xTaskCreate(dns_main, "nextiot_dns", 3072, nullptr, 4, &dns_task);
    portal_open = true;
    const std::string message = "Setup: join the Wi-Fi \"" + portal_name + "\" from a phone";
    set_error(message);
    ESP_LOGI(TAG, "%s (http://192.168.4.1)", message.c_str());
}

void close_portal() {
    if (web) httpd_stop(web);
    web = nullptr;
    dns_running = false;
    esp_wifi_set_mode(WIFI_MODE_STA);
    portal_open = false;
    set_error("");
}

std::vector<std::string> words(const std::string &line) {
    // "double quotes" keep spaces together, for names such as "Office 2".
    std::vector<std::string> out;
    std::string word;
    bool quoted = false, started = false;
    for (char c : line) {
        if (c == '"') {
            quoted = !quoted;
            started = true;
        } else if ((c == ' ' || c == '\t') && !quoted) {
            if (started) out.push_back(word);
            word.clear();
            started = false;
        } else {
            word += c;
            started = true;
        }
    }
    if (started) out.push_back(word);
    return out;
}

bool ca_open = false;
std::string ca_text;

void run_console_line(const std::string &line) {
    if (ca_open) {
        ca_text += line + "\n";
        if (line.find("-----END CERTIFICATE-----") != std::string::npos) {
            ca_open = false;
            settings::put(keys::kCa, normalize_pem(ca_text));
            printf("NextIoT: CA saved. Type 'nextiot restart' to use it.\n");
        }
        return;
    }
    const std::vector<std::string> args = words(line);
    if (args.empty() || args[0] != "nextiot") return;
    const std::string command = args.size() > 1 ? args[1] : "help";
    bool saved = false;
    Client &c = client();
    if (command == "show") {
        nextiot_status_t status;
        nextiot_get_status(&status);
        printf("NextIoT settings on this device:\n");
        printf("  server   %s\n", settings::get(keys::kServer, "(not set)").c_str());
        printf("  device   %s\n", settings::get(keys::kDeviceId, "(not set)").c_str());
        printf("  secret   %s\n", settings::has(keys::kSecret) ? "(set)" : "(not set)");
        printf("  CA       %s\n", starts_with(c.server_url, "http://") ? "(not used: plain http)"
                                  : c.ca_pem.empty()                     ? "(none: the certificate bundle)"
                                                                         : "(set)");
        printf("  Wi-Fi    %s\n", settings::get(keys::kWifiSsid, "(not set)").c_str());
        printf("  online   %s\n", status.network_up ? "yes" : "no");
        printf("  selected %s\n", mqtt_configured() ? "MQTT" : "HTTP(S)");
        printf("  last sent %s\n", status.transport[0] ? status.transport : "not confirmed yet");
        printf("  outbox   %u\n", static_cast<unsigned>(status.queued));
        printf("  dropped  %lu\n", static_cast<unsigned long>(status.dropped));
        printf("  time     %s\n", status.time_set ? timestamp(0).c_str() : "(not set yet)");
        if (status.last_error[0]) printf("  problem  %s\n", status.last_error);
    } else if (command == "wifi" && args.size() >= 3) {
        settings::put(keys::kWifiSsid, args[2]);
        if (args.size() > 3 && !args[3].empty()) settings::put(keys::kWifiPassword, args[3]);
        else settings::remove(keys::kWifiPassword);  // an open network
        saved = true;
    } else if (command == "server" && args.size() == 3) {
        if (!starts_with(args[2], "https://") && !starts_with(args[2], "http://")) {
            printf("NextIoT: the server must start with https:// or http:// (e.g. https://iot.example.org/api/v1)\n");
        } else {
            settings::put(keys::kServer, args[2]);
            saved = true;
        }
    } else if (command == "device" && args.size() == 4) {
        settings::put(keys::kDeviceId, args[2]);
        settings::put(keys::kSecret, args[3]);
        saved = true;
    } else if (command == "ca" && args.size() == 3 && args[2] == "clear") {
        settings::remove(keys::kCa);
        saved = true;
    } else if (command == "ca" && args.size() == 2) {
        ca_open = true;
        ca_text.clear();
        printf("NextIoT: paste the CA certificate (PEM) now; it is saved at -----END CERTIFICATE-----.\n");
    } else if (command == "reset") {
        nextiot_forget_settings();
        printf("NextIoT: connection settings removed. Type 'nextiot restart'.\n");
    } else if (command == "restart") {
        printf("NextIoT: restarting.\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    } else {
        printf("NextIoT setup commands:\n"
               "  nextiot show                      what this device has\n"
               "  nextiot wifi \"<name>\" \"<password>\"  Wi-Fi network (no password = open network)\n"
               "  nextiot server <url>              e.g. https://iot.example.org/api/v1\n"
               "  nextiot device <id> <secret>      from Devices > the device > Credentials\n"
               "  nextiot ca                        then paste the CA certificate\n"
               "  nextiot ca clear                  use the certificate bundle again\n"
               "  nextiot reset                     forget all of the above\n"
               "  nextiot restart                   restart and use the new settings\n");
    }
    if (saved) printf("NextIoT: saved. Type 'nextiot restart' to use it.\n");
}

void console_main(void *) {
    std::string line;
    while (true) {
        const int c = getchar();
        if (c == EOF) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (c == '\r') continue;
        if (c == '\n') {
            run_console_line(trimmed(line));
            line.clear();
        } else if (line.size() < 600) {
            line += static_cast<char>(c);
        }
    }
}

}  // namespace


bool wifi_managed() { return managed; }
bool setup_portal_open() { return portal_open; }

void setup_always() {
    if (restart_requested) {
        vTaskDelay(pdMS_TO_TICKS(500));  // let the page reach the phone
        esp_restart();
    }
    if (!managed) return;
    const bool up = sta_connected;
    const uint32_t retry_ms = portal_open ? kWifiSlowRetryMs : kWifiRetryMs;
    if (!up && !ssid.empty() && now_ms() - last_attempt >= retry_ms) connect();
    if (!portal_enabled) return;
    Client &c = client();
    const bool wifi_given_up = !up && down_since && now_ms() - down_since > kWifiGiveUpMs;
    if (!portal_open && (!c.ready || ssid.empty() || wifi_given_up) &&
        (portal_tried_at == 0 || now_ms() - portal_tried_at >= kWifiGiveUpMs)) {
        open_portal();
    }
    // Wi-Fi came back and the device is set up: close the network again.
    if (portal_open && c.ready && up) close_portal();
}

}  // namespace nextiot


using namespace nextiot;

extern "C" esp_err_t nextiot_wifi_start(const char *wanted_ssid, const char *wanted_password) {
    const esp_err_t prepared = prepare_system();
    if (prepared != ESP_OK) return prepared;
    // Not "provision" per value: a network named here brings its own password.
    const WifiChoice choice = choose_wifi(wanted_ssid ? wanted_ssid : "", wanted_password ? wanted_password : "",
                                          settings::get(keys::kWifiSsid), settings::get(keys::kWifiPassword), false);
    if (choice.ssid != settings::get(keys::kWifiSsid)) settings::put(keys::kWifiSsid, choice.ssid);
    if (choice.password.empty()) settings::remove(keys::kWifiPassword);
    else settings::put(keys::kWifiPassword, choice.password);
    ssid = choice.ssid;
    password = choice.password;
    if (managed) {
        connect();
        return ESP_OK;
    }
    if (!sta) sta = esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&init);
    if (err != ESP_OK) return err;
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_wifi_event, nullptr);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, nullptr);
    esp_wifi_set_storage(WIFI_STORAGE_RAM);  // the library saves the network itself
    esp_wifi_set_mode(WIFI_MODE_STA);
    err = esp_wifi_start();
    if (err != ESP_OK) return err;
    managed = true;
    down_since = stamp(now_ms());
    if (!ssid.empty()) connect();
    return ESP_OK;
}

extern "C" esp_err_t nextiot_setup_portal(const char *ap_name, const char *ap_password) {
    portal_enabled = true;
    portal_name = ap_name && ap_name[0] ? ap_name : "NextIoT-Setup";
    // A WPA2 password needs 8 characters; a shorter one would stop the
    // network from starting, so it is left open instead.
    portal_password = ap_password && strlen(ap_password) >= 8 ? ap_password : "";
    if (!managed) ESP_LOGW(TAG, "The setup page needs nextiot_wifi_start()");
    return managed ? ESP_OK : ESP_ERR_INVALID_STATE;
}

extern "C" esp_err_t nextiot_setup_console(void) {
    static bool started = false;
    if (started) return ESP_OK;
    started = xTaskCreate(console_main, "nextiot_console", 4096, nullptr, 3, nullptr) == pdPASS;
    return started ? ESP_OK : ESP_ERR_NO_MEM;
}

extern "C" esp_err_t nextiot_forget_settings(void) {
    bool all = true;
    for (const char *key : kConnectionKeys) all = settings::remove(key) && all;
    return all ? ESP_OK : ESP_FAIL;
}
