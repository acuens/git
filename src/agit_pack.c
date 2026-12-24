/*
 * agit_pack.c - pack files, version 2, and their .idx, version 2: reading objects and deltas, taking
 * a pack in (index-pack, thin ones completed), writing one (pack-objects), and making deltas.
 *
 * No number that stands in a file is used before it is checked: offsets lie in the file, a chain of
 * deltas has at most AGIT_MAX_DELTA_DEPTH links and never comes back to where it has been, a delta
 * copies only from its base and fills exactly the size it names.
 */
#include "agit_internal.h"

#include "acuens_pack.h"

#include <stdlib.h>

/* acuens/pack keeps its coders for one archive entry after another; so do we for objects */
void apk_zenc_reset(apack_zenc *z);
void apk_zdec_reset(apack_zdec *z, uint64_t max_out);

#define WIN_BITS 16
#define WIN ((size_t)1 << WIN_BITS)
#define CACHE_BYTES ((size_t)96 << 20)
#define OFS 6
#define REF 7
#define MAKE_DEPTH 50
#define MAKE_WINDOW 10

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }

AG_NORETURN static void bad(agit *g, const ag_pack *pk, const char *what) {
    ag_fail(g, AGIT_ERR_CORRUPT, "the pack '%s.pack' is damaged: %s", pk->path, what);
}

/* ------------------------------------------------------------------ Deflate */

static void enc_drop(ag_rt *rt, void *p) {
    (void)rt;
    apack_zenc_free(*(apack_zenc **)p);
}
static void dec_drop(ag_rt *rt, void *p) {
    (void)rt;
    apack_zdec_free(*(apack_zdec **)p);
}

void ag_deflate(agit *g, const void *a, size_t an, const void *b, size_t bn, ag_buf *out) {
    apack_zenc **z = (apack_zenc **)g->rt->enc;
    const char *p = (const char *)a;
    size_t n = an, used, made;
    int last = 0, rc;
    if (!z) {
        z = (apack_zenc **)ag_zalloc_drop(g, sizeof *z, enc_drop);
        if (apack_zenc_new(z, APACK_ZLIB, 5) != APACK_OK) ag_nomem(g->rt);
        ag_keep(g, z);
        g->rt->enc = z;
    }
    apk_zenc_reset(*z);
    for (;;) {
        ag_room(g, out, 512 + (n + bn) / 2);
        rc = apack_zenc_run(*z, p, n, &used, out->p + out->n, out->cap - out->n, &made, last);
        out->n += made;
        if (used) p += used, n -= used;
        if (rc == APACK_END) break;
        if (rc != APACK_OK) ag_nomem(g->rt);
        if (!n && !last) p = (const char *)b, n = bn, bn = 0, last = 1;
    }
}

static apack_zdec *decoder(agit *g, uint64_t max) {
    apack_zdec **z = (apack_zdec **)g->rt->dec;
    if (!z) {
        z = (apack_zdec **)ag_zalloc_drop(g, sizeof *z, dec_drop);
        if (apack_zdec_new(z, APACK_ZLIB, 0) != APACK_OK) ag_nomem(g->rt);
        ag_keep(g, z);
        g->rt->dec = z;
    }
    apk_zdec_reset(*z, max);
    return *z;
}

/* ------------------------------------------------------------------ the file */

void ag_pack_close(ag_pack *pk) {
    size_t i;
    for (i = 0; i < AG_COUNT(pk->win); i++) ag_free(pk->win[i].p);
    ag_close(pk->f);
    if (pk->idx_n) ag_free(pk->idx);
    ag_free(pk->by_off), ag_free(pk->path), ag_free(pk);
}

/* bytes at off, *n of them (at least one) in one piece */
static const uint8_t *piece(agit *g, ag_pack *pk, uint64_t off, size_t *n) {
    const uint64_t at = off >> WIN_BITS;
    const size_t k = (size_t)(at % AG_COUNT(pk->win)), in = (size_t)(off & (WIN - 1));
    if (off >= pk->size) bad(g, pk, "it ends too early");
    if (!pk->win[k].p) {
        pk->win[k].p = (uint8_t *)ag_alloc(g, WIN);
        ag_keep(g, pk->win[k].p);
        pk->win[k].n = 0;
    }
    if (!pk->win[k].n || pk->win[k].at != at) {
        pk->win[k].n = 0;
        pk->win[k].n = ag_read_at(g, pk->f, at << WIN_BITS, pk->win[k].p, WIN);
        pk->win[k].at = at;
    }
    if (in >= pk->win[k].n) bad(g, pk, "it ends too early");
    *n = pk->win[k].n - in;
    return pk->win[k].p + in;
}

/* as many of the n bytes as there are */
static size_t peek(agit *g, ag_pack *pk, uint64_t off, uint8_t *out, size_t n) {
    size_t got = 0;
    while (got < n && off + got < pk->size) {
        size_t k;
        const uint8_t *p = piece(g, pk, off + got, &k);
        k = AG_MIN(k, n - got);
        memcpy(out + got, p, k);
        got += k;
    }
    return got;
}

/* its files are not there any more: a gc has put the objects into another pack, which the next look finds */
static void vanished(agit *g, ag_pack *pk) {
    static uint8_t zeros[1024]; /* not const: it takes no room in the program */
    pk->idx = zeros, pk->fan = zeros, pk->names = zeros, pk->count = 0;
    g->odb->scanned = 0;
}

void ag_pack_load(agit *g, ag_pack *pk) {
    char *name;
    uint8_t head[12], tail[20], *x;
    size_t n = 0, i;
    agit_oid sum;
    if (pk->idx) return;
    name = ag_str(g, "%s.idx", pk->path);
    x = (uint8_t *)ag_slurp(g, name, 1032 + (size_t)AGIT_MAX_PACK_OBJECTS * 36 + 40, &n);
    ag_free(name);
    if (!x) {
        vanished(g, pk);
        return;
    }
    if (n >= 8 && memcmp(x, "\377tOc\0\0\0\2", 8)) ag_fail(g, AGIT_ERR_UNSUPPORTED, "'%s.idx' is not a pack index of version 2", pk->path);
    if (n < 1032 + 40) bad(g, pk, "its index is too short");
    pk->fan = x + 8;
    pk->count = be32(pk->fan + 1020);
    if (pk->count > AGIT_MAX_PACK_OBJECTS) ag_fail(g, AGIT_ERR_LIMIT, "the pack '%s' has more than %u objects", pk->path, (unsigned)AGIT_MAX_PACK_OBJECTS);
    for (i = 1; i < 256; i++)
        if (be32(pk->fan + 4 * i) < be32(pk->fan + 4 * i - 4)) bad(g, pk, "its index is not in order");
    if (n < 1032 + (size_t)pk->count * 28 + 40) bad(g, pk, "its index is too short");
    pk->names = x + 1032;
    pk->crcs = pk->names + (size_t)pk->count * 20;
    pk->off32 = pk->crcs + (size_t)pk->count * 4;
    pk->off64 = pk->off32 + (size_t)pk->count * 4;
    pk->n64 = (uint32_t)((n - 1072 - (size_t)pk->count * 28) / 8);
    if (1072 + (size_t)pk->count * 28 + (size_t)pk->n64 * 8 != n || pk->n64 > pk->count) bad(g, pk, "its index has a wrong length");
    agit_sha1(x, n - 20, &sum);
    if (memcmp(sum.b, x + n - 20, 20)) bad(g, pk, "the checksum of its index is wrong");
    if (!pk->f) {
        name = ag_str(g, "%s.pack", pk->path);
        pk->f = ag_open(g, name, AG_READ, 0);
        ag_free(name);
        if (!pk->f) {
            ag_free(x);
            vanished(g, pk);
            return;
        }
        ag_keep(g, pk->f->path), ag_keep(g, pk->f);
        pk->size = ag_size(g, pk->f);
    }
    if (pk->size < 32 || peek(g, pk, 0, head, 12) != 12 || memcmp(head, "PACK\0\0\0\2", 8) || be32(head + 8) != pk->count) bad(g, pk, "its header is wrong");
    if (peek(g, pk, pk->size - 20, tail, 20) != 20 || memcmp(tail, x + n - 40, 20)) bad(g, pk, "it does not belong to its index");
    pk->idx_n = n;
    ag_keep(g, x);
    pk->idx = x;
}

int ag_pack_find(const ag_pack *pk, const agit_oid *id, uint32_t *at) {
    uint32_t lo = id->b[0] ? be32(pk->fan + 4 * (size_t)id->b[0] - 4) : 0, hi = be32(pk->fan + 4 * (size_t)id->b[0]);
    while (lo < hi) {
        const uint32_t m = lo + (hi - lo) / 2;
        const int c = memcmp(id->b, pk->names + 20 * (size_t)m, 20);
        if (!c) {
            *at = m;
            return 1;
        }
        if (c < 0) hi = m;
        else lo = m + 1;
    }
    return 0;
}

uint64_t ag_pack_offset(agit *g, const ag_pack *pk, uint32_t i) {
    uint64_t off = be32(pk->off32 + 4 * (size_t)i);
    if (off & 0x80000000u) {
        const uint32_t k = (uint32_t)off & 0x7fffffffu;
        if (k >= pk->n64) bad(g, pk, "an offset in its index is wrong");
        off = (uint64_t)be32(pk->off64 + 8 * (size_t)k) << 32 | be32(pk->off64 + 8 * (size_t)k + 4);
    }
    if (off < 12 || off >= pk->size - 20) bad(g, pk, "an offset in its index is wrong");
    return off;
}

/* ------------------------------------------------------------------ entries */

struct ag_raw { /* an entry of a pack that comes in */
    uint64_t off, data;
    uint32_t size, crc;
    int32_t base; /* of a delta, -1: not known yet */
    agit_oid id;  /* before it is resolved, a REF_DELTA has the name of its base here */
    uint8_t in, type, depth, done;
};

typedef struct entry {
    int type;
    uint64_t size, data, base; /* base: an offset, 0: none */
    agit_oid ref;
} entry;

static const struct ag_raw *raw_at(const ag_pack *pk, uint64_t off) {
    size_t lo = 0, hi = pk->n_raw;
    while (lo < hi) {
        const size_t m = lo + (hi - lo) / 2;
        if (pk->raw[m].off == off) return &pk->raw[m];
        if (pk->raw[m].off < off) lo = m + 1;
        else hi = m;
    }
    return 0;
}

static void entry_at(agit *g, ag_pack *pk, uint64_t off, entry *e, int find_base) {
    uint8_t h[48];
    size_t n = peek(g, pk, off, h, sizeof h), i = 0;
    unsigned shift = 4;
    memset(h + n, 0, sizeof h - n);
    memset(e, 0, sizeof *e);
    if (off < 12 || off >= pk->size) bad(g, pk, "an offset is wrong");
    e->type = h[0] >> 4 & 7, e->size = h[0] & 15;
    while (h[i++] & 0x80) {
        if (shift > 32) bad(g, pk, "the size of an object is wrong");
        e->size |= (uint64_t)(h[i] & 0x7f) << shift;
        shift += 7;
    }
    if (e->size > AGIT_MAX_OBJECT_BYTES) ag_fail(g, AGIT_ERR_LIMIT, "an object of %L bytes in '%s.pack' is over the limit", e->size, pk->path);
    if (e->type == OFS) {
        uint64_t back = h[i] & 0x7f;
        while (h[i++] & 0x80) {
            if (back >> 50) bad(g, pk, "the base of a delta is wrong");
            back = (back + 1) << 7 | (h[i] & 0x7f);
        }
        if (!back || back > off - 12) bad(g, pk, "the base of a delta is wrong");
        e->base = off - back;
    } else if (e->type == REF) {
        memcpy(e->ref.b, h + i, 20);
        i += 20;
        if (find_base && pk->raw) {
            const struct ag_raw *r = raw_at(pk, off);
            if (!r || r->base < 0) bad(g, pk, "the base of a delta is missing");
            e->base = pk->raw[r->base].off;
        } else if (find_base) {
            uint32_t at;
            if (!ag_pack_find(pk, &e->ref, &at)) bad(g, pk, "the base of a delta is missing");
            e->base = ag_pack_offset(g, pk, at);
        }
    } else if (e->type < 1 || e->type > 4) {
        bad(g, pk, "an object has no such type");
    }
    if (i > n) bad(g, pk, "it ends too early");
    e->data = off + i;
}

/* the data of an entry, inflated: exactly size bytes. *end is where the next one starts */
static uint8_t *inflate(agit *g, ag_pack *pk, uint64_t off, size_t size, uint64_t *end) {
    uint8_t *out = (uint8_t *)ag_alloc(g, size + 1), over;
    size_t used = 0, made = 0, got = 0, n, room = size + (size >> 7) + 64;
    const uint8_t *p = piece(g, pk, off, &n);
    apack_zdec *z;
    int rc;
    if (room <= n && (rc = apack_inflate_into(p, n, APACK_ZLIB, out, size + 1, &got, &used)) == APACK_OK && got == size) { /* in one piece, as most are */
        if (end) *end = off + used;
        out[size] = 0;
        return out;
    }
    z = decoder(g, (uint64_t)size + 1);
    got = 0;
    do {
        const int full = got == size;
        p = piece(g, pk, off, &n);
        rc = apack_zdec_run(z, p, n, &used, full ? &over : out + got, full ? 1 : size - got, &made, 0);
        off += used;
        if (full && made) rc = APACK_ERR_CORRUPT;
        else got += made;
        if (rc == APACK_OK && !used && !made) rc = APACK_ERR_CORRUPT;
    } while (rc == APACK_OK);
    if (rc == APACK_ERR_NOMEM) ag_nomem(g->rt);
    if (rc != APACK_END || got != size) bad(g, pk, "the data of an object is wrong");
    if (end) *end = off;
    out[size] = 0;
    return out;
}

static int delta_size(const uint8_t **p, const uint8_t *end, uint64_t *v) {
    unsigned shift = 0;
    *v = 0;
    for (;;) {
        uint8_t c;
        if (*p >= end || shift > 35) return 0;
        c = *(*p)++;
        *v |= (uint64_t)(c & 0x7f) << shift;
        shift += 7;
        if (!(c & 0x80)) return 1;
    }
}

uint8_t *ag_delta_apply(agit *g, const uint8_t *base, size_t bn, const uint8_t *d, size_t dn, size_t *n) {
    const uint8_t *p = d, *const end = d + dn;
    uint64_t want, size;
    uint8_t *out;
    size_t at = 0;
    if (!delta_size(&p, end, &want) || !delta_size(&p, end, &size) || want != bn) goto wrong;
    if (size > AGIT_MAX_OBJECT_BYTES) ag_fail(g, AGIT_ERR_LIMIT, "a delta makes an object of %L bytes", size);
    out = (uint8_t *)ag_alloc(g, (size_t)size + 1);
    while (p < end) {
        const unsigned c = *p++;
        if (c & 0x80) {
            size_t from = 0, k = 0;
            unsigned i;
            for (i = 0; i < 7; i++)
                if (c >> i & 1) {
                    if (p >= end) goto wrong;
                    if (i < 4) from |= (size_t)*p++ << 8 * i;
                    else k |= (size_t)*p++ << 8 * (i - 4);
                }
            if (!k) k = 0x10000;
            if (from > bn || k > bn - from || k > size - at) goto wrong;
            memcpy(out + at, base + from, k);
            at += k;
        } else {
            if (!c || c > (size_t)(end - p) || c > size - at) goto wrong;
            memcpy(out + at, p, c);
            p += c, at += c;
        }
    }
    if (at != size) goto wrong;
    out[at] = 0;
    *n = at;
    return out;
wrong:
    ag_fail(g, AGIT_ERR_CORRUPT, "a delta is damaged");
}

static void cache_put(agit *g, const ag_pack *pk, uint64_t off, uint8_t *p, size_t n, int type) {
    ag_odb *d = g->odb;
    const size_t k = (size_t)((off ^ off >> 11) * 2654435761u >> 7) % AG_COUNT(d->cache);
    size_t i;
    if (n > CACHE_BYTES / 4) {
        ag_free(p);
        return;
    }
    d->cached -= d->cache[k].p ? d->cache[k].n : 0;
    ag_free(d->cache[k].p);
    d->cache[k].p = 0;
    for (i = k; d->cached + n > CACHE_BYTES; i = (i + 1) % AG_COUNT(d->cache)) {
        d->cached -= d->cache[i].p ? d->cache[i].n : 0;
        ag_free(d->cache[i].p);
        d->cache[i].p = 0;
    }
    ag_keep(g, p);
    d->cache[k].pk = pk, d->cache[k].off = off, d->cache[k].p = p, d->cache[k].n = n, d->cache[k].type = type;
    d->cached += n;
}

static void cache_forget(agit *g, const ag_pack *pk) {
    ag_odb *d = g->odb;
    size_t i;
    for (i = 0; i < AG_COUNT(d->cache); i++)
        if (d->cache[i].p && d->cache[i].pk == pk) {
            d->cached -= d->cache[i].n;
            ag_free(d->cache[i].p);
            d->cache[i].p = 0;
        }
}

void ag_pack_read(agit *g, ag_pack *pk, uint64_t off, ag_obj *o) {
    struct {
        uint64_t off, data;
        size_t size;
    } todo[AGIT_MAX_DELTA_DEPTH];
    int n = 0, i, type = 0, owned = 0;
    uint8_t *p = 0;
    size_t size = 0;
    uint64_t at = off;
    ag_odb *d = g->odb;
    for (;;) {
        const size_t k = (size_t)((at ^ at >> 11) * 2654435761u >> 7) % AG_COUNT(d->cache);
        entry e;
        if (d->cache[k].p && d->cache[k].pk == pk && d->cache[k].off == at) {
            p = d->cache[k].p, size = d->cache[k].n, type = d->cache[k].type;
            break;
        }
        entry_at(g, pk, at, &e, 1);
        if (!e.base) {
            type = e.type, size = (size_t)e.size;
            p = inflate(g, pk, e.data, size, 0);
            owned = 1;
            break;
        }
        for (i = 0; i < n; i++)
            if (todo[i].off == e.base) bad(g, pk, "deltas are made from each other");
        if (e.base == at) bad(g, pk, "a delta is made from itself");
        if (n == AGIT_MAX_DELTA_DEPTH) ag_fail(g, AGIT_ERR_LIMIT, "more than %u deltas on each other in '%s.pack'", (unsigned)AGIT_MAX_DELTA_DEPTH, pk->path);
        todo[n].off = at, todo[n].data = e.data, todo[n].size = (size_t)e.size;
        n++;
        at = e.base;
    }
    while (n--) {
        uint8_t *delta = inflate(g, pk, todo[n].data, todo[n].size, 0), *made;
        size_t made_n;
        made = ag_delta_apply(g, p, size, delta, todo[n].size, &made_n);
        ag_free(delta);
        if (owned) cache_put(g, pk, at, p, size, type);
        p = made, size = made_n, owned = 1, at = todo[n].off;
    }
    if (!owned) {
        uint8_t *copy = (uint8_t *)ag_alloc(g, size + 1);
        memcpy(copy, p, size + 1);
        p = copy;
    }
    o->type = type, o->p = p, o->n = size;
}

int ag_pack_header(agit *g, ag_pack *pk, uint64_t off, uint64_t *size) {
    entry e;
    int depth = 0, rc;
    entry_at(g, pk, off, &e, 1);
    *size = e.size;
    if (e.base) { /* the size of what a delta makes is at its start */
        uint8_t head[24];
        const uint8_t *p = head, *in;
        const size_t want = AG_MIN(sizeof head, (size_t)e.size);
        size_t n, used, made, got = 0;
        uint64_t base;
        apack_zdec *z = decoder(g, e.size + 1);
        do { /* there may be blocks in front that hold nothing */
            in = piece(g, pk, e.data, &n);
            rc = apack_zdec_run(z, in, n, &used, head + got, want - got, &made, 0);
            e.data += used, got += made;
        } while (rc == APACK_OK && got < want && used + made);
        if (rc < 0 || !delta_size(&p, head + got, &base) || !delta_size(&p, head + got, size)) bad(g, pk, "a delta is damaged");
        if (*size > AGIT_MAX_OBJECT_BYTES) ag_fail(g, AGIT_ERR_LIMIT, "an object of %L bytes in '%s.pack' is over the limit", *size, pk->path);
    }
    while (e.base) {
        if (depth++ == AGIT_MAX_DELTA_DEPTH) ag_fail(g, AGIT_ERR_LIMIT, "more than %u deltas on each other in '%s.pack'", (unsigned)AGIT_MAX_DELTA_DEPTH, pk->path);
        entry_at(g, pk, e.base, &e, 1);
    }
    return e.type;
}

/* ------------------------------------------------------------------ every object of a pack */

typedef struct by_off {
    uint64_t off;
    uint32_t i;
} by_off;
static int cmp_off(const void *a, const void *b) {
    const uint64_t x = ((const by_off *)a)->off, y = ((const by_off *)b)->off;
    return x < y ? -1 : x > y;
}

/* pk->by_off, and that no two objects are at one place */
static void sort_offsets(agit *g, ag_pack *pk) {
    by_off *a;
    uint32_t *v;
    uint32_t i;
    if (pk->by_off) return;
    a = AG_ARR(g, by_off, (size_t)pk->count + 1);
    for (i = 0; i < pk->count; i++) a[i].off = ag_pack_offset(g, pk, i), a[i].i = i;
    if (pk->count) qsort(a, pk->count, sizeof *a, cmp_off);
    v = AG_ARR(g, uint32_t, (size_t)pk->count + 1);
    for (i = 0; i < pk->count; i++) {
        if (i && a[i].off == a[i - 1].off) bad(g, pk, "its index has two objects at one place");
        v[i] = a[i].i;
    }
    ag_keep(g, v);
    pk->by_off = v;
    ag_free(a);
}

/* where the entry that begins at off ends */
static uint64_t entry_end(agit *g, ag_pack *pk, uint64_t off, uint32_t *self) {
    uint32_t lo = 0, hi = pk->count;
    sort_offsets(g, pk);
    while (lo < hi) {
        const uint32_t m = lo + (hi - lo) / 2;
        const uint64_t x = ag_pack_offset(g, pk, pk->by_off[m]);
        if (x == off) {
            *self = pk->by_off[m];
            return m + 1 < pk->count ? ag_pack_offset(g, pk, pk->by_off[m + 1]) : pk->size - 20;
        }
        if (x < off) lo = m + 1;
        else hi = m;
    }
    bad(g, pk, "the base of a delta is not an object");
}

static uint32_t crc_of(agit *g, ag_pack *pk, uint64_t off, uint64_t end) {
    uint32_t crc = 0;
    while (off < end) {
        size_t n;
        const uint8_t *p = piece(g, pk, off, &n);
        if (n > end - off) n = (size_t)(end - off);
        crc = apack_crc32(crc, p, n);
        off += n;
    }
    return crc;
}

static void sum_file(agit *g, ag_pack *pk, agit_oid *sum) {
    agit_sha1_state s;
    uint64_t at = 0;
    agit_sha1_init(&s);
    while (at < pk->size - 20) {
        size_t n;
        const uint8_t *p = piece(g, pk, at, &n);
        if (n > pk->size - 20 - at) n = (size_t)(pk->size - 20 - at);
        agit_sha1_update(&s, p, n);
        at += n;
        ag_tick(g);
    }
    agit_sha1_final(&s, sum);
}

int ag_pack_verify(agit *g, ag_pack *pk, int (*fn)(agit *g, void *ctx, const agit_oid *id, const ag_obj *o), void *ctx) {
    agit_oid sum, id;
    uint32_t i;
    uint8_t tail[20];
    int rc = 0;
    ag_pack_load(g, pk);
    if (!pk->idx_n) return 0;
    sort_offsets(g, pk);
    sum_file(g, pk, &sum);
    peek(g, pk, pk->size - 20, tail, 20);
    if (memcmp(sum.b, tail, 20)) bad(g, pk, "its checksum is wrong");
    for (i = 1; i < pk->count; i++)
        if (memcmp(pk->names + 20 * (size_t)i - 20, pk->names + 20 * (size_t)i, 20) > 0) bad(g, pk, "its index is not in order");
    for (i = 0; i < pk->count && !rc; i++) {
        const uint32_t k = pk->by_off[i];
        const uint64_t off = ag_pack_offset(g, pk, k), end = i + 1 < pk->count ? ag_pack_offset(g, pk, pk->by_off[i + 1]) : pk->size - 20;
        ag_obj o;
        ag_tick(g);
        if (crc_of(g, pk, off, end) != be32(pk->crcs + 4 * (size_t)k)) bad(g, pk, "the CRC-32 of an object is wrong");
        ag_pack_read(g, pk, off, &o);
        memcpy(id.b, pk->names + 20 * (size_t)k, 20);
        ag_hash(o.type, o.p, o.n, &sum);
        if (!ag_oid_eq(&sum, &id)) ag_fail(g, AGIT_ERR_CORRUPT, "the pack '%s.pack' is damaged: %H is really %H", pk->path, &id, &sum);
        rc = fn ? fn(g, ctx, &id, &o) : 0;
        ag_free(o.p);
    }
    return rc;
}

/* ------------------------------------------------------------------ a pack that comes in */

void ag_ipack_begin(agit *g, ag_ipack *ip) {
    memset(ip, 0, sizeof *ip);
    ip->dir = ag_str(g, "%s/pack", g->odb->dirs[0]);
    ag_mkdirs(g, ip->dir);
    ip->f = ag_temp(g, ip->dir, "tmp_pack_");
    agit_sha1_init(&ip->sha);
}

void ag_ipack_data(agit *g, ag_ipack *ip, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    if (!n) return;
    ag_write(g, ip->f, p, n);
    ip->n += n;
    if (n >= 20) { /* all but the last 20 bytes so far are hashed */
        agit_sha1_update(&ip->sha, ip->tail, ip->n_tail);
        agit_sha1_update(&ip->sha, p, n - 20);
        memcpy(ip->tail, p + n - 20, 20);
        ip->n_tail = 20;
    } else {
        const size_t all = ip->n_tail + n, out = all > 20 ? all - 20 : 0;
        agit_sha1_update(&ip->sha, ip->tail, out);
        memmove(ip->tail, ip->tail + out, ip->n_tail - out);
        memcpy(ip->tail + ip->n_tail - out, p, n);
        ip->n_tail = all - out;
    }
}

typedef struct incoming {
    ag_pack *pk;
    size_t cap;
    ag_map links; /* what the new objects refer to */
    int connected;
    uint32_t *stack;
    size_t n_stack, cap_stack;
} incoming;

static void link_to(agit *g, incoming *in, const agit_oid *id) { *ag_map_at(g, &in->links, id, 1) = 1; }

/* the object of entry i is known: its name, what it needs; one that is here already must be the same */
static void take(agit *g, incoming *in, uint32_t i, const ag_obj *o) {
    struct ag_raw *r = &in->pk->raw[i];
    ag_hash(o->type, o->p, o->n, &r->id);
    r->type = (uint8_t)o->type, r->done = 1;
    if (ag_has(g, &r->id)) {
        ag_obj old;
        ag_get_obj(g, &r->id, 0, &old);
        if (old.type != o->type || old.n != o->n || memcmp(old.p, o->p, o->n)) ag_fail(g, AGIT_ERR_SECURITY, "SHA-1 collision: %H is here with other contents", &r->id);
        ag_free(old.p);
    }
    if (!in->connected || o->type == AGIT_BLOB) return;
    if (o->type == AGIT_TREE) {
        ag_tree t;
        ag_tree_init(&t, o);
        while (ag_tree_next(g, &t))
            if (!AG_IS_SUB(t.mode)) link_to(g, in, &t.id);
    } else if (o->type == AGIT_COMMIT) {
        ag_commit c;
        size_t k;
        ag_commit_parse(g, o, &c);
        link_to(g, in, &c.tree);
        if (!ag_is_shallow(g, &r->id))
            for (k = 0; k < c.n_parents; k++) link_to(g, in, &c.parents[k]);
        ag_free(c.parents);
    } else {
        ag_tag t;
        ag_tag_parse(g, o, &t);
        link_to(g, in, &t.id);
    }
}

static struct ag_raw *new_raw(agit *g, incoming *in) {
    ag_pack *pk = in->pk;
    size_t n = pk->n_raw;
    AG_ROOM(g, pk->raw, n, in->cap, struct ag_raw);
    memset(&pk->raw[n], 0, sizeof *pk->raw);
    pk->raw[n].base = -1;
    pk->n_raw++;
    return &pk->raw[n];
}

typedef struct wait_ { /* deltas by what they are made from */
    agit_oid id;
    uint64_t off;
    uint32_t i;
} wait_;
static int cmp_wait(const void *a, const void *b) {
    const wait_ *x = (const wait_ *)a, *y = (const wait_ *)b;
    const int c = memcmp(x->id.b, y->id.b, 20);
    return c ? c : x->off < y->off ? -1 : x->off > y->off ? 1 : x->i < y->i ? -1 : x->i > y->i;
}

static size_t first_wait(const wait_ *w, size_t n, const agit_oid *id, uint64_t off) {
    size_t lo = 0, hi = n;
    wait_ key;
    key.id = *id, key.off = off, key.i = 0;
    while (lo < hi) {
        const size_t m = lo + (hi - lo) / 2;
        if (cmp_wait(&w[m], &key) < 0) lo = m + 1;
        else hi = m;
    }
    return lo;
}

/* everything that can be made from what is on the stack, depth first: the bases are then still in the cache */
static size_t resolve(agit *g, incoming *in, const wait_ *w, size_t n) {
    static const agit_oid none = {{0}};
    size_t made = 0;
    while (in->n_stack) {
        const uint32_t b = in->stack[--in->n_stack];
        int pass;
        for (pass = 0; pass < 2; pass++) {
            const agit_oid *id = pass ? &in->pk->raw[b].id : &none;
            const uint64_t off = pass ? 0 : in->pk->raw[b].off;
            size_t k = first_wait(w, n, id, off);
            for (; k < n && w[k].off == off && ag_oid_eq(&w[k].id, id); k++) {
                struct ag_raw *r = &in->pk->raw[w[k].i];
                ag_obj o;
                if (r->done) continue;
                ag_tick(g);
                if (in->pk->raw[b].depth >= AGIT_MAX_DELTA_DEPTH) ag_fail(g, AGIT_ERR_LIMIT, "the pack has more than %u deltas on each other", (unsigned)AGIT_MAX_DELTA_DEPTH);
                r->base = (int32_t)b, r->depth = (uint8_t)(in->pk->raw[b].depth + 1);
                ag_pack_read(g, in->pk, r->off, &o);
                take(g, in, w[k].i, &o);
                ag_free(o.p);
                made++;
                AG_ROOM(g, in->stack, in->n_stack, in->cap_stack, uint32_t);
                in->stack[in->n_stack++] = w[k].i;
            }
        }
    }
    return made;
}

static size_t put_header(uint8_t *h, int type, uint64_t size) {
    size_t n = 0;
    h[0] = (uint8_t)(type << 4 | (size & 15));
    for (size >>= 4; size; size >>= 7) h[n++] |= 0x80, h[n] = (uint8_t)(size & 0x7f);
    return n + 1;
}

/* bases that the sender knew we have: they go to the end of the pack, so that it needs nothing else */
static size_t complete(agit *g, incoming *in, const wait_ *w, size_t n) {
    ag_pack *pk = in->pk;
    size_t k, added = 0;
    uint64_t at = pk->size - 20;
    for (k = 0; k < n; k++) {
        struct ag_raw *r;
        ag_obj o;
        ag_buf z = {0};
        uint8_t h[16];
        size_t hn, i;
        if (pk->raw[w[k].i].done || w[k].off || (k && ag_oid_eq(&w[k].id, &w[k - 1].id)) || !ag_find(g, &w[k].id, &o)) continue;
        hn = put_header(h, o.type, o.n);
        ag_deflate(g, 0, 0, o.p, o.n, &z);
        ag_write_at(g, pk->f, at, h, hn);
        ag_write_at(g, pk->f, at + hn, z.p, z.n);
        r = new_raw(g, in);
        r->off = at, r->data = at + hn, r->size = (uint32_t)o.n, r->id = w[k].id, r->in = r->type = (uint8_t)o.type, r->done = 1;
        r->crc = apack_crc32(apack_crc32(0, h, hn), z.p, z.n);
        at += hn + z.n;
        AG_ROOM(g, in->stack, in->n_stack, in->cap_stack, uint32_t);
        in->stack[in->n_stack++] = pk->n_raw - 1;
        added++;
        ag_free(z.p), ag_free(o.p);
        for (i = 0; i < AG_COUNT(pk->win); i++) pk->win[i].n = 0; /* the end of the file has changed */
        pk->size = at + 20;
        ag_write_at(g, pk->f, at, h, 0);
    }
    return added;
}

static int cmp_raw(const void *a, const void *b) {
    const struct ag_raw *x = *(const struct ag_raw *const *)a, *y = *(const struct ag_raw *const *)b;
    const int c = memcmp(x->id.b, y->id.b, 20);
    return c ? c : x->off < y->off ? -1 : x->off > y->off;
}

static void write_index(agit *g, const ag_pack *pk, const char *to, const agit_oid *sum) {
    const uint32_t n = pk->n_raw;
    const struct ag_raw **s = AG_ARR(g, const struct ag_raw *, (size_t)n + 1);
    const size_t cap = 1032 + (size_t)n * 36 + 40;
    uint8_t *x = (uint8_t *)ag_alloc(g, cap);
    uint32_t i, k = 0, n64 = 0;
    size_t len;
    agit_oid own;
    char *dir = ag_dir_of(g, to);
    ag_file *f = ag_temp(g, dir, "tmp_idx_");
    for (i = 0; i < n; i++) s[i] = &pk->raw[i];
    if (n) qsort(s, n, sizeof *s, cmp_raw);
    memcpy(x, "\377tOc\0\0\0\2", 8);
    for (i = 0; i < 256; i++) {
        while (k < n && s[k]->id.b[0] <= i) k++;
        put32(x + 8 + 4 * (size_t)i, k);
    }
    for (i = 0; i < n; i++) {
        const size_t at = 1032 + (size_t)n * 20;
        const uint64_t off = s[i]->off;
        memcpy(x + 1032 + 20 * (size_t)i, s[i]->id.b, 20);
        put32(x + at + 4 * (size_t)i, s[i]->crc);
        if (off < 0x80000000u) put32(x + at + ((size_t)n + i) * 4, (uint32_t)off);
        else {
            uint8_t *q = x + 1032 + (size_t)n * 28 + 8 * (size_t)n64;
            put32(x + at + ((size_t)n + i) * 4, 0x80000000u | n64++);
            put32(q, (uint32_t)(off >> 32)), put32(q + 4, (uint32_t)off);
        }
    }
    len = 1032 + (size_t)n * 28 + 8 * (size_t)n64;
    memcpy(x + len, sum->b, 20);
    agit_sha1(x, len + 20, &own);
    memcpy(x + len + 20, own.b, 20);
    ag_write(g, f, x, len + 40);
    ag_sync(g, f);
    ag_finish(g, f, to);
    ag_free(dir), ag_free(x), ag_free(s);
}

typedef struct ending {
    ag_ipack *ip;
    agit_oid *name;
    int connected;
    uint32_t count;
    ag_pack *pk;
} ending;

static void end_pack(agit *g, void *arg) {
    ending *e = (ending *)arg;
    ag_ipack *ip = e->ip;
    incoming in;
    ag_pack *pk = AG_NEW(g, ag_pack);
    uint8_t head[12];
    uint32_t declared, i;
    uint64_t at = 12;
    size_t n_wait = 0, k, left;
    wait_ *w;
    agit_oid sum;
    char *base, *to;
    ag_stat st;
    memset(&in, 0, sizeof in);
    e->pk = in.pk = pk, in.connected = e->connected;
    pk->path = ip->f->path, pk->f = ip->f, pk->size = ip->n;
    if (pk->size < 32 || peek(g, pk, 0, head, 12) != 12 || memcmp(head, "PACK", 4)) ag_fail(g, AGIT_ERR_CORRUPT, "what came is not a pack");
    if (be32(head + 4) != 2) ag_fail(g, AGIT_ERR_UNSUPPORTED, "a pack of version %u", (unsigned)be32(head + 4));
    declared = be32(head + 8);
    if (declared > AGIT_MAX_PACK_OBJECTS) ag_fail(g, AGIT_ERR_LIMIT, "a pack with %u objects, more than the limit of %u", (unsigned)declared, (unsigned)AGIT_MAX_PACK_OBJECTS);
    agit_sha1_final(&ip->sha, &sum);
    if (memcmp(sum.b, ip->tail, 20)) ag_fail(g, AGIT_ERR_CORRUPT, "the checksum of the pack is wrong: it is damaged or not whole");
    for (i = 0; i < declared; i++) {
        struct ag_raw *r = new_raw(g, &in);
        entry x;
        uint64_t end;
        ag_obj o;
        ag_tick(g);
        if (at >= pk->size - 20) bad(g, pk, "it has fewer objects than it says");
        entry_at(g, pk, at, &x, 0);
        r->off = at, r->data = x.data, r->size = (uint32_t)x.size, r->in = (uint8_t)x.type;
        o.p = inflate(g, pk, x.data, (size_t)x.size, &end), o.n = (size_t)x.size, o.type = x.type;
        if (end > pk->size - 20) bad(g, pk, "it ends too early");
        r->crc = crc_of(g, pk, at, end);
        if (x.type < OFS) {
            take(g, &in, i, &o);
        } else {
            if (x.type == REF) r->id = x.ref;
            n_wait++;
        }
        ag_free(o.p);
        at = end;
    }
    if (at != pk->size - 20) bad(g, pk, "there is more in it than its objects");
    w = AG_ARR(g, wait_, n_wait + 1);
    for (i = 0, k = 0; i < declared; i++) {
        const struct ag_raw *r = &pk->raw[i];
        entry x;
        if (r->done) continue;
        memset(&w[k], 0, sizeof *w);
        w[k].i = i;
        if (r->in == REF) w[k].id = r->id;
        else entry_at(g, pk, r->off, &x, 0), w[k].off = x.base;
        k++;
    }
    if (n_wait) qsort(w, n_wait, sizeof *w, cmp_wait);
    for (i = declared; n_wait && i-- > 0;)
        if (pk->raw[i].done) {
            AG_ROOM(g, in.stack, in.n_stack, in.cap_stack, uint32_t);
            in.stack[in.n_stack++] = i;
        }
    left = n_wait - resolve(g, &in, w, n_wait);
    if (left && complete(g, &in, w, n_wait)) left -= resolve(g, &in, w, n_wait);
    if (left) ag_fail(g, AGIT_ERR_CORRUPT, "the pack has %L deltas whose bases are missing", (uint64_t)left);
    cache_forget(g, pk);
    if (pk->n_raw != declared) { /* another header, another checksum */
        put32(head + 8, pk->n_raw);
        ag_write_at(g, pk->f, 8, head + 8, 4);
        for (k = 0; k < AG_COUNT(pk->win); k++) pk->win[k].n = 0;
        sum_file(g, pk, &sum);
        ag_write_at(g, pk->f, pk->size - 20, sum.b, 20);
    }
    if (in.connected && in.links.n) {
        ag_map have;
        uint64_t size;
        memset(&have, 0, sizeof have);
        for (i = 0; i < pk->n_raw; i++) *ag_map_at(g, &have, &pk->raw[i].id, 1) = 1;
        for (k = 0; k < in.links.cap; k++)
            if (in.links.v[k] && !ag_map_at(g, &have, &in.links.k[k], 0) && !ag_header(g, &in.links.k[k], &size))
                ag_fail(g, AGIT_ERR_CORRUPT, "the pack is not complete: %H is missing", &in.links.k[k]);
        ag_map_free(&have);
    }
    for (k = 0; k < AG_COUNT(pk->win); k++) ag_free(pk->win[k].p), pk->win[k].p = 0;
    *e->name = sum;
    e->count = pk->n_raw;
    pk->f = 0;
    if (!pk->n_raw) return; /* an empty pack: the temporary file goes with the frame */
    base = ag_str(g, "%s/pack-%H", ip->dir, &sum);
    to = ag_str(g, "%s.pack", base);
    if (ag_lstat(g, to, &st) != AG_NONE) return; /* the same one is here */
    ag_sync(g, ip->f);
    ag_finish(g, ip->f, to);
    ip->f = 0;
    to = ag_str(g, "%s.idx", base);
    write_index(g, pk, to, &sum);
}

uint32_t ag_ipack_end(agit *g, ag_ipack *ip, agit_oid *name, int connected) {
    ending e;
    int code;
    memset(&e, 0, sizeof e);
    e.ip = ip, e.name = name, e.connected = connected;
    code = ag_try(g, end_pack, &e, 1);
    if (code) {
        size_t i;
        for (i = 0; i < AG_COUNT(g->odb->cache); i++) ag_free(g->odb->cache[i].p), g->odb->cache[i].p = 0; /* what the failed pack has left there */
        g->odb->cached = 0;
        ag_rethrow(g, code);
    }
    if (ip->f) { /* nothing to keep */
        char *t = ag_strdup(g, ip->f->path);
        ag_close(ip->f);
        ip->f = 0;
        ag_unlink(g, t);
        ag_free(t);
    }
    ag_odb_scan(g);
    return e.count;
}

/* ------------------------------------------------------------------ making deltas */

#define BLOCK 16
#define PRIME 0x01000193u

static uint32_t hash16(const uint8_t *p) {
    uint32_t h = 0;
    int i;
    for (i = 0; i < BLOCK; i++) h = h * PRIME + p[i] + 1;
    return h;
}

static void put_size(ag_buf *b, agit *g, uint64_t v) {
    for (; v > 127; v >>= 7) ag_putc(g, b, (int)(v & 127) | 128);
    ag_putc(g, b, (int)v);
}

static void put_copy(agit *g, ag_buf *b, size_t from, size_t n) {
    while (n) {
        const size_t k = AG_MIN(n, 0x10000), v[2] = {from, k == 0x10000 ? 0 : k};
        uint8_t op[8];
        size_t m = 1;
        unsigned i;
        op[0] = 0x80;
        for (i = 0; i < 7; i++) {
            const uint8_t c = (uint8_t)(i < 4 ? v[0] >> 8 * i : v[1] >> 8 * (i - 4));
            if (c) op[0] = (uint8_t)(op[0] | 1u << i), op[m++] = c;
        }
        ag_put(g, b, op, m);
        from += k, n -= k;
    }
}

static void put_text(agit *g, ag_buf *b, const uint8_t *p, size_t n) {
    while (n) {
        const size_t k = AG_MIN(n, 127);
        ag_putc(g, b, (int)k);
        ag_put(g, b, p, k);
        p += k, n -= k;
    }
}

/* b out of a in fewer than max bytes; NULL when that is not possible */
uint8_t *ag_delta_make(agit *g, const uint8_t *a, size_t an, const uint8_t *b, size_t bn, size_t max, size_t *n) {
    uint32_t *head, h = 0, top = 1;
    size_t cap = 1024, i, from = 0, at = 0;
    ag_buf out = {0};
    int ready = 0;
    if (an < BLOCK || bn < BLOCK || an > UINT32_MAX / 2) return 0;
    while (cap < an / BLOCK * 2 && cap < (size_t)1 << 22) cap *= 2;
    head = (uint32_t *)ag_zalloc(g, cap * sizeof *head);
    for (i = an / BLOCK; i-- > 0;) { /* the first of equal blocks wins */
        const uint32_t x = hash16(a + i * BLOCK);
        head[(x ^ x >> 15) & (cap - 1)] = (uint32_t)(i * BLOCK) + 1;
    }
    for (i = 0; i < BLOCK - 1; i++) top *= PRIME;
    put_size(&out, g, an), put_size(&out, g, bn);
    while (at + BLOCK <= bn && out.n + (at - from) < max) {
        uint32_t c;
        if (!ready) h = hash16(b + at), ready = 1;
        c = head[(h ^ h >> 15) & (cap - 1)];
        if (c && !memcmp(a + c - 1, b + at, BLOCK)) {
            size_t s = c - 1, t = at, k = BLOCK;
            while (s + k < an && t + k < bn && a[s + k] == b[t + k]) k++;
            while (s && t > from && a[s - 1] == b[t - 1]) s--, t--, k++;
            put_text(g, &out, b + from, t - from);
            put_copy(g, &out, s, k);
            at = from = t + k;
            ready = 0;
        } else {
            if (at + BLOCK < bn) h = (h - (b[at] + 1u) * top) * PRIME + b[at + BLOCK] + 1;
            at++;
        }
    }
    ag_free(head);
    put_text(g, &out, b + from, bn - from);
    if (out.n >= max) {
        ag_free(out.p);
        return 0;
    }
    *n = out.n;
    return (uint8_t *)out.p;
}

/* ------------------------------------------------------------------ writing a pack */

typedef struct obj {
    const ag_want *w;
    ag_pack *pk; /* where it is packed; NULL: loose */
    uint64_t off, data, end, out;
    uint64_t size;
    int32_t base; /* a delta from that one */
    uint8_t type, reuse, is_base, state;
    uint8_t depth;
    uint8_t *delta; /* new, deflated */
    uint32_t delta_n, delta_z;
} obj;

typedef struct maker {
    obj *o;
    size_t n;
    agit_sha1_state sha;
    uint64_t at;
    ag_sink sink;
    void *ctx;
} maker;

static void emit(agit *g, maker *m, const void *p, size_t n) {
    agit_sha1_update(&m->sha, p, n);
    m->at += n;
    m->sink(g, m->ctx, p, n);
}

static int cmp_like(const void *a, const void *b) { /* kind, name, the largest first: what follows is made from it */
    const obj *x = *(const obj *const *)a, *y = *(const obj *const *)b;
    if (x->type != y->type) return x->type < y->type ? -1 : 1;
    if (x->w->hint != y->w->hint) return x->w->hint < y->w->hint ? -1 : 1;
    if (x->size != y->size) return x->size > y->size ? -1 : 1;
    return x < y ? -1 : x > y;
}

static void find_deltas(agit *g, maker *m) {
    obj **s = AG_ARR(g, obj *, m->n + 1);
    struct {
        obj *o;
        uint8_t *p;
    } win[MAKE_WINDOW];
    size_t n = 0, i, k, held = 0;
    memset(win, 0, sizeof win);
    for (i = 0; i < m->n; i++) {
        obj *o = &m->o[i];
        if (o->base < 0 && o->size >= 50 && o->size <= (32u << 20)) s[n++] = o;
    }
    if (n) qsort(s, n, sizeof *s, cmp_like);
    for (i = 0; i < n; i++) {
        obj *o = s[i];
        ag_obj d;
        const size_t slot = i % MAKE_WINDOW;
        uint8_t *best = 0;
        size_t best_n = (size_t)o->size / 2;
        obj *from = 0;
        ag_tick(g);
        ag_get_obj(g, &o->w->id, 0, &d);
        for (k = 1; k < MAKE_WINDOW && !o->is_base; k++) {
            obj *b = win[(i + MAKE_WINDOW - k) % MAKE_WINDOW].o;
            uint8_t *t;
            size_t tn;
            if (!b || b->type != o->type) break;
            if (b->depth >= MAKE_DEPTH || b->size / 32 > o->size || (o->pk && b->pk == o->pk) /* it was tried when that pack was made */) continue;
            if (!(t = ag_delta_make(g, win[(i + MAKE_WINDOW - k) % MAKE_WINDOW].p, (size_t)b->size, d.p, d.n, best_n, &tn))) continue;
            ag_free(best);
            best = t, best_n = tn, from = b;
        }
        if (best) {
            ag_buf z = {0};
            ag_deflate(g, 0, 0, best, best_n, &z);
            o->delta = (uint8_t *)z.p, o->delta_n = (uint32_t)best_n, o->delta_z = (uint32_t)z.n;
            o->base = (int32_t)(from - m->o), o->reuse = 0, o->depth = (uint8_t)(from->depth + 1);
            ag_free(best);
        }
        if (win[slot].p) held -= (size_t)win[slot].o->size, ag_free(win[slot].p);
        win[slot].o = o, win[slot].p = d.p;
        held += d.n;
        for (k = 1; k < MAKE_WINDOW && held > (128u << 20); k++) { /* not more than that in memory */
            const size_t q = (slot + k) % MAKE_WINDOW;
            if (win[q].p) held -= (size_t)win[q].o->size, ag_free(win[q].p), win[q].p = 0, win[q].o = 0;
        }
    }
    for (k = 0; k < MAKE_WINDOW; k++) ag_free(win[k].p);
    ag_free(s);
}

static void write_one(agit *g, maker *m, obj *o) {
    uint8_t h[32];
    size_t n;
    o->out = m->at;
    n = put_header(h, o->base >= 0 ? OFS : o->type, o->base >= 0 && o->delta ? o->delta_n : o->size);
    if (o->base >= 0) {
        uint64_t back = o->out - m->o[o->base].out;
        uint8_t t[12];
        size_t k = sizeof t;
        t[--k] = (uint8_t)(back & 127);
        while (back >>= 7) t[--k] = (uint8_t)(128 | (--back & 127));
        memcpy(h + n, t + k, sizeof t - k);
        n += sizeof t - k;
    }
    if (o->reuse) {
        uint64_t at = o->data;
        uint32_t self;
        entry_end(g, o->pk, o->off, &self);
        if (crc_of(g, o->pk, o->off, o->end) != be32(o->pk->crcs + 4 * (size_t)self)) bad(g, o->pk, "the CRC-32 of an object is wrong");
        emit(g, m, h, n);
        while (at < o->end) {
            size_t k;
            const uint8_t *p = piece(g, o->pk, at, &k);
            if (k > o->end - at) k = (size_t)(o->end - at);
            emit(g, m, p, k);
            at += k;
        }
    } else if (o->delta) {
        emit(g, m, h, n);
        emit(g, m, o->delta, o->delta_z);
        ag_free(o->delta);
        o->delta = 0;
    } else {
        ag_obj d;
        ag_buf z = {0};
        ag_get_obj(g, &o->w->id, 0, &d);
        ag_deflate(g, 0, 0, d.p, d.n, &z);
        emit(g, m, h, n);
        emit(g, m, z.p, z.n);
        ag_free(z.p), ag_free(d.p);
    }
    o->state = 2;
}

void ag_pack_objects(agit *g, ag_wants *w, int deltas, ag_sink sink, void *ctx, agit_oid *trailer) {
    maker m;
    size_t i;
    uint8_t head[12];
    ag_map at;
    memset(&m, 0, sizeof m), memset(&at, 0, sizeof at);
    m.sink = sink, m.ctx = ctx, m.n = w->n;
    if (w->n > AGIT_MAX_PACK_OBJECTS) ag_fail(g, AGIT_ERR_LIMIT, "more than %u objects for one pack", (unsigned)AGIT_MAX_PACK_OBJECTS);
    m.o = (obj *)ag_zalloc(g, ag_mul(g, w->n + 1, sizeof *m.o));
    for (i = 0; i < w->n; i++) *ag_map_at(g, &at, &w->a[i].id, 1) = (uint32_t)i + 1;
    if (!g->odb->scanned) ag_odb_scan(g);
    for (i = 0; i < w->n; i++) {
        obj *o = &m.o[i];
        ag_pack *pk;
        uint32_t k = 0, self;
        entry e;
        o->w = &w->a[i], o->base = -1;
        for (pk = g->odb->packs; pk; pk = pk->next) {
            ag_pack_load(g, pk);
            if (ag_pack_find(pk, &o->w->id, &k)) break;
        }
        o->type = (uint8_t)ag_header(g, &o->w->id, &o->size);
        if (!o->type) ag_fail(g, AGIT_ERR_NOTFOUND, "the object %H is missing", &o->w->id);
        if (!pk) continue;
        o->pk = pk, o->off = ag_pack_offset(g, pk, k);
        entry_at(g, pk, o->off, &e, 1);
        o->data = e.data, o->end = entry_end(g, pk, o->off, &self);
        if (e.base) { /* taken as it is when its base comes along */
            agit_oid id;
            const uint32_t *b;
            entry_end(g, pk, e.base, &self);
            memcpy(id.b, pk->names + 20 * (size_t)self, 20);
            b = ag_map_at(g, &at, &id, 0);
            if (b) o->base = (int32_t)(*b - 1), o->reuse = 1, o->delta_n = 0, o->size = e.size;
        } else o->reuse = 1;
    }
    ag_map_free(&at);
    for (i = 0; i < m.n; i++) { /* a base may be in another pack here and a delta there, even one from this: no circles */
        obj *o = &m.o[i], *b;
        int steps = 0;
        for (b = o; b->base >= 0 && b->reuse && ++steps <= AGIT_MAX_DELTA_DEPTH; b = &m.o[b->base]) {}
        if (steps > MAKE_DEPTH || (b->base >= 0 && b->reuse)) {
            o->base = -1, o->reuse = 0;
            ag_header(g, &o->w->id, &o->size);
        } else o->depth = (uint8_t)steps;
    }
    for (i = 0; i < m.n; i++)
        if (m.o[i].base >= 0) m.o[m.o[i].base].is_base = 1;
    if (deltas) find_deltas(g, &m);
    agit_sha1_init(&m.sha);
    memcpy(head, "PACK\0\0\0\2", 8);
    put32(head + 8, (uint32_t)w->n);
    emit(g, &m, head, 12);
    for (i = 0; i < m.n; i++) { /* a base comes before what is made from it */
        obj *o = &m.o[i];
        ag_tick(g);
        while (o->state != 2) {
            obj *b = o;
            while (b->base >= 0 && m.o[b->base].state != 2) b = &m.o[b->base];
            write_one(g, &m, b);
        }
    }
    agit_sha1_final(&m.sha, trailer);
    sink(g, ctx, trailer->b, 20);
    for (i = 0; i < m.n; i++) ag_free(m.o[i].delta);
    ag_free(m.o);
}
