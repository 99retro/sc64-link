// MQTT: the Link's state for anything that speaks it (Home Assistant, Node-RED, a script).
// Off until a broker is set in the web interface. See mqtt.cpp for the topics.
#pragma once
#include <Arduino.h>

void mqtt_begin(const String &device_id);

// Call often from the main loop with the state to publish (JSON, see mqtt.cpp).
void mqtt_loop(const String &state);

// Settings and connection state for the web interface, as JSON. The password is never sent
// back, only whether there is one.
String mqtt_json();

struct MqttSettings {
    bool enabled, discovery;
    String host, user, base;
    uint16_t port;
};
MqttSettings mqtt_settings();

// New settings; an empty password keeps the one stored. Reconnects.
void mqtt_configure(const MqttSettings &settings, const String &password);

// A restart was asked for over MQTT (read once).
bool mqtt_restart_requested();
