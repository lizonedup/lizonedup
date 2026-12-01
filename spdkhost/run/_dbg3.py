p = '/home/ubuntu/lzd/FEMU_lzd/hw/femu/zns/lizone.c'
s = open(p).read()
old = '    if (dst == (uint32_t)-1) {\n        return -1;\n    }'
new = (old + '\n'
       '    femu_log("LZMIG2 lo=%lu hi=%lu zones=%u%s", (unsigned long)lo,\n'
       '             (unsigned long)hi, (unsigned)n->num_zones,\n'
       '             (const char *)"\\n");')
assert s.count(old) == 1
s = s.replace(old, new)
old2 = '''        if (!d) {
            continue;
        }
        for (i = 0; i < d->cap; i++) {'''
new2 = '''        if (!d) {
            continue;
        }
        femu_log("LZMIG2 zone=%u used=%u%s", z2, d->used,
                 (const char *)"\\n");
        for (i = 0; i < d->cap; i++) {'''
assert s.count(old2) == 1
s = s.replace(old2, new2)
open(p, 'w').write(s)
print('dbg3 added')
