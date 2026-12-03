// JSON by hand: the few answers the web interface needs do not justify a library.
#pragma once
#include <Arduino.h>

// A JSON string literal, quotes included.
inline String json(const String &text) {
    String out = "\"";
    for (unsigned i = 0; i < text.length(); i++) {
        char c = text[i];
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else if ((uint8_t)c < 0x20) {
            out += ' ';
        } else {
            out += c;
        }
    }
    return out + "\"";
}

// Without this a string literal would pick the bool overload below (pointer to bool).
inline String json(const char *text) { return json(String(text)); }

inline String json(bool value) { return value ? "true" : "false"; }
