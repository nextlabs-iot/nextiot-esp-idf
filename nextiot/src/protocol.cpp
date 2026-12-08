// Transport-independent rules, the same as the Arduino library's
// NextIoTProtocol.h; test_app checks them on the device.

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "NextIoTEd25519.h"
#include "cJSON.h"
#include "esp_timer.h"
#include "mbedtls/sha256.h"
#include "nextiot_internal.h"

namespace nextiot {

namespace {

// Days since 1970-01-01 for a civil date (proleptic Gregorian).
long days_from_civil(int year, unsigned month, unsigned day) {
    year -= month <= 2;
    const long era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);
    const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<long>(doe) - 719468;
}

bool json_uint(const cJSON *item, uint32_t &out) {
    if (!cJSON_IsNumber(item) || item->valuedouble < 0 || item->valuedouble > 4294967295.0) return false;
    out = static_cast<uint32_t>(item->valuedouble);
    return static_cast<double>(out) == item->valuedouble;
}

uint32_t json_uint_or_zero(const cJSON *item) {
    uint32_t value = 0;
    return json_uint(item, value) ? value : 0;
}

bool json_equals(const cJSON *item, const std::string &text) {
    return cJSON_IsString(item) && item->valuestring && text == item->valuestring;
}

}  // namespace


Receipt read_receipt(const char *json, size_t length, const std::string &batch_id) {
    if (!json || !length || batch_id.empty()) return Receipt::None;
    cJSON *doc = cJSON_ParseWithLength(json, length);
    Receipt verdict = Receipt::None;
    if (cJSON_IsObject(doc) && json_equals(cJSON_GetObjectItemCaseSensitive(doc, "external_batch_id"), batch_id)) {
        const cJSON *status = cJSON_GetObjectItemCaseSensitive(doc, "ingestion_status");
        if (cJSON_IsString(status) && status->valuestring && status->valuestring[0]) {
            const std::string value = status->valuestring;
            // A heartbeat alone, or a batch sent again, is stored with no new
            // reading: still delivered.
            verdict = value == "accepted" || value == "accepted_with_warnings" ? Receipt::Delivered : Receipt::Refused;
        }
    }
    cJSON_Delete(doc);
    return verdict;
}


bool read_signed_artifact(const std::string &payload_base64, uint32_t release_id, uint32_t build_number,
                          uint32_t artifact_id, const std::string &project_key, std::string &sha256,
                          uint32_t &size_bytes) {
    // `payload_base64` must already have passed the signature check.
    sha256.clear();
    size_bytes = 0;
    std::vector<uint8_t> manifest;
    if (!release_id || !build_number || !artifact_id || !decode_base64(payload_base64, manifest)) return false;
    cJSON *doc = cJSON_ParseWithLength(reinterpret_cast<const char *>(manifest.data()), manifest.size());
    bool found = false;
    const cJSON *release = cJSON_GetObjectItemCaseSensitive(doc, "release");
    const cJSON *project = cJSON_GetObjectItemCaseSensitive(doc, "project");
    if (cJSON_IsObject(doc) && json_uint_or_zero(cJSON_GetObjectItemCaseSensitive(doc, "schema_version")) == 1 &&
        json_uint_or_zero(cJSON_GetObjectItemCaseSensitive(release, "id")) == release_id &&
        json_uint_or_zero(cJSON_GetObjectItemCaseSensitive(release, "build_number")) == build_number &&
        (project_key.empty() || json_equals(cJSON_GetObjectItemCaseSensitive(project, "key"), project_key))) {
        const cJSON *artifact = nullptr;
        cJSON_ArrayForEach(artifact, cJSON_GetObjectItemCaseSensitive(doc, "artifacts")) {
            if (json_uint_or_zero(cJSON_GetObjectItemCaseSensitive(artifact, "id")) != artifact_id) continue;
            const cJSON *hash = cJSON_GetObjectItemCaseSensitive(artifact, "sha256");
            const uint32_t size = json_uint_or_zero(cJSON_GetObjectItemCaseSensitive(artifact, "size_bytes"));
            bool hex = cJSON_IsString(hash) && hash->valuestring && strlen(hash->valuestring) == 64;
            for (size_t i = 0; hex && i < 64; ++i) hex = isxdigit(static_cast<unsigned char>(hash->valuestring[i]));
            if (json_equals(cJSON_GetObjectItemCaseSensitive(artifact, "type"), "application") && size && hex) {
                sha256 = hash->valuestring;
                size_bytes = size;
                found = true;
            }
            break;
        }
    }
    cJSON_Delete(doc);
    return found;
}


time_t parse_http_date(const char *value) {
    // "Sat, 17 Oct 2026 10:04:05 GMT" (RFC 9110)
    if (!value) return 0;
    char month_name[4] = {0};
    int day, year, hour, minute, second;
    if (sscanf(value, "%*3s, %d %3s %d %d:%d:%d GMT", &day, month_name, &year, &hour, &minute, &second) != 6) return 0;
    static const char *const kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    for (unsigned month = 1; month <= 12; ++month) {
        if (strcmp(month_name, kMonths[month - 1]) != 0) continue;
        if (year < 2020 || day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
            second < 0 || second > 60)
            return 0;
        return static_cast<time_t>(days_from_civil(year, month, day)) * 86400 + hour * 3600 + minute * 60 + second;
    }
    return 0;
}


std::string posix_zone(const std::string &given) {
    // "UTC+4", "GMT-03:30", "+04:00" -> "<+04>-4", "<-0330>3:30". POSIX counts
    // the other way round; any other text is a POSIX TZ string already.
    const std::string zone = trimmed(given);
    if (zone.empty()) return "UTC0";
    std::string offset = zone;
    std::string upper = zone;
    for (char &c : upper) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    if (starts_with(upper, "UTC") || starts_with(upper, "GMT")) offset = trimmed(zone.substr(3));
    if (offset.empty()) return "UTC0";
    const char sign = offset[0];
    if (sign != '+' && sign != '-') return zone;
    std::string digits;
    for (size_t i = 1; i < offset.size(); ++i) {
        if (offset[i] == ':') continue;
        if (!isdigit(static_cast<unsigned char>(offset[i]))) return zone;
        digits += offset[i];
    }
    if (digits.empty() || digits.size() > 4) return zone;
    int hours = 0, minutes = 0;
    if (digits.size() <= 2) {
        hours = atoi(digits.c_str());
    } else {
        hours = atoi(digits.substr(0, digits.size() - 2).c_str());
        minutes = atoi(digits.substr(digits.size() - 2).c_str());
    }
    if (hours > 14 || minutes > 59) return zone;
    char text[64];
    if (minutes) {
        snprintf(text, sizeof(text), "<%c%02d%02d>%s%d:%02d", sign, hours, minutes, sign == '+' ? "-" : "", hours,
                 minutes);
    } else {
        snprintf(text, sizeof(text), "<%c%02d>%s%d", sign, hours, sign == '+' ? "-" : "", hours);
    }
    return text;
}


uint32_t stamp(uint32_t now) { return now ? now : 0xFFFFFFFFu; }

uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }


bool decode_base64(const std::string &text, std::vector<uint8_t> &out) {
    out.clear();
    const size_t length = text.size();
    if (!length || length % 4) return false;
    uint32_t buffer = 0;
    int bits = 0;
    size_t padding = 0;
    for (size_t i = 0; i < length; ++i) {
        const char c = text[i];
        if (c == '=') {
            ++padding;
            if (padding > 2 || i < length - 2) return false;
            continue;
        }
        if (padding) return false;
        int value;
        if (c >= 'A' && c <= 'Z') value = c - 'A';
        else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
        else if (c >= '0' && c <= '9') value = c - '0' + 52;
        else if (c == '+') value = 62;
        else if (c == '/') value = 63;
        else return false;
        buffer = (buffer << 6) | static_cast<uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((buffer >> bits) & 0xFF));
        }
    }
    return bits == static_cast<int>(padding * 2) && (!bits || !(buffer & ((1U << bits) - 1)));
}


std::string sha256_hex(const uint8_t *data, size_t length) {
    uint8_t digest[32];
    mbedtls_sha256(data, length, digest, 0);
    static const char *const kDigits = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (uint8_t byte : digest) {
        hex += kDigits[byte >> 4];
        hex += kDigits[byte & 0x0F];
    }
    return hex;
}

std::string sha256_hex(const std::string &text) {
    return sha256_hex(reinterpret_cast<const uint8_t *>(text.data()), text.size());
}


std::string normalize_pem(const std::string &pem) {
    // Lines trimmed, blank lines dropped, joined by "\n" with none at the
    // end: the same text NextIoT hashes (certificates.normalize_pem).
    std::string out;
    size_t start = 0;
    while (start <= pem.size()) {
        size_t end = pem.find('\n', start);
        if (end == std::string::npos) end = pem.size();
        const std::string line = trimmed(pem.substr(start, end - start));
        if (!line.empty()) {
            if (!out.empty()) out += '\n';
            out += line;
        }
        start = end + 1;
    }
    return out;
}


uint32_t build_from_version(const std::string &version) {
    uint32_t parts[3] = {0, 0, 0};
    int part = 0;
    for (char c : version) {
        if (part >= 3) break;
        if (c >= '0' && c <= '9') parts[part] = parts[part] * 10 + static_cast<uint32_t>(c - '0');
        else if (c == '.') ++part;
        else break;  // pre-release or build suffix
    }
    return parts[0] * 10000UL + parts[1] * 100UL + parts[2];
}


bool verify_ed25519(const std::string &public_key_base64, const std::string &payload_base64,
                    const std::string &signature_base64) {
    std::vector<uint8_t> key, signature, payload;
    if (!decode_base64(public_key_base64, key) || key.size() != 32) return false;
    if (!decode_base64(signature_base64, signature) || signature.size() != 64) return false;
    if (!decode_base64(payload_base64, payload) || payload.empty()) return false;
    return nextiotEd25519Verify(signature.data(), key.data(), payload.data(), payload.size());
}


bool refused_for_good(int status) {
    return status >= 400 && status < 500 && status != 401 && status != 408 && status != 429;
}

size_t log_length(const std::string &text) {
    const size_t max_bytes = 1000;
    if (text.size() <= max_bytes) return text.size();
    size_t cut = max_bytes;
    while (cut > 0 && (static_cast<uint8_t>(text[cut]) & 0xC0) == 0x80) --cut;
    return cut;
}

bool may_pin_offered_key(const std::string &url) {
    // https on this library is always verified (a CA or the bundle).
    return starts_with(url, "https://");
}


std::string json_string(const std::string &text) {
    std::string out = "\"";
    for (unsigned char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char escaped[8];
                    snprintf(escaped, sizeof(escaped), "\\u%04x", c);
                    out += escaped;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
    return out;
}


std::string trimmed(const std::string &text) {
    size_t start = 0, end = text.size();
    while (start < end && isspace(static_cast<unsigned char>(text[start]))) ++start;
    while (end > start && isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(start, end - start);
}


bool starts_with(const std::string &text, const char *prefix) {
    return text.compare(0, strlen(prefix), prefix) == 0;
}


WifiChoice choose_wifi(const std::string &ssid, const std::string &password, const std::string &saved_ssid,
                       const std::string &saved_password, bool keep_saved_password) {
    if (ssid.empty()) return {saved_ssid, saved_password};
    if (!password.empty()) return {ssid, password};
    if (keep_saved_password && ssid == saved_ssid) return {ssid, saved_password};
    return {ssid, ""};
}

}  // namespace nextiot
