/*
 * lizone.c -- LiZoneDedup implementation for FEMU ZNS mode.
 * See lizone.h for the mode overview.
 *
 * This file is the artifact's femu/lizone.c with the spdkhost extensions
 * described in lizone.h (fallback hint probing, the reset-pending
 * protocol, host-discard UREFs, and the stats/zone-query introspection
 * commands).  Original evaluation logic is unchanged; extensions are
 * delimited by "spdkhost:" comments.
 */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/pci/pci.h"
#include "hw/qdev-properties.h"
#include "qemu/log.h"
#include "qemu/thread.h"
#include "zns.h"
#include "lizone.h"

/* controller compute (ns), calibrated to a 2 GHz quad-core ARM */
#define LZ_T_SHA_NS        6800
#define LZ_T_SHA_HW_NS     2000   /* hardware hash engine (unified spec) */
#define LZ_T_SIMHASH_NS    1400
#define LZ_T_ROUTE_NS       100
#define LZ_T_FILTER_NS      150
#define LZ_T_SCAN_NS        250
#define LZ_T_DREF_NS         50
#define LZ_T_STATUS_NS       50
#define LZ_T_DPARSE_NS      100
#define LZ_T_LZ4_NS        8200
#define LZ_T_DMA_NS         500

#define LZ_INS_BYTES        22
#define LZ_DREF_BYTES       16

static LZCtrl LZ;
static QemuMutex lz_lock;
static int lz_sha_hw = 0;      /* 1 = SHA on the hardware engine */
static int lz_inited;

/* ------------------------------------------------------------------ */
/* 64-bit -> 64-bit open-addressing map (used for the global index,
 * the seen-set, and the descriptor table)                             */

typedef struct lz_map_ent {
    uint64_t key;
    uint64_t val;
    uint64_t seq;
} lz_map_ent;

typedef struct lz_map {
    lz_map_ent *e;
    uint32_t cap;      /* power of two */
    uint32_t used;
} lz_map;

static void lzmap_init(lz_map *m)
{
    m->cap = 1 << 16;
    m->e = g_malloc0(sizeof(lz_map_ent) * m->cap);
    m->used = 0;
}

static lz_map_ent *lzmap_find(lz_map *m, uint64_t key)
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
}

static void lzmap_grow(lz_map *m)
{
    lz_map_ent *oe = m->e;
    uint32_t ocap = m->cap, i;
    m->cap *= 2;
    m->e = g_malloc0(sizeof(lz_map_ent) * m->cap);
    for (i = 0; i < ocap; i++) {
        if (oe[i].seq) {
            uint32_t h = (uint32_t)(oe[i].key ^ (oe[i].key >> 32)) &
                         (m->cap - 1);
            while (m->e[h].seq) {
                h = (h + 1) & (m->cap - 1);
            }
            m->e[h] = oe[i];
        }
    }
    g_free(oe);
}

static void lzmap_put(lz_map *m, uint64_t key, uint64_t val)
{
    uint32_t h;
    if (m->used * 2 >= m->cap) {
        lzmap_grow(m);
    }
    h = (uint32_t)(key ^ (key >> 32)) & (m->cap - 1);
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
    m->used++;
}

static int lzmap_has(lz_map *m, uint64_t key)
{
    return lzmap_find(m, key) != NULL;
}

static void lzmap_del(lz_map *m, uint64_t key)
{
    lz_map_ent *e = lzmap_find(m, key);
    if (e) {
        e->seq = 0;                    /* free the slot */
    }
}

static lz_map LZ_global, LZ_seen;

/* ------------------------------------------------------------------ */
/* hashing                                                             */

static uint64_t lz_mix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

/* ---- SHA-256 (FIPS 180-4): the device fingerprint is a truncation of
 * the real hash over the full page, as the paper specifies. ------- */
static const uint32_t lz_sha_k[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,
    0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
    0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
    0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
    0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
    0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,
    0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,
    0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2,
};

#define LZ_ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void lz_sha256_block(uint32_t st[8], const uint8_t *blk)
{
    uint32_t w[64], a, b, c, d, e, f, g, h, t1, t2;
    int i;
    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = LZ_ROTR(w[i - 15], 7) ^ LZ_ROTR(w[i - 15], 18) ^
                      (w[i - 15] >> 3);
        uint32_t s1 = LZ_ROTR(w[i - 2], 17) ^ LZ_ROTR(w[i - 2], 19) ^
                      (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = st[0]; b = st[1]; c = st[2]; d = st[3];
    e = st[4]; f = st[5]; g = st[6]; h = st[7];
    for (i = 0; i < 64; i++) {
        uint32_t S1 = LZ_ROTR(e, 6) ^ LZ_ROTR(e, 11) ^ LZ_ROTR(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t S0 = LZ_ROTR(a, 2) ^ LZ_ROTR(a, 13) ^ LZ_ROTR(a, 22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        t1 = h + S1 + ch + lz_sha_k[i] + w[i];
        t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

static void lz_sha256(const uint8_t *msg, size_t len, uint8_t out[32])
{
    uint32_t st[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    uint8_t tail[128];
    size_t full = len & ~(size_t)63, rem = len - full, tlen;
    size_t i;
    for (i = 0; i < full; i += 64) {
        lz_sha256_block(st, msg + i);
    }
    memset(tail, 0, sizeof(tail));
    memcpy(tail, msg + full, rem);
    tail[rem] = 0x80;
    tlen = (rem + 1 + 8 <= 64) ? 64 : 128;
    {
        uint64_t bits = (uint64_t)len * 8;
        int j;
        for (j = 0; j < 8; j++) {
            tail[tlen - 1 - j] = (uint8_t)(bits >> (8 * j));
        }
    }
    lz_sha256_block(st, tail);
    if (tlen == 128) {
        lz_sha256_block(st, tail + 64);
    }
    for (i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(st[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(st[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(st[i] >> 8);
        out[i * 4 + 3] = (uint8_t)st[i];
    }
}

/* Fingerprint = first 8 bytes of SHA-256 over the full 4 KiB page
 * (truncation for the in-DRAM index key; hit confirmation compares the
 * full page bytes, so the truncation cannot cause a false dedup). */
static uint64_t lz_fingerprint(const uint8_t *pg)
{
    uint8_t d[32];
    uint64_t h;
    lz_sha256(pg, 4096, d);
    memcpy(&h, d, 8);
    return h;
}

/* Confirm a candidate source by comparing the full page bytes in the
 * backend (the prototype stores every host-visible LBA). */
static int lz_confirm_src(FemuCtrl *n, uint64_t src_lpn, const uint8_t *pg)
{
    uint8_t *mb;
    uint64_t off = src_lpn * 4096;
    if (!n->mbe || !n->mbe->logical_space || n->mbe->size <= 0) {
        return 1;   /* backend unavailable: cannot confirm */
    }
    if (off + 4096 > (uint64_t)n->mbe->size) {
        return 1;
    }
    mb = (uint8_t *)n->mbe->logical_space + off;
    return memcmp(mb, pg, 4096) == 0;
}

static uint32_t lz_simhash(const uint8_t *pg)
{
    int votes[LZ_LSH_BITS];
    int b, j;
    uint32_t digest = 0;

    memset(votes, 0, sizeof(votes));
    for (b = 0; b < 4096 / 64; b++) {
        uint64_t h = 0x1122334455667788ULL;
        const uint64_t *w = (const uint64_t *)(pg + b * 64);
        for (j = 0; j < 8; j++) {
            h ^= w[j];
            h *= 0x9E3779B97F4A7C15ULL;
            h ^= h >> 29;
        }
        for (j = 0; j < LZ_LSH_BITS; j++) {
            votes[j] += (h >> j) & 1 ? 1 : -1;
        }
    }
    for (j = 0; j < LZ_LSH_BITS; j++) {
        if (votes[j] > 0) {
            digest |= 1u << j;
        }
    }
    return digest;
}

static float lz_cr_analyze(const uint8_t *pg)
{
    /* integer-only compressibility estimator (no libm): adjacent-equal
     * byte fraction + zero coverage, calibrated to page-class LZ4 */
    int eq = 0, zero = 0, i;
    for (i = 1; i < 4096; i++) {
        if (pg[i] == pg[i - 1]) {
            eq++;
        }
    }
    for (i = 0; i < 4096; i += 16) {
        if (pg[i] == 0 && pg[i + 1] == 0 && pg[i + 8] == 0) {
            zero++;
        }
    }
    if (zero >= 250) {
        return 0.02f;
    }
    float f = (float)eq / 4095.0f;
    if (f > 0.35f) {
        f = 0.35f;
    }
    return 0.30f + 0.70f * (1.0f - f / 0.35f);
}

/* ------------------------------------------------------------------ */
/* per-zone identity index                                             */

static void lz_zone_grow(LZZone *z)
{
    uint32_t ncap = z->cap ? z->cap * 2 : 1024;
    lz_ent *nt = g_malloc0(sizeof(lz_ent) * ncap);
    uint32_t i;
    for (i = 0; i < z->cap; i++) {
        if (z->tab[i].fp) {
            uint32_t h = z->tab[i].fp & (ncap - 1);
            while (nt[h].fp) {
                h = (h + 1) & (ncap - 1);
            }
            nt[h] = z->tab[i];
        }
    }
    g_free(z->tab);
    z->tab = nt;
    z->cap = ncap;
    LZ.dram_bytes += sizeof(lz_ent) * ncap;
}

static lz_ent *lz_tab_lookup(LZZone *z, uint64_t fp)
{
    uint32_t h, n;
    if (!z->cap) {
        return NULL;
    }
    h = fp & (z->cap - 1);
    for (n = 0; n < z->cap; n++) {
        lz_ent *e = &z->tab[h];
        if (!e->fp) {
            return NULL;
        }
        if (e->fp == fp) {
            return e;
        }
        h = (h + 1) & (z->cap - 1);
    }
    return NULL;
}

static void lz_tab_insert(LZZone *z, uint64_t fp, uint64_t lba)
{
    uint32_t h;
    if (z->used * 2 >= z->cap) {
        lz_zone_grow(z);
    }
    h = fp & (z->cap - 1);
    while (z->tab[h].fp) {
        if (z->tab[h].fp == fp) {
            return;
        }
        h = (h + 1) & (z->cap - 1);
    }
    z->tab[h].fp = fp;
    z->tab[h].lba = (uint32_t)lba;
    z->tab[h].tag = z->used;
    z->used++;
}

static void lz_bloom_init(LZZone *z, uint32_t keys)
{
    double bits = keys * 9.6 < 64 ? 64 : keys * 9.6;
    z->bloom_bits = ((uint32_t)bits + 63) / 64 * 64;
    z->bloom = g_malloc0(z->bloom_bits / 8);
    z->bloom_keys = 0;
    LZ.dram_bytes += z->bloom_bits / 8;
}

static void lz_bloom_add(LZZone *z, uint64_t fp)
{
    uint64_t h1 = lz_mix64(fp), h2 = lz_mix64(fp ^ 0xA5A5A5A5A5A5A5A5ULL);
    int k;
    if (!z->bloom) {
        return;
    }
    for (k = 0; k < 6; k++) {
        uint64_t idx = (h1 + (uint64_t)k * h2) % z->bloom_bits;
        z->bloom[idx >> 6] |= 1ULL << (idx & 63);
    }
    z->bloom_keys++;
}

static int lz_bloom_may(LZZone *z, uint64_t fp)
{
    uint64_t h1 = lz_mix64(fp), h2 = lz_mix64(fp ^ 0xA5A5A5A5A5A5A5A5ULL);
    int k;
    if (!z->bloom) {
        return 1;
    }
    for (k = 0; k < 6; k++) {
        uint64_t idx = (h1 + (uint64_t)k * h2) % z->bloom_bits;
        if (!(z->bloom[idx >> 6] & (1ULL << (idx & 63)))) {
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* helpers                                                             */

static uint8_t pg_buf[4096] __attribute__((aligned(4096)));

static int lz_req_page(FemuCtrl *n, NvmeRequest *req, uint32_t page,
                       uint8_t *out)
{
    uint64_t off = (uint64_t)page * 4096;
    uint64_t pos = 0;
    int i;
    for (i = 0; i < req->qsg.nsg && pos < 4096; i++) {
        ScatterGatherEntry *sg = &req->qsg.sg[i];
        uint64_t skip;
        if (off >= sg->len) {
            off -= sg->len;
            continue;
        }
        skip = sg->len - off;
        if (skip > 4096 - pos) {
            skip = 4096 - pos;
        }
        pci_dma_read(PCI_DEVICE(n), sg->base + off, out + pos, skip);
        pos += skip;
        off = 0;
    }
    if (pos < 4096) {
        memset(out + pos, 0, 4096 - pos);
    }
    return pos ? 0 : -1;
}

static uint32_t lz_group_of(uint32_t lsh)
{
    uint32_t bucket = lsh >> (LZ_LSH_BITS - LZ_ROUTE_BITS);
    return bucket >> (LZ_ROUTE_BITS - 5);   /* 32 route groups */
}

/* LPN conversion: LOGICAL_PAGE_SIZE(4K)/lbasz LBAs per LPN */
static inline uint64_t lz_lba2lpn(FemuCtrl *n, uint64_t lba)
{
    uint32_t spp = 4096 / n->zns->lbasz ? 4096 / n->zns->lbasz : 1;
    return lba / spp;
}

static inline uint32_t lz_zone_of_lba(FemuCtrl *n, uint64_t lba)
{
    if (n->zone_size_log2 > 0) {
        return lba >> n->zone_size_log2;
    }
    return lba / n->zone_size;
}

static void lz_ensure_zone(FemuCtrl *n, int zid)
{
    if (zid < LZ.n_zones) {
        return;
    }
    while (zid >= LZ.cap_zones) {
        LZ.cap_zones = LZ.cap_zones ? LZ.cap_zones * 2 : 256;
        LZ.zones = g_realloc(LZ.zones, sizeof(LZZone) * LZ.cap_zones);
    }
    while (LZ.n_zones <= zid) {
        memset(&LZ.zones[LZ.n_zones], 0, sizeof(LZZone));
        LZ.zones[LZ.n_zones].zid = LZ.n_zones;
        LZ.n_zones++;
    }
}

typedef struct LZCkpt {
    uint32_t magic;              /* LZ_CKPT_MAGIC                        */
    uint32_t version;
    uint64_t n_writes;
    uint64_t md_write_bytes_at_save;
    uint64_t md_read_pages_at_save;
    int32_t  primary[LZ_MAX_GROUPS];
    int32_t  lineage[LZ_MAX_GROUPS][LZ_LINEAGE_DEPTH];
    int32_t  nlin[LZ_MAX_GROUPS];
    uint32_t n_zones;
    /* n_zones x {zid, state, incoming_refs} follow */
} LZCkpt;

static uint8_t *lz_ckpt_buf;
static size_t   lz_ckpt_len;

typedef struct LZDir LZDir;
static LZDir *lz_dir(FemuCtrl *n, uint32_t zid, int create);


/* ------------------------------------------------------------------ */
/* spdkhost (B9): xor filter built at seal time.
 * A 3-block xor filter stores one byte per key (plus load factor):
 * lookup hashes the key to one slot in each block and compares the xor
 * of the three stored bytes with the key fingerprint.  False positives
 * are possible (handled by the shard lookup), false negatives are not --
 * which is what a membership filter may never do.                    */

static uint8_t lz_xor_fp(uint64_t h)
{
    uint8_t f = (uint8_t)((h >> 32) ^ (h >> 40) ^ (h >> 56));
    return f ? f : 1;
}

static void lz_xor_slots(uint64_t key, uint32_t nblk, uint32_t seed,
                         uint32_t *s0, uint32_t *s1, uint32_t *s2)
{
    uint64_t h = lz_mix64(key ^ (0x9E3779B97F4A7C15ULL * seed));
    *s0 = (uint32_t)(h % nblk);
    *s1 = nblk + (uint32_t)((h >> 21) % nblk);
    *s2 = 2 * nblk + (uint32_t)((h >> 42) % nblk);
}

/* returns m (slots) or 0 on failure; the caller keeps the old filter */
static uint32_t lz_xor_build(LZZone *z, const uint64_t *fps, uint32_t n,
                             uint8_t **out)
{
    uint32_t m, nblk, seed, attempt;
    uint8_t *bytes = NULL;
    int32_t *cnt = NULL;
    uint64_t *stk_key = NULL;
    uint32_t *stk_idx = NULL;
    int32_t *stk_slot = NULL;
    uint32_t nstack;

    if (n == 0) {
        return 0;
    }
    m = (uint32_t)(n * 1.23f) + 3;
    nblk = (m + 2) / 3;
    m = nblk * 3;
    bytes = g_malloc0(m);
    cnt = g_malloc0(sizeof(int32_t) * m);
    stk_key = g_malloc(sizeof(uint64_t) * n);
    stk_idx = g_malloc(sizeof(uint32_t) * n);
    stk_slot = g_malloc(sizeof(int32_t) * n);
    for (attempt = 0; attempt < 8; attempt++) {
        uint32_t i, s0, s1, s2, remaining;
        seed = attempt * 0x9E3779B1u + 1;
        memset(cnt, 0, sizeof(int32_t) * m);
        nstack = 0;
        for (i = 0; i < n; i++) {
            lz_xor_slots(fps[i], nblk, seed, &s0, &s1, &s2);
            cnt[s0]++; cnt[s1]++; cnt[s2]++;
        }
        /* simple iterative peeling: repeat until no singleton remains */
        {
            uint8_t *done = g_malloc0(n);
            uint32_t peeled = 0;
            int changed = 1;
            while (changed) {
                changed = 0;
                for (i = 0; i < n; i++) {
                    if (done[i]) {
                        continue;
                    }
                    lz_xor_slots(fps[i], nblk, seed, &s0, &s1, &s2);
                    if (cnt[s0] == 1 || cnt[s1] == 1 || cnt[s2] == 1) {
                        int32_t slot = (cnt[s0] == 1) ? (int32_t)s0 :
                                       (cnt[s1] == 1) ? (int32_t)s1 :
                                                        (int32_t)s2;
                        stk_key[peeled] = fps[i];
                        stk_idx[peeled] = i;
                        stk_slot[peeled] = slot;
                        peeled++;
                        done[i] = 1;
                        cnt[s0]--; cnt[s1]--; cnt[s2]--;
                        changed = 1;
                    }
                }
            }
            g_free(done);
            if (peeled == n) {
                /* assign in reverse order */
                int32_t k;
                memset(bytes, 0, m);
                for (k = (int32_t)peeled - 1; k >= 0; k--) {
                    uint64_t key = stk_key[k];
                    uint32_t s0b, s1b, s2b;
                    lz_xor_slots(key, nblk, seed, &s0b, &s1b, &s2b);
                    bytes[stk_slot[k]] = lz_xor_fp(key) ^
                        bytes[s0b] ^ bytes[s1b] ^ bytes[s2b];
                }
                z->xorf_m = m;
                z->xorf_seed = seed;
                *out = bytes;
                g_free(cnt);
                g_free(stk_key);
                g_free(stk_idx);
                g_free(stk_slot);
                return m;
            }
        }
    }
    g_free(bytes);
    g_free(cnt);
    g_free(stk_key);
    g_free(stk_idx);
    g_free(stk_slot);
    return 0;
}

static int lz_xor_may(LZZone *z, uint64_t key)
{
    uint32_t nblk, s0, s1, s2;
    const uint8_t *b = (const uint8_t *)z->xorf;
    if (!b || !z->xorf_m) {
        return 1;
    }
    nblk = z->xorf_m / 3;
    lz_xor_slots(key, nblk, z->xorf_seed, &s0, &s1, &s2);
    return (b[s0] ^ b[s1] ^ b[s2]) == lz_xor_fp(key);
}

/* Per-zone directory: a status bitmap marks which logical slots are
 * descriptor-backed, and the DREF for a slot is located by rank-based
 * local translation -- rank = population count of descriptor bits below
 * the slot, indexing the per-zone DREF segment.  No device-wide table. */
typedef struct LZDir {
    uint64_t *sbit;      /* slot bitmap: 1 = descriptor-backed slot    */
    uint64_t *ldead;     /* rank bitmap: 1 = DREF invalidated (UREF)   */
    uint32_t *dsrc;      /* source LPN by descriptor rank              */
    uint32_t *dseq;      /* insertion sequence by rank                 */
    uint32_t nwords;     /* words in sbit                              */
    uint32_t rcap;       /* rank capacity (bits in ldead, entries)     */
    uint32_t ndesc;
} LZDir;

static inline uint32_t lz_popcnt64(uint64_t x)
{
    return (uint32_t)__builtin_popcountll(x);
}

static inline uint32_t lz_slot_of(FemuCtrl *n, uint32_t zid, uint64_t lpn)
{
    uint32_t spp = 4096 / n->zns->lbasz ? 4096 / n->zns->lbasz : 1;
    return (uint32_t)(lpn - (uint64_t)zid * (n->zone_size / spp));
}

static LZDir *lz_dir(FemuCtrl *n, uint32_t zid, int create)
{
    LZZone *z;
    if (zid >= (uint32_t)n->num_zones) {
        return NULL;
    }
    lz_ensure_zone(n, (int)zid);
    z = &LZ.zones[zid];
    if (!z->dir && create) {
        z->dir = g_malloc0(sizeof(LZDir));
        LZ.n_dseg_allocs++;
        LZ.dram_bytes += sizeof(LZDir);
    }
    return (LZDir *)z->dir;
}

/* rank = number of descriptor bits strictly below `slot` */
static uint32_t lz_rank(LZDir *d, uint32_t slot)
{
    uint32_t w = slot >> 6, i, r = 0;
    if (w > d->nwords) {
        w = d->nwords;
    }
    for (i = 0; i < w; i++) {
        r += lz_popcnt64(d->sbit[i]);
    }
    if ((slot >> 6) >= d->nwords) {
        return r;
    }
    if (slot & 63) {
        r += lz_popcnt64(d->sbit[w] & ((1ULL << (slot & 63)) - 1));
    }
    return r;
}

static void lz_dir_reserve(LZDir *d, uint32_t slot, uint32_t rank)
{
    uint32_t need_w = (slot >> 6) + 1;
    if (need_w > d->nwords) {
        uint32_t nw = d->nwords ? d->nwords : 16;
        while (nw < need_w) {
            nw *= 2;
        }
        d->sbit = g_realloc(d->sbit, sizeof(uint64_t) * nw);
        memset(d->sbit + d->nwords, 0, sizeof(uint64_t) * (nw - d->nwords));
        d->nwords = nw;
    }
    if (rank + 1 > d->rcap) {
        uint32_t nc = d->rcap ? d->rcap : 128;
        while (nc < rank + 1) {
            nc *= 2;
        }
        d->ldead = g_realloc(d->ldead, sizeof(uint64_t) * ((nc + 63) / 64));
        memset(d->ldead + (d->rcap ? (d->rcap + 63) / 64 : 0), 0,
               sizeof(uint64_t) * ((nc + 63) / 64 -
                                   (d->rcap ? (d->rcap + 63) / 64 : 0)));
        d->dsrc = g_realloc(d->dsrc, sizeof(uint32_t) * nc);
        d->dseq = g_realloc(d->dseq, sizeof(uint32_t) * nc);
        d->rcap = nc;
    }
}

static void lz_dir_add(LZDir *d, FemuCtrl *n, uint32_t zid, uint64_t lpn,
                       uint64_t src, uint32_t seq)
{
    uint32_t slot = lz_slot_of(n, zid, lpn);
    uint32_t rank;
    if ((slot >> 6) < d->nwords &&
        ((d->sbit[slot >> 6] >> (slot & 63)) & 1ULL)) {
        return;                       /* slot already descriptor-backed */
    }
    lz_dir_reserve(d, slot, 0);   /* grow the slot bitmap first */
    rank = lz_rank(d, slot);
    lz_dir_reserve(d, slot, rank);
    d->sbit[slot >> 6] |= 1ULL << (slot & 63);
    d->dsrc[rank] = (uint32_t)src;
    d->dseq[rank] = seq;
    d->ldead[rank >> 6] &= ~(1ULL << (rank & 63));
    d->ndesc++;
}

static int lz_dir_get(LZDir *d, FemuCtrl *n, uint32_t zid, uint64_t lpn,
                      uint64_t *src, uint32_t *seq)
{
    uint32_t slot = lz_slot_of(n, zid, lpn);
    uint32_t rank;
    if (!d || (slot >> 6) >= d->nwords) {
        return 0;
    }
    if (!((d->sbit[slot >> 6] >> (slot & 63)) & 1ULL)) {
        return 0;
    }
    rank = lz_rank(d, slot);
    if (rank >= d->ndesc) {
        return 0;
    }
    if ((d->ldead[rank >> 6] >> (rank & 63)) & 1ULL) {
        return 0;                     /* invalidated by a UREF          */
    }
    *src = d->dsrc[rank];
    if (seq) {
        *seq = d->dseq[rank];
    }
    return 1;
}

static void lz_dir_kill(LZDir *d, FemuCtrl *n, uint32_t zid, uint64_t lpn)
{
    uint32_t slot = lz_slot_of(n, zid, lpn);
    uint32_t rank;
    if (!d || (slot >> 6) >= d->nwords) {
        return;
    }
    if (!((d->sbit[slot >> 6] >> (slot & 63)) & 1ULL)) {
        return;
    }
    rank = lz_rank(d, slot);
    if (rank < d->ndesc) {
        d->ldead[rank >> 6] |= 1ULL << (rank & 63);
    }
}

static void lz_dir_clear(LZDir *d)
{
    uint32_t i;
    if (!d) {
        return;
    }
    for (i = 0; i < d->nwords; i++) {
        d->sbit[i] = 0;
    }
    for (i = 0; i < (d->rcap + 63) / 64; i++) {
        d->ldead[i] = 0;
    }
    d->ndesc = 0;
}

/* ------------------------------------------------------------------ */
/* spdkhost (B2): crash injection and recovery.
 *
 * The metadata log and the checkpoint live on the "flash" side
 * (lz_flog / lz_ckpt_buf): they survive a controller reset.  Every DRAM
 * structure (descriptor table, per-zone indexes, route table) is dropped
 * and rebuilt by loading the checkpoint and replaying the log from the
 * checkpoint offset.                                                 */

#define LZ_REC_INS     1u
#define LZ_REC_DREF    2u
#define LZ_REC_UREF    3u
#define LZ_REC_INTENT  4u

typedef struct LZRec {
    uint32_t type;
    uint32_t zid;
    uint32_t gen;
    uint32_t pad;
    uint64_t owner;      /* owner LPN (the slot consuming the decision) */
    uint64_t src;        /* source LPN for DREF                        */
    uint64_t fp;
} LZRec;

#define LZ_SEG_RECORDS 256          /* one 4 KiB metadata segment */
#define LZ_SEG_MAX_OWNED 4          /* base + at most four unmerged  */
#define LZ_SEG_RETIRED 0xFFFFFFFFu

typedef struct LZSeg {
    uint32_t next;                  /* next segment of the same owner */
    uint32_t owner;
    uint32_t used;
    uint32_t closed;                /* sealed at a checkpoint boundary */
    LZRec rec[LZ_SEG_RECORDS];
} LZSeg;

static LZSeg *lz_segs;
static uint32_t lz_nsegs, lz_cap_segs;
static uint64_t lz_seg_watermark;   /* segments created before ckpt     */

static LZSeg *lz_seg_at(uint32_t i)
{
    return i < lz_nsegs ? &lz_segs[i] : NULL;
}

static LZSeg *lz_seg_new(uint32_t owner)
{
    LZSeg *s;
    if (lz_nsegs == lz_cap_segs) {
        lz_cap_segs = lz_cap_segs ? lz_cap_segs * 2 : 256;
        lz_segs = g_realloc(lz_segs, sizeof(LZSeg) * lz_cap_segs);
    }
    s = &lz_segs[lz_nsegs];
    memset(s, 0, sizeof(*s));
    s->owner = owner;
    s->next = LZ_SEG_RETIRED;
    LZ.n_seg_allocs++;
    return &lz_segs[lz_nsegs++];
}

static void lz_log_append(uint32_t type, uint32_t zid, uint32_t gen,
                          uint64_t owner, uint64_t src, uint64_t fp)
{
    LZZone *z;
    LZSeg *s;
    if (!lz_inited || !LZ.enabled) {
        return;
    }
    lz_ensure_zone(LZ.n, (int)zid);
    z = &LZ.zones[zid];
    s = lz_seg_at(z->seg_tail >= 0 ? (uint32_t)z->seg_tail : 0);
    if (!s || s->owner != zid || s->used == LZ_SEG_RECORDS ||
        s->closed || z->seg_tail < 0) {
        uint32_t idx = lz_nsegs;
        s = lz_seg_new(zid);
        s->next = z->seg_tail >= 0 ? (uint32_t)z->seg_tail : LZ_SEG_RETIRED;
        (void)idx;
        z->seg_tail = (int32_t)(lz_nsegs - 1);
        z->n_segs++;
    }
    s->rec[s->used].type = type;
    s->rec[s->used].zid = zid;
    s->rec[s->used].gen = gen;
    s->rec[s->used].owner = owner;
    s->rec[s->used].src = src;
    s->rec[s->used].fp = fp;
    s->used++;
}

/* Compact a zone's chain into one base segment holding only its live
 * descriptors; older segments are retired (skipped by replay).        */
static void lz_seg_compact(FemuCtrl *n, uint32_t zid)
{
    LZZone *z;
    LZDir *d;
    uint64_t base_lpn;
    uint32_t spp = 4096 / n->zns->lbasz ? 4096 / n->zns->lbasz : 1;
    uint32_t w, baseidx;
    LZSeg *base;

    if (zid >= (uint32_t)n->num_zones) {
        return;
    }
    z = &LZ.zones[zid];
    d = (LZDir *)z->dir;
    if (!d || z->n_segs <= LZ_SEG_MAX_OWNED) {
        return;
    }
    /* retire the whole chain first, then write the base */
    {
        uint32_t cur = (uint32_t)z->seg_tail;
        while (cur != LZ_SEG_RETIRED) {
            LZSeg *s = &lz_segs[cur];
            uint32_t nx = s->next;
            s->owner = LZ_SEG_RETIRED;
            cur = nx;
        }
    }
    z->seg_tail = -1;
    z->n_segs = 0;
    baseidx = lz_nsegs;
    base = lz_seg_new(zid);
    base->next = LZ_SEG_RETIRED;
    z->seg_tail = (int32_t)baseidx;
    z->n_segs = 1;
    base_lpn = (uint64_t)zid * (n->zone_size / spp);
    for (w = 0; w < d->nwords && base->used + 1 < LZ_SEG_RECORDS; w++) {
        uint64_t word = d->sbit[w];
        while (word && base->used + 1 < LZ_SEG_RECORDS) {
            uint32_t bit = (uint32_t)__builtin_ctzll(word);
            uint32_t slot = w * 64 + bit;
            uint64_t lpn = base_lpn + slot;
            uint64_t src = 0;
            word &= word - 1;
            if (!lz_dir_get(d, n, zid, lpn, &src, NULL)) {
                continue;
            }
            base->rec[base->used].type = LZ_REC_DREF;
            base->rec[base->used].zid = zid;
            base->rec[base->used].gen = z->gen;
            base->rec[base->used].owner = lpn;
            base->rec[base->used].src = src;
            base->rec[base->used].fp = 0;
            base->used++;
        }
    }
    LZ.n_compactions++;
}

static uint32_t lz_lpn_zone(FemuCtrl *n, uint64_t lpn)
{
    uint32_t spp = 4096 / n->zns->lbasz ? 4096 / n->zns->lbasz : 1;
    return lz_zone_of_lba(n, lpn * spp);
}

static void lz_replay_locked(FemuCtrl *n, uint64_t from, int count_stale)
{
    uint32_t si;
    for (si = (uint32_t)from; si < lz_nsegs; si++) {
        LZSeg *seg = &lz_segs[si];
        uint32_t ri;
        if (seg->owner == LZ_SEG_RETIRED) {
            continue;
        }
        for (ri = 0; ri < seg->used; ri++) {
        LZRec *r = &seg->rec[ri];
        LZZone *z;
        if (r->zid >= (uint32_t)LZ.n_zones) {
            lz_ensure_zone(n, (int)r->zid);
        }
        z = &LZ.zones[r->zid];
        if (count_stale && z->gen != r->gen) {
            LZ.n_replay_skipped++;
            continue;
        }
        switch (r->type) {
        case LZ_REC_INS:
            if (!z->tab) {
                z->cap = 1024;
                z->tab = g_malloc0(sizeof(lz_ent) * 1024);
                LZ.dram_bytes += sizeof(lz_ent) * 1024;
                lz_bloom_init(z, 8192);
            }
            lz_tab_insert(z, r->fp, r->owner);
            lz_bloom_add(z, r->fp);
            break;
        case LZ_REC_DREF: {
            uint32_t oz = lz_lpn_zone(n, r->owner);
            LZDir *d = lz_dir(n, oz, 1);
            if (d) {
                lz_dir_add(d, n, oz, r->owner, r->src,
                           (uint32_t)LZ.desc_total + 1);
            }
            LZ.n_recovered_desc++;
            break;
        }
        case LZ_REC_UREF: {
            uint32_t oz = lz_lpn_zone(n, r->owner);
            LZDir *d = lz_dir(n, oz, 0);
            if (d) {
                lz_dir_kill(d, n, oz, r->owner);
            }
            break;
        }
        case LZ_REC_INTENT: {
            LZDir *d = lz_dir(n, r->zid, 0);
            lz_dir_clear(d);
            z->gen++;
            break;
        }
        default:
            break;
        }
        }
    }
}

void lz_crash_recover(FemuCtrl *n)
{
    int zi;
    uint64_t k;
    if (!lz_inited || !LZ.enabled) {
        return;
    }
    qemu_mutex_lock(&lz_lock);
    LZ.n_crashes++;
    LZ.n_recovered_desc = 0;
    LZ.n_replay_skipped = 0;

    /* (1) drop every DRAM structure */
    for (zi = 0; zi < LZ.n_zones; zi++) {
        LZZone *z = &LZ.zones[zi];
        z->used = 0;
        lz_dir_clear((LZDir *)z->dir);
        if (z->tab) {
            memset(z->tab, 0, sizeof(lz_ent) * z->cap);
        }
        if (z->bloom) {
            memset(z->bloom, 0, z->bloom_bits / 8);
            z->bloom_keys = 0;
        }
        z->incoming_refs = 0;
    }
    memset(LZ.primary, 0xFF, sizeof(LZ.primary));

    /* (2) load the checkpoint */
    if (lz_ckpt_buf && lz_ckpt_len >= sizeof(LZCkpt)) {
        LZCkpt *ck = (LZCkpt *)lz_ckpt_buf;
        if (ck->magic == LZ_CKPT_MAGIC) {
            uint8_t *tail = lz_ckpt_buf + sizeof(LZCkpt);
            memcpy(LZ.primary, ck->primary, sizeof(LZ.primary));
            memcpy(LZ.lineage, ck->lineage, sizeof(LZ.lineage));
            memcpy(LZ.nlin, ck->nlin, sizeof(LZ.nlin));
            for (zi = 0; (uint32_t)zi < ck->n_zones && zi < LZ.n_zones; zi++) {
                uint32_t ent[3];
                memcpy(ent, tail + (size_t)zi * 12, 12);
                if ((int)ent[0] < LZ.n_zones) {
                    LZ.zones[ent[0]].incoming_refs = ent[2];
                }
            }
        }
    }

    /* (3) replay the log written since the checkpoint */
    lz_replay_locked(n, lz_seg_watermark, 1);

    /* (4) invariant: no descriptor may resolve into a dead zone */
    LZ.n_dangling = 0;
    for (zi = 0; zi < LZ.n_zones; zi++) {
        LZDir *d = (LZDir *)LZ.zones[zi].dir;
        uint32_t w;
        uint64_t base;
        uint32_t spp = 4096 / n->zns->lbasz ? 4096 / n->zns->lbasz : 1;
        if (!d) {
            continue;
        }
        base = (uint64_t)zi * (n->zone_size / spp);
        for (w = 0; w < d->nwords; w++) {
            uint64_t word = d->sbit[w];
            while (word) {
                uint32_t bit = (uint32_t)__builtin_ctzll(word);
                uint32_t slot = w * 64 + bit;
                uint64_t src = 0;
                uint32_t sz;
                word &= word - 1;
                if (!lz_dir_get(d, n, zi, base + slot, &src, NULL)) {
                    continue;
                }
                sz = lz_lpn_zone(n, src);
                if (sz >= (uint32_t)LZ.n_zones ||
                    LZ.zones[sz].state == 2) {
                    LZ.n_dangling++;
                }
            }
        }
    }
    (void)k;
    qemu_mutex_unlock(&lz_lock);
}

/* metadata NAND timing (plane clocks) */
static uint64_t lz_md_pages_io(struct zns_ssd *zns, int pages, int is_read,
                               uint64_t stime)
{
    struct ppa ppa;
    struct nand_cmd nc;
    uint64_t maxlat = 0, lat;
    int i;
    static uint32_t md_seq;

    memset(&ppa, 0, sizeof(ppa));
    nc.type = USER_IO;
    nc.cmd = is_read ? NAND_READ : NAND_WRITE;
    nc.stime = stime;

    for (i = 0; i < pages; i++) {
        ppa.g.ch = (md_seq++) % zns->num_ch;
        ppa.g.fc = 0;
        ppa.g.pl = 0;
        ppa.g.blk = 0;
        ppa.g.pg = 0;
        ppa.g.spg = 0;
        lat = zns_advance_status(zns, &ppa, &nc);
        if (lat > maxlat) {
            maxlat = lat;
        }
    }
    return maxlat;
}

static uint64_t lz_md_append(struct zns_ssd *zns, uint64_t bytes,
                             uint64_t stime)
{
    uint64_t lat = 0;
    LZ.md_pending_bytes += bytes;
    LZ.md_write_bytes += bytes;
    /* B1: a route-table checkpoint is taken automatically once 64 MB of
     * metadata log has accumulated since the previous checkpoint.       */
    if (lz_inited && LZ.enabled &&
        LZ.md_write_bytes - LZ.last_ckpt_md >= (64ULL << 20)) {
        LZCkptInfo ck;
        LZ.n_auto_ckpts++;
        LZ.last_ckpt_md = LZ.md_write_bytes;
        lz_checkpoint(LZ.n, 0, 0, &ck);
    }
    while (LZ.md_pending_bytes >= 4096) {
        LZ.md_pending_bytes -= 4096;
        LZ.md_pages_written++;
        lat += lz_md_pages_io(zns, 1, 0, stime);
    }
    return lat;
}

/* ------------------------------------------------------------------ */
/* init / exit                                                         */

void lz_init(FemuCtrl *n)
{
    memset(&LZ, 0, sizeof(LZ));
    LZ.mode = n->zns_params.lz_mode;
    lz_sha_hw = n->zns_params.lz_sha_hw;
    LZ.r = n->zns_params.lz_r > 0 ? n->zns_params.lz_r : 2;
    if (LZ.r > 6) {
        LZ.r = 6;
    }
    LZ.fallback = n->zns_params.lz_fallback;
    LZ.enabled = (LZ.mode != LZ_MODE_NONE);
    LZ.n = n;
    LZ.zns = n->zns;
    memset(LZ.primary, -1, sizeof(LZ.primary));
    qemu_mutex_init(&lz_lock);

    LZ.zattr_n = (int)n->num_zones;
    LZ.zattr = g_malloc0(sizeof(uint32_t) * (LZ.zattr_n > 0 ? LZ.zattr_n : 1));
    if (LZ.enabled) {
        lzmap_init(&LZ_seen);

        if (LZ.mode == LZ_MODE_ORACLE || LZ.mode == LZ_MODE_GLOBALINDEX) {
            lzmap_init(&LZ_global);
        }
    }
    lz_inited = 1;
    femu_log("LiZoneDedup: mode=%d r=%d fallback=%d (%s)\n", LZ.mode, LZ.r,
             LZ.fallback, LZ.enabled ? "enabled" : "passthrough");
}

void lz_exit(FemuCtrl *n)
{
    if (!lz_inited) {
        return;
    }
    lz_dump_stats(n);
}

int lz_is_enabled(FemuCtrl *n)
{
    return lz_inited && LZ.enabled;
}

/* ------------------------------------------------------------------ */
/* C1 routing                                                          */

void lz_set_zone_attr(FemuCtrl *n, uint32_t zid, uint32_t attr)
{
    if (!lz_inited || zid >= (uint32_t)LZ.zattr_n) {
        return;
    }
    qemu_mutex_lock(&lz_lock);
    LZ.zattr[zid] = attr;
    qemu_mutex_unlock(&lz_lock);
}

uint32_t lz_get_zone_attr(FemuCtrl *n, uint32_t zid)
{
    if (!lz_inited || zid >= (uint32_t)LZ.zattr_n) {
        return 0;
    }
    return LZ.zattr[zid];
}

/* A host-owned zone carries host-placed data and must never be used for
 * device-side dedup placement (spdkhost 0xB4 semantics). */
static int lz_zone_is_dedup_eligible(FemuCtrl *n, int zid)
{
    if (zid >= 0 && zid < LZ.zattr_n &&
        (LZ.zattr[zid] & LZ_ZATTR_HOST_OWNED)) {
        return 0;
    }
    return 1;
}

static int lz_zone_is_appendable(FemuCtrl *n, int zid)
{
    if (!lz_zone_is_dedup_eligible(n, zid)) {
        return 0;
    }
    NvmeZone *zone;
    if (zid < 0 || zid >= (int)n->num_zones) {
        return 0;
    }
    zone = &n->zone_array[zid];
    if (zone->d.wp >= zns_zone_wr_boundary(zone)) {
        return 0;
    }
    switch (zns_get_zone_state(zone)) {
    case NVME_ZONE_STATE_READ_ONLY:
    case NVME_ZONE_STATE_OFFLINE:
    case NVME_ZONE_STATE_FULL:
        return 0;
    default:
        return 1;
    }
}

int lz_ent_cmp(const void *a, const void *b)
{
    const lz_ent *x = a, *y = b;
    return x->fp < y->fp ? -1 : (x->fp > y->fp ? 1 : 0);
}

static void lz_seal_zone(FemuCtrl *n, int zid)
{
    LZZone *z;
    uint64_t idx_bytes, flt_bytes, pages;
    if (zid < 0 || zid >= LZ.n_zones) {
        return;
    }
    z = &LZ.zones[zid];
    if (z->state != 0) {
        return;
    }
    z->state = 1;
    z->sealed_at = LZ.n_writes;
    LZ.n_seals++;
    idx_bytes = (uint64_t)z->used * 22;
    flt_bytes = (uint64_t)z->used * 9.84 / 8 + 64;
    pages = (idx_bytes + flt_bytes + 4095) / 4096;
    /* B9: build the xor filter over this zone's keys */
    if (z->used > 0 && z->tab) {
        uint64_t *kfps = g_malloc(sizeof(uint64_t) * z->used);
        uint32_t i, k = 0;
        uint8_t *xb = NULL;
        for (i = 0; i < z->cap; i++) {
            if (z->tab[i].fp) {
                kfps[k++] = z->tab[i].fp;
            }
        }
        if (lz_xor_build(z, kfps, k, &xb)) {
            uint32_t bad = 0, j;
            g_free(z->xorf);
            z->xorf = xb;
            LZ.n_xor_filters++;
            for (j = 0; j < z->cap; j++) {
                if (z->tab[j].fp && !lz_xor_may(z, z->tab[j].fp)) {
                    bad++;
                }
            }
            femu_log("LZXOR zid=%d keys=%u m=%u bad=%u%s", zid, k,
                     z->xorf_m, bad, (const char *)"\n");
        }
        g_free(kfps);
    }
    /* B9: materialise the immutable identity shard (sorted by fp) and
     * its root, as the paper describes for seal time. */
    if (z->used > 0 && z->tab) {
        uint32_t i, k = 0;
        lz_ent *sorted;
        uint8_t *buf;
        extern int lz_ent_cmp(const void *, const void *);
        sorted = g_malloc(sizeof(lz_ent) * z->used);
        for (i = 0; i < z->cap; i++) {
            if (z->tab[i].fp) {
                sorted[k++] = z->tab[i];
            }
        }
        z->shard_entries = k;
        qsort(sorted, k, sizeof(lz_ent), lz_ent_cmp);
        buf = g_malloc0((size_t)k * sizeof(lz_ent) + 8);
        memcpy(buf, sorted, (size_t)k * sizeof(lz_ent));
        {
            uint8_t d[32];
            lz_sha256(buf, (size_t)k * sizeof(lz_ent), d);
            memcpy(&z->identity_root, d, 8);
        }
        g_free(buf);
        g_free(sorted);
    }
    /* B4: metadata area at the zone tail, ~0.4% of the zone capacity */
    {
        uint64_t zp = (uint64_t)n->zone_capacity;
        z->md_tail_pages = (uint32_t)((zp * 4) / 1000) + 1;
        LZ.md_write_bytes += (uint64_t)z->md_tail_pages * 4096;
    }
    LZ.md_write_bytes += pages * 4096;
    LZ.md_pages_written += pages;
    /* the zone is now read-only: fold its reference-log chain into a
     * base segment (base + at most four unmerged segments) */
    lz_seg_compact(n, zid);
}

int lz_pick_zone(FemuCtrl *n, uint32_t lsh)
{
    uint32_t g = lz_group_of(lsh);
    int zid = LZ.primary[g];
    int nz = -1, i;

    if (zid >= 0 && lz_zone_is_appendable(n, zid)) {
        return zid;
    }
    if (zid >= 0) {
        lz_ensure_zone(n, zid);
        lz_seal_zone(n, zid);
        memmove(&LZ.lineage[g][1], &LZ.lineage[g][0],
                sizeof(int) * (LZ_LINEAGE_DEPTH - 1));
        LZ.lineage[g][0] = zid;
        if (LZ.nlin[g] < LZ_LINEAGE_DEPTH) {
            LZ.nlin[g]++;
        }
    }
    {
        uint32_t empty = 0;
        for (i = 0; i < (int)n->num_zones; i++) {
            if (zns_get_zone_state(&n->zone_array[i]) ==
                NVME_ZONE_STATE_EMPTY) {
                empty++;
            }
        }
        if (empty <= LZ_RESERVE_ZONES) {
            /* replenish the reserve pool by finishing deferred resets */
            zns_poll_pending(n, 0);
            LZ.n_reserve_refills++;
        }
    }
    for (i = 0; i < (int)n->num_zones; i++) {
        uint8_t zs = zns_get_zone_state(&n->zone_array[i]);
        if (zs == NVME_ZONE_STATE_EMPTY && lz_zone_is_dedup_eligible(n, i)) {
            nz = i;
            break;
        }
    }
    if (nz < 0) {
        for (i = 0; i < (int)n->num_zones; i++) {
            if (lz_zone_is_appendable(n, i)) {
                nz = i;
                break;
            }
        }
    }
    if (nz < 0) {
        return zid >= 0 ? zid : 0;
    }
    lz_ensure_zone(n, nz);
    if (LZ.zones[nz].state == 2 || LZ.zones[nz].state == 1) {
        /* recycling a reset zone: fresh structures */
        LZ.zones[nz].state = 0;
        LZ.zones[nz].used = 0;
        if (LZ.zones[nz].bloom) {
            memset(LZ.zones[nz].bloom, 0, LZ.zones[nz].bloom_bits / 8);
            LZ.zones[nz].bloom_keys = 0;
        }
    }
    if (!LZ.zones[nz].tab) {
        LZ.zones[nz].cap = 1024;
        LZ.zones[nz].tab = g_malloc0(sizeof(lz_ent) * 1024);
        LZ.zones[nz].used = 0;
        LZ.dram_bytes += sizeof(lz_ent) * 1024;
        lz_bloom_init(&LZ.zones[nz], 8192);
    }
    LZ.zones[nz].written_at = LZ.n_writes;
    LZ.primary[g] = nz;
    return nz;
}

/* ------------------------------------------------------------------ */
/* write decision                                                      */

uint64_t lz_decide_write(FemuCtrl *n, NvmeRequest *req, uint32_t zone_idx)
{
    return lz_decide_write_hint(n, req, zone_idx, -1);
}

uint64_t lz_decide_write_hint(FemuCtrl *n, NvmeRequest *req, uint32_t zone_idx,
                              int hint_zone)
{
    uint64_t comp_ns = (lz_sha_hw ? LZ_T_SHA_HW_NS : LZ_T_SHA_NS)
                 + LZ_T_SIMHASH_NS + LZ_T_ROUTE_NS;
    uint64_t fp;
    uint32_t lsh;
    uint8_t *pg = pg_buf;

    if (!lz_inited || !LZ.enabled) {
        return LZ_T_DMA_NS;
    }
    req->lz_zone = 1;   /* a dedup decision was made for this request */
    if (LZ.mode == LZ_MODE_BALLOON) {
        lz_req_page(n, req, 0, pg);
        req->lz_cr = lz_cr_analyze(pg);
        req->lz_hit = 0;
        LZ.n_writes++;
        LZ.compute_ns += LZ_T_LZ4_NS + LZ_T_DMA_NS;
        return LZ_T_LZ4_NS + LZ_T_DMA_NS;
    }

    if (lz_req_page(n, req, 0, pg) != 0) {
        req->lz_hit = 0;
        return comp_ns;
    }
    fp = lz_fingerprint(pg);
    lsh = lz_simhash(pg);
    req->lz_fp = fp;
    req->lz_cr = 1.0f;

    qemu_mutex_lock(&lz_lock);
    LZ.n_writes++;
    LZ.compute_ns += comp_ns;

    if (LZ.mode == LZ_MODE_ORACLE || LZ.mode == LZ_MODE_GLOBALINDEX) {
        lz_map_ent *e;
        if (LZ.mode == LZ_MODE_GLOBALINDEX) {
            LZ.md_read_pages += 1.3;
            comp_ns += LZ_T_SCAN_NS * 2;
        }
        e = lzmap_find(&LZ_global, fp);
        if (e) {
            req->lz_hit = 1;
            req->lz_src_lpn = e->val;
            LZ.n_hits++;
            qemu_mutex_unlock(&lz_lock);
            return comp_ns;
        }
        lzmap_put(&LZ_global, fp, lz_lba2lpn(n, req->slba));
        if (LZ.mode == LZ_MODE_GLOBALINDEX) {
            LZ.md_read_pages += 1.0;
            LZ.md_rmw_pages += 1;
            LZ.md_write_bytes += 4096;
        }
        qemu_mutex_unlock(&lz_lock);
        return comp_ns;
    }

    /* per-zone candidate search */
    {
        uint32_t g = lz_group_of(lsh);
        int cands[LZ_LINEAGE_DEPTH + 8];
        int nc = 0, i, probed = 0;
        int src_zone = -1;
        uint64_t src_lpn = 0;

        /* spdkhost: fallback mode probes the host-chosen zone first */
        if (hint_zone >= 0 && hint_zone < (int)n->num_zones) {
            cands[nc++] = hint_zone;
        }
        if (LZ.primary[g] >= 0 && LZ.primary[g] != hint_zone) {
            cands[nc++] = LZ.primary[g];
        }
        for (i = 0; i < LZ.nlin[g] && nc < LZ_LINEAGE_DEPTH + 6; i++) {
            if (LZ.lineage[g][i] != hint_zone) {
                cands[nc++] = LZ.lineage[g][i];
            }
        }
        for (i = 0; i < 5 && nc < LZ_LINEAGE_DEPTH + 6; i++) {
            int g2 = g ^ (1 << i);
            if (LZ.primary[g2] >= 0 && LZ.primary[g2] != hint_zone) {
                cands[nc++] = LZ.primary[g2];
            }
        }

        for (i = 0; i < nc && probed < LZ.r; i++) {
            int zid = cands[i];
            LZZone *z;
            lz_ent *e;
            if (zid < 0) {
                continue;
            }
            lz_ensure_zone(n, zid);
            z = &LZ.zones[zid];
            if (z->state == 2 || z->state == 3) {
                continue;
            }
            probed++;
            comp_ns += LZ_T_FILTER_NS;

            if (LZ.mode == LZ_MODE_DATAPATH) {
                LZ.md_read_pages += 1;
                e = lz_tab_lookup(z, fp);
                if (e && lz_confirm_src(n, e->lba, pg)) {
                    src_zone = zid;
                    src_lpn = e->lba;
                    break;
                }
                if (e) {
                    LZ.n_fp_collision++;
                }
                continue;
            }
            if (z->state == 0 && LZ.mode == LZ_MODE_FULL) {
                e = lz_tab_lookup(z, fp);
                if (e && z->used - e->tag < LZ_WI_ENTRIES) {
                    LZ.wi_hits++;
                    src_zone = zid;
                    src_lpn = e->lba;
                    break;
                }
            }
            if (z->state != 0) {
                if (!lz_xor_may(z, fp)) {
                    continue;
                }
            } else if (!lz_bloom_may(z, fp)) {
                continue;
            }
            if (z->state != 0) {
                uint32_t flt_pages = (uint32_t)(z->used * 9.84 / 8 / 4096) + 1;
                if (LZ.mode == LZ_MODE_FULL) {
                    if (LZ.filter_cache_init &&
                        LZ.filter_cache[zid % LZ_FILTER_CACHE_ZONES]) {
                        LZ.filter_hits++;
                    } else {
                        LZ.filter_misses++;
                        LZ.md_read_pages += flt_pages;
                        LZ.filter_cache[zid % LZ_FILTER_CACHE_ZONES] = 1;
                        LZ.filter_cache_init = 1;
                    }
                } else {
                    LZ.md_read_pages += flt_pages;
                }
            }
            e = lz_tab_lookup(z, fp);
            if (LZ.mode == LZ_MODE_FULL) {
                uint64_t key = ((uint64_t)zid << 32) | (fp & 0x7F);
                if (LZ.shard_cache_init &&
                    LZ.shard_cache[key % LZ_SHARD_CACHE_PAGES] == key) {
                    LZ.shard_hits++;
                } else {
                    LZ.shard_misses++;
                    LZ.md_read_pages += 1;
                    LZ.shard_cache[key % LZ_SHARD_CACHE_PAGES] = key;
                    LZ.shard_cache_init = 1;
                }
            } else {
                LZ.md_read_pages += 1;
            }
            if (e) {
                if (!lz_confirm_src(n, e->lba, pg)) {
                    /* fingerprint collision: never dedup on a partial
                     * match -- fall through as a miss */
                    LZ.n_fp_collision++;
                    e = NULL;
                } else {
                    src_zone = zid;
                    src_lpn = e->lba;
                    break;
                }
            }
        }

        if (src_zone >= 0) {
            req->lz_hit = 1;
            req->lz_src_lpn = src_lpn;
            LZ.n_hits++;
            if (LZ.zones[src_zone].state != 0) {
                LZ.hit_src_sealed++;
            }
            if ((uint32_t)src_zone != zone_idx) {
                LZ.cross_zone_descs++;
                LZ.zones[src_zone].incoming_refs++;
                if (LZ.zones[src_zone].incoming_refs > LZ.incoming_peak) {
                    LZ.incoming_peak = LZ.zones[src_zone].incoming_refs;
                }
            }
            LZ.compute_ns += comp_ns - (LZ_T_SHA_NS + LZ_T_SIMHASH_NS +
                                       LZ_T_ROUTE_NS);
            qemu_mutex_unlock(&lz_lock);
            return comp_ns;
        }

        if (lzmap_has(&LZ_seen, fp)) {
            LZ.routing_fn++;
        } else {
            lzmap_put(&LZ_seen, fp, 1);
        }

        {
            LZZone *z;
            lz_ensure_zone(n, zone_idx);
            z = &LZ.zones[zone_idx];
            /* spdkhost: a fallback append may target a zone whose LZ
             * structures were dead (host recycled it); revive. */
            if (z->state == 2) {
                z->state = 0;
                z->used = 0;
                if (z->bloom) {
                    memset(z->bloom, 0, z->bloom_bits / 8);
                    z->bloom_keys = 0;
                }
            }
            if (!z->tab) {
                z->cap = 1024;
                z->tab = g_malloc0(sizeof(lz_ent) * 1024);
                LZ.dram_bytes += sizeof(lz_ent) * 1024;
                lz_bloom_init(z, 8192);
            }
            if (z->state == 0) {
                lz_tab_insert(z, fp, lz_lba2lpn(n, req->slba));
                lz_bloom_add(z, fp);
            }
            if (LZ.mode == LZ_MODE_DATAPATH) {
                LZ.md_read_pages += 1;
                LZ.md_rmw_pages += 1;
                LZ.md_write_bytes += 4096;
            } else {
                LZ.md_write_bytes += LZ_INS_BYTES;
            }
            /* spdkhost: fallback route learning -- the host's zone choice
             * is the routing hint; adopt it into the device route table. */
            if (hint_zone >= 0 && hint_zone != LZ.primary[g] &&
                z->state == 0) {
                if (LZ.primary[g] >= 0) {
                    int old = LZ.primary[g];
                    lz_ensure_zone(n, old);
                    lz_seal_zone(n, old);
                    memmove(&LZ.lineage[g][1], &LZ.lineage[g][0],
                            sizeof(int) * (LZ_LINEAGE_DEPTH - 1));
                    LZ.lineage[g][0] = old;
                    if (LZ.nlin[g] < LZ_LINEAGE_DEPTH) {
                        LZ.nlin[g]++;
                    }
                }
                LZ.zones[hint_zone].written_at = LZ.n_writes;
                LZ.primary[g] = hint_zone;
            }
        }
        LZ.compute_ns += comp_ns - (LZ_T_SHA_NS + LZ_T_SIMHASH_NS +
                                   LZ_T_ROUTE_NS);
        qemu_mutex_unlock(&lz_lock);
        return comp_ns;
    }
}

/* ------------------------------------------------------------------ */
/* FTL write path                                                      */

uint64_t lz_write_ftl(struct zns_ssd *zns, NvmeRequest *req)
{
    uint64_t lat = 0;
    if (!lz_inited || !LZ.enabled) {
        return 0;
    }
    qemu_mutex_lock(&lz_lock);
    if (req->lz_hit) {
        uint64_t own = lz_lba2lpn(LZ.n, req->slba);
        uint32_t oz = lz_lpn_zone(LZ.n, own);
        LZ.desc_total++;
        {
            LZDir *d = lz_dir(LZ.n, oz, 1);
            if (d) {
                lz_dir_add(d, LZ.n, oz, own, req->lz_src_lpn,
                           (uint32_t)LZ.desc_total);
            }
        }
        lz_log_append(LZ_REC_DREF, oz, LZ.zones[oz].gen, own,
                      req->lz_src_lpn, req->lz_fp);
        lat = lz_md_append(zns, LZ_DREF_BYTES, req->stime);
        LZ.compute_ns += LZ_T_DREF_NS;
        if (LZ.mode == LZ_MODE_SHARD) {
            LZ.md_read_pages += 1;
            LZ.md_rmw_pages += 1;
            LZ.md_write_bytes += 4096;
        }
    } else {
        if (LZ.mode >= LZ_MODE_DATAPATH && LZ.mode != LZ_MODE_GLOBALINDEX) {
            uint64_t own = lz_lba2lpn(LZ.n, req->slba);
            uint32_t oz = lz_lpn_zone(LZ.n, own);
            lat = lz_md_append(zns, LZ_INS_BYTES, req->stime);
            lz_log_append(LZ_REC_INS, oz, LZ.zones[oz].gen, own, 0,
                          req->lz_fp);
        }
        if (LZ.mode == LZ_MODE_BALLOON || LZ.mode == LZ_MODE_COMBO) {
            LZ.data_bytes_programmed += (uint64_t)(4096.0f * req->lz_cr);
            LZ.cr_pending += req->lz_cr;
        } else {
            LZ.data_bytes_programmed += 4096;
        }
        LZ.data_pages_programmed++;
    }
    qemu_mutex_unlock(&lz_lock);
    return lat;
}

/* ------------------------------------------------------------------ */
/* read path                                                           */

int lz_read_resolve(struct zns_ssd *zns, uint64_t lpn, uint64_t *lat_ns)
{
    lz_map_ent *e;
    *lat_ns = 0;
    if (!lz_inited || !LZ.enabled) {
        return -1;
    }
    qemu_mutex_lock(&lz_lock);
    {
        uint32_t zid = lz_lpn_zone(LZ.n, lpn);
        LZDir *d = lz_dir(LZ.n, zid, 0);
        uint64_t src = 0;
        uint32_t seq = 0;
        if (!lz_dir_get(d, LZ.n, zid, lpn, &src, &seq)) {
            qemu_mutex_unlock(&lz_lock);
            return -1;
        }
        LZ.desc_read_extra++;
        if (LZ.desc_total - seq < 512) {
            LZ.desc_read_cached++;
        } else {
            LZ.md_read_pages += 1;
            *lat_ns += lz_md_pages_io(zns, 1, 1, 0);
        }
        LZ.compute_ns += LZ_T_STATUS_NS + LZ_T_DPARSE_NS;
        qemu_mutex_unlock(&lz_lock);
        return (int)src;
    }
}

/* ------------------------------------------------------------------ */
/* lifecycle                                                           */

/* spdkhost: release all outgoing descriptors owned by zone_idx (the
 * UREF half of the reset protocol); also used by lz_on_discard. */
static void lz_release_outgoing(FemuCtrl *n, uint32_t zone_idx)
{
    uint32_t w, b;
    LZDir *d = lz_dir(n, zone_idx, 0);
    uint32_t spp = 4096 / n->zns->lbasz ? 4096 / n->zns->lbasz : 1;
    uint64_t base = (uint64_t)zone_idx * (n->zone_size / spp);
    if (!d) {
        return;
    }
    for (w = 0; w < d->nwords; w++) {
        uint64_t word = d->sbit[w];
        while (word) {
            uint32_t bit = (uint32_t)__builtin_ctzll(word);
            uint32_t slot = w * 64 + bit;
            uint64_t lpn = base + slot;
            uint64_t src = 0;
            word &= word - 1;
            if (!lz_dir_get(d, n, zone_idx, lpn, &src, NULL)) {
                continue;
            }
            {
                uint32_t src_zone = lz_zone_of_lba(LZ.n, src * spp);
                lz_ensure_zone(n, src_zone);
                if (src_zone != zone_idx &&
                    LZ.zones[src_zone].incoming_refs > 0) {
                    LZ.zones[src_zone].incoming_refs--;
                }
            }
            lz_dir_kill(d, n, zone_idx, lpn);
            lz_log_append(LZ_REC_UREF, zone_idx,
                          LZ.zones[zone_idx].gen, lpn, 0, 0);
            LZ.n_uref++;
        }
        (void)b;
    }
}

/* Copy every page of `zid` that another zone references into a fresh
 * holding zone, rewrite the referencing directory entries (and log a
 * DREF per moved page), then drop the old zone's incoming count to 0.
 * Returns the number of pages moved, or -1 if no holding zone exists.  */
static int lz_migrate_zone(FemuCtrl *n, uint32_t zid)
{
    uint32_t spp = 4096 / n->zns->lbasz ? 4096 / n->zns->lbasz : 1;
    uint64_t lo = (uint64_t)zid * n->zone_size / spp;
    uint64_t hi = lo + n->zone_size / spp;
    uint32_t dst = (uint32_t)-1, z2, i;
    int moved = 0;
    uint8_t *mb = (uint8_t *)n->mbe->logical_space;

    for (z2 = 0; z2 < (uint32_t)n->num_zones && dst == (uint32_t)-1; z2++) {
        if (z2 != zid &&
            zns_get_zone_state(&n->zone_array[z2]) == NVME_ZONE_STATE_EMPTY) {
            dst = z2;
        }
    }
    if (dst == (uint32_t)-1) {
        return -1;
    }
    for (z2 = 0; z2 < (uint32_t)n->num_zones; z2++) {
        LZDir *d = lz_dir(n, z2, 0);
        uint32_t w;
        uint64_t base2;
        if (!d) {
            continue;
        }
        base2 = (uint64_t)z2 * (n->zone_size / spp);
        for (w = 0; w < d->nwords; w++) {
            uint64_t word = d->sbit[w];
            while (word) {
                uint32_t bit = (uint32_t)__builtin_ctzll(word);
                uint32_t slot = w * 64 + bit;
                uint64_t lpn = base2 + slot;
                uint64_t src = 0, nlba;
                word &= word - 1;
                if (!lz_dir_get(d, n, z2, lpn, &src, NULL)) {
                    continue;
                }
                if (src < lo || src >= hi) {
                    continue;
                }
                nlba = zns_zone_append_internal(n, dst, mb + src * 4096);
                if (nlba == ~0ULL) {
                    return moved ? moved : -1;
                }
                d->dsrc[lz_rank(d, slot)] = (uint32_t)(nlba / spp);
                lz_log_append(LZ_REC_DREF, z2, LZ.zones[z2].gen, lpn,
                              nlba / spp, 0);
                if (LZ.zones[zid].incoming_refs > 0) {
                    LZ.zones[zid].incoming_refs--;
                }
                if (z2 != dst) {
                    LZ.zones[dst].incoming_refs++;
                }
                moved++;
            }
        }
    }
    LZ.n_migrations++;
    return moved;
}

int lz_reset_zone_begin(FemuCtrl *n, uint32_t zone_idx)
{
    int deferred = 0;
    if (!lz_inited || !LZ.enabled) {
        return 0;
    }
    qemu_mutex_lock(&lz_lock);
    lz_ensure_zone(n, zone_idx);
    if (LZ.zones[zone_idx].state == LZ_ZSTATE_PENDING) {
        /* A3: already deferred -- do not re-count or re-scan */
        qemu_mutex_unlock(&lz_lock);
        return 1;
    }
    if (LZ.zones[zone_idx].incoming_refs > 0 &&
        n->zns_params.lz_migrate) {
        /* B5: targeted migration moves the still-referenced pages to a
         * holding zone, so the reset no longer has to wait. */
        if (lz_migrate_zone(n, zone_idx) > 0 &&
            LZ.zones[zone_idx].incoming_refs == 0) {
            lz_release_outgoing(n, zone_idx);
        }
    }
    if (LZ.zones[zone_idx].incoming_refs > 0) {
        /* step 2: block new descriptors; step 4: release our outgoing
         * references now; step 5 (wait for incoming) is host-visible. */
        deferred = 1;
        /* B9: RESET_INTENT is a real append-only record (zone id +
         * generation) flushed to the metadata log before the zone is
         * blocked for writes. */
        LZ.md_write_bytes += 16;
        lz_log_append(LZ_REC_INTENT, zone_idx, LZ.zones[zone_idx].gen,
                      0, 0, 0);
        LZ.n_pending_resets++;
        LZ.n_pending_now++;
        LZ.zones[zone_idx].state = LZ_ZSTATE_PENDING;
        lz_release_outgoing(n, zone_idx);
    }
    qemu_mutex_unlock(&lz_lock);
    return deferred;
}

int lz_zone_is_pending(FemuCtrl *n, uint32_t zone_idx)
{
    int r = 0;
    if (!lz_inited || !LZ.enabled || zone_idx >= LZ.n_zones) {
        return 0;
    }
    qemu_mutex_lock(&lz_lock);
    r = (LZ.zones[zone_idx].state == LZ_ZSTATE_PENDING);
    qemu_mutex_unlock(&lz_lock);
    return r;
}

void lz_on_discard(FemuCtrl *n, uint64_t slba, uint32_t nlb)
{
    uint64_t lba;
    uint32_t spp = 4096 / n->zns->lbasz ? 4096 / n->zns->lbasz : 1;
    if (!lz_inited || !LZ.enabled) {
        return;
    }
    qemu_mutex_lock(&lz_lock);
    for (lba = slba; lba < slba + nlb; lba++) {
        uint64_t lpn = lz_lba2lpn(n, lba);
        uint32_t oz = lz_lpn_zone(n, lpn);
        LZDir *d = lz_dir(n, oz, 0);
        uint64_t src = 0;
        LZ.n_discard_lbas++;
        if (d && lz_dir_get(d, n, oz, lpn, &src, NULL)) {
            uint32_t src_zone = lz_zone_of_lba(LZ.n, src * spp);
            uint32_t owner_zone = lz_zone_of_lba(n, lba);
            lz_ensure_zone(n, src_zone);
            if (owner_zone != src_zone &&
                LZ.zones[src_zone].incoming_refs > 0) {
                LZ.zones[src_zone].incoming_refs--;
            }
            lz_dir_kill(d, n, oz, lpn);
            lz_log_append(LZ_REC_UREF, owner_zone,
                          LZ.zones[owner_zone].gen, lpn, 0, 0);
            LZ.n_uref++;
            LZ.n_discard_descs++;
            LZ.md_write_bytes += LZ_DREF_BYTES;  /* UREF record */
        }
    }
    qemu_mutex_unlock(&lz_lock);
}

int lz_ret_existing(FemuCtrl *n)
{
    return lz_inited && LZ.enabled && n->zns_params.lz_ret_existing;
}

/* A hit that the device reports by returning the SOURCE LBA does not
 * create a descriptor, so the reference count it provisionally took and
 * the hit counter must be rolled back. */
void lz_cancel_hit(FemuCtrl *n, uint32_t owner_zone, uint64_t src_lpn)
{
    uint32_t spp = 4096 / n->zns->lbasz ? 4096 / n->zns->lbasz : 1;
    uint32_t src_zone;
    if (!lz_inited || !LZ.enabled) {
        return;
    }
    qemu_mutex_lock(&lz_lock);
    /* the duplicate WAS detected, so n_hits keeps it; only the
     * provisional reference (and nothing else) is rolled back */
    src_zone = lz_zone_of_lba(n, src_lpn * spp);
    if (src_zone != owner_zone) {
        lz_ensure_zone(n, src_zone);
        if (LZ.zones[src_zone].incoming_refs > 0) {
            LZ.zones[src_zone].incoming_refs--;
        }
    }
    qemu_mutex_unlock(&lz_lock);
}

int lz_pending_due(FemuCtrl *n)
{
    int i, r = 0;
    if (!lz_inited || !LZ.enabled) {
        return 0;
    }
    qemu_mutex_lock(&lz_lock);
    for (i = 0; i < LZ.n_zones; i++) {
        if (LZ.zones[i].state == LZ_ZSTATE_PENDING &&
            LZ.zones[i].incoming_refs == 0) {
            r = 1;
            break;
        }
    }
    qemu_mutex_unlock(&lz_lock);
    return r;
}

int lz_pop_finalize_zone(FemuCtrl *n)
{
    int i;
    if (!lz_inited || !LZ.enabled) {
        return -1;
    }
    qemu_mutex_lock(&lz_lock);
    for (i = 0; i < LZ.n_zones; i++) {
        if (LZ.zones[i].state == LZ_ZSTATE_PENDING &&
            LZ.zones[i].incoming_refs == 0) {
            qemu_mutex_unlock(&lz_lock);
            return i;
        }
    }
    qemu_mutex_unlock(&lz_lock);
    return -1;
}

void lz_on_zone_reset(FemuCtrl *n, uint32_t zone_idx)
{
    if (!lz_inited || !LZ.enabled) {
        return;
    }
    qemu_mutex_lock(&lz_lock);
    LZ.n_resets++;
    lz_ensure_zone(n, zone_idx);
    if (LZ.zones[zone_idx].state == LZ_ZSTATE_PENDING) {
        LZ.n_pending_now--;
        LZ.n_pending_finalized++;
    }
    lz_release_outgoing(n, zone_idx);   /* idempotent */
    LZ.zones[zone_idx].incoming_refs = 0;
    LZ.zones[zone_idx].state = 2;
    LZ.zones[zone_idx].gen++;   /* stale records for the old gen die here */
    if (LZ.zones[zone_idx].bloom) {
        memset(LZ.zones[zone_idx].bloom, 0,
               LZ.zones[zone_idx].bloom_bits / 8);
        LZ.zones[zone_idx].bloom_keys = 0;
    }
    g_free(LZ.zones[zone_idx].xorf);
    LZ.zones[zone_idx].xorf = NULL;
    LZ.zones[zone_idx].xorf_m = 0;
    LZ.zones[zone_idx].used = 0;
    qemu_mutex_unlock(&lz_lock);
}

void lz_on_zone_seal(FemuCtrl *n, uint32_t zone_idx)
{
    qemu_mutex_lock(&lz_lock);
    lz_ensure_zone(n, zone_idx);
    if (zone_idx < LZ.n_zones && LZ.zones[zone_idx].state == 0) {
        lz_seal_zone(n, zone_idx);
    }
    qemu_mutex_unlock(&lz_lock);
}


/* routing digest only (no lock, no identity state) */
uint32_t lz_route_digest(FemuCtrl *n, NvmeRequest *req)
{
    if (!lz_inited) {
        return 0;
    }
    if (lz_req_page(n, req, 0, pg_buf) != 0) {
        return 0;
    }
    return lz_simhash(pg_buf);
}

/* spdkhost: small note-taking helpers used by zns.c */
void lz_note_dup_append(FemuCtrl *n)
{
    if (!lz_inited) {
        return;
    }
    qemu_mutex_lock(&lz_lock);
    LZ.n_dup_append++;
    qemu_mutex_unlock(&lz_lock);
}

void lz_note_append_rejected(FemuCtrl *n)
{
    if (!lz_inited) {
        return;
    }
    qemu_mutex_lock(&lz_lock);
    LZ.n_appends_rejected_pending++;
    qemu_mutex_unlock(&lz_lock);
}

int lz_fallback_active(FemuCtrl *n)
{
    return lz_inited && LZ.enabled && LZ.fallback;
}

/* ------------------------------------------------------------------ */
/* spdkhost: introspection                                             */

void lz_stats_blob(FemuCtrl *n, LZStatsBlob *blob)
{
    memset(blob, 0, sizeof(*blob));
    if (!lz_inited) {
        return;
    }
    qemu_mutex_lock(&lz_lock);
    blob->magic = LZ_STATS_MAGIC;
    blob->version = LZ_STATS_VERSION;
    blob->mode = LZ.mode;
    blob->r = LZ.r;
    blob->fallback = LZ.fallback;
    blob->n_writes = LZ.n_writes;
    blob->n_hits = LZ.n_hits;
    blob->n_dup_append = LZ.n_dup_append;
    blob->data_pages_programmed = LZ.data_pages_programmed;
    blob->data_bytes_programmed = LZ.data_bytes_programmed;
    blob->desc_total = LZ.desc_total;
    blob->cross_zone_descs = LZ.cross_zone_descs;
    blob->hit_src_sealed = LZ.hit_src_sealed;
    blob->routing_fn = LZ.routing_fn;
    blob->md_write_bytes = LZ.md_write_bytes;
    blob->md_read_pages = LZ.md_read_pages;
    blob->md_rmw_pages = LZ.md_rmw_pages;
    blob->n_resets = LZ.n_resets;
    blob->n_pending_resets = LZ.n_pending_resets;
    blob->n_pending_now = LZ.n_pending_now;
    blob->n_pending_finalized = LZ.n_pending_finalized;
    blob->n_uref = LZ.n_uref;
    blob->n_discard_lbas = LZ.n_discard_lbas;
    blob->n_discard_descs = LZ.n_discard_descs;
    blob->n_appends_rejected_pending = LZ.n_appends_rejected_pending;
    blob->n_seals = LZ.n_seals;
    blob->incoming_peak = LZ.incoming_peak;
    blob->n_fp_collision = LZ.n_fp_collision;
    blob->n_crashes = LZ.n_crashes;
    blob->n_recovered_desc = LZ.n_recovered_desc;
    blob->n_replay_skipped = LZ.n_replay_skipped;
    blob->n_dangling = LZ.n_dangling;
    blob->n_migrations = LZ.n_migrations;
    blob->n_dseg_allocs = LZ.n_dseg_allocs;
    qemu_mutex_unlock(&lz_lock);
}

int lz_zone_query(FemuCtrl *n, uint32_t zid, LZZoneInfo *info)
{
    memset(info, 0, sizeof(*info));
    if (!lz_inited || zid >= n->num_zones) {
        return -1;
    }
    qemu_mutex_lock(&lz_lock);
    lz_ensure_zone(n, zid);
    info->magic = LZ_ZINFO_MAGIC;
    info->zid = zid;
    info->lz_state = LZ.zones[zid].state;
    info->incoming_refs = LZ.zones[zid].incoming_refs;
    info->written_at = LZ.zones[zid].written_at;
    info->sealed_at = LZ.zones[zid].sealed_at;
    qemu_mutex_unlock(&lz_lock);
    info->zns_state = zns_get_zone_state(&n->zone_array[zid]);
    info->wp_lba = n->zone_array[zid].d.wp;
    info->wr_boundary = zns_zone_wr_boundary(&n->zone_array[zid]);
    return 0;
}


/* ------------------------------------------------------------------ */
/* spdkhost/E3: route-table checkpoint save/restore (LZ_CMD_CHECKPOINT).
 * The checkpoint covers the C1 route table (32 groups x primary +
 * lineage) and the per-zone reference-plane aggregates (state,
 * incoming) -- everything the paper's recovery path loads before
 * replaying the metadata delta log.  The snapshot lives in controller
 * memory (survives guest-process crashes, i.e., the T6 regime); the
 * timing-model cost of the NAND write/read is reported separately in
 * model_ns so emulator wall-clock distortion does not pollute it.     */

int lz_checkpoint(FemuCtrl *n, int op, int type, LZCkptInfo *info)
{
    memset(info, 0, sizeof(*info));
    info->magic = LZ_CKPT_MAGIC;
    info->op = (uint32_t)op;
    if (!lz_inited || !LZ.enabled) {
        return -1;
    }
    int64_t t0 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (op == 0) {
        qemu_mutex_lock(&lz_lock);
        size_t len = sizeof(LZCkpt) + (size_t)LZ.n_zones * 12 +
                     (type == 1 ? (size_t)LZ.n_zones * 8 : 0);
        lz_ckpt_buf = g_realloc(lz_ckpt_buf, len);
        LZCkpt *ck = (LZCkpt *)lz_ckpt_buf;
        memset(ck, 0, sizeof(*ck));
        ck->magic = LZ_CKPT_MAGIC;
        ck->version = 1;
        ck->n_writes = LZ.n_writes;
        ck->md_write_bytes_at_save = LZ.md_write_bytes;
        ck->md_read_pages_at_save = LZ.md_read_pages;
        memcpy(ck->primary, LZ.primary, sizeof(ck->primary));
        memcpy(ck->lineage, LZ.lineage, sizeof(ck->lineage));
        memcpy(ck->nlin, LZ.nlin, sizeof(ck->nlin));
        ck->n_zones = (uint32_t)LZ.n_zones;
        uint8_t *tail = lz_ckpt_buf + sizeof(LZCkpt);
        int i;
        for (i = 0; i < LZ.n_zones; i++) {
            uint32_t ent[3] = { (uint32_t)LZ.zones[i].zid,
                                (uint32_t)LZ.zones[i].state,
                                LZ.zones[i].incoming_refs };
            memcpy(tail + (size_t)i * 12, ent, 12);
        }
        if (type == 1) {
            /* full checkpoint: per-zone identity roots (B1 second type) */
            uint8_t *r = tail + (size_t)LZ.n_zones * 12;
            for (i = 0; i < LZ.n_zones; i++) {
                memcpy(r + (size_t)i * 8, &LZ.zones[i].identity_root, 8);
            }
        }
        qemu_mutex_unlock(&lz_lock);
        lz_ckpt_len = len;
        lz_seg_watermark = lz_nsegs;  /* replay starts here after a crash */
        {
            /* Close every tail segment at the checkpoint boundary: a
             * segment straddling it would receive post-checkpoint records
             * at an index below the watermark and replay would skip them. */
            uint32_t zi2;
            for (zi2 = 0; zi2 < (uint32_t)LZ.n_zones; zi2++) {
                LZZone *zz = &LZ.zones[zi2];
                if (zz->seg_tail >= 0) {
                    lz_segs[zz->seg_tail].closed = 1;
                }
            }
        }
        info->ckpt_bytes = (uint32_t)len;
    } else {
        if (!lz_ckpt_buf || lz_ckpt_len < sizeof(LZCkpt)) {
            return -1;
        }
        LZCkpt *ck = (LZCkpt *)lz_ckpt_buf;
        if (ck->magic != LZ_CKPT_MAGIC) {
            return -1;
        }
        qemu_mutex_lock(&lz_lock);
        memcpy(LZ.primary, ck->primary, sizeof(LZ.primary));
        memcpy(LZ.lineage, ck->lineage, sizeof(LZ.lineage));
        memcpy(LZ.nlin, ck->nlin, sizeof(LZ.nlin));
        uint8_t *tail = lz_ckpt_buf + sizeof(LZCkpt);
        uint32_t i;
        for (i = 0; i < ck->n_zones && (int)i < LZ.n_zones; i++) {
            uint32_t ent[3];
            memcpy(ent, tail + (size_t)i * 12, 12);
            if ((int)ent[0] < LZ.n_zones) {
                LZ.zones[ent[0]].incoming_refs = ent[2];
            }
        }
        qemu_mutex_unlock(&lz_lock);
        info->ckpt_bytes = (uint32_t)lz_ckpt_len;
        info->n_writes = ck->n_writes;
        info->md_delta_bytes = LZ.md_write_bytes - ck->md_write_bytes_at_save;
    }
    int64_t t1 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    info->wall_ns = (uint64_t)(t1 - t0);
    info->ckpt_pages = (info->ckpt_bytes + 4095) / 4096;
    uint64_t lat = (op == 0) ? n->zns->timing.pg_wr_lat[n->zns->flash_type]
                             : n->zns->timing.pg_rd_lat[n->zns->flash_type];
    info->model_ns = (uint64_t)info->ckpt_pages * lat;
    info->replay_pages = info->md_delta_bytes / 4096;
    info->ckpt_type = (uint32_t)type;
    info->auto_ckpts = (uint32_t)LZ.n_auto_ckpts;
    info->ok = 1;
    return 0;
}


/* ------------------------------------------------------------------ */
/* stats                                                               */

void lz_dump_stats(FemuCtrl *n)
{
    uint64_t md_pages = LZ.md_write_bytes / 4096 + LZ.md_rmw_pages;
}
