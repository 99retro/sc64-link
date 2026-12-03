# The menu the Link needs

The SC64 Link talks to the menu on the console over the cartridge's USB port. The stock
[N64FlashcartMenu](https://github.com/Polprzewodnikowy/N64FlashcartMenu) does not listen
there in release builds, so the Link uses a fork:
[hudsonbrendon/N64FlashcartMenu, branch `feat/ra-link`](https://github.com/hudsonbrendon/N64FlashcartMenu/tree/feat/ra-link).

What the fork adds:

- USB stays initialised in release builds.
- The "SC64 Link" screen under START: status, Wi-Fi setup, RetroAchievements.
- USB text commands for the Link: `link?`, `link-scan`, `link-wifi`, `link-ra*`, `version`,
  `fs-ls`, `fs-get`, `fs-put`, `fs-rm`, `fs-mkdir`, `fs-mv` (file access through a staging
  area in cart memory), `launch`, `reboot`, `press`, `screenshot`, `file-crc`.
- The RetroAchievements agent installed with a game (`src/boot/ra_agent/agent.S`), which
  also draws the unlock box over the game and, from revision 5 of the menu, gives the
  console back to the menu when the Link asks.

## Installing it

The Link's firmware carries the menu image it needs and installs it whenever the console's
menu is older: with the console in its menu, the Link loads the image into cart memory,
restarts the menu into it and writes it to the SD card as `/sc64menu.n64`. Updating the
Link is all it takes; nobody has to pull the SD card.

The first time is the exception. The console has to be running a menu that answers on USB
at all: any build of this fork, or a debug build of the stock menu. On a cartridge that
only ever had the stock release menu, copy the image to the SD card as `sc64menu.n64` once.
The Link hands it out at `http://sc64link.local/sc64menu.n64` (Setup > Menu updates >
Download the image), and it is attached to the fork's releases.

To try a menu newer than the one in the firmware, hand it to the Link (Setup > Menu updates
> Try another image, or):

```sh
curl -F file=@sc64menu-rev6.n64 "http://sc64link.local/api/menu/image?revision=6"
```

The revision number is the one the menu answers to the `version` command
(`LINK_MENU_REVISION` in `src/menu/usb_comm.c`). The firmware's own image comes from
`firmware/scripts/fetch_menu.py`.
