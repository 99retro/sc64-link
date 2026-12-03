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
