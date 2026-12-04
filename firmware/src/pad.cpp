// The console's controllers, decided by the Link. The work is done on the console by
// n64/pad.S, which this puts in cart memory and has the menu's agent install; from here it
// is a mailbox in cart memory (layout in pad.S).
#include "pad.h"
#include <LittleFS.h>
#include "cart.h"
#include "pad_stub.h"

static const uint32_t MIRROR_BASE = 0x03800000, CB_OVERLAY = 0x800, CB_PAD = 0x40000, MAILBOX = CB_PAD + 0x1000;
static const uint32_t MB_CTRL = 0x00, MB_ACK = 0x04, MB_SITE = 0x18, MB_LIVE = 0x20, MB_LOCAL = 0x900, MB_BYTES = 0xA00;
static const uint32_t MB_READS = 0x08, MB_RING = 0x100, SLOT = 32, SLOTS = 64, SYNC = 0x100;
static const uint32_t RUN_PAD = 0x80000000 | CB_PAD, ACK = 0x600D0001, WATCH_MS = 5;

enum State { OFF, WAITING, ON };
static volatile State state;
static volatile uint8_t mask;
static uint32_t live[4];
static uint32_t rom[2], site, tries;                // the ROM in cart memory, and where its handler looks at MI_INTR

static bool write32(uint32_t offset, uint32_t value) {
    uint8_t word[4];
    put32(word, value);
    return cart_write(MIRROR_BASE + offset, word, 4);
}

// The code on the console hooks the game where libultra's exception handler looks at the
// pending interrupts: "lui s1, 0xA430; lw s1, 8(s1)". That is in the megabyte of the ROM the
// console loads at the game's entry point; where, is kept per ROM, because finding it means
// reading that megabyte (about a second, which a game that has just started does not have:
// the first time a game is played with this, it may have to be started twice).
static uint32_t find_site(const uint8_t *header) {
    static const uint8_t PAIR[8] = {0x3C, 0x11, 0xA4, 0x30, 0x8E, 0x31, 0x00, 0x08};
    char path[40];
    snprintf(path, sizeof path, "/pad/%08lX%08lX", (unsigned long)be32(header + 0x10), (unsigned long)be32(header + 0x14));
    uint8_t word[4];
    File known = LittleFS.open(path, "r");
    if (known && known.read(word, 4) == 4) return be32(word);
    const uint32_t CHUNK = 0x4000, FIRST = 0x1000, LAST = 0x101000;
    uint8_t *chunk = (uint8_t *)ps_malloc(CHUNK + 4);
    if (!chunk) return 0;
    uint32_t found = 0;
    for (uint32_t offset = FIRST; !found && offset < LAST; offset += CHUNK) {
        if (!cart_read(offset, chunk, CHUNK + 4)) break;        // four bytes into the next: the pair may straddle
        for (uint32_t i = 0; i < CHUNK; i += 4) {
            if (!memcmp(chunk + i, PAIR, 8)) found = be32(header + 8) + offset + i - FIRST;
        }
    }
    free(chunk);
    if (found) {
        LittleFS.mkdir("/pad");
        File keep = LittleFS.open(path, "w");
        put32(word, found);
        keep.write(word, 4);
        logf("pad: this game looks at its interrupts at %08lX", (unsigned long)found);
    }
    return found;
}

// The menu clears the request when it starts a game, and the agent only reads it once the
// game's video is up: so keep it standing until the code on the console says it is in.
static void watch_task(void *) {
    for (;; delay(WATCH_MS)) {
        if (state != WAITING || !cart_ready || !cart_take(100)) continue;
        uint8_t word[4], ack[4], header[0x18];
        bool ok = cart_read(MIRROR_BASE + MAILBOX + MB_ACK, ack, 4) && cart_read(MIRROR_BASE + CB_OVERLAY, word, 4) &&
                  cart_read(0, header, sizeof header);
        if (ok && (be32(header + 0x10) != rom[0] || be32(header + 0x14) != rom[1])) {    // another ROM
            rom[0] = be32(header + 0x10);
            rom[1] = be32(header + 0x14);
            site = tries = 0;
        }
        // (the menu has no checksum; a ROM still being loaded gets a few more looks)
        if (ok && !site && (rom[0] || rom[1]) && tries < 5 && ++tries && (site = find_site(header))) ok = write32(MAILBOX + MB_SITE, site);
        if (ok && be32(ack) == ACK) {
            ok = write32(CB_OVERLAY, 0);
            if (ok) state = ON;
            logf("pad: the console's controllers are the Link's (ports %X)", mask);
        } else if (ok && be32(word) != RUN_PAD) {
            // Cart memory is written 16 bits at a time: only from zero can the agent never
            // read a mix of two requests (and jump into it).
            // ponytail: a box drawn right now loses its place; the next one is fine
            ok = write32(CB_OVERLAY, be32(word) ? 0 : RUN_PAD);
        }
        cart_give(ok);
    }
}

void pad_begin() { xTaskCreate(watch_task, "pad", 4096, nullptr, 4, nullptr); }

void pad_start(uint8_t ports, bool sync, uint8_t local) {
    uint8_t *blank = (uint8_t *)ps_calloc(MB_BYTES, 1);
    if (!blank) return;
    state = OFF;
    mask = ports & 0x0F;
    memset(live, 0, sizeof live);
    rom[0] = rom[1] = site = 0;                     // (the mailbox is wiped below: look the game up again)
    bool ok = cart_take(2000);
    if (ok) {
        ok = cart_write(MIRROR_BASE + MAILBOX, blank, MB_BYTES) && cart_write(MIRROR_BASE + CB_PAD, PAD_STUB, sizeof PAD_STUB) &&
             write32(MAILBOX + MB_CTRL, mask | (sync ? SYNC | (local & mask) << 4 : 0));
        cart_give(ok);
    }
    free(blank);
    if (ok) state = WAITING;
}

bool pad_on() { return state == ON; }

bool pad_locals(uint32_t first, uint32_t *keys, uint32_t count) {
    uint8_t ring[SLOTS * 4];
    if (state == OFF || count > SLOTS || !cart_take(100)) return false;
    bool ok = cart_read(MIRROR_BASE + MAILBOX + MB_LOCAL, ring, sizeof ring);
    cart_give(ok);
    for (uint32_t i = 0; i < count; i++) keys[i] = be32(ring + (first + i) % SLOTS * 4);
    return ok;
}

bool pad_progress(uint32_t &reads, uint32_t &pad) {
    uint8_t box[8];
    if (state == OFF || !cart_take(100)) return false;
    bool ok = cart_read(MIRROR_BASE + MAILBOX + MB_READS, box, sizeof box);
    cart_give(ok);
    reads = be32(box);
    pad = be32(box + 4) == 0xFFFFFFFF ? 0 : be32(box + 4);
    return ok;
}

// A slot is written in one go and carries its read's number last: the console looks at the
// number first, so it never takes half a slot for a whole one.
bool pad_slots(uint32_t first, const uint32_t *keys, uint32_t count) {
    static uint8_t *run = (uint8_t *)ps_malloc(SLOTS * SLOT);
    if (!run || state == OFF || count > SLOTS || !cart_take(100)) return false;
    bool ok = true;
    while (ok && count) {
        uint32_t n = min(count, SLOTS - first % SLOTS);         // up to where the ring wraps
        memset(run, 0, n * SLOT);
        for (uint32_t i = 0; i < n; i++) {
            for (int port = 0; port < 4; port++) put32(run + i * SLOT + port * 4, keys[i * 4 + port]);
            put32(run + i * SLOT + 16, first + i);
        }
        ok = cart_write(MIRROR_BASE + MAILBOX + MB_RING + first % SLOTS * SLOT, run, n * SLOT);
        first += n;
        keys += n * 4;
        count -= n;
    }
    cart_give(ok);
    return ok;
}

void pad_stop() {
    bool was_waiting = state == WAITING;
    state = OFF;
    if (!cart_take(2000)) return;
    bool ok = write32(MAILBOX + MB_CTRL, 0);
    if (was_waiting) ok = ok && write32(CB_OVERLAY, 0);
    cart_give(ok);
}

void pad_keys(int port, uint32_t keys) {
    if (port < 0 || port > 3 || state == OFF || !cart_take(500)) return;
    live[port] = keys;
    cart_give(write32(MAILBOX + MB_LIVE + port * 4, keys));
}

String pad_json() {
    uint8_t box[0x14] = {};
    bool ok = state != OFF && cart_take(500);
    if (ok) cart_give(ok = cart_read(MIRROR_BASE + MAILBOX, box, sizeof box));
    char text[160];
    snprintf(text, sizeof text, "{\"state\":\"%s\",\"mask\":%u,\"reads\":%lu,\"pad\":\"%08lX\",\"us\":%lu,\"hook\":\"%08lX\"}",
             state == ON ? "on" : state == WAITING ? "waiting" : "off", mask, (unsigned long)be32(box + 8),
             (unsigned long)be32(box + 0x0C), (unsigned long)(be32(box + 0x10) * 64ULL / 3000),     // 46.875 MHz ticks
             (unsigned long)site);
    return text;
}
