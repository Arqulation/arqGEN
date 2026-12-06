#!/usr/bin/env python3
# summary.py result.tsv: gate.sh's results by system: median speed against the reference, games whose
# pictures match 80% or more, and those whose sound differs in pitch, loudness (3 dB) or likeness.
import sys, re, collections
rows = [l.rstrip('\n').split('\t') for l in open(sys.argv[1]) if l.strip()]
by = collections.defaultdict(list)
for r in rows:
    by[r[0]].append(r)
print('%-4s %5s %8s %9s %8s %8s %8s %6s' % ('sys', 'games', 'speed', 'pic>=80%', 'pitch!=0', 'loud>3dB', 'alike<.9', 'fail'))
for s, rs in sorted(by.items()):
    speeds, pic, pitch, loud, alike, fail = [], 0, 0, 0, 0, 0
    for r in rs:
        if len(r) < 8 or 'FAILED' in r[-1] or r[2] == 'NO GAME':
            fail += 1; continue
        speeds.append(float(r[4]))
        m = re.search(r'match (\d+)%', r[5]); pic += bool(m and int(m.group(1)) >= 80)
        a = re.search(r'pitch ([+-][\d.]+) loud ([+-][\d.]+) alike ([\d.]+)', r[6])
        if a:
            pitch += abs(float(a.group(1))) > 0.2; loud += abs(float(a.group(2))) > 3; alike += float(a.group(3)) < 0.9
    speeds.sort()
    print('%-4s %5d %7.2fx %9d %8d %8d %8d %6d' % (s, len(rs), speeds[len(speeds)//2] if speeds else 0, pic, pitch, loud, alike, fail))
