# arqGEN

An emulator for Sega's 8- and 16-bit consoles, built for ARM and x86 handhelds: SG-1000, Master
System, Game Gear, Mega Drive (Genesis), Mega CD (Sega CD), 32X and Pico, and the System E, C and C2 arcade boards; and
for Coleco's ColecoVision, which has the SG-1000's chips, and the Adam, the computer made of it. It is a C port of
[ares](https://github.com/ares-emulator/ares)'s cores, which stay the reference: each part is
checked against ares itself, frame by frame and sample by sample.

## Status

| System | State |
|---|---|
| Master System, Game Gear | Runs. Pictures and sound match ares on the games checked. The Graphic Board drawing tablet is plugged in by itself for the software that wants it, worked by touch, the mouse or the stick. Two Game Gears can play on the Gear-to-Gear cable (Gear-to-Gear Link Mode). Together: both in the one core (or the Two Game Gears subsystem for a game each), player 2 on the second pad, the screens side by side, one above the other or one alone, and player 2's save in the save folder's `arqGEN/Player 2`. Separate: one Game Gear on each device, joined through RetroArch's netplay, with Exact timing (the default, for a short ping) or Standard (Arqulators' shared Link Mode, its docs/LINK.md). |
| System E | Runs the arcade board's sets from MAME-style zips (a clone's missing ROMs are taken from its parent's zip beside it): two Master System VDPs, the back one showing through the front one's clear pixels, two PSGs, the banked ROM. Coins on Select, the service and test switches on L3 and R3; the wheel and pedal on the left stick and R2 (or the D-pad and B), the dial on the mouse or the D-pad. The encrypted CPUs (the MC-8123, with the key from the set's zip, and the 315-5177) decrypt as MAME's do. |
| SG-1000 | Runs. Pictures and sound match ares on the cartridge games checked. The Terebi Oekaki's tablet works the same way. The SC-3000's keyboard is the frontend's or the one on the screen, and its tape deck (the SC-3000 Tape Deck option) plays a .wav or .bit beside the cartridge, or one given by the SC-3000 with a Tape subsystem, and records to a new .wav in the save folder's `arqGEN/Tapes`. An .sf7 disk starts the SF-7000, its 64 KiB of RAM and disk drive, with its IPL ROM as `sf7000.rom` in the system folder; the disk is saved as the game's save. An .omv file, or the SG-1000 Console option, runs a game on the Othello Multivision, its keypad on the frontend's 1-0 and A-H keys or on the screen. |
| ColecoVision | Runs .col games, plain cartridges, MegaCarts and the boards that keep a save in an EEPROM or in flash, with its BIOS as `colecovision.rom` in the system folder. The Super Game Module (32 KiB of RAM and an AY-3-8910) is always there for the games that use it. B and A are the controller's left and right buttons; its keypad is the right stick (1 to 9 as they're laid out), with 5 on R3, 0 on L3, * on L, # on R and 1 to 4 on Start, Select, Y and X too, or the keyboard's digits, - (*) and = (#), or both players' on the screen: L3 on the first pad opens those (On-Screen Keyboard, on by default), and L2 is then its 0. The Super Action Controllers (purple on L2, blue on R2), the driving module's wheel and pedal (B or R2) and the Roller Controller are plugged in by themselves for the games made for them, or chosen as the port's device; the left stick, the D-pad or the mouse turns them. With the wheel, player 1's keypad and Up and Down also work the second port's controller, which those games start and shift gear with. |
| Adam | Coleco's computer: runs data packs (.ddp, 256 KiB) and disks (.dsk, 160 KiB, or 320 KiB). Its keyboard, tape drive, disk drive, printer and the network that joins them each run their own ROM on their own 6801, so loading takes as long as it did. The ROMs come from MAME's `adam.zip`, `adam_kb.zip`, `adam_ddp.zip`, `adam_fdc.zip` and `adam_prn.zip` in the system folder or its `adam` folder (and `adam_fdc_320kb.zip` for the larger disks), beside `colecovision.rom`. What it writes to the tape or disk is kept as the game's save, and the image itself is left as it was. The keyboard is the frontend's: F1 to F6 are the SmartKeys I to VI, or it is on the screen; the controllers are the ColecoVision's. Not there yet: a second drive, the 3.5-inch disks, the Adam's own cartridges and what the printer prints. |
| Mega Drive | Runs: 68000, Z80, VDP, YM2612, PSG, three- and six-button pads, the mouse, the Activator, save RAM, serial EEPROMs, the J-Cart and Realtec boards and the SVP chip. The chip's own 2 KiB ROM isn't included or needed: it only starts the chip, which here starts in the state that ROM is seen to leave. (A copy is used if one is given.) Pictures and sound match ares on the games checked. A game copied with a Super Magic Drive (.smd) is put right as it loads. |
| Mega CD | Runs, from CHD images, cue sheets, CloneCD (.ccd), .mds, .iso and .ecm images and .m3u lists of them, in a .zip (read where it lies) or a .7z (unpacked into memory) too, which the Archives option changes, alone or with a cartridge that uses it (MSU-MD). Pictures and sound match ares on the discs checked. A data track stored as 2048-byte sectors gets its error detection and correction bytes back as the disc has them. MD+ cartridges play their tracks too. Backup RAM is kept per game or per BIOS region, and the RAM cartridge can be in the slot. The CD player shows CD+G graphics from the disc's subchannel: a .ccd's .sub, what a CHD or MDS recorded, or a .cdg beside the image. |
| Pico | Runs: the Mega Drive's 68000 and VDP with the tablet (its buttons, the pen on the drawing pad and on the storyware, the book's pages) and the speech chip. A game is taken for a Pico one by its header, or by the Sega Pico option. Checked against PicoDrive on every game of MAME's software list: they show the screens it shows, some a moment sooner or later, and a few it leaves black run here. The Keyboard Pico is plugged in for the games made for it (or always, by its option), typed on the frontend's keyboard or on the screen. |
| 32X | Runs: both SH-2s with their cache, timers, DMA and serial link (Arqulators' SH-2, which arqSAT uses too: a port of Mednafen's, with its recompiler), the frame buffer and the PWM sound. A disc made for the Mega CD and the 32X together gets both (the Mega CD 32X option), with the 32X's boot ROMs in the system folder. A cartridge is taken for a 32X one by its extension or its header. |
| System C, C2 | Runs every set MAME has for the arcade boards made of Mega Drive parts, from MAME-style zips (a clone's missing ROMs are taken from its parent's zip beside it): the 68000 at 8.95 MHz, the Mega Drive's VDP with a RAM of 2048 colours of the board's own, a YM3438 in mono, the protection chips and, on the C2, the uPD7759's speech. Checked against MAME frame by frame: the pictures are the same but where a game's timing or its random numbers move something. Coins on Select, buttons 1 to 3 on B, A and Y, the service button and test switch on L3 and R3; dials, wheels and levers where a cabinet had them (the dial on the mouse, the left stick or the D-pad). They run at about 61 frames a second, as the games set up the VDP, or at 60 by an option. The switches are as MAME's defaults are, and the board's battery-backed RAM is the game's save. The photo-sticker machines run without their camera and printer. |

The libretro core (`arq_gen_libretro`) plays all of them, with save states (runahead, rewind and
netplay included: a Mega Drive state stays one size all game), cheats, soft patches, memory maps for
achievements and disc changes. Its Mode option picks how: **Exact** runs as ares does, clock for
clock; **Balanced** runs the Mega Drive a line at a time with recompilers for the 68000 and the
SH-2s, its picture and sound made on threads of their own;
**Fast** is Balanced with the Mega CD's VDP left behind the 68000 while nothing could see it, and
the 32X's SH-2s run in longer turns on their recompiler's leanest path. The Master System, Game Gear
and SG-1000 run as Exact in every mode. The 32X CPU option swaps the SH-2s' recompiler in Balanced and
Fast for the block interpreter or the plain one, to find out why a game goes wrong.
Frameskip (off, automatic from the frontend's sound buffer, or a fixed count) skips drawing only, so the game
runs the same. The FM option picks the chip: the first consoles' YM2612 with its ladder buzz, the later YM3438, or
the YM3438 with every bit its operators make. Options beyond the console (Balanced and Fast) lift the
sprite limit, smooth 2-tile column scrolling a tile at a time, and hide layers one by one; they are off
by default.
HD Sega CD Graphics Chip (Balanced and Fast) draws what the Mega CD's graphics chip rotates and scales
2 to 4 times finer each way. The chip draws each image again at that scale, kept by its tiles; a tile in
VRAM with the same contents as one of them, however the game put it there, is drawn from the finer one,
and the lines showing such tiles are drawn at that scale, the rest of the picture made larger. Sprites
and windows stay as they are; interlace, borders and the NTSC filter keep the picture at its own size.
The left stick presses the D-pad too (Left Stick as D-Pad, on by default), on every system and on each port
with a pad or a joystick. Where it already has a job it keeps it: the Pico's and the drawing tablets' pens, the
paddle and the Sports Pad, the ColecoVision's spinner, wheel and roller, the XE-1AP, and the arcade boards' dials
and System E's wheel.
L3 opens a keyboard on the screen (On-Screen Keyboard, on by default) on the machines that have keys: the SC-3000, the
Adam, the ColecoVision, the Othello Multivision and the Keyboard Pico. It's typed on with the sticks, with the D-pad and
buttons (Two-Thumb Typing) or by touch. Keyboard Opacity says how much of the picture its keys hide (50% by default), and
Keyboard Position puts it at the bottom or the top, where R3 or its handle moves it too. Keyboard Typing Buttons picks the
shoulder buttons that type.
`genrun` runs a game headless for the checks below.

`arqGEN`, the standalone app, is Arqulators' app with this core built in: it finds the games in a
Games folder, keeps their saves and states, and has the core's options in its menu. The nightly
builds it as AppImages for x86-64 and 64-bit ARM and as an Android APK, beside the libretro core.

## Building

```sh
git submodule update --init
cmake -S . -B build
cmake --build build
```

`-DARQ_GEN_APP=ON` builds the app too (`arq_gen-app`; it needs SDL2).
`arqulators/package/appimage/build.sh`, then `package.sh` beside it, make the AppImages in a Debian 11
container (Docker), with SDL2 built in; `arqulators/package/android/build.sh` makes the APK.

The `arqulators` submodule is Arqulators, the code the Arqulation emulators share: here the disc reader (CHDs,
cue sheets with their audio files, ISOs and others), the recompilers' code generators, the YM2413 (`snd/opll`), the libretro core's pieces (options, soft patches, the composite
filter) and `retrorun`, which runs any libretro core headless.

## Checking against ares

`tools/ref/build.sh` builds the references from ares at the commit the port was made from:
`aresrun` (whole games), and `z80ref`, `m68kref` and `opnref` (the Z80, the 68000 and the YM2612 alone).

- `tools/gate.sh list [frames]` runs each game of a list in `aresrun` and `genrun` and compares
  every frame's picture and every sound chip's samples, but for the YM2413's: that chip is Arqulators'
  (`snd/opll`), which goes by Yamaha's manual and measurements of the chip where ares differs.
- `z80fuzz seed count`, `m68kfuzz seed count` and `opnfuzz seed count` print what the reference of
  the same name prints for the same arguments: the processors on random code and interrupts, the
  YM2612 on random register writes.
- `statefuzz SYSTEM DIR craft NAME` saves a state, spoils it as NAME says (rows of the picture past
  it, cartridge masks, chip fields out of range...) and loads it: built with the sanitizers, it checks
  that a crafted state is refused or put right. `round` checks that a state saved, loaded and saved
  again is the same.
- `colecotest` drives the ColecoVision's boards that keep a save as a game would.
- When a game differs, `PCLOG=file` makes both runners write how many instructions the Mega Drive's
  68000 ran in each frame with a hash of where they were, and `PCTRACE=file PCFRAME=n` every
  instruction of frame n, to find the first one that differs.

## Licence

GPL-2.0-or-later (`LICENSE`). The cores are ported from ares, which is under the ISC licence
(`LICENSES/ISC-ares.txt`). libchdr, in Arqulators' `deps/libchdr`, is BSD-3-Clause
(`LICENSES/BSD-3-Clause-libchdr.txt`). The YM2413, in Arqulators' `snd/opll`, is made from emu2413
(MIT, `LICENSES/MIT-emu2413.txt`) and ares's. The decryption of System E's encrypted CPUs (`src/ms/segacrypt.c`) is
ported from MAME and is BSD-3-Clause (`LICENSES/BSD-3-Clause-MAME.txt`), and so are the parts of the System C2 board
(`src/md/c2.c`) and its speech chip (`src/upd7759.c`) that follow MAME's. The Adam's
6801s (`src/cpu6801.c`) and its wiring and formats (`src/sg/adam.c`) follow MAME's too, under the same licence.
