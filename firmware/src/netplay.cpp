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
#include "cart.h"
#include "json.h"
#include "pad.h"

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

static void close_all() {
    for (int *fd : {&lobby, &tcp, &udp}) {
        if (*fd >= 0) close(*fd);
        *fd = -1;
    }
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

// The number after "key": in a JSON text the server wrote (no spaces), or fallback.
static long number_in(const String &text, const char *key, long fallback) {
    int at = text.indexOf(String("\"") + key + "\":");
    return at < 0 ? fallback : atol(text.c_str() + at + strlen(key) + 3);
}

// One request and its reply. more: further members, starting with a comma.
static bool ask(const char *kind, const String &more, String &reply) {
    String request = String("{\"type\":\"request_") + kind + "\",\"player_name\":" + json(player) +
                     ",\"emulator\":\"sc64-link\",\"client_sha\":\"\",\"netplay_version\":" + String(NETPLAY_VERSION) + more + "}";
    if (!ws_frame(1, (const uint8_t *)request.c_str(), request.length())) return false;
    String wanted = String("\"type\":\"reply_") + kind + "\"";
    for (int i = 0; i < 20; i++) {              // other players' news may come first
        if (!ws_text(reply)) return false;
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
    if (!send_all(tcp, head, n + 4)) return false;
    for (uint32_t done = 0; done < length;) {
        uint32_t k = min(length - done, (uint32_t)sizeof zeros);
        if (!send_all(tcp, data ? data + done : zeros, k)) return false;
        done += k;
    }
    return true;
}

// Registration, the settings and the saves player 1 owes the others, and the UDP socket.
static bool join_game() {
    tcp = open_socket(SOCK_STREAM, game_port, 5000);
    udp = open_socket(SOCK_DGRAM, game_port, 5);
    if (tcp < 0 || udp < 0) return false;
    reg = esp_random();
    uint8_t hello[8] = {5, me, 1, 0}, answer[2];            // register: our player, no pak, not raw
    put32(hello + 4, reg);
    if (!send_all(tcp, hello, 8) || !recv_all(tcp, answer, 2) || answer[0] != 1) return false;
    uint8_t *eeprom = (uint8_t *)run;                       // (2 KiB of the 4 there, free until the game runs)
    const size_t EEPROM_BYTES = 0x800;
    if (me != 0) {
        // Player 1 is someone else: theirs are the settings (which a console cannot follow,
        // but one of them it can check) and the save, which goes into the cartridge's EEPROM
        // so that the game here starts from the same state as theirs.
        timeval patient = {120, 0};                         // they may still be starting their emulator
        setsockopt(tcp, SOL_SOCKET, SO_RCVTIMEO, &patient, sizeof patient);
        uint8_t ask_settings = 4, theirs[24];
        if (!send_all(tcp, &ask_settings, 1) || !recv_all(tcp, theirs, sizeof theirs)) return false;
        if (be32(theirs + 8) == 0) logf("netplay: player 1 plays with the Expansion Pak, this console without: it may not stay in step");
        if (!send_all(tcp, "\x02" "eep", 5) || !recv_all(tcp, eeprom, EEPROM_BYTES)) return false;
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
    return ok && send_all(tcp, settings, sizeof settings) && send_save("mpk", nullptr, 0x20000) &&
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
        send(udp, out, sizeof out, 0);
    }
}

// One packet of buttons from the server, if there is one: ours said back, or another player's.
static bool take(uint32_t have[4]) {
    uint8_t in[512];
    int n = recv(udp, in, sizeof in, 0);
    if (n < 5) return false;
    if ((in[0] != 1 && in[0] != 3) || in[1] > 3) return true;
    for (int i = 0; i < in[4] && 5 + i * 9 + 9 <= n; i++) {
        uint32_t count = be32(in + 5 + i * 9);
        if (in[1] == me) {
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
            send(udp, out, sizeof out, 0);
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
    uint8_t others = mask & ~(1 << me);
    pad_start(mask, true, 1 << me);
    if (!fetch(ahead, others) || written != fetched) return fail("no buttons from the game server");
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
        tell(reads);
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
    if (!ws_open()) return fail("no netplay server at " + server + ":" + String(lobby_port));
    if (joined) {
        if (!ask("get_rooms", "", reply)) return fail("the server did not list its rooms");
        int at = reply.indexOf("\"room_name\":" + json(room));
        if (at < 0) return fail("no room called \"" + room + "\" on the server");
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
                if (tcp >= 0) send_all(tcp, bye, 5);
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
static void wake() {
    static bool awake;
    if (awake) return;
    awake = true;
    keys = (uint32_t (*)[4])ps_malloc(WINDOW * sizeof *keys);
    run = (uint32_t *)ps_malloc(64 * 4 * sizeof *run);
    xTaskCreate(task, "netplay", 8192, nullptr, 5, nullptr);
}

static void set_up(bool join, const String &host, uint16_t port, const String &name_of_room, const String &name, const String &rom_md5,
                   const String &rom_path, int reads_ahead) {
    if (state == OPENING || state == ROOM || state == STARTING || state == PLAYING) return;
    wake();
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
    joined = join;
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

void netplay_start() { want_start = state == ROOM && !joined; }

bool netplay_playing() { return state == STARTING || state == PLAYING; }

void netplay_stop() { want_stop = true; }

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
