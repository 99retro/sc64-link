# Online play from a real Nintendo 64: what would it take

Asked while building the Link: "can I play Mario Kart 64 online, me on the real console,
the others on emulators?" Not with what exists. Here is why, what does exist, and what the
Link could grow into, so nobody has to rediscover it. None of it is in the Link today.

## How emulator netplay works

Mupen64Plus netplay, Project64 netplay and the Mario Kart 64 online servers built on
them all use **input synchronisation**: every player runs the same ROM from the same
starting state, and each frame only the controller inputs travel over the network. A
frame is not run until every player's input for it has arrived. That only works when all
machines are deterministic copies of each other and can **stop and wait**.

## Why a real console does not fit

- **It cannot wait.** The game on the console runs at the pace of its video hardware.
  There is no way to hold frame N until a remote input shows up, short of patching each
  game.
- **It is not a copy of the emulators.** Timing differs in small ways (boot, audio,
  frame pacing, random seeds taken from counters). Two real consoles drift apart, a
  console and an emulator more so. Input-sync netplay desyncs within seconds.
- **Inputs enter through the controller ports**, which the cartridge does not touch.
  Feeding remote players in would need a second device on ports 2-4 pretending to be
  controllers.

## What exists today (looked up in December 2026)

- **Emulator netplay** is where people play Nintendo 64 games online. The mupen64plus
  netplay protocol (gopher64, simple64, RMG, with a public or self-hosted
  [server](https://github.com/gopher64/gopher64-netplay-server)) exchanges controller
  inputs per controller poll over UDP, shares saves and timing settings over TCP at the
  start, and every 600 frames compares the CPU's CP0 registers between players to notice a
  desync. [RMG-K](https://www.pcgamer.com/software/nintendo-64-emulator-just-implemented-rollback-netcode-for-the-entire-library-it-was-honestly-not-that-hard/)
  added rollback netcode for the whole library in May 2026, two players only for now.
  Nintendo Switch Online has Mario Kart 64 online; the PC ports (SpaghettiKart, Mario Kart
  64 Recompiled) are native programs, not the console.
- **[N64-NetLib](https://github.com/buu342/N64-NetLib)** is the one project that puts a real
  console online: a library for homebrew, a UDP protocol with its own reliability, a master
  server, and a PC program that stays tethered to the flashcart's USB port and carries the
  packets. Homebrew written for it only (three examples: Hello World, Tic Tac Toe,
  Realtime); its author is clear that retail games would need their engines rewritten.
- **Remote players on a real console**: an [Arduino Due](https://blog.arduino.cc/2024/12/13/move-mario-remotely-with-this-online-n64-controller-system/)
  on a controller port, fed from a web page, with a capture card streaming the picture
  back. [BlueRetro](https://github.com/darthcloud/BlueRetro) shows an ESP32 can be all
  four controllers at once. [remote64](https://github.com/bigbass1997/remote64) does the
  same for testing homebrew on hardware one does not own.
- **The modem**: Randnet's services have been revived by fans, and
  [modem support was asked for](https://github.com/Polprzewodnikowy/SummerCart64/discussions/57)
  on the SummerCart64; its author answered that it means reverse engineering the modem's
  software first. Nothing to build on yet.

## What the Link could do, in order of how sure it is to work

1. **Be the N64-NetLib client.** The Link sits where NetLib's PC program sits and already
   moves UNFLoader packets both ways. It would find servers, fetch the ROM, start it and
   carry the packets: NetLib homebrew online with no computer attached. Certain to work,
   moderate work (their UDP reliability layer has to be written again for the ESP32), and
   little to play with it today.
2. **Friends as players 2 to 4, through the cartridge.** The agent the menu installs with a
   game already runs on every exception and already exchanges data with the Link through
   cart memory. On the interrupt that ends a controller read it can replace what ports 2,
   3 and 4 answered with what remote players sent, so they show up as plugged-in
   controllers: nothing on the controller ports, no solder. The remote players need to see
   the game, which is a capture card and a video call or stream on the host's side, and
   they play with that stream's delay (fine for Mario Party, rough for a race). Any game
   the agent supports, and a phone becomes a spare controller in the same room. A real
   piece of work: a new agent revision that hooks the SI interrupt, an input channel on the
   Link, a gamepad page.
3. **The console as a peer in emulator netplay.** The protocol is known and counts
   controller polls, which a hook on the console could count too. But the emulators also
   synchronise their CPU timing settings and compare CP0 registers because games read
   timers and counters; a console cannot be made to match an emulator there, and it cannot
   wait cheaply for a late packet. It might hold for a game whose logic depends on inputs
   alone. A long shot, per game, and the first thing the other players would see is the
   desync warning.

## Expansion Pak and Controller Pak

The Expansion Pak is 4 MiB of RAM on the console's memory bus. A cartridge is not on that
bus, so neither the SummerCart64 nor the Link can provide it.

The Controller Pak (the memory card in the controller) is reached through the controller,
not the cartridge. The menu already has a Controller Pak manager (START on the console)
that dumps and restores it to `/cpak_saves` on the SD card; the web interface lists those
dumps for download under Saves.
