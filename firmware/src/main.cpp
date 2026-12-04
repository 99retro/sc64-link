// SC64 Link: an ESP32-S3 that sits on the SummerCart64's USB port as its host and
// puts the cart on Wi-Fi.
//
//   N64 <-> SummerCart64 (FT232H, FT1248) <-USB-> ESP32-S3 <-Wi-Fi-> LAN
//
// What it does:
//   - TCP :9064 speaks the `sc64deployer server` protocol, so `sc64deployer -r <ip>:9064`
//     (and anything built on it) works with no PC attached to the cart.
//   - Keeps the cart RTC on network time.
//   - Answers the N64FlashcartMenu "SC64 Link" screen: Wi-Fi and clock status on the TV, and
//     picking a network and typing its password with the controller.
//   - Copies the running game's save off the cart whenever it changes; http://<ip>/saves
//     lists the copies (current + previous version of each) for download.
//   - RetroAchievements for games started with the menu's memory-mirror agent (ra.cpp);
//     http://<ip>/ra to log in.
//   - http://<ip>/ shows status and log, /wifi changes the network, ArduinoOTA updates it.
//
// The native USB port is the cart's, so the console log is on UART0 (the COM connector).
// The board must put 5 V on that port (USB-OTG solder jumper on YD-ESP32-S3 boards): the
// cart only enables its USB side when it senses VBUS.
//
// ponytail: no authentication anywhere (bridge, /wifi, OTA), same trust model as running
// `sc64deployer server 0.0.0.0:9064` on a PC. Add a password before this leaves a home LAN.
#include <Arduino.h>
#include <ArduinoOTA.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_rom_crc.h>
#include <qrcode.h>
#include <uri/UriBraces.h>
#include <esp_wifi.h>
#include <mbedtls/platform.h>
#include <stdarg.h>
#include <time.h>

#include "usb/usb_host.h"

#include "cart.h"
#include "json.h"
#include "mqtt.h"
#include "netplay.h"
#include "pad.h"
#include "popup.h"
#include "ra.h"
#include "drive.h"
#include "server.h"
#include "selfupdate.h"
#include "ui.h"
#include <Preferences.h>

static const char *FW_VERSION = "0.15.0";
const char *const LINK_VERSION = FW_VERSION;
// Where rooms for players on other networks are opened (relay/worker.js, which anyone can
// run for themselves: the address is a parameter of /api/online).
static const char *const RELAY = "wss://sc64-link-relay.udemyfreecourses.workers.dev";
static const uint16_t SC64_VID = 0x0403, SC64_PID = 0x6014;
static const uint16_t BRIDGE_PORT = 9064;
static const int USB_CHUNK = 4096;           // multiple of the bulk packet size
static const uint8_t FTDI_DSR = 0x20;        // modem status byte 0
static const uint8_t DATATYPE_TEXT = 1;      // libdragon/UNFLoader USB datatype
static const uint32_t FRAME_COMMAND = 1, FRAME_RESPONSE = 2, FRAME_PACKET = 3, FRAME_KEEPALIVE = 0xCAFEBEEF;
// ponytail: fixed to Brasilia time; make it a setting when someone in another zone uses this.
static const char *TIMEZONE = "<-03>3";
static const uint32_t RTC_SYNC_PERIOD_MS = 6UL * 60 * 60 * 1000;
static const uint32_t SAVE_POLL_MS = 30000;
static const uint32_t CONFIG_SAVE_TYPE = 6;

static WebServer web(80);
static String logbuf, cart_version = "?";
static SemaphoreHandle_t log_lock, xfer_done, cart_lock;
static QueueHandle_t new_devs;
static usb_host_client_handle_t client;
static usb_device_handle_t dev;
static usb_transfer_t *ctl, *bin, *bout;
static volatile bool gone, provisioning, clock_synced;
volatile bool cart_ready;
static volatile bool stream_dirty = true;    // someone else used the cart; listener must reset first
static volatile uint32_t sessions, menu_seen;
static char console_title[21];             // ROM header title of what the console is running, "" unknown
static uint8_t ep_in = 0x81, ep_out = 0x02, modem;
static int mps = 64;
static uint8_t rxbuf[USB_CHUNK];
static int rxn, rxp;
static uint32_t next_rtc_sync;
// Setup > Security and the light (prefs "system").
static String web_password;                // empty: the web interface, its API and updates ask for nothing
static volatile bool bridge_on = true;     // the sc64deployer bridge, which has no way to ask for a password
static volatile bool led_on = true;
static volatile bool restart_soon;
static volatile bool demo;                 // for screenshots: the TV is told a made-up network and address (not remembered)
static char tv_language[4] = "en";         // of what the Link shows on the TV: the box's headline, the menu's Link screens
#ifndef LED_PIN
#define LED_PIN 48                         // the RGB LED of the ESP32-S3 DevKitC-1 and its clones (38 on some)
#endif

void logf(const char *fmt, ...) {
    char line[200];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    Serial.println(line);
    xSemaphoreTake(log_lock, portMAX_DELAY);
    if (logbuf.length() > 6000) logbuf.remove(0, 3000);
    logbuf += line;
    logbuf += '\n';
    xSemaphoreGive(log_lock);
}

// ---------------------------------------------------------------- USB transport

static void xfer_cb(usb_transfer_t *) { xSemaphoreGive(xfer_done); }

// Submit a transfer and wait for it. A bulk transfer that times out is cancelled so
// its buffer can be reused; control transfers on this device never stall.
static bool run(usb_transfer_t *t, bool control, uint32_t ms = 1000) {
    t->device_handle = dev;
    t->callback = xfer_cb;
    esp_err_t err = control ? usb_host_transfer_submit_control(client, t) : usb_host_transfer_submit(t);
    if (err != ESP_OK) {
        logf("usb: submit failed 0x%x", err);
        return false;
    }
    if (xSemaphoreTake(xfer_done, pdMS_TO_TICKS(ms))) return t->status == USB_TRANSFER_STATUS_COMPLETED;
    logf("usb: transfer timeout (ep 0x%02x)", t->bEndpointAddress);
    if (!control) {
        usb_host_endpoint_halt(dev, t->bEndpointAddress);
        usb_host_endpoint_flush(dev, t->bEndpointAddress);
        xSemaphoreTake(xfer_done, pdMS_TO_TICKS(1000));
        usb_host_endpoint_clear(dev, t->bEndpointAddress);
    }
    return false;
}

// FTDI vendor request, no data stage. wIndex 1 = port A.
static bool ftdi(uint8_t request, uint16_t value) {
    usb_setup_packet_t *setup = (usb_setup_packet_t *)ctl->data_buffer;
    setup->bmRequestType = 0x40;
    setup->bRequest = request;
    setup->wValue = value;
    setup->wIndex = 1;
    setup->wLength = 0;
    ctl->num_bytes = sizeof(usb_setup_packet_t);
    ctl->bEndpointAddress = 0;
    return run(ctl, true);
}

// One bulk IN transfer. Every USB packet from an FTDI chip starts with 2 modem status
// bytes; strip them and keep the payload. Returns within the latency timer when idle.
static bool fill() {
    bin->num_bytes = USB_CHUNK;
    bin->bEndpointAddress = ep_in;
    if (!run(bin, false)) return false;
    rxn = rxp = 0;
    for (int off = 0; off < bin->actual_num_bytes; off += mps) {
        int n = min(mps, bin->actual_num_bytes - off);
        if (n < 2) break;
        modem = bin->data_buffer[off];
        memcpy(rxbuf + rxn, bin->data_buffer + off + 2, n - 2);
        rxn += n - 2;
    }
    return true;
}

// Read exactly n payload bytes (dst may be null to discard); ms is the idle limit.
static bool get(uint8_t *dst, uint32_t n, uint32_t ms) {
    uint32_t last = millis();
    while (n) {
        if (rxp == rxn) {
            if (millis() - last > ms || !fill()) return false;
            continue;
        }
        uint32_t k = min(n, (uint32_t)(rxn - rxp));
        if (dst) {
            memcpy(dst, rxbuf + rxp, k);
            dst += k;
        }
        rxp += k;
        n -= k;
        last = millis();
    }
    return true;
}

static bool wait_dsr(bool want) {
    for (uint32_t start = millis(); millis() - start < 1000;) {
        if (!fill()) return false;
        if (((modem & FTDI_DSR) != 0) == want) return true;
    }
    return false;
}

// SC64 reset handshake: DTR high -> wait DSR high -> purge -> DTR low -> wait DSR low.
static bool sc64_reset() {
    bool ok = ftdi(0, 1) && ftdi(1, 0x0101) && wait_dsr(true) && ftdi(0, 2) && ftdi(1, 0x0100) && wait_dsr(false);
    rxn = rxp = 0;
    return ok;
}

// Send a command (payload up to USB_CHUNK - 12 bytes), return the response length
// (-1 transport error, -2 ERR). Up to cap bytes of the response land in resp, the rest is
// discarded.
static int cmd(char id, uint32_t arg0, uint32_t arg1, uint8_t *resp, uint32_t cap, const uint8_t *data = nullptr,
               uint32_t length = 0) {
    uint8_t *p = bout->data_buffer;
    memcpy(p, "CMD", 3);
    p[3] = id;
    put32(p + 4, arg0);
    put32(p + 8, arg1);
    if (length) memcpy(p + 12, data, length);
    bout->num_bytes = 12 + length;
    bout->bEndpointAddress = ep_out;
    if (!run(bout, false)) return -1;
    for (;;) {
        uint8_t h[8];
        if (!get(h, 8, 2000)) return -1;
        uint32_t len = be32(h + 4);
        if (!memcmp(h, "PKT", 3)) {            // async packet, nobody is listening
            if (!get(nullptr, len, 2000)) return -1;
            continue;
        }
        bool ok = !memcmp(h, "CMP", 3), bad = !memcmp(h, "ERR", 3);
        if ((!ok && !bad) || h[3] != (uint8_t)id) return -1;
        uint32_t keep = min(len, cap);
        if (!get(resp, keep, 2000) || !get(nullptr, len - keep, 2000)) return -1;
        return ok ? (int)len : -2;
    }
}

static void attach(uint8_t addr) {
    usb_device_handle_t h;
    if (usb_host_device_open(client, addr, &h) != ESP_OK) return logf("usb: device_open failed");
    const usb_device_desc_t *desc;
    usb_host_get_device_descriptor(h, &desc);
    if (desc->idVendor != SC64_VID || desc->idProduct != SC64_PID) {   // hub, dock gadgets...
        logf("usb: ignoring device %04x:%04x", desc->idVendor, desc->idProduct);
        usb_host_device_close(client, h);
        return;
    }
    dev = h;
    const usb_config_desc_t *config;
    usb_host_get_active_config_descriptor(dev, &config);
    int offset = 0;
    const usb_standard_desc_t *d = (const usb_standard_desc_t *)config;
    while ((d = usb_parse_next_descriptor_of_type(d, config->wTotalLength, USB_B_DESCRIPTOR_TYPE_ENDPOINT, &offset))) {
        const usb_ep_desc_t *ep = (const usb_ep_desc_t *)d;
        if (ep->bEndpointAddress & 0x80) {
            ep_in = ep->bEndpointAddress;
            mps = ep->wMaxPacketSize;
        } else {
            ep_out = ep->bEndpointAddress;
        }
    }
    if (usb_host_interface_claim(client, dev, 0, 0) != ESP_OK) return logf("usb: interface_claim failed");
    // FTDI reset, 2 ms latency timer (status packet cadence when idle).
    if (!ftdi(0, 0) || !ftdi(9, 2)) return logf("usb: FTDI setup failed");

    xSemaphoreTake(cart_lock, portMAX_DELAY);
    uint8_t r[8];
    bool ok = sc64_reset() && cmd('v', 0, 0, r, 4) == 4 && !memcmp(r, "SCv2", 4) && cmd('V', 0, 0, r, 8) == 8;
    stream_dirty = true;
    xSemaphoreGive(cart_lock);
    if (!ok) return logf("cart: not answering (is 5 V reaching its USB port?)");
    char v[24];
    snprintf(v, sizeof v, "%d.%d.%lu", (r[0] << 8) | r[1], (r[2] << 8) | r[3], (unsigned long)be32(r + 4));
    cart_version = v;
    cart_ready = true;
    logf("cart: SummerCart64 firmware %s", v);
}

static void client_cb(const usb_host_client_event_msg_t *msg, void *) {
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        uint8_t addr = msg->new_dev.address;
        xQueueSend(new_devs, &addr, 0);
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE && msg->dev_gone.dev_hdl == dev) {
        gone = true;   // ponytail: no teardown path, loop() restarts the board
    }
}

static void usb_lib_task(void *) {
    for (;;) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
    }
}

static void usb_client_task(void *) {
    for (;;) usb_host_client_handle_events(client, portMAX_DELAY);
}

static void attach_task(void *) {
    for (;;) {
        uint8_t addr;
        if (xQueueReceive(new_devs, &addr, portMAX_DELAY)) attach(addr);
    }
}

// ---------------------------------------------------------------- TCP bridge

static bool handle_menu_text(char *text);

static bool tcp_read(WiFiClient &c, uint8_t *dst, uint32_t n, uint32_t ms) {
    uint32_t last = millis();
    while (n) {
        int k = c.read(dst, n);
        if (k > 0) {
            dst += k;
            n -= k;
            last = millis();
            continue;
        }
        if (!c.connected() || millis() - last > ms) return false;
        delay(1);
    }
    return true;
}

// Command frame: type(4) id(1) arg0(4) arg1(4) length(4) data -> "CMD" id arg0 arg1 data.
static bool forward_command(WiFiClient &c) {
    uint8_t h[17];
    if (!tcp_read(c, h, sizeof h, 10000) || be32(h) != FRAME_COMMAND) return false;
    uint32_t len = be32(h + 13);
    uint8_t *p = bout->data_buffer;
    memcpy(p, "CMD", 3);
    p[3] = h[4];
    memcpy(p + 4, h + 5, 8);
    uint32_t used = 12;
    do {
        uint32_t k = min(len, (uint32_t)USB_CHUNK - used);
        if (k && !tcp_read(c, p + used, k, 10000)) return false;
        bout->num_bytes = used + k;
        bout->bEndpointAddress = ep_out;
        if (!run(bout, false, 10000)) return false;
        len -= k;
        used = 0;
    } while (len);
    return true;
}

// "CMP"/"ERR"/"PKT" id length data -> response frame type(4) id(1) error(1) length(4) data,
// or packet frame type(4) id(1) length(4) data. Payloads are streamed, never buffered whole.
static bool forward_from_cart(WiFiClient &c) {
    if (rxp == rxn && !fill()) return false;
    while (rxp < rxn) {
        uint8_t h[8], out[10];
        if (!get(h, 8, 2000)) return false;
        uint32_t len = be32(h + 4);
        size_t n;
        uint8_t body[160] = {};
        bool small_text = !memcmp(h, "PKTU", 4) && len >= 5 && len < sizeof body;
        if (small_text) {
            // Requests from the menu to the Link are answered here even while a client is
            // connected; anything else in the packet goes on to the client untouched.
            if (!get(body, len, 2000)) return false;
            char text[sizeof body];
            memcpy(text, body + 4, sizeof body - 4);
            if (body[0] == DATATYPE_TEXT && handle_menu_text(text)) continue;
        }
        if (!memcmp(h, "PKT", 3)) {
            put32(out, FRAME_PACKET);
            out[4] = h[3];
            put32(out + 5, len);
            n = 9;
        } else if (!memcmp(h, "CMP", 3) || !memcmp(h, "ERR", 3)) {
            put32(out, FRAME_RESPONSE);
            out[4] = h[3];
            out[5] = h[0] == 'E';
            put32(out + 6, len);
            n = 10;
        } else {
            logf("bridge: unexpected bytes from the cart");
            return false;
        }
        if (c.write(out, n) != n) return false;
        if (small_text) {
            if (c.write(body, len) != len) return false;
            continue;
        }
        uint32_t last = millis();
        while (len) {
            if (rxp == rxn) {
                if (millis() - last > 5000 || !fill()) return false;
                continue;
            }
            uint32_t k = min(len, (uint32_t)(rxn - rxp));
            if (c.write(rxbuf + rxp, k) != k) return false;
            rxp += k;
            len -= k;
            last = millis();
        }
    }
    return true;
}

static void serve(WiFiClient &c) {
    if (!sc64_reset()) return logf("bridge: cart reset failed");
    uint32_t keepalive = millis();
    while (c.connected() && !gone) {
        if (c.available() && !forward_command(c)) break;
        if (!forward_from_cart(c)) break;
        if (millis() - keepalive > 5000) {
            keepalive = millis();
            uint8_t k[4];
            put32(k, FRAME_KEEPALIVE);
            if (c.write(k, 4) != 4) break;
        }
    }
}

// One client at a time, like the original server: the cart has a single command stream.
static void bridge_task(void *) {
    WiFiServer server(BRIDGE_PORT);
    server.begin();
    for (;;) {
        WiFiClient c = server.accept();
        if (!c) {
            delay(10);
            continue;
        }
        // (not during a game over the network: a bridge client has the cart to itself for as
        // long as it stays connected, and the game waits for every read's buttons)
        if (cart_ready && bridge_on && !netplay_playing() && !server_playing()) {
            c.setNoDelay(true);
            xSemaphoreTake(cart_lock, portMAX_DELAY);
            sessions = sessions + 1;
            serve(c);
            stream_dirty = true;
            xSemaphoreGive(cart_lock);
        }
        c.stop();
    }
}

// ---------------------------------------------------------------- menu on the N64

// Send a text command to the menu ("name payload"); it reads up to the NUL terminator
// (N64FlashcartMenu usb_comm.c).
static void tell_menu(const String &text) {
    uint8_t *p = bout->data_buffer;
    uint32_t n = min((uint32_t)text.length(), (uint32_t)USB_CHUNK - 13) + 1;
    memcpy(p, "CMDU", 4);
    put32(p + 4, DATATYPE_TEXT);
    put32(p + 8, n);
    memcpy(p + 12, text.c_str(), n - 1);
    p[12 + n - 1] = 0;
    bout->num_bytes = 12 + n;
    bout->bEndpointAddress = ep_out;
    run(bout, false);
    // The menu picks the data up on one of its next frames. Keep the cart until then: a
    // bridge client waiting for it starts with a USB reset, which would throw the answer away.
    delay(120);
}

// "link version|network|address|signal|clock_synced"
// RetroAchievements for the menu's screen; in screenshot mode under a made-up account name.
static String menu_ra_status() {
    String state = ra_menu_status();            // enabled|user|...
    int first = state.indexOf('|'), second = state.indexOf('|', first + 1);
    if (demo && second > first && second > first + 1) state = state.substring(0, first + 1) + "player1" + state.substring(second);
    return state;
}

// The language of the TV side. Remembered; false for one the Link does not have.
static bool set_tv_language(const char *language) {
    if (!popup_language(language)) return false;
    strlcpy(tv_language, language, sizeof tv_language);
    Preferences prefs;
    prefs.begin("system");
    prefs.putString("lang", tv_language);
    return true;
}

// ponytail: '|' inside a network name breaks the fields; escape it if that ever shows up.
static void answer_menu() {
    String network = provisioning ? String("SC64-Link (setup)") : WiFi.SSID();
    String address = provisioning ? String("192.168.4.1") : WiFi.localIP().toString();
    if (demo) {
        network = "Home";
        address = "192.168.1.64";
    }
    tell_menu(String("link ") + FW_VERSION + "|" + network + "|" + address + "|" + String(provisioning ? 0 : (int)WiFi.RSSI()) +
              "|" + String(clock_synced ? 1 : 0) + "|" + tv_language);
}

// The distinct networks in range, 8 at most.
static int scan_networks(String names[8], int signal[8]) {
    bool connected = WiFi.status() == WL_CONNECTED;
    if (!connected) {                           // a scan fails while the station keeps retrying
        WiFi.setAutoReconnect(false);
        WiFi.disconnect();
        delay(300);
    }
    int found = WiFi.scanNetworks(), listed = 0;
    for (int i = 0; i < found && listed < 8; i++) {
        String name = WiFi.SSID(i);
        bool skip = !name.length();
        for (int k = 0; k < listed; k++) skip = skip || names[k] == name;
        if (skip) continue;
        names[listed] = name;
        signal[listed++] = WiFi.RSSI(i);
    }
    WiFi.scanDelete();
    if (!connected) {
        WiFi.setAutoReconnect(true);
        WiFi.begin();
    }
    logf("wifi: scan found %d networks", found);
    return listed;
}

// "link-networks name|signal|name|signal|..."
static void send_networks() {
    String names[8], message = "link-networks ";
    int signal[8], count = scan_networks(names, signal);
    for (int i = 0; i < count; i++) {
        if (names[i].indexOf('|') < 0) message += names[i] + "|" + String(signal[i]) + "|";
    }
    tell_menu(message);
}

// Join a network picked on the TV or the web page. It is only written to flash once it has connected; a
// wrong password leaves the Link on the network it already had.
static bool try_wifi(const char *ssid, const char *pass) {
    wifi_config_t previous = {}, next = {};
    esp_wifi_get_config(WIFI_IF_STA, &previous);
    strlcpy((char *)next.sta.ssid, ssid, sizeof next.sta.ssid);
    strlcpy((char *)next.sta.password, pass, sizeof next.sta.password);
    WiFi.setAutoReconnect(false);
    WiFi.disconnect();
    delay(300);
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_config(WIFI_IF_STA, &next);
    esp_wifi_connect();
    bool ok = false;
    for (uint32_t start = millis(); !ok && millis() - start < 15000; delay(100)) ok = WiFi.status() == WL_CONNECTED;
    esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    if (ok) {
        esp_wifi_set_config(WIFI_IF_STA, &next);
    } else {
        WiFi.disconnect();
        delay(300);
        esp_wifi_set_config(WIFI_IF_STA, &previous);
        esp_wifi_connect();
    }
    WiFi.setAutoReconnect(true);
    logf("wifi: joining \"%s\": %s", ssid, ok ? "connected and saved" : "failed, back to the previous network");
    return ok;
}

// Online play asked for on the TV (the menu's "Play online" on a game): the menu names the
// ROM, the loop() reads it for its MD5 (through the menu, so not from here) and opens the room.
// With a code it is someone else's room, on another console's Link: this one joins it.
static char online_path[280], online_code[8];
static volatile bool online_asked, online_reading, online_failed, online_dropped, online_guest;
static volatile int online_known = -1;          // is the game known to work online: -1 not looked up yet

// Games that have been played online and stayed in step, by the MD5 of the ROM. The list on
// the project's page is asked first, so that a game can be added without new firmware.
static bool known_online(const String &md5) {
    static const char *const BUILT_IN[] = {"3A67D9986F54EB282924FCA4CD5F6DFF"};     // Mario Kart 64 (USA)
    String list;
    if (page_text("https://99retro.github.io/sc64-link/online-games.json", list)) {
        list.toUpperCase();
        return list.indexOf(md5) >= 0;
    }
    for (const char *known : BUILT_IN) {
        if (md5 == known) return true;
    }
    return false;
}

// "state|progress|code|player 1|...|player 4|known": 1 reading the game, 5 failed, else the
// room's (2 opening or entering, 3 open, 4 playing); known 1 when the game is known to work.
static String menu_online_status() {
    String known = "|" + String(online_known);
    if (online_asked || online_reading) return "1|" + String(online_reading ? netplay_md5_progress() : 0) + "|||||" + known;
    if (online_failed) return "5|0|||||" + known;
    String room = online_guest ? netplay_menu() : server_menu();
    return room.substring(0, 1) + "|0" + room.substring(1) + known;
}

// A QR code for the menu to draw: "size|" and the modules row by row, each row padded to
// whole bytes, in hex (a dark module is a 1, the first of a row the top bit). The encoder
// hands the code to a function, so it passes through here.
static String qr_drawn;
static void qr_take(esp_qrcode_handle_t code) {
    int size = esp_qrcode_get_size(code);
    qr_drawn = String(size) + "|";
    char pair[3];
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x += 8) {
            uint8_t bits = 0;
            for (int i = 0; i < 8; i++) bits |= (x + i < size && esp_qrcode_get_module(code, x + i, y)) << (7 - i);
            snprintf(pair, sizeof pair, "%02X", bits);
            qr_drawn += pair;
        }
    }
}

static String qr_for(const char *text) {
    qr_drawn = "0|";
    esp_qrcode_config_t config = ESP_QRCODE_CONFIG_DEFAULT();
    config.display_func = qr_take;
    config.max_qrcode_version = 8;                          // 49 modules a side: an address, not a letter
    esp_qrcode_generate(&config, text);
    return qr_drawn;
}

// Act on a text request from the menu; false when the text is not addressed to the Link.
static bool handle_menu_text(char *text) {
    char *pass;
    if (!strcmp(text, "link?")) {
        answer_menu();
    } else if (!strncmp(text, "link-lang ", 10)) {          // chosen on the TV
        set_tv_language(text + 10);
        answer_menu();
    } else if (!strcmp(text, "link-scan")) {
        send_networks();
    } else if (!strncmp(text, "link-wifi\t", 10) && (pass = strchr(text + 10, '\t'))) {
        *pass++ = 0;
        tell_menu(try_wifi(text + 10, pass) ? "link-wifi-result 1" : "link-wifi-result 0");
    } else if (!strncmp(text, "link-qr\t", 8)) {            // a QR code of this text, for the menu to draw
        tell_menu("link-qr " + qr_for(text + 8));
    } else if (!strncmp(text, "link-drive", 10)) {          // the save copies in Google Drive, from the menu's screen
        const char *request = text + 10;
        if (!strcmp(request, "-connect")) drive_connect();
        else if (!strcmp(request, "-disconnect")) drive_disconnect();
        else if (strcmp(request, "?")) return false;
        tell_menu("link-drive " + drive_menu());
    } else if (!strncmp(text, "link-online", 11)) {         // the room, from the menu's screen
        const char *request = text + 11;
        char *game;
        if (*request == '\t') {
            strlcpy(online_path, request + 1, sizeof online_path);
            online_code[0] = 0;
            online_failed = online_dropped = online_guest = false;
            online_known = -1;
            online_asked = true;
            logf("netplay: a room asked for on the TV, %s", online_path);
        } else if (!strncmp(request, "-join\t", 6) && (game = strchr(text + 17, '\t'))) {   // link-online-join <code> <path>
            *game++ = 0;
            strlcpy(online_code, text + 17, sizeof online_code);
            strlcpy(online_path, game, sizeof online_path);
            online_failed = online_dropped = false;
            online_guest = true;
            online_known = -1;
            online_asked = true;
            logf("netplay: joining room %s from the TV, %s", online_code, online_path);
        } else if (!strcmp(request, "-start")) {            // the console's own room: everybody is in
            server_start();
        } else if (!strcmp(request, "-stop")) {
            online_dropped = true;                          // (a read in progress ends in nothing)
            online_asked = online_failed = false;
            if (online_guest) netplay_stop();
            else server_stop();
            online_guest = false;
        } else if (strcmp(request, "?")) {
            return false;
        }
        tell_menu("link-online " + menu_online_status());
    } else if (!strncmp(text, "link-ra", 7)) {
        // RetroAchievements from the menu's screen; every request is answered with the state.
        const char *request = text + 7;
        if (!strncmp(request, "-list ", 6)) {
            tell_menu("link-ra-items " + ra_menu_items(atoi(request + 6), 10));
        } else {
            if (!strncmp(request, "-enable ", 8)) {
                ra_enable(request[8] == '1');
            } else if (!strcmp(request, "-logout")) {
                ra_logout();
            } else if (!strncmp(request, "-login\t", 7) && (pass = strchr(text + 14, '\t'))) {
                *pass++ = 0;
                logf("ra: login requested from the menu");
                ra_login(text + 14, pass, "");
            } else if (strcmp(request, "?")) {
                return false;
            }
            tell_menu("link-ra " + menu_ra_status());
        }
    } else {
        return false;
    }
    menu_seen = millis();
    return true;
}

// While nobody is bridging, read what the cart sends on its own and act on the menu's
// text packets ('U' packet: datatype(1) length(3) text).
static void listen_once() {
    if (stream_dirty) {
        if (!sc64_reset()) return;
        stream_dirty = false;
    }
    if (!fill()) return;
    while (rxp < rxn) {
        uint8_t h[8], body[320] = {};
        if (!get(h, 8, 500)) break;
        uint32_t len = be32(h + 4), keep = min(len, (uint32_t)sizeof body - 1);
        if (!get(body, keep, 500) || !get(nullptr, len - keep, 2000)) break;
        if (memcmp(h, "PKTU", 4) || len < 5 || body[0] != DATATYPE_TEXT) continue;
        handle_menu_text((char *)body + 4);     // NUL terminated by the zeroed buffer
    }
    if (rxp < rxn) stream_dirty = true;      // gave up mid-frame, resync next time
}

static void backup_save();
static void check_menu();
template <typename Sink> static bool mem_read(uint32_t address, uint32_t length, Sink sink);

// What the console is running, from the header of the ROM in cart memory: the menu
// ("N64FlashcartMenu") or the game it loaded.
static void read_console_title() {
    uint8_t header[0x40];
    uint32_t at = 0;
    if (!mem_read(0, sizeof header, [&](const uint8_t *d, uint32_t n) { memcpy(header + at, d, n); at += n; })) return;
    char title[21];
    memcpy(title, header + 0x20, 20);
    title[20] = 0;
    for (int i = 19; i >= 0 && (title[i] == ' ' || !title[i]); i--) title[i] = 0;
    for (int i = 0; title[i]; i++) if ((uint8_t)title[i] < 0x20 || (uint8_t)title[i] > 0x7E) title[i] = '?';
    memcpy(console_title, title, sizeof title);
}

static void listen_task(void *) {
    uint32_t next_backup = 0, next_title = 0;
    for (;;) {
        if (cart_ready && !gone && xSemaphoreTake(cart_lock, 0)) {
            if ((int32_t)(millis() - next_title) >= 0) {
                next_title = millis() + 4000;
                read_console_title();
                check_menu();
            }
            if ((int32_t)(millis() - next_backup) >= 0) {
                next_backup = millis() + SAVE_POLL_MS;
                backup_save();
                stream_dirty = true;
            }
            listen_once();
            xSemaphoreGive(cart_lock);
        }
        delay(50);
    }
}

// ---------------------------------------------------------------- save backup

// MEMORY_READ with the payload handed to `sink` in chunks, never buffered whole.
template <typename Sink> static bool mem_read(uint32_t address, uint32_t length, Sink sink) {
    uint8_t *p = bout->data_buffer, h[8], chunk[512];
    memcpy(p, "CMDm", 4);
    put32(p + 4, address);
    put32(p + 8, length);
    bout->num_bytes = 12;
    bout->bEndpointAddress = ep_out;
    if (!run(bout, false)) return false;
    for (;;) {                                  // skip async packets ahead of the response
        if (!get(h, 8, 2000)) return false;
        if (memcmp(h, "PKT", 3)) break;
        if (!get(nullptr, be32(h + 4), 2000)) return false;
    }
    if (memcmp(h, "CMPm", 4) || be32(h + 4) != length) return false;
    while (length) {
        uint32_t k = min(length, (uint32_t)sizeof chunk);
        if (!get(chunk, k, 2000)) return false;
        sink(chunk, k);
        length -= k;
    }
    return true;
}

// ---------------------------------------------------------------- cart access for other modules (cart.h)

bool cart_take(uint32_t wait_ms) {
    if (!cart_ready || !xSemaphoreTake(cart_lock, pdMS_TO_TICKS(wait_ms))) return false;
    if (stream_dirty) {
        if (!sc64_reset()) {
            xSemaphoreGive(cart_lock);
            return false;
        }
        stream_dirty = false;
    }
    return true;
}

void cart_give(bool ok) {
    if (!ok) stream_dirty = true;
    xSemaphoreGive(cart_lock);
}

bool cart_read(uint32_t address, uint8_t *dst, uint32_t length) {
    return mem_read(address, length, [&](const uint8_t *d, uint32_t n) {
        memcpy(dst, d, n);
        dst += n;
    });
}

bool cart_write(uint32_t address, const uint8_t *src, uint32_t length) {
    return length <= (uint32_t)USB_CHUNK - 12 && cmd('M', address, length, nullptr, 0, src, length) == 0;
}

// Where a save type (SC64 SAVE_TYPE config value) lives in the cart's memory space.
static bool save_area(uint32_t type, uint32_t &address, uint32_t &length, const char *&extension) {
    const uint32_t EEPROM = 0x05002000, SDRAM_SAVE = 0x03FE0000;
    switch (type) {
        case 1: address = EEPROM; length = 512; extension = "eep"; return true;
        case 2: address = EEPROM; length = 2048; extension = "eep"; return true;
        case 3: address = SDRAM_SAVE; length = 32 * 1024; extension = "sra"; return true;
        case 5: address = SDRAM_SAVE; length = 96 * 1024; extension = "sra"; return true;
        case 6: address = SDRAM_SAVE; length = 128 * 1024; extension = "sra"; return true;
        case 4:
        case 7: address = SDRAM_SAVE; length = 128 * 1024; extension = "fla"; return true;
    }
    return false;                               // saves disabled: the menu, or a game without one
}

static uint32_t file_crc(const String &path) {
    File f = LittleFS.open(path, "r");
    uint32_t crc = 0;
    uint8_t chunk[512];
    for (int n; f && (n = f.read(chunk, sizeof chunk)) > 0;) crc = esp_rom_crc32_le(crc, chunk, n);
    return crc;
}

// Copy the running game's save to flash when it has changed and settled (same contents on
// two polls in a row). The previous copy is kept as .bak.
// ponytail: when the filesystem fills up the copy just fails and is logged; prune old
// files here if someone actually collects that many games.
static void backup_save() {
    static String seen_path, stored_path;
    static uint32_t seen_crc, stored_crc;
    uint8_t r[4], header[0x40];
    uint32_t address, length, at = 0;
    const char *extension;
    if (!sc64_reset() || cmd('c', CONFIG_SAVE_TYPE, 0, r, 4) != 4) return;
    if (!save_area(be32(r), address, length, extension)) return;
    if (!mem_read(0, sizeof header, [&](const uint8_t *d, uint32_t n) { memcpy(header + at, d, n); at += n; })) return;

    // Name from the ROM header: title (0x20, 20 chars) + CRC1 (0x10), e.g. /saves/SUPER_MARIO_64-635A2BFF.eep
    String title;
    for (int i = 0x20; i < 0x34; i++) title += isalnum(header[i]) ? (char)header[i] : '_';
    while (title.endsWith("_")) title.remove(title.length() - 1);
    char id[12];
    snprintf(id, sizeof id, "-%08lX.", (unsigned long)be32(header + 0x10));
    String path = "/saves/" + title + id + extension;

    uint32_t crc = 0;
    bool blank = true;                          // untouched save area, every byte the same
    uint8_t first = 0;
    at = 0;
    if (!mem_read(address, length, [&](const uint8_t *d, uint32_t n) {
            if (!at) first = d[0];
            for (uint32_t i = 0; i < n; i++) blank = blank && d[i] == first;
            crc = esp_rom_crc32_le(crc, d, n);
            at += n;
        })) return;
    bool settled = path == seen_path && crc == seen_crc;
    seen_path = path;
    seen_crc = crc;
    if (blank || !settled) return;
    if (stored_path != path) {
        stored_path = path;
        stored_crc = LittleFS.exists(path) ? file_crc(path) : ~crc;
    }
    if (crc == stored_crc) return;

    File f = LittleFS.open(path + ".tmp", "w");
    uint32_t written_crc = 0;
    bool ok = f && mem_read(address, length, [&](const uint8_t *d, uint32_t n) {
        written_crc = esp_rom_crc32_le(written_crc, d, f.write(d, n));
    });
    f.close();
    if (!ok || written_crc != crc) {            // write error, or the game saved again meanwhile
        LittleFS.remove(path + ".tmp");
        return logf("saves: could not store %s", path.c_str());
    }
    LittleFS.remove(path + ".bak");
    LittleFS.rename(path, path + ".bak");
    LittleFS.rename(path + ".tmp", path);
    stored_crc = crc;
    logf("saves: backed up %s (%lu bytes)", path.c_str(), (unsigned long)length);
    drive_changed();
}

// ---------------------------------------------------------------- clock

static uint32_t bcd(int v) { return ((v / 10) << 4) | (v % 10); }

// Set the cart RTC from network time. Skipped (and retried soon) while a client holds the cart.
static void sync_rtc() {
    struct tm t;
    next_rtc_sync = millis() + 15000;
    if (!cart_ready || !getLocalTime(&t, 0)) return;
    if (!xSemaphoreTake(cart_lock, 0)) return;
    uint32_t time0 = (bcd(t.tm_wday ? t.tm_wday : 7) << 24) | (bcd(t.tm_hour) << 16) | (bcd(t.tm_min) << 8) | bcd(t.tm_sec);
    uint32_t time1 = (bcd(t.tm_year / 100) << 24) | (bcd(t.tm_year % 100) << 16) | (bcd(t.tm_mon + 1) << 8) | bcd(t.tm_mday);
    bool ok = sc64_reset() && cmd('T', time0, time1, nullptr, 0) == 0;
    stream_dirty = true;
    xSemaphoreGive(cart_lock);
    if (!ok) return logf("clock: could not set the cart RTC");
    clock_synced = true;
    next_rtc_sync = millis() + RTC_SYNC_PERIOD_MS;
    logf("clock: cart RTC set to %04d-%02d-%02d %02d:%02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
         t.tm_hour, t.tm_min, t.tm_sec);
}

// ---------------------------------------------------------------- files, through the menu

// The storage (SD card) belongs to the console. While the menu runs, the Link reaches it
// through the menu's fs-* USB commands (N64FlashcartMenu fork, usb_comm.c): small text
// requests, with anything bigger passing through a staging area in cart memory that both
// sides can read and write. While a game runs there is nobody to ask.
static const uint32_t STAGE = 0x02000000, STAGE_SIZE = 1024 * 1024, FILE_CHUNK = 256 * 1024;
static uint8_t *file_buffer;                    // FILE_CHUNK, in PSRAM

// Send the menu a text and wait for an answer starting with `expect`. Other texts the menu
// sends meanwhile are handled on the way; `alive` (if given) is set when it sent any text
// at all, which an older menu does for a command it does not know. Only with the cart taken.
static bool menu_ask(const String &request, const char *expect, String &answer, uint32_t wait_ms, bool *alive = nullptr) {
    uint8_t *p = bout->data_buffer;
    uint32_t n = min((uint32_t)request.length(), (uint32_t)USB_CHUNK - 13) + 1;
    memcpy(p, "CMDU", 4);
    put32(p + 4, DATATYPE_TEXT);
    put32(p + 8, n);
    memcpy(p + 12, request.c_str(), n - 1);
    p[12 + n - 1] = 0;
    bout->num_bytes = 12 + n;
    bout->bEndpointAddress = ep_out;
    if (!run(bout, false)) return false;
    for (uint32_t start = millis(); millis() - start < wait_ms;) {
        if (rxp == rxn) {
            if (!fill()) return false;
            continue;
        }
        uint8_t h[8];
        static char body[512];
        memset(body, 0, sizeof body);
        if (!get(h, 8, 500)) return false;
        uint32_t len = be32(h + 4), keep = min(len, (uint32_t)sizeof body - 1);
        if (!get((uint8_t *)body, keep, 500) || !get(nullptr, len - keep, 2000)) return false;
        if (memcmp(h, "PKTU", 4) || len < 5 || body[0] != DATATYPE_TEXT) continue;      // the command's own reply, other packets
        if (alive) *alive = true;
        if (!strncmp(body + 4, expect, strlen(expect))) {
            answer = body + 4 + strlen(expect);
            menu_seen = millis();
            return true;
        }
        handle_menu_text(body + 4);
    }
    return false;
}

// One fs-* request. true: the menu did it, with the two numbers it answered. false: `error`
// says why ("" when the menu did not answer at all, i.e. a game is running).
static bool menu_fs(const String &request, uint32_t wait_ms, long long &first, long long &second, String &error) {
    String answer;
    error = "";
    if (!menu_ask(request, "fs ", answer, wait_ms)) {
        stream_dirty = true;
        return false;
    }
    char status[8] = "", text[120] = "";
    first = second = 0;
    sscanf(answer.c_str(), "%7s %lld %lld %119[^\n]", status, &first, &second, text);
    if (!strcmp(status, "ok")) return true;
    error = text[0] ? text : "refused";
    return false;
}

// ---------------------------------------------------------------- the menu, kept up to date

// The Link needs a menu that speaks its commands. An image of it can be stored here
// (POST /api/menu/image?revision=N); whenever the menu running on the console is older, or
// is one that does not know the Link at all, the Link loads its image into cart memory,
// restarts the menu into it and writes it to the storage as /sc64menu.n64. So updating the
// Link is all it takes; nobody has to pull the SD card.
static const char *const MENU_IMAGE = "/menu/sc64menu.n64", *const MENU_REVISION = "/menu/revision";
static volatile int menu_revision = -1;         // of the menu on the console: -1 not asked yet, 0 does not say
static volatile bool menu_auto;                 // install by itself (pref "menu"/"auto", on unless turned off)
static String menu_state = "";                  // last thing the installer did, for the status page

// The image comes with the firmware (menu_image.S). One handed over through the web interface
// is used instead while it is newer, which is how a menu is tried before a firmware carries it.
extern const uint8_t menu_image_start[] asm("menu_image_start"), menu_image_end[] asm("menu_image_end");

static int stored_revision() {
    File f = LittleFS.open(MENU_REVISION, "r");
    return f && LittleFS.exists(MENU_IMAGE) ? f.readString().toInt() : 0;
}

static int menu_image_revision() { return max(stored_revision(), MENU_EMBEDDED_REVISION); }

struct MenuImage {
    File file;
    size_t size = 0, at = 0;
    MenuImage() {
        if (stored_revision() > MENU_EMBEDDED_REVISION) file = LittleFS.open(MENU_IMAGE, "r");
        size = file ? file.size() : menu_image_end - menu_image_start;
    }
    size_t read(uint8_t *dst, size_t n) {
        if (file) return file.read(dst, n);
        n = min(n, size - at);
        memcpy(dst, menu_image_start + at, n);
        at += n;
        return n;
    }
    void rewind() {
        if (file) file.seek(0);
        at = 0;
    }
};

// With the cart taken. Loads the stored image into cart memory, restarts the menu into it,
// then writes it to the storage.
static bool install_menu() {
    MenuImage image;
    if (!image.size || !file_buffer) return false;
    size_t size = image.size, sent = 0;
    logf("menu: installing revision %d (%u bytes)", menu_image_revision(), (unsigned)size);
    for (size_t n; (n = image.read(file_buffer, 4080)) > 0; sent += n) {
        if (!cart_write(sent, file_buffer, n)) return false;
    }
    tell_menu("reboot");                        // boots the ROM in cart memory: the new menu
    String answer;
    bool up = false;
    for (int tries = 0; tries < 10 && !up; tries++) {
        delay(1500);
        up = menu_ask("version", "version ", answer, 1500);
    }
    if (!up) {
        stream_dirty = true;
        logf("menu: the new menu did not come up");
        return false;
    }
    menu_revision = answer.toInt();
    image.rewind();
    long long done = 0, unused = 0, written = 0;
    String error;
    for (size_t n; (n = image.read(file_buffer, FILE_CHUNK)) > 0; written += n) {
        bool ok = true;
        for (size_t at = 0; ok && at < n; at += 4080) ok = cart_write(STAGE + at, file_buffer + at, min(n - at, (size_t)4080));
        if (!ok || !menu_fs("fs-put " + String(written) + " " + String((unsigned)n) + " /sc64menu.n64", 30000, done, unused, error)) {
            logf("menu: running, but not written to the storage (%s)", error.c_str());
            return false;
        }
    }
    logf("menu: revision %d running and written to the storage", (int)menu_revision);
    return true;
}

// Called by the listener every few seconds with the cart taken.
static void check_menu() {
    static bool tried;
    static uint32_t next;
    if (strcmp(console_title, "N64FlashcartMenu")) {      // a game, or nothing: ask again when the menu is back
        menu_revision = -1;
        tried = false;
        return;
    }
    if ((int32_t)(millis() - next) < 0) return;
    next = millis() + 15000;
    {
        // Asked every time: the menu can have been replaced or restarted since. The header
        // says "menu" from the moment the cart loads it, so nothing is touched until the menu
        // itself answers something: writing to cart memory while it boots, or while it sits
        // on an error screen, would only make things worse.
        String answer;
        bool alive = false;
        if (menu_ask("version", "version ", answer, 1500, &alive)) {
            menu_revision = answer.toInt();
        } else {
            stream_dirty = true;
            if (!alive) {
                menu_revision = -1;
                menu_state = "the menu does not answer (starting, or stopped on an error)";
                return;
            }
            menu_revision = 0;
        }
    }
    int have = menu_image_revision();
    if (menu_revision >= have) {
        menu_state = "up to date";
    } else if (!menu_auto) {
        menu_state = "older than the image on the Link (automatic install is off)";
    } else if (!tried) {
        tried = true;                           // once per time the menu shows up, not in a loop
        menu_state = install_menu() ? "installed by the Link" : "install failed, see the log";
    }
}

// ---------------------------------------------------------------- Wi-Fi, web, OTA

// Store the network in NVS and restart. The station has to be idle first: the IDF
// refuses a new config while it is still trying to join the previous network.
static void save_wifi(const String &ssid, const String &pass) {
    WiFi.setAutoReconnect(false);
    WiFi.mode(WIFI_AP_STA);
    WiFi.disconnect();
    delay(300);
    wifi_config_t config = {};
    strlcpy((char *)config.sta.ssid, ssid.c_str(), sizeof config.sta.ssid);
    strlcpy((char *)config.sta.password, pass.c_str(), sizeof config.sta.password);
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    logf("wifi: network \"%s\" %s, restarting", ssid.c_str(), err == ESP_OK ? "saved" : "NOT saved");
    delay(500);
    ESP.restart();
}

// Provisioning over the COM port: one line, tab separated: wifi<TAB>ssid<TAB>password
static void poll_serial() {
    static String line;
    while (Serial.available()) {
        char ch = Serial.read();
        if (ch != '\n' && ch != '\r') {
            if (line.length() < 200) line += ch;
            continue;
        }
        int a = line.indexOf('\t'), b = line.indexOf('\t', a + 1);
        if (line.startsWith("wifi\t") && b > a) save_wifi(line.substring(a + 1, b), line.substring(b + 1));
        line = "";
    }
}

// The web interface is one page (ui.h) talking to the routes below. Everything the menu on
// the console can set is here too. Open unless a password is set (Setup > Security): then
// every route asks for it (HTTP Basic, user "sc64"), and so do updates over Wi-Fi.
static bool allowed() { return !web_password.length() || web.authenticate("sc64", web_password.c_str()); }

static WebServer::THandlerFunction guarded(WebServer::THandlerFunction handler) {
    return [handler] {
        if (!allowed()) return web.requestAuthentication(BASIC_AUTH, "SC64 Link");
        handler();
    };
}

// Plain text for scripts and curl: the state, the log, then RetroAchievements in full.
static String status_text() {
    xSemaphoreTake(log_lock, portMAX_DELAY);
    String log = logbuf;
    xSemaphoreGive(log_lock);
    String s = String("SC64 Link ") + FW_VERSION + "\n";
    s += "cart: " + (cart_ready ? "SummerCart64 firmware " + cart_version : String("not connected")) + "\n";
    s += "bridge: tcp port " + String(BRIDGE_PORT) + ", " + String(sessions) + " sessions\n";
    s += "menu: " + (menu_seen ? "asked for status " + String((millis() - menu_seen) / 1000) + " s ago" : String("has not asked for status")) + "\n";
    s += "wifi: " + (provisioning ? String("setup access point") : WiFi.SSID() + " " + WiFi.localIP().toString() +
                                                                       " " + String(WiFi.RSSI()) + " dBm") + "\n";
    // Internal RAM is what runs out first (TLS, USB, task stacks); the big buffers live in PSRAM.
    s += "memory: " + String(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024) + " KiB free (lowest " +
         String(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024) + ", largest block " +
         String(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024) + "), PSRAM " +
         String(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024) + " KiB free\n";
    s += "uptime: " + String(millis() / 1000) + " s\n\n" + log + "\nretroachievements: " + ra_status() + "\n";
    return s;
}

static void send_json(const String &body) { web.send(200, "application/json; charset=utf-8", body); }

static String system_json();

static void api_status() {
    xSemaphoreTake(log_lock, portMAX_DELAY);
    String log = logbuf;
    xSemaphoreGive(log_lock);
    char clock[24] = "";
    time_t now = time(nullptr);
    if (now > 1700000000) strftime(clock, sizeof clock, "%Y-%m-%d %H:%M", localtime(&now));
    String address = provisioning ? String("192.168.4.1") : WiFi.localIP().toString();
    String id = WiFi.macAddress();
    id.replace(":", "");
    id.toLowerCase();
    String s = String("{\"name\":\"SC64 Link\",\"id\":") + json(id) + ",\"version\":" + json(FW_VERSION) + ",\"uptime\":" + String(millis() / 1000);
    s += String(",\"cart\":{\"ready\":") + json((bool)cart_ready) + ",\"firmware\":" + json(cart_version) + "}";
    // What the console runs: "menu" means its storage can be managed from here.
    s += String(",\"console\":{\"title\":") + json(console_title) + ",\"menu\":" + json(!strcmp(console_title, "N64FlashcartMenu")) +
         // revision: of the menu running (-1 not asked, 0 one that does not know the Link); image: of the one stored here
         ",\"revision\":" + String((int)menu_revision) + ",\"image\":" + String(menu_image_revision()) + ",\"auto\":" +
         json((bool)menu_auto) + ",\"state\":" + json(menu_state) + ",\"embedded\":" + String(MENU_EMBEDDED_REVISION) + "}";
    s += String(",\"backdrop\":") + json(LittleFS.exists("/www/backdrop.jpg"));
    s += String(",\"wifi\":{\"setup\":") + json((bool)provisioning) + ",\"ssid\":" + json(WiFi.SSID()) + ",\"ip\":" + json(address) +
         ",\"rssi\":" + String(provisioning ? 0 : (int)WiFi.RSSI()) + ",\"host\":\"sc64link.local\"}";
    s += String(",\"clock\":") + json((bool)clock_synced) + ",\"time\":" + json(clock);
    s += ",\"bridge\":{\"port\":" + String(BRIDGE_PORT) + ",\"sessions\":" + String(sessions) + "}";
    s += ",\"online\":" + server_json();
    s += ",\"menu\":" + (menu_seen ? String((millis() - menu_seen) / 1000) : String(-1));
    s += ",\"memory\":{\"free\":" + String(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024) + ",\"lowest\":" +
         String(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024) + ",\"psram\":" +
         String(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024) + "}";
    // Why it last started: 1 power on, 3 software (update, restart), 4 crash, 5-7 watchdog, 9 brownout.
    s += ",\"reset\":" + String((int)esp_reset_reason());
    s += ",\"mqtt\":" + mqtt_json() + ",\"system\":" + system_json();
    s += ",\"ra\":" + ra_json() + ",\"log\":" + json(log) + "}";
    send_json(s);
}

// RetroAchievements: any of enable=0|1, logout, label= (empty: the standard headline in the
// TV's language), user= with password= (exchanged for a token, which is what the Link keeps)
// or token=, popup=title (try the box on the TV; text= for its last line, unlock=1 to give it
// the headline of an unlock), watch=hex address (debug, see ra.h). Answers with the state.
static void api_ra() {
    if (web.hasArg("watch")) ra_watch(strtoul(web.arg("watch").c_str(), nullptr, 16));
    if (web.hasArg("popup")) ra_popup(web.arg("popup"), web.arg("text"), web.arg("unlock") == "1");
    if (web.hasArg("enable")) ra_enable(web.arg("enable") == "1");
    if (web.hasArg("label")) ra_label(web.arg("label"));
    if (web.hasArg("logout")) {
        ra_logout();
    } else if (web.arg("user").length() && (web.arg("password").length() || web.arg("token").length())) {
        logf("ra: login requested from %s", web.client().remoteIP().toString().c_str());
        ra_login(web.arg("user"), web.arg("password"), web.arg("token"));
    }
    send_json(ra_json());
}

static void api_wifi_scan() {
    String names[8], s = "[";
    int signal[8], count = scan_networks(names, signal);
    for (int i = 0; i < count; i++) s += String(i ? "," : "") + "{\"ssid\":" + json(names[i]) + ",\"rssi\":" + String(signal[i]) + "}";
    send_json(s + "]");
}

// Join a network (ssid, password). The answer only gets back when the browser can still
// reach the Link afterwards: same network, or the setup access point.
static void api_wifi() {
    if (web.method() != HTTP_POST || !web.arg("ssid").length()) return web.send(400, "text/plain", "ssid missing");
    bool ok = try_wifi(web.arg("ssid").c_str(), web.arg("password").c_str());
    send_json(String("{\"ok\":") + json(ok) + ",\"ip\":" + json(WiFi.localIP().toString()) + "}");
}

// The save copies; rm=name deletes one. The files themselves are served under /saves/.
static void api_saves() {
    if (web.method() == HTTP_POST && web.arg("rm").length() && web.arg("rm").indexOf('/') < 0) LittleFS.remove("/saves/" + web.arg("rm"));
    String s = "{\"files\":[";
    File dir = LittleFS.open("/saves");
    bool first = true;
    for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
        time_t when = f.getLastWrite();
        char stamp[24];
        strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M", localtime(&when));
        s += String(first ? "" : ",") + "{\"name\":" + json(f.name()) + ",\"size\":" + String(f.size()) + ",\"time\":" + json(stamp) + "}";
        first = false;
    }
    send_json(s + "],\"used\":" + String(LittleFS.usedBytes() / 1024) + ",\"total\":" + String(LittleFS.totalBytes() / 1024) + "}");
}

// ---- files on the console's storage (see "files, through the menu")


static void fs_fail(const String &error) {
    // 503: nobody to ask, the console is not in the menu. 409: the menu said no.
    web.send(error.length() ? 409 : 503, "application/json; charset=utf-8",
             String("{\"error\":") + json(error.length() ? error : String("menu")) + "}");
}

static bool fs_path(String &path) {
    path = web.arg("path");
    if (!path.startsWith("/") || path.indexOf("..") >= 0 || path.indexOf('\t') >= 0 || path.length() > 250) {
        web.send(400, "text/plain", "bad path");
        return false;
    }
    return true;
}

// GET /api/fs?path=/dir -> {"path":"/dir","entries":[{"n":name,"d":is directory,"s":bytes}]}
// POST /api/fs?op=rm|mkdir|mv&path=...[&to=...]
static void api_fs() {
    String path, error;
    long long bytes = 0, count = 0;
    if (!fs_path(path)) return;
    if (!cart_take(3000)) return fs_fail("");
    if (web.method() == HTTP_POST) {
        String op = web.arg("op"), to = web.arg("to"), request;
        if (op == "rm") request = "fs-rm " + path;
        else if (op == "mkdir") request = "fs-mkdir " + path;
        else if (op == "mv" && to.startsWith("/") && to.indexOf("..") < 0) request = "fs-mv " + path + "\t" + to;
        bool ok = request.length() && menu_fs(request, 8000, bytes, count, error);
        cart_give(true);
        if (!request.length()) return web.send(400, "text/plain", "bad op");
        return ok ? send_json("{\"ok\":true}") : fs_fail(error);
    }
    // Menus before revision 4 stop on an assertion when asked to list an empty directory.
    if (menu_revision < 4) {
        cart_give(true);
        return fs_fail(menu_revision < 0 ? "" : "The menu on the console is too old for this. Install the update: Setup, Menu updates.");
    }
    bool ok = menu_fs("fs-ls " + path, 15000, bytes, count, error);
    char *listing = ok ? (char *)ps_malloc(bytes + 1) : nullptr;
    ok = ok && listing && (!bytes || cart_read(STAGE, (uint8_t *)listing, bytes));
    cart_give(true);
    if (!ok) {
        free(listing);
        return fs_fail(error);
    }
    listing[bytes] = 0;
    String s = String("{\"path\":") + json(path) + ",\"entries\":[";
    bool first = true;
    for (char *line = strtok(listing, "\n"); line; line = strtok(nullptr, "\n")) {
        char *size = strchr(line, '\t'), *name = size ? strchr(size + 1, '\t') : nullptr;
        if (!name) continue;
        s += String(first ? "" : ",") + "{\"n\":" + json(name + 1) + ",\"d\":" + json(line[0] == 'D') + ",\"s\":" +
             String(atoll(size + 1)) + "}";
        first = false;
    }
    free(listing);
    send_json(s + "]}");
}

// GET /api/fs/file?path=/file -> the file
static void api_fs_download() {
    String path, error;
    if (!fs_path(path)) return;
    // offset= and length= ask for a part (a ROM header, say), at most FILE_CHUNK.
    long long got = 0, size = 0, offset = atoll(web.arg("offset").c_str()), start = offset;
    long long want = web.hasArg("length") ? min((long long)FILE_CHUNK, atoll(web.arg("length").c_str())) : FILE_CHUNK;
    do {
        if (!cart_take(3000)) return offset > start ? (void)0 : fs_fail("");
        bool ok = menu_fs("fs-get " + String(offset) + " " + String(want) + " " + path, 15000, got, size, error) &&
                  (!got || cart_read(STAGE, file_buffer, got));
        cart_give(true);
        if (!ok) return offset > start ? (void)0 : fs_fail(error);     // mid-way: the short body tells
        if (web.hasArg("length")) {
            web.sendHeader("X-File-Size", String(size));
            return web.send_P(200, "application/octet-stream", (const char *)file_buffer, got);
        }
        if (offset == start) {
            String lower = path;
            lower.toLowerCase();
            const char *type = lower.endsWith(".png") ? "image/png" : lower.endsWith(".jpg") || lower.endsWith(".jpeg") ? "image/jpeg"
                             : lower.endsWith(".ini") || lower.endsWith(".txt") || lower.endsWith(".cht") ? "text/plain; charset=utf-8"
                             : "application/octet-stream";
            web.sendHeader("Cache-Control", "no-cache");
            web.setContentLength(size - start);
            web.send(200, type, "");
        }
        if (got) web.sendContent((const char *)file_buffer, got);
        offset += got;
    } while (got && offset < size);
}

// POST /api/fs/file?path=/file with the file as multipart form data. It is written as it
// arrives, FILE_CHUNK at a time.
static struct {
    String path, error;
    uint32_t buffered;
    long long written;
    bool failed;
} upload;

static void upload_flush() {
    if (upload.failed || !upload.buffered) return;
    long long done = 0, unused = 0;
    upload.failed = !cart_take(5000);
    if (upload.failed) return;
    bool ok = true;
    for (uint32_t at = 0; ok && at < upload.buffered; at += 4080) ok = cart_write(STAGE + at, file_buffer + at, min(upload.buffered - at, (uint32_t)4080));
    ok = ok && menu_fs("fs-put " + String(upload.written) + " " + String(upload.buffered) + " " + upload.path, 30000, done, unused, upload.error);
    cart_give(true);
    upload.failed = !ok;
    upload.written += upload.buffered;
    upload.buffered = 0;
}

static void api_fs_upload_data() {
    if (!allowed()) return;                     // the handler that follows asks for the password
    HTTPUpload &part = web.upload();
    if (part.status == UPLOAD_FILE_START) {
        upload.path = web.arg("path");
        upload.error = "";
        upload.buffered = 0;
        upload.written = 0;
        upload.failed = !upload.path.startsWith("/") || upload.path.indexOf("..") >= 0 || upload.path.length() > 250;
        logf("files: receiving %s", upload.path.c_str());
    } else if (part.status == UPLOAD_FILE_WRITE) {
        for (size_t at = 0; at < part.currentSize && !upload.failed;) {
            size_t n = min(part.currentSize - at, (size_t)(FILE_CHUNK - upload.buffered));
            memcpy(file_buffer + upload.buffered, part.buf + at, n);
            upload.buffered += n;
            at += n;
            if (upload.buffered == FILE_CHUNK) upload_flush();
        }
    } else if (part.status == UPLOAD_FILE_END) {
        if (!upload.written && !upload.buffered && !upload.failed) {        // an empty file still has to be created
            long long a = 0, b = 0;
            upload.failed = !cart_take(5000) || !menu_fs("fs-put 0 0 " + upload.path, 8000, a, b, upload.error);
            cart_give(true);
        }
        upload_flush();
        logf("files: %s, %lld bytes%s", upload.path.c_str(), upload.written, upload.failed ? " (FAILED)" : "");
    }
}

static void api_fs_upload_done() {
    if (upload.failed) return fs_fail(upload.error);
    send_json(String("{\"ok\":true,\"bytes\":") + String(upload.written) + "}");
}

// Files kept on the Link's own flash: POST /api/menu/image?revision=N (the menu image, see
// "the menu, kept up to date") and POST /api/backdrop (a picture behind the web interface).
static File store;

static void api_store_data() {
    if (!allowed()) return;
    HTTPUpload &part = web.upload();
    bool menu = web.uri() == "/api/menu/image";
    if (part.status == UPLOAD_FILE_START) {
        LittleFS.mkdir(menu ? "/menu" : "/www");
        store = LittleFS.open(menu ? MENU_IMAGE : "/www/backdrop.jpg", "w");
    } else if (part.status == UPLOAD_FILE_WRITE) {
        if (store) store.write(part.buf, part.currentSize);
    } else if (part.status == UPLOAD_FILE_END) {
        if (store) store.close();
        if (menu) {
            File revision = LittleFS.open(MENU_REVISION, "w");
            revision.print(web.arg("revision").toInt());
            revision.close();
            logf("menu: image of revision %d stored (%u bytes)", (int)web.arg("revision").toInt(), (unsigned)part.totalSize);
        }
    }
}

// POST /api/menu?do=restart | press&button=a | launch&path=/rom.z64 | install | auto&on=0|1 : the menu on the console
//                   exit : leave the running game for the menu (see ra_leave_game)
static void api_menu() {
    String what = web.arg("do"), path, error, answer;
    long long a = 0, b = 0;
    if (what == "exit") {
        error = ra_leave_game();
        return error.length() ? fs_fail(error) : send_json("{\"ok\":true}");
    }
    if (what == "auto") {
        menu_auto = web.arg("on") != "0";
        Preferences prefs;
        prefs.begin("menu");
        prefs.putBool("auto", menu_auto);
        return send_json("{\"ok\":true}");
    }
    // Installing writes the menu over what is in cart memory: under a running game that is the game.
    if (what == "install" && (strcmp(console_title, "N64FlashcartMenu") || menu_revision < 0)) return fs_fail("the menu is not running");
    if (!cart_take(3000)) return fs_fail("");
    bool ok = false;
    if (what == "install") {
        ok = install_menu();
        menu_state = ok ? "installed by the Link" : "install failed, see the log";
        error = ok ? "" : "install failed";
    } else if (what == "restart") {                    // boots the ROM in cart memory again, which is the menu itself
        tell_menu("reboot");
        ok = true;
    } else if (what == "press") {
        tell_menu("press " + web.arg("button"));
        ok = true;
    } else if (what == "launch" && fs_path(path)) {
        ok = menu_fs("launch " + path, 8000, a, b, error);
        if (ok && web.arg("start") == "1") {
            delay(1500);                        // the ROM's screen has to be up before A starts it
            tell_menu("press a");
        }
    }
    cart_give(true);
    ok ? send_json("{\"ok\":true}") : fs_fail(error);
}

bool menu_up() { return !strcmp(console_title, "N64FlashcartMenu") && menu_revision >= 5; }

bool menu_launch(const String &path) {
    long long a = 0, b = 0;
    String error;
    if (!cart_take(3000)) return false;
    bool ok = menu_fs("launch " + path, 8000, a, b, error);
    if (ok) {
        delay(1500);                            // the ROM's screen has to be up before A starts it
        tell_menu("press a");
    }
    cart_give(true);
    return ok;
}

bool menu_read(const String &path, uint32_t offset, uint8_t *dst, uint32_t want, uint32_t &got, uint32_t &size) {
    long long g = 0, total = 0;
    String error;
    if (!cart_take(3000)) return false;
    bool ok = menu_fs("fs-get " + String(offset) + " " + String(min(want, FILE_CHUNK)) + " " + path, 15000, g, total, error) &&
              (!g || cart_read(STAGE, dst, g));
    cart_give(true);
    got = g;
    size = total;
    return ok;
}

// GET: the MQTT settings and whether the broker is connected. POST: any of enabled=0|1, host,
// port, user, password (empty keeps the stored one), base, discovery=0|1, tls=0|1, ca (a CA
// certificate in PEM for TLS, empty for the public ones); what is left out stays as it is.
static void api_mqtt() {
    if (web.method() == HTTP_POST) {
        MqttSettings s = mqtt_settings();
        if (web.hasArg("enabled")) s.enabled = web.arg("enabled") == "1";
        if (web.hasArg("discovery")) s.discovery = web.arg("discovery") == "1";
        if (web.hasArg("host")) s.host = web.arg("host");
        if (web.hasArg("port")) s.port = web.arg("port").toInt();
        if (web.hasArg("user")) s.user = web.arg("user");
        if (web.hasArg("base")) s.base = web.arg("base");
        if (web.hasArg("tls")) s.tls = web.arg("tls") == "1";
        s.host.trim();
        s.user.trim();
        s.base.trim();
        String ca = web.arg("ca");
        mqtt_configure(s, web.arg("password"), web.hasArg("ca") ? &ca : nullptr);
    }
    send_json(mqtt_json());
}

static const char *reset_reason() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON: return "power on";
        case ESP_RST_SW: return "restart";
        case ESP_RST_PANIC: return "crash";
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT: return "watchdog";
        case ESP_RST_BROWNOUT: return "brownout";
        default: return "other";
    }
}

// What goes out on MQTT: the part of the state worth acting on, without the log.
// "boot": when the Link started (Unix time, 0 until the clock is set); "memory": free, in kB.
static String mqtt_state() {
    static time_t boot;
    time_t now = time(nullptr);
    if (!boot && now > 1700000000) boot = now - millis() / 1000;
    bool menu = !strcmp(console_title, "N64FlashcartMenu");
    return String("{\"version\":") + json(FW_VERSION) + ",\"cart\":" + json((bool)cart_ready) + ",\"cart_firmware\":" +
           json(cart_version) + ",\"console\":" + json(menu ? "menu" : console_title) + ",\"menu\":" + json(menu) + ",\"ip\":" +
           json(WiFi.localIP().toString()) + ",\"rssi\":" + String((int)WiFi.RSSI()) + ",\"memory\":" +
           String(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024) + ",\"boot\":" + String((unsigned long)boot) + ",\"reset\":" +
           json(reset_reason()) + ",\"ra\":" + ra_json() + "}";
}

static String system_json() {
    return String("{\"password\":") + json(web_password.length() > 0) + ",\"bridge\":" + json((bool)bridge_on) + ",\"led\":" +
           json((bool)led_on) + ",\"language\":" + json(tv_language) + "}";
}

// GET: {"password": is one set, "bridge", "led", "language"}. POST: any of password= (empty
// removes it; the Link restarts, so that updates over Wi-Fi ask for it too), bridge=0|1 (the
// sc64deployer bridge on port 9064, which cannot ask for a password), led=0|1, language=
// en|pt|es|fr|de|it|ja|zh (of what the Link shows on the TV: the headline of the unlock box
// and the menu's Link screens; the web interface has its own, per browser), demo=0|1 (until
// the next restart the menu's screens name a made-up network and address, for screenshots).
static void api_system() {
    if (web.method() == HTTP_POST) {
        Preferences prefs;
        prefs.begin("system");
        if (web.hasArg("bridge")) prefs.putBool("bridge", bridge_on = web.arg("bridge") == "1");
        if (web.hasArg("led")) prefs.putBool("led", led_on = web.arg("led") == "1");
        if (web.hasArg("demo")) demo = web.arg("demo") == "1";
        if (web.hasArg("language") && !set_tv_language(web.arg("language").c_str())) return fs_fail("no such language");
        if (web.hasArg("password")) {
            web_password = web.arg("password");
            prefs.putString("pass", web_password);
            logf("security: password %s from %s, restarting", web_password.length() ? "set" : "removed",
                 web.client().remoteIP().toString().c_str());
            restart_soon = true;
        }
    }
    send_json(system_json());
}

// The light on the board, kept dim (it sits next to a TV): gold pulses for a few seconds
// after an achievement, blue blinks while waiting for Wi-Fi setup, red with no cartridge,
// green during a game, white in the menu.
static void led_tick() {
    static uint32_t next, unlocks = UINT32_MAX, gold_until, shown = UINT32_MAX;
    if ((int32_t)(millis() - next) < 0) return;
    next = millis() + 100;
    uint32_t count = ra_unlock_count();
    if (unlocks != UINT32_MAX && count != unlocks) gold_until = millis() + 8000;
    unlocks = count;
    bool blink = (millis() / 400) & 1;
    uint32_t colour = 0;                        // 0xRRGGBB
    if (!led_on) colour = 0;
    else if (gold_until && (int32_t)(gold_until - millis()) > 0) colour = blink ? 0x302000 : 0x080500;
    else if (provisioning) colour = blink ? 0x000018 : 0;
    else if (!cart_ready) colour = 0x180000;
    else if (!strcmp(console_title, "N64FlashcartMenu")) colour = 0x060608;
    else if (console_title[0]) colour = 0x001000;
    if (colour == shown) return;
    shown = colour;
    rgbLedWrite(LED_PIN, colour >> 16, (colour >> 8) & 0xFF, colour & 0xFF);
}

static void api_restart() {
    if (web.method() != HTTP_POST) return web.send(405, "text/plain", "POST");
    send_json("{\"ok\":true}");
    logf("restart requested from %s", web.client().remoteIP().toString().c_str());
    delay(400);
    ESP.restart();
}

void setup() {
    Serial.begin(115200);
    // Internal RAM is scarce (Wi-Fi, USB host, TLS and the task stacks share ~300 KiB) while
    // nearly all of the 8 MiB of PSRAM is free: send every allocation that is not tiny there.
    // Without this a TLS handshake during a game load ran internal RAM down to 1 KiB.
    heap_caps_malloc_extmem_enable(256);
    // TLS as well: the core is built to keep it in internal RAM whatever its size, about
    // 40 KiB per connection, and there can be two at once (RetroAchievements and the broker).
    mbedtls_platform_set_calloc_free(
        [](size_t count, size_t size) {
            return heap_caps_calloc_prefer(count, size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        },
        free);
    log_lock = xSemaphoreCreateMutex();
    cart_lock = xSemaphoreCreateMutex();
    xfer_done = xSemaphoreCreateBinary();
    new_devs = xQueueCreate(8, sizeof(uint8_t));
    logf("SC64 Link %s starting", FW_VERSION);
    {
        Preferences prefs;
        prefs.begin("system", true);
        web_password = prefs.getString("pass", "");
        bridge_on = prefs.getBool("bridge", true);
        led_on = prefs.getBool("led", true);
        String language = prefs.getString("lang", "en");
        if (popup_language(language.c_str())) strlcpy(tv_language, language.c_str(), sizeof tv_language);
    }
    if (!LittleFS.begin(true)) logf("saves: filesystem unavailable");   // true = format on first use
    LittleFS.mkdir("/saves");

    usb_host_config_t host_config = {};
    host_config.intr_flags = ESP_INTR_FLAG_LEVEL1;
    ESP_ERROR_CHECK(usb_host_install(&host_config));
    usb_host_client_config_t client_config = {};
    client_config.max_num_event_msg = 5;
    client_config.async.client_event_callback = client_cb;
    ESP_ERROR_CHECK(usb_host_client_register(&client_config, &client));
    ESP_ERROR_CHECK(usb_host_transfer_alloc(sizeof(usb_setup_packet_t), 0, &ctl));
    ESP_ERROR_CHECK(usb_host_transfer_alloc(USB_CHUNK, 0, &bin));
    ESP_ERROR_CHECK(usb_host_transfer_alloc(USB_CHUNK, 0, &bout));
    xTaskCreate(attach_task, "attach", 8192, nullptr, 4, nullptr);
    xTaskCreate(usb_lib_task, "usb_lib", 4096, nullptr, 6, nullptr);
    xTaskCreate(usb_client_task, "usb_client", 4096, nullptr, 5, nullptr);

    // Credentials live in NVS (saved by save_wifi). No network -> setup access point.
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
        static uint8_t last;
        uint8_t reason = info.wifi_sta_disconnected.reason;
        if (reason != last) logf("wifi: disconnected, reason %d", reason);   // 15/202 = wrong password, 201 = not found
        last = reason;
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);       // mains powered: modem sleep only adds latency and missed connections
    WiFi.setHostname("sc64link");
    WiFi.begin();
    if (WiFi.waitForConnectResult(15000) == WL_CONNECTED) {
        logf("wifi: %s, http://%s/", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    } else {
        // Keep trying the saved network in the background while the setup AP is up.
        provisioning = true;
        wifi_config_t saved = {};
        esp_wifi_get_config(WIFI_IF_STA, &saved);
        WiFi.setAutoReconnect(false);          // a scan fails while the station is connecting
        WiFi.disconnect();
        delay(300);
        int found = WiFi.scanNetworks();
        logf("wifi: saved network \"%s\", %d networks in range:", (const char *)saved.sta.ssid, found);
        for (int i = 0; i < found && i < 12; i++) logf("wifi:   %s (%d dBm, ch %d)", WiFi.SSID(i).c_str(), (int)WiFi.RSSI(i), (int)WiFi.channel(i));
        WiFi.scanDelete();
        WiFi.mode(WIFI_AP_STA);
        WiFi.softAP("SC64-Link");
        WiFi.setAutoReconnect(true);
        WiFi.begin();
        logf("wifi: no network, join \"SC64-Link\" and open http://192.168.4.1/");
    }
    configTzTime(TIMEZONE, "pool.ntp.org", "time.google.com");
    MDNS.begin("sc64link");
    MDNS.addService("sc64", "tcp", BRIDGE_PORT);
    // The web interface and its API, for discovery (Home Assistant): id is the Wi-Fi MAC.
    String id = WiFi.macAddress();
    id.replace(":", "");
    id.toLowerCase();
    MDNS.addService("sc64link", "tcp", 80);
    MDNS.addServiceTxt("sc64link", "tcp", "id", id);
    MDNS.addServiceTxt("sc64link", "tcp", "version", FW_VERSION);
    web.on("/", guarded([] {                    // the web interface, stored gzipped (scripts/embed_ui.py)
        web.sendHeader("Content-Encoding", "gzip");
        web.send_P(200, "text/html; charset=utf-8", (const char *)UI, UI_SIZE);
    }));
    web.on("/api/status", guarded(api_status));
    web.on("/api/status.txt", guarded([] { web.send(200, "text/plain; charset=utf-8", status_text()); }));
    web.on("/api/ra", guarded(api_ra));
    web.on("/api/achievements", guarded([] { send_json(ra_achievements_json()); }));
    web.on("/api/ra/set", guarded([] {          // the achievement set as the server sent it (debug)
        File set = LittleFS.open("/ra/set.json", "r");
        if (!set) return web.send(404, "text/plain", "no achievement set fetched yet");
        web.streamFile(set, "application/json");
    }));
    web.on("/api/wifi/scan", guarded(api_wifi_scan));
    web.on("/api/wifi", guarded(api_wifi));
    web.on("/api/saves", guarded(api_saves));
    // The save copies in the owner's Google Drive (drive.h). GET: the state. POST do=connect | disconnect | sync
    web.on("/api/drive", guarded([] {
        String what = web.arg("do");
        if (what == "connect") drive_connect();
        else if (what == "disconnect") drive_disconnect();
        else if (what == "sync") drive_changed();
        send_json(drive_json());
    }));
    // The Link's own firmware from the project's page (selfupdate.h). GET: the state. POST do=check | install
    web.on("/api/update", guarded([] {
        String what = web.arg("do");
        if (what == "check") update_check();
        else if (what == "install" && !server_playing()) update_install();
        send_json(update_json(FW_VERSION));
    }));
    web.on("/api/restart", guarded(api_restart));
    web.on("/api/mqtt", guarded(api_mqtt));
    web.on("/api/system", guarded(api_system));
    web.on("/api/fs", guarded(api_fs));
    web.on("/api/fs/file", HTTP_GET, guarded(api_fs_download));
    web.on("/api/fs/file", HTTP_POST, guarded(api_fs_upload_done), api_fs_upload_data);
    web.on("/api/menu", HTTP_POST, guarded(api_menu));
    // GET: the state. POST do=start&mask=1..15 | stop | keys&port=0..3&value=<8 hex digits> (see pad.h)
    web.on("/api/pad", guarded([] {
        String what = web.arg("do");
        if (what == "start") pad_start(web.arg("mask").toInt());
        else if (what == "stop") pad_stop();
        else if (what == "keys") pad_keys(web.arg("port").toInt(), strtoul(web.arg("value").c_str(), nullptr, 16));
        send_json(pad_json());
    }));
    // Debug: GET address=<hex>&length=<n> reads cart memory as hex, POST with data=<hex> writes
    // it. Takes the cart for one access only, so it is safe beside a game where the bridge is not.
    web.on("/api/cart", guarded([] {
        uint32_t address = strtoul(web.arg("address").c_str(), nullptr, 16), length = min((long)web.arg("length").toInt(), 1024L);
        static uint8_t bytes[1024];
        String data = web.arg("data"), hex;
        if (!cart_take(1000)) return web.send(503, "text/plain", "the cart is busy");
        bool ok;
        if (web.method() == HTTP_POST) {
            length = min((uint32_t)data.length() / 2, (uint32_t)sizeof bytes);
            for (uint32_t i = 0; i < length; i++) bytes[i] = strtoul(data.substring(i * 2, i * 2 + 2).c_str(), nullptr, 16);
            ok = cart_write(address, bytes, length);
        } else {
            ok = cart_read(address, bytes, length);
        }
        cart_give(ok);
        if (!ok) return web.send(503, "text/plain", "the cart did not answer");
        char pair[3];
        for (uint32_t i = 0; i < length && web.method() != HTTP_POST; i++) {
            snprintf(pair, sizeof pair, "%02x", bytes[i]);
            hex += pair;
        }
        send_json("{\"data\":\"" + hex + "\"}");
    }));
    // Play with the Link as the server (server.h): on the local network, and with relay=
    // from anywhere, by a room code. GET: the state.
    // POST do=arm&path=<ROM on the SD card> [&md5= &room= &ahead= &relay=1|<url>] | start | stop
    web.on("/api/qr", guarded([] { web.send(200, "text/plain", qr_for(web.arg("text").c_str())); }));     // debug: what the menu is sent
    web.on("/api/online", guarded([] {
        String what = web.arg("do");
        if (what == "arm") {
            String md5 = web.arg("md5");
            if (!md5.length() && !netplay_rom_md5(web.arg("path"), md5)) return fs_fail("could not read the game from the SD card");
            String relay = web.arg("relay");                // 1: the project's relay; or one of your own (ws:// or wss://)
            server_arm(web.arg("path"), md5, web.arg("room"), web.hasArg("ahead") ? web.arg("ahead").toInt() : 2,
                       relay == "1" ? String(RELAY) : relay);
        } else if (what == "start") {
            server_start();
        } else if (what == "stop") {
            server_stop();
        }
        send_json(server_json());
    }));
    // GET: the state. POST do=host|join&server=&room=&md5=&path= [&name= &port= &ahead=] | start | stop (see netplay.h)
    //                  do=join&code=<room code>&path= [&md5= &name= &relay= &ahead=]: a room on another console's Link
    web.on("/api/netplay", guarded([] {
        String what = web.arg("do");
        if (what == "join" && web.hasArg("code")) {         // another console's room, by its code (relay: default the project's)
            server_stop();
            netplay_join_code(web.hasArg("relay") ? web.arg("relay") : String(RELAY), web.arg("code"),
                              web.arg("name").length() ? web.arg("name") : String("console-2"), web.arg("md5"), web.arg("path"),
                              web.hasArg("ahead") ? web.arg("ahead").toInt() : 2);
        } else if (what == "host" || what == "join") {
            (what == "host" ? netplay_host : netplay_join)(
                web.arg("server"), web.hasArg("port") ? web.arg("port").toInt() : 45000, web.arg("room"),
                web.arg("name").length() ? web.arg("name") : String("console"), web.arg("md5"), web.arg("path"),
                web.hasArg("ahead") ? web.arg("ahead").toInt() : 2);
        } else if (what == "start") {
            netplay_start();
        } else if (what == "stop") {
            netplay_stop();
        }
        send_json(netplay_json());
    }));
    web.on("/api/menu/image", HTTP_POST, guarded([] { send_json("{\"ok\":true}"); }), api_store_data);
    web.on("/api/backdrop", HTTP_POST, guarded([] { send_json("{\"ok\":true}"); }), api_store_data);
    web.on("/api/backdrop", HTTP_DELETE, guarded([] {
        LittleFS.remove("/www/backdrop.jpg");
        send_json("{\"ok\":true}");
    }));
    // The menu image this firmware carries, for the one time it has to be copied to an SD card
    // by hand: a console whose menu does not know the Link cannot be handed it over USB.
    web.on("/sc64menu.n64", guarded([] {
        web.sendHeader("Content-Disposition", "attachment; filename=\"sc64menu.n64\"");
        web.send_P(200, "application/octet-stream", (const char *)menu_image_start, menu_image_end - menu_image_start);
    }));
    web.serveStatic("/backdrop.jpg", LittleFS, "/www/backdrop.jpg", "max-age=60");
    web.enableCORS(true);                       // lets the page be served from a computer while it is worked on
    {
        Preferences prefs;
        prefs.begin("menu", true);
        menu_auto = prefs.getBool("auto", true);
    }
    if (LittleFS.exists(MENU_IMAGE) && stored_revision() <= MENU_EMBEDDED_REVISION) {     // the firmware carries a newer one
        LittleFS.remove(MENU_IMAGE);
        LittleFS.remove(MENU_REVISION);
    }
    file_buffer = (uint8_t *)ps_malloc(FILE_CHUNK);
    web.on(UriBraces("/saves/{}"), HTTP_GET, guarded([] {           // the save copies
        File file = LittleFS.open("/saves/" + web.pathArg(0), "r");
        if (!file) return web.send(404, "text/plain", "not found");
        web.streamFile(file, "application/octet-stream");
    }));
    for (const char *old : {"wifi", "ra", "saves"}) {       // addresses of the pages this interface replaced
        web.on(String("/") + old, [old] {
            web.sendHeader("Location", String("/#") + old);
            web.send(302);
        });
    }
    web.begin();
    ArduinoOTA.setHostname("sc64link");
    if (web_password.length()) ArduinoOTA.setPassword(web_password.c_str());
    ArduinoOTA.begin();
    xTaskCreate(bridge_task, "bridge", 8192, nullptr, 3, nullptr);
    xTaskCreate(listen_task, "listen", 8192, nullptr, 2, nullptr);
    ra_begin();
    pad_begin();
    netplay_begin();
    server_begin();
    String sign_in = RELAY;                                 // (the relay's other face: https, for Google's sign-in)
    sign_in.replace("wss://", "https://");
    drive_begin(sign_in);
    mqtt_begin(id);
}

void loop() {
    web.handleClient();
    if (online_asked) {                                     // (here: reading the ROM goes through the menu)
        online_reading = true;
        online_asked = false;
        String path = online_path, md5;
        bool ok = netplay_rom_md5(path, md5);
        online_reading = false;
        if (ok) online_known = known_online(md5);
        if (online_dropped || online_asked) {
            // closed, or asked again, while reading
        } else if (ok && online_guest) {                    // into someone else's room, as a player with a name of its own
            char name[16];
            snprintf(name, sizeof name, "console-%02X", (unsigned)(ESP.getEfuseMac() >> 40) & 0xFF);
            server_stop();
            netplay_join_code(RELAY, online_code, name, md5, path, 2);
        } else if (ok) {
            netplay_stop();
            server_arm(path, md5, "", 2, RELAY);
        } else {
            online_failed = true;
            logf("netplay: could not read %s for its MD5", path.c_str());
        }
    }
    ArduinoOTA.handle();
    poll_serial();
    if ((int32_t)(millis() - next_rtc_sync) >= 0) sync_rtc();
    static uint32_t next_mqtt;
    if ((int32_t)(millis() - next_mqtt) >= 0) {
        next_mqtt = millis() + 500;
        mqtt_loop(mqtt_state());
        if (mqtt_restart_requested()) {
            logf("restart requested over MQTT");
            restart_soon = true;
        }
        if (mqtt_leave_requested()) {
            String why = ra_leave_game();
            if (why.length()) logf("mqtt: cannot leave the game: %s", why.c_str());
        }
    }
    led_tick();
    if (update_done()) restart_soon = true;
    if (restart_soon) {
        delay(400);
        ESP.restart();
    }
    if (provisioning && WiFi.status() == WL_CONNECTED) {
        provisioning = false;
        WiFi.softAPdisconnect(true);
        logf("wifi: %s, http://%s/", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    }
    if (gone) {
        logf("cart unplugged, restarting");
        delay(500);
        ESP.restart();
    }
    delay(2);
}
