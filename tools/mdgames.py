#!/usr/bin/env python3
# mdgames.py <ares checkout> <out.inc>: makes src/md/games.inc, the Mega Drive games ares's mia knows by
# their SHA-256 (mia/medium/mega-drive.cpp): save RAM the header doesn't give, EEPROMs and their wiring,
# J-Carts and boards. The few games it treats by more than a table entry are done by hand in md.c.
# No names: the hash finds a game.
import re, sys

ares, out = sys.argv[1], sys.argv[2]
source = open(ares + '/mia/medium/mega-drive.cpp').read()
games, order = {}, []
for m in re.finditer(r'((?:^ *//[^\n]*\n)*)^  if\(((?:hash == "[0-9a-f]{64}"(?: *\|\|\s*)?)+)\) \{\n(.*?)^  \}', source, re.S | re.M):
	name, body = m[1].strip().split('\n')[-1].lstrip('/ ').strip(), m[3]
	for digest in re.findall(r'[0-9a-f]{64}', m[2]):
		if digest not in games:
			games[digest] = {'name': name}
			order.append(digest)
		game = games[digest]
		for line in body.strip().split('\n'):
			line = line.strip()
			if not line or line.startswith('//') or line.startswith('rom.resize') or line.startswith('rom[') or line.startswith('for('):
				continue
			a = re.fullmatch(r'([\w.]+)\s*=\s*(.+?);(?:\s*//.*)?', line)
			if not a:
				sys.exit('not understood: ' + line)
			game[a[1]] = a[2]

MODES = {'"word"': 1, '"upper"': 2, '"lower"': 3}
EEPROMS = ['', 'X24C01', 'M24C01', 'M24C02', 'M24C04', 'M24C08', 'M24C16', 'M24C32', 'M24C64', 'M24C65', 'M24C128', 'M24C256', 'M24C512', 'X24C02']
KNOWN = {'name', 'ram.mode', 'ram.size', 'ram.enable', 'eeprom.mode', 'eeprom.size', 'eeprom.rsda', 'eeprom.wsda', 'eeprom.wscl', 'peripherals.jcart', 'board'}


def number(text):
	text = text.replace('_KiB', '*1024').replace('_MiB', '*1048576')
	return eval(text, {'true': 1, 'false': 0})


lines = ['// Made by tools/mdgames.py from ares\'s mia (mia/medium/mega-drive.cpp); edit that, not this.',
         '// sha256, save RAM mode (1 word, 2 upper, 3 lower) and size, RAM enabled at power on, EEPROM type, its size and its rsda, wsda and',
         '// wscl bits, J-Cart, Realtec board.', '']
for digest in order:
	game = games[digest]
	unknown = set(game) - KNOWN
	if unknown:
		sys.exit('not understood: %s in %s' % (unknown, game['name']))
	board = game.get('board', '""')
	if board not in ('""', '"REALTEC"'):
		sys.exit('board ' + board)
	eeprom = game.get('eeprom.mode', '""').strip('"')
	lines.append('{{%s}, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d},' % (
		', '.join('0x' + digest[i:i + 2] for i in range(0, 64, 2)), MODES.get(game.get('ram.mode'), 0), number(game.get('ram.size', '0')),
		number(game.get('ram.enable', '0')), EEPROMS.index(eeprom), number(game.get('eeprom.size', '0')), number(game.get('eeprom.rsda', '0')),
		number(game.get('eeprom.wsda', '0')), number(game.get('eeprom.wscl', '0')), number(game.get('peripherals.jcart', '0')),
		board == '"REALTEC"'))
open(out, 'w').write('\n'.join(lines) + '\n')
print(len(order), 'games')
