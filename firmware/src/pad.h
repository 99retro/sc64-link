// The console's controllers, decided by the Link (see n64/pad.S).
#pragma once
#include <Arduino.h>

void pad_begin();
// Take over the ports in mask (bit 0: port 1); the other ports read as empty. Takes hold in
// the game that is running, or else in the next one started, from its first look at the
// controllers on. Needs the agent in the game (menu revision 5 or newer) and a game built
// on libultra (nearly all are); "hook" in the state is 0 for one that is not.
// sync: for play over a network (netplay.cpp). The game then takes the buttons of its n-th
// controller read from what pad_slots() gave for read n, and waits until they are there.
// local: of the ports played in sync, the ones that keep their own pad (no delay for whoever
// holds it); what it said at each read is to be had from pad_locals().
void pad_start(uint8_t mask, bool sync = false, uint8_t local = 0);
bool pad_on();                                  // the code on the console has answered
// How many controller reads were answered, and what the pad in port 1 said at the last one
// (0 for no pad).
bool pad_progress(uint32_t &reads, uint32_t &pad);
// The buttons of the four ports for the reads first..first + count - 1: 4 words per read, as
// the controller sends them.
bool pad_slots(uint32_t first, const uint32_t *keys, uint32_t count);
// What the local port's pad said at the reads first..first + count - 1 (reads already
// answered, at most 64 back).
bool pad_locals(uint32_t first, uint32_t *keys, uint32_t count);
void pad_stop();                                // the game has its own controllers back
// What a port (0-3) holds down from now on, as a controller sends it:
// buttons << 16 | (X & 0xFF) << 8 | (Y & 0xFF); A is the top bit.
void pad_keys(int port, uint32_t keys);
// {"state":"off|waiting|on","mask","reads","pad","us","hook"}: reads answered so far, what the pad
// in port 1 said at the last one, and how long answering it held the console up.
String pad_json();
