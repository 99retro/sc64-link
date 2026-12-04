// What the rest of the firmware may do with the cart (implemented in main.cpp).
#pragma once
#include <Arduino.h>

extern const char *const LINK_VERSION;
extern volatile bool cart_ready;

void logf(const char *fmt, ...);

// Exclusive use of the cart's command stream. cart_take() waits up to wait_ms for it and
// resynchronises the stream if someone left it in an unknown state; pass ok = false to
// cart_give() when a command failed so the next user resynchronises.
bool cart_take(uint32_t wait_ms);
void cart_give(bool ok = true);

// Cart memory space (see SummerCart64 docs/01_memory_map.md). Only between take and give.
bool cart_read(uint32_t address, uint8_t *dst, uint32_t length);
bool cart_write(uint32_t address, const uint8_t *src, uint32_t length);   // up to 4084 bytes

// The menu is what the console runs, and it answers the Link.
bool menu_up();
// Have the menu on the console start a game from the SD card. False when the menu is not
// the one running or did not take it.
bool menu_launch(const String &path);
// Part of a file on the SD card, read by the menu: got bytes of it, and the file's size.
bool menu_read(const String &path, uint32_t offset, uint8_t *dst, uint32_t want, uint32_t &got, uint32_t &size);

// Cart memory and the console are big-endian.
inline uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
inline void put32(uint8_t *p, uint32_t v) {
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}
