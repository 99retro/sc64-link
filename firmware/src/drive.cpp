// Copies of game saves in the owner's Google Drive.
//
// The Link already keeps a copy of a game's save in its own flash when it changes (/saves, see
// backup_save in main.cpp). Here those copies also go to a folder "SC64 Link" in a Google
// Drive, one file per game, written over each time: Drive keeps the earlier versions.
//
// Signing in is Google's way for devices with no keyboard: the Link asks for a code, the
// owner types it at google.com/device on any phone or computer, and the Link is handed a
// token to keep. It asks for the narrowest permission there is (drive.file): the files this
// app itself makes, nothing else in the Drive. The app's own secret is not in this firmware:
// codes and tokens are asked for through the relay (relay/worker.js, /drive/...), the saves
// go straight to Google.
//
// One task, started when there is something to do; every call to Google is made from it and
// may take seconds. Nothing is sent while an online game is on.
//
// ponytail: copies only go up. Bringing one back is done by hand (download it from the Drive,
// send it to the SD card from the game's sheet); a button for it when someone needs it.
#include "drive.h"
#include <LittleFS.h>
#include <MD5Builder.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include "cart.h"
#include "json.h"
#include "server.h"

static const char *const FOLDER = "SC64 Link";
static const char *const API = "https://www.googleapis.com/drive/v3/files";
static const char *const UPLOAD = "https://www.googleapis.com/upload/drive/v3/files";

enum State { OFF, ASKING, CODE, ON, FAILED };
static volatile State state;
static volatile bool want_login, want_logout, dirty;
static String relay, refresh, pass, folder;              // (the task's own)
static String user_code, verify_url, account, last, problem;   // (shown: behind the lock)
static uint32_t access_until, retry_at, sent;
static SemaphoreHandle_t lock;
static TaskHandle_t task;

static void show(String &what, const String &value) {
    xSemaphoreTake(lock, portMAX_DELAY);
    what = value;
    xSemaphoreGive(lock);
}

// ---------------------------------------------------------------- small things

static String escaped(const String &text) {                 // for a query or a form
    String out;
    char hex[4];
    for (unsigned i = 0; i < text.length(); i++) {
        if (isalnum((uint8_t)text[i]) || strchr("-_.~", text[i])) {
            out += text[i];
        } else {
            snprintf(hex, sizeof hex, "%%%02X", (uint8_t)text[i]);
            out += hex;
        }
    }
    return out;
}

// The value of "key" in a JSON text, a string or a number, looked for from a position on.
static String value(const String &text, const char *key, int from = 0) {
    int at = text.indexOf(String("\"") + key + "\"", from);
    if (at < 0) return "";
    at = text.indexOf(':', at);
    if (at < 0) return "";
    for (at++; at < (int)text.length() && isspace((uint8_t)text[at]); at++) {}
    String out;
    if (text[at] != '"') {
        for (; at < (int)text.length() && !strchr(",}\r\n ", text[at]); at++) out += text[at];
        return out;
    }
    for (at++; at < (int)text.length() && text[at] != '"'; at++) {
        if (text[at] == '\\') at++;
        out += text[at];
    }
    return out;
}

struct Body {
    char *data;
    size_t length;
};

static esp_err_t on_http(esp_http_client_event_t *event) {
    if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    Body *body = (Body *)event->user_data;
    char *grown = (char *)realloc(body->data, body->length + event->data_len + 1);
    if (!grown) return ESP_FAIL;
    memcpy(grown + body->length, event->data, event->data_len);
    body->data = grown;
    body->length += event->data_len;
    body->data[body->length] = 0;
    return ESP_OK;
}

// One HTTPS request: the status (0: it did not get there) and what came back.
static int call(esp_http_client_method_t method, const String &url, const char *type, const void *data, size_t length, String &answer,
                bool signed_in = true) {
    Body body = {};
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = 30000;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = on_http;
    config.user_data = &body;
    config.buffer_size_tx = 2048;                           // (the token in the header is long)
    esp_http_client_handle_t http = esp_http_client_init(&config);
    esp_http_client_set_method(http, method);
    String bearer = "Bearer " + pass;
    if (signed_in) esp_http_client_set_header(http, "Authorization", bearer.c_str());
    if (type) esp_http_client_set_header(http, "Content-Type", type);
    if (data) esp_http_client_set_post_field(http, (const char *)data, length);
    int status = esp_http_client_perform(http) == ESP_OK ? esp_http_client_get_status_code(http) : 0;
    answer = body.data ? String(body.data) : String();
    esp_http_client_cleanup(http);
    free(body.data);
    return status;
}

static int form(const char *door, const String &fields, String &answer) {
    return call(HTTP_METHOD_POST, relay + door, "application/x-www-form-urlencoded", fields.c_str(), fields.length(), answer, false);
}

static void keep() {
    Preferences prefs;
    prefs.begin("drive", false);
    prefs.putString("refresh", refresh);
    prefs.putString("folder", folder);
    prefs.putString("account", account);
}

static void forget(const char *why) {
    refresh = pass = folder = "";
    show(account, "");
    show(problem, why);
    keep();
    state = *why ? FAILED : OFF;
}

// ---------------------------------------------------------------- signing in

static bool token() {                                       // an access token that is still good
    if (pass.length() && (int32_t)(millis() - access_until) < 0) return true;
    String answer;
    int status = form("/drive/token", "refresh_token=" + escaped(refresh), answer);
    if (status == 200 && value(answer, "access_token").length()) {
        pass = value(answer, "access_token");
        access_until = millis() + (max(value(answer, "expires_in").toInt(), 120L) - 60) * 1000;
        return true;
    }
    logf("drive: no token (%d %s: %s)", status, value(answer, "error").c_str(), value(answer, "error_description").c_str());
    if (status == 400 || status == 401) forget("Google no longer lets the Link in: connect again");    // the owner took the access back
    return false;
}

static void login() {
    want_login = false;
    state = ASKING;
    show(problem, "");
    String answer;
    int status = form("/drive/code", "", answer);
    String device = value(answer, "device_code");
    if (status != 200 || !device.length()) {
        logf("drive: no code (%d %s)", status, value(answer, "error").c_str());
        show(problem, status == 501 ? "this relay has no Google sign-in" : "could not ask Google for a code");
        state = refresh.length() ? ON : FAILED;
        return;
    }
    show(user_code, value(answer, "user_code"));
    show(verify_url, value(answer, "verification_url"));
    uint32_t every = max(value(answer, "interval").toInt(), 5L) * 1000, life = max(value(answer, "expires_in").toInt(), 60L) * 1000;
    state = CODE;
    for (uint32_t began = millis(); millis() - began < life && !want_logout && !want_login;) {
        for (uint32_t waited = 0; waited < every && !want_logout && !want_login; waited += 250) delay(250);
        status = form("/drive/token", "device_code=" + escaped(device), answer);
        String error = value(answer, "error");
        if (status == 200 && value(answer, "refresh_token").length()) {
            refresh = value(answer, "refresh_token");
            pass = value(answer, "access_token");
            access_until = millis() + (max(value(answer, "expires_in").toInt(), 120L) - 60) * 1000;
            folder = "";
            String who;
            if (call(HTTP_METHOD_GET, "https://www.googleapis.com/drive/v3/about?fields=user(emailAddress)", nullptr, nullptr, 0, who) == 200) {
                show(account, value(who, "emailAddress"));
            }
            keep();
            logf("drive: connected");
            state = ON;
            dirty = true;
            return;
        }
        if (error == "slow_down") every += 5000;
        else if (error != "authorization_pending" && status) {
            logf("drive: sign-in ended (%d %s)", status, error.c_str());
            show(problem, error == "access_denied" ? "the access was refused at Google's page" : "Google did not accept the sign-in");
            state = refresh.length() ? ON : FAILED;
            return;
        }
    }
    if (!want_login) show(problem, want_logout ? "" : "the code ran out: connect again");
    state = refresh.length() ? ON : want_logout ? OFF : FAILED;
}

// ---------------------------------------------------------------- the copies

static bool find_folder() {
    if (folder.length()) return true;
    String answer, query = String("name='") + FOLDER + "' and mimeType='application/vnd.google-apps.folder' and trashed=false";
    if (call(HTTP_METHOD_GET, String(API) + "?fields=files(id)&q=" + escaped(query), nullptr, nullptr, 0, answer) != 200) return false;
    folder = value(answer, "id");
    if (!folder.length()) {
        String make = String("{\"name\":") + json(FOLDER) + ",\"mimeType\":\"application/vnd.google-apps.folder\"}";
        if (call(HTTP_METHOD_POST, String(API) + "?fields=id", "application/json", make.c_str(), make.length(), answer) != 200) return false;
        folder = value(answer, "id");
    }
    keep();
    return folder.length() > 0;
}

// One file of the folder brought to these contents: 200 when the Drive has them. `listing`
// is the folder's files (id, name, md5Checksum); `went` says the bytes had to go up.
static int put(const String &listing, const String &name, const char *type, const uint8_t *data, size_t size, bool &went) {
    MD5Builder md5;
    md5.begin();
    md5.add(data, size);
    md5.calculate();
    String id, there, answer;
    int at = listing.indexOf("\"name\": " + json(name));
    if (at < 0) at = listing.indexOf("\"name\":" + json(name));
    if (at >= 0) {
        int open = listing.lastIndexOf('{', at), shut = listing.indexOf('}', at);
        String one = listing.substring(open, shut < 0 ? listing.length() : shut + 1);
        id = value(one, "id");
        there = value(one, "md5Checksum");
    }
    went = !(id.length() && there == md5.toString());
    if (!went) return 200;
    if (id.length()) return call(HTTP_METHOD_PATCH, String(UPLOAD) + "/" + id + "?uploadType=media&fields=id", type, data, size, answer);
    String head = String("--sc64link\r\nContent-Type: application/json; charset=UTF-8\r\n\r\n{\"name\":") + json(name) + ",\"parents\":[" + json(folder) +
                  "]}\r\n--sc64link\r\nContent-Type: " + type + "\r\n\r\n";
    const char *tail = "\r\n--sc64link--";
    uint8_t *whole = (uint8_t *)ps_malloc(head.length() + size + strlen(tail));
    if (!whole) return 0;
    memcpy(whole, head.c_str(), head.length());
    memcpy(whole + head.length(), data, size);
    memcpy(whole + head.length() + size, tail, strlen(tail));
    int status = call(HTTP_METHOD_POST, String(UPLOAD) + "?uploadType=multipart&fields=id", "multipart/related; boundary=sc64link", whole,
                      head.length() + size + strlen(tail), answer);
    free(whole);
    return status;
}

// Every copy whose contents the Drive does not have goes up. False: try again later.
static bool send_copies() {
    if (!token() || !find_folder()) return false;
    String listing, query = "'" + folder + "' in parents and trashed=false";
    int status = call(HTTP_METHOD_GET, String(API) + "?pageSize=1000&fields=files(id,name,md5Checksum)&q=" + escaped(query), nullptr, nullptr, 0, listing);
    if (status == 404) {                                    // the folder was deleted: a new one next time
        folder = "";
        keep();
    }
    if (status != 200) return false;
    bool all = true;
    File dir = LittleFS.open("/saves");
    for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
        String name = f.name();
        size_t size = f.size();
        if (name.endsWith(".bak") || name.endsWith(".tmp") || !size || size > 256 * 1024) continue;
        uint8_t *bytes = (uint8_t *)ps_malloc(size);
        bool went = false;
        status = bytes && f.read(bytes, size) == size ? put(listing, name, "application/octet-stream", bytes, size, went) : 0;
        free(bytes);
        if (status != 200) {
            logf("drive: %s did not go up (%d)", name.c_str(), status);
            all = false;
        } else if (went) {
            time_t now = time(nullptr);
            char stamp[24];
            strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M", localtime(&now));
            show(last, stamp);
            sent++;
            logf("drive: %s sent (%u bytes)", name.c_str(), (unsigned)size);
        }
    }
    return all;
}

// ---------------------------------------------------------------- the task

static void run(void *) {
    for (;; delay(1000)) {
        if (want_logout) {
            want_logout = false;
            forget("");
        }
        if (WiFi.status() != WL_CONNECTED) continue;
        if (want_login) login();
        if (state != ON || server_playing()) continue;
        if (!dirty && !(retry_at && (int32_t)(millis() - retry_at) >= 0)) continue;
        dirty = false;
        retry_at = send_copies() ? 0 : (millis() + 300000) | 1;    // what did not go up is tried again in five minutes
    }
}

static void wake() {
    if (!task) xTaskCreate(run, "drive", 12288, nullptr, 1, &task);       // (room for a TLS handshake)
}

void drive_begin(const String &at) {
    lock = xSemaphoreCreateMutex();
    relay = at;
    Preferences prefs;
    prefs.begin("drive", true);
    refresh = prefs.getString("refresh", "");
    folder = prefs.getString("folder", "");
    account = prefs.getString("account", "");
    if (!refresh.length()) return;
    state = ON;
    dirty = true;                                           // whatever changed while nobody was looking
    wake();
}

void drive_connect() {
    want_login = true;
    wake();
}

void drive_disconnect() {
    want_logout = true;
    wake();
}

void drive_changed() {
    dirty = true;
}

String drive_menu() {
    xSemaphoreTake(lock, portMAX_DELAY);
    String text = String((int)state) + "|" + (state == CODE ? user_code : String()) + "|" + (state == CODE ? verify_url : String()) + "|" + account + "|" + last;
    xSemaphoreGive(lock);
    return text;
}

String drive_json() {
    static const char *const names[] = {"off", "asking", "code", "on", "error"};
    xSemaphoreTake(lock, portMAX_DELAY);
    String text = String("{\"state\":\"") + names[state] + "\",\"code\":" + json(state == CODE ? user_code : String()) + ",\"url\":" +
                  json(state == CODE ? verify_url : String()) + ",\"account\":" + json(account) + ",\"folder\":" + json(FOLDER) + ",\"last\":" + json(last) +
                  ",\"sent\":" + String(sent) + ",\"error\":" + json(problem) + "}";
    xSemaphoreGive(lock);
    return text;
}
