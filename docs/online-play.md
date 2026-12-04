# Online play with a real Nintendo 64

The SC64 Link plays online: the real console against players on emulators, or against
another console with a Link, by a room code. How to use it and what has been seen working
is in [Playing online with the Link](#playing-online-with-the-link) and
[Two consoles](#two-consoles); the project's page has the short version.

The rest of this page is how it came to be: why emulator netplay does not fit a console as
it is, what else exists, the ideas that were weighed and the experiment that became the
feature. It was first written when the answer to "can I play Mario Kart 64 online from the
real console?" was still no.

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
   desync warning. It was tried: see the next section.

## Tried: the console as a peer in emulator netplay

An experiment, on one console with one game (Mario Kart 64, USA), not a feature yet.

The controller hook exists (`firmware/n64/pad.S`, `POST /api/pad`): the Link decides what
the game reads from each of the four ports, either live or, in sync mode, read by read,
with the game waiting until the Link has that read's buttons. The hook sits inside
libultra's exception handler, at its one look at the pending interrupts. An earlier hook in
front of the handler missed about one controller read in 700, which is enough to end any
game kept in step over a network.

With that, the console played as player 1 of a mupen64plus netplay game on a local server,
a script on a computer doing the network side through the Link's bridge:

- A mupen64plus core watching the same game stayed identical to the console, compared in
  memory at every controller read, for 9657 reads (five and a half minutes, menus and a
  Grand Prix race against the computer's karts). Scripted buttons, one player.
- With a mupen64plus window as player 2 (keyboard) and the console's own controller as
  player 1, both ran the same game for four minutes and ended on the same read. Nobody
  compared memory in that run.

What it needs that the public servers do not give:

- A server where the console sets the pace. A console cannot run faster to catch up, and
  runs slightly slower than an emulator's 60 Hz, so on a stock server it falls further and
  further behind. The change is small (only the console's requests fix the buttons of a
  read; the emulators get what exists and wait), but it is a changed server.
- A way in: RMG only lists rooms made by RMG and refuses a room whose video and RSP plugins
  are not its own, and the server refuses a joiner whose emulator version differs. So a
  friend creates the room and the console joins it, on that changed server.

Not known yet: other games; three and four players (emulators patch Mario Kart 64's
timing there, the console would need the same patch); an emulator with the Expansion Pak
against a console without; how it feels with the network client in the Link instead of a
script (the script adds about a fifth of a second to the console's controller); a real RMG.

## Playing online with the Link

The experiment above, made into something to use. Experimental, tried with one game.

| Who plays | Where | State |
|---|---|---|
| Console and emulator | the same network | works: the emulator finds the Link by itself |
| Console and emulator | over the internet | works, with a room code and sc64-link-join; not yet tried between two homes |
| Two consoles | the same network or the internet | by the room's code, typed on the second console's TV; never run with two real consoles: [Two consoles](#two-consoles) |

What everyone needs:

- **The same ROM file** on the console's SD card and on the other player's computer. The
  Link compares its MD5 with the one the emulator sends and refuses another version of the
  game. The project does not provide games.
- **An emulator that speaks mupen64plus netplay, version 17**: RMG (Windows, Linux).
  gopher64 and RMG-K use rollback netplay, Project64, RetroArch and Ares their own: none
  of them can join.
- **Link firmware 0.12.0 or newer.**

The Link is now the netplay server itself (`firmware/src/server.cpp`): it speaks the
mupen64plus server protocol (lobby, TCP and UDP) and lets the console set the pace. Players
far away reach it through a relay (`relay/worker.js`, a Cloudflare Worker): the Link and the
players all connect out to it, so nobody opens a port on a router.

**On the console's side**, on the TV: a game's options (R on the game's screen), **Play online
(SC64 Link)**, then A to open a room. Or in the Link's web page: Games, pick the game, **Play
online**. The Link reads the game from the SD card, opens a room and shows a six-character
room code, with a QR code that opens the invitation page for that room
(`join.html#CODE` on the project's page; the web interface gives the same link to send).
The TV's screen also says whether the game is known to work online (a list on
the project's page, `docs/online-games.json`, by the MD5 of the ROM).

**On the other player's side**, with an emulator that does mupen64plus netplay (RMG):

    sc64-link-join ABC123

(A small program for Windows, macOS and Linux, attached to the Link's
[releases](https://github.com/99retro/sc64-link/releases); its source is `join/`.) It enters the room through the
relay and is, on that computer, the netplay server the emulator talks to. In the emulator's
netplay window, pick the server "SC64 Link ABC123" (or `ws://127.0.0.1:45000`), create a
room with the same game and start it. On the console's own network no code is needed: the
emulator finds the Link by itself.

How it plays:

- The console is always player 1. Its timing settings are the room's (no Expansion Pak for
  anyone) and its save is the one everybody starts from. The save on the SD card is not
  changed by playing online.
- Achievements are off during an online game.

What was measured, Mario Kart 64 (USA), the console against a mupen64plus core (the one RMG
is built on) driven by a script, through the public relay on Cloudflare:

- 150 seconds, 4120 controller reads, the console never held up; the emulator about five
  reads behind and steady.
- With the console as player 1 and its save serving the room: 4325 reads, the game's memory
  compared 644 times between console and emulator, identical every time.
- About 92 messages a second go through the relay for two players.

Cloudflare's free plan counts 20 incoming WebSocket messages as one request and gives
100,000 requests a day, which works out to about six hours of two-player play a day,
shared by everyone using the same relay (an estimate from the published prices, not a
measurement). `relay/` deploys on anyone's own account with `npx wrangler deploy`; the
Link then takes its address in `POST /api/online` (`relay=wss://…`) and sc64-link-join in
`-relay`.

The shorter way. A room on the relay lives where Cloudflare puts it, and from Brazil that
is North America: a message took 167 ms from one end to the other. So the relay also hands
each end a pass to a TURN server (Cloudflare Realtime; secrets `TURN_KEY_ID` and
`TURN_KEY_TOKEN` on the Worker), the Link (`firmware/src/turn.cpp`) and sc64-link-join each
take an allocation there, and the game's datagrams go that way over UDP: 59 ms end to end in
a prototype on the same connection. The room stays for the rest, and for the datagrams
whenever that way goes quiet for three seconds; without the secrets everything goes through
the room as before. sc64-link-join also hands the console's buttons to the emulator at the
console's own pace (the Link stamps them with its clock), which is what keeps the emulator's
picture even. Mario Kart 64 that way: memory identical in 450 comparisons of 450; of 2205
controller reads on the emulator, 16 came more than 60 ms after the one before (95 of 2120
before any of this).

Straight, when it can be. Even 59 ms each way is felt on the other player's controller,
which goes to the console and comes back as the picture. So the two ends also try each
other with nobody between: each says how the TURN server sees its socket from outside and
where it is on its own network, both probe those, and the datagrams go straight once each
hears the other (the same network, or routers that let it happen), with TURN and then the
room behind it. Only tried with both ends on one network, where it is the local network's
delay; between two homes it depends on both routers and has not been tried.

## Two consoles

Each console has its own Link. The first opens a room as above. On the second console's TV:
the same game's options, Play online, **R: Enter with a code**, the code on the on-screen
keyboard, Start. When both are in the room the first console's owner presses A and the game
starts on both. (By HTTP: `POST /api/netplay` with `do=join`, `code=` and `path=` on the
second Link, `POST /api/online` with `do=start` on the first.)

How it is built:

- The second Link is a player of the first one's server, through the same relay room and the
  same shorter ways (TURN, straight) as sc64-link-join (`firmware/src/netplay.cpp`).
- The joining console is a follower: its own buttons, too, are what the room's owner fixed
  for each read, told to the owner as "what my pad holds now". The owner's console is ahead
  of it and has already played those reads.
- A console cannot run faster to catch up. So the owner's console does not get further ahead
  of a joining console than twelve controller reads (it waits for it), and both start their
  game at once when the room begins.
- The joining console starts from the owner's save, written to its cartridge's EEPROM for
  the session. Its own save file for that game can be replaced by what the game saves
  meanwhile; the Link keeps its earlier copy (and the Drive's versions, when connected).

What has been seen, with one console and Mario Kart 64:

- The console as the joining side, the code typed on its TV, in a room whose owner was a
  mupen64plus core behind the relay: in step for 2339 and 1445 controller reads with no
  wait, every datagram by the straight way. Compared in memory with the owner 407 and 246
  times while karts were moving: 94 % and 98 % of the kart blocks matched; the rest matched
  neither that read nor its neighbours, which is what a snapshot taken while the game is
  writing a block looks like, and identical samples kept coming to the end of each run.
- The console as the owner, its room opened and started from the TV, with a mupen64plus
  core entering it the way a second Link does (it says it is a console): 1820 reads in
  step. The owner's game was held at its first reads for about three seconds until the
  other side had started, as it is meant to.

What has not: two real consoles in one room. Whether they keep in step, and how the
waiting feels, is not known. If one console takes about four seconds longer than the other
to reach its first controller read, the games part ways (that is how long a game waits at a
read); games other than Mario Kart 64; a joining console over TURN.

Not tried yet: a real RMG window, two consoles in one room (only one console here), other
games, three and four players, a player who leaves in the middle.

## Expansion Pak and Controller Pak

The Expansion Pak is 4 MiB of RAM on the console's memory bus. A cartridge is not on that
bus, so neither the SummerCart64 nor the Link can provide it.

The Controller Pak (the memory card in the controller) is reached through the controller,
not the cartridge. The menu already has a Controller Pak manager (START on the console)
that dumps and restores it to `/cpak_saves` on the SD card; the web interface lists those
dumps for download under Saves.
