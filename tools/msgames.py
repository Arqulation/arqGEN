#!/usr/bin/env python3
# msgames.py <ares checkout> <out.inc>: makes src/ms/games.inc, what mia knows of Master System and
# Game Gear games by their SHA-256 (mia/medium/master-system.cpp and game-gear.cpp): the regions a
# game runs on, its board, its save RAM and its controllers, where they aren't the usual. No names:
# the hash finds a game.
import re, sys

ares, out = sys.argv[1], sys.argv[2]
REGIONS = {'NTSC-J': 1, 'NTSC-U': 2, 'PAL': 4}
BOARDS = {'Sega': 'SEGA', 'Codemasters': 'CODEMASTERS', 'Korea': 'KOREA', 'Korea_NB': 'KOREA', 'Zemina': 'ZEMINA', 'Zemina_Nemesis': 'ZEMINA_NEMESIS',
          'Janggun': 'JANGGUN', 'Hicom': 'HICOM', 'pak4': 'PAK4', 'Hap2000': 'HAP2000', 'K188in1': 'K188IN1'}
lines = ['// Made by tools/msgames.py from mia (mia/medium/master-system.cpp, game-gear.cpp); edit that, not this.',
         '// { SHA-256, regions (0: the usual), board (0: the usual), save RAM in bytes (-1: the usual), paddle, sports pad, Master System mode }', '']
for name, table in (('master-system', 'masterSystemGames'), ('game-gear', 'gameGearGames')):
	source = re.sub(r'/\*.*?\*/', '', open('%s/mia/medium/%s.cpp' % (ares, name)).read(), flags=re.S)
	lines.append('static const struct KnownGame %s[] = {' % table)
	count = 0
	for m in re.finditer(r'((?:^  //[^\n]*\n)*)^  if\(hash == "([0-9a-f]{64})"\) \{\n(.*?)^  \}', source, re.S | re.M):
		regions, board, ram, paddle, sports, ms = 0, '0', -1, 0, 0, 0
		for line in m[3].split('\n'):
			line = line.split('//')[0].strip()
			if not line:
				continue
			key, value = [part.strip() for part in line.rstrip(';').split('=')]
			if key == 'region':
				regions = sum(REGIONS[r.strip()] for r in value.strip('"').split(','))
			elif key == 'board':
				board = 'MS_BOARD_' + BOARDS[value.strip('"')]
			elif key == 'ram':
				ram = int(value.replace('_KiB', '')) * (1024 if 'KiB' in value else 1)
			elif key == 'paddle':
				paddle = 1
			elif key == 'sportspad':
				sports = 1
			elif key == 'ms':
				ms = 1
			else:
				raise ValueError(line)
		digest = ', '.join('0x' + m[2][i:i + 2] for i in range(0, 64, 2))
		lines.append('\t{ { %s }, %d, %s, %d, %d, %d, %d },' % (digest, regions, board, ram, paddle, sports, ms))
		count += 1
	lines.append('};\n')
	print(name, count)
open(out, 'w').write('\n'.join(lines))
