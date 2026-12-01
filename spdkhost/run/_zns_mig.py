"""Patch the FEMU tree for B5: internal append helper + migrate knob."""
z = '/home/ubuntu/lzd/FEMU_lzd/hw/femu/zns/zns.c'
s = open(z).read()
if 'zns_zone_append_internal' not in s:
    anchor = 'static uint16_t zns_dup_append(FemuCtrl *n, NvmeNamespace *ns, NvmeCmd *cmd,'
    helper = '''/* B5: device-internal append used by targeted migration.  The page is
 * copied into the backend and the zone write pointer advances exactly as
 * for a host append; no NVMe command is involved. */
uint64_t zns_zone_append_internal(FemuCtrl *n, uint32_t zid,
                                  const uint8_t *data)
{
    NvmeNamespace *ns = &n->namespaces[0];
    NvmeZone *zone;
    uint32_t spp = 4096 / n->zns->lbasz;
    uint64_t lba, off;

    if (zid >= n->num_zones) {
        return ~0ULL;
    }
    zone = &n->zone_array[zid];
    if (zone->w_ptr + spp > zns_zone_wr_boundary(zone)) {
        return ~0ULL;
    }
    lba = zone->w_ptr;
    off = zns_l2b(ns, lba);
    memcpy((uint8_t *)n->mbe->logical_space + off, data, 4096);
    zone->w_ptr += spp;
    zone->d.wp += spp;
    if (zone->d.wp >= zns_zone_wr_boundary(zone)) {
        zns_assign_zone_state(ns, zone, NVME_ZONE_STATE_FULL);
    }
    return lba;
}

'''
    assert s.count(anchor) == 1
    open(z, 'w').write(s.replace(anchor, helper + anchor))
    print('zns helper added')

h = '/home/ubuntu/lzd/FEMU_lzd/hw/femu/zns/zns.h'
s = open(h).read()
if 'zns_zone_append_internal' not in s:
    anchor = 'void zns_poll_pending(FemuCtrl *n, uint64_t stime);'
    assert s.count(anchor) == 1
    s = s.replace(anchor, anchor +
                  '\nuint64_t zns_zone_append_internal(FemuCtrl *n, uint32_t zid,'
                  '\n                                  const uint8_t *data);')
    open(h, 'w').write(s)
    print('zns.h decl added')

n = '/home/ubuntu/lzd/FEMU_lzd/hw/femu/nvme.h'
s = open(n).read()
old = '    uint8_t  lz_ret_existing;   /* 1 = a hit returns the source LBA     */'
if 'lz_migrate' not in s:
    assert s.count(old) == 1
    s = s.replace(old, old +
                  '\n    uint8_t  lz_migrate;        /* 1 = migrate pinned pages on reset    */')
    open(n, 'w').write(s)
    print('nvme.h param added')

f = '/home/ubuntu/lzd/FEMU_lzd/hw/femu/femu.c'
s = open(f).read()
old = '''    DEFINE_PROP_UINT8("lz_ret_existing", FemuCtrl,
                      zns_params.lz_ret_existing, 0),'''
if 'lz_migrate' not in s:
    assert s.count(old) == 1
    open(f, 'w').write(s.replace(old, old + '''
    DEFINE_PROP_UINT8("lz_migrate", FemuCtrl,
                      zns_params.lz_migrate, 0),'''))
    print('femu.c prop added')
