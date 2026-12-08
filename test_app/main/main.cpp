// NextIoT for ESP-IDF on a board, without a network: the protocol rules the
// Arduino library's native tests check, and the flash settings. Ends with
// "IDF TESTS: <n> passed, <m> failed". It removes every setting it wrote.

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nextiot.h"
#include "nextiot_internal.h"
#include "nvs_flash.h"

using namespace nextiot;

namespace {

int passed = 0, failed = 0;

void check(bool ok, const char *what) {
    if (ok) {
        ++passed;
        printf("PASS %s\n", what);
    } else {
        ++failed;
        printf("FAIL %s\n", what);
    }
}

Receipt receipt(const char *json) { return read_receipt(json, strlen(json), "dev-1-a"); }

// The whole API compiles and links (nothing here runs).
[[maybe_unused]] void api_links() {
    nextiot_config_t config = NEXTIOT_CONFIG_DEFAULT();
    nextiot_start(&config);
    nextiot_add_number("t", 1, "C");
    nextiot_add_bool("b", true);
    nextiot_add_string("s", "x");
    nextiot_add_number_at("t", 1, nullptr, 1700000000);
    nextiot_set_unit("t", "C");
    nextiot_send();
    nextiot_flush(10);
    nextiot_heartbeat();
    nextiot_discard_queued();
    nextiot_log(NEXTIOT_LOG_INFO, "%d", 1);
    nextiot_on_command("x", [](nextiot_command_t *c, void *) {
        nextiot_command_fail(c, nextiot_command_as_string(c));
        return nextiot_command_as_bool(c) && nextiot_command_as_number(c) > 0 && nextiot_command_id(c) &&
               nextiot_command_name(c) && nextiot_command_value_json(c);
    }, nullptr, "x");
    nextiot_bind_output("led", 8, true, true);
    nextiot_on_config([](const char *, const char *, void *) {}, nullptr);
    char text[16];
    nextiot_get_config("x", text, sizeof(text));
    nextiot_on_report_state([](void *) {}, nullptr);
    nextiot_check_update();
    nextiot_status_t status;
    nextiot_get_status(&status);
    nextiot_timestamp(0, text, sizeof(text));
    nextiot_sleep(1);
    nextiot_wifi_start(nullptr, nullptr);
    nextiot_setup_portal(nullptr, nullptr);
    nextiot_setup_console();
    nextiot_forget_settings();
}

}  // namespace

// The checks run in a task with the stack the library's own task gets by
// default (8192 bytes): an Ed25519 check there must fit it.
static void run_tests(void *) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        printf("NVS needs erasing; not done by a test\n");
    }
    vTaskDelay(pdMS_TO_TICKS(1500));  // let the console open
    printf("NextIoT for ESP-IDF %s device tests\n", NEXTIOT_VERSION);

    // Receipts: a heartbeat alone (0 readings) or a batch sent again is
    // delivered; quarantined or rejected leaves the outbox; anything else is
    // no receipt.
    check(receipt("{\"external_batch_id\":\"dev-1-a\",\"normalized_count\":1,\"ingestion_status\":\"accepted\"}") ==
              Receipt::Delivered, "receipt accepted");
    check(receipt("{\"external_batch_id\":\"dev-1-a\",\"ingestion_status\":\"accepted_with_warnings\"}") ==
              Receipt::Delivered, "receipt accepted with warnings");
    check(receipt("{\"external_batch_id\":\"dev-1-a\",\"normalized_count\":0,\"ingestion_status\":\"accepted\"}") ==
              Receipt::Delivered, "receipt heartbeat only");
    check(receipt("{\"external_batch_id\":\"dev-1-a\",\"duplicate\":true,\"ingestion_status\":\"accepted\"}") ==
              Receipt::Delivered, "receipt duplicate");
    check(receipt("{\"external_batch_id\":\"dev-1-a\",\"ingestion_status\":\"quarantined\"}") == Receipt::Refused,
          "receipt quarantined");
    check(receipt("{\"external_batch_id\":\"dev-1-a\",\"ingestion_status\":\"rejected\"}") == Receipt::Refused,
          "receipt rejected");
    check(receipt("{\"external_batch_id\":\"dev-1-b\",\"ingestion_status\":\"accepted\"}") == Receipt::None,
          "receipt of another batch");
    check(receipt("{\"normalized_count\":1,\"ingestion_status\":\"accepted\"}") == Receipt::None, "receipt without id");
    check(receipt("{\"external_batch_id\":\"dev-1-a\",\"ingestion_status\":7}") == Receipt::None,
          "receipt numeric status");
    check(receipt("not json") == Receipt::None, "receipt not JSON");

    // The signed manifest: release, build, project and artifact must agree.
    const std::string manifest =
        "eyJzY2hlbWFfdmVyc2lvbiI6MSwicHJvamVjdCI6eyJrZXkiOiJzZW5zb3IifSwicmVsZWFzZSI6eyJpZCI6NywiYnVpbGRfbnVtYmVyIjox"
        "MDF9LCJhcnRpZmFjdHMiOlt7ImlkIjo5LCJ0eXBlIjoiYXBwbGljYXRpb24iLCJzaGEyNTYiOiJhYWFhYWFhYWFhYWFhYWFhYWFhYWFhYWFh"
        "YWFhYWFhYWFhYWFhYWFhYWFhYWFhYWFhYWFhYWFhYWFhYWFhYWFhIiwic2l6ZV9ieXRlcyI6MTIzNH1dfQ==";
    std::string sha;
    uint32_t size = 0;
    check(read_signed_artifact(manifest, 7, 101, 9, "sensor", sha, size) && sha == std::string(64, 'a') && size == 1234,
          "signed artifact found");
    check(!read_signed_artifact(manifest, 8, 101, 9, "sensor", sha, size), "signed artifact: other release");
    check(!read_signed_artifact(manifest, 7, 102, 9, "sensor", sha, size), "signed artifact: other build");
    check(!read_signed_artifact(manifest, 7, 101, 10, "sensor", sha, size), "signed artifact: other artifact");
    check(!read_signed_artifact(manifest, 7, 101, 9, "pump", sha, size), "signed artifact: other project");
    check(!read_signed_artifact("not base64!", 7, 101, 9, "", sha, size), "signed artifact: garbage");

    // Ed25519 (RFC 8032 7.1 test 2), and a changed message fails.
    const char *key = "PUAXw+hDiVqStwqnTRt+vJyYLM8uxJaMwM1V8Sr0Zgw=";
    const char *signature = "kqAJqfDUyrhyDoILX2QlQKKye1QWUD+Ps3YiI+vbadoIWsHkPhWZbkWPNhPQ8R2MOHsurrQwKu6wDSkWErsMAA==";
    const uint32_t started = now_ms();
    check(verify_ed25519(key, "cg==", signature), "ed25519 RFC 8032 test 2");
    printf("     (%lu ms)\n", static_cast<unsigned long>(now_ms() - started));
    check(!verify_ed25519(key, "cw==", signature), "ed25519 other message");

    // Time stamps are never ahead of the clock (millis() | 1 was).
    bool stamps = true;
    for (uint32_t now : {0u, 1u, 1576u, 1577u, 0xFFFFFFFFu}) stamps = stamps && stamp(now) != 0 && now - stamp(now) <= 1;
    check(stamps, "time stamps");

    check(parse_http_date("Sat, 17 Oct 2026 10:04:05 GMT") == 1792231445, "HTTP date");
    check(parse_http_date("yesterday") == 0, "HTTP date garbage");
    check(posix_zone("UTC+4") == "<+04>-4" && posix_zone("+04:00") == "<+04>-4" && posix_zone("GMT-03:30") == "<-0330>3:30" &&
              posix_zone("CET-1CEST,M3.5.0,M10.5.0/3") == "CET-1CEST,M3.5.0,M10.5.0/3" && posix_zone("") == "UTC0",
          "time zones");
    check(build_from_version("1.2.3") == 10203 && build_from_version("0.6.0-beta") == 600, "build numbers");
    std::vector<uint8_t> bytes;
    check(decode_base64("cg==", bytes) && bytes.size() == 1 && bytes[0] == 0x72 && !decode_base64("cg=", bytes),
          "base64");
    check(normalize_pem("  -----BEGIN-----\r\n\nAAA \n-----END-----\n") == "-----BEGIN-----\nAAA\n-----END-----",
          "PEM normalized");
    // What NextIoT's Certificates page compares (sha256 of certificates.normalize_pem).
    check(sha256_hex(normalize_pem("-----BEGIN-----\nAAA\n-----END-----\n")) ==
              "cf156bea8699715d76feebb0c0813852b189b766ad13c36d946505e8da69524d",
          "CA fingerprint as NextIoT computes it");
    check(json_string("a\"b\\c\n") == "\"a\\\"b\\\\c\\n\"", "JSON strings");
    const WifiChoice open = choose_wifi("Cafe", "", "Office", "office-pass", false);
    const WifiChoice saved = choose_wifi("", "", "Office", "office-pass", false);
    check(open.ssid == "Cafe" && open.password.empty() && saved.ssid == "Office" && saved.password == "office-pass",
          "Wi-Fi password stays with its network");
    check(may_pin_offered_key("https://x/api") && !may_pin_offered_key("http://x/api"), "key pinning needs https");
    check(refused_for_good(400) && refused_for_good(404) && refused_for_good(422) && !refused_for_good(401) &&
              !refused_for_good(408) && !refused_for_good(429) && !refused_for_good(500) && !refused_for_good(-1) &&
              !refused_for_good(202),
          "refused for good");
    std::string long_line = std::string(999, 'a') + "\xD5\xA1" + std::string(50, 'b');
    check(log_length("hello") == 5 && log_length(long_line) == 999 && log_length(std::string(1500, 'x')) == 1000,
          "log line length");

    // Flash settings (the test's own keys).
    check(settings::put("t_text", "hello") && settings::get("t_text") == "hello", "setting saved");
    check(settings::put("t_text", "hello"), "same setting again");
    std::string blob(3000, 'x'), back;
    check(settings::put_blob("t_blob", blob) == ESP_OK && settings::get_blob("t_blob", back) && back == blob,
          "large blob saved");
    // An outbox blob with room for one copy but not two: NVS keeps the old
    // copy until the new one is written, so the old one must go first.
    nvs_stats_t stats = {};
    nvs_get_stats(nullptr, &stats);
    // One 4 KB page (126 entries of 32 bytes) always stays free.
    const size_t usable = stats.free_entries > 126 ? (stats.free_entries - 126) * 32 : 0;
    std::string outbox(usable * 6 / 10, 'q');
    printf("nvs: %u of %u entries free; blob of %u bytes\n", static_cast<unsigned>(stats.free_entries),
           static_cast<unsigned>(stats.total_entries), static_cast<unsigned>(outbox.size()));
    check(outbox.size() > 2000 && settings::put_blob("t_blob", outbox) == ESP_OK &&
              settings::put_blob("t_blob", outbox + "!") == ESP_OK && settings::get_blob("t_blob", back) &&
              back == outbox + "!",
          "blob replaced without room for two copies");
    check(settings::remove("t_text") && settings::remove("t_blob") && !settings::has("t_text") &&
              settings::get("t_text", "gone") == "gone",
          "settings removed");
    char stamp_text[40];
    check(nextiot_timestamp(1792231445, stamp_text, sizeof(stamp_text)) > 0, "timestamp text");

    printf("stack left: %u bytes\n", static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    printf("IDF TESTS: %d passed, %d failed\n", passed, failed);
    vTaskDelete(nullptr);
}

extern "C" void app_main(void) {
    xTaskCreate(run_tests, "tests", 8192, nullptr, 5, nullptr);
}
