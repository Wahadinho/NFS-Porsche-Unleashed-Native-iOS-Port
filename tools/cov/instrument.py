"""Coverage instrumentation of generated C: a cov_hit(address) call at every function entry and,
with BLOCKS=1, at every basic block start (jump targets and fall-through after a conditional).
usage: instrument.py in.c out.c"""
import re, sys, os
src = open(sys.argv[1]).read().split('\n')
blocks = os.environ.get('BLOCKS') == '1'
targets = set(re.findall(r'goto L_([0-9a-f]+);', '\n'.join(src))) if blocks else set()
if blocks:
    for i, l in enumerate(src[:-1]):
        if re.match(r'^L_[0-9a-f]+: if \(', l) and 'goto' in l:
            m = re.match(r'^L_([0-9a-f]+):', src[i + 1])
            if m: targets.add(m.group(1))
out = ['#include <stdint.h>', 'void cov_hit(uint32_t);']
for l in src:
    m = re.match(r'^void f_([0-9a-f]{8})\(CPU \*c\) \{$', l)
    if m: out.append(l + f' cov_hit(0x{m.group(1)}u);'); continue
    m = re.match(r'^L_([0-9a-f]+): ', l)
    if m and m.group(1) in targets: l = f'L_{m.group(1)}: cov_hit(0x{m.group(1)}u); ' + l[len(m.group(0)):]
    out.append(l)
open(sys.argv[2], 'w').write('\n'.join(out))
