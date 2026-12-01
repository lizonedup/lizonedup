p = '/home/ubuntu/lzd/FEMU_lzd/hw/femu/zns/lizone.c'
s = open(p).read()

old = '''static lz_map_ent *lzmap_find(lz_map *m, uint64_t key)
{
    uint32_t h = (uint32_t)(key ^ (key >> 32)) & (m->cap - 1);
    while (m->e[h].key || m->e[h].val) {
        if (m->e[h].key == key && m->e[h].val) {
            return &m->e[h];
        }
        h = (h + 1) & (m->cap - 1);
    }
    return NULL;
}'''
new = '''static lz_map_ent *lzmap_find(lz_map *m, uint64_t key)
{
    uint32_t h = (uint32_t)(key ^ (key >> 32)) & (m->cap - 1);
    /* occupancy is tracked by seq so that val == 0 is a legal value
     * (LPN 0 is a perfectly valid descriptor source). */
    while (m->e[h].seq) {
        if (m->e[h].key == key) {
            return &m->e[h];
        }
        h = (h + 1) & (m->cap - 1);
    }
    return NULL;
}'''
assert s.count(old) == 1, 'find'
s = s.replace(old, new)

old = '''    for (i = 0; i < ocap; i++) {
        if (oe[i].key || oe[i].val) {
            uint32_t h = (uint32_t)(oe[i].key ^ (oe[i].key >> 32)) &
                         (m->cap - 1);
            while (m->e[h].key || m->e[h].val) {
                h = (h + 1) & (m->cap - 1);
            }
            m->e[h] = oe[i];
        }
    }'''
new = '''    for (i = 0; i < ocap; i++) {
        if (oe[i].seq) {
            uint32_t h = (uint32_t)(oe[i].key ^ (oe[i].key >> 32)) &
                         (m->cap - 1);
            while (m->e[h].seq) {
                h = (h + 1) & (m->cap - 1);
            }
            m->e[h] = oe[i];
        }
    }'''
assert s.count(old) == 1, 'grow'
s = s.replace(old, new)

old = '''    h = (uint32_t)(key ^ (key >> 32)) & (m->cap - 1);
    while (m->e[h].key || m->e[h].val) {
        if (m->e[h].key == key) {
            m->e[h].val = val;
            return;
        }
        h = (h + 1) & (m->cap - 1);
    }
    m->e[h].key = key;
    m->e[h].val = val;
    m->e[h].seq = 0;
    m->used++;'''
new = '''    h = (uint32_t)(key ^ (key >> 32)) & (m->cap - 1);
    while (m->e[h].seq) {
        if (m->e[h].key == key) {
            m->e[h].val = val;
            return;
        }
        h = (h + 1) & (m->cap - 1);
    }
    m->e[h].key = key;
    m->e[h].val = val;
    m->e[h].seq = 1;
    m->used++;'''
assert s.count(old) == 1, 'put'
s = s.replace(old, new)

old = '''static void lzmap_del(lz_map *m, uint64_t key)
{
    lz_map_ent *e = lzmap_find(m, key);
    if (e) {
        e->val = 0;                    /* tombstone via val=0, keep key */
    }
}'''
new = '''static void lzmap_del(lz_map *m, uint64_t key)
{
    lz_map_ent *e = lzmap_find(m, key);
    if (e) {
        e->seq = 0;                    /* free the slot */
    }
}'''
assert s.count(old) == 1, 'del'
s = s.replace(old, new)

# loops that tested val for liveness
s = s.replace('''        if (!e->val) {
            continue;
        }
        {
            uint32_t sz = lz_lpn_zone(n, e->val);''',
              '''        if (!e->seq) {
            continue;
        }
        {
            uint32_t sz = lz_lpn_zone(n, e->val);''')
s = s.replace('''            if (!e->val) {
                continue;
            }
            sz = lz_lpn_zone(n, e->val);''',
              '''            if (!e->seq) {
                continue;
            }
            sz = lz_lpn_zone(n, e->val);''')
s = s.replace('''        if (e->val) {
            uint32_t src_zone = lz_zone_of_lba(LZ.n,''',
              '''        if (e->seq) {
            uint32_t src_zone = lz_zone_of_lba(LZ.n,''')
s = s.replace('''            if (!e->val || e->val < lo || e->val >= hi) {''',
              '''            if (!e->seq || e->val < lo || e->val >= hi) {''')

# drop the temporary migration debug lines
lines = s.split('\n')
out = []
i = 0
while i < len(lines):
    if lines[i].strip().startswith('femu_log("LZMIG'):
        i += 1
        continue
    out.append(lines[i])
    i += 1
s = '\n'.join(out)

open(p, 'w').write(s)
print('map semantics fixed')
