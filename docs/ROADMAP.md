# Roadmap

Each step ends with its part matching ares in `tools/gate.sh` or a test of its own.

1. **Master System and Game Gear.** Z80, VDP, PSG, FM unit, the cartridge boards, mia's table of
   games, the BIOS, the paddle, Sports Pad, Light Phaser, Mega Drive pads and mouse, save RAM and
   save states; beyond ares, the Light Phaser seeing the screen, the Master Tap, the 3-D glasses,
   the Graphic Board and the Game Gear's Gear-to-Gear cable (two consoles in one core). Done, and
   System E, the arcade board with two VDPs (its wheel, dial and pads, and its encrypted CPUs).
2. **Mega Drive.** 68000, the VDP (ares's accurate one first, as the reference for a faster one),
   YM2612, PSG, the Z80 side, cartridge boards and their save memory, controllers, the mouse, the
   TMSS, save states; beyond ares, the Team Player and 4-Way Play, the Menacer and Justifier, the
   XE-1AP, the Activator, the Action Replay and lock-on cartridges, the Pico's pen and pages, and a
   choice of FM chip (the first consoles' YM2612 with its DAC's crossover distortion, or the later
   YM3438), the Keyboard Pico, and the System C and C2 arcade boards. Done; left: the Game Genie cart (no ROM here to test it with).
   **SG-1000** (ares's own small core, with the TMS9918), the SC-3000's keyboard and tape (played and
   recorded), the SF-7000 with its disk drive, the Othello Multivision and the Terebi Oekaki tablet are
   done too; left: the arcade board.
   **ColecoVision**, with its Super Action controllers, wheel and roller, and Coleco's **Adam**: its
   keyboard, data packs and disks (160 and 320 KiB), each part's processor running its own ROM. Done;
   left: the Adam's second disk drive, 1.44 MB disks, its own cartridges and what it prints.
3. **Mega CD.** The second 68000, the CD drive and its controller, the graphics ASIC, PCM, CD
   audio. Discs as cue sheets (BIN, ISO, WAV, Ogg Vorbis, FLAC or MP3 tracks), CHD and m3u lists,
   changed from the frontend's menu; backup RAM per game or per BIOS, and the RAM cartridge, and
   CD+G from a disc's subchannel (a .ccd's .sub, a CHD's or MDS's own) or a .cdg beside it. Done.
4. **32X.** The two SH-2s, its frame buffer and PWM sound. Done; left: 32X games on CD.
5. **Product.** The libretro core is done: save states, cheats (Game Genie, Action Replay and
   address:value codes), soft patches, memory maps for achievements, disc changes, every device in
   the ports, the SC-3000's keyboard and tape deck, the Pico's keyboard, and options for model, region, BIOS, TMSS, borders, the left
   bar, aspect ratio, the Game Gear's wider screen, LCD ghosting, NTSC filters, interlace, chip and
   per-channel volumes, a low-pass filter and EQ, mono, VGM logging, the light-gun crosshair, the
   mouse's and paddle's feel, the CPU's clock (25% to 400%), frameskip (Auto or fixed), touch for the
   drawing tablets, and, in Balanced and Fast, beyond the console: every sprite on a line, per-tile
   vertical scroll, and each layer hidden or shown. Left: the Arqulators app.
6. **Speed.** Line and span renderers checked against the pixel ones, the sound chips batched,
   recompilers for the SH-2s, and Balanced and Fast modes as in the other Arqulators cores.
   Started on Exact: the VDPs are left behind the CPU while nothing could see them, a column's
   pixels are mixed in one pass, the Mega Drive VDP's quiet slots go by with only their clocks, the
   68000 reads its RAM and a plain cartridge's ROM straight, and the Master System's VDP draws a
   stretch of a line at a time (each tile row read once), a tile at a time, and on a Game Gear only
   its own screen; its PSG catches up only when written and as the frame ends, and its CPU reads
   plain memory through a table of pages. Balanced (the Mode
   option) is started on the Mega Drive: the YM2612, the PSG and the VDP are brought up to the 68000
   only when it reaches them or the VDP's next line event comes; `genrun` with `LOCK=1` compares it
   with Exact frame by frame, and so far its output is Exact's. The SH-2s are Arqulators' (cpu/sh2,
   shared with arqSAT): its recompiler, and its wait-loop skipping, in every mode.
