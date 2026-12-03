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

// Draw a box with this title over the running game, the way an unlock is announced. For
// trying the overlay out without earning anything. text: its last line (the game's name when
// empty). as_unlock: under the headline an unlock gets, instead of "SC64 LINK".
void ra_popup(const String &title, const String &text = "", bool as_unlock = false);

// First line of the box that announces an unlock: your own (at most 33 characters, ASCII),
// or empty for the standard one in the language of the TV side (see popup_language).
// Remembered.
void ra_label(const String &label);

// For the menu on the console (N64FlashcartMenu fork, usb_comm.c):
//   status: enabled|user|login|game|unlocked|total|items   (login: 0 idle or done, 1 in progress, 2 failed)
//   items:  first|unlocked<TAB>points<TAB>title<TAB>description|...   of the last game tracked
String ra_menu_status();
String ra_menu_items(int first, int count);

// For the web interface (JSON): the state, and the achievements of the last game tracked.
String ra_json();
String ra_achievements_json();

// Leave the running game for the cartridge's menu, as the console's reset button would. Needs
// the agent in the game (menu revision 5 or newer). Empty when the request was handed to the
// agent, else the reason it was not. The menu is up a few seconds later.
String ra_leave_game();

// Address of the icon of the game being followed, or of the badge of the last unlock.
String ra_image_url(bool badge);

// How many achievements unlocked since the Link started, and the last one as an event
// (JSON), for whoever announces them elsewhere (mqtt.cpp).
uint32_t ra_unlock_count();
String ra_unlock_json();
