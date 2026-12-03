// MQTT for the Link. With <base> = "sc64link" unless changed:
//
//   <base>/status              "online" / "offline" (last will), retained
//   <base>/state               JSON, retained, every 5 s: {"version","cart","console","menu",
//                              "ip","rssi","ra":{...}} where "ra" is what /api/status gives
//                              (game, presence, tracking, enabled, unlocked, total, points,
//                              unlock:{count,title,description,points,badge,time}, ...)
//   <base>/unlock              JSON, once per achievement unlocked:
//                              {"event_type":"unlocked","title",...,"game"}
//   <base>/set/achievements    "ON" / "OFF": evaluate achievements or leave games untouched
//   <base>/set/popup           any text: draw it in a box over the running game
//   <base>/set/restart         anything: restart the Link
//
// With discovery on, the Link also announces itself the way Home Assistant expects
// (<prefix>/device/sc64link_<id>/config, retained), so its entities show up there with no
// integration to install. Nothing else here is specific to Home Assistant.
#include <Preferences.h>
#include <WiFi.h>
#include <mqtt_client.h>

#include "cart.h"
#include "json.h"
#include "mqtt.h"
#include "ra.h"

static const uint32_t STATE_MS = 5000;
static const char *const PREFIX = "homeassistant";

static esp_mqtt_client_handle_t client;
static String id, host, user, password, base;
static uint16_t port;
static bool enabled, discovery;
static volatile bool connected, announce, restart, soon;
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
        logf("mqtt: connected to %s", host.c_str());
    } else if (event_id == MQTT_EVENT_DISCONNECTED) {
        if (connected) logf("mqtt: disconnected");
        connected = false;
    } else if (event_id == MQTT_EVENT_ERROR) {
        last_error = event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED ? "the broker refused (user or password?)"
                                                                                           : "could not reach the broker";
    } else if (event_id == MQTT_EVENT_DATA && event->topic_len && event->current_data_offset == 0) {
        String topic(event->topic, event->topic_len), data(event->data, min(event->data_len, 120));
        String what = topic.substring(base.length() + 5);      // after "<base>/set/"
        if (what == "achievements") ra_enable(data.equalsIgnoreCase("ON") || data == "1");
        else if (what == "popup" && data.length()) ra_popup(data);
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
    String parts =
        part("game", "sensor", "Game", value("value_json.ra.game") + ",\"ic\":\"mdi:gamepad-variant\"") + "," +
        part("activity", "sensor", "Activity", value("value_json.ra.presence") + ",\"ic\":\"mdi:account-eye\"") + "," +
        part("unlocked", "sensor", "Achievements unlocked", value("value_json.ra.unlocked") + ",\"stat_cla\":\"measurement\",\"ic\":\"mdi:trophy\"") + "," +
        part("total", "sensor", "Achievements total", value("value_json.ra.total") + ",\"ic\":\"mdi:trophy-outline\"") + "," +
        part("points", "sensor", "Points", value("value_json.ra.points") + ",\"stat_cla\":\"measurement\",\"ic\":\"mdi:star\"") + "," +
        part("last", "sensor", "Last achievement",
             value("value_json.ra.unlock.title") + ",\"json_attr_t\":\"" + state + "\",\"json_attr_tpl\":\"{{ value_json.ra.unlock | tojson }}\",\"ic\":\"mdi:trophy-award\"") + "," +
        part("console", "sensor", "Console", value("value_json.console") + ",\"ic\":\"mdi:nintendo-game-boy\"") + "," +
        part("rssi", "sensor", "Wi-Fi signal",
             value("value_json.rssi") + ",\"dev_cla\":\"signal_strength\",\"unit_of_meas\":\"dBm\",\"ent_cat\":\"diagnostic\"") + "," +
        part("playing", "binary_sensor", "Playing", value("'ON' if value_json.ra.tracking else 'OFF'") + ",\"ic\":\"mdi:controller\"") + "," +
        part("cartridge", "binary_sensor", "Cartridge", value("'ON' if value_json.cart else 'OFF'") + ",\"dev_cla\":\"connectivity\"") + "," +
        part("achievements", "switch", "Achievements",
             value("'ON' if value_json.ra.enabled else 'OFF'") + ",\"cmd_t\":\"" + base + "/set/achievements\",\"ic\":\"mdi:trophy\"") + "," +
        part("test_box", "button", "Show test box on TV", "\"cmd_t\":\"" + base + "/set/popup\",\"pl_prs\":\"SC64 Link\",\"ic\":\"mdi:television-play\"") + "," +
        part("restart", "button", "Restart", "\"cmd_t\":\"" + base + "/set/restart\",\"dev_cla\":\"restart\",\"ent_cat\":\"config\"") + "," +
        part("unlock", "event", "Achievement", "\"stat_t\":\"" + base + "/unlock\",\"evt_typ\":[\"unlocked\"],\"ic\":\"mdi:trophy-variant\"") + "," +
        part("box", "notify", "Box on TV", "\"cmd_t\":\"" + base + "/set/popup\",\"ic\":\"mdi:television\"");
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
    config.broker.address.transport = MQTT_TRANSPORT_OVER_TCP;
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
    prefs.end();
    connect();
}

MqttSettings mqtt_settings() { return {enabled, discovery, host, user, base, port}; }

void mqtt_configure(const MqttSettings &settings, const String &new_password) {
    if (connected) {                                // leave nothing behind under the old settings
        publish(String(PREFIX) + "/device/sc64link_" + id + "/config", "", true);
        publish(base + "/status", "offline", true);
        delay(200);
    }
    enabled = settings.enabled;
    host = settings.host;
    port = settings.port ? settings.port : 1883;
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
    prefs.end();
    last_error = "";
    logf("mqtt: %s", enabled && host.length() ? ("broker " + host + ":" + String(port)).c_str() : "off");
    connect();
}

void mqtt_loop(const String &state) {
    static uint32_t next, unlocks = UINT32_MAX;
    if (!connected) return;
    if (announce) {
        announce = false;
        publish(String(PREFIX) + "/device/sc64link_" + id + "/config", discovery ? discovery_payload() : String(""), true);
    }
    uint32_t count = ra_unlock_count();
    if (unlocks == UINT32_MAX) unlocks = count;      // those from before we connected are old news
    if (count != unlocks) {
        unlocks = count;
        publish(base + "/unlock", ra_unlock_json(), false);
        next = millis();                            // and the new totals right away
    }
    if (soon) next = millis();
    soon = false;
    if ((int32_t)(millis() - next) < 0) return;
    next = millis() + STATE_MS;
    publish(base + "/state", state, true);
}

String mqtt_json() {
    return String("{\"enabled\":") + json(enabled) + ",\"host\":" + json(host) + ",\"port\":" + String(port) + ",\"user\":" + json(user) +
           ",\"password\":" + json(password.length() > 0) + ",\"base\":" + json(base) + ",\"discovery\":" + json(discovery) +
           ",\"connected\":" + json((bool)connected) + ",\"error\":" + json(last_error) + "}";
}

bool mqtt_restart_requested() {
    bool asked = restart;
    restart = false;
    return asked;
}
