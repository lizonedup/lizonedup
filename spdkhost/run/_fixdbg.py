p = '/home/ubuntu/lzd/FEMU_lzd/hw/femu/zns/lizone.c'
s = open(p).read()
i = s.find('    femu_log("LZMIG')
if i >= 0:
    j = s.find('\n', s.find('return moved;', i))
    s = s[:i] + s[j + 1:]
good = ('    femu_log("LZMIG zid=%u moved=%d incoming=%u dst=%u%s", zid, moved,\n'
        '             LZ.zones[zid].incoming_refs, dst, (const char *)"\\n");\n')
anchor = '    LZ.n_migrations++;\n    return moved;'
assert s.count(anchor) == 1
s = s.replace(anchor, '    LZ.n_migrations++;\n' + good + '    return moved;')
open(p, 'w').write(s)
print('dbg fixed')
