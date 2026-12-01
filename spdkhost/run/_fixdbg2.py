p = '/home/ubuntu/lzd/FEMU_lzd/hw/femu/zns/lizone.c'
lines = open(p).read().split('\n')
out = []
i = 0
while i < len(lines):
    if lines[i].strip().startswith('femu_log("LZMIG'):
        # drop the three broken lines (header + continuation + closer)
        i += 3
        continue
    out.append(lines[i])
    i += 1
s = '\n'.join(out)
good = ('    femu_log("LZMIG zid=%u moved=%d incoming=%u dst=%u%s", zid, moved,\n'
        '             LZ.zones[zid].incoming_refs, dst, (const char *)"\\n");\n')
anchor = '    LZ.n_migrations++;\n    return moved;'
assert s.count(anchor) == 1, s.count(anchor)
s = s.replace(anchor, '    LZ.n_migrations++;\n' + good + '    return moved;')
open(p, 'w').write(s)
print('dbg repaired')
