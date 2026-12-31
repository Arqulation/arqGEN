# What the standalone app (Arqulators' app/) is for this core: its names, Android package, look and the
# games it opens. CMake writes them into app-info.h for the C code.
set(APP_ID arq_gen)
set(APP_NAME arqGEN)
set(APP_WORDMARK ARQGEN)
set(APP_ACCENT Cyan)
set(APP_JAVA_PACKAGE org.arq_gen.app)
set(APP_JAVA_CLASS Arq_gen)
# Its version, and how it's built: the CMake option that turns it on, and its target.
set(APP_VERSION 1.3)
set(APP_BUILD_OPTION ARQ_GEN_APP)
set(APP_BUILD_TARGET arq_gen-app)
# For the desktop: what it is, and the files it opens.
set(APP_COMMENT "Sega Mega Drive, Mega CD, 32X, Master System, Game Gear, SG-1000, ColecoVision and Adam emulator")
set(APP_MIME application/x-genesis-rom application/x-sms-rom application/x-gamegear-rom application/x-cue application/x-chd application/zip)
# The console's screen: the window is a multiple of it before a game says its own.
set(APP_WINDOW 320 224)
# The game list's files (archives too), and what's looked for inside an archive.
set(APP_EXTENSIONS md gen bin smd 32x cue chd ccd iso mds ecm m3u sms gg sg sc sf7 omv col ddp dsk zip 7z)
set(APP_ARCHIVED md gen bin smd 32x sms gg sg sc sf7 omv col ddp dsk cue chd ccd iso mds ecm m3u)
# The systems: each one's key (its folder setting is <key>_folder), name, and the folder names it's
# found by in the Games folder (its key and these, any case): ROCKNIX's (genesis, megadrive, its
# -japan and hack folders, segacd, megacd, sega32x, mastersystem, gamegear, sg-1000), ES-DE's (the jp
# and na folders, mark3), Batocera's (sg1000) and the short names of Onion and GarlicOS. The arcade boards'
# (System E, C and C2) are only names of their own: a folder for all arcade games would list what won't run.
set(APP_SYSTEMS megadrive segacd sega32x mastersystem gamegear sg1000 colecovision adam segaarcade)
set(APP_SYSTEM_megadrive "Mega Drive" genesis megadrive-japan megadrivejp megadriveh genh md gen "mega drive" "sega genesis" "sega mega drive")
set(APP_SYSTEM_segacd "Mega CD" megacd megacdjp "sega cd" "mega cd" "sega mega cd" "mega-cd")
set(APP_SYSTEM_sega32x "32X" 32x sega32xjp sega32xna "sega 32x")
set(APP_SYSTEM_mastersystem "Master System" sms ms mark3 markiii "master system" "sega master system")
set(APP_SYSTEM_gamegear "Game Gear" gg ggh "game gear" "sega game gear")
set(APP_SYSTEM_sg1000 "SG-1000" sg-1000 sc3000 sc-3000 sf7000 sf-7000 "sega sg-1000")
set(APP_SYSTEM_colecovision "ColecoVision" coleco)
set(APP_SYSTEM_adam "Coleco Adam" colecoadam coleco-adam)
set(APP_SYSTEM_segaarcade "Sega Arcade" segac segac2 "system c" "system c2" systemc2 segae "system e" systeme)
# The keyboard's default keys, as SDL names them (NONE for none), in libretro's order: B, Y, Select,
# Start, Up, Down, Left, Right, A, X, L, R, L2, R2, L3, R3. APP_BUTTON_NAMES names them in the menus
# (a Mega Drive pad's; a Master System's 1 and 2 are B and C), and APP_BUTTON_ORDER lists them by
# libretro's numbers. A, S and D are A, B and C, as on the pad; Q, W and E X, Y and Z.
set(APP_KEYS S A BACKSPACE RETURN UP DOWN LEFT RIGHT D W Q E 1 2 3 4)
set(APP_BUTTON_NAMES B A Mode Start "D-Pad Up" "D-Pad Down" "D-Pad Left" "D-Pad Right" C Y X Z L2 R2 L3 R3)
# A, B, C, X, Y, Z, Mode, Start, the D-pad, then L2 (a Master System's Pause), R2, L3 and R3.
set(APP_BUTTON_ORDER 1 0 8 10 9 11 2 3 4 5 6 7 12 13 14 15)
# Help texts that name the console's buttons and what the app draws over its picture.
set(APP_HELP_SWAP "Off: the bottom face buttons are A, B and C left to right. On: the bottom and right buttons swap, and X and Y.")
