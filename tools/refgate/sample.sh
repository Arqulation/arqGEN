#!/bin/bash
# sample.sh roms > sample.txt: the gate's sample of a ROM collection laid out as ES-DE has it (genesis,
# mastersystem, gamegear, sg-1000, sega32x, segacd): every 12th Mega Drive and Master System game, every 10th
# Game Gear game, every 6th SG-1000, every 3rd 32X and Mega CD, leaving out betas, prototypes, hacks and the
# like, and the games the testers' reports name.
R=$1
all=$(for s in "md genesis" "ms mastersystem" "gg gamegear" "sg sg-1000" "32x sega32x"; do set -- $s; find "$R/$2" -type f -iname '*.zip' | sort | sed "s|^|$1 |"; done; find "$R/segacd" -type f -iname '*.chd' | sort | sed 's|^|mcd |')
pick() { echo "$all" | grep "^$1 " | grep -v -iE "\((beta|proto|sample|demo|pirate|unl)|/(Hacks|Private|Translations|Aftermarket|MSU-MD|MD\+|Enhanced Colors|Mode 1 CD)/|\[" | awk -v n=$2 'NR%n==1'; }
{ pick md 12; pick ms 12; pick gg 10; pick sg 6; pick 32x 3; pick mcd 3
  echo "$all" | grep -E "Vectorman \(USA, Europe\)\.zip|Hedgehog 2 \(World\) \(Rev A\)\.zip|Triple Trouble \(USA, Europe, Brazil\) \(En\)\.zip|Chaotix \(Japan, USA\) \(En\)\.zip"; } | sort -u
