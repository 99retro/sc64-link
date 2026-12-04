// The console as a player of an emulator netplay game (mupen64plus's protocol, the one RMG
// speaks), through a netplay server that lets a console set the pace. See docs/online-play.md.
#pragma once
#include <Arduino.h>

void netplay_begin();
// Create a room on the server's lobby and wait in it. md5: of the ROM, as the emulators
// compute it (upper case hex); path: the same ROM on the SD card. ahead: how many controller
// reads ahead of the console the buttons are fixed, which is the delay of its own controller.
void netplay_host(const String &server, uint16_t port, const String &room, const String &name, const String &md5,
                  const String &path, int ahead);
// Or join the room of that name, made by a player on an emulator, who then starts the game.
// The console takes their save for the game (the cartridge's own is overwritten in memory).
void netplay_join(const String &server, uint16_t port, const String &room, const String &name, const String &md5,
                  const String &path, int ahead);
// Or join a room on an SC64 Link by its code, through the relay the Link opened it on
// (wss://host): console against console. The console is then a player like an emulator: the
// room's owner sets the pace and fixes everyone's buttons.
void netplay_join_code(const String &relay, const String &code, const String &name, const String &md5, const String &path, int ahead);
String netplay_menu();                          // for the menu's screen, see netplay.cpp
void netplay_start();                           // host only: everybody is in, start the game here and on the emulators
void netplay_stop();
// {"state":"off|opening|room|starting|playing|error","host","progress","server","room","players":[names],
//  "reads","fetched","ahead","stalls","stalled_ms","error"}: progress is of reading the ROM for
//  its MD5 (md5 may be left empty), stalls counts the times the game had to wait for buttons.
String netplay_json();
bool netplay_playing();
// The MD5 of a ROM on the SD card, as emulators name it. Read through the menu: about half a
// minute for 12 MiB the first time, kept per file after that.
int netplay_md5_progress();                     // percent, while netplay_rom_md5 is reading
bool netplay_rom_md5(const String &path, String &hash);                         // a game is on: the cart must stay free for it
