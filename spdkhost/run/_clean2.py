p = "/home/ubuntu/lzd/FEMU_lzd/hw/femu/zns/lizone.c"
lines = open(p).read().split('\n')
out = []
for ln in lines:
    st = ln.strip()
    if st == '(unsigned long)hi, (unsigned)n->num_zones,':
        continue
    if st == '(const char *)"\\n");':
        continue
    out.append(ln)
open(p, 'w').write('\n'.join(out))
print('orphans removed')
