/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// aresrun system game frames: ares with no frontend, saying what came out in the same form as
// tools/genrun.c, for the two to be compared. system: ms or gg.
// env: FRAMELOG (a line per frame: its number and the picture's hash), AUDIOOUT (prefix: each sound
// chip's samples as 16-bit, in <prefix>.<chip>), INPUT=1 (buttons pressed on a schedule), RAWOUT and
// RAWFRAME (one frame's canvas), REGION (NTSC-U, NTSC-J or PAL instead of the game's first choice), PAD (6:
// six-button pads; mouse: a Mega Mouse in the first port; on a Master System paddle, sportspad, phaser,
// mdpad, md6 or mouse there), BIOSROM (a Master System's or Game Gear's BIOS),
// TAPE and TYPE=load (an SC-3000 tape, and LOAD typed), TMSS=1 (a Mega Drive with the TMSS, TMSSROM its ROM),
// NOHASH=1 (no hashes made, for timing)
#include <ares/ares.hpp>
#include <mia/mia.hpp>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <thread>

namespace ares::MasterSystem {
auto load(Node::System&, string) -> bool;
}
namespace ares::SG1000 {
auto load(Node::System&, string) -> bool;
}
namespace ares::ColecoVision {
auto load(Node::System&, string) -> bool;
}
namespace ares::MegaDrive {
auto load(Node::System&, string) -> bool;
auto option(string name, string value) -> bool;
}

// The frame the controls are those of: moved on at the CPU's next instruction after a frame ends
// (tools/ref/build.sh puts the call in ares's CPU), where arqGEN's frames end.
uint64_t aresrunInputFrame = 0, aresrunFrames = 0;
extern "C" void aresrunInstruction() { aresrunInputFrame = aresrunFrames; }

// PCLOG=file: for each frame, how many instructions the main CPU ran in it and a hash of where they were;
// PCTRACE=file PCFRAME=n: every one of frame n's. (build.sh puts the call in the Mega Drive's CPU.)
static FILE* pcLog = nullptr;
static FILE* pcTrace = nullptr;
static uint64_t pcFrame = 0, pcCount = 0, pcHash = 14695981039346656037ull, pcTraceFrame = ~0ull;
extern "C" void aresrunPC(unsigned pc, unsigned extra) {
  if(pcFrame != aresrunFrames) {
    if(pcLog) std::fprintf(pcLog, "%llu %llu %016llx\n", (unsigned long long)pcFrame + 1, (unsigned long long)pcCount, (unsigned long long)pcHash);
    pcFrame = aresrunFrames, pcCount = 0, pcHash = 14695981039346656037ull;
  }
  pcCount++;
  pcHash = (pcHash ^ pc) * 1099511628211ull;
  pcHash = (pcHash ^ extra) * 1099511628211ull;
  if(pcTrace && pcFrame + 1 == pcTraceFrame) std::fprintf(pcTrace, "%06x %08x\n", pc, extra);
}

//SUBLOG and SUBTRACE: the same for the Mega CD's own processor. Its frames are told apart by the main
//one's (a frame's last few may be counted with the next).
static FILE* subLog = nullptr;
static FILE* subTrace = nullptr;
static uint64_t subFrame = 0, subCount = 0, subHash = 14695981039346656037ull;
extern "C" void aresrunSub(unsigned pc, unsigned extra) {
  if(subFrame != aresrunInputFrame) {
    if(subLog) std::fprintf(subLog, "%llu %llu %016llx\n", (unsigned long long)subFrame + 1, (unsigned long long)subCount, (unsigned long long)subHash);
    subFrame = aresrunInputFrame, subCount = 0, subHash = 14695981039346656037ull;
  }
  subCount++;
  subHash = (subHash ^ pc) * 1099511628211ull;
  subHash = (subHash ^ extra) * 1099511628211ull;
  if(subTrace && subFrame + 1 == pcTraceFrame) std::fprintf(subTrace, "%06x %08x\n", pc, extra);
}

//SHLOG and SHTRACE: the same for the 32X's two SH-2s together (build.sh puts the call in their main()).
static FILE* shLog = nullptr;
static FILE* shTrace = nullptr;
static uint64_t shFrame = 0, shCount = 0, shHash = 14695981039346656037ull;
extern "C" void aresrunSh2(unsigned slave, unsigned pc, unsigned extra) {
  if(shFrame != aresrunInputFrame) {
    if(shLog) std::fprintf(shLog, "%llu %llu %016llx\n", (unsigned long long)shFrame + 1, (unsigned long long)shCount, (unsigned long long)shHash);
    shFrame = aresrunInputFrame, shCount = 0, shHash = 14695981039346656037ull;
  }
  shCount++;
  shHash = (shHash ^ pc ^ slave << 31) * 1099511628211ull;
  shHash = (shHash ^ extra) * 1099511628211ull;
  if(shTrace && shFrame + 1 == pcTraceFrame) std::fprintf(shTrace, "%c %08x %08x\n", slave ? 's' : 'm', pc, extra);
}

//the 32X's sound as its chip makes it: ares's stream changes rate with the game, so it can't be read raw
static FILE* pwmOut = nullptr;
static uint64_t pwmSamples = 0;
extern "C" void aresrunPwm(double left, double right) {
  pwmSamples++;
  if(!pwmOut) return;
  for(double value : {left, right}) {
    int16_t sample = (int16_t)std::lrint(std::fmax(-32768.0, std::fmin(32767.0, value * 32768.0)));
    std::fwrite(&sample, sizeof(sample), 1, pwmOut);
  }
}

static bool noHash = std::getenv("NOHASH");

static uint64_t fnv(uint64_t hash, const void* data, size_t size) {
  if(noHash) return hash;
  auto bytes = static_cast<const unsigned char*>(data);
  while(size--) { hash ^= *bytes++; hash *= 1099511628211ull; }
  return hash;
}

struct Runner : ares::Platform {
  std::shared_ptr<mia::Pak> game;
  std::shared_ptr<mia::Pak> firmware;  //a Mega CD's BIOS and backup RAM
  std::shared_ptr<mia::Pak> compactDisc;  //the disc, when the game is a cartridge that uses the CD unit (DISC=path)
  std::shared_ptr<mia::Pak> tape;  //the SC-3000's tape (TAPE=path)
  bool disc = false;
  std::shared_ptr<vfs::directory> system = std::make_shared<vfs::directory>();
  FILE* frameLog = nullptr;
  std::map<std::string, FILE*> audioOut;
  std::map<std::string, uint64_t> samples;
  uint64_t audioHash = 14695981039346656037ull, lastHash = 0;
  std::atomic<uint64_t> shown = 0;
  bool pressing = false;
  bool coleco = false;
  unsigned width = 284, rows = 243;

  auto pak(ares::Node::Object node) -> std::shared_ptr<vfs::directory> override {
    if(node->name() == "Master System" || node->name() == "Game Gear" || node->name() == "Mega Drive" || node->name() == "SG-1000" || node->name() == "ColecoVision") return system;
    if(node->name() == "Mega CD Disc") return compactDisc ? compactDisc->pak : game->pak;
    if(node->name() == "SC-3000 Tape") return tape ? tape->pak : std::shared_ptr<vfs::directory>{};
    if(node->name().endsWith("Cartridge")) return disc && !compactDisc ? std::shared_ptr<vfs::directory>{} : game->pak;
    return {};
  }

  auto event(ares::Event event) -> void override {
  }

  //called once for every frame in order, before the screen clears the canvas it was drawn on
  auto video(ares::Node::Video::Screen screen, const u32*, u32, u32, u32) -> void override {
    auto pixels = screen->pixels(1);
    lastHash = fnv(14695981039346656037ull, pixels.data(), width * rows * sizeof(u32));
    uint64_t frame = shown + 1;
    if(frameLog) std::fprintf(frameLog, "%llu %016llx\n", (unsigned long long)frame, (unsigned long long)lastHash);
    if(auto path = std::getenv("RAWOUT"); path && frame == std::strtoull(std::getenv("RAWFRAME"), nullptr, 10)) {
      if(FILE* out = std::fopen(path, "wb")) { std::fwrite(pixels.data(), sizeof(u32), width * rows, out); std::fclose(out); }
    }
    shown = frame;
  }

  auto audio(ares::Node::Audio::Stream stream) -> void override {
    double data[8];
    std::string name = stream->name().data();
    while(stream->pending()) {
      u32 channels = stream->read(data);
      if(name == "PWM") continue;
      for(u32 c = 0; c < channels; c++) {
        int16_t sample = (int16_t)std::lrint(std::fmax(-32768.0, std::fmin(32767.0, data[c] * 32768.0)));
        audioHash = fnv(audioHash, &sample, sizeof(sample));
        if(auto it = audioOut.find(name); it != audioOut.end()) std::fwrite(&sample, sizeof(sample), 1, it->second);
      }
      samples[name]++;
    }
  }

  //Start (Pause on a Master System), 1 (A on a Mega Drive), Right, 2 (B and C) and Down in turn, every four seconds
  auto held(const string& name) -> bool {
    if(!pressing) return false;
    unsigned phase = aresrunInputFrame % 240;
    if(coleco) {  //the same for a ColecoVision's two buttons, and its keypad: 1, then the other digits in turn
      uint64_t frame = aresrunInputFrame;
      if(name == "L") return phase >= 120 && phase < 126;
      if(name == "R") return phase >= 180 && phase < 186;
      if(name.size() == 1) {
        if(frame >= 780 && phase >= 60 && phase < 70) return name == "1";
        return frame >= 1200 && phase >= 90 && phase < 96 && name[0] == char('0' + frame / 240 % 10);
      }
    }
    if(phase >=  60 && phase <  66) return name == "Start" || name == "Pause";
    if(phase >= 100 && phase < 106) return name == "X" || name == "Z";
    if(phase >= 225 && phase < 231) return name == "Y" || name == "Mode";
    if(phase >= 120 && phase < 126) return name == "1" || name == "A" || name == "Button" || name == "Trigger";
    if(phase >= 150 && phase < 170) return name == "Right";
    if(phase >= 180 && phase < 186) return name == "2" || name == "B" || name == "C";
    if(phase >= 200 && phase < 220) return name == "Down";
    return false;
  }

  //the mouse (PAD=mouse): Start, then a press of each button, moving right, down, left and up in turn
  auto mouse(ares::Node::Input::Input node) -> void {
    unsigned phase = aresrunInputFrame % 240;
    if(auto axis = node->cast<ares::Node::Input::Axis>()) {
      s16 value = 0;
      if(!pressing) value = 0;
      else if(node->name() == "X") value = phase >= 130 && phase < 160 ? 6 : phase >= 190 && phase < 220 ? -6 : 0;
      else if(node->name() == "Y") value = phase >= 160 && phase < 190 ? 4 : phase >= 220 && phase < 240 ? -9 : 0;
      axis->setValue(value);
      return;
    }
    if(auto button = node->cast<ares::Node::Input::Button>()) {
      bool held = false;
      if(pressing) {
        if(node->name() == "Start") held = phase >= 60 && phase < 66;
        if(node->name() == "Left") held = phase >= 120 && phase < 126;
        if(node->name() == "Right") held = phase >= 180 && phase < 186;
        if(node->name() == "Middle") held = phase >= 100 && phase < 106;
      }
      button->setValue(held);
    }
  }

  //a Master System paddle turned from one end to the other and back; the Sports Pad moved as the mouse is
  auto axes(ares::Node::Input::Axis axis, const string& device) -> void {
    unsigned phase = aresrunInputFrame % 240;
    s32 value = 0;
    if(pressing && device == "Paddle") value = phase < 120 ? -32768 + (s32)phase * 546 : 32767 - (s32)(phase - 120) * 546;
    if(pressing && device == "Sports Pad" && axis->name() == "X") value = phase >= 130 && phase < 160 ? 6 : phase >= 190 && phase < 220 ? -6 : 0;
    if(pressing && device == "Sports Pad" && axis->name() == "Y") value = phase >= 160 && phase < 190 ? 4 : phase >= 220 && phase < 240 ? -9 : 0;
    axis->setValue(value);
  }

  //the SC-3000's keyboard: a few keys typed in turn, each held four frames from its start, and one with Shift
  auto key(const string& name) -> bool {
    if(!pressing) return false;
    unsigned phase = aresrunInputFrame % 240;
    if(auto type = std::getenv("TYPE"); type && string{type} == "inp") {
      //TYPE=inp: PRINT INP(221) and Return, which shows port B, the tape's line in its top bit
      const char* keys[] = {"P", "R", "I", "N", "T", "SPC", "I", "N", "P", "8", "2", "2", "1", "9", "CR"};
      for(u32 n : range(15)) {
        bool shifted = n == 9 || n == 13;
        if(phase >= 20 + n * 12 && phase < (shifted ? 26 : 24) + n * 12 && (name == keys[n] || (shifted && name == "SHF"))) return true;
      }
      return false;
    }
    if(auto type = std::getenv("TYPE"); type && string{type} == "load") {
      //TYPE=load: LOAD and Return, for a tape
      const char* load[] = {"L", "O", "A", "D", "CR"};
      for(u32 n : range(5)) if(name == load[n] && phase >= 30 + n * 10 && phase < 34 + n * 10) return true;
      return false;
    }
    if(name == "SHF") return phase >= 190 && phase < 196;
    static const std::pair<unsigned, const char*> typed[] = {
      {30, "P"}, {40, "R"}, {50, "I"}, {60, "N"}, {70, "T"}, {80, "SPC"}, {90, "1"}, {100, "CR"},
      {130, "UA"}, {140, "DA"}, {160, "LA"}, {170, "RA"}, {192, "2"}, {210, "ED"}, {220, "FNC"}, {230, "CR"},
    };
    for(auto& [start, label] : typed) if(name == label && phase >= start && phase < start + 4) return true;
    return false;
  }

  auto input(ares::Node::Input::Input node) -> void override {
    auto peripheral = node->parent().lock();
    if(peripheral && peripheral->name() == "Keyboard") {
      if(auto button = node->cast<ares::Node::Input::Button>()) button->setValue(key(node->name()));
      return;
    }
    if(peripheral && peripheral->name() == "Mega Mouse") return mouse(node);
    if(auto axis = node->cast<ares::Node::Input::Axis>()) return axes(axis, peripheral ? peripheral->name() : string{});
    auto button = node->cast<ares::Node::Input::Button>();
    if(!button) return;
    //the console's own controls, and the first controller
    bool first = true;
    if(auto pad = node->parent().lock()) {
      if(auto port = pad->parent().lock()) first = port->name() != "Controller Port 2";
    }
    button->setValue(first && held(node->name()));
  }
};

#include <nall/main.hpp>
auto nall::main(Arguments arguments) -> void {
  std::vector<string> args;
  for(auto& argument : arguments) args.push_back(argument);
  if(args.size() != 3) { std::fprintf(stderr, "usage: aresrun ms|gg|md|mcd|32x|sg|col game frames\n"); std::exit(2); }
  bool gg = args[0] == "gg", md = args[0] == "md" || args[0] == "mcd" || args[0] == "32x", sc = args[0] == "sc", col = args[0] == "col", sg = args[0] == "sg" || sc || col, cd = args[0] == "mcd", m32 = args[0] == "32x";

  Runner runner;
  ares::platform = &runner;
  runner.game = mia::Medium::create(m32 ? "Mega 32X" : cd && !(std::getenv("DISC") && *std::getenv("DISC")) ? "Mega CD" : col ? "ColecoVision" : sc ? "SC-3000" : sg ? "SG-1000" : md ? "Mega Drive" : gg ? "Game Gear" : "Master System");
  if(!runner.game || runner.game->load(args[1]) != successful) { std::fprintf(stderr, "can't load the game\n"); std::exit(1); }

  //the first of NTSC-U, NTSC-J and PAL the game runs on, as ares's own frontend picks by default
  string regions = runner.game->pak->attribute("region");
  string region;
  for(auto prefer : {"NTSC-U", "NTSC-J", "PAL"}) {
    if(!region) for(auto& have : nall::split_and_strip(regions, ",")) if(have == prefer) region = prefer;
  }
  if(sg) region = "NTSC";  //ares's own default; its mia doesn't know SG-1000 games' regions
  if(auto forced = std::getenv("REGION")) region = forced;
  if(md || sg) std::printf("board=%s region=%s\n", runner.game->pak->attribute("board").data(), region.data());
  else std::printf("board=%s region=%s (of %s) ms=%s\n", runner.game->pak->attribute("board").data(), region.data(), regions.data(),
    runner.game->pak->attribute("ms").data());
  runner.rows = region == "PAL" ? 288 : 243;
  runner.coleco = col;
  if(md) runner.width = 1495, runner.rows = region == "PAL" ? 588 : 486;
  if(sg) runner.rows = 243;

  ares::Node::System root;
  if(cd) {
    //the BIOS for the region, from BIOSDIR (bios_CD_U.bin, bios_CD_J.bin, bios_CD_E.bin), with ares's formatted backup RAM
    runner.disc = true;
    if(auto path = std::getenv("DISC"); path && *path) {
      runner.compactDisc = mia::Medium::create("Mega CD");
      if(!runner.compactDisc || runner.compactDisc->load(path) != successful) { std::fprintf(stderr, "can't load the disc\n"); std::exit(1); }
    }
    runner.firmware = mia::System::create("Mega CD");
    string bios = {std::getenv("BIOSDIR") ? std::getenv("BIOSDIR") : ".", "/bios_CD_", region == "NTSC-J" ? "J" : region == "PAL" ? "E" : "U", ".bin"};
    if(!runner.firmware || runner.firmware->load(bios) != successful) { std::fprintf(stderr, "can't load %s\n", bios.data()); std::exit(1); }
    runner.system = runner.firmware->pak;
    if(!ares::MegaDrive::load(root, {"[Sega] Mega CD (", region, ")"})) std::exit(1);
  } else if(m32) {
    //mia's own copies of the 32X's ROMs (the same as 32X_G_BIOS.BIN, 32X_M_BIOS.BIN and 32X_S_BIOS.BIN)
    runner.firmware = mia::System::create("Mega 32X");
    if(!runner.firmware || runner.firmware->load("") != successful) { std::fprintf(stderr, "can't load the 32X\n"); std::exit(1); }
    runner.system = runner.firmware->pak;
    if(!ares::MegaDrive::load(root, {"[Sega] Mega 32X (", region, ")"})) std::exit(1);
  } else if(col) {
    //BIOS=file: the console's BIOS
    runner.firmware = mia::System::create("ColecoVision");
    if(!runner.firmware || runner.firmware->load(std::getenv("BIOS") ? std::getenv("BIOS") : "colecovision.rom") != successful) { std::fprintf(stderr, "can't load the BIOS\n"); std::exit(1); }
    runner.system = runner.firmware->pak;
    if(!ares::ColecoVision::load(root, {"[Coleco] ColecoVision (", region, ")"})) std::exit(1);
  } else if(sg) {
    if(!ares::SG1000::load(root, {sc ? "[Sega] SC-3000 (" : "[Sega] SG-1000 (", region, ")"})) std::exit(1);
  } else if(md) {
    //TMSS=1: a console with the TMSS, starting in the boot ROM from TMSSROM
    if(std::getenv("TMSS")) {
      ares::MegaDrive::option("TMSS", "true");
      if(auto path = std::getenv("TMSSROM")) runner.system->append("tmss.rom", file::read(path));
    }
    if(!ares::MegaDrive::load(root, {"[Sega] Mega Drive (", region, ")"})) std::exit(1);
  } else {
    //BIOSROM=file: the console's BIOS
    if(auto path = std::getenv("BIOSROM")) {
      runner.firmware = mia::System::create(gg ? "Game Gear" : "Master System");
      if(!runner.firmware || runner.firmware->load(path) != successful) { std::fprintf(stderr, "can't load %s\n", path); std::exit(1); }
      runner.system = runner.firmware->pak;
    }
    if(!ares::MasterSystem::load(root, {gg ? "[Sega] Game Gear (" : "[Sega] Master System (", region, ")"})) std::exit(1);
  }
  //TAPE=file: a .bit or .wav tape in the SC-3000's deck, playing from the start
  if(auto path = std::getenv("TAPE"); path && sc) {
    runner.tape = mia::Medium::create("SC-3000");
    if(!runner.tape || runner.tape->load(path) != successful) { std::fprintf(stderr, "can't read the tape\n"); std::exit(1); }
    auto tray = root->find<ares::Node::Port>("Tape Deck/Tray");
    if(!tray) { std::fprintf(stderr, "no tape deck\n"); std::exit(1); }
    auto deck = tray->allocate();
    tray->connect();
    if(auto tape = deck ? deck->cast<ares::Node::Tape>() : ares::Node::Tape{}) tape->play();
  }
  auto slot = root->find<ares::Node::Port>("Cartridge Slot");
  auto cartridge = slot->allocate();
  slot->connect();
  if((!cd || runner.compactDisc) && (!cartridge || !cartridge->pak())) { std::fprintf(stderr, "the cartridge didn't connect\n"); std::exit(1); }
  if(cd) {
    auto tray = root->find<ares::Node::Port>("Mega CD/Disc Tray");
    if(!tray) { std::fprintf(stderr, "no disc tray\n"); std::exit(1); }
    tray->allocate();
    tray->connect();
  }
  for(const char* name : {"Controller Port 1", "Controller Port 2"}) {
    string pad = std::getenv("PAD") ? std::getenv("PAD") : "";
    string device = md ? (pad == "6" ? "Fighting Pad" : pad == "mouse" && string{name} == "Controller Port 1" ? "Mega Mouse" : "Control Pad") : "Gamepad";
    if(!md && string{name} == "Controller Port 1") {
      if(pad == "paddle") device = "Paddle";
      if(pad == "sportspad") device = "Sports Pad";
      if(pad == "phaser") device = "Light Phaser";
      if(pad == "mdpad") device = "MD Control Pad";
      if(pad == "md6") device = "MD Fighting Pad";
      if(pad == "mouse") device = "Mega Mouse";
    }
    if(auto port = root->find<ares::Node::Port>(name)) { port->allocate(device); port->connect(); }
  }
  //no filters and no resampling: the samples come out as the chips made them
  for(auto& stream : root->find<ares::Node::Audio::Stream>()) {
    stream->resetFilters();
    stream->setResamplerFrequency(stream->frequency());
    if(auto prefix = std::getenv("AUDIOOUT")) {
      std::string name = stream->name().data();
      runner.audioOut[name] = std::fopen((std::string(prefix) + "." + name).c_str(), "wb");
    }
  }
  if(auto path = std::getenv("FRAMELOG")) runner.frameLog = std::fopen(path, "w");
  if(auto path = std::getenv("PCLOG")) pcLog = std::fopen(path, "w");
  if(auto path = std::getenv("SUBLOG")) subLog = std::fopen(path, "w");
  if(auto path = std::getenv("SUBTRACE")) subTrace = std::fopen(path, "w");
  if(auto path = std::getenv("SHLOG")) shLog = std::fopen(path, "w");
  if(auto path = std::getenv("SHTRACE")) shTrace = std::fopen(path, "w");
  if(auto prefix = std::getenv("AUDIOOUT"); prefix && m32) pwmOut = std::fopen((std::string(prefix) + ".PWM").c_str(), "wb");
  if(auto frame = std::getenv("PCFRAME")) pcTraceFrame = std::strtoull(frame, nullptr, 10);
  if(auto path = std::getenv("PCTRACE")) pcTrace = std::fopen(path, "w"), pcTraceFrame = std::strtoull(std::getenv("PCFRAME"), nullptr, 10);
  runner.pressing = std::getenv("INPUT") != nullptr;

  root->power();
  uint64_t count = std::strtoull(args[2], nullptr, 10);
  while(aresrunFrames < count) {
    root->run();
    aresrunFrames++;
  }
  while(runner.shown < count) std::this_thread::yield();

  std::printf("frames=%llu video=%016llx audio=%016llx", (unsigned long long)aresrunFrames, (unsigned long long)runner.lastHash,
    (unsigned long long)runner.audioHash);
  for(auto& [name, count] : runner.samples) std::printf(" %s=%llu", name.c_str(), (unsigned long long)count);
  if(m32) std::printf(" PWM=%llu", (unsigned long long)pwmSamples);
  std::printf("\n");
  if(runner.frameLog) std::fclose(runner.frameLog);
  if(pcLog) std::fclose(pcLog);
  if(subLog) std::fclose(subLog);
  if(subTrace) std::fclose(subTrace);
  if(shLog) std::fclose(shLog);
  if(shTrace) std::fclose(shTrace);
  if(pwmOut) std::fclose(pwmOut);
  if(pcTrace) std::fclose(pcTrace);
  for(auto& [name, file] : runner.audioOut) std::fclose(file);
  std::fflush(stdout);
  std::quick_exit(0);
}
