// Copies of game saves in the owner's Google Drive. See drive.cpp.
#pragma once
#include <Arduino.h>

void drive_begin(const String &relay);          // where Google's sign-in is asked for: https://host of a relay (relay/worker.js)
void drive_connect();                           // ask Google for a code; the owner types it at the address given
void drive_disconnect();                        // forget the account (the files stay in the Drive)
void drive_changed();                           // a save copy changed: send it when there is a moment
// {"state":"off|asking|code|on|error","code","url","account","folder","last","sent","error"}:
// code and url while the owner has to type the code; last is when a copy last went up.
String drive_json();
// The same for the menu's screen on the TV: "state|code|address|account|last", state 0 off,
// 1 asking for a code, 2 the code is to be typed (or its address scanned), 3 connected, 4 failed.
String drive_menu();
