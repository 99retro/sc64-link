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
#include <esp_wifi.h>
#include <stdarg.h>
#include <time.h>

#include "usb/usb_host.h"

#include "cart.h"
#include "ra.h"

static const char *FW_VERSION = "0.6.2";
const char *const LINK_VERSION = FW_VERSION;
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
static uint8_t ep_in = 0x81, ep_out = 0x02, modem;
static int mps = 64;
static uint8_t rxbuf[USB_CHUNK];
static int rxn, rxp;
static uint32_t next_rtc_sync;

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

static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

static void put32(uint8_t *p, uint32_t v) {
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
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
        if (cart_ready) {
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
// ponytail: '|' inside a network name breaks the fields; escape it if that ever shows up.
static void answer_menu() {
    String network = provisioning ? String("SC64-Link (setup)") : WiFi.SSID();
    String address = provisioning ? String("192.168.4.1") : WiFi.localIP().toString();
    tell_menu(String("link ") + FW_VERSION + "|" + network + "|" + address + "|" + String(provisioning ? 0 : (int)WiFi.RSSI()) +
              "|" + String(clock_synced ? 1 : 0));
}

// "link-networks name|signal|name|signal|..." with the strongest networks in range.
static void send_networks() {
    bool connected = WiFi.status() == WL_CONNECTED;
    if (!connected) {                           // a scan fails while the station keeps retrying
        WiFi.setAutoReconnect(false);
        WiFi.disconnect();
        delay(300);
    }
    int found = WiFi.scanNetworks();
    String message = "link-networks ", seen = "|";
    for (int i = 0, listed = 0; i < found && listed < 8; i++) {
        String name = WiFi.SSID(i);
        if (!name.length() || name.indexOf('|') >= 0 || seen.indexOf("|" + name + "|") >= 0) continue;
        seen += name + "|";
        message += name + "|" + String(WiFi.RSSI(i)) + "|";
        listed++;
    }
    WiFi.scanDelete();
    if (!connected) {
        WiFi.setAutoReconnect(true);
        WiFi.begin();
    }
    logf("wifi: scan for the menu found %d networks", found);
    tell_menu(message);
}

// Join a network picked on the TV. It is only written to flash once it has connected; a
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
    logf("wifi: \"%s\" from the menu: %s", ssid, ok ? "connected and saved" : "failed, back to the previous network");
    return ok;
}

// Act on a text request from the menu; false when the text is not addressed to the Link.
static bool handle_menu_text(char *text) {
    char *pass;
    if (!strcmp(text, "link?")) {
        answer_menu();
    } else if (!strcmp(text, "link-scan")) {
        send_networks();
    } else if (!strncmp(text, "link-wifi\t", 10) && (pass = strchr(text + 10, '\t'))) {
        *pass++ = 0;
        tell_menu(try_wifi(text + 10, pass) ? "link-wifi-result 1" : "link-wifi-result 0");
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
        uint8_t h[8], body[160] = {};
        if (!get(h, 8, 500)) break;
        uint32_t len = be32(h + 4), keep = min(len, (uint32_t)sizeof body - 1);
        if (!get(body, keep, 500) || !get(nullptr, len - keep, 2000)) break;
        if (memcmp(h, "PKTU", 4) || len < 5 || body[0] != DATATYPE_TEXT) continue;
        handle_menu_text((char *)body + 4);     // NUL terminated by the zeroed buffer
    }
    if (rxp < rxn) stream_dirty = true;      // gave up mid-frame, resync next time
}

static void backup_save();

static void listen_task(void *) {
    uint32_t next_backup = 0;
    for (;;) {
        if (cart_ready && !gone && xSemaphoreTake(cart_lock, 0)) {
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

static void page_status() {
    xSemaphoreTake(log_lock, portMAX_DELAY);
    String log = logbuf;
    xSemaphoreGive(log_lock);
    String s = String("SC64 Link ") + FW_VERSION + "\n";
    s += "cart: " + (cart_ready ? "SummerCart64 firmware " + cart_version : String("not connected")) + "\n";
    s += "bridge: tcp port " + String(BRIDGE_PORT) + ", " + String(sessions) + " sessions\n";
    s += "menu: " + (menu_seen ? "asked for status " + String((millis() - menu_seen) / 1000) + " s ago" : String("has not asked for status")) + "\n";
    s += "wifi: " + (provisioning ? String("setup access point") : WiFi.SSID() + " " + WiFi.localIP().toString() +
                                                                       " " + String(WiFi.RSSI()) + " dBm") + "\n";
    String ra = ra_status();                    // the first lines; /ra has the achievement list
    int cut = ra.indexOf("\n\n");
    s += "retroachievements: " + (cut < 0 ? ra : ra.substring(0, cut)) + "\n";
    s += "uptime: " + String(millis() / 1000) + " s\n\n" + log;
    web.send(200, "text/plain; charset=utf-8", s);
}

// List the save copies; /saves?rm=name deletes one. Files themselves are served statically.
static void page_saves() {
    if (web.hasArg("rm")) LittleFS.remove("/saves/" + web.arg("rm"));
    String s = "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'><title>SC64 Link</title>"
               "<h1>SC64 Link saves</h1><table cellpadding=6><tr><th align=left>File<th>Bytes<th>Saved<th>";
    File dir = LittleFS.open("/saves");
    for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
        time_t when = f.getLastWrite();
        char stamp[24];
        strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M", localtime(&when));
        String name = f.name();
        s += "<tr><td><a href='/saves/" + name + "' download>" + name + "</a><td align=right>" + String(f.size()) +
             "<td>" + stamp + "<td><a href='/saves?rm=" + name + "'>delete</a>";
    }
    s += "</table><p>" + String(LittleFS.usedBytes() / 1024) + " of " + String(LittleFS.totalBytes() / 1024) + " KiB used";
    web.send(200, "text/html", s);
}

// RetroAchievements account. The password is only used to obtain a token, which is what
// the Link keeps; a token can also be posted directly (`token` field).
static void page_ra() {
    if (web.hasArg("watch")) ra_watch(strtoul(web.arg("watch").c_str(), nullptr, 16));   // /ra?watch=f6a4c
    if (web.method() == HTTP_POST) {
        if (web.hasArg("logout")) {
            ra_logout();
        } else if (web.hasArg("enable")) {
            ra_enable(web.arg("enable") == "1");
        } else if (web.arg("user").length() && (web.arg("password").length() || web.arg("token").length())) {
            logf("ra: login requested from %s", web.client().remoteIP().toString().c_str());
            ra_login(web.arg("user"), web.arg("password"), web.arg("token"));
        }
        web.sendHeader("Location", "/ra");
        return web.send(303);
    }
    web.send(200, "text/html",
             "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'><title>SC64 Link</title>"
             "<h1>RetroAchievements</h1><pre>" + ra_status() + "</pre>"
             "<form method=post><p><label>User<br><input name=user required></label>"
             "<p><label>Password<br><input name=password type=password></label><p><button>Log in</button></form>"
             "<form method=post><button name=enable value=1>Turn on</button> "
             "<button name=enable value=0>Turn off</button> <button name=logout value=1>Log out</button></form>"
             "<p>Experimental: the memory agent shares the cartridge port with the game and can crash it. "
             "Leave it off for normal play.");
}

static void page_wifi() {
    if (web.method() == HTTP_POST && web.arg("ssid").length()) {
        web.send(200, "text/plain", "Saved. The Link is restarting and joining the network.");
        delay(300);
        return save_wifi(web.arg("ssid"), web.arg("pass"));
    }
    web.send(200, "text/html",
             "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'><title>SC64 Link</title>"
             "<h1>SC64 Link Wi-Fi</h1><form method=post><p><label>Network<br><input name=ssid required></label>"
             "<p><label>Password<br><input name=pass type=password></label><p><button>Save</button></form>");
}

void setup() {
    Serial.begin(115200);
    log_lock = xSemaphoreCreateMutex();
    cart_lock = xSemaphoreCreateMutex();
    xfer_done = xSemaphoreCreateBinary();
    new_devs = xQueueCreate(8, sizeof(uint8_t));
    logf("SC64 Link %s starting", FW_VERSION);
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
        logf("wifi: no network, join \"SC64-Link\" and open http://192.168.4.1/wifi");
    }
    configTzTime(TIMEZONE, "pool.ntp.org", "time.google.com");
    MDNS.begin("sc64link");
    MDNS.addService("sc64", "tcp", BRIDGE_PORT);
    web.on("/", page_status);
    web.on("/wifi", page_wifi);
    web.on("/ra", page_ra);
    web.on("/ra/set", [] {
        File set = LittleFS.open("/ra/set.json", "r");
        if (!set) return web.send(404, "text/plain", "no achievement set fetched yet");
        web.streamFile(set, "application/json");
    });
    web.on("/saves", page_saves);
    web.serveStatic("/saves/", LittleFS, "/saves/");
    web.begin();
    ArduinoOTA.setHostname("sc64link");
    ArduinoOTA.begin();
    xTaskCreate(bridge_task, "bridge", 8192, nullptr, 3, nullptr);
    xTaskCreate(listen_task, "listen", 8192, nullptr, 2, nullptr);
    ra_begin();
}

void loop() {
    web.handleClient();
    ArduinoOTA.handle();
    poll_serial();
    if ((int32_t)(millis() - next_rtc_sync) >= 0) sync_rtc();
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
