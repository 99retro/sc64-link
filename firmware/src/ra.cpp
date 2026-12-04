// RetroAchievements on the Link.
//
// The N64's RAM never appears on the cartridge bus, so N64FlashcartMenu (ra-link fork)
// installs a tiny agent with the game: once per video frame it copies the RAM ranges named
// in a list kept in cart memory into a snapshot in cart memory. This module is the other
// half: it runs rcheevos' rc_client, lets it tell us which bytes it reads, writes that list
// to the cart, pulls the snapshot over USB and evaluates the achievements on it.
//
// Control block in cart memory (big-endian):
//   +0x00    "SC64RA03"  written by the menu when it installs the agent
//   +0x08    u32 ROM size
//   +0x10    u32 list generation, bumped by us whenever the list changes
//   +0x400   u32[] ranges: RDRAM address (multiple of 16) | 16-byte blocks - 1; 0xFFFFFFFF ends
//   +0x10000 snapshot: the ranges back to back, in list order
// The agent's own state block (RDRAM 0x30) is listed first and last. The agent writes a
// snapshot front to back in one go, so one we read is whole exactly when the two copies
// match, and the counter in it tells one snapshot from the next.
//
// The agent takes the snapshot with the console's interrupts held off, so its size is the
// console's time: about 4 us per range and 0.2 us per byte, every frame. MAX_BLOCKS caps it.
//
// Softcore only: we see most frames, not all of them. What it must never do is unlock
// something that did not happen, hence the rule that a frame is only evaluated on a whole
// snapshot holding everything that frame reads (see read_memory).
#include <Arduino.h>
#include <LittleFS.h>
#include <MD5Builder.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <setjmp.h>
#include <vector>

#include "cart.h"
#include "json.h"
#include "leave_stub.h"
#include "popup.h"
#include "netplay.h"
#include "ra.h"
#include "rc_client.h"
#include "rc_consoles.h"
#include "server.h"

static const uint32_t MIRROR_BASE = 0x03800000;
static const uint32_t CB_LIST_GEN = 0x10, CB_LIST = 0x400, CB_SNAPSHOT = 0x10000;
static const uint32_t BLOCK = 16, RAM_MAX = 8 * 1024 * 1024;
// Blocks rc_client may ask for. Worst case (every block on its own) that is 242 ranges and
// about 1.7 ms of the console's time per frame; sets seen so far need far less. The agent
// stops at 256 ranges whatever happens.
static const uint32_t MAX_BLOCKS = 240;
static const uint32_t MAX_RANGES = MAX_BLOCKS + 2, SNAPSHOT_MAX = (2 * MAX_BLOCKS + 4) * BLOCK;
static const uint16_t WANTED = 0xFFFF;
// The agent's state, two blocks at RDRAM 0x30: +4 snapshots taken, +0x10 VI_STATUS and
// +0x14 VI_WIDTH as of that snapshot (agents from revision 2, which also draw overlays).
static const uint32_t STATE_BLOCK = 0x30 / BLOCK, STATE_BLOCKS = 2, STATE_BYTES = STATE_BLOCKS * BLOCK;
static const uint32_t ST_SEQ = 4, ST_VI_STATUS = 0x10, ST_VI_WIDTH = 0x14;
static const uint32_t CB_REVISION = 0x0C, CB_OVERLAY = 0x800;
// Agents from revision 3 leave the game when the overlay word has its top bit set: the rest
// is where in the control block the code to run is (n64/leave.S, put there when asked).
// The low half of that offset is zero on purpose: cart memory is written 16 bits at a time,
// and with the word at zero before, the agent can then only ever read zero or the whole thing.
static const uint32_t CB_LEAVE = 0x30000, OVERLAY_LEAVE = 0x80000000;
static const uint32_t OS_MEM_SIZE = 0x318;          // libultra osMemSize
static const uint32_t POLL_MS = 100, FRAME_MS = 5, PARK_MS = 5, PROBE_MS = 2000, STALE_MS = 5000;

static rc_client_t *rc;
static SemaphoreHandle_t state_lock;                // guards status and the login request
static String status = "starting", want_user, want_password, want_token, want_popup, want_popup_text, popup_label;
static bool want_popup_unlock;
static bool want_login, want_logout;
static volatile bool enabled;                       // off: the agent is left idle, games run untouched

static uint16_t *slot;                              // per RDRAM block: 0 unwanted, WANTED, or snapshot block + 1
static uint8_t snapshot[SNAPSHOT_MAX];
static uint32_t wanted, ranges, snapshot_bytes, last_seq, agent_revision, vi_status, vi_width;
static uint32_t ram_size, list_gen;
static bool list_changed, have_snapshot, full, in_frame;
static jmp_buf frame_abort;

// Debug aid: one 32-bit value (as RetroAchievements reads it) followed across every snapshot
// we evaluate, to tell "the game never set it" from "we never saw it".
static volatile uint32_t watch_address = 0xFFFFFFFF, watch_now, watch_seen, watch_changes;

// What the menu on the console and the web pages show. The last game's list is kept after
// the game closes: the menu can only ask while no game runs. Guarded by state_lock.
struct Shown {
    bool unlocked;
    uint32_t points;
    String title, description, badge;
};
static String shown_user, shown_game, shown_presence, shown_icon, unlock_title, unlock_text, unlock_badge;
static uint32_t shown_game_id, shown_points, unlock_points, unlock_time, unlock_count;
static uint32_t shown_unlocked, shown_total, shown_key = 0xFFFFFFFF;
static std::vector<Shown> shown;
static volatile int login_state;                    // of a login asked for: 0 idle or done, 1 in progress, 2 failed

static String game_title, last_unlock;
static uint32_t game_key[3];                        // ROM header CRC1, CRC2, ROM size
static bool game_loaded;
static uint32_t frames, aborted_frames;

static void set_status(const String &text) {
    xSemaphoreTake(state_lock, portMAX_DELAY);
    status = text;
    xSemaphoreGive(state_lock);
}

// ---------------------------------------------------------------- memory for rc_client

static bool want(uint32_t block) {
    if (slot[block]) return true;
    if (wanted == MAX_BLOCKS) {
        if (!full) logf("ra: this set reads more memory than the %lu blocks allowed, some achievements are off",
                        (unsigned long)MAX_BLOCKS);
        return !(full = true);
    }
    slot[block] = WANTED;
    wanted++;
    return list_changed = true;
}

// rc_client reads game memory through here, and that is also how we learn which bytes it
// needs. All reads of a frame happen before any achievement is tested, so when a read
// lands on memory that is not in the snapshot yet (typically the target of a pointer that
// just moved) the frame is abandoned: evaluating it on made-up zeroes could unlock something.
// Outside a frame (load-time validation) the answer only has to be "this address exists".
static uint32_t read_memory(uint32_t address, uint8_t *buffer, uint32_t num_bytes, rc_client_t *) {
    if (!num_bytes || address >= ram_size || num_bytes > ram_size - address) return 0;
    bool missing = !have_snapshot;
    for (uint32_t block = address / BLOCK; block <= (address + num_bytes - 1) / BLOCK; block++) {
        if (!want(block)) return 0;                 // over the cap: rc_client disables what needs it
        missing = missing || slot[block] == WANTED;
    }
    if (missing) {
        if (in_frame) longjmp(frame_abort, 1);
        memset(buffer, 0, num_bytes);
        return num_bytes;
    }
    // RetroAchievements addresses N64 memory the way emulators keep it: 32-bit words in
    // little-endian order. The console (and so the snapshot) is big-endian, which puts the
    // byte for address A at A ^ 3. Blocks are a multiple of 4 bytes, so it stays in the block.
    for (uint32_t i = 0; i < num_bytes; i++) {
        uint32_t a = (address + i) ^ 3;
        buffer[i] = snapshot[(slot[a / BLOCK] - 1) * BLOCK + a % BLOCK];
    }
    return num_bytes;
}

// ---------------------------------------------------------------- server calls

struct Body {
    char *data;
    size_t length;
};

static esp_err_t on_http(esp_http_client_event_t *event) {
    if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    Body *body = (Body *)event->user_data;
    char *grown = (char *)realloc(body->data, body->length + event->data_len + 1);
    if (!grown) return ESP_FAIL;
    memcpy(grown + body->length, event->data, event->data_len);
    body->data = grown;
    body->length += event->data_len;
    body->data[body->length] = 0;
    return ESP_OK;
}

// Blocking HTTPS request (certificates checked against the built-in bundle). rc_client is
// only ever driven from the RA task, so blocking it here is fine.
static void server_call(const rc_api_request_t *request, rc_client_server_callback_t callback, void *callback_data,
                        rc_client_t *client) {
    char agent[160];
    int n = snprintf(agent, sizeof agent, "SC64Link/%s (ESP32-S3; SummerCart64) ", LINK_VERSION);
    rc_client_get_user_agent_clause(client, agent + n, sizeof agent - n);
    Body body = {};
    esp_http_client_config_t config = {};
    config.url = request->url;
    config.user_agent = agent;
    config.timeout_ms = 30000;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = on_http;
    config.user_data = &body;
    esp_http_client_handle_t http = esp_http_client_init(&config);
    if (request->post_data) {
        esp_http_client_set_method(http, HTTP_METHOD_POST);
        esp_http_client_set_header(http, "Content-Type",
                                   request->content_type ? request->content_type : "application/x-www-form-urlencoded");
        esp_http_client_set_post_field(http, request->post_data, strlen(request->post_data));
    }
    rc_api_server_response_t response = {};
    response.http_status_code = esp_http_client_perform(http) == ESP_OK ? esp_http_client_get_status_code(http)
                                                                        : RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
    response.body = body.data ? body.data : "";
    response.body_length = body.length;
    // The achievement set as the server sent it, kept so that one that misbehaves here can be
    // read next to the console's memory (GET /ra/set). The answer holds no credentials.
    const char *what = request->post_data ? request->post_data : request->url;
    if (body.length && (strstr(what, "r=achievementsets") || strstr(what, "r=patch"))) {
        LittleFS.mkdir("/ra");
        File out = LittleFS.open("/ra/set.json", "w");
        out.write((const uint8_t *)body.data, body.length);
    }
    callback(&response, callback_data);
    esp_http_client_cleanup(http);
    free(body.data);
}

static void on_done(int result, const char *error_message, rc_client_t *, void *userdata) {
    *(int *)userdata = result;
    if (result != RC_OK) logf("ra: %s", error_message ? error_message : "request failed");
}

static void on_event(const rc_client_event_t *event, rc_client_t *) {
    switch (event->type) {
        case RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED:
            last_unlock = String(event->achievement->title) + " (" + String(event->achievement->points) + ")";     // with its points; no word, the TV side has eight languages
            {
                char image[160] = "";
                rc_client_achievement_get_image_url(event->achievement, RC_CLIENT_ACHIEVEMENT_STATE_UNLOCKED, image, sizeof image);
                xSemaphoreTake(state_lock, portMAX_DELAY);
                unlock_title = event->achievement->title;
                unlock_text = event->achievement->description;
                unlock_badge = image;
                unlock_points = event->achievement->points;
                unlock_time = time(nullptr);
                unlock_count++;
                String label = popup_label;
                xSemaphoreGive(state_lock);
                popup_show(label, last_unlock, event->achievement->description, image, agent_revision >= 2, vi_status, vi_width);
            }
            logf("ra: UNLOCKED %s", last_unlock.c_str());
            break;
        case RC_CLIENT_EVENT_GAME_COMPLETED:
            logf("ra: game completed");
            break;
        case RC_CLIENT_EVENT_SERVER_ERROR:
            logf("ra: server error in %s: %s", event->server_error->api, event->server_error->error_message);
            break;
        default:
            break;
    }
}

// ---------------------------------------------------------------- the cart side

// Turn the wanted blocks into the agent's range list. The agent must never walk a list that
// is half written, so: end the list at its first entry, give a snapshot in flight time to
// finish, write the rest, and only then put the first entry back. The snapshot's first
// block is blanked in between, so nothing laid out the old way can pass for a new one.
static bool write_list() {
    static uint8_t list[(MAX_RANGES + 1) * 4];
    uint32_t count = 0, bytes = 0;
    auto range = [&](uint32_t block, uint32_t blocks) {
        put32(list + count++ * 4, block * BLOCK | (blocks - 1));
        bytes += blocks * BLOCK;
    };
    range(STATE_BLOCK, STATE_BLOCKS);
    // ponytail: walks the whole map (a few ms); the list only changes when rc_client reads somewhere new
    for (uint32_t block = 0, end = ram_size / BLOCK; block < end;) {
        if (!slot[block]) {
            block++;
            continue;
        }
        // Up to 16 blocks per range. A range runs on across one unwanted block: copying 16
        // more bytes costs the console less than starting another range.
        uint32_t first = block, blocks = 0;
        while (blocks < 16 && block < end && (slot[block] || (blocks < 15 && block + 1 < end && slot[block + 1]))) {
            if (slot[block]) slot[block] = bytes / BLOCK + blocks + 1;
            block++;
            blocks++;
        }
        range(first, blocks);
    }
    range(STATE_BLOCK, STATE_BLOCKS);
    put32(list + count * 4, 0xFFFFFFFF);

    uint8_t stop[4], gen[4], blank[BLOCK];
    put32(stop, 0xFFFFFFFF);
    put32(gen, list_gen + 1);
    memset(blank, 0xFF, sizeof blank);
    if (!cart_take(2000)) return false;
    bool ok = cart_write(MIRROR_BASE + CB_LIST, stop, 4);
    if (ok) delay(PARK_MS);
    ok = ok && cart_write(MIRROR_BASE + CB_SNAPSHOT, blank, sizeof blank) &&
         cart_write(MIRROR_BASE + CB_LIST + 4, list + 4, count * 4) && cart_write(MIRROR_BASE + CB_LIST_GEN, gen, 4) &&
         cart_write(MIRROR_BASE + CB_LIST, list, 4);
    cart_give(ok);
    if (!ok) return false;
    list_gen++;
    list_changed = have_snapshot = false;
    ranges = count;
    snapshot_bytes = bytes;
    return true;
}

// Pull the snapshot. True when it is whole and not one we have already seen.
static bool read_snapshot() {
    if (!cart_take(2000)) return false;
    bool ok = cart_read(MIRROR_BASE + CB_SNAPSHOT, snapshot, snapshot_bytes);
    cart_give(ok);
    const uint8_t *head = snapshot, *tail = snapshot + snapshot_bytes - STATE_BYTES;
    if (!ok || be32(head) == 0xFFFFFFFF || memcmp(head, tail, STATE_BYTES)) {
        have_snapshot = false;                      // none yet, or the agent wrote while we read
        return false;
    }
    uint32_t seq = be32(head + ST_SEQ);
    bool fresh = !have_snapshot || seq != last_seq;
    have_snapshot = true;
    last_seq = seq;
    vi_status = be32(head + ST_VI_STATUS);
    vi_width = be32(head + ST_VI_WIDTH);
    return fresh;
}

struct Probe {
    bool agent;                                     // the menu installed the agent with this game
    uint32_t key[3], list_gen, revision;
    char title[21];
};

static bool probe(Probe &p) {
    uint8_t block[0x20], header[0x40];
    if (!cart_take(2000)) return false;
    bool ok = cart_read(MIRROR_BASE, block, sizeof block) && cart_read(0, header, sizeof header);
    cart_give(ok);
    if (!ok) return false;
    p.key[0] = be32(header + 0x10);
    p.key[1] = be32(header + 0x14);
    p.key[2] = be32(block + 8);
    p.list_gen = be32(block + CB_LIST_GEN);
    p.revision = be32(block + CB_REVISION);
    // The menu itself (CRC 0) can sit under a stale control block left by the last game.
    p.agent = !memcmp(block, "SC64RA03", 8) && be32(header) == 0x80371240 && (p.key[0] || p.key[1]);
    memcpy(p.title, header + 0x20, 20);
    p.title[20] = 0;
    for (int i = 19; i >= 0 && (p.title[i] == ' ' || !p.title[i]); i--) p.title[i] = 0;
    return true;
}

// RetroAchievements identifies an N64 game by the MD5 of its ROM in big-endian order, which
// is how the menu loads it. Hashing takes about a second per MiB, so it is done once per ROM.
static bool rom_hash(const uint32_t key[3], char hash[33]) {
    char path[48];
    snprintf(path, sizeof path, "/ra/%08lX%08lX-%lu", (unsigned long)key[0], (unsigned long)key[1], (unsigned long)key[2]);
    if (LittleFS.exists(path)) {
        File cached = LittleFS.open(path, "r");
        if (cached.readBytes(hash, 32) == 32) {
            hash[32] = 0;
            return true;
        }
    }
    const uint32_t CHUNK = 64 * 1024;
    uint8_t *chunk = (uint8_t *)ps_malloc(CHUNK);
    if (!chunk) return false;
    MD5Builder md5;
    md5.begin();
    logf("ra: hashing the ROM (%lu MiB)", (unsigned long)(key[2] >> 20));
    bool ok = true;
    for (uint32_t offset = 0; ok && offset < key[2]; offset += CHUNK) {
        uint32_t n = min(CHUNK, key[2] - offset);
        ok = cart_take(5000);
        if (!ok) break;
        ok = cart_read(offset, chunk, n);
        cart_give(ok);
        md5.add(chunk, n);
    }
    free(chunk);
    if (!ok) return false;
    md5.calculate();
    md5.getChars(hash);
    LittleFS.mkdir("/ra");
    File out = LittleFS.open(path, "w");
    out.write((const uint8_t *)hash, 32);
    return true;
}

// Empty the list so the agent stops copying memory: all it does then is read one word from
// the cart per frame, which is the safe state for a game nobody is tracking.
static void park_agent() {
    uint8_t block[8], first[4], stop[4];
    put32(stop, 0xFFFFFFFF);
    if (!cart_take(2000)) return;
    bool ok = cart_read(MIRROR_BASE, block, sizeof block) && cart_read(MIRROR_BASE + CB_LIST, first, 4);
    if (ok && !memcmp(block, "SC64RA03", 8) && !first[0]) {
        uint8_t none[4] = {};
        ok = cart_write(MIRROR_BASE + CB_LIST, stop, 4) && cart_write(MIRROR_BASE + CB_OVERLAY, none, 4);
        if (ok) logf("ra: agent parked");
    }
    cart_give(ok);
}

static void unload_game() {
    if (game_loaded) logf("ra: %s closed", game_title.c_str());
    popup_clear();
    rc_client_unload_game(rc);
    game_loaded = false;
    game_title = "";
    memset(slot, 0, RAM_MAX / BLOCK * sizeof *slot);
    wanted = 0;
    full = have_snapshot = false;
}

static bool start_game(const Probe &p) {
    unload_game();
    // Two different snapshots prove the agent is running; osMemSize in them says how much
    // RAM the console has.
    ram_size = RAM_MAX;
    uint8_t none[4] = {};                           // a box left up by a Link that restarted
    if (cart_take(2000)) cart_give(cart_write(MIRROR_BASE + CB_OVERLAY, none, 4));
    want(OS_MEM_SIZE / BLOCK);
    uint32_t changes = 0;
    for (uint32_t start = millis(); changes < 2 && millis() - start < 5000; delay(FRAME_MS)) {
        if (list_changed && !write_list()) return false;
        changes += read_snapshot();
    }
    if (changes < 2) {
        logf("ra: the agent in %s is not taking snapshots", p.title);
        return false;
    }
    const uint8_t *os_mem_size = snapshot + (slot[OS_MEM_SIZE / BLOCK] - 1) * BLOCK + OS_MEM_SIZE % BLOCK;
    ram_size = be32(os_mem_size) == 0x800000 ? 0x800000 : 0x400000;

    char hash[33];
    if (!rom_hash(p.key, hash)) return false;
    int result = RC_NO_RESPONSE;
    rc_client_begin_load_game(rc, hash, on_done, &result);
    if (result != RC_OK) return false;

    rc_client_user_game_summary_t summary;
    rc_client_get_user_game_summary(rc, &summary);
    game_title = rc_client_get_game_info(rc)->title;
    memcpy(game_key, p.key, sizeof game_key);
    agent_revision = p.revision;
    game_loaded = true;
    frames = aborted_frames = 0;
    logf("ra: %s, %lu of %lu achievements unlocked, watching %lu blocks (%lu MiB console)", game_title.c_str(),
         (unsigned long)summary.num_unlocked_achievements, (unsigned long)summary.num_promoted_achievements,
         (unsigned long)wanted, (unsigned long)(ram_size >> 20));
    return true;
}

// ---------------------------------------------------------------- task

static bool logged_in() { return rc_client_get_user_info(rc) != nullptr; }

static void do_login(const String &user, const String &password, const String &token) {
    int result = RC_NO_RESPONSE;
    if (password.length()) {
        rc_client_begin_login_with_password(rc, user.c_str(), password.c_str(), on_done, &result);
    } else {
        rc_client_begin_login_with_token(rc, user.c_str(), token.c_str(), on_done, &result);
    }
    login_state = result == RC_OK ? 0 : 2;
    if (result != RC_OK) return;
    const rc_client_user_t *info = rc_client_get_user_info(rc);
    Preferences prefs;
    prefs.begin("ra");
    prefs.putString("user", info->username);
    prefs.putString("token", info->token);
    logf("ra: logged in as %s", info->display_name);
}

static void frame() {
    in_frame = true;
    if (setjmp(frame_abort) == 0) {
        rc_client_do_frame(rc);
        frames++;
    } else {
        aborted_frames++;                           // something was missing: nothing was tested
    }
    in_frame = false;
}

// The last game's list outlives a restart of the Link: one line for the game, one per
// achievement, fields separated by tabs.
static const char *const SHOWN_FILE = "/ra/last";

static String flat(const String &text) {
    String out = text;
    out.replace('\t', ' ');
    out.replace('\n', ' ');
    return out;
}

static void save_shown() {                           // with state_lock taken
    LittleFS.mkdir("/ra");
    File f = LittleFS.open(SHOWN_FILE, "w");
    if (!f) return;
    f.printf("%s\t%lu\t%lu\t%lu\t%lu\t%s\n", flat(shown_game).c_str(), (unsigned long)shown_unlocked, (unsigned long)shown_total,
             (unsigned long)shown_game_id, (unsigned long)shown_points, flat(shown_icon).c_str());
    for (const Shown &a : shown) {
        f.printf("%d\t%lu\t%s\t%s\t%s\n", a.unlocked ? 1 : 0, (unsigned long)a.points, flat(a.title).c_str(),
                 flat(a.description).c_str(), flat(a.badge).c_str());
    }
}

static void load_shown() {
    File f = LittleFS.open(SHOWN_FILE, "r");
    if (!f) return;
    auto field = [](String &line) {
        int tab = line.indexOf('\t');
        String value = tab < 0 ? line : line.substring(0, tab);
        line = tab < 0 ? "" : line.substring(tab + 1);
        return value;
    };
    String line = f.readStringUntil('\n');
    shown_game = field(line);
    shown_unlocked = field(line).toInt();
    shown_total = field(line).toInt();
    shown_game_id = field(line).toInt();
    shown_points = field(line).toInt();
    shown_icon = field(line);
    while (f.available() && shown.size() < 400) {
        line = f.readStringUntil('\n');
        Shown a;
        a.unlocked = field(line).toInt() != 0;
        a.points = field(line).toInt();
        a.title = field(line);
        a.description = field(line);
        a.badge = field(line);
        if (a.title.length()) shown.push_back(a);
    }
}

// Keep `shown` current: the list is rebuilt when the game or the number unlocked changes.
static void refresh_shown() {
    const rc_client_user_t *info = rc_client_get_user_info(rc);
    String user = info ? info->display_name : "";
    std::vector<Shown> list;
    rc_client_user_game_summary_t summary = {};
    uint32_t key = shown_key;
    if (game_loaded) {
        rc_client_get_user_game_summary(rc, &summary);
        key = rc_client_get_game_info(rc)->id * 1000 + summary.num_unlocked_achievements;
        rc_client_achievement_list_t *all = key == shown_key ? nullptr : rc_client_create_achievement_list(
            rc, RC_CLIENT_ACHIEVEMENT_CATEGORY_PROMOTED, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
        for (uint32_t b = 0; all && b < all->num_buckets; b++) {
            for (uint32_t i = 0; i < all->buckets[b].num_achievements; i++) {
                const rc_client_achievement_t *a = all->buckets[b].achievements[i];
                if (a->id >= 101000000) continue;                   // the client's own warnings ("Unknown Emulator")
                char badge[160] = "";
                rc_client_achievement_get_image_url(a, a->unlocked ? RC_CLIENT_ACHIEVEMENT_STATE_UNLOCKED : RC_CLIENT_ACHIEVEMENT_STATE_ACTIVE,
                                                    badge, sizeof badge);
                list.push_back({a->unlocked != 0, a->points, a->title, a->description, badge});
            }
        }
        if (all) rc_client_destroy_achievement_list(all);
    }
    char presence[160] = "", icon[160] = "";
    if (game_loaded) {
        rc_client_get_rich_presence_message(rc, presence, sizeof presence);
        rc_client_game_get_image_url(rc_client_get_game_info(rc), icon, sizeof icon);
    }
    xSemaphoreTake(state_lock, portMAX_DELAY);
    shown_user = user;
    shown_presence = presence;
    if (game_loaded) {
        shown_game = game_title;
        shown_icon = icon;
        shown_game_id = rc_client_get_game_info(rc)->id;
        shown_points = summary.points_unlocked;
        shown_unlocked = summary.num_unlocked_achievements;
        shown_total = summary.num_promoted_achievements;
        if (key != shown_key) {
            shown.swap(list);
            save_shown();
        }
        shown_key = key;
    }
    xSemaphoreGive(state_lock);
}

static void describe() {
    refresh_shown();
    String text;
    const rc_client_user_t *info = rc_client_get_user_info(rc);
    if (!enabled) {
        text = String("off") + (info ? String(" (logged in as ") + info->display_name + ")" : String(" (not logged in)"));
    } else if (!info) {
        text = "not logged in";
    } else {
        text = String("logged in as ") + info->display_name;
        if (game_loaded) {
            rc_client_user_game_summary_t summary;
            rc_client_get_user_game_summary(rc, &summary);
            text += "\n  game: " + game_title + ", " + String(summary.num_unlocked_achievements) + "/" +
                    String(summary.num_promoted_achievements) + " achievements";
            // The console's time: about 4 us per range and 0.2 us per byte, see agent.S.
            text += "\n  memory: " + String(snapshot_bytes) + " bytes in " + String(ranges) + " ranges per frame (about " +
                    String(ranges * 4 + snapshot_bytes / 5) + " us of the console's time), " + String(wanted) + "/" +
                    String(MAX_BLOCKS) + " blocks";
            text += "\n  frames: " + String(frames) + " evaluated, " + String(aborted_frames) + " skipped";
        } else {
            text += "\n  no game with the RetroAchievements agent running";
        }
        if (last_unlock.length()) text += "\n  last unlock: " + last_unlock;
        if (watch_address != 0xFFFFFFFF) {
            char line[96];
            snprintf(line, sizeof line, "\n  watch %06lx: now %08lx, bits seen %08lx, %lu changes", (unsigned long)watch_address,
                     (unsigned long)watch_now, (unsigned long)watch_seen, (unsigned long)watch_changes);
            text += line;
        }
        if (game_loaded) {
            // What the game is doing, as the achievement set describes it from memory, then
            // every achievement with its state.
            char presence[160] = "";
            rc_client_get_rich_presence_message(rc, presence, sizeof presence);
            if (presence[0]) text += String("\n  now: ") + presence;
            rc_client_achievement_list_t *all = rc_client_create_achievement_list(
                rc, RC_CLIENT_ACHIEVEMENT_CATEGORY_PROMOTED, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
            for (uint32_t b = 0; all && b < all->num_buckets; b++) {
                text += String("\n\n") + all->buckets[b].label + ":";
                for (uint32_t i = 0; i < all->buckets[b].num_achievements; i++) {
                    const rc_client_achievement_t *a = all->buckets[b].achievements[i];
                    text += String("\n  ") + (a->unlocked ? "[x] " : "[ ] ") + a->title + " (" + String(a->points) + ") - " +
                            a->description;
                    if (a->measured_progress[0]) text += String(" [") + a->measured_progress + "]";
                }
            }
            if (all) rc_client_destroy_achievement_list(all);
        }
    }
    set_status(text);
}

static void ra_task(void *) {
    uint32_t next_probe = 0, next_login = 0, next_describe = 0, alive = 0;
    for (;; delay(game_loaded ? FRAME_MS : POLL_MS)) {
        xSemaphoreTake(state_lock, portMAX_DELAY);
        bool login = want_login, logout = want_logout;
        String user = want_user, password = want_password, token = want_token;
        want_login = want_logout = false;
        want_password = "";
        xSemaphoreGive(state_lock);

        if (logout) {
            unload_game();
            rc_client_logout(rc);
            Preferences prefs;
            prefs.begin("ra");
            prefs.remove("user");
            prefs.remove("token");
            logf("ra: logged out");
        }
        if (WiFi.status() != WL_CONNECTED) continue;
        if (login) {
            do_login(user, password, token);
        } else if (!logged_in() && (int32_t)(millis() - next_login) >= 0) {
            next_login = millis() + 30000;
            Preferences prefs;
            prefs.begin("ra", true);
            if (prefs.isKey("token")) do_login(prefs.getString("user"), "", prefs.getString("token"));
        }
        if ((int32_t)(millis() - next_describe) >= 0) {
            next_describe = millis() + 1000;
            describe();
        }
        if (!cart_ready) continue;
        // Nobody is tracking, or the game is played over the network (the cartridge is the
        // players' then, and an achievement earned with someone else's buttons is not one):
        // keep the agent idle.
        if (!enabled || !logged_in() || server_playing() || netplay_playing()) {
            if (game_loaded) unload_game();
            if ((int32_t)(millis() - next_probe) >= 0) {
                next_probe = millis() + PROBE_MS;
                park_agent();
            }
            continue;
        }

        if ((int32_t)(millis() - next_probe) >= 0) {
            next_probe = millis() + PROBE_MS;
            Probe p;
            if (!probe(p)) continue;
            if (!p.agent) {
                if (game_loaded) unload_game();
                continue;
            }
            if (!game_loaded || memcmp(p.key, game_key, sizeof game_key)) {
                if (!start_game(p)) next_probe = millis() + 10000;
                alive = millis();
                continue;
            }
            if (p.list_gen != list_gen) {           // the game was started again: our list is gone
                have_snapshot = false;
                list_changed = true;
                rc_client_reset(rc);
            }
        }
        if (!game_loaded) continue;
        if (list_changed && !write_list()) continue;
        xSemaphoreTake(state_lock, portMAX_DELAY);       // a test box asked for on the web page
        String popup = want_popup, popup_text = want_popup_text, label = popup_label;
        bool as_unlock = want_popup_unlock;
        want_popup = "";
        xSemaphoreGive(state_lock);
        if (popup.length()) {                            // with the game's icon, to try the whole path
            char image[160] = "";
            rc_client_game_get_image_url(rc_client_get_game_info(rc), image, sizeof image);
            popup_show(as_unlock ? label : String("SC64 LINK"), popup, popup_text.length() ? popup_text : game_title, image,
                       agent_revision >= 2, vi_status, vi_width);
        }
        if (read_snapshot()) {
            alive = millis();
            uint8_t raw[4];
            if (watch_address != 0xFFFFFFFF && read_memory(watch_address, raw, 4, rc) == 4) {
                uint32_t value = raw[0] | (raw[1] << 8) | (raw[2] << 16) | ((uint32_t)raw[3] << 24);
                if (value != watch_now) watch_changes = watch_changes + 1;
                watch_now = value;
                watch_seen = watch_seen | value;
            }
            frame();
        } else if (millis() - alive > STALE_MS) {
            rc_client_idle(rc);                     // paused, reset or switched off: keep the session alive
        }
    }
}

// ---------------------------------------------------------------- public

void ra_begin() {
    state_lock = xSemaphoreCreateMutex();
    slot = (uint16_t *)ps_calloc(RAM_MAX / BLOCK, sizeof *slot);
    if (!slot) {
        status = "disabled: this board has no PSRAM";
        return logf("ra: %s", status.c_str());
    }
    Preferences prefs;
    prefs.begin("ra", true);
    enabled = prefs.getBool("on", false);
    popup_label = prefs.getString("label", "");
    if (popup_is_default_headline(popup_label.c_str())) popup_label = "";     // a copy of a default: follow the language
    prefs.end();
    load_shown();
    popup_begin();
    rc = rc_client_create(read_memory, server_call);
    rc_client_set_hardcore_enabled(rc, 0);          // softcore only, see the note at the top
    rc_client_set_event_handler(rc, on_event);
    rc_client_set_get_time_millisecs_function(rc, [](const rc_client_t *) -> rc_clock_t { return millis(); });
    rc_client_enable_logging(rc, RC_CLIENT_LOG_LEVEL_WARN,
                             [](const char *message, const rc_client_t *) { logf("ra: %s", message); });
    xTaskCreate(ra_task, "ra", 32768, nullptr, 1, nullptr);
}

// One field of a text sent to the menu: no separators, no control characters, cut to fit.
static String field(const String &text, unsigned limit) {
    String out = text.substring(0, limit);
    for (unsigned i = 0; i < out.length(); i++) {
        if (out[i] == '|' || (uint8_t)out[i] < 0x20) out[i] = ' ';
    }
    return out;
}

String ra_menu_status() {
    if (!state_lock) return "0||0||0|0|0";
    xSemaphoreTake(state_lock, portMAX_DELAY);
    String text = String(enabled ? 1 : 0) + "|" + field(shown_user, 32) + "|" + String(login_state) + "|" + field(shown_game, 48) +
                  "|" + String(shown_unlocked) + "|" + String(shown_total) + "|" + String(shown.size());
    xSemaphoreGive(state_lock);
    return text;
}

// For the web interface. "tracking": a game with the agent is running and being evaluated.
String ra_json() {
    if (!state_lock) return "{}";
    xSemaphoreTake(state_lock, portMAX_DELAY);
    String text = String("{\"enabled\":") + json((bool)enabled) + ",\"user\":" + json(shown_user) + ",\"login\":" +
                  String(login_state) + ",\"tracking\":" + json(game_loaded) + ",\"game\":" + json(shown_game) +
                  ",\"unlocked\":" + String(shown_unlocked) + ",\"total\":" + String(shown_total) + ",\"presence\":" +
                  json(shown_presence) + ",\"last_unlock\":" + json(last_unlock) + ",\"label\":" + json(popup_label) +
                  ",\"label_default\":" + json(popup_default_headline()) +
                  ",\"frames\":" + String(frames) + ",\"skipped\":" + String(aborted_frames) + ",\"bytes\":" +
                  String(snapshot_bytes) + ",\"ranges\":" + String(ranges) + ",\"draws\":" + json(agent_revision >= 2) +
                  ",\"game_id\":" + String(shown_game_id) + ",\"icon\":" + json(shown_icon) + ",\"points\":" + String(shown_points) +
                  // The last unlock since the Link started; "count" goes up by one with each.
                  ",\"unlock\":{\"count\":" + String(unlock_count) + ",\"title\":" + json(unlock_title) + ",\"description\":" +
                  json(unlock_text) + ",\"points\":" + String(unlock_points) + ",\"badge\":" + json(unlock_badge) + ",\"time\":" +
                  String(unlock_time) + "}}";
    xSemaphoreGive(state_lock);
    return text;
}

uint32_t ra_unlock_count() { return unlock_count; }

String ra_image_url(bool badge) {
    if (!state_lock) return "";
    xSemaphoreTake(state_lock, portMAX_DELAY);
    String url = badge ? unlock_badge : shown_icon;
    xSemaphoreGive(state_lock);
    return url;
}

// The agent is asked through the control block; whether RetroAchievements is on, logged in or
// following this game does not matter.
String ra_leave_game() {
    Probe p;
    if (!cart_ready || !probe(p)) return "the cartridge does not answer";
    if (!p.agent) return "no game with the agent is running";
    if (p.revision < 3) return "the menu on the console is too old to leave a game (needs revision 5)";
    popup_clear();                              // a box on screen writes the same word
    delay(300);
    uint8_t word[4], none[4] = {};
    put32(word, OVERLAY_LEAVE | CB_LEAVE);
    if (!cart_take(2000)) return "the cartridge is busy";
    bool ok = cart_write(MIRROR_BASE + CB_OVERLAY, none, 4) && cart_write(MIRROR_BASE + CB_LEAVE, LEAVE_STUB, sizeof LEAVE_STUB);
    if (ok) delay(50);                          // a few frames: no box left for the agent to draw
    ok = ok && cart_write(MIRROR_BASE + CB_OVERLAY, word, 4);
    cart_give(ok);
    logf("ra: %s asked to give the console back to the menu%s", p.title, ok ? "" : " (write failed)");
    return ok ? "" : "could not write to the cartridge";
}

// The last unlock as an event: {"event_type":"unlocked","title",...,"game"}.
String ra_unlock_json() {
    if (!state_lock) return "{}";
    xSemaphoreTake(state_lock, portMAX_DELAY);
    String text = String("{\"event_type\":\"unlocked\",\"title\":") + json(unlock_title) + ",\"description\":" + json(unlock_text) +
                  ",\"points\":" + String(unlock_points) + ",\"badge\":" + json(unlock_badge) + ",\"time\":" + String(unlock_time) +
                  ",\"game\":" + json(shown_game) + "}";
    xSemaphoreGive(state_lock);
    return text;
}

// [{"u":unlocked,"p":points,"t":title,"d":description,"b":badge URL}] of the last game tracked.
String ra_achievements_json() {
    String text = "[";
    if (!state_lock) return "[]";
    xSemaphoreTake(state_lock, portMAX_DELAY);
    for (size_t i = 0; i < shown.size(); i++) {
        text += String(i ? "," : "") + "{\"u\":" + json(shown[i].unlocked) + ",\"p\":" + String(shown[i].points) + ",\"t\":" +
                json(shown[i].title) + ",\"d\":" + json(shown[i].description) + ",\"b\":" + json(shown[i].badge) + "}";
    }
    xSemaphoreGive(state_lock);
    return text + "]";
}

String ra_menu_items(int first, int count) {
    String text = String(first);
    if (!state_lock) return text;
    xSemaphoreTake(state_lock, portMAX_DELAY);
    for (int i = max(first, 0); i < first + count && i < (int)shown.size(); i++) {
        text += String("|") + (shown[i].unlocked ? "1" : "0") + "\t" + String(shown[i].points) + "\t" + field(shown[i].title, 48) +
                "\t" + field(shown[i].description, 104);
    }
    xSemaphoreGive(state_lock);
    return text;
}

void ra_login(const String &user, const String &password, const String &token) {
    login_state = 1;
    xSemaphoreTake(state_lock, portMAX_DELAY);
    want_user = user;
    want_password = password;
    want_token = token;
    want_login = true;
    xSemaphoreGive(state_lock);
}

void ra_enable(bool on) {
    Preferences prefs;
    prefs.begin("ra");
    prefs.putBool("on", on);
    enabled = on;
    logf("ra: turned %s", on ? "on" : "off");
}

void ra_label(const String &text) {
    String label = popup_is_default_headline(text.c_str()) ? String("") : text;
    Preferences prefs;
    prefs.begin("ra");
    prefs.putString("label", label);
    xSemaphoreTake(state_lock, portMAX_DELAY);
    popup_label = label;
    xSemaphoreGive(state_lock);
}

void ra_popup(const String &title, const String &text, bool as_unlock) {
    xSemaphoreTake(state_lock, portMAX_DELAY);
    want_popup = title;
    want_popup_text = text;
    want_popup_unlock = as_unlock;
    xSemaphoreGive(state_lock);
}

void ra_watch(uint32_t address) {
    watch_address = 0xFFFFFFFF;
    watch_now = watch_seen = watch_changes = 0;
    watch_address = address;
}

void ra_logout() {
    login_state = 0;
    xSemaphoreTake(state_lock, portMAX_DELAY);
    want_logout = true;
    xSemaphoreGive(state_lock);
}

String ra_status() {
    if (!state_lock) return "starting";
    xSemaphoreTake(state_lock, portMAX_DELAY);
    String copy = status;
    xSemaphoreGive(state_lock);
    return copy;
}
