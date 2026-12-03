// The "achievement unlocked" box drawn over the running game (see popup.cpp).
#pragma once
#include <Arduino.h>

void popup_begin();

// The language of the headline used when a box is queued with none of its own: one of
// "en", "pt", "es", "fr", "de", "it", "ja", "zh". False (and nothing changes) for any other.
bool popup_language(const char *language);
// That headline as text (UTF-8), for showing it somewhere else.
const char *popup_default_headline();
// Whether a headline is one of those defaults in any language (a stored copy of one is not
// a choice of the user's and should follow the language).
bool popup_is_default_headline(const char *headline);

// Queue a box: a badge (PNG at image_url, may be empty) and three lines of text. It slides
// up from the bottom of the screen, stays a few seconds and slides back. draws: the agent
// in this game can draw; vi_status/vi_width: the console's video mode as of the last
// snapshot. Returns at once; the work happens on the popup's own task.
void popup_show(const String &headline, const String &title, const String &text, const String &image_url, bool draws,
                uint32_t vi_status, uint32_t vi_width);

// Take it down now and forget the ones waiting (the game closed, RetroAchievements is off).
void popup_clear();
