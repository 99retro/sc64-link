// The netplay server, in the Link itself: what gopher64-netplay-server does for a room of
// emulators, cut down to one room that always has this console in it. Emulators on the
// same network find it by themselves (RMG broadcasts for servers on UDP 45000), a second
// console joins through its own Link (netplay.cpp, join). No computer, nothing to install.
//
//   UDP 45000  "who is a server?" (one byte, 1) -> {"SC64 Link": "ws://<ip>:45000"}
//   TCP 45000  the lobby: JSON over a WebSocket (rooms, players, chat, begin)
//   TCP 45001  the game: registration, settings, saves (mupen64plus src/main/netplay.c)
//   UDP 45001  the game: buttons, by controller read
//
// Players on other networks come in through a relay (relay/worker.js): the Link connects out
// to it and is given a room code; each of them runs sc64-link-join with that code, which is
// this same server on their own machine as far as their emulator can tell. What their
// emulator would have sent to the three sockets above travels as messages instead:
//
//   'l' + text   a lobby message            'L'   the lobby connection closed
//   't' + bytes  the game's TCP stream      'T'   that connection closed
//   'u' + (length, datagram)...             the game's datagrams, as many as were at hand
//   (to a player, the last of them can be 0xC5 + reads + Link's milliseconds, 32 bits each:
//   the console's clock, see join/main.go; never its own message, a relay far away limits how many)
//   'a' + address (IPv4, port)              where this side is reached over TURN
//
// The relay's room can be a continent away from both ends (80 ms each way from Brazil). So
// the relay also hands out a pass to a TURN server ("turn"), each end takes an allocation
// there and says where it is ('a'), and the datagrams go that way instead, in the same
// batches, once each end has heard the other (a datagram 0xC6 + "I hear you" twice a second
// says so). Quiet for three seconds, and they are back in the room. See turn.cpp.
//
// Shorter still is straight from one to the other. 'a' goes on with two more addresses, how
// the TURN server sees the sender's socket from outside and where it is on its own network,
// and eight bytes the other end puts in front of whatever it sends straight (so a stranger's
// datagram is nobody's). Both ends probe those addresses as well; the probe's third byte has
// bit 0 for "I hear you over TURN" and bit 1 for "I hear you straight". Straight when both
// do, else TURN, else the room.
//
// The console sets the pace: its own pad is applied at once at home and told here read by
// read (pad_locals); the other players' buttons are fixed a few reads ahead of the console
// from the last thing each of them sent, and everyone gets the same answer for a read.
#include <WiFi.h>
#include <esp_crt_bundle.h>
#include <esp_transport.h>
#include <esp_transport_ssl.h>
#include <esp_transport_tcp.h>
#include <esp_transport_ws.h>
#include <lwip/sockets.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>
#include "cart.h"
#include "json.h"
#include "netplay.h"
#include "pad.h"
#include "ra.h"
#include "server.h"
#include "turn.h"

static const uint16_t LOBBY_PORT = 45000, GAME_PORT = 45001;
static const uint32_t EEPROM = 0x05002000;
static const int WINDOW = 512, PEERS = 6, BUFFER_TARGET = 2;
static const char *const CONSOLE = "console";

struct Lobby {                                  // a WebSocket client
    int fd = -1;
    uint8_t via = 0;                            // or a player of the relay (1 to 3), and no socket
    bool open = false;                          // past the HTTP handshake
    String in, name;
};
struct Game {                                   // a TCP client of the game
    int fd = -1;
    uint8_t via = 0;                            // or a player of the relay, whose bytes arrive in messages:
    const uint8_t *rx = nullptr;                // what is left of the one being read
    uint32_t rx_left = 0;
    uint8_t head[80];
    uint32_t have = 0;
    uint32_t left = 0;                          // of a body that is passing
    uint8_t wants_settings = 0, wants_registration = 0, wants_save = 0;     // answers owed (save: index + 1)
    bool wants_size = false;
};
struct Save {
    const char *name;
    uint32_t size;
    uint8_t *data;
    bool have;
};

static Lobby lobby[PEERS];
static Game game[PEERS];
static Save saves[4] = {{"mpk", 0x20000}, {"eep", 0x800}, {"fla", 0x20000}, {"sra", 0x8000}};
static int listen_lobby = -1, listen_game = -1, udp_find = -1, udp_game = -1;

// The one room.
static bool room_open, running, armed;
static String room_name, room_md5, room_game, room_features = "{}", rom_path, problem;
static String players[4];                       // by player number; "" = nobody
static int owner = -1;                          // lobby client that made the room, -1: the console
static const uint8_t me = 0;                    // the console is player 1: its settings and its save are the room's
static uint32_t reg[4], plugin_of[4];
static bool registered[4], have_settings;
static uint8_t settings[24];
static sockaddr_in address[4];
static bool has_address[4];
// Another console in the room (it came in as "sc64-link") cannot run faster to catch up, as an
// emulator does: this console's game does not get further ahead of it than CONSOLE_LEAD
// controller reads. It says how far its game is with its buttons.
static const uint32_t CONSOLE_LEAD = 12;
static bool console_player[4];
static uint32_t progress[4];

// The game: buttons by read, as they travel (the emulators' own word).
// (the big tables live in PSRAM: internal RAM is what TLS and the achievements run on)
static uint32_t (*keys)[4], *run, pending[4], fixed[4], reads, slots, ahead = 2, stalls, stalled_ms;
static uint8_t *scratch;                        // 2 KiB: an EEPROM image, or bytes nobody keeps
static uint8_t gone;                            // players who left, bit n + 1 like the protocol's status
static SemaphoreHandle_t guard;

// The relay. Its connection has a task of its own, and a queue each way: the network can
// hold a send up for seconds, and the console's buttons must never wait for that.
static const size_t RELAY_MESSAGE = 20000, RELAY_PART = 8000, BATCH = 1200, QUEUE = 96 * 1024;
struct Queue {                                  // messages, each behind its length (2 bytes), in PSRAM
    uint8_t *bytes;
    size_t head, used;
    size_t last, last_length;                   // the newest message, while it waits: more datagrams
    uint8_t last_via;                           // for the same player go into it (0: it is not datagrams)
    SemaphoreHandle_t lock;
};
static String relay_url, relay_code;            // where it is (ws:// or wss://), and the room it gave
static volatile bool relay_wanted, relay_up, relay_ended;       // up: in a room; ended: its task found the connection gone
static volatile TaskHandle_t relay_runs;
static Queue to_relay, from_relay;              // out: seat, kind, bytes; in: 1 for the relay's own words (text), then the message
static uint8_t *relay_in, *relay_out, *relay_one, *batch[3];    // (PSRAM) datagrams wait in batch for the end of a turn
static uint16_t batched[3];
struct Direct {                                 // a player of the relay, over TURN or straight
    uint8_t at[6];
    bool known, hears;                          // their address; they hear this side
    uint32_t heard, probed;                     // millis() of the last thing from them, and of the last probe to them
    uint8_t tries[2][6], straight[6];           // straight: where they said to try, and where they were heard from
    uint8_t theirs[8], mine[8];                 // in front of what goes to them straight, and of what comes
    bool can_try, hears_straight;
    uint32_t heard_straight;
};
static Direct direct[3];
static bool turn_told;                          // the players know this side's address
static uint32_t read_at;                        // millis() when the console was last seen past a read
static uint32_t slowest[4];                     // ms, since the game started: a send to the relay, the relay's turn, the console's, the sockets'
static void relay_send(uint8_t via, char kind, const void *data, size_t length);

// ---------------------------------------------------------------- small things

static String field(const String &text, const char *key) {         // the string value of "key" (RMG writes JSON with spaces)
    int at = text.indexOf(String("\"") + key + "\"");
    if (at < 0) return "";
    at = text.indexOf(':', at);
    int open = text.indexOf('"', at), shut = open;
    if (at < 0 || open < 0) return "";
    for (shut = open + 1; shut < (int)text.length() && text[shut] != '"'; shut++) {
        if (text[shut] == '\\') shut++;
    }
    return text.substring(open + 1, shut);
}

static long number(const String &text, const char *key, long fallback) {
    int at = text.indexOf(String("\"") + key + "\"");
    if (at < 0) return fallback;
    at = text.indexOf(':', at);
    return at < 0 ? fallback : atol(text.c_str() + at + 1);
}

static String object(const String &text, const char *key) {        // the {...} value of "key", verbatim
    int at = text.indexOf(String("\"") + key + "\"");
    int open = at < 0 ? -1 : text.indexOf('{', at), depth = 0;
    if (open < 0) return "{}";
    for (int i = open; i < (int)text.length(); i++) {
        if (text[i] == '{') depth++;
        if (text[i] == '}' && !--depth) return text.substring(open, i + 1);
    }
    return "{}";
}

static void nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int on = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
}

static bool send_all(int fd, const void *data, size_t length) {
    const uint8_t *p = (const uint8_t *)data;
    for (uint32_t start = millis(); length;) {
        int n = send(fd, p, length, 0);
        if (n > 0) {
            p += n;
            length -= n;
        } else if (errno != EAGAIN || millis() - start > 3000) {
            return false;
        } else {
            delay(1);
        }
    }
    return true;
}

static int listen_on(int type, uint16_t port) {
    int fd = socket(AF_INET, type, 0), on = 1;
    sockaddr_in here = {};
    here.sin_family = AF_INET;
    here.sin_port = htons(port);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    if (bind(fd, (sockaddr *)&here, sizeof here) < 0 || (type == SOCK_STREAM && listen(fd, 4) < 0)) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    return fd;
}

// ---------------------------------------------------------------- the lobby

static void ws_send(Lobby &c, const String &text) {
    if (c.via) return relay_send(c.via, 'l', text.c_str(), text.length());
    uint8_t head[4] = {0x81};
    size_t n = 2;
    if (text.length() < 126) {
        head[1] = text.length();
    } else {
        head[1] = 126;
        head[2] = text.length() >> 8;
        head[3] = text.length();
        n = 4;
    }
    if (c.fd >= 0 && c.open && !(send_all(c.fd, head, n) && send_all(c.fd, text.c_str(), text.length()))) {
        close(c.fd);
        c.fd = -1;
    }
}

static String room_json() {
    return "{\"features\":" + room_features + ",\"game_name\":" + json(room_game) + ",\"protected\":false,\"room_name\":" + json(room_name) +
           ",\"MD5\":" + json(room_md5) + ",\"port\":" + String(GAME_PORT) + "}";
}

static void reply(Lobby &c, const char *kind, int accept, const String &more = "", const String &message = "") {
    ws_send(c, String("{\"type\":\"reply_") + kind + "\",\"accept\":" + String(accept) + (message.length() ? ",\"message\":" + json(message) : String()) +
                   more + "}");
}

static void tell_players() {
    String names = ",\"player_names\":[";
    for (int i = 0; i < 4; i++) names += (i ? "," : "") + json(players[i]);
    for (Lobby &c : lobby) {
        if (c.open && c.name.length()) reply(c, "players", 0, names + "]");
    }
}

static void close_room(const char *why) {
    if (room_open) logf("netplay: room closed (%s)", why);
    room_open = running = false;
    owner = -1;
    for (String &p : players) p = "";
    memset(console_player, 0, sizeof console_player);
    for (Lobby &c : lobby) c.name = "";
}

static void begin_game();

static void on_message(int index, const String &text) {
    Lobby &c = lobby[index];
    String type = field(text, "type"), name = field(text, "player_name");
    if (number(text, "netplay_version", 17) != 17) return reply(c, type.substring(8).c_str(), 2, "", "this server speaks netplay version 17");
    if (type == "request_get_rooms") {
        // A room the console made alone is not shown to emulators: RMG only joins rooms whose
        // plugins are its own, which the console cannot name. It makes the room instead.
        bool shown = room_open && !running && (owner >= 0 || field(text, "emulator") == "sc64-link");
        reply(c, "get_rooms", 0, ",\"rooms\":[" + (shown ? room_json() : String()) + "]");
    } else if (type == "request_create_room") {
        String md5 = field(text, "MD5");
        md5.toUpperCase();
        if (!armed) return reply(c, "create_room", 12, "", "Pick the game on the SC64 Link first (Play online)");
        if (running || (room_open && owner >= 0)) return reply(c, "create_room", 4, "", "The console is already in a room");
        if (md5 != room_md5) return reply(c, "create_room", 2, "", "The console is waiting with another game (or another version of it)");
        if (!name.length()) return reply(c, "create_room", 6, "", "Player name cannot be empty");
        close_room("an emulator makes its own");
        room_open = true;
        owner = index;
        room_name = field(text, "room_name");
        room_game = field(text, "game_name");
        room_features = object(text, "features");
        players[0] = CONSOLE;                               // whoever makes the room, the console is its player 1
        players[1] = c.name = name;
        logf("netplay: %s made room \"%s\"", name.c_str(), room_name.c_str());
        reply(c, "create_room", 0, ",\"player_name\":" + json(name) + ",\"room\":" + room_json());
        tell_players();
    } else if (type == "request_join_room") {
        String md5 = field(text, "MD5");
        md5.toUpperCase();
        int free_seat = -1;
        for (int i = 3; i >= 0; i--) free_seat = players[i].length() ? free_seat : i;
        if (!room_open) return reply(c, "join_room", 5, "", "room has been deleted");
        if (running) return reply(c, "join_room", 11, "", "Game already running");
        if (md5 != room_md5) return reply(c, "join_room", 2, "", "ROM does not match room ROM");
        if (free_seat < 0) return reply(c, "join_room", 3, "", "Room is full");
        for (const String &p : players) {
            if (p == name || !name.length()) return reply(c, "join_room", 4, "", "Player name already in use");
        }
        players[free_seat] = c.name = name;
        console_player[free_seat] = field(text, "emulator") == "sc64-link";
        reply(c, "join_room", 0, ",\"player_name\":" + json(name) + ",\"room\":" + room_json());
        tell_players();
    } else if (type == "request_players") {
        tell_players();
    } else if (type == "request_begin_game") {
        if (index != owner) return reply(c, "begin_game", 9, "", "Player must be room creator");
        if (running) return reply(c, "begin_game", 11, "", "Game is already running");
        begin_game();
    } else if (type == "request_chat_message") {
        for (Lobby &other : lobby) {
            if (other.open && other.name.length()) reply(other, "chat_message", 0, "", c.name + ": " + field(text, "message"));
        }
    } else if (type == "request_motd") {
        reply(c, "motd", 0, "", "A real Nintendo 64 is in this room, through an SC64 Link. It sets the pace.");
    } else if (type == "request_version") {
        reply(c, "version", 0, "", String("SC64 Link ") + LINK_VERSION);
    }
}

// The HTTP upgrade, then frames: clients mask what they send.
static void lobby_read(int index) {
    Lobby &c = lobby[index];
    char chunk[512];
    int n = recv(c.fd, chunk, sizeof chunk, 0);
    if (n == 0 || (n < 0 && errno != EAGAIN) || c.in.length() > 8192) {
        close(c.fd);
        c.fd = -1;
        return;
    }
    if (n < 0) return;
    c.in.concat(chunk, n);
    if (!c.open) {
        int end = c.in.indexOf("\r\n\r\n");
        if (end < 0) return;
        int at = c.in.indexOf("Sec-WebSocket-Key:");
        String key = at < 0 ? String() : c.in.substring(at + 18, c.in.indexOf('\r', at));
        key.trim();
        key += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        uint8_t digest[20], accept[40];
        size_t length = 0;
        mbedtls_sha1((const uint8_t *)key.c_str(), key.length(), digest);
        mbedtls_base64_encode(accept, sizeof accept, &length, digest, sizeof digest);
        String answer = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                        String((const char *)accept).substring(0, length) + "\r\n\r\n";
        c.open = send_all(c.fd, answer.c_str(), answer.length());
        c.in = c.in.substring(end + 4);
    }
    for (;;) {
        const uint8_t *p = (const uint8_t *)c.in.c_str();
        size_t have = c.in.length(), at = 2, length;
        if (have < 2) return;
        length = p[1] & 0x7F;
        if (length == 126) {
            if (have < 4) return;
            length = p[2] << 8 | p[3];
            at = 4;
        }
        bool masked = p[1] & 0x80;
        if (have < at + (masked ? 4 : 0) + length) return;
        uint8_t opcode = p[0] & 0x0F;
        String text;
        text.reserve(length);
        for (size_t i = 0; i < length; i++) text += (char)(p[at + (masked ? 4 : 0) + i] ^ (masked ? p[at + (i & 3)] : 0));
        c.in = c.in.substring(at + (masked ? 4 : 0) + length);
        if (opcode == 8) {
            close(c.fd);
            c.fd = -1;
            return;
        }
        if (opcode == 9) {
            uint8_t pong[2] = {0x8A, 0};
            send_all(c.fd, pong, 2);
        }
        if (opcode == 1) on_message(index, text);
        if (c.fd < 0) return;
    }
}

// Someone left the lobby: before the game that empties a seat, or the room if it was theirs.
static void lobby_gone(int index) {
    Lobby &c = lobby[index];
    if (c.name.length() && room_open && !running) {
        if (index == owner) {
            close_room("its owner left");
        } else {
            for (int p = 0; p < 4; p++) {
                if (players[p] == c.name) {
                    players[p] = "";
                    console_player[p] = false;
                }
            }
            tell_players();
        }
    }
    c = Lobby();
}

// ---------------------------------------------------------------- the game: TCP

// What recv() and send() are for a player on this network.
static int take(Game &g, void *into, size_t most) {             // 0: gone, -1: nothing now
    if (!g.via) {
        int n = recv(g.fd, into, most, 0);
        return n < 0 && errno != EAGAIN ? 0 : n;
    }
    size_t n = min(most, (size_t)g.rx_left);
    if (!n) return -1;
    memcpy(into, g.rx, n);
    g.rx += n;
    g.rx_left -= n;
    return n;
}

static void give(Game &g, const void *data, size_t length) {
    if (!g.via) {
        send_all(g.fd, data, length);
        return;
    }
    for (const uint8_t *p = (const uint8_t *)data; length;) {
        size_t part = min(length, RELAY_PART);
        relay_send(g.via, 't', p, part);
        p += part;
        length -= part;
    }
}

static void game_owed(Game &g) {
    if (g.wants_settings && have_settings) {
        g.wants_settings = 0;
        give(g, settings, sizeof settings);
    }
    int seated = 0, known = 0;
    for (int i = 0; i < 4; i++) {
        seated += players[i].length() > 0;
        known += registered[i];
    }
    if (g.wants_registration && known >= seated) {
        uint8_t out[24] = {};
        for (int i = 0; i < 4; i++) {
            if (!registered[i]) continue;
            put32(out + i * 6, reg[i]);
            out[i * 6 + 4] = plugin_of[i];
        }
        g.wants_registration = 0;
        give(g, out, sizeof out);
    }
    if (g.wants_save && saves[g.wants_save - 1].have) {
        Save &s = saves[g.wants_save - 1];
        uint8_t size[4];
        put32(size, s.size);
        if (g.wants_size) give(g, size, 4);
        give(g, s.data, s.size);
        g.wants_save = 0;
    }
}

static int save_index(const char *name) {
    for (int i = 0; i < 4; i++) {
        if (!strcmp(saves[i].name, name)) return i;
    }
    return -1;
}

// One request at a time from the front of what has arrived; false when more bytes are needed.
static bool game_request(Game &g) {
    uint8_t *h = g.head;
    auto used = [&](uint32_t n) {
        memmove(h, h + n, g.have - n);
        g.have -= n;
        return true;
    };
    if (!g.have) return false;
    switch (h[0]) {
        case 5: {                                           // register: player, plugin, raw, id
            if (g.have < 8) return false;
            uint8_t answer[2] = {1, BUFFER_TARGET}, p = h[1] & 3;
            if (registered[p] && reg[p] != be32(h + 4)) answer[0] = 0;
            registered[p] = true;
            reg[p] = be32(h + 4);
            // No pak for anyone: the console's hook tells the game the played ports have none, and
            // an emulator told otherwise (an Xbox pad brings a Rumble Pak) runs another game.
            plugin_of[p] = 1;
            give(g, answer, 2);
            return used(8);
        }
        case 3:                                             // settings: player 1's to give, and that is the console
            return g.have < 25 ? false : used(25);
        case 4:
            g.wants_settings = 1;
            return used(1);
        case 6:
            g.wants_registration = 1;
            return used(1);
        case 7:                                             // goodbye: id
            if (g.have < 5) return false;
            for (int p = 0; p < 4; p++) {
                if (registered[p] && reg[p] == be32(h + 1)) gone |= 1 << (p + 1);
            }
            return used(5);
        case 1:                                             // a save comes: name\0 size body (player 1's to give too: it passes)
        case 2:                                             // a save is wanted: name\0
        case 8: {                                           // the same, with its size in front
            const uint8_t *end = (const uint8_t *)memchr(h + 1, 0, g.have - 1);
            if (!end) return g.have >= sizeof g.head ? used(g.have) : false;
            uint32_t name_end = end - h + 1;
            int index = save_index((const char *)h + 1);
            if (h[0] != 1) {
                g.wants_save = index + 1;
                g.wants_size = h[0] == 8;
                return used(name_end);
            }
            if (g.have < name_end + 4) return false;
            uint32_t size = be32(h + name_end);
            used(name_end + 4);
            g.left = size;
            return true;
        }
        default:
            // Custom data (64..191) is not kept: nothing a console could use.
            return used(g.have);
    }
}

static void game_read(Game &g) {
    for (;;) {
        if (g.left) {                                       // a body on its way through
            int n = take(g, scratch, min(g.left, (uint32_t)1024));
            if (n <= 0) break;
            g.left -= n;
            continue;
        }
        while (game_request(g)) {
            if (g.left && g.have) {                         // body bytes that came with the header
                uint32_t n = min(g.left, g.have);
                g.left -= n;
                memmove(g.head, g.head + n, g.have - n);
                g.have -= n;
            }
            if (g.left) break;
        }
        if (g.left) continue;
        int n = take(g, g.head + g.have, sizeof g.head - g.have);
        if (n == 0) {
            close(g.fd);
            g = Game();
            return;
        }
        if (n < 0) break;
        g.have += n;
    }
    game_owed(g);
}

// ---------------------------------------------------------------- the game: UDP

// A player of the relay has no address: family 0, and the relay's number where the port goes.
static void datagram_to(const sockaddr_in &to, const uint8_t *data, size_t length) {
    if (to.sin_family == AF_INET) {
        sendto(udp_game, data, length, 0, (const sockaddr *)&to, sizeof to);
        return;
    }
    uint8_t seat = to.sin_port - 1;
    if (seat > 2 || !relay_up) return;
    if (batched[seat] + 1 + length > BATCH) {
        relay_send(seat + 1, 'u', batch[seat], batched[seat]);
        batched[seat] = 0;
    }
    batch[seat][batched[seat]++] = length;
    memcpy(batch[seat] + batched[seat], data, length);
    batched[seat] += length;
}

static void send_inputs(uint8_t player, uint32_t from, const sockaddr_in &to, uint8_t kind) {
    uint8_t out[5 + 20 * 9] = {kind, player, gone};
    uint32_t lead = reads + ahead, n = 0;
    out[3] = lead > from ? min(lead - from, (uint32_t)255) : 0;
    for (uint32_t count = from; count < fixed[player] && n < 20; count++, n++) {
        put32(out + 5 + n * 9, count);
        put32(out + 9 + n * 9, keys[count % WINDOW][player]);
        out[13 + n * 9] = plugin_of[player] ? plugin_of[player] : 1;
    }
    out[4] = n;
    if (n) datagram_to(to, out, 5 + n * 9);
}

static void datagram(const uint8_t *in, int n, const sockaddr_in &from) {
    uint8_t p = in[1] & 3;
    if (in[0] == 0 && n >= 11) {                            // what a player holds now (and, from a console, how far its game is)
        pending[p] = be32(in + 6);
        progress[p] = be32(in + 2);
        address[p] = from;
        has_address[p] = true;
    } else if (in[0] == 2 && n >= 12) {                     // the buttons of a player from a read on
        // A player of the relay that is short of them asks every 5 ms, and the answer takes
        // longer than that to arrive: the same question is answered once in a while.
        static uint32_t asked[3][4], asked_at[3][4];
        uint32_t first = be32(in + 6), now = millis();
        if (from.sin_family != AF_INET && from.sin_port >= 1 && from.sin_port <= 3) {
            uint32_t &last = asked[from.sin_port - 1][p], &when = asked_at[from.sin_port - 1][p];
            if (last == first && now - when < 60) return;
            last = first;
            when = now;
        }
        send_inputs(p, first, from, 1);
    }
}

static void game_datagrams() {
    uint8_t in[200];
    sockaddr_in from;
    socklen_t size = sizeof from;
    int n;
    while ((n = recvfrom(udp_game, in, sizeof in, 0, (sockaddr *)&from, &size)) > 0) {
        datagram(in, n, from);
        size = sizeof from;
    }
}

// ---------------------------------------------------------------- the relay

static void queue_copy(Queue &q, size_t at, uint8_t *out, const uint8_t *in, size_t length) {      // out or in, around the end
    at %= QUEUE;
    size_t first = min(length, QUEUE - at);
    if (out) {
        memcpy(out, q.bytes + at, first);
        memcpy(out + first, q.bytes, length - first);
    } else {
        memcpy(q.bytes + at, in, first);
        memcpy(q.bytes, in + first, length - first);
    }
}

// a: what the message begins with, b: the rest. datagrams_of: b is datagrams for that player of
// the relay, which join the message before them when it is theirs too and still waiting, so
// that a connection that is behind sends fewer, larger messages and catches up.
static bool put(Queue &q, const void *a, size_t a_length, const void *b, size_t b_length, uint8_t datagrams_of = 0) {
    size_t length = a_length + b_length;
    xSemaphoreTake(q.lock, portMAX_DELAY);
    bool joins = datagrams_of && q.used && q.last_via == datagrams_of && q.last_length + b_length <= RELAY_PART;
    bool room = q.used + (joins ? b_length : 2 + length) <= QUEUE;
    if (room && joins) {
        queue_copy(q, q.head + q.used, nullptr, (const uint8_t *)b, b_length);
        q.used += b_length;
        q.last_length += b_length;
    } else if (room) {
        q.last = q.head + q.used;
        q.last_length = length;
        q.last_via = datagrams_of;
        queue_copy(q, q.last + 2, nullptr, (const uint8_t *)a, a_length);
        queue_copy(q, q.last + 2 + a_length, nullptr, (const uint8_t *)b, b_length);
        q.used += 2 + length;
    }
    if (room) {
        uint8_t size[2] = {(uint8_t)(q.last_length >> 8), (uint8_t)q.last_length};
        queue_copy(q, q.last, nullptr, size, 2);
    }
    xSemaphoreGive(q.lock);
    return room;
}

static int get(Queue &q, uint8_t *into) {                       // the length of the message, -1: none
    int length = -1;
    xSemaphoreTake(q.lock, portMAX_DELAY);
    if (q.used) {
        uint8_t size[2];
        queue_copy(q, q.head, size, nullptr, 2);
        length = size[0] << 8 | size[1];
        queue_copy(q, q.head + 2, into, nullptr, length);
        q.head = (q.head + 2 + length) % QUEUE;
        q.used -= 2 + length;
        if (!q.used) q.last_via = 0;
    }
    xSemaphoreGive(q.lock);
    return length;
}

// A player of the relay is gone: what they held is let go, and their seat in a room not yet playing.
static void relay_player_left(uint8_t via) {
    if (via >= 1 && via <= 3) {
        if (direct[via - 1].known) turn_forget(direct[via - 1].at);
        direct[via - 1] = Direct();
    }
    for (int i = 0; i < PEERS; i++) {
        if (lobby[i].via == via) lobby_gone(i);
        if (game[i].via == via) game[i] = Game();
    }
    for (int p = 0; p < 4; p++) {
        if (has_address[p] && address[p].sin_family != AF_INET && address[p].sin_port == via) {
            has_address[p] = false;
            pending[p] = 0;
            gone |= 1 << (p + 1);
        }
    }
}

// Datagrams are dropped while the relay is behind (their players ask again); the rest waits for room.
static void relay_send(uint8_t via, char kind, const void *data, size_t length) {
    uint8_t head[2] = {via, (uint8_t)kind};
    if (!relay_up || length + 2 > RELAY_MESSAGE || (kind == 'u' && to_relay.used > QUEUE / 8)) return;
    for (int waited = 0; !put(to_relay, head, 2, data, length, kind == 'u' ? via : 0) && relay_up && waited < 5000; waited += 2) delay(2);
}

// (From a buffer of ours: the transport masks what it sends in place.)
static bool relay_say(esp_transport_handle_t relay, const char *word) {
    char text[8];
    strlcpy(text, word, sizeof text);
    return esp_transport_ws_send_raw(relay, (ws_transport_opcodes_t)(WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN), text, strlen(text), 3000) >= 0;
}

// One whole message into relay_in; 0: nothing there, -1: the connection is gone.
static int relay_read(esp_transport_handle_t relay, bool &text, int wait_ms) {
    if (esp_transport_poll_read(relay, wait_ms) <= 0) return 0;
    int n = esp_transport_read(relay, (char *)relay_in, RELAY_MESSAGE, 5000);
    if (n <= 0) return n < 0 ? -1 : 0;                          // (readable, but not yet a whole TLS record: no frame was begun)
    int whole = esp_transport_ws_get_read_payload_len(relay);
    ws_transport_opcodes_t kind = esp_transport_ws_get_read_opcode(relay);
    while (n < whole && whole <= (int)RELAY_MESSAGE) {
        int more = esp_transport_read(relay, (char *)relay_in + n, whole - n, 5000);
        if (more <= 0) return -1;
        n += more;
    }
    if (kind == WS_TRANSPORT_OPCODES_CLOSE || whole > (int)RELAY_MESSAGE) return -1;
    if (kind == WS_TRANSPORT_OPCODES_PING) esp_transport_ws_send_raw(relay, (ws_transport_opcodes_t)(WS_TRANSPORT_OPCODES_PONG | WS_TRANSPORT_OPCODES_FIN), (const char *)relay_in, n, 1000);
    text = kind == WS_TRANSPORT_OPCODES_TEXT;
    return kind == WS_TRANSPORT_OPCODES_TEXT || kind == WS_TRANSPORT_OPCODES_BINARY ? n : 0;
}

// Out to the relay for a room, then the two queues until the room is no longer wanted.
static void relay_task(void *) {
    xSemaphoreTake(guard, portMAX_DELAY);
    String url = relay_url, host, path = "/host";
    xSemaphoreGive(guard);
    bool tls = url.startsWith("wss://"), text = false;
    url = url.substring(url.indexOf("://") + 3);
    int slash = url.indexOf('/');
    if (slash >= 0) {
        path = url.substring(slash) + (url.endsWith("/") ? "host" : "/host");
        url = url.substring(0, slash);
    }
    int colon = url.indexOf(':');
    int port = colon < 0 ? (tls ? 443 : 80) : url.substring(colon + 1).toInt();
    host = colon < 0 ? url : url.substring(0, colon);
    esp_transport_handle_t under = tls ? esp_transport_ssl_init() : esp_transport_tcp_init();
    if (tls) esp_transport_ssl_crt_bundle_attach(under, esp_crt_bundle_attach);
    esp_transport_handle_t relay = esp_transport_ws_init(under);
    esp_transport_ws_set_path(relay, path.c_str());
    // The relay greets with the code, but what arrives with the handshake is lost in this
    // transport: ask for it again.
    int n = esp_transport_connect(relay, host.c_str(), port, 8000) < 0 || !relay_say(relay, "?") ? -1 : relay_read(relay, text, 8000);
    String hello = n > 0 && text ? String((const char *)relay_in, n) : String();
    int on = 1;                                                 // small messages, each sent at once
    setsockopt(esp_transport_get_socket(relay), IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    xSemaphoreTake(guard, portMAX_DELAY);
    if (field(hello, "relay") == "room") {
        relay_code = field(hello, "code");
        relay_up = true;
        logf("netplay: relay: room %s", relay_code.c_str());
        relay_say(relay, "turn");                               // a pass to a TURN server, if this relay gives them
    } else {
        relay_wanted = false;
        problem = "could not open a room on the relay";
        logf("netplay: relay: no room from %s (%d)", host.c_str(), n);
    }
    xSemaphoreGive(guard);
    for (uint32_t spoke = millis(); relay_up && relay_wanted;) {
        bool idle = true, lost = false;
        for (int length; !lost && (length = get(to_relay, relay_out)) >= 0; idle = false) {
            spoke = millis();
            lost = esp_transport_ws_send_raw(relay, (ws_transport_opcodes_t)(WS_TRANSPORT_OPCODES_BINARY | WS_TRANSPORT_OPCODES_FIN),
                                             (const char *)relay_out, length, 8000) < 0;
            slowest[0] = max(slowest[0], (uint32_t)(millis() - spoke));
        }
        uint8_t words = 0;
        for (; !lost && (n = relay_read(relay, text, idle ? 1 : 0)) != 0; idle = true) {
            words = text;
            lost = n < 0;
            while (!lost && !put(from_relay, &words, 1, relay_in, n) && relay_wanted) delay(2);
        }
        if (!lost && millis() - spoke > 25000) {                 // (the relay answers "pong" without waking the room)
            spoke = millis();
            lost = !relay_say(relay, "ping");
        }
        if (lost) relay_ended = true;
        if (lost) break;
    }
    relay_up = false;
    esp_transport_close(relay);
    esp_transport_destroy(relay);
    esp_transport_destroy(under);
    relay_runs = nullptr;
    vTaskDelete(nullptr);
}

// Datagrams from a player of the relay, by any way.
static void batch_in(uint8_t via, const uint8_t *body, int n) {
    sockaddr_in from = {};
    from.sin_port = via;
    for (int at = 0; at < n && at + 1 + body[at] <= n; at += 1 + body[at]) {
        if (body[at] >= 2 && body[at + 1] == 0xC6) {
            direct[via - 1].hears = body[at + 2] & 1;
            direct[via - 1].hears_straight = body[at + 2] & 2;
        } else {
            datagram(body + at + 1, body[at], from);
        }
    }
}

// This side's addresses, and what this player is to put in front of what they send straight.
static void tell(uint8_t seat) {
    uint8_t all[26];
    turn_ready(all);
    turn_own(all + 6, all + 12);
    memcpy(all + 18, direct[seat].mine, 8);
    relay_send(seat + 1, 'a', all, sizeof all);
}

static void relay_message(uint8_t *m, int n) {
    uint8_t via = m[0];
    char kind = n > 1 ? m[1] : 0;
    const uint8_t *body = m + 2;
    n -= 2;
    if (via < 1 || via > 3 || n < 0) return;
    int in_lobby = -1, in_game = -1, free_lobby = -1, free_game = -1;
    for (int i = PEERS - 1; i >= 0; i--) {
        if (lobby[i].via == via) in_lobby = i;
        if (game[i].via == via) in_game = i;
        if (lobby[i].fd < 0 && !lobby[i].via) free_lobby = i;
        if (game[i].fd < 0 && !game[i].via) free_game = i;
    }
    if (kind == 'l') {
        if (in_lobby < 0 && (in_lobby = free_lobby) >= 0) {
            lobby[in_lobby] = Lobby();
            lobby[in_lobby].via = via;
            lobby[in_lobby].open = true;
        }
        if (in_lobby >= 0) on_message(in_lobby, String((const char *)body, n));
    } else if (kind == 'L') {
        if (in_lobby >= 0) lobby_gone(in_lobby);
    } else if (kind == 't') {
        if (in_game < 0 && (in_game = free_game) >= 0) {
            game[in_game] = Game();
            game[in_game].via = via;
        }
        if (in_game < 0) return;
        game[in_game].rx = body;
        game[in_game].rx_left = n;
        game_read(game[in_game]);
        game[in_game].rx_left = 0;
    } else if (kind == 'T') {
        if (in_game >= 0) game[in_game] = Game();
    } else if (kind == 'u') {
        batch_in(via, body, n);
    } else if (kind == 'a' && n >= 6) {
        Direct &d = direct[via - 1];
        if (d.known) turn_forget(d.at);
        d = Direct();
        memcpy(d.at, body, 6);
        d.known = true;
        if (n >= 26) {
            memcpy(d.tries, body + 6, 12);
            memcpy(d.theirs, body + 18, 8);
            d.can_try = true;
        }
        esp_fill_random(d.mine, sizeof d.mine);
        turn_permit(d.at);
        if (turn_ready(nullptr)) tell(via - 1);
    }
}

static bool heard_lately(uint32_t when) { return when && millis() - when < 3000; }

// 2: straight to this player, 1: over TURN, 0: through the room.
static int way(uint8_t seat) {
    const Direct &d = direct[seat];
    if (!d.known || !turn_ready(nullptr)) return 0;
    if (d.hears_straight && heard_lately(d.heard_straight)) return 2;
    return d.hears && heard_lately(d.heard);
}

static void straight(const Direct &d, const uint8_t to[6], const uint8_t *data, size_t length) {
    static uint8_t packet[8 + BATCH];
    if (length > BATCH) return;
    memcpy(packet, d.theirs, 8);
    memcpy(packet + 8, data, length);
    turn_direct(to, packet, 8 + length);
}

// Over TURN: what the players sent, a probe to each twice a second, and this side's address
// to them once there is one.
static void turn_turn() {
    uint8_t from[6];
    uint32_t now = millis() ? millis() : 1;
    bool is_straight = false;
    for (int n; (n = turn_receive(from, relay_one, RELAY_MESSAGE, is_straight)) > 0;) {
        for (uint8_t seat = 0; seat < 3; seat++) {
            Direct &d = direct[seat];
            if (!d.known) continue;
            if (is_straight && n > 8 && !memcmp(d.mine, relay_one, 8)) {
                memcpy(d.straight, from, 6);
                d.heard_straight = now;
                batch_in(seat + 1, relay_one + 8, n - 8);
            } else if (!is_straight && !memcmp(d.at, from, 6)) {
                d.heard = now;
                batch_in(seat + 1, relay_one, n);
            }
        }
    }
    if (!turn_ready(nullptr)) {
        turn_told = false;
        return;
    }
    for (uint8_t seat = 0; seat < 3; seat++) {
        Direct &d = direct[seat];
        if (!d.known) continue;
        if (!turn_told) tell(seat);
        if (now - d.probed < 500) continue;
        d.probed = now;
        const uint8_t probe[3] = {2, 0xC6, (uint8_t)(heard_lately(d.heard) | heard_lately(d.heard_straight) << 1)};
        turn_send(d.at, probe, sizeof probe);
        if (d.can_try) {
            straight(d, d.tries[0], probe, sizeof probe);
            straight(d, d.tries[1], probe, sizeof probe);
            if (d.heard_straight && memcmp(d.straight, d.tries[0], 6) && memcmp(d.straight, d.tries[1], 6)) straight(d, d.straight, probe, sizeof probe);
        }
    }
    turn_told = true;
}

// With the room's lock held: what came, then what this turn left to send.
static void relay_turn() {
    if (relay_wanted && !relay_runs) {
        to_relay.head = to_relay.used = from_relay.head = from_relay.used = 0;
        to_relay.last_via = from_relay.last_via = 0;
        relay_ended = false;
        TaskHandle_t task = nullptr;
        xTaskCreate(relay_task, "relay", 10240, nullptr, 5, &task);     // (room for a TLS handshake)
        relay_runs = task;
    }
    if (relay_ended) {
        relay_ended = relay_wanted = false;
        logf("netplay: relay: the connection was lost");
        if (!problem.length()) problem = "the connection to the relay was lost";
    }
    if (!relay_up && !relay_wanted && relay_code.length()) {           // the room on the relay is over: so are its players
        relay_code = "";
        turn_stop();
        memset(batched, 0, sizeof batched);
        for (uint8_t via = 1; via <= 3; via++) relay_player_left(via);
    }
    for (int n; relay_up && (n = get(from_relay, relay_one)) >= 1;) {
        if (!relay_one[0]) {
            relay_message(relay_one + 1, n - 1);
        } else {
            String words((const char *)relay_one + 1, n - 1), what = field(words, "relay");
            if (what == "left") relay_player_left(number(words, "player", 0));
            if (what == "turn" && field(words, "username").length()) turn_start(field(words, "server"), field(words, "username"), field(words, "credential"));
        }
    }
    if (relay_code.length()) turn_turn();                  // (with no room of its own, the TURN client may be the joining side's)
    static uint32_t stamped[3];
    for (uint8_t seat = 0; seat < 3; seat++) {
        // The console's clock, behind the buttons it stamps: reads done, and when. A player far
        // away hands the console's buttons to the emulator at this pace, not at the network's.
        if (batched[seat] && running && reads != stamped[seat] && batched[seat] + 10 <= BATCH) {
            stamped[seat] = reads;
            uint8_t *s = batch[seat] + batched[seat];
            s[0] = 9;
            s[1] = 0xC5;
            put32(s + 2, reads);
            put32(s + 6, read_at);
            batched[seat] += 10;
        }
        int by = batched[seat] ? way(seat) : 0;
        if (by == 2) straight(direct[seat], direct[seat].straight, batch[seat], batched[seat]);
        else if (by == 1) turn_send(direct[seat].at, batch[seat], batched[seat]);
        else if (batched[seat]) relay_send(seat + 1, 'u', batch[seat], batched[seat]);
        batched[seat] = 0;
    }
}

// ---------------------------------------------------------------- the console's part

static void begin_game() {
    running = true;
    reads = slots = stalls = stalled_ms = 0;
    memset(slowest, 0, sizeof slowest);
    gone = 0;
    have_settings = false;
    memset(fixed, 0, sizeof fixed);
    memset(pending, 0, sizeof pending);
    memset(progress, 0, sizeof progress);
    memset(registered, 0, sizeof registered);
    memset(has_address, 0, sizeof has_address);
    for (Save &s : saves) s.have = false;
    registered[me] = true;                                  // the console needs no socket to be in
    reg[me] = esp_random();
    plugin_of[me] = 1;
    // Player 1 owns the settings, resolved the way an emulator would: 2 counts per op, no
    // Expansion Pak, SI DMA 0x900, dynamic recompiler. And the saves, which come once the
    // console is in its menu (console_step).
    const uint32_t values[6] = {2, 0, 1, 0x900, 2, 0};
    for (int i = 0; i < 6; i++) put32(settings + i * 4, values[i]);
    have_settings = true;
    for (Lobby &c : lobby) {
        if (c.open && c.name.length()) reply(c, "begin_game", 0);
    }
    problem = "";
    logf("netplay: the game begins");
}

// The room's save is the console's own for this game, as the menu will load it: the file
// next to the ROM (or in its saves folder), given to the others under the kind its size says.
// Nothing of theirs is ever written here.
static void load_save() {
    for (Save &s : saves) memset(s.data, 0, s.size);        // (all zeros: no save of that kind)
    int slash = rom_path.lastIndexOf('/'), dot = rom_path.lastIndexOf('.');
    String folder = rom_path.substring(0, slash), name = rom_path.substring(slash, dot > slash ? dot : rom_path.length()) + ".sav";
    for (const String &file : {folder + "/saves" + name, folder + name}) {
        uint32_t got = 0, size = 0, at = 0;
        if (!menu_read(file, 0, scratch, 0x800, got, size) || !size) continue;
        Save *kind = size <= 0x800 ? &saves[1] : size == 0x8000 ? &saves[3] : size == 0x20000 ? &saves[2] : nullptr;
        for (; kind && at < size; at += got) {
            if (!menu_read(file, at, kind->data + at, size - at, got, size) || !got) break;
        }
        logf("netplay: the room plays with %s (%u bytes%s)", file.c_str(), (unsigned)size, kind && at >= size ? "" : ", not read");
        break;
    }
    for (Save &s : saves) s.have = true;
}

// Once the game has begun: the console back in its menu, its save for the others, then the
// game started here and fed.
static void console_step() {
    static enum { IDLE, MENU, LAUNCHED } step;
    static uint32_t since;
    static bool asked;
    if (!running) {
        step = IDLE;
        return;
    }
    uint8_t mask = 0;
    for (int i = 0; i < 4; i++) mask |= players[i].length() ? 1 << i : 0;
    if (step == IDLE) {
        step = MENU;
        asked = false;
        since = millis();
    }
    if (step == MENU) {
        if (!menu_up()) {
            if (!asked) {                                   // another game is running: leave it first
                asked = true;
                String refused = ra_leave_game();
                if (refused.length()) logf("netplay: the game that is running was not left (%s)", refused.c_str());
            }
            if (millis() - since > 40000) {
                problem = "the console is not in its menu";
                running = false;
            }
            return;
        }
        load_save();
        pad_start(mask, true, 1 << me);
        memset(run, 0, 64 * 4 * sizeof *run);
        for (int p = 0; p < 4; p++) fixed[p] = p == me ? 0 : ahead + 1;      // nobody holds anything yet
        for (uint32_t i = 0; i <= ahead; i++) memset(keys[i], 0, sizeof keys[i]);
        if (!pad_slots(0, run, ahead + 1) || !menu_launch(rom_path)) {
            problem = "the menu on the console did not start the game";
            running = false;
            pad_stop();
            return;
        }
        slots = ahead + 1;
        memset(slowest, 0, sizeof slowest);
        step = LAUNCHED;
        since = millis();
        return;
    }
    // Playing. What the console's own pad held at the reads it has answered: a fact, for everyone.
    uint32_t now = reads, pad = 0;
    if (!pad_progress(now, pad)) return;
    if (now != reads) since = read_at = millis();
    reads = now;
    bool news = false;
    if (fixed[me] < reads) {
        uint32_t held[16], n = min(reads - fixed[me], (uint32_t)16);
        if (pad_locals(fixed[me], held, n)) {
            for (uint32_t i = 0; i < n; i++) keys[(fixed[me] + i) % WINDOW][me] = __builtin_bswap32(held[i]);
            uint32_t from = fixed[me];
            fixed[me] += n;
            for (int p = 0; p < 4; p++) {
                if (p != me && has_address[p]) send_inputs(me, from, address[p], 3);
            }
        }
    }
    // The others': fixed a few reads ahead of the console, from the last thing each sent.
    for (int p = 0; p < 4; p++) {
        if (p == me || !(mask >> p & 1)) continue;
        uint32_t from = fixed[p];
        for (; fixed[p] <= reads + ahead; fixed[p]++) keys[fixed[p] % WINDOW][p] = pending[p];
        if (fixed[p] != from) {
            news = true;
            for (int q = 0; q < 4; q++) {
                if (q != me && has_address[q]) send_inputs(p, from, address[q], 3);
            }
        }
    }
    if (news || slots <= reads + ahead) {
        uint32_t upto = reads + ahead + 1;
        for (int p = 0; p < 4; p++) {                       // not too far ahead of another console
            if (console_player[p] && (mask >> p & 1) && !(gone >> (p + 1) & 1)) upto = min(upto, progress[p] + CONSOLE_LEAD + 1);
        }
        uint32_t n = upto > slots ? min(upto - slots, (uint32_t)64) : 0;
        static uint32_t held_since;                         // the game is at a read whose buttons it does not have: since when
        if (pad_on() && reads >= slots && !held_since) held_since = millis() | 1;
        for (uint32_t i = 0; i < n; i++) {
            for (int p = 0; p < 4; p++) run[i * 4 + p] = p == me ? 0 : __builtin_bswap32(keys[(slots + i) % WINDOW][p]);
        }
        if (n && pad_slots(slots, run, n)) slots += n;
        if (held_since && slots > reads) {                  // one wait, however many turns it took
            stalls++;
            stalled_ms += millis() - held_since;
            held_since = 0;
        }
    }
    if (!pad_on() && millis() - since > 30000) {
        problem = "the game on the console did not take the hook";
        running = false;
        pad_stop();
    }
}

// ---------------------------------------------------------------- the task

static void serve(void *) {
    for (Save &s : saves) s.data = (uint8_t *)ps_malloc(s.size);
    keys = (uint32_t (*)[4])ps_malloc(WINDOW * sizeof *keys);
    run = (uint32_t *)ps_malloc(64 * 4 * sizeof *run);
    scratch = (uint8_t *)ps_malloc(0x800);
    relay_in = (uint8_t *)ps_malloc(RELAY_MESSAGE);
    relay_out = (uint8_t *)ps_malloc(RELAY_MESSAGE);
    relay_one = (uint8_t *)ps_malloc(RELAY_MESSAGE + 1);
    for (Queue *q : {&to_relay, &from_relay}) {
        q->bytes = (uint8_t *)ps_malloc(QUEUE);
        q->lock = xSemaphoreCreateMutex();
    }
    for (uint8_t *&b : batch) b = (uint8_t *)ps_malloc(BATCH);
    for (;; delay(running ? 1 : 15)) {
        if (WiFi.status() != WL_CONNECTED) continue;
        if (listen_lobby < 0) {
            listen_lobby = listen_on(SOCK_STREAM, LOBBY_PORT);
            listen_game = listen_on(SOCK_STREAM, GAME_PORT);
            udp_find = listen_on(SOCK_DGRAM, LOBBY_PORT);
            udp_game = listen_on(SOCK_DGRAM, GAME_PORT);
        }
        xSemaphoreTake(guard, portMAX_DELAY);
        uint32_t began = millis();
        uint8_t ask;
        sockaddr_in from;
        socklen_t size = sizeof from;
        while (recvfrom(udp_find, &ask, 1, 0, (sockaddr *)&from, &size) == 1) {             // "who is a server?"
            String here = "{\"SC64 Link\":\"ws://" + WiFi.localIP().toString() + ":" + String(LOBBY_PORT) + "\"}";
            if (ask == 1) sendto(udp_find, here.c_str(), here.length(), 0, (sockaddr *)&from, size);
            size = sizeof from;
        }
        for (int fd; (fd = accept(listen_lobby, nullptr, nullptr)) >= 0;) {
            int slot = -1;
            for (int i = 0; i < PEERS; i++) slot = lobby[i].fd < 0 && !lobby[i].via && slot < 0 ? i : slot;
            if (slot < 0) {
                close(fd);
                continue;
            }
            nonblocking(fd);
            lobby[slot] = Lobby();
            lobby[slot].fd = fd;
        }
        for (int fd; (fd = accept(listen_game, nullptr, nullptr)) >= 0;) {
            int slot = -1;
            for (int i = 0; i < PEERS; i++) slot = game[i].fd < 0 && !game[i].via && slot < 0 ? i : slot;
            if (slot < 0) {
                close(fd);
                continue;
            }
            nonblocking(fd);
            game[slot] = Game();
            game[slot].fd = fd;
        }
        for (int i = 0; i < PEERS; i++) {
            if (lobby[i].fd >= 0) lobby_read(i);
            if (lobby[i].fd < 0 && !lobby[i].via && (lobby[i].open || lobby[i].name.length())) lobby_gone(i);
            if (game[i].fd >= 0) game_read(game[i]);
            if (game[i].via) game_owed(game[i]);
        }
        game_datagrams();
        uint32_t sockets = millis();
        console_step();
        uint32_t console = millis();
        relay_turn();
        slowest[1] = max(slowest[1], (uint32_t)(millis() - console));
        slowest[2] = max(slowest[2], console - sockets);
        slowest[3] = max(slowest[3], sockets - began);
        xSemaphoreGive(guard);
    }
}

void server_begin() {
    guard = xSemaphoreCreateMutex();
    xTaskCreate(serve, "server", 8192, nullptr, 5, nullptr);
}

// The console is ready to play this game with whoever comes: an emulator may now make a room
// for the same ROM, and a second console may join the room this opens right away.
void server_arm(const String &path, const String &md5, const String &name_of_room, int reads_ahead, const String &relay_at) {
    xSemaphoreTake(guard, portMAX_DELAY);
    if (!running) {
        close_room("armed again");
        armed = true;
        if (relay_at != relay_url) relay_wanted = false;        // another relay: the loop closes this one first
        relay_url = relay_at;
        rom_path = path;
        room_md5 = md5;
        room_md5.toUpperCase();
        room_name = name_of_room.length() ? name_of_room : String("SC64 Link");
        room_game = path.substring(path.lastIndexOf('/') + 1);
        room_features = "{}";
        ahead = constrain(reads_ahead, 1, 30);
        room_open = true;                                   // the console's own room, for another console to join
        owner = -1;
        players[0] = CONSOLE;
        problem = "";
    }
    xSemaphoreGive(guard);
    for (int waited = 0; relay_runs && !relay_wanted && waited < 500; waited++) delay(20);    // (its task is on its way out)
    relay_wanted = relay_at.length() > 0;
}

void server_start() {                                       // the console's own room: everybody is in
    xSemaphoreTake(guard, portMAX_DELAY);
    if (room_open && !running) begin_game();
    xSemaphoreGive(guard);
}

void server_stop() {
    xSemaphoreTake(guard, portMAX_DELAY);
    bool was = running;
    armed = false;
    relay_wanted = false;
    close_room("stopped");
    if (was) pad_stop();
    for (Game &g : game) {
        if (g.fd >= 0) close(g.fd);
        g = Game();
    }
    for (Lobby &c : lobby) {
        if (c.via) c = Lobby();
    }
    xSemaphoreGive(guard);
}

bool server_playing() { return running; }

String server_menu() {
    xSemaphoreTake(guard, portMAX_DELAY);
    int state = running ? 4 : !room_open ? 0 : relay_wanted && !relay_code.length() ? 2 : 3;
    String text = String(state) + "|" + relay_code;
    for (const String &p : players) text += "|" + p;
    xSemaphoreGive(guard);
    return text;
}

String server_json() {
    xSemaphoreTake(guard, portMAX_DELAY);
    String text = String("{\"state\":\"") + (running ? "playing" : room_open ? "room" : armed ? "waiting" : "off") + "\",\"host\":" + json(owner < 0) +
                  ",\"room\":" + json(room_name) + ",\"game\":" + json(room_game) + ",\"players\":[";
    for (int i = 0; i < 4; i++) text += (i ? "," : "") + json(players[i]);
    text += "],\"me\":" + String(me) + ",\"reads\":" + String(reads) + ",\"ahead\":" + String(ahead) + ",\"stalls\":" + String(stalls) +
            ",\"stalled_ms\":" + String(stalled_ms) + ",\"relay\":\"" + (relay_code.length() ? "on" : relay_wanted ? "connecting" : "off") +
            "\",\"code\":" + json(relay_code) + ",\"direct\":" + String((way(0) > 0) + (way(1) > 0) + (way(2) > 0)) + ",\"straight\":" + String((way(0) > 1) + (way(1) > 1) + (way(2) > 1)) + ",\"slowest_ms\":[" + String(slowest[0]) + "," + String(slowest[1]) + "," + String(slowest[2]) + "," +
            String(slowest[3]) + "],\"error\":" + json(problem) + "}";
    xSemaphoreGive(guard);
    return text;
}
