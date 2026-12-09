#!/usr/bin/env python3
# m68kjitkinds.py <m68k-ops.inc> <out.inc>: makes src/m68k-jitkinds.inc, what the recompiler (md/m68kjit.inc)
# knows of each of m68kExecute's handlers: the instruction it compiles (or none) and its size. m68k-ops.inc
# is Arqulators' (arqulators/cpu/m68k); run this again when that file changes.
import re, sys

KINDS = ['BCC_II', 'BRA_I', 'BSR_I', 'DBCC_ID', 'TST_E', 'CMP_ED', 'CMPI_E', 'CMPA_EA', 'MOVE_EE', 'MOVEA_EA', 'MOVEQ_ID',
         'ADD_ED', 'SUB_ED', 'ADDQ_IE', 'SUBQ_IE', 'ADDQ_IA', 'SUBQ_IA', 'ADDA_EA', 'SUBA_EA', 'AND_ED', 'OR_ED', 'ANDI_E',
         'ORI_E', 'LEA_EA', 'JSR_E', 'JMP_E', 'RTS', 'EXT_D', 'SWAP_D', 'NOP', 'LSL_ID', 'LSR_ID', 'ASL_ID', 'ASR_ID', 'CLR_E', 'BTST_E', 'LINK_A', 'UNLK_A', 'MOVEM_TO_MEM_E', 'MOVEM_TO_REG_E']
SIZES = {'Byte': 0, 'Word': 1, 'Long': 2}
src = open(sys.argv[1]).read()
body = src[src.index('void m68kExecute('):]
rows = {}
for m in re.finditer(r'\tcase (\d+): (.*?) return;\n', body):
	c = re.search(r'instruction(\w+)\((Byte|Word|Long)?', m[2])
	rows[int(m[1])] = (c[1], SIZES.get(c[2], 1)) if c else ('', 1)
top = max(rows) + 1
out = ['// Made by tools/m68kjitkinds.py from m68k-ops.inc\'s m68kExecute; edit that, not this.', '',
       'enum { JK_NONE, ' + ', '.join('JK_' + k for k in KINDS) + ' };', '',
       '// Each handler\'s kind (JK_) and size (0 byte, 1 word, 2 long).',
       'static const u8 m68kJitKinds[%d][2] = {' % top]
for h in range(top):
	name, size = rows.get(h, ('', 1))
	out.append('\t{%s, %d},  // %s' % ('JK_' + name if name in KINDS else 'JK_NONE', size, name))
out.append('};\n')
open(sys.argv[2], 'w').write('\n'.join(out))
print(top, 'handlers,', sum(1 for h in rows.values() if h[0] in KINDS), 'compiled')
