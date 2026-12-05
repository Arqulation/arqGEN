#!/usr/bin/env python3
# m68kfast.py <table> <m68k-ops.inc> <out.inc>: makes src/m68k-fast.inc, the 68000's instructions
# dispatched with their effective addresses' modes known: one case for each handler and modes the decode
# table binds (table: "opcode handler a b" lines, as a build of m68kBuildTable prints them), each the
# handler's own case from m68kExecute with its modes made constants, so the compiler leaves out what the
# other modes would do. It runs exactly as m68kExecute does; only faster.
import re, sys

table, ops, out = sys.argv[1:4]
cases = {}
source = open(ops).read()
body = source[source.index('void m68kExecute('):]
for m in re.finditer(r'\tcase (\d+): (.*?) return;\n', body):
	cases[int(m[1])] = m[2]
combos = {}
for line in open(table):
	opcode, handler, a, b = map(int, line.split())
	text = cases[handler]
	ma = a >> 3 if 'm_unpackEa(op->a)' in text else -1
	mb = b >> 3 if 'm_unpackEa(op->b)' in text else -1
	combos.setdefault((handler, ma, mb), len(combos) + 1)
eas = {h: ('m_unpackEa(op->a)' in t) | ('m_unpackEa(op->b)' in t) << 1 for h, t in cases.items()}
top = max(cases) + 1
lines = ['// Made by tools/m68kfast.py from m68k-ops.inc\'s m68kExecute and the decode table; edit those, not this.', '',
         '// Each handler\'s effective addresses (1: a is one, 2: b is), and its cases in m68kExecuteFast by their modes',
         '// (a\'s and b\'s, 0-11, or 12 when not an effective address).',
         'static const u8 m68kFastEas[%d] = {%s};' % (top, ', '.join(str(eas.get(h, 0)) for h in range(top))),
         'static const u16 m68kFastCase[%d][13][13] = {' % top]
for h in range(top):
	rows = []
	for ma in range(13):
		rows.append('{' + ', '.join(str(combos.get((h, ma if ma < 12 else -1, mb if mb < 12 else -1), 0)) for mb in range(13)) + '}')
	lines.append('\t{' + ', '.join(rows) + '},')
lines += ['};', '', '// The case an opcode bound to handler with a and b runs.',
          'static u16 m68kFastOf(u16 handler, u16 a, u16 b) {',
          '\treturn m68kFastCase[handler][m68kFastEas[handler] & 1 ? a >> 3 : 12][m68kFastEas[handler] & 2 ? b >> 3 : 12];', '}', '', 'static inline __attribute__((always_inline)) void m68kExecuteFast(const struct M68kOp* op) {',
          '\tstruct M68kEa a, b;', '\t(void) a, (void) b;', '\tswitch (op->fast) {']
for (handler, ma, mb), n in sorted(combos.items(), key=lambda c: c[1]):
	text = cases[handler]
	if ma >= 0:
		text = text.replace('a = m_unpackEa(op->a);', 'a = (struct M68kEa) { %d, (u8) (op->a & 7), false, 0 };' % ma)
	if mb >= 0:
		text = text.replace('b = m_unpackEa(op->b);', 'b = (struct M68kEa) { %d, (u8) (op->b & 7), false, 0 };' % mb)
	lines.append('\tcase %d: %s return;' % (n, text))
lines += ['\t}', '}', '']
open(out, 'w').write('\n'.join(lines))
print(len(combos), 'cases')
