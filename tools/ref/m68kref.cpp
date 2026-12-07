/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// m68kref seed instructions: ares's 68000 run on random memory (arqulators/tests/m68kbus.h), printing
// what arqulators/tests/m68kfuzz.c prints for the port (Arqulators' cpu/m68k). TRACE=from prints every
// instruction from that one on.
#include <ares/ares.hpp>
#include <component/processor/m68000/m68000.hpp>
extern "C" {
#include "m68kbus.h"
}
extern "C" void aresrunInstruction() {}

struct Cpu : ares::M68000 {
  auto idle(u32 clocks) -> void override { fuzzStep(0, clocks); }
  auto wait(u32 clocks) -> void override { fuzzStep(1, clocks); }
  auto read(n1 upper, n1 lower, n24 address, n16 data) -> n16 override { return fuzzRead(upper, lower, address); }
  auto write(n1 upper, n1 lower, n24 address, n16 data) -> void override { fuzzWrite(upper, lower, address, data); }
  auto print(uint64_t n) -> void {
    std::printf("%llu pc=%08x sr=%04x sp=%08x irc=%04x ir=%04x stop=%d", (unsigned long long)n, (u32)r.pc, (u32)readSR(), (u32)r.sp, (u32)r.irc, (u32)r.ir, (int)r.stop);
    for(int i = 0; i < 8; i++) std::printf(" d%d=%08x", i, (u32)r.d[i]);
    for(int i = 0; i < 8; i++) std::printf(" a%d=%08x", i, (u32)r.a[i]);
    std::printf(" clock=%llu hash=%016llx\n", (unsigned long long)fuzzClock, (unsigned long long)fuzzHash);
  }
};

#include <nall/main.hpp>
auto nall::main(Arguments arguments) -> void {
  std::vector<string> args;
  for(auto& argument : arguments) args.push_back(argument);
  uint64_t seed = std::strtoull(args[0], nullptr, 10), count = std::strtoull(args[1], nullptr, 10);
  uint64_t trace = std::getenv("TRACE") ? std::strtoull(std::getenv("TRACE"), nullptr, 10) : ~0ull;
  static Cpu cpu;
  fuzzSeed(seed);
  cpu.power();
  for(uint64_t n = 0; n < count; n++) {
    uint32_t r = fuzzNext();
    if((r >> 20) % 40 == 0) {
      //a fresh status too (any mode and mask), and now and then fresh memory, so the run doesn't settle
      cpu.r.stop = false;
      cpu.writeSR(fuzzNext());
      if(fuzzNext() % 64 == 0) for(int i = 0; i < 32768; i++) fuzzRam[i] = fuzzNext();
      cpu.r.pc = fuzzNext() & ~1u;
      cpu.prefetch();
      cpu.prefetch();
    }
    if(r % 53 == 0) {
      uint32_t level = 1 + (r >> 8) % 7;
      if(level > cpu.r.i) cpu.interrupt(ares::M68000::Vector::Level1 + level - 1, level);
    }
    cpu.instruction();
    if(n >= trace || (n + 1) % 100000 == 0) cpu.print(n);
  }
  cpu.print(count);
}
