// The Link's own firmware, brought up to date from the project's page.
//
// The page that has the browser installer also has the newest firmware and its version
// (firmware/manifest.json and firmware/firmware.bin, written by scripts/publish_installer.sh).
// Asked to, the Link reads the version there and, asked again, downloads the image over HTTPS
// into its other slot and restarts into it. Nothing is looked up or installed by itself.
//
// ponytail: the image is trusted because of where it comes from (HTTPS, the certificate
// checked against the built-in bundle), like the browser installer's; it is not signed.
#include "selfupdate.h"
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_https_ota.h>
#include "cart.h"
#include "json.h"

static const char *const MANIFEST = "https://99retro.github.io/sc64-link/firmware/manifest.json";
static const char *const IMAGE = "https://99retro.github.io/sc64-link/firmware/firmware.bin";

enum State { IDLE, CHECKING, DOWNLOADING, DONE, FAILED };
static volatile State state;
static volatile int progress;
static char latest[16];
static volatile bool want_check, want_install;
static TaskHandle_t task;

static esp_err_t on_http(esp_http_client_event_t *event) {
    if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    String *body = (String *)event->user_data;
    if (body->length() + event->data_len < 2048) body->concat((const char *)event->data, event->data_len);
    return ESP_OK;
}

bool page_text(const char *url, String &body) {
    body = "";
    esp_http_client_config_t config = {};
    config.url = url;
    config.timeout_ms = 20000;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = on_http;
    config.user_data = &body;
    esp_http_client_handle_t http = esp_http_client_init(&config);
    bool ok = esp_http_client_perform(http) == ESP_OK && esp_http_client_get_status_code(http) == 200;
    esp_http_client_cleanup(http);
    return ok;
}

static void check() {
    state = CHECKING;
    String body;
    bool ok = page_text(MANIFEST, body);
    int at = body.indexOf("\"version\"");
    at = at < 0 ? -1 : body.indexOf('"', body.indexOf(':', at));
    int end = at < 0 ? -1 : body.indexOf('"', at + 1);
    if (!ok || end < 0 || end - at - 1 >= (int)sizeof latest) {
        logf("update: could not read the newest version");
        state = FAILED;
        return;
    }
    strlcpy(latest, body.substring(at + 1, end).c_str(), sizeof latest);
    state = IDLE;
}

static void install() {
    state = DOWNLOADING;
    progress = 0;
    logf("update: downloading %s", latest[0] ? latest : "the newest firmware");
    esp_http_client_config_t http = {};
    http.url = IMAGE;
    http.timeout_ms = 30000;
    http.crt_bundle_attach = esp_crt_bundle_attach;
    http.keep_alive_enable = true;
    esp_https_ota_config_t config = {};
    config.http_config = &http;
    esp_https_ota_handle_t ota = nullptr;
    esp_err_t result = esp_https_ota_begin(&config, &ota);
    while (result == ESP_OK) {
        result = esp_https_ota_perform(ota);
        int size = esp_https_ota_get_image_size(ota);
        if (size > 0) progress = (int64_t)esp_https_ota_get_image_len_read(ota) * 100 / size;
        if (result != ESP_ERR_HTTPS_OTA_IN_PROGRESS) break;
        result = ESP_OK;
    }
    bool whole = ota && esp_https_ota_is_complete_data_received(ota);
    if (result == ESP_OK && whole && esp_https_ota_finish(ota) == ESP_OK) {
        logf("update: written, restarting into it");
        state = DONE;
        return;
    }
    if (ota && !(result == ESP_OK && whole)) esp_https_ota_abort(ota);
    logf("update: failed (%d)", (int)result);
    state = FAILED;
}

static void run(void *) {
    for (;; delay(200)) {
        if (want_check) {
            want_check = false;
            check();
        }
        if (want_install) {
            want_install = false;
            if (!latest[0]) check();
            if (state != FAILED) install();
        }
    }
}

static void wake() {
    if (!task) xTaskCreate(run, "update", 12288, nullptr, 1, &task);      // (room for a TLS handshake)
}

void update_check() {
    if (state == CHECKING || state == DOWNLOADING) return;
    want_check = true;
    wake();
}

void update_install() {
    if (state == CHECKING || state == DOWNLOADING || state == DONE) return;
    want_install = true;
    wake();
}

bool update_done() { return state == DONE; }

// Is version a (1.2.3) newer than b?
static bool newer(const char *a, const char *b) {
    int x[3] = {}, y[3] = {};
    sscanf(a, "%d.%d.%d", &x[0], &x[1], &x[2]);
    sscanf(b, "%d.%d.%d", &y[0], &y[1], &y[2]);
    for (int i = 0; i < 3; i++) {
        if (x[i] != y[i]) return x[i] > y[i];
    }
    return false;
}

String update_json(const char *current) {
    static const char *const names[] = {"idle", "checking", "downloading", "done", "failed"};
    return String("{\"state\":\"") + names[state] + "\",\"current\":" + json(current) + ",\"latest\":" + json(latest) + ",\"newer\":" +
           json(latest[0] && newer(latest, current)) + ",\"progress\":" + String(progress) + "}";
}
