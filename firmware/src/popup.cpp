// The "achievement unlocked" box drawn over the running game.
//
// The Link renders the box, stores its pixels in cart memory and writes a list of rows; the
// agent then copies those rows from the cart into every frame buffer the game puts on
// screen (N64FlashcartMenu fork, src/boot/ra_agent/agent.S). Control block offsets:
//   +0x800   u32 row list in use (0x900 or 0xA00), 0: none   +0x804 u32 VI_WIDTH it is laid out for
//   +0x900, +0xA00  u32 pairs: byte offset from VI_ORIGIN, length - 1; 0xFFFFFFFF ends; 32 rows at most
//   +0x20000 pixels, rows back to back in list order
// The agent re-reads +0x800 once per video frame. So the box moves by writing the next row
// list into the slot that is not in use and then switching to it, and the pixels are only
// replaced while +0x800 has been zero for a couple of frames.
//
// The box costs the console time while it is up: about 0.2 us per byte for every new frame
// buffer, with interrupts held off (3 ms for this one). Keep it small and short-lived.
#include <Adafruit_GFX.h>
#include <PNGdec.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <new>

#include "cart.h"
#include "headlines.h"
#include "popup.h"

static const uint32_t MIRROR_BASE = 0x03800000, CB_OVERLAY = 0x800, CB_ROWS = 0x900, CB_PIXELS = 0x20000;
// Laid out for a 320 x 240, 16-bit frame buffer, the mode nearly every game runs in. Low on
// the screen: the agent draws shortly after the vertical interrupt and the beam must not
// get there first. BOTTOM leaves room for games whose picture is a little shorter. X and
// WIDTH are multiples of 4 pixels so every row is 8-byte aligned; HEIGHT is the agent's limit.
// A frame buffer 640 pixels wide gets the same box with every pixel twice as wide. Its rows
// stay where they are: such a buffer has 240 lines or 480, the Link cannot tell which, and
// line 216 is inside both (on 480 lines the box is half as tall and sits mid-screen).
static const int SCREEN_WIDTH = 320, X = 40, BOTTOM = 216, WIDTH = 240, HEIGHT = 32, BADGE = 32, MAX_SCALE = 2;
static const int SLIDE_ROWS = 4;
static const uint32_t SHOW_MS = 5000, STEP_MS = 40, SETTLE_MS = 50, IMAGE_MAX = 96 * 1024;
static const uint16_t BACK = 0x0865, GOLD = 0xFE60, WHITE = 0xFFFF, GREY = 0xB5B6;   // RGB565

struct Item {
    char headline[40], title[72], text[112], image_url[160];
    bool draws;
    uint32_t vi_status, vi_width;
};
static QueueHandle_t queue;
static volatile bool cancelled;
static const Headline *volatile headline = &HEADLINES[0];     // of the language in use

bool popup_language(const char *language) {
    for (const Headline &h : HEADLINES) {
        if (!strcmp(h.language, language)) {
            headline = &h;
            return true;
        }
    }
    return false;
}

const char *popup_default_headline() { return headline->shown; }

bool popup_is_default_headline(const char *text) {
    for (const Headline &h : HEADLINES) {
        if (!strcmp(h.shown, text)) return true;
    }
    return false;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

// ---------------------------------------------------------------- badge

struct Download {
    uint8_t *data;
    size_t length;
};

static esp_err_t on_http(esp_http_client_event_t *event) {
    if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    Download *d = (Download *)event->user_data;
    if (d->length + event->data_len > IMAGE_MAX) return ESP_FAIL;
    memcpy(d->data + d->length, event->data, event->data_len);
    d->length += event->data_len;
    return ESP_OK;
}

static PNG *png;
static uint16_t *image;                                     // the decoded PNG, RGB565
static int image_width, image_height;

static int on_line(PNGDRAW *line) {
    if (line->y < image_height) png->getLineAsRGB565(line, image + line->y * image_width, PNG_RGB565_LITTLE_ENDIAN, 0xFFFFFFFF);
    return 1;
}

// Fetch a PNG and shrink it to BADGE x BADGE (RGB565). Whole-number box filter: badges come
// as 64 x 64, where that is exactly two by two.
static bool load_badge(const char *url, uint16_t *badge) {
    if (!url[0]) return false;
    Download d = {(uint8_t *)ps_malloc(IMAGE_MAX), 0};
    if (!d.data) return false;
    char agent[64];
    snprintf(agent, sizeof agent, "SC64Link/%s (ESP32-S3; SummerCart64)", LINK_VERSION);
    esp_http_client_config_t config = {};
    config.url = url;
    config.user_agent = agent;
    config.timeout_ms = 8000;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = on_http;
    config.user_data = &d;
    esp_http_client_handle_t http = esp_http_client_init(&config);
    bool ok = esp_http_client_perform(http) == ESP_OK && esp_http_client_get_status_code(http) == 200;
    esp_http_client_cleanup(http);

    if (ok && !png) {
        void *room = ps_malloc(sizeof(PNG));
        if (room) png = new (room) PNG;
    }
    ok = ok && png && png->openRAM(d.data, d.length, on_line) == PNG_SUCCESS;
    if (ok) {
        image_width = png->getWidth();
        image_height = png->getHeight();
        ok = image_width >= BADGE && image_height >= BADGE && image_width <= 256 && image_height <= 256;
        image = ok ? (uint16_t *)ps_malloc(image_width * image_height * 2) : nullptr;
        ok = image && png->decode(nullptr, 0) == PNG_SUCCESS;
        int step_x = image_width / BADGE, step_y = image_height / BADGE;
        for (int y = 0; ok && y < BADGE; y++) {
            for (int x = 0; x < BADGE; x++) {
                uint32_t r = 0, g = 0, b = 0;
                for (int j = 0; j < step_y; j++) {
                    for (int i = 0; i < step_x; i++) {
                        uint16_t c = image[(y * image_height / BADGE + j) * image_width + x * image_width / BADGE + i];
                        r += c >> 11;
                        g += (c >> 5) & 0x3F;
                        b += c & 0x1F;
                    }
                }
                uint32_t n = step_x * step_y;
                badge[y * BADGE + x] = ((r / n) << 11) | ((g / n) << 5) | (b / n);
            }
        }
        free(image);
        image = nullptr;
        png->close();
    }
    free(d.data);
    return ok;
}

// ---------------------------------------------------------------- the cart side

static bool cart_do(uint32_t address, const uint8_t *data, uint32_t length) {
    if (!cart_take(2000)) return false;
    bool ok = true;
    for (uint32_t offset = 0; ok && offset < length; offset += 4080) {
        ok = cart_write(address + offset, data + offset, min(length - offset, (uint32_t)4080));
    }
    cart_give(ok);
    return ok;
}

// scale: 1 for a frame buffer 320 pixels wide, 2 for 640.
static bool select(uint32_t rows, int scale) {
    uint8_t words[8];
    put32(words, rows);
    put32(words + 4, SCREEN_WIDTH * scale);
    return cart_do(MIRROR_BASE + CB_OVERLAY, words, sizeof words);
}

// Show the top `visible` rows of the box, its lower part still below BOTTOM.
static bool slide(int visible, int step, int scale) {
    uint8_t rows[HEIGHT * 8];
    for (int row = 0; row < HEIGHT; row++) {
        put32(rows + row * 8, row < visible ? ((BOTTOM - visible + row) * SCREEN_WIDTH + X) * scale * 2 : 0xFFFFFFFF);
        put32(rows + row * 8 + 4, WIDTH * scale * 2 - 1);
    }
    uint32_t slot = CB_ROWS + (step & 1) * 0x100;
    return cart_do(MIRROR_BASE + slot, rows, sizeof rows) && select(slot, scale);
}

// ---------------------------------------------------------------- task

// The built-in font is ASCII: anything else becomes a question mark.
static String ascii(const char *utf8) {
    String out;
    for (const uint8_t *c = (const uint8_t *)utf8; *c; c++) {
        if (*c < 0x80) out += (char)*c;
        else if ((*c & 0xC0) == 0xC0) out += '?';
    }
    return out;
}

// What fits on one line of the box: the text, or its start up to a word's end and "...".
static String fit(const String &text, int chars) {
    if ((int)text.length() <= chars) return text;
    int cut = chars - 3, space = text.lastIndexOf(' ', cut);
    if (space >= chars / 2) cut = space;
    String out = text.substring(0, cut);
    out.trim();
    return out + "...";
}

static bool render(const Item &item, uint8_t *pixels, int scale) {
    static uint16_t badge[BADGE * BADGE];
    const int TEXT_X = BADGE + 5, CHARS = (WIDTH - TEXT_X - 4) / 6;      // 6 pixels per character
    GFXcanvas16 canvas(WIDTH, HEIGHT);
    if (!canvas.getBuffer()) return false;
    canvas.fillScreen(BACK);
    canvas.drawRect(BADGE, 0, WIDTH - BADGE, HEIGHT, GOLD);
    if (load_badge(item.image_url, badge)) {
        canvas.drawRGBBitmap(0, 0, badge, BADGE, BADGE);
    } else {
        canvas.fillRect(0, 0, BADGE, BADGE, GOLD);
    }
    canvas.setTextWrap(false);
    canvas.setTextColor(GOLD);
    const Headline *standard = item.headline[0] ? nullptr : headline;      // no headline given: the language's own
    if (standard && !standard->text) {
        canvas.drawBitmap(TEXT_X, 1, standard->bits, standard->width, standard->height, GOLD);
    } else {
        canvas.setCursor(TEXT_X, 3);
        canvas.print(fit(ascii(standard ? standard->text : item.headline), CHARS));
    }
    canvas.setTextColor(WHITE);
    canvas.setCursor(TEXT_X, 12);
    canvas.print(fit(ascii(item.title), CHARS));
    canvas.setTextColor(GREY);
    canvas.setCursor(TEXT_X, 21);
    canvas.print(fit(ascii(item.text), CHARS));
    // The N64 frame buffer is big-endian RGBA5551.
    const uint16_t *source = canvas.getBuffer();
    for (int i = 0; i < WIDTH * HEIGHT; i++) {
        uint16_t c = source[i], v = (c & 0xFFC0) | ((c & 0x1F) << 1) | 1;
        for (int copy = 0; copy < scale; copy++) {
            *pixels++ = v >> 8;
            *pixels++ = v;
        }
    }
    return true;
}

static void popup_task(void *) {
    uint8_t *pixels = (uint8_t *)ps_malloc(WIDTH * HEIGHT * 2 * MAX_SCALE);
    static Item item;
    for (;;) {
        xQueueReceive(queue, &item, portMAX_DELAY);
        cancelled = false;
        int scale = item.vi_width / SCREEN_WIDTH;
        if (!item.draws || (item.vi_status & 3) != 2 || item.vi_width % SCREEN_WIDTH || scale < 1 || scale > MAX_SCALE) {
            logf("popup: not drawn (agent %s, video mode %lu pixels wide, type %lu)", item.draws ? "draws" : "cannot draw",
                 (unsigned long)item.vi_width, (unsigned long)(item.vi_status & 3));
            continue;
        }
        if (!pixels || !render(item, pixels, scale)) {
            logf("popup: out of memory");
            continue;
        }
        if (cancelled || !cart_do(MIRROR_BASE + CB_PIXELS, pixels, WIDTH * HEIGHT * 2 * scale)) continue;
        logf("popup: \"%s\" on a picture %lu pixels wide", item.title, (unsigned long)item.vi_width);
        int step = 0;
        for (int visible = SLIDE_ROWS; visible <= HEIGHT && !cancelled; visible += SLIDE_ROWS, delay(STEP_MS)) slide(visible, step++, scale);
        for (uint32_t waited = 0; waited < SHOW_MS && !cancelled; waited += 50) delay(50);
        for (int visible = HEIGHT - SLIDE_ROWS; visible > 0 && !cancelled; visible -= SLIDE_ROWS, delay(STEP_MS)) slide(visible, step++, scale);
        for (int tries = 0; tries < 20 && !select(0, scale); tries++) delay(100);
        delay(SETTLE_MS);
    }
}

void popup_begin() {
    queue = xQueueCreate(4, sizeof(Item));
    xTaskCreate(popup_task, "popup", 12288, nullptr, 1, nullptr);
}

void popup_show(const String &headline, const String &title, const String &text, const String &image_url, bool draws,
                uint32_t vi_status, uint32_t vi_width) {
    static Item item;                                       // only ever called from the RetroAchievements task
    strlcpy(item.headline, headline.c_str(), sizeof item.headline);
    strlcpy(item.title, title.c_str(), sizeof item.title);
    strlcpy(item.text, text.c_str(), sizeof item.text);
    strlcpy(item.image_url, image_url.c_str(), sizeof item.image_url);
    item.draws = draws;
    item.vi_status = vi_status;
    item.vi_width = vi_width;
    if (queue && xQueueSend(queue, &item, 0) != pdTRUE) logf("popup: too many waiting, dropped \"%s\"", item.title);
}

void popup_clear() {
    if (!queue) return;
    xQueueReset(queue);
    cancelled = true;
}
