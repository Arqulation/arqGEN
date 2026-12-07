#!/bin/sh
# build.sh [ares checkout] [build folder]: builds the references this core is compared with, from
# ares at the commit the port was made from: aresrun (whole games) and z80ref (the Z80 alone). ares's
# top-level build file is changed to leave out its desktop frontend and add them, and its Master
# System CPU says when an instruction starts, so aresrun changes the controls there, where arqGEN's
# frames end (ares's own end in the middle of one).
set -e
commit=dd737665221a6f58c6c4d2547d2f38b0abe3aef0
here=$(cd "$(dirname "$0")" && pwd)
ares=${1:-$HOME/arq_snes-ares-reference}
out=${2:-$here/../../build-ref}
if [ ! -d "$ares/.git" ]; then
	git clone https://github.com/ares-emulator/ares "$ares"
fi
mkdir -p "$out/ares"
git -C "$ares" archive "$commit" | tar -x -C "$out/ares"
cp "$here/aresrun.cpp" "$here/z80ref.cpp" "$here/ymref.cpp" "$here/m68kref.cpp" "$here/opnref.cpp" "$here/sh2ref.cpp" "$here/../../tests/z80bus.h" "$here/../../arqulators/tests/m68kbus.h" "$here/../../tests/sh2bus.h" "$out/ares/"
cd "$out/ares"
sed -i 's|^auto CPU::main() -> void {$|extern "C" void aresrunInstruction();\nauto CPU::main() -> void {\n  aresrunInstruction();|' ares/ms/cpu/cpu.cpp
sed -i 's|^auto CPU::main() -> void {$|extern "C" void aresrunInstruction();\nauto CPU::main() -> void {\n  aresrunInstruction();|' ares/sg/cpu/cpu.cpp
sed -i 's|^auto CPU::main() -> void {$|extern "C" void aresrunInstruction();\nextern "C" void aresrunPC(unsigned, unsigned) __attribute__((weak));\nauto CPU::main() -> void {\n  aresrunInstruction();\n  if(aresrunPC) aresrunPC(r.pc, r.d[0] ^ r.a[7] ^ r.irc << 16 ^ state.interruptPending << 8);|' ares/md/cpu/cpu.cpp
sed -i 's|^auto MCD::main() -> void {$|extern "C" void aresrunSub(unsigned, unsigned) __attribute__((weak));\nauto MCD::main() -> void {\n  if(aresrunSub) aresrunSub(r.pc, r.d[0] ^ r.a[7] ^ r.irc << 16 ^ io.halt << 8);|' ares/md/mcd/mcd.cpp
sed -i 's|^auto M32X::SH7604::main() -> void {$|extern "C" void aresrunSh2(unsigned, unsigned, unsigned) __attribute__((weak));\nauto M32X::SH7604::main() -> void {\n  if(aresrunSh2) aresrunSh2(this == \&m32x.shs, regs.PC, regs.R[0] ^ regs.R[15] ^ regs.PR);|' ares/md/m32x/sh7604.cpp
sed -i 's|^    stream->frame(left, right);$|    if(aresrunPwm) aresrunPwm(left, right);\n    stream->frame(left, right);|; s|^auto M32X::PWM::main() -> void {$|extern "C" void aresrunPwm(double, double) __attribute__((weak));\nauto M32X::PWM::main() -> void {|' ares/md/m32x/pwm.cpp
# ares keeps a list of the odd things a game does and searches it each time one happens: a game that does
# one millions of times runs twenty times slower for it. The notices aren't wanted here.
sed -i 's#^auto Debug::_[a-z]*(const string& text) -> void {$#&\n  return;#' ares/ares/debug/debug.cpp
grep -q aresrunInstruction ares/ms/cpu/cpu.cpp
sed -i -e '/^add_subdirectory(ruby)$/d' -e '/^add_subdirectory(hiro)$/d' -e '/^add_subdirectory(desktop-ui)$/d' -e '/^return()$/d' CMakeLists.txt
cat >> CMakeLists.txt <<'CMAKE'
add_executable(aresrun aresrun.cpp)
target_include_directories(aresrun PRIVATE ${CMAKE_SOURCE_DIR})
target_compile_definitions(aresrun PRIVATE MIA_LIBRARY)
target_link_libraries(aresrun PRIVATE ares mia ares::nall)
add_executable(z80ref z80ref.cpp)
target_include_directories(z80ref PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/ares)
target_link_libraries(z80ref PRIVATE ares ares::nall)
add_executable(m68kref m68kref.cpp)
target_include_directories(m68kref PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/ares)
target_link_libraries(m68kref PRIVATE ares ares::nall)
add_executable(sh2ref sh2ref.cpp)
target_include_directories(sh2ref PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/ares)
target_link_libraries(sh2ref PRIVATE ares ares::nall)
add_executable(opnref opnref.cpp)
target_include_directories(opnref PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/ares)
target_link_libraries(opnref PRIVATE ares ares::nall)
add_executable(ymref ymref.cpp)
target_include_directories(ymref PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/ares)
target_link_libraries(ymref PRIVATE ares ares::nall)
CMAKE
cmake -S . -B ../b -DCMAKE_BUILD_TYPE=Release -DARES_CORES="ms;md;sg" -DARES_ENABLE_CHD=ON -DARES_ENABLE_LIBRASHADER=OFF > ../configure.log 2>&1
cmake --build ../b --target aresrun z80ref ymref m68kref opnref sh2ref -j"${JOBS:-4}"
# mia wants a game database to exist. An empty one leaves every game to mia's own tables, as this core reads them.
mkdir -p ../b/Database
for system in "Master System" "Game Gear" "Mega Drive" "Mega CD" "Mega 32X" "SG-1000"; do : > "../b/Database/$system.bml"; done
echo "$out/b/aresrun $out/b/z80ref $out/b/ymref $out/b/m68kref $out/b/opnref $out/b/sh2ref"
