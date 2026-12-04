// The netplay server inside the Link (see server.cpp): play over the local network with
// nothing else running. Emulators find it by themselves; a second console joins by address.
#pragma once
#include <Arduino.h>

void server_begin();
// The console is ready to play this ROM (path on the SD card, MD5 as emulators name it) with
// whoever comes. ahead: how many controller reads ahead the other players' buttons are fixed.
// relay: "" for this network only, or where the relay is (wss://host): players anywhere then
// come in with the room code it gives ("code" in the state), through sc64-link-join.
void server_arm(const String &path, const String &md5, const String &room, int ahead, const String &relay = "");
void server_start();                            // the console's own room: start with who is in
void server_stop();
bool server_playing();
// {"state":"off|waiting|room|playing","host","room","game","players":[names],"me","reads","ahead",
//  "stalls","stalled_ms","relay":"off|connecting|on","code","direct":players not through the relay's room,"straight":of them, with no TURN server between,"error"}
String server_json();
// The same for the menu's screen on the TV: "state|code|player 1|player 2|player 3|player 4",
// state 0 no room, 2 the room is being opened on the relay, 3 room open, 4 playing.
String server_menu();
