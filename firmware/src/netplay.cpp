// The console as a player of an emulator netplay game. The protocol is mupen64plus's
// (src/main/netplay.c) against gopher64-netplay-server: a lobby over a WebSocket, then per
// game a TCP connection for the registration, settings and saves, and UDP for the buttons.
// The game counts controller reads; everyone applies the buttons the server fixed for read
// n at read n. On the console n/pad.S does that, fed from here through pad_slots().
//
// The server has to be one where the console sets the pace (docs/online-play.md): a console
// cannot run faster to catch up with the others.
#include "netplay.h"
#include <LittleFS.h>
#include <MD5Builder.h>
#include <WiFi.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <esp_crt_bundle.h>
#include <esp_transport.h>
#include <esp_transport_ssl.h>
#include <esp_transport_tcp.h>
#include <esp_transport_ws.h>
#include "cart.h"
#include "json.h"
#include "pad.h"
#include "turn.h"

static const int NETPLAY_VERSION = 17;          // the lobby's protocol (RMG 0.9, server 1.0.39)
static const uint32_t EEPROM = 0x05002000;      // cart memory: where the cartridge's EEPROM is kept
static const int WINDOW = 256;                  // reads kept, a power of two

enum State { OFF, OPENING, ROOM, STARTING, PLAYING, FAILED };
static volatile State state;
static volatile bool want_open, want_start, want_stop;
static volatile int progress;                   // of reading the ROM for its MD5, in percent
static String server, room, player, md5, path, error, names[4];
static uint16_t lobby_port, game_port;
static int ahead, lobby = -1, tcp = -1, udp = -1;
static uint32_t reg, reads, fetched, written, (*keys)[4], *run;   // (the tables are in PSRAM)   // reads below fetched are fixed, below written are on the console
static uint32_t told;                           // reads below this: the server knows what the console's pad held
static uint32_t stalls, stalled_ms;             // times the game had to wait for buttons, and for how long in all
static uint8_t me;                              // the console's player number (0: player 1)
static bool joined;                             // in someone else's room: they start the game, and own settings and saves
static volatile bool begun;                     // the room's owner started the game
static SemaphoreHandle_t lock;                  // guards the strings above
// In someone else's room the console is a player like the others: its own buttons are what
// the server fixed for each read, not what its pad holds at that moment (the room's owner is
// ahead of it and has already played those reads). Its pad is told as "what I hold now".
static bool follower;

// A room joined by its code (netplay_join_code): no sockets of the server's. The lobby, the
// game's stream and its datagrams travel through the relay's room, as sc64-link-join carries
// them for an emulator (join/main.go, and server.cpp for the room's end of it); the datagrams
// take the shorter ways when they work, over TURN or straight.
static bool via_relay;
static String code;                             // the room's
static esp_transport_handle_t relay, relay_under;
static const size_t RELAY_MESSAGE = 20000, STREAM = 16 * 1024, DGRAMS = 64;
struct Dgram {
    uint8_t length, bytes[255];                 // (as long as the length byte in front of it can say)
};
static uint8_t *relay_in, *relay_out, *stream_in, *packet;      // (PSRAM)
static Dgram *dgrams;
static size_t stream_have, dgram_first, dgram_count;
static String lobby_in[6];
static size_t lobby_count;
static uint32_t stream_patience = 5000;         // ms to wait for the game's stream
static struct {                                 // the room's owner, by the shorter ways
    uint8_t at[6], tries[2][6], straight[6], theirs[8], mine[8];
    bool known, can_try, hears, hears_straight, told;
    uint32_t heard, heard_straight, probed;
} owner;

static void fail(const String &why) {
    xSemaphoreTake(lock, portMAX_DELAY);
    error = why;
    xSemaphoreGive(lock);
    state = FAILED;
    logf("netplay: %s", why.c_str());
}

// ---------------------------------------------------------------- sockets

static int open_socket(int type, uint16_t port, uint32_t timeout_ms) {
    IPAddress address;
    if (!WiFi.hostByName(server.c_str(), address)) return -1;
    int fd = socket(AF_INET, type, 0);
    if (fd < 0) return -1;
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = (uint32_t)address;
    timeval tv = {(long)(timeout_ms / 1000), (long)(timeout_ms % 1000 * 1000)};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    int on = 1;
    if (type == SOCK_STREAM) setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    if (connect(fd, (sockaddr *)&to, sizeof to) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool send_all(int fd, const void *data, size_t length) {
    const uint8_t *p = (const uint8_t *)data;
    while (length) {
        int n = send(fd, p, length, 0);
        if (n <= 0) return false;
        p += n;
        length -= n;
    }
    return true;
}

static bool recv_all(int fd, void *data, size_t length) {
    uint8_t *p = (uint8_t *)data;
    while (length) {
        int n = recv(fd, p, length, 0);
        if (n <= 0) return false;
        p += n;
        length -= n;
    }
    return true;
}

static void relay_close();

static void close_all() {
    for (int *fd : {&lobby, &tcp, &udp}) {
        if (*fd >= 0) close(*fd);
        *fd = -1;
    }
    relay_close();
}

// ---------------------------------------------------------------- the relay's room

static String text_in(const String &text, const char *key) {      // the string value of "key"
    int at = text.indexOf(String("\"") + key + "\"");
    at = at < 0 ? -1 : text.indexOf('"', text.indexOf(':', at));
    int end = at < 0 ? -1 : text.indexOf('"', at + 1);
    return end < 0 ? String() : text.substring(at + 1, end);
}

static bool heard_lately(uint32_t when) { return when && millis() - when < 3000; }

static bool relay_send(char kind, const void *data, size_t length) {
    if (!relay || length + 1 > RELAY_MESSAGE) return false;
    relay_out[0] = kind;
    memcpy(relay_out + 1, data, length);
    return esp_transport_ws_send_raw(relay, (ws_transport_opcodes_t)(WS_TRANSPORT_OPCODES_BINARY | WS_TRANSPORT_OPCODES_FIN), (const char *)relay_out,
                                     length + 1, 5000) >= 0;
}

static bool relay_say(const char *word) {
    char text[8];
    strlcpy(text, word, sizeof text);           // (from a buffer of ours: the transport masks in place)
    return esp_transport_ws_send_raw(relay, (ws_transport_opcodes_t)(WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN), text, strlen(text), 3000) >= 0;
}

static void relay_close() {
    if (relay) {
        esp_transport_close(relay);
        esp_transport_destroy(relay);
        esp_transport_destroy(relay_under);
        turn_stop();
    }
    relay = relay_under = nullptr;
}

// Datagrams from the room's owner, each behind its length, by any way.
static void batch_in(const uint8_t *body, int n) {
    for (int at = 0; at < n && at + 1 + body[at] <= n; at += 1 + body[at]) {
        const uint8_t *d = body + at + 1;
        uint8_t length = body[at];
        if (length >= 2 && d[0] == 0xC6) {                  // how the owner hears this side
            owner.hears = d[1] & 1;
            owner.hears_straight = d[1] & 2;
        } else if (length && d[0] != 0xC5 && length <= sizeof dgrams->bytes) {     // (0xC5: its clock, for emulators)
            if (dgram_count == DGRAMS) {                    // full: the oldest goes
                dgram_first = (dgram_first + 1) % DGRAMS;
                dgram_count--;
            }
            Dgram &slot = dgrams[(dgram_first + dgram_count++) % DGRAMS];
            slot.length = length;
            memcpy(slot.bytes, d, length);
        }
    }
}

// The shorter ways: what came by them, this side's addresses to the owner once there are
// any, and a probe twice a second (the first ones open the ways).
static void shorter_ways() {
    uint8_t from[6], all[26];
    bool is_straight = false;
    uint32_t now = millis() ? millis() : 1;
    for (int n; (n = turn_receive(from, packet, 1500, is_straight)) > 0;) {
        if (is_straight && n > 8 && !memcmp(packet, owner.mine, 8)) {
            memcpy(owner.straight, from, 6);
            owner.heard_straight = now;
            batch_in(packet + 8, n - 8);
        } else if (!is_straight && owner.known && !memcmp(from, owner.at, 6)) {
            owner.heard = now;
            batch_in(packet, n);
        }
    }
    if (!turn_ready(all)) return;
    if (!owner.told) {
        turn_own(all + 6, all + 12);
        memcpy(all + 18, owner.mine, 8);
        owner.told = relay_send('a', all, sizeof all);
    }
    if (!owner.known || now - owner.probed < 500) return;
    owner.probed = now;
    uint8_t probe[11] = {};
    memcpy(probe, owner.theirs, 8);
    probe[8] = 2;
    probe[9] = 0xC6;
    probe[10] = heard_lately(owner.heard) | heard_lately(owner.heard_straight) << 1;
    turn_send(owner.at, probe + 8, 3);
    if (!owner.can_try) return;
    turn_direct(owner.tries[0], probe, sizeof probe);
    turn_direct(owner.tries[1], probe, sizeof probe);
    if (owner.heard_straight && memcmp(owner.straight, owner.tries[0], 6) && memcmp(owner.straight, owner.tries[1], 6)) turn_direct(owner.straight, probe, sizeof probe);
}

// One message of the room, if one comes within wait_ms, into where it belongs. False: the
// room is gone.
static bool relay_pump(int wait_ms) {
    shorter_ways();
    if (esp_transport_poll_read(relay, wait_ms) <= 0) return true;
    int n = esp_transport_read(relay, (char *)relay_in, RELAY_MESSAGE, 5000);
    if (n <= 0) return n == 0;                              // (readable, but not yet a whole TLS record)
    int whole = esp_transport_ws_get_read_payload_len(relay);
    ws_transport_opcodes_t kind = esp_transport_ws_get_read_opcode(relay);
    while (n < whole && whole <= (int)RELAY_MESSAGE) {
        int more = esp_transport_read(relay, (char *)relay_in + n, whole - n, 5000);
        if (more <= 0) return false;
        n += more;
    }
    if (kind == WS_TRANSPORT_OPCODES_CLOSE || whole > (int)RELAY_MESSAGE) return false;
    if (kind == WS_TRANSPORT_OPCODES_PING) esp_transport_ws_send_raw(relay, (ws_transport_opcodes_t)(WS_TRANSPORT_OPCODES_PONG | WS_TRANSPORT_OPCODES_FIN), (const char *)relay_in, n, 1000);
    if (kind == WS_TRANSPORT_OPCODES_TEXT) {                // the relay's own words: the pass to a TURN server
        String words((const char *)relay_in, n);
        if (text_in(words, "relay") == "turn" && text_in(words, "username").length()) {
            turn_start(text_in(words, "server"), text_in(words, "username"), text_in(words, "credential"));
        }
    } else if (kind == WS_TRANSPORT_OPCODES_BINARY && n >= 1) {
        const uint8_t *body = relay_in + 1;
        n -= 1;
        switch (relay_in[0]) {
            case 'l':
                if (lobby_count < 6) lobby_in[lobby_count++] = String((const char *)body, n);
                break;
            case 't':
                if (stream_have + n <= STREAM) {
                    memcpy(stream_in + stream_have, body, n);
                    stream_have += n;
                }
                break;
            case 'u':
                batch_in(body, n);
                break;
            case 'a':                                       // where the owner is, by the shorter ways
                if (n < 6) break;
                if (owner.known) turn_forget(owner.at);
                memcpy(owner.at, body, 6);
                owner.known = true;
                owner.can_try = n >= 26;
                if (owner.can_try) {
                    memcpy(owner.tries, body + 6, 12);
                    memcpy(owner.theirs, body + 18, 8);
                }
                owner.hears = owner.hears_straight = false;
                owner.heard = owner.heard_straight = 0;
                turn_permit(owner.at);
                break;
        }
    }
    return true;
}

static bool relay_open() {
    if (!relay_in) {
        relay_in = (uint8_t *)ps_malloc(RELAY_MESSAGE);
        relay_out = (uint8_t *)ps_malloc(RELAY_MESSAGE);
        stream_in = (uint8_t *)ps_malloc(STREAM);
        packet = (uint8_t *)ps_malloc(1500);
        dgrams = (Dgram *)ps_malloc(DGRAMS * sizeof *dgrams);
    }
    stream_have = dgram_first = dgram_count = lobby_count = 0;
    memset(&owner, 0, sizeof owner);
    esp_fill_random(owner.mine, sizeof owner.mine);
    String url = server.substring(server.indexOf("://") + 3), room_path = "/join/" + code;
    bool tls = server.startsWith("wss://");
    int slash = url.indexOf('/');
    if (slash >= 0) url = url.substring(0, slash);
    int colon = url.indexOf(':');
    String host_name = colon < 0 ? url : url.substring(0, colon);
    relay_under = tls ? esp_transport_ssl_init() : esp_transport_tcp_init();
    if (tls) esp_transport_ssl_crt_bundle_attach(relay_under, esp_crt_bundle_attach);
    relay = esp_transport_ws_init(relay_under);
    esp_transport_ws_set_path(relay, room_path.c_str());
    if (esp_transport_connect(relay, host_name.c_str(), colon < 0 ? (tls ? 443 : 80) : url.substring(colon + 1).toInt(), 8000) < 0) {
        relay_close();
        return false;
    }
    int on = 1;
    setsockopt(esp_transport_get_socket(relay), IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    relay_say("turn");                                      // a pass to a TURN server, if this relay gives them
    return true;
}

// ---------------------------------------------------------------- the three channels, by sockets or by the room

static void dgram_send(const uint8_t *data, uint8_t length) {
    if (!via_relay) {
        send(udp, data, length, 0);
        return;
    }
    uint8_t out[9 + 255];
    memcpy(out, owner.theirs, 8);
    out[8] = length;
    memcpy(out + 9, data, length);
    if (owner.hears_straight && heard_lately(owner.heard_straight)) turn_direct(owner.straight, out, 9 + length);
    else if (owner.known && owner.hears && heard_lately(owner.heard) && turn_ready(nullptr)) turn_send(owner.at, out + 8, 1 + length);
    else relay_send('u', out + 8, 1 + length);
}

// One datagram, if there is one (within a few milliseconds): its length, else -1.
static int dgram_recv(uint8_t *into, size_t room) {
    if (!via_relay) return recv(udp, into, room, 0);
    if (!dgram_count && !relay_pump(4)) return -1;
    if (!dgram_count) return -1;
    Dgram &slot = dgrams[dgram_first];
    dgram_first = (dgram_first + 1) % DGRAMS;
    dgram_count--;
    int n = min((size_t)slot.length, room);
    memcpy(into, slot.bytes, n);
    return n;
}

static bool send_all(int fd, const void *data, size_t length);
static bool recv_all(int fd, void *data, size_t length);

static bool stream_send(const void *data, size_t length) { return via_relay ? relay_send('t', data, length) : send_all(tcp, data, length); }

static bool stream_recv(void *data, size_t length) {
    if (!via_relay) return recv_all(tcp, data, length);
    for (uint32_t start = millis(); stream_have < length;) {
        if (millis() - start > stream_patience || want_stop || !relay_pump(50)) return false;
    }
    memcpy(data, stream_in, length);
    stream_have -= length;
    memmove(stream_in, stream_in + length, stream_have);
    return true;
}

// ---------------------------------------------------------------- the lobby: JSON over a WebSocket
// ponytail: text frames under 64 KiB, one at a time, which is all this lobby sends.

static bool ws_open() {
    lobby = open_socket(SOCK_STREAM, lobby_port, 5000);
    if (lobby < 0) return false;
    String hello = "GET / HTTP/1.1\r\nHost: " + server + ":" + String(lobby_port) +
                   "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: c2M2NC1saW5rLW5ldHBsYQ==\r\n"   // (any 16 bytes in base64)
                   "Sec-WebSocket-Version: 13\r\n\r\n";
    if (!send_all(lobby, hello.c_str(), hello.length())) return false;
    String answer;
    char c;
    while (!answer.endsWith("\r\n\r\n") && answer.length() < 1024) {
        if (recv(lobby, &c, 1, 0) != 1) return false;
        answer += c;
    }
    return answer.indexOf(" 101 ") > 0;
}

static bool ws_frame(uint8_t opcode, const uint8_t *data, size_t length) {
    uint8_t head[8] = {(uint8_t)(0x80 | opcode)}, mask[4];
    size_t n = 2;
    if (length < 126) {
        head[1] = 0x80 | length;
    } else {
        head[1] = 0x80 | 126;
        head[2] = length >> 8;
        head[3] = length;
        n = 4;
    }
    esp_fill_random(mask, 4);
    memcpy(head + n, mask, 4);
    uint8_t *masked = (uint8_t *)malloc(length + 1);
    if (!masked) return false;
    for (size_t i = 0; i < length; i++) masked[i] = data[i] ^ mask[i & 3];
    bool ok = send_all(lobby, head, n + 4) && send_all(lobby, masked, length);
    free(masked);
    return ok;
}

// The next text message, pings answered on the way. False on a timeout or a closed socket.
static bool ws_text(String &text) {
    for (;;) {
        uint8_t head[2], more[8];
        if (!recv_all(lobby, head, 2)) return false;
        size_t length = head[1] & 0x7F;
        if (length == 126) {
            if (!recv_all(lobby, more, 2)) return false;
            length = more[0] << 8 | more[1];
        } else if (length == 127) {
            return false;
        }
        char *body = (char *)malloc(length + 1);
        if (!body || !recv_all(lobby, body, length)) {
            free(body);
            return false;
        }
        body[length] = 0;
        uint8_t opcode = head[0] & 0x0F;
        if (opcode == 1) text = body;
        if (opcode == 9) ws_frame(10, (const uint8_t *)body, length);
        free(body);
        if (opcode == 1) return true;
        if (opcode == 8) return false;
    }
}

// The next lobby message, from the socket or from the room.
static bool lobby_text(String &text) {
    if (!via_relay) return ws_text(text);
    for (uint32_t start = millis(); !lobby_count;) {
        if (millis() - start > 5000 || !relay_pump(50)) return false;
    }
    text = lobby_in[0];
    for (size_t i = 1; i < lobby_count; i++) lobby_in[i - 1] = lobby_in[i];
    lobby_in[--lobby_count] = "";
    return true;
}

// The number after "key": in a JSON text the server wrote (no spaces), or fallback.
static long number_in(const String &text, const char *key, long fallback) {
    int at = text.indexOf(String("\"") + key + "\":");
    return at < 0 ? fallback : atol(text.c_str() + at + strlen(key) + 3);
}

// One request and its reply. more: further members, starting with a comma.
static bool ask(const char *kind, const String &more, String &reply) {
    String request = String("{\"type\":\"request_") + kind + "\",\"player_name\":" + json(player) +
                     ",\"emulator\":\"sc64-link\",\"client_sha\":\"\",\"netplay_version\":" + String(NETPLAY_VERSION) + more + "}";
    if (via_relay ? !relay_send('l', request.c_str(), request.length()) : !ws_frame(1, (const uint8_t *)request.c_str(), request.length())) return false;
    String wanted = String("\"type\":\"reply_") + kind + "\"";
    for (int i = 0; i < 20; i++) {              // other players' news may come first
        if (!lobby_text(reply)) return false;
        if (reply.indexOf("\"type\":\"reply_begin_game\"") >= 0 && number_in(reply, "accept", -1) == 0) begun = true;
        if (reply.indexOf(wanted) >= 0) return true;
    }
    return false;
}

static void read_names(const String &reply) {
    int at = reply.indexOf("\"player_names\":[");
    if (at < 0) return;
    at += 16;
    xSemaphoreTake(lock, portMAX_DELAY);
    for (int i = 0; i < 4; i++) {
        int open = reply.indexOf('"', at), shut = reply.indexOf('"', open + 1);
        if (open < 0 || shut < 0) break;
        names[i] = reply.substring(open + 1, shut);
        at = shut + 1;
    }
    xSemaphoreGive(lock);
}

// ---------------------------------------------------------------- the game

static uint32_t wire(uint32_t pad) { return __builtin_bswap32(pad); }   // the emulators send it as their own (little-endian) word

static bool send_save(const char *name, const uint8_t *data, uint32_t length) {
    uint8_t head[12] = {1};
    size_t n = 1 + strlen(name) + 1;
    memcpy(head + 1, name, n - 1);
    put32(head + n, length);
    static const uint8_t zeros[1024] = {};
    if (!stream_send(head, n + 4)) return false;
    for (uint32_t done = 0; done < length;) {
        uint32_t k = min(length - done, (uint32_t)sizeof zeros);
        if (!stream_send(data ? data + done : zeros, k)) return false;
        done += k;
    }
    return true;
}

// Registration, the settings and the saves player 1 owes the others, and the UDP socket.
static bool join_game() {
    if (!via_relay) {
        tcp = open_socket(SOCK_STREAM, game_port, 5000);
        udp = open_socket(SOCK_DGRAM, game_port, 5);
        if (tcp < 0 || udp < 0) return false;
    }
    stream_patience = 5000;
    reg = esp_random();
    uint8_t hello[8] = {5, me, 1, 0}, answer[2];            // register: our player, no pak, not raw
    put32(hello + 4, reg);
    if (!stream_send(hello, 8) || !stream_recv(answer, 2) || answer[0] != 1) return false;
    const size_t EEPROM_BYTES = 0x800;
    static uint8_t *eeprom = (uint8_t *)ps_malloc(EEPROM_BYTES);
    if (!eeprom) return false;
    if (me != 0) {
        // Player 1 is someone else: theirs are the settings (which a console cannot follow,
        // but one of them it can check) and the save, which goes into the cartridge's EEPROM
        // so that the game here starts from the same state as theirs.
        timeval patient = {120, 0};                         // they may still be starting their emulator
        if (!via_relay) setsockopt(tcp, SOL_SOCKET, SO_RCVTIMEO, &patient, sizeof patient);
        stream_patience = 120000;
        uint8_t ask_settings = 4, theirs[24];
        if (!stream_send(&ask_settings, 1) || !stream_recv(theirs, sizeof theirs)) return false;
        if (be32(theirs + 8) == 0) logf("netplay: player 1 plays with the Expansion Pak, this console without: it may not stay in step");
        if (!stream_send("\x02" "eep", 5) || !stream_recv(eeprom, EEPROM_BYTES)) return false;
        bool blank = true;                                  // all zeros is how "no save" travels: emulators then start
        for (size_t i = 0; i < EEPROM_BYTES; i++) blank = blank && !eeprom[i];   // from an erased EEPROM, and so must the cartridge
        if (blank) memset(eeprom, 0xFF, EEPROM_BYTES);
        bool stored = cart_take(2000);
        if (stored) cart_give(stored = cart_write(EEPROM, eeprom, EEPROM_BYTES));
        return stored;
    }
    // Settings, resolved the way an emulator's player 1 would: 2 counts per op, no Expansion
    // Pak (a cartridge cannot add one), SI DMA 0x900, dynamic recompiler, compiled jumps.
    uint8_t settings[25] = {3};
    const uint32_t values[6] = {2, 0, 1, 0x900, 2, 0};
    for (int i = 0; i < 6; i++) put32(settings + 1 + i * 4, values[i]);
    bool ok = cart_take(2000);
    if (ok) cart_give(ok = cart_read(EEPROM, eeprom, EEPROM_BYTES));
    return ok && stream_send(settings, sizeof settings) && send_save("mpk", nullptr, 0x20000) &&
           send_save("eep", eeprom, EEPROM_BYTES) && send_save("fla", nullptr, 0x20000) && send_save("sra", nullptr, 0x8000);
}

// The console's own pad is not delayed: the game takes it as it is, and here the server is
// told what it held at each read answered so far, for the other players to apply at theirs.
// Sent again until the server says it back (see take()).
static void tell(uint32_t answered) {
    uint32_t held[16], n = min(answered - told, (uint32_t)16);
    if (!n || !pad_locals(told, held, n)) return;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t out[11] = {0, me};
        put32(out + 2, told + i);
        put32(out + 6, wire(held[i]));
        out[10] = 1;
        dgram_send(out, sizeof out);
    }
}

// A follower's part: what its pad holds now, and how far its game is (the room's owner waits
// for a console that falls behind). Said when it changes, and a few dozen times a second.
static void tell_now(uint32_t pad) {
    static uint32_t said_pad, said_reads, said_at;
    if (pad == said_pad && reads == said_reads && millis() - said_at < 16) return;
    said_pad = pad;
    said_reads = reads;
    said_at = millis();
    uint8_t out[11] = {0, me};
    put32(out + 2, reads);
    put32(out + 6, wire(pad));
    out[10] = 1;
    dgram_send(out, sizeof out);
}

// One packet of buttons from the server, if there is one: ours said back, or another player's.
static bool take(uint32_t have[4]) {
    uint8_t in[512];
    int n = dgram_recv(in, sizeof in);
    if (n < 5) return false;
    if ((in[0] != 1 && in[0] != 3) || in[1] > 3) return true;
    for (int i = 0; i < in[4] && 5 + i * 9 + 9 <= n; i++) {
        uint32_t count = be32(in + 5 + i * 9);
        if (in[1] == me && !follower) {
            if (count == told) told = told + 1;
            continue;
        }
        if (count - fetched < WINDOW / 2) keys[count % WINDOW][in[1]] = __builtin_bswap32(be32(in + 9 + i * 9));
        if (count == have[in[1]]) have[in[1]]++;
    }
    return true;
}

// Have the server fix the other players' buttons for every read up to this one, and hand
// them to the console. Every player's at a read before the next read: the server only fixes
// buttons for whoever asks at the front.
// ponytail: asks with the buffer on target, so the server fixes 3 reads per request and the
// other players' buttons are sampled every third read; ask leaner when that is felt.
static bool fetch(uint32_t upto, uint8_t others) {
    static uint32_t have[4];
    if (fetched == 0) {
        for (uint32_t &h : have) h = 0;                     // reads below have[p] are in for player p
    }
    uint32_t patience = millis();
    auto all_in = [&] {
        for (uint8_t p = 0; p < 4; p++) {
            if ((others >> p & 1) && have[p] <= fetched) return false;
        }
        return true;
    };
    while (take(have)) {}                                   // what came by itself
    while (fetched <= upto) {
        if (all_in()) {
            fetched = fetched + 1;
            patience = millis();
            continue;
        }
        for (uint8_t p = 0; p < 4; p++) {
            if (!(others >> p & 1) || have[p] > fetched) continue;
            uint8_t out[12] = {2, p};
            put32(out + 2, reg);
            put32(out + 6, fetched);
            out[11] = 2;
            dgram_send(out, sizeof out);
        }
        for (uint32_t start = millis(); !all_in() && millis() - start < 20;) take(have);
        if (millis() - patience > 10000 || want_stop) return false;
    }
    // To the console. The cart may be busy with someone else (the achievements reading the
    // ROM, a file transfer): what did not go now goes on the next round, the console waits.
    uint32_t n = min(fetched - written, (uint32_t)64);
    for (uint32_t i = 0; i < n; i++) memcpy(run + i * 4, keys[(written + i) % WINDOW], 16);
    if (n && pad_slots(written, run, n)) written = written + n;
    return true;
}

static void play() {
    String reply;
    if (!joined && (!ask("begin_game", ",\"room\":{\"port\":" + String(game_port) + "}", reply) || number_in(reply, "accept", -1) != 0))
        return fail("the server did not start the game");
    ask("players", ",\"room\":{\"port\":" + String(game_port) + "}", reply);
    read_names(reply);
    uint8_t mask = 0;
    me = 0;
    for (int i = 0; i < 4; i++) {
        mask |= names[i].length() ? 1 << i : 0;
        if (names[i] == player) me = i;
    }
    if (!join_game()) return fail("the game server did not take the console in");
    fetched = written = reads = told = stalls = stalled_ms = 0;
    memset(keys, 0, WINDOW * sizeof *keys);
    // A follower takes every port from the server, its own too, and starts its game at once:
    // the owner's first buttons only exist once the owner's game has read its controllers,
    // and the two consoles have to get there together (the game waits at a read for about
    // four seconds, no more: see n64/pad.S).
    uint8_t others = follower ? mask : mask & ~(1 << me);
    pad_start(mask, true, follower ? 0 : 1 << me);
    if (!follower && (!fetch(ahead, others) || written != fetched)) return fail("no buttons from the game server");
    if (!menu_launch(path)) return fail("the menu on the console did not start the game");
    state = PLAYING;
    logf("netplay: playing as player %d of %d", me + 1, __builtin_popcount(mask));
    uint32_t pad = 0, quiet = millis();
    while (!want_stop) {
        uint32_t now_reads = reads;
        if (!pad_progress(now_reads, pad)) {
            delay(2);
            continue;
        }
        if (now_reads != reads) quiet = millis();
        reads = now_reads;
        if (follower) tell_now(pad);
        else tell(reads);
        bool waiting = pad_on() && reads >= written;        // the game is at a read whose buttons it does not have
        uint32_t since = millis();
        if (!fetch(reads + ahead, others)) return fail("lost the game server");
        if (waiting) {
            stalls = stalls + 1;
            stalled_ms = stalled_ms + (millis() - since);
        }
        if (!pad_on() && millis() - quiet > 30000) return fail("the game on the console did not take the hook");
        delay(1);
    }
}

// The MD5 of a ROM on the SD card, as emulators name it: the room is for that exact ROM.
// Read through the menu, so about half a minute for 12 MiB the first time; kept per file.
int netplay_md5_progress() { return progress; }

bool netplay_rom_md5(const String &file, String &hash) {
    uint32_t key = 2166136261u, got = 0, size = 0;
    for (char c : file) key = (key ^ (uint8_t)c) * 16777619u;
    char kept[32], text[48] = "";
    snprintf(kept, sizeof kept, "/pad/md5-%08lx", (unsigned long)key);
    const uint32_t CHUNK = 64 * 1024;
    uint8_t *chunk = (uint8_t *)ps_malloc(CHUNK);
    if (!chunk) return false;
    bool ok = menu_read(file, 0, chunk, 16, got, size) && size;
    File cache = LittleFS.open(kept, "r");
    if (ok && cache && cache.readBytes(text, 44) > 33 && strtoul(text, nullptr, 10) == size) {
        hash = String(strchr(text, ' ') + 1).substring(0, 32);
        free(chunk);
        return true;
    }
    MD5Builder md5sum;
    md5sum.begin();
    for (uint32_t offset = 0; ok && offset < size && !want_stop; offset += got) {
        ok = menu_read(file, offset, chunk, CHUNK, got, size) && got;
        if (ok) md5sum.add(chunk, got);
        progress = (uint64_t)offset * 100 / size;
    }
    free(chunk);
    if (!ok || want_stop) return false;
    md5sum.calculate();
    hash = md5sum.toString();
    hash.toUpperCase();
    LittleFS.mkdir("/pad");
    File keep = LittleFS.open(kept, "w");
    keep.printf("%lu %s", (unsigned long)size, hash.c_str());
    return true;
}

// Into the lobby: make the room, or find it by name and join it.
static void open_room() {
    close_all();
    String reply, hash = md5;
    if (!joined && !hash.length() && !netplay_rom_md5(path, hash)) return fail("could not read the game from the SD card (is the menu up on the console?)");
    if (via_relay ? !relay_open() : !ws_open()) return fail(via_relay ? "no room with that code" : "no netplay server at " + server + ":" + String(lobby_port));
    if (joined) {
        if (!ask("get_rooms", "", reply)) return fail("the server did not list its rooms");
        int at = via_relay ? reply.indexOf("\"room_name\":") : reply.indexOf("\"room_name\":" + json(room));      // (by code: the one room there is)
        if (at < 0) return fail(via_relay ? "the room is not open to another console" : "no room called \"" + room + "\" on the server");
        game_port = number_in(reply.substring(at), "port", 0);
        int quoted = reply.indexOf("\"MD5\":\"", at);            // ponytail: takes the room's word for the ROM; hash ours when a wrong ROM bites
        if (!hash.length() && quoted > 0) hash = reply.substring(quoted + 7, quoted + 39);
        if (!ask("join_room", ",\"room\":{\"port\":" + String(game_port) + ",\"MD5\":" + json(hash) + "}", reply)) return fail("lost the lobby");
        if (number_in(reply, "accept", -1) != 0) return fail("the room did not take the console in (another game, full, or already playing)");
    } else {
        String title = path.substring(path.lastIndexOf('/') + 1);
        if (!ask("create_room", ",\"room\":{\"room_name\":" + json(room) + ",\"game_name\":" + json(title) + ",\"MD5\":" + json(hash) +
                                ",\"features\":{},\"buffer_target\":2}", reply) ||
            number_in(reply, "accept", -1) != 0)
            return fail("the server refused the room (is there one of that name already?)");
        game_port = number_in(reply, "port", 0);
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    md5 = hash;
    xSemaphoreGive(lock);
    state = ROOM;
    logf("netplay: %s room \"%s\" on %s, game port %u", joined ? "in" : "made", room.c_str(), server.c_str(), game_port);
}

static void task(void *) {
    for (;; delay(20)) {
        if (want_open) {
            want_open = false;
            open_room();
        }
        if (state == ROOM) {
            static uint32_t next;
            if ((int32_t)(millis() - next) >= 0) {                      // who is in the room
                next = millis() + 1000;
                String reply;
                if (ask("players", ",\"room\":{\"port\":" + String(game_port) + "}", reply)) read_names(reply);
                else fail("lost the lobby");
            }
            if ((want_start || begun) && state == ROOM) {
                want_start = begun = false;
                state = STARTING;
                play();
                uint8_t bye[5] = {7};
                put32(bye + 1, reg);
                if (via_relay ? relay != nullptr : tcp >= 0) stream_send(bye, 5);
                pad_stop();
                close_all();
                if (state != FAILED) state = OFF;
            }
        }
        if (want_stop) {
            want_stop = false;
            close_all();
            if (state != FAILED) state = OFF;
        }
    }
}

void netplay_begin() { lock = xSemaphoreCreateMutex(); }

// The task and its tables exist from the first use on: most Links never play this way.
static bool awake;
static void wake() {
    if (awake) return;
    if (!keys) keys = (uint32_t (*)[4])ps_malloc(WINDOW * sizeof *keys);
    if (!run) run = (uint32_t *)ps_malloc(64 * 4 * sizeof *run);
    // (room for TLS to the relay, under the game's loop; its stack is internal RAM, which a
    // game's achievements can leave short for a moment: then the next asking tries again)
    awake = keys && run && xTaskCreate(task, "netplay", 14336, nullptr, 5, nullptr) == pdPASS;
}

static void set_up(bool join, const String &host, uint16_t port, const String &name_of_room, const String &name, const String &rom_md5,
                   const String &rom_path, int reads_ahead) {
    if (state == OPENING || state == ROOM || state == STARTING || state == PLAYING) return;
    wake();
    if (!awake) return fail("the Link is short of memory just now: try again in a moment");
    xSemaphoreTake(lock, portMAX_DELAY);
    server = host;
    room = name_of_room;
    player = name;
    md5 = rom_md5;
    path = rom_path;
    error = "";
    for (String &n : names) n = "";
    xSemaphoreGive(lock);
    lobby_port = port;
    ahead = constrain(reads_ahead, 1, 30);
    want_start = want_stop = begun = false;
    joined = follower = join;
    via_relay = host.startsWith("ws://") || host.startsWith("wss://");
    if (via_relay) code = name_of_room;
    progress = 0;
    state = OPENING;
    want_open = true;                           // the task does the rest: it can take a while
}

void netplay_host(const String &host, uint16_t port, const String &name_of_room, const String &name, const String &rom_md5,
                  const String &rom_path, int reads_ahead) {
    set_up(false, host, port, name_of_room, name, rom_md5, rom_path, reads_ahead);
}

void netplay_join(const String &host, uint16_t port, const String &name_of_room, const String &name, const String &rom_md5,
                  const String &rom_path, int reads_ahead) {
    set_up(true, host, port, name_of_room, name, rom_md5, rom_path, reads_ahead);
}

// By code: the relay's address in place of the server's, the code in place of the room's name.
void netplay_join_code(const String &relay_at, const String &room_code, const String &name, const String &rom_md5, const String &rom_path,
                       int reads_ahead) {
    set_up(true, relay_at, 0, room_code, name, rom_md5, rom_path, reads_ahead);
}

// For the menu's screen: "state|code|player 1|...|player 4", state 2 entering, 3 in the room,
// 4 playing, 5 failed, 0 nothing.
String netplay_menu() {
    static const int STATES[] = {0, 2, 3, 4, 4, 5};
    xSemaphoreTake(lock, portMAX_DELAY);
    String text = String(STATES[state]) + "|" + (via_relay ? code : String());
    for (const String &n : names) text += "|" + n;
    xSemaphoreGive(lock);
    return text;
}

void netplay_start() { want_start = state == ROOM && !joined; }

bool netplay_playing() { return state == STARTING || state == PLAYING; }

void netplay_stop() { want_stop = awake; }               // (with no task to take it back, it would stop the next reading of a ROM)

String netplay_json() {
    static const char *const STATES[] = {"off", "opening", "room", "starting", "playing", "error"};
    xSemaphoreTake(lock, portMAX_DELAY);
    String text = String("{\"state\":\"") + STATES[state] + "\",\"host\":" + json(!joined) + ",\"progress\":" + String(progress) +
                  ",\"server\":" + json(server) + ",\"room\":" + json(room) + ",\"players\":[";
    for (int i = 0; i < 4; i++) text += (i ? "," : "") + json(names[i]);
    text += "],\"reads\":" + String(reads) + ",\"fetched\":" + String(fetched) + ",\"ahead\":" + String(ahead) + ",\"stalls\":" + String(stalls) + ",\"stalled_ms\":" + String(stalled_ms) + ",\"error\":" + json(error) + "}";
    xSemaphoreGive(lock);
    return text;
}
