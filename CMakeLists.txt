cmake_minimum_required(VERSION 3.13)
project(arq_gen C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()
add_compile_options(-Wall -Wextra)
# No fused multiply-adds: ARM compilers fuse a * b + c by default and x86-64 ones don't, which
# rounds the sound's filters differently, so the same game would sound a bit different on each.
add_compile_options(-ffp-contract=off)
if(APPLE)
	# As on other systems: Apple's compiler makes a global without an initialiser "common"
	add_compile_options(-fno-common)
endif()
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
# Everything is linked into the core, which exports only libretro's entry points: with the rest hidden,
# the compiler reaches globals and calls functions directly instead of through the GOT and the PLT
# (Exact, which reads the CPUs' state all the time, runs a few percent faster).
set(CMAKE_C_VISIBILITY_PRESET hidden)

# Arqulators, from the arqulators submodule (git submodule update --init): the disc reader, the
# recompilers' code generators, the CRC-32, the libretro core's pieces (options, soft patches, files, the
# composite filter) and retrorun, which runs any libretro core headless, for checking the core.
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/CMakeLists.txt)
	message(FATAL_ERROR "arqGEN builds with the arqulators submodule: git submodule update --init")
endif()
set(ARQULATORS_TOOLS ON)
add_subdirectory(arqulators)

# The emulator: the chips the consoles share, then each console.
add_library(arq_gen STATIC src/memory.c src/sound.c src/sn76489.c src/m24c.c src/ym2612.c src/ms/ms.c src/ms/vdp.c src/ms/cart.c src/ms/systeme.c src/ms/segacrypt.c src/md/md.c src/md/vdp.c src/md/vdpthread.c src/md/hd.c src/md/apu.c src/md/apufast.c src/md/svp.c src/md/megasd.c src/md/mcd.c src/md/mcdcpu.c src/md/m32x.c src/md/pico.c src/md/c2.c src/upd7759.c src/compactdisc.c src/sg/sg.c src/sg/coleco.c src/sg/adam.c src/cpu6801.c src/sg/sf7000.c src/sg/vdp.c)
target_include_directories(arq_gen PUBLIC src)
# The recompilers' code generators, the 68000 (cpu/m68k: the Mega Drive's and the Mega CD's), the YM2413
# (snd/opll: the Master System's FM unit), and the disc reader (CHDs, cue sheets with their audio files,
# ISOs...).
target_link_libraries(arq_gen PUBLIC arqulators-zip arqulators-emit arqulators-common arqulators-m68k arqulators-opll arqulators-disc m)
# The 32X's SH-2s (cpu/sh2, set up by src/sh2config.h), built into arq_gen alone.
target_link_libraries(arq_gen PRIVATE arqulators-sh2)
target_include_directories(arq_gen PRIVATE arqulators/cpu/sh2)
set_source_files_properties(arqulators/deps/libco/libco.c PROPERTIES COMPILE_OPTIONS -Wno-parentheses)
target_link_libraries(arq_gen PUBLIC m)
find_package(Threads REQUIRED)
target_link_libraries(arq_gen PUBLIC Threads::Threads)

# genrun, the headless runner the checks against ares use.
add_executable(genrun tools/genrun.c)
target_link_libraries(genrun arq_gen)
# Save states checked as they load: crafted ones refused or put right (run under the sanitizers).
add_executable(statefuzz tests/statefuzz.c)
target_link_libraries(statefuzz arq_gen)
# The main 68000's reads of the CD decoder's data.
add_executable(cdchosttest tests/cdchosttest.c)
target_link_libraries(cdchosttest arq_gen)
add_executable(colecotest tests/colecotest.c)
target_link_libraries(colecotest arq_gen)

add_executable(cddtest tests/cddtest.c)
target_link_libraries(cddtest arq_gen)

# Each chip alone on random input, to compare with ares's own (tools/ref). The 68000 and its test are
# Arqulators', and the YM2413 and its tests are in Arqulators alone.
add_executable(z80fuzz tests/z80fuzz.c)
# A stopped Mega CD drive.
add_executable(cddstoptest tests/cddstoptest.c)
target_link_libraries(cddstoptest arq_gen)
add_executable(m68kfuzz arqulators/tests/m68kfuzz.c)
target_link_libraries(m68kfuzz arqulators-m68k)
add_executable(opnfuzz tests/opnfuzz.c src/ym2612.c src/sound.c)
target_link_libraries(opnfuzz m)

# The libretro core, with Arqulators' libretro pieces (libretro.h, core options, soft patches, files, the
# composite filter)
add_library(arq_gen_libretro SHARED libretro/libretro.c)
target_include_directories(arq_gen_libretro PRIVATE src)
target_link_libraries(arq_gen_libretro arq_gen arqulators-libretro ZLIB::ZLIB m)
set_target_properties(arq_gen_libretro PROPERTIES PREFIX "" C_VISIBILITY_PRESET hidden)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	target_link_options(arq_gen_libretro PRIVATE -Wl,--version-script=${ARQULATORS_LINK_SCRIPT} -Wl,--no-undefined)
elseif(APPLE)
	# Apple's linker has no version script; it exports by name and refuses undefined names by itself
	target_link_options(arq_gen_libretro PRIVATE -Wl,-exported_symbol,_retro_*)
endif()

# The Mega CD drive's status interrupt.
add_executable(cddclocktest tests/cddclocktest.c)
target_link_libraries(cddclocktest arq_gen)

# arq_gen, the standalone app: Arqulators' (arqulators/app) with the core linked in, named by app.cmake
option(ARQ_GEN_APP "Build arq_gen, the standalone SDL2 app" OFF)
if(ARQ_GEN_APP)
	arqulators_app(arq_gen-app DESCRIPTOR ${CMAKE_CURRENT_SOURCE_DIR}/app.cmake
		SOURCES libretro/libretro.c app/hooks.c arqulators/app/hooks/cdreader.c INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/libretro ${CMAKE_CURRENT_SOURCE_DIR}/src
		LIBS arq_gen arqulators-libretro ZLIB::ZLIB m)
	# A game's hash for its achievements, from every kind of file.
	add_executable(dischashtest EXCLUDE_FROM_ALL tests/dischashtest.c libretro/libretro.c app/hooks.c arqulators/app/hooks/cdreader.c)
	target_include_directories(dischashtest PRIVATE $<TARGET_PROPERTY:arq_gen-app,INCLUDE_DIRECTORIES>)
	target_link_libraries(dischashtest arq_gen arqulators-libretro arqulators-rcheevos ZLIB::ZLIB m)
endif()
