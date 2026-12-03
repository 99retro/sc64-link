// MQTT for the Link. With <base> = "sc64link" unless changed:
//
//   <base>/status              "online" / "offline" (last will), retained
//   <base>/state               JSON, retained, every 5 s and right after a command:
//                              {"version","cart","cart_firmware","console","menu","ip","rssi",
//                               "memory","boot","reset","ra":{...}} where "ra" is what
//                              /api/status gives (game, presence, tracking, enabled, unlocked,
//                              total, points, label, unlock:{count,title,description,points,
//                              badge,time}, ...)
//   <base>/unlock              JSON, once per achievement unlocked:
//                              {"event_type":"unlocked","title",...,"game"}
//   <base>/icon, <base>/badge  address of the picture of the game being followed and of the
//                              last achievement unlocked, retained, published when they change
//   <base>/set/achievements    "ON" / "OFF": evaluate achievements or leave games untouched
//   <base>/set/popup           any text: draw it in a box over the running game
//   <base>/set/label           first line of the box that announces an unlock
//   <base>/set/menu            anything: leave the running game for the cartridge's menu
//   <base>/set/restart         anything: restart the Link
//
// With discovery on, the Link also announces itself the way Home Assistant expects
// (<prefix>/device/sc64link_<id>/config, retained), so its entities show up there with no
// integration to install. Nothing else here is specific to Home Assistant.
#include <LittleFS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_crt_bundle.h>
#include <mqtt_client.h>

#include "cart.h"
#include "json.h"
#include "mqtt.h"
#include "ra.h"

static const uint32_t STATE_MS = 5000;
static const char *const PREFIX = "homeassistant", *const CA_FILE = "/mqtt/ca.pem";

static esp_mqtt_client_handle_t client;
static String id, host, user, password, base, ca;
static uint16_t port;
static bool enabled, discovery, tls;
static volatile bool connected, announce, restart, leave, soon;
static String last_error;

static void publish(const String &topic, const String &payload, bool retain) {
    esp_mqtt_client_publish(client, topic.c_str(), payload.c_str(), payload.length(), 1, retain);
}

static void on_event(void *, esp_event_base_t, int32_t event_id, void *event_data) {
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    if (event_id == MQTT_EVENT_CONNECTED) {
        connected = announce = true;
        last_error = "";
        publish(base + "/status", "online", true);
        esp_mqtt_client_subscribe(client, (base + "/set/#").c_str(), 1);
        logf("mqtt: connected to %s%s", host.c_str(), tls ? " (TLS)" : "");
    } else if (event_id == MQTT_EVENT_DISCONNECTED) {
        if (connected) logf("mqtt: disconnected");
        connected = false;
    } else if (event_id == MQTT_EVENT_ERROR) {
        const esp_mqtt_error_codes_t *error = event->error_handle;
        String reason = error->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED ? "the broker refused (user or password?)"
                        : error->esp_tls_cert_verify_flags || error->esp_tls_stack_err ? "TLS: the broker's certificate was not accepted"
                        : "could not reach the broker";
        if (reason != last_error) logf("mqtt: %s", reason.c_str());
        last_error = reason;
    } else if (event_id == MQTT_EVENT_DATA && event->topic_len && event->current_data_offset == 0) {
        String topic(event->topic, event->topic_len), data(event->data, min(event->data_len, 120));
        String what = topic.substring(base.length() + 5);      // after "<base>/set/"
        if (what == "achievements") ra_enable(data.equalsIgnoreCase("ON") || data == "1");
        else if (what == "popup" && data.length()) ra_popup(data);
        else if (what == "label" && data.length()) ra_label(data.substring(0, 33));
        else if (what == "menu") leave = true;
        else if (what == "restart") restart = true;
        soon = true;                                // whoever sent it sees the result at once
    }
}

// What Home Assistant needs to build the device and its entities. One retained message; an
// empty one takes them away again.
static String discovery_payload() {
    String uid = "sc64link_" + id, state = base + "/state";
    auto part = [&](const char *key, const char *platform, const char *name, const String &extra) {
        return String("\"") + key + "\":{\"p\":\"" + platform + "\",\"name\":\"" + name + "\",\"uniq_id\":\"" + uid + "_" + key + "\"" +
               (extra.length() ? "," + extra : String("")) + "}";
    };
    auto value = [&](const char *template_) { return "\"stat_t\":\"" + state + "\",\"val_tpl\":\"{{ " + template_ + " }}\""; };
    auto command = [&](const char *what) { return "\"cmd_t\":\"" + base + "/set/" + what + "\""; };
    const String diagnostic = ",\"ent_cat\":\"diagnostic\"";
    String parts =
        part("game", "sensor", "Game", value("value_json.ra.game") + ",\"ic\":\"mdi:gamepad-variant\"") + "," +
        part("activity", "sensor", "Activity", value("value_json.ra.presence") + ",\"ic\":\"mdi:account-eye\"") + "," +
        part("unlocked", "sensor", "Achievements unlocked", value("value_json.ra.unlocked") + ",\"stat_cla\":\"measurement\",\"ic\":\"mdi:trophy\"") + "," +
        part("total", "sensor", "Achievements total", value("value_json.ra.total") + ",\"ic\":\"mdi:trophy-outline\"") + "," +
        part("remaining", "sensor", "Achievements remaining",
             value("value_json.ra.total - value_json.ra.unlocked") + ",\"ic\":\"mdi:trophy-broken\"") + "," +
        part("progress", "sensor", "Progress",
             value("(100 * value_json.ra.unlocked / value_json.ra.total) | round(1) if value_json.ra.total else 0") +
                 ",\"unit_of_meas\":\"%\",\"stat_cla\":\"measurement\",\"ic\":\"mdi:percent\"") + "," +
        part("points", "sensor", "Points", value("value_json.ra.points") + ",\"stat_cla\":\"measurement\",\"ic\":\"mdi:star\"") + "," +
        part("last", "sensor", "Last achievement",
             value("value_json.ra.unlock.title") + ",\"json_attr_t\":\"" + state + "\",\"json_attr_tpl\":\"{{ value_json.ra.unlock | tojson }}\",\"ic\":\"mdi:trophy-award\"") + "," +
        part("console", "sensor", "Console", value("value_json.console") + ",\"ic\":\"mdi:nintendo-game-boy\"") + "," +
        part("account", "sensor", "RetroAchievements account", value("value_json.ra.user") + ",\"ic\":\"mdi:account\"" + diagnostic) + "," +
        part("cart_firmware", "sensor", "Cartridge firmware", value("value_json.cart_firmware") + ",\"ic\":\"mdi:chip\"" + diagnostic) + "," +
        part("memory", "sensor", "Free memory",
             value("value_json.memory") + ",\"unit_of_meas\":\"kB\",\"dev_cla\":\"data_size\",\"stat_cla\":\"measurement\"" + diagnostic) + "," +
        part("boot", "sensor", "Running since",
             value("as_datetime(value_json.boot).isoformat() if value_json.boot else None") + ",\"dev_cla\":\"timestamp\"" + diagnostic) + "," +
        part("reset", "sensor", "Last restart reason", value("value_json.reset") + ",\"ic\":\"mdi:restart-alert\"" + diagnostic) + "," +
        part("rssi", "sensor", "Wi-Fi signal",
             value("value_json.rssi") + ",\"dev_cla\":\"signal_strength\",\"unit_of_meas\":\"dBm\"" + diagnostic) + "," +
        part("playing", "binary_sensor", "Playing", value("'ON' if value_json.ra.tracking else 'OFF'") + ",\"ic\":\"mdi:controller\"") + "," +
        part("cartridge", "binary_sensor", "Cartridge", value("'ON' if value_json.cart else 'OFF'") + ",\"dev_cla\":\"connectivity\"") + "," +
        part("achievements", "switch", "Achievements",
             value("'ON' if value_json.ra.enabled else 'OFF'") + "," + command("achievements") + ",\"ic\":\"mdi:trophy\"") + "," +
        part("label", "text", "Box title",
             value("value_json.ra.label") + "," + command("label") + ",\"max\":33,\"ic\":\"mdi:format-title\",\"ent_cat\":\"config\"") + "," +
        part("icon", "image", "Game icon", "\"url_t\":\"" + base + "/icon\"") + "," +
        part("badge", "image", "Last achievement badge", "\"url_t\":\"" + base + "/badge\"") + "," +
        part("test_box", "button", "Show test box on TV", command("popup") + ",\"pl_prs\":\"SC64 Link\",\"ic\":\"mdi:television-play\"") + "," +
        part("leave", "button", "Back to the menu", command("menu") + ",\"ic\":\"mdi:exit-to-app\"") + "," +
        part("restart", "button", "Restart", command("restart") + ",\"dev_cla\":\"restart\",\"ent_cat\":\"config\"") + "," +
        part("unlock", "event", "Achievement", "\"stat_t\":\"" + base + "/unlock\",\"evt_typ\":[\"unlocked\"],\"ic\":\"mdi:trophy-variant\"") + "," +
        part("box", "notify", "Box on TV", command("popup") + ",\"ic\":\"mdi:television\"");
    return String("{\"dev\":{\"ids\":[\"") + uid + "\"],\"name\":\"SC64 Link\",\"mf\":\"SC64 Link\",\"mdl\":\"ESP32-S3 dongle for SummerCart64\"," +
           "\"sw\":" + json(LINK_VERSION) + ",\"cu\":\"http://" + WiFi.localIP().toString() + "/\"}," +
           "\"o\":{\"name\":\"sc64-link\",\"sw\":" + json(LINK_VERSION) + ",\"url\":\"https://github.com/hudsonbrendon/sc64-link\"}," +
           "\"avty_t\":\"" + base + "/status\",\"cmps\":{" + parts + "}}";
}

static void connect() {
    if (client) {
        esp_mqtt_client_stop(client);
        esp_mqtt_client_destroy(client);
        client = nullptr;
    }
    connected = false;
    if (!enabled || !host.length()) return;
    static String will, client_id;                  // have to outlive the call
    will = base + "/status";
    client_id = "sc64link-" + id;
    esp_mqtt_client_config_t config = {};
    config.broker.address.hostname = host.c_str();
    config.broker.address.port = port;
    config.broker.address.transport = tls ? MQTT_TRANSPORT_OVER_SSL : MQTT_TRANSPORT_OVER_TCP;
    if (tls && ca.length()) config.broker.verification.certificate = ca.c_str();     // the user's own CA
    else if (tls) config.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    config.credentials.client_id = client_id.c_str();
    if (user.length()) {
        config.credentials.username = user.c_str();
        config.credentials.authentication.password = password.c_str();
    }
    config.session.keepalive = 30;
    config.session.last_will.topic = will.c_str();
    config.session.last_will.msg = "offline";
    config.session.last_will.qos = 1;
    config.session.last_will.retain = 1;
    config.buffer.size = 1024;
    config.buffer.out_size = 2048;
    config.task.stack_size = 8192;                  // room for a TLS handshake
    client = esp_mqtt_client_init(&config);
    esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, on_event, nullptr);
    esp_mqtt_client_start(client);
}

void mqtt_begin(const String &device_id) {
    id = device_id;
    Preferences prefs;
    prefs.begin("mqtt", true);
    enabled = prefs.getBool("on", false);
    host = prefs.getString("host", "");
    port = prefs.getUShort("port", 1883);
    user = prefs.getString("user", "");
    password = prefs.getString("pass", "");
    base = prefs.getString("base", "sc64link");
    discovery = prefs.getBool("disc", true);
    tls = prefs.getBool("tls", false);
    prefs.end();
    File file = LittleFS.open(CA_FILE, "r");
    if (file) ca = file.readString();
    connect();
}

MqttSettings mqtt_settings() { return {enabled, discovery, tls, host, user, base, port}; }

void mqtt_configure(const MqttSettings &settings, const String &new_password, const String *new_ca) {
    if (connected) {                                // leave nothing behind under the old settings
        publish(String(PREFIX) + "/device/sc64link_" + id + "/config", "", true);
        publish(base + "/icon", "", true);
        publish(base + "/badge", "", true);
        publish(base + "/status", "offline", true);
        delay(200);
    }
    enabled = settings.enabled;
    host = settings.host;
    tls = settings.tls;
    port = settings.port ? settings.port : (tls ? 8883 : 1883);
    user = settings.user;
    if (new_password.length() || !user.length()) password = new_password;
    base = settings.base.length() ? settings.base : String("sc64link");
    discovery = settings.discovery;
    Preferences prefs;
    prefs.begin("mqtt");
    prefs.putBool("on", enabled);
    prefs.putString("host", host);
    prefs.putUShort("port", port);
    prefs.putString("user", user);
    prefs.putString("pass", password);
    prefs.putString("base", base);
    prefs.putBool("disc", discovery);
    prefs.putBool("tls", tls);
    prefs.end();
    if (new_ca) {
        ca = *new_ca;
        ca.trim();
        if (ca.length()) {
            ca += "\n";
            LittleFS.mkdir("/mqtt");
            File file = LittleFS.open(CA_FILE, "w");
            file.print(ca);
        } else {
            LittleFS.remove(CA_FILE);
        }
    }
    last_error = "";
    logf("mqtt: %s", enabled && host.length() ? ("broker " + host + ":" + String(port) + (tls ? " with TLS" : "")).c_str() : "off");
    connect();
}

void mqtt_loop(const String &state) {
    static uint32_t next, unlocks = UINT32_MAX;
    static String icon, badge;
    if (!connected) return;
    if (announce) {
        announce = false;
        icon = badge = "\x01";                      // publish both again: the broker may be another one
        publish(String(PREFIX) + "/device/sc64link_" + id + "/config", discovery ? discovery_payload() : String(""), true);
    }
    uint32_t count = ra_unlock_count();
    if (unlocks == UINT32_MAX) unlocks = count;      // those from before we connected are old news
    if (count != unlocks) {
        unlocks = count;
        publish(base + "/unlock", ra_unlock_json(), false);
        soon = true;                                // and the new totals right away
    }
    if (soon) next = millis();
    soon = false;
    if ((int32_t)(millis() - next) < 0) return;
    next = millis() + STATE_MS;
    publish(base + "/state", state, true);
    // The pictures keep the last address: an image with no address is an error over there.
    String now = ra_image_url(false);
    if (now.length() && now != icon) publish(base + "/icon", icon = now, true);
    now = ra_image_url(true);
    if (now.length() && now != badge) publish(base + "/badge", badge = now, true);
}

String mqtt_json() {
    return String("{\"enabled\":") + json(enabled) + ",\"host\":" + json(host) + ",\"port\":" + String(port) + ",\"user\":" + json(user) +
           ",\"password\":" + json(password.length() > 0) + ",\"base\":" + json(base) + ",\"discovery\":" + json(discovery) +
           ",\"tls\":" + json(tls) + ",\"ca\":" + json(ca.length() > 0) + ",\"connected\":" + json((bool)connected) + ",\"error\":" +
           json(last_error) + "}";
}

static bool once(volatile bool &flag) {
    bool asked = flag;
    flag = false;
    return asked;
}

bool mqtt_restart_requested() { return once(restart); }
bool mqtt_leave_requested() { return once(leave); }
