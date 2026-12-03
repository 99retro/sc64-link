# SC64 Link

An ESP32-S3 on the SummerCart64's USB port that puts the cart on Wi-Fi, in the spirit of
[sd2snes+ Link](https://sd2snes.ludufre.com/link/). The ESP is the cart's USB host, so no PC
has to stay attached.

```
N64 <-> SummerCart64 <-USB-> ESP32-S3 <-Wi-Fi-> LAN (sc64deployer, Home Assistant, browser)
```

## What works

- **Network bridge**: TCP port 9064 speaks the `sc64deployer server` protocol.
  `sc64deployer -r sc64link.local:9064 info` (upload, dump, debug, ... all go through it).
- **Clock**: the cart RTC is set from NTP at boot and every 6 hours (Brasília time).
- **Save copies**: every 30 s the Link checks the running game's save on the cart and, once
  it has changed and settled, stores a copy on its own flash (current + previous version,
  7 MB available). `http://sc64link.local/saves` lists them for download, named after the
  ROM header (`TITLE-CRC.eep|sra|fla`).
- **On the TV**: with the menu from `menu/` the settings menu (START) gains an "SC64 Link"
  screen showing Link firmware, Wi-Fi network, address, signal and clock status
  ([screen](tela-link.png)). From there "A: Wi-Fi setup" lists the networks in range and
  takes the password on an on-screen keyboard. A network is only saved once the Link has
  joined it; a wrong password leaves it on the network it had.
- **RetroAchievements** (softcore): games started by the menu's memory agent
  (`feat/ra-link`, `ra_mirror_enabled=1` in `sd:/menu/config.ini`) are identified by ROM
  hash and their achievements evaluated on the Link with rcheevos; unlocks go to your
  account. Log in at `http://sc64link.local/ra`, which also lists the achievements and
  what the game is doing. See [RetroAchievements](#retroachievements).
- **Status page**: `http://sc64link.local/` shows cart, Wi-Fi and the log.

Checked on a real console: the Link screens on the TV (captured through the menu), joining
a network typed with the on-screen keyboard, the wrong-password path, and a Mario Kart 64
save copied by the Link about a minute after the game started, identical to the EEPROM
contents in the cart.
- **Updates over Wi-Fi**: `pio run -e ota -t upload`.

Measured through the bridge: about 250 KiB/s over Wi-Fi (the USB link alone reads at
about 1.1 MiB/s, the ESP32-S3 host is full-speed only).

## Hardware

- Board: ESP32-S3 N16R8 with two USB-C connectors (tested on a YD-ESP32-23 2022-V1.3).
- **Close the `USB-OTG` solder jumper** on the back of the board ([photo](onde-soldar.png)).
  It routes 5 V to the `USB` connector. The cart only enables its USB side when it senses
  5 V on the cable; without it the ESP sees the cart but the cart never answers.
- `USB` connector -> SummerCart64. `COM` connector -> any 5 V USB charger (or a computer,
  for the first flash and the serial log at 115200 baud).

## Build and flash

```sh
cd firmware
pio run -t upload --upload-port /dev/cu.usbmodemXXXX   # first time, COM connector
pio run -e ota -t upload                                # afterwards, over Wi-Fi
```

## Wi-Fi setup

With no known network the Link opens the access point `SC64-Link`; join it and open
`http://192.168.4.1/wifi`. The same form is at `/wifi` once it is on the network. Over the
COM port, send one tab-separated line: `wifi<TAB>network<TAB>password`. Only 2.4 GHz.

## Menu

`menu/sc64-link.patch` is the change to [N64FlashcartMenu](https://github.com/n64brew/N64FlashcartMenu)
(on top of commit `02c7685`); the same commits are on the `feat/link` branch of
[hudsonbrendon/N64FlashcartMenu](https://github.com/hudsonbrendon/N64FlashcartMenu/tree/feat/link):

- USB stays initialised in release builds (upstream only does it in debug builds).
- "SC64 Link" screen under START. The menu sends text packets and the Link answers with
  text commands: `link?` -> `link version|network|address|signal|clock`, `link-scan` ->
  `link-networks name|signal|...`, `link-wifi<TAB>name<TAB>password` -> `link-wifi-result 0|1`.
- `file-crc <path>` USB command: answers `crc <path> <size> <crc32>`.
- `press <button>` and `screenshot` USB commands, so the menu can be driven and looked at
  from the network: `tools/menu_screenshot.py out.png start down down down down down a`
  opens the Link screen and saves what the TV shows. The controller is ignored for 20 s
  after each remote command, so a held or drifting stick cannot fight the remote presses.

With that menu running, a new build can be installed and started over Wi-Fi, console on:

```sh
sc64deployer -r sc64link.local:9064 debug --no-writeback \
    --init "send-file /sc64menu.n64 @output/sc64menu.n64@" < /dev/null   # write it to the SD card
tools/menu_text.py "file-crc /sc64menu.n64"                             # compare with the local file
sc64deployer -r sc64link.local:9064 upload output/sc64menu.n64          # load it in cart memory
tools/menu_text.py reboot                                                # and boot it
```

`upload` leaves the cart in "boot the ROM in memory" mode until the cart loses power, and
the Link keeps the cart powered. Send config 5 = 0 (or `sc64deployer reset`) to go back to
loading the menu from the SD card.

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
- Debugging a set: `GET /ra/set` returns the achievement definitions as the server sent
  them, and `/ra?watch=<address>` (hex, as RetroAchievements writes it) follows that 32-bit
  value on every frame the Link evaluates: the page then shows its value, every bit seen
  set and how often it changed. That tells "the game never did it" from "the Link missed it".
- Anything else that holds the cart (a `sc64deployer` session on the bridge, an update of
  the Link) stops the evaluation for as long as it lasts.
- The server marks the Link as an unknown emulator ("Hardcore unlocks cannot be earned").
- The first start of a game hashes its ROM over USB (about a second per MiB); the hash is
  then remembered.
- ROMs above 56 MiB leave no room for the mirror and get no agent.

## Limits

- No authentication on the bridge, `/wifi` or OTA: keep it on a trusted LAN.
- One bridge client at a time, like `sc64deployer server`.
- The stock N64FlashcartMenu release build does not listen on USB; the TV screens need
  the patched menu.
- Network names containing `|` are not listed (it is the field separator).
