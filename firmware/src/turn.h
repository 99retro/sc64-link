// A TURN client (RFC 8656 over UDP, long-term credentials), as much of one as online play
// needs: one allocation, a few peers, datagrams both ways. See turn.cpp.
#pragma once
#include <Arduino.h>

// An address travels as six bytes: IPv4, then the port, both as on the wire.
void turn_start(const String &server, const String &username, const String &credential);   // "host:port"
void turn_stop();
bool turn_ready(uint8_t relayed[6]);                    // allocated: where peers reach this side
void turn_permit(const uint8_t peer[6]);                // let this peer in, and keep letting it
void turn_forget(const uint8_t peer[6]);
void turn_send(const uint8_t peer[6], const uint8_t *data, size_t length);
// One datagram from a peer: its length, 0 when there is none. Call it often: the upkeep of the
// allocation (answers, repeats, refreshes) is done here, when nothing is waiting.
int turn_receive(uint8_t peer[6], uint8_t *into, size_t room);
