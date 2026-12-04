// A TURN client for online play: the Link and a player far away each hold an allocation on a
// TURN server and talk through the two, over UDP, by a shorter way than the relay's room.
//
// All of it runs in the server's task and nothing here waits (but turn_start looks the
// server's name up, once). Requests go one at a time; the first is refused on purpose (401,
// with the realm and a nonce), and what follows is signed.
//
// The same socket is the one for the straight way: the server says how it sees this socket
// from outside (the mapped address), a peer that can reach that, or the local address on the
// same network, sends to it as it is, and turn_direct() answers the same way.
//
// ponytail: Send and Data indications (36 bytes on every datagram), not channels: bind
// channels if the traffic is ever worth the saving. IPv4 and UDP to the server only.
#include <WiFi.h>
#include <lwip/sockets.h>
#include <mbedtls/md.h>
#include "cart.h"
#include "turn.h"

static const uint32_t COOKIE = 0x2112A442;
enum { ALLOCATE = 0x003, REFRESH = 0x004, PERMIT = 0x008, SEND = 0x016, DATA = 0x017 };
enum { USERNAME = 0x06, INTEGRITY = 0x08, ERROR_CODE = 0x09, LIFETIME = 0x0D, PEER = 0x12, PAYLOAD = 0x13, REALM = 0x14,
       NONCE = 0x15, RELAYED = 0x16, TRANSPORT = 0x19, MAPPED = 0x20 };
static const size_t PACKET = 1500;
static const uint32_t PERMIT_EVERY = 240000;            // a permission lasts five minutes

static int fd = -1;
static sockaddr_in server;
static String user, pass, realm, nonce;
static uint8_t key[16], relayed[6], mapped[6], *out, *in;          // (the two packets are in PSRAM)
static bool ready, signing;
static uint32_t refresh_due, counter;

struct Peer {
    uint8_t at[6];
    bool used;
    uint32_t due;
};
static Peer peers[3];

static struct {
    bool on, release;
    uint16_t method;
    int peer;
    uint8_t id[12];
    uint32_t sent;
    int tries;
} flight;

static uint16_t get16(const uint8_t *p) { return p[0] << 8 | p[1]; }
static void put16(uint8_t *p, uint16_t v) {
    p[0] = v >> 8;
    p[1] = v;
}
static bool due(uint32_t when) { return (int32_t)(millis() - when) >= 0; }

static size_t begin(uint16_t type, const uint8_t *id) {
    put16(out, type);
    put32(out + 4, COOKIE);
    memcpy(out + 8, id, 12);
    return 20;
}

static size_t attribute(size_t at, uint16_t type, const void *value, size_t length) {
    size_t padded = (length + 3) & ~3;
    put16(out + at, type);
    put16(out + at + 2, length);
    memcpy(out + at + 4, value, length);
    memset(out + at + 4 + length, 0, padded - length);
    return at + 4 + padded;
}

static const uint8_t *find(const uint8_t *a, size_t length, uint16_t type, size_t &n) {
    for (size_t at = 0; at + 4 <= length;) {
        size_t has = get16(a + at + 2);
        if (at + 4 + has > length) break;
        if (get16(a + at) == type) {
            n = has;
            return a + at + 4;
        }
        at += 4 + ((has + 3) & ~3);
    }
    return nullptr;
}

// An address as the protocol hides it (and back: it is its own inverse but for the layout).
static void hide(uint8_t x[8], const uint8_t at[6]) {
    const uint8_t mask[6] = {0x21, 0x12, 0xA4, 0x42, 0x21, 0x12};
    x[0] = 0;
    x[1] = 1;
    for (int i = 0; i < 2; i++) x[2 + i] = at[4 + i] ^ mask[4 + i];
    for (int i = 0; i < 4; i++) x[4 + i] = at[i] ^ mask[i];
}
static bool show(const uint8_t *x, size_t n, uint8_t at[6]) {
    const uint8_t mask[6] = {0x21, 0x12, 0xA4, 0x42, 0x21, 0x12};
    if (!x || n < 8 || x[1] != 1) return false;
    for (int i = 0; i < 2; i++) at[4 + i] = x[2 + i] ^ mask[4 + i];
    for (int i = 0; i < 4; i++) at[i] = x[4 + i] ^ mask[i];
    return true;
}

static void transmit(size_t length) { sendto(fd, out, length, 0, (const sockaddr *)&server, sizeof server); }

// The request in flight, built again from what it is (its number changes when it is refused).
static void request() {
    size_t at = begin(flight.method, flight.id);
    uint8_t value[8];
    if (flight.method == ALLOCATE) {
        const uint8_t udp[4] = {17, 0, 0, 0};
        at = attribute(at, TRANSPORT, udp, 4);
    } else if (flight.method == REFRESH) {
        put32(value, flight.release ? 0 : 600);
        at = attribute(at, LIFETIME, value, 4);
    } else {
        hide(value, peers[flight.peer].at);
        at = attribute(at, PEER, value, 8);
    }
    if (signing) {
        at = attribute(at, USERNAME, user.c_str(), user.length());
        at = attribute(at, REALM, realm.c_str(), realm.length());
        at = attribute(at, NONCE, nonce.c_str(), nonce.length());
        put16(out + 2, at - 20 + 24);                       // the signature counts itself in
        uint8_t mac[20];
        mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), key, sizeof key, out, at, mac);
        at = attribute(at, INTEGRITY, mac, 20);
    }
    put16(out + 2, at - 20);
    transmit(at);
    flight.sent = millis();
    flight.tries++;
}

static void ask(uint16_t method, int peer = -1, bool release = false) {
    flight.on = true;
    flight.method = method;
    flight.peer = peer;
    flight.release = release;
    flight.tries = 0;
    esp_fill_random(flight.id, sizeof flight.id);
    request();
}

static void shut() {
    if (fd >= 0) close(fd);
    fd = -1;
    ready = flight.on = false;
}

static void answered(uint16_t type, const uint8_t *a, size_t length) {
    size_t n = 0;
    const uint8_t *v;
    if ((type & 0x0110) == 0x0110) {
        v = find(a, length, ERROR_CODE, n);
        int code = v && n >= 4 ? (v[2] & 7) * 100 + v[3] : 0;
        const mbedtls_md_info_t *md5 = mbedtls_md_info_from_type(MBEDTLS_MD_MD5);
        if ((code == 401 || code == 438) && flight.tries < 6 && md5) {       // who is asking / with an old nonce: again, signed
            if ((v = find(a, length, REALM, n))) realm = String((const char *)v, n);
            if ((v = find(a, length, NONCE, n))) nonce = String((const char *)v, n);
            String secret = user + ":" + realm + ":" + pass;
            mbedtls_md(md5, (const uint8_t *)secret.c_str(), secret.length(), key);
            signing = true;
            esp_fill_random(flight.id, sizeof flight.id);
            return request();
        }
        logf("netplay: turn: refused (%d)", code);
        flight.on = false;
        if (flight.method == ALLOCATE) shut();
        else if (flight.method == PERMIT) peers[flight.peer].due = millis() + 5000;
        else refresh_due = millis() + 5000;
        return;
    }
    flight.on = false;
    if (flight.method == PERMIT) {
        peers[flight.peer].due = millis() + PERMIT_EVERY;
        return;
    }
    if (flight.method == REFRESH && flight.release) return shut();
    if (flight.method == ALLOCATE) {
        if (!show(find(a, length, RELAYED, n), n, relayed)) {
            logf("netplay: turn: an allocation with no address");
            return shut();
        }
        if (!show(find(a, length, MAPPED, n), n, mapped)) memset(mapped, 0, sizeof mapped);
        ready = true;
        logf("netplay: turn: allocated");
    }
    v = find(a, length, LIFETIME, n);
    refresh_due = millis() + (v && n >= 4 ? min(be32(v), (uint32_t)3600) : 600) * 500;      // at half its life
}

static void upkeep() {
    if (flight.on) {
        if (millis() - flight.sent < 500) return;
        if (flight.tries < 6) return request();
        logf("netplay: turn: no answer");
        flight.on = false;
        if (!ready || flight.release) return shut();
        if (flight.method == PERMIT) peers[flight.peer].due = millis() + 5000;
        else refresh_due = millis() + 5000;
        return;
    }
    if (!ready) return;
    if (due(refresh_due)) return ask(REFRESH);
    for (int i = 0; i < 3; i++) {
        if (peers[i].used && due(peers[i].due)) return ask(PERMIT, i);
    }
}

void turn_start(const String &at, const String &username, const String &credential) {
    turn_stop();
    if (!out) {
        out = (uint8_t *)ps_malloc(PACKET);
        in = (uint8_t *)ps_malloc(PACKET);
    }
    int colon = at.lastIndexOf(':');
    IPAddress ip;
    if (!out || !in || colon < 0 || !WiFi.hostByName(at.substring(0, colon).c_str(), ip)) {
        logf("netplay: turn: no server");
        return;
    }
    memset(&server, 0, sizeof server);
    server.sin_family = AF_INET;
    server.sin_addr.s_addr = (uint32_t)ip;
    server.sin_port = htons(at.substring(colon + 1).toInt());
    if ((fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0) return;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    user = username;
    pass = credential;
    signing = false;
    memset(peers, 0, sizeof peers);
    ask(ALLOCATE);
}

// The allocation is given back, said once: if that is lost, it runs out by itself.
void turn_stop() {
    if (fd >= 0 && ready) {
        flight.on = false;
        ask(REFRESH, -1, true);
    }
    shut();
}

bool turn_ready(uint8_t at[6]) {
    if (ready && at) memcpy(at, relayed, 6);
    return ready;
}

void turn_own(uint8_t outside[6], uint8_t local[6]) {
    sockaddr_in here = {};
    socklen_t size = sizeof here;
    getsockname(fd, (sockaddr *)&here, &size);
    uint32_t ip = (uint32_t)WiFi.localIP();
    memcpy(outside, mapped, 6);
    memcpy(local, &ip, 4);
    memcpy(local + 4, &here.sin_port, 2);
}

void turn_direct(const uint8_t to[6], const uint8_t *data, size_t length) {
    if (fd < 0) return;
    sockaddr_in peer = {};
    peer.sin_family = AF_INET;
    memcpy(&peer.sin_addr.s_addr, to, 4);
    memcpy(&peer.sin_port, to + 4, 2);
    sendto(fd, data, length, 0, (const sockaddr *)&peer, sizeof peer);
}

void turn_permit(const uint8_t peer[6]) {
    int slot = -1;
    for (int i = 2; i >= 0; i--) {
        if (peers[i].used && !memcmp(peers[i].at, peer, 6)) return;
        if (!peers[i].used) slot = i;
    }
    if (slot < 0) return;
    memcpy(peers[slot].at, peer, 6);
    peers[slot].used = true;
    peers[slot].due = millis();
}

void turn_forget(const uint8_t peer[6]) {
    for (Peer &p : peers) {
        if (p.used && !memcmp(p.at, peer, 6)) p.used = false;
    }
}

void turn_send(const uint8_t peer[6], const uint8_t *data, size_t length) {
    if (!ready || length > PACKET - 60) return;
    uint8_t id[12] = {}, hidden[8];
    put32(id, ++counter);
    size_t at = begin(SEND, id);
    hide(hidden, peer);
    at = attribute(at, PEER, hidden, 8);
    at = attribute(at, PAYLOAD, data, length);
    put16(out + 2, at - 20);
    transmit(at);
}

int turn_receive(uint8_t peer[6], uint8_t *into, size_t room, bool &direct) {
    if (fd < 0) return 0;
    sockaddr_in from;
    socklen_t size = sizeof from;
    for (int n; (n = recvfrom(fd, in, PACKET, 0, (sockaddr *)&from, &size)) > 0; size = sizeof from) {
        if (from.sin_addr.s_addr != server.sin_addr.s_addr || from.sin_port != server.sin_port) {     // not the server: the straight way
            if ((size_t)n > room) continue;
            memcpy(peer, &from.sin_addr.s_addr, 4);
            memcpy(peer + 4, &from.sin_port, 2);
            memcpy(into, in, n);
            direct = true;
            return n;
        }
        direct = false;
        if (n < 20 || be32(in + 4) != COOKIE || get16(in + 2) + 20 > n) continue;
        uint16_t type = get16(in);
        size_t length = get16(in + 2), has = 0, has_peer = 0;
        if (type == DATA) {
            const uint8_t *from = find(in + 20, length, PEER, has_peer), *data = find(in + 20, length, PAYLOAD, has);
            if (!data || !has || has > room || !show(from, has_peer, peer)) continue;
            memcpy(into, data, has);
            return has;
        }
        if (flight.on && !memcmp(in + 8, flight.id, 12)) answered(type, in + 20, length);
        if (fd < 0) return 0;
    }
    upkeep();
    return 0;
}
