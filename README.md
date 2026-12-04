# SC64 Link

An ESP32-S3 on the SummerCart64's USB port that puts the cart on Wi-Fi, in the spirit of
[sd2snes+ Link](https://sd2snes.ludufre.com/link/): RetroAchievements on the real console,
online play against another console or an emulator, saves kept in your Google Drive, the
cartridge managed from a phone. The ESP is the cart's USB host, so no PC has to stay attached.

```
N64 <-> SummerCart64 <-USB-> ESP32-S3 <-Wi-Fi-> LAN (browser, MQTT, sc64deployer)
```

![The web interface on a phone and the unlock box on the TV](docs/img/web-home.png)

Project page: <https://99retro.github.io/sc64-link/>

## What works

- **Network bridge**: TCP port 9064 speaks the `sc64deployer server` protocol.
  `sc64deployer -r sc64link.local:9064 info` (upload, dump, debug, ... all go through it).
- **Clock**: the cart RTC is set from NTP at boot and every 6 hours (Brasília time).
- **Save copies**: every 30 s the Link checks the running game's save on the cart and, once
  it has changed and settled, stores a copy on its own flash (current + previous version,
  7 MB available), named after the ROM header (`TITLE-CRC.eep|sra|fla`).
- **Saves in Google Drive** (optional): connect a Google account in the Saves tab (a code
  typed at google.com/device) or on the TV (Start on the Link's screen, then a QR code to
  scan) and those copies also go to a folder "SC64 Link" in that Drive, one file per game,
  earlier versions kept by Drive. The Link asks for the narrowest permission (the files it
  makes itself); see [privacy](https://99retro.github.io/sc64-link/privacy.html).
- **Your account is your RetroAchievements account**: the games, the history and the
  achievements are on your profile there; the RetroAchievements screen on the TV shows a QR
  code that opens it on a phone.
- **On the TV**: with [the menu the Link needs](menu/README.md), START gains an "SC64 Link"
  screen showing Link firmware, Wi-Fi network, address, signal and clock status
  ([screen](tela-link.png)). "A: Wi-Fi setup" lists the networks in range and takes the
  password on an on-screen keyboard; a network is only saved once the Link has joined it.
  A QR code on the screen opens the web interface on a phone.
  "R: RetroAchievements" shows the account, turns achievements on or off, logs in or out
  with the same keyboard and lists the last game's achievements.
- **Online play** (experimental): the real console against players on emulators that speak
  mupen64plus netplay (RMG), or against another console with a Link. On the TV, a game's
  options have "Play online": open a room and pass on its code (or let the other player
  scan the QR code beside it, which opens an invitation page), or enter the code of a room
  on another console. The web interface opens rooms too. A player on an emulator runs
  `sc64-link-join` with the code. Tried with Mario Kart 64 only, and never between two
  real consoles: [docs/online-play.md](docs/online-play.md).
- **Its own firmware, updated from the project's page**: Setup, "Link firmware", looks for a
  newer version and installs it over Wi-Fi when asked.
- **RetroAchievements** (softcore): games started with the menu's agent
  (`ra_mirror_enabled=1` in `sd:/menu/config.ini`, a switch in the web interface) are
  identified by ROM hash and their achievements evaluated on the Link with rcheevos;
  unlocks go to your account. An unlock is announced **on the TV, over the running game**:
  a box with the achievement's badge, name and description slides up from the bottom of
  the picture. Off until you turn it on. See [RetroAchievements](#retroachievements).
- **Web interface**: `http://sc64link.local/` (or the Link's IP address), built to look
  like the menu on the console; light and dark, eight languages, made for a phone first.
  See [Web interface](#web-interface).
- **Eight languages**, on the TV too: English, Portuguese, Spanish, French, German, Italian,
  Japanese and Simplified Chinese. See [Languages](#languages).
- **Back to the menu from the network**: a button in the web interface (and an MQTT
  command) takes the console out of the running game and back to the cartridge's menu,
  as its reset button would. See [Leaving a game](#leaving-a-game).
- **Menu updates without pulling the SD card**: the firmware carries the menu it needs and
  installs it when the console's menu is older.
- **MQTT**: the Link publishes what the console is doing (game, activity, achievements,
  each unlock) to a broker of yours and takes commands from it, so Node-RED, openHAB, a
  script or Home Assistant can follow along. Home Assistant finds it by itself (MQTT
  discovery), nothing to install. Plain or over TLS. See [MQTT](#mqtt).
- **A password, if you want one**: off by default; once set, the web interface, its API
  and updates over Wi-Fi ask for it. See [Security](#security).
- **A light**: the board's RGB LED shows the state (white menu, green game, gold for an
  achievement, red no cartridge, blue waiting for Wi-Fi setup). Can be turned off.
- **Updates over Wi-Fi**: `pio run -e ota -t upload`.

Checked on a real console: the screens on the TV (captured through the menu), joining a
network typed with the on-screen keyboard, the wrong-password path, a Mario Kart 64 save
copied by the Link and identical to the EEPROM contents, two RetroAchievements unlocks in
Mario Kart 64 with the box on the TV, a second game followed (Vigilante 8: its set loaded,
its activity shown; nothing unlocked in it yet), the Link restarting under a running game
without disturbing it, the Link installing the menu by itself after a power cycle, MQTT
against a broker that asks for a password and against one with TLS, the entities in Home
Assistant, the password (every route refusing without it, an update over Wi-Fi refused
without it and accepted with it), the bridge's off switch, and the web interface on a real SD card: folders (an empty one included), a
game's sheet with its cover, code and save file, the menu's settings, files read, written,
renamed and deleted, a game opened and started on the console from the page's API, the
menu restarted, leaving a game from the network (Mario Kart 64 and Vigilante 8, started and
left remotely eight times in a row after 12 to 150 seconds of play, the menu back and
answering 2 to 6 seconds later; also from the Home Assistant button over MQTT), and the
languages: the menu's Link screens captured from the console in all eight, the headline of
the box read back from cart memory in all eight; and logging out of and in to
RetroAchievements with the keyboard on the TV, a wrong password refused and the right one
accepted. **Not yet
tried**: changing Wi-Fi
network from the page, replacing a cover or the background on a real card (the same
upload path as the rest), the light, the
installer on the project page writing a board, the unlock box on a picture 640 pixels wide
(drawn over Vigilante 8 with the game carrying on, but not yet looked at on the TV),
leaving games other than those two, and the translations read by a native speaker of each
language.

Measured through the bridge: about 250 KiB/s over Wi-Fi (the USB link alone reads at
about 1.1 MiB/s, the ESP32-S3 host is full-speed only). A 1.8 MiB file uploaded through
the web interface took 10 s.

## Web interface

| Games | A game | Trophies | Setup |
|---|---|---|---|
| ![](docs/img/web-games.png) | ![](docs/img/web-game-sheet.png) | ![](docs/img/web-trophies.png) | ![](docs/img/web-setup.png) |

- **Home**: what the console is doing, the game's achievement progress, cartridge, Wi-Fi,
  clock and bridge.
- **Games**: the SD card. Open folders, upload (with progress), new folder, rename,
  delete, download. A game's sheet starts it on the console, changes its box cover
  (any picture; it is resized in the browser and stored where the menu looks for it),
  edits its cheat codes and downloads, replaces or deletes its save file.
- **Trophies**: RetroAchievements account, on/off, the text of the box shown on the TV, a
  test box, and the achievements with their badges.
- **Saves**: the copies the Link keeps, and the Controller Pak dumps on the SD card.
- **Setup**: the menu's settings as switches (its `config.ini`), the background picture of
  the menu (any picture; converted in the browser), Wi-Fi, MQTT, the password, menu
  updates, the light, system information, the log.

The SD card belongs to the console, so files are reached through the menu: file screens
work while the console is in its menu, not while a game runs.

Working on it: `tools/dev_server.py` serves `firmware/web/index.html` from a computer and
passes API calls on to a Link; `--storage DIR` makes a folder stand in for the SD card.
`tools/check_ui.js` runs the page's script against a stub of the browser, which catches the
typo that would leave a blank page on the Link.
The page is packed into the firmware by `firmware/scripts/embed_ui.py`.

### HTTP API

Everything the page does goes through these, form-encoded where a body is sent. Open
unless a password is set; then HTTP Basic, user `sc64` (`curl -u sc64:PASSWORD ...`).

| Route | What it does |
|---|---|
| `GET /api/status` | State as JSON (cart, console, Wi-Fi, RetroAchievements, memory, log). `/api/status.txt` is the same as text. |
| `GET /api/achievements` | The last game's achievements with badge URLs. |
| `POST /api/ra` | `enable=0\|1`, `logout`, `label=` (empty: the standard headline in the TV's language), `user=` with `password=` or `token=`, `popup=title` (test box; `text=` for its last line, `unlock=1` for the headline of an unlock), `watch=hex` (debug). |
| `GET /api/fs?path=/dir` | Directory listing. `POST` with `op=rm\|mkdir\|mv` (and `to=`). |
| `GET /api/fs/file?path=` | A file; `offset=`, `length=` for a part. `POST` (multipart) writes it. |
| `POST /api/menu?do=` | `restart`, `press&button=`, `launch&path=&start=1`, `install`, `auto&on=0\|1`, `exit` (leave the running game for the menu). |
| `POST /api/menu/image?revision=N` | Hand the Link a menu image newer than the one it carries (multipart). |
| `GET /sc64menu.n64` | The menu image the firmware carries. |
| `GET /api/wifi/scan`, `POST /api/wifi` | Networks in range; join one (`ssid`, `password`). |
| `GET /api/saves`, `POST` with `rm=` | The Link's save copies; the files are under `/saves/`. |
| `POST /api/backdrop`, `DELETE` | The picture behind the web interface. |
| `POST /api/restart` | Restart the Link. |
| `GET /api/mqtt`, `POST` with any of `enabled=`, `host=`, `port=`, `user=`, `password=`, `base=`, `discovery=`, `tls=`, `ca=` | MQTT settings and whether the broker is connected. What is left out stays as it is; an empty password keeps the stored one; neither it nor the certificate is sent back. |
| `GET /api/system`, `POST` with any of `password=`, `bridge=0\|1`, `led=0\|1`, `language=`, `demo=0\|1` | The password (empty removes it; the Link restarts), the sc64deployer bridge, the light, the language of the TV side (`en pt es fr de it ja zh`), and a screenshot mode in which the menu's screens name a made-up network, address and account until the next restart. |

## Languages

English, Português, Español, Français, Deutsch, Italiano, 日本語 and 简体中文, in three places
that are set apart from each other:

- **The web interface** follows the browser's language until another is picked at the top
  of the page; the choice stays in that browser. Texts: `firmware/web/lang/<code>.json`.
- **The TV**: the headline of the box that announces an unlock and the Link's screens in the
  cartridge's menu use the language kept on the Link. Set it in the web interface (Trophies
  > Language on the TV), with **L** on the menu's SC64 Link screen, or with
  `POST /api/system` and `language=`. The rest of the cartridge's menu is in English, as
  upstream, and so are the names and descriptions of achievements, which come from
  RetroAchievements. A headline of your own (Trophies > First line of the box) replaces the
  standard one in every language; leave it empty to follow the language.
- **The project page** follows the browser too, with a picker at the top
  (`docs/lang/<code>.json`, and pictures per language under `docs/img/<code>/`).

The box is drawn with a 5 by 7 ASCII font, so the French, Japanese and Chinese headlines are
small bitmaps (`firmware/scripts/make_headlines.py`, from Fusion Pixel Font). The menu's font
has Japanese; for Chinese the fork carries a subset of Noto Sans SC with only the characters
its screens use (`assets/fonts/make_link_fonts.py` there). `tools/check_lang.py` checks every
translation against English: same keys, same placeholders, same markup.

To add a language: copy `en.json` in both `lang` folders and translate it, add its code to
`LANGUAGES` in `firmware/scripts/embed_ui.py`, `tools/dev_server.py` and `docs/index.html`,
a headline in `make_headlines.py`, and a block of texts in the fork's
`src/menu/views/link_lang.c`.

## MQTT

Off until a broker is set: **Setup > MQTT** in the web interface (address, port, user and
password if the broker asks for them). Saving a broker turns it on. With the base topic left
as `sc64link`:

| Topic | What |
|---|---|
| `sc64link/status` | `online` / `offline` (last will), retained. |
| `sc64link/state` | JSON, retained, every 5 s and right after a command. |
| `sc64link/unlock` | JSON, once per achievement unlocked. |
| `sc64link/icon`, `sc64link/badge` | Address of the picture of the game being followed and of the last achievement unlocked; retained, published when they change. |
| `sc64link/set/achievements` | `ON` / `OFF`: evaluate achievements, or leave games untouched. |
| `sc64link/set/popup` | Any text: drawn in a box over the running game. |
| `sc64link/set/label` | First line of the box that announces an unlock (33 characters at most). |
| `sc64link/set/menu` | Anything: leave the running game for the menu. |
| `sc64link/set/restart` | Anything: restart the Link. |

```json
{"version":"0.10.0","cart":true,"cart_firmware":"2.20.2","console":"MARIOKART64","menu":false,
 "ip":"192.168.1.50","rssi":-40,"memory":110,"boot":1796300000,"reset":"power on",
 "ra":{"enabled":true,"user":"you","tracking":true,"game":"Mario Kart 64","presence":"Racing in Mushroom Cup",
       "unlocked":2,"total":72,"points":6,"label":"ACHIEVEMENT UNLOCKED","icon":"https://...",
       "unlock":{"count":1,"title":"...","description":"...","points":3,"badge":"https://...","time":1796300000}}}
```

`console` is `menu` while the menu is up, else the title in the ROM header; `memory` is the
Link's free RAM in kB, `boot` when it started (Unix time). An unlock:

```json
{"event_type":"unlocked","title":"...","description":"...","points":3,"badge":"https://...","time":1796300000,"game":"Mario Kart 64"}
```

**TLS**: the switch under the broker's settings. A broker with a certificate from a public
authority needs nothing else. For your own authority, paste its certificate (PEM) in the
field that appears; the broker's certificate has to name the address you typed. Usual port:
8883.

**Home Assistant**: with discovery on (the default), the Link announces a device under
`homeassistant/device/sc64link_<id>/config` and its 26 entities show up through the MQTT
integration: game, activity, achievements unlocked, total and remaining, progress, points,
last achievement, console, pictures of the game and of the last badge, playing, cartridge,
an achievements switch, the title of the box, an event per unlock, a notify entity that
writes on the TV, buttons for a test box, for going back to the menu and for a restart,
and diagnostics (account, cartridge firmware, free memory, running since, last restart
reason, Wi-Fi signal). Turning discovery or MQTT off takes them away again.

Checked against Mosquitto 2 and a current Home Assistant: the entities, the switch both
ways, the event (with a message sent by hand), a broker that asks for a password, TLS with
its own authority accepted and, without it, refused. Not yet seen: an unlock published from
a real achievement.

## Hardware

- Board: ESP32-S3 N16R8 with two USB-C connectors (tested on a YD-ESP32-23 2022-V1.3).
- **Close the `USB-OTG` solder jumper** on the back of the board ([photo](onde-soldar.png)).
  It routes 5 V to the `USB` connector. The cart only enables its USB side when it senses
  5 V on the cable; without it the ESP sees the cart but the cart never answers.
- `USB` connector -> SummerCart64. `COM` connector -> any 5 V USB charger (or a computer,
  for the first flash and the serial log at 115200 baud).
- A case to print, in black or white with the logo in three colours, or in one colour:
  [`case/`](case/). Printed and fitted.

## Build and flash

The easy way, from Chrome or Edge on a computer: the
[installer on the project page](https://99retro.github.io/sc64-link/#install) writes
the firmware through the board's `COM` connector, nothing to install.

From source ([PlatformIO](https://platformio.org/)):

```sh
cd firmware
pio run -t upload --upload-port /dev/cu.usbmodemXXXX   # first time, COM connector
pio run -e ota -t upload                                # afterwards, over Wi-Fi
SC64_LINK_PASSWORD=... pio run -e ota -t upload         # the same, with a password set on the Link
```

The build fetches rcheevos and the menu image (`scripts/fetch_rcheevos.py`,
`scripts/fetch_menu.py`). The light is on GPIO 48 (`-D LED_PIN=38` for boards that have it
there); on the YD-ESP32-S3 it only lights with the `RGB` solder jumper closed.

## Wi-Fi setup

With no known network the Link opens the access point `SC64-Link`; join it and open
`http://192.168.4.1/`, Wi-Fi tab. The same tab changes network later, and so does the
screen on the TV. Over the COM port, send one tab-separated line:
`wifi<TAB>network<TAB>password`. Only 2.4 GHz.

## Menu

The Link needs a menu that speaks its commands: see [menu/README.md](menu/README.md). The
menu can be driven and looked at from the network, which is how its screens are checked:
`tools/menu_screenshot.py out.png start down down down down down a` opens the Link screen
and saves what the TV shows; `tools/menu_text.py "file-crc /sc64menu.n64"` sends one text
command. The controller is ignored for 20 s after each remote command, so a held or
drifting stick cannot fight the remote presses.

## Leaving a game

A cartridge cannot press the console's reset button, so the menu fork's agent does the next
best thing. When asked (the button on the Home tab, `POST /api/menu?do=exit`, or MQTT), the
Link writes a short routine into cart memory and flags it; on the next frame the agent
jumps into it. The routine halts the RSP, lets the RDP run dry, turns sound and picture
off, masks every interrupt, switches the cartridge back to its bootloader and enters the
bootloader's IPL3 with the registers the console has after a reset
(`firmware/n64/leave.S`, after SummerCart64's own `boot.c` and `reboot.S`). The menu is back
a few seconds later.

- It needs the agent in the game, so the game has to have been started with
  `ra_mirror_enabled=1` (the RetroAchievements switch of the menu's settings; the Link's
  own achievements switch can be off) and menu revision 5 or newer.
- What the game has not saved is lost, as with the button. Saves already written are kept:
  the cartridge writes them to the SD card as usual.
- Unlike a real reset, the console's video, sound and graphics chips are not reset, only
  silenced. If a game is caught in a state this does not cope with, the console stays on a
  black screen and wants its power switch. That happened once, a minute into a Mario Kart
  64 race, with a first version that halted the RSP in the middle of a task; the routine
  now lets the RSP end its task and the RDP draw what it holds before it silences them,
  and has since left Mario Kart 64 and Vigilante 8 eight times out of eight, after 12 to
  150 seconds of play. Two games are not all games. `tools/check_leave.py` runs the routine
  in an emulated CPU.

## Security

Nothing asks for a password until one is set in **Setup > Security**. From then on the web
interface and every API route want HTTP Basic credentials (user `sc64`), and so does an
update over Wi-Fi. The password is kept in the Link's flash as it is, and HTTP is not
encrypted: this keeps housemates and other devices on the network out, not someone who can
listen to the network.

Two doors a password does not close, each with its own switch: the sc64deployer bridge on
port 9064, whose protocol has no way to ask for one (turn it off in the same section if you
do not use it), and MQTT, which is as protected as your broker. A forgotten password is
cleared by flashing the firmware again over the `COM` connector with the flash erased
(`pio run -t erase`).

## RetroAchievements

The N64's RAM is not visible on the cartridge bus. The menu fork installs a small agent
with the game: once per video frame it copies the RAM ranges named in a list into a
snapshot in cart memory. The Link runs
[rcheevos](https://github.com/RetroAchievements/rcheevos) (`rc_client`), learns from it
which bytes the achievement set reads, writes that list to the cart and evaluates the set
on the snapshots it pulls over USB (`firmware/src/ra.cpp`).

- The agent copies with the console's interrupts held off and hands the cartridge port
  back as it found it, so the game never sees a transfer that is not its own. The price is
  the console's time: about 4 us per range and 0.2 us per byte, every frame (Mario Kart 64:
  768 bytes in 35 ranges, about 0.3 ms). The Link caps a set at 240 16-byte blocks;
  achievements that need more are switched off, not guessed at.
- The Link sees most frames, not all (about 55 of 60 per second), so an achievement that
  hinges on a single frame can be missed, and one that requires something *not* to happen
  can in principle be granted when the forbidden thing fell on a frame it did not see.
  Softcore only.
- A frame is never evaluated on memory that has not arrived: when a pointer leads
  somewhere that is not in the snapshot yet, the frame is dropped and the range added.
- The box on the TV is drawn by the agent: the Link renders it (badge, three lines of
  text), stores the pixels in cart memory, and the agent copies them into each frame buffer
  the game puts on screen (`firmware/src/popup.cpp`). 16-bit video modes 320 or 640
  pixels wide, which is nearly every game; while it is up it costs the console about 3 ms
  per new frame (6 ms on 640, where every pixel is drawn twice as wide; on a 640 by 480
  picture the box is half as tall and sits mid-screen). A line holds 33 characters; a longer
  name or description ends at a word with "...". Its first line follows the language of the
  TV side or can be your own (Trophies tab), and "Test box on the TV" draws one without
  unlocking anything.
- Debugging a set: `GET /api/ra/set` returns the achievement definitions as the server
  sent them, and `/api/ra?watch=<address>` (hex, as RetroAchievements writes it) follows
  that 32-bit value on every frame the Link evaluates: `/api/status.txt` then shows its
  value, every bit seen set and how often it changed. That tells "the game never did it"
  from "the Link missed it".
- Anything else that holds the cart (a `sc64deployer` session on the bridge, an update of
  the Link) stops the evaluation for as long as it lasts.
- The server marks the Link as an unknown emulator ("Hardcore unlocks cannot be earned").
- The first start of a game hashes its ROM over USB (about a second per MiB); the hash is
  then remembered.
- ROMs above 56 MiB leave no room for the mirror and get no agent.

## Credits

The logo is the [SummerCart64](https://github.com/Polprzewodnikowy/SummerCart64) logo by Mateusz
Faderewski (GPL-3.0) with LINK added (`brand/make_logo.py`). The menu is a fork of
[N64FlashcartMenu](https://github.com/Polprzewodnikowy/N64FlashcartMenu). Achievements are evaluated
with [rcheevos](https://github.com/RetroAchievements/rcheevos). The routine that leaves a game
follows the SummerCart64 bootloader. Not affiliated with Nintendo, RetroAchievements or the
SummerCart64 project.

## Licence

[GPL-3.0](LICENSE). The firmware carries a build of the menu fork and the SummerCart64 logo,
both GPL-3.0; the menu's source is
[99retro/N64FlashcartMenu, branch `feat/ra-link`](https://github.com/99retro/N64FlashcartMenu/tree/feat/ra-link).
Libraries: rcheevos (MIT), Adafruit GFX (BSD), PNGdec (Apache-2.0), the Arduino core for
ESP32 (LGPL-2.1).

## Limits

- No password until you set one, and none at all on the sc64deployer bridge: see
  [Security](#security).
- One bridge client at a time, like `sc64deployer server`.
- The stock N64FlashcartMenu release build does not listen on USB; the TV screens, the
  achievements and the file screens need [the fork](menu/README.md).
- Leaving a game from the network needs the agent in that game; without it, getting back to
  the menu takes the console's reset button or power switch.
- An Expansion Pak is RAM inside the console; neither the cartridge nor the Link can stand
  in for one.
- Online play (the console against emulators, by a room code) is experimental and has been
  tried with Mario Kart 64 only; see [docs/online-play.md](docs/online-play.md).
- Network names containing `|` are not listed (it is the field separator).
