# Online play from a real Nintendo 64: what would it take

Asked while building the Link: "can I play Mario Kart 64 online, me on the real console,
the others on emulators?" Not with what exists, and here is why, so nobody has to
rediscover it.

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

## What could work, as separate projects

1. **Remote players join your console** (the console is the host). A microcontroller on
   controller ports 2-4 plays the inputs received from friends; they watch a low-latency
   video stream of your TV (capture card). No determinism needed, the console is the only
   machine running the game. Latency is the cost: the others play on a stream.
2. **Game-specific netcode.** A ROM hack with real networking, the way some homebrew
   does, using the cartridge's USB port as the link. The Link could carry the packets
   (its bridge already moves data both ways), but each game needs its own patch.
3. **The other way round**: play on an emulator with netplay and use the real controller
   through an adapter. Not what was asked, but it is the only one that exists today.

None of these is part of the SC64 Link.

## Expansion Pak and Controller Pak

The Expansion Pak is 4 MiB of RAM on the console's memory bus. A cartridge is not on that
bus, so neither the SummerCart64 nor the Link can provide it.

The Controller Pak (the memory card in the controller) is reached through the controller,
not the cartridge. The menu already has a Controller Pak manager (START on the console)
that dumps and restores it to `/cpak_saves` on the SD card; the web interface lists those
dumps for download under Saves.
