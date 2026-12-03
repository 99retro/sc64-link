// RetroAchievements on the Link (see ra.cpp).
#pragma once
#include <Arduino.h>

void ra_begin();

// Log in with a password (exchanged for a token, which is what gets stored) or a token.
void ra_login(const String &user, const String &password, const String &token);
void ra_logout();

// Off by default. While off the Link keeps the agent idle (empty range list), so it adds no
// cartridge traffic to the game; the choice is remembered.
void ra_enable(bool on);

// Multi-line, human readable state for the status page.
String ra_status();

// Debug aid: follow the 32-bit value at a RetroAchievements address across the frames the
// Link evaluates; the status then shows its value, every bit seen set and how often it
// changed. Calling it again starts over. 0xFFFFFFFF stops.
void ra_watch(uint32_t address);
