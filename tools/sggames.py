#!/usr/bin/env python3
# sggames.py <ares checkout> <out.inc>: makes src/sg/games.inc, the SG-1000 games ares's mia knows by
# their SHA-256 (mia/medium/sg-1000.cpp): the board and the RAM in the cartridge. No names: the hash
# finds a game.
import re, sys

ares, out = sys.argv[1], sys.argv[2]
source = open(ares + '/mia/medium/sg-1000.cpp').read()
lines = ['// Made by tools/sggames.py from ares\'s mia (mia/medium/sg-1000.cpp); edit that, not this.', '// sha256, board (0 Linear, 1 Taiwan-A, 2 Taiwan-B), RAM in bytes.', '']
count = 0
for m in re.finditer(r'((?:^ *//[^\n]*\n)+)^  if ?\(hash ?== ?"([0-9a-f]{64})"\) \{\n(.*?)^  \}', source, re.S | re.M):
	board = re.search(r'board = "([\w-]+)"', m[3])[1]
	ram = re.search(r'ram = (\d+)_KiB', m[3])
	lines.append('{{%s}, %d, %d},' % (', '.join('0x' + m[2][i:i + 2] for i in range(0, 64, 2)), ['Linear', 'Taiwan-A', 'Taiwan-B'].index(board),
	                                  int(ram[1]) * 1024 if ram else 0))
	count += 1
if count != len(re.findall(r'hash ?== ?"', source)):
	sys.exit('some entries were not understood')
open(out, 'w').write('\n'.join(lines) + '\n')
print(count, 'games')
