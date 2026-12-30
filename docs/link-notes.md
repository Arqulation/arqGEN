# Link cable notes

How arqGBA links consoles, and what arqGEN takes from it for the Game Gear's Gear-to-Gear cable.

## arqGBA

arqGBA (libretro/link.c, libretro/gb-arq_gb.c, libretro/libretro.c, libretro/saves.c) has two ways
to link consoles, chosen by its Link Mode option (applies on restart):

- **Together**: every player's console runs in the one core, on one device. Two to four Game Boys
  or Game Boy Advances, side by side, one above the other, in a grid, or one alone.
- **Separate**: each device runs its own console, and only what goes over the emulated cable
  crosses the network, carried by RetroArch's netpacket interface (link.c). A transfer waits for
  the other end's data, so it plays well on a local network and slowly over a long one.

### Running the consoles together (Game Boy)

- All of a console's state is in one struct (`struct Console consoles[4]`), and a pointer `s`
  says which console runs now. Each console is switched to in turn; nothing is copied.
- `libretroGbRunPlayers` runs the consoles in turns, the one furthest behind first, each up to
  the next meeting point. The meeting point is the earliest of:
  - the frame's end;
  - the end of a transfer a console is clocking;
  - now plus the shortest transfer any console could start. A transfer that starts later can't
    end before then, so no console runs past a byte meant for it.
- At the meeting point, the console that clocked the transfer and the other one swap bytes
  (`exchange`), and both stop their serial clocks.
- The consoles aren't in step. Player 2 starts half a frame behind player 1, and players 3 and 4
  a quarter and three quarters (`behind[]`). Each console carries what it ran past the frame's
  end (`ahead`) into the next frame.
- Separate's exact timing (`runExactlyParts`) runs a frame in parts. Each part ends at the
  console's own transfer end or where the leading console has got to. A long wait ends the frame
  early and the frame goes on next time.

### Pictures, sound and controls

- `showConsoles` puts the pictures side by side, one above the other, in a 2x2 grid, or shows
  one alone (Screen Layout). With one alone, that console's sound is heard; otherwise all the
  consoles' sound is mixed, each sample the players' average.
- Each player's pad is the frontend's port of the same number. R2 picks the next layout; L2
  fast-forwards or picks the previous layout (L2 Link Action). Show Player Numbers marks each
  screen.
- Video options that can't draw two screens (threaded video, batched drawing) are turned off
  while linked.

### Games and saves

- Player 2's game: the same game (default), a game beside player 1's in its folder (an option
  listing them), the frontend's subsystem ("Two Game Boys (Link Cable)", with each game's save
  as `srm` and `rtc`), or a pair file naming two to four games.
- The frontend keeps player 1's save. The core keeps the others: a player's own save of a
  different game is where the frontend would keep that game's save, and a player's save of the
  same game is in `arqGBA/Player N`. They are read when the link starts and written as the game
  closes and when they change.
- States hold every console, each with its `ahead`, and the link's own state (the Four Player
  Adapter's).

### Options

Link Mode, Number of Players, Player 2's Game, Screen Layout, L2 Link Action, Screen Layout
Control (netplay), Switch Controller Combo, Show Player Numbers. The link options are shown only
while Link Mode is on.

## The Game Gear's cable

From SMS Power's Gear to Gear Cable page and a developer's 1993 programming guide hosted there:

- The EXT port has seven lines, PC0-PC6. Port $01 holds what is written and reads the lines; port
  $02 sets each line's direction (1 = input) in bits 0-6, and bit 7 is an NMI enable.
- The cable crosses the lines: PC0-PC1 go to the other end's PC2-PC3 and back, PC4 (TX) goes to
  PC5 (RX) and back, and PC6 goes straight across. Written bit 0 reads as bit 2 at the other end,
  1 as 3, 2 as 0, 3 as 1, 4 as 5, 5 as 4 and 6 as 6.
- Serial mode is a UART on PC4 and PC5: 8 data bits, least significant first, one stop bit, no
  parity. That makes 10 bits a byte at 4800, 2400, 1200 or 300 bit/s (port $05 bits 6-7).
- Port $03 sends a byte and port $04 holds the byte received. Port $05's bits:
  - bit 0: the byte to send is still going;
  - bit 1: a byte has come in. Reading port $04 takes it;
  - bit 2: the other console is off, or there was an error;
  - bit 3: an NMI when a byte comes in;
  - bits 4-5: TX and RX on PC4 and PC5 in place of the parallel lines.
- With the cable in and the other console off, a console with bit 3 set gets NMI after NMI.
  Games write 0 to $05 for one-player play.
- Neither mode works in a Master System game on a Game Gear.
- A forum report: some games stop working when the two consoles run in exact lockstep. They
  expect each other to be at different points in their send and receive loops.

## arqGEN's link

- **Consoles:** `ms` becomes the console running now (`*msNow`), one of two `struct Ms`, as
  arqGBA's `s`. Everything outside the run loop sees player 1's.
- **Timing:** player 1's frame decides when `retro_run` ends. Player 2 follows it in slices of one
  bit time at 4800 bit/s, which is a tenth of a byte's time, the shortest a byte takes to cross.
  A byte is due at the other end when its last bit is sent. The other console is never more than
  a slice away, so the byte always lands in its future, exactly on time.
- **Offset:** player 2 starts half a frame ahead, so the two aren't in lockstep (arqGBA's
  `behind`).
- **Parallel lines:** read at once, and up to a slice stale. Contrary to the old notes, software
  that links uses them as well as serial: the games checked set some lines as outputs and watch the
  other console's on the crossed inputs to find each other, then send bytes in serial mode with an
  NMI for each one received.
- **Not done:** port $02's bit 7, an NMI enable whose use isn't known; nothing checked needs it.
- **Screens and sound:** player 2's screen goes beside or below player 1's, or one is shown
  alone. Both consoles' sound is mixed, or the one shown alone is heard.
- **Controls:** player 2 plays with the frontend's second pad.
- **Saves:** player 2's save is kept by the core in the save folder's `arqGEN/Player 2`, written
  when it changes (looked at every 10 seconds) and as the game closes. States hold both consoles.
- **Games:** player 2's game is player 1's (the Gear-to-Gear Cable option), or a game of its own
  through the frontend's subsystem, Two Game Gears (Gear-to-Gear Cable).
- **Checked:** with the cable off, the frames and RAM are the same as before. A linked racing game
  and a linked puzzle game get to their two-player modes and play, each console seeing the other's
  moves. States saved and loaded every frame, mid-race with bytes on the cable, give the same frames.
- **Cost:** `ms` read through a pointer made a Game Gear alone about 10% slower on x86 (2300 to 2080
  frames a second), and linked the two ran at about 990. The drawing, PSG and memory reads made faster
  since have a Game Gear alone at about 3800 to 4200 and the two linked at about 1950; on a Raspberry
  Pi 5, 1180 to 2030-2170 alone and 580 to 1020 linked.

## Separate

- **Exact** is Arqulators' even intervals (its docs/LINK.md), half a frame each: both consoles run one,
  swap what they sent in it, and go back to run it again until each has run it with just what the other
  sent, at the tick it arrives. Going back takes the console's own struct, its save RAM, what's on the
  cable, and the sound made since. One console following just behind the other, as arqGBA's, wasn't
  enough: a linked racing game asks and expects an answer within the frame, and lost the other console
  over and over.
- **Standard** lets each console run on, so an answer comes a frame or more late. That racing game doesn't
  get to its race with it.
- **Checked:** the racing game through RetroArch's netplay, joining, leaving and joining again.
