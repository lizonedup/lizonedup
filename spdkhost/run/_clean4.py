p = "/home/ubuntu/lzd/FEMU_lzd/hw/femu/zns/lizone.c"
lines = open(p).read().split('\n')
out = []
for ln in lines:
    if 'LZ.zones[zid].incoming_refs, dst, (const char *)' in ln:
        continue
    out.append(ln)
open(p, 'w').write('\n'.join(out))
print('cleaned')
