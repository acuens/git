/*
 * agit_hash.c - SHA-1 (RFC 3174, FIPS 180-4), which names the objects of a repository.
 */
#include "agit_internal.h"
#ifdef AGIT_NO_NET
#include "acuens_pack.h"

uint32_t apack_crc32(uint32_t c, const void *data, size_t n) { /* in place of the one with large tables: agit_dep.h */
    static const uint32_t t[16] = {0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
                                   0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c, 0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c};
    const uint8_t *p = (const uint8_t *)data;
    for (c = ~c; n--; p++) c ^= *p, c = c >> 4 ^ t[c & 15], c = c >> 4 ^ t[c & 15];
    return ~c;
}
#endif

#define ROL(x, n) ((x) << (n) | (x) >> (32 - (n)))

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static AG_NOINLINE void block(uint32_t h[5], const uint8_t *p) {
    uint32_t w[16], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], t;
    int i;
    for (i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 16) w[i] = be32(p + 4 * i);
        else {
            t = w[(i + 13) & 15] ^ w[(i + 8) & 15] ^ w[(i + 2) & 15] ^ w[i & 15];
            w[i & 15] = ROL(t, 1);
        }
        if (i < 20) f = d ^ (b & (c ^ d)), k = 0x5A827999u;
        else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1u;
        else if (i < 60) f = (b & c) | (d & (b | c)), k = 0x8F1BBCDCu;
        else f = b ^ c ^ d, k = 0xCA62C1D6u;
        t = ROL(a, 5) + f + e + k + w[i & 15];
        e = d, d = c, c = ROL(b, 30), b = a, a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
}

void agit_sha1_init(agit_sha1_state *s) {
    static const uint32_t iv[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    memcpy(s->h, iv, sizeof iv);
    s->n = 0;
}

void agit_sha1_update(agit_sha1_state *s, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    size_t have = (size_t)(s->n & 63);
    if (!n) return;
    s->n += n;
    if (have) {
        const size_t k = AG_MIN(64 - have, n);
        memcpy(s->buf + have, p, k);
        p += k, n -= k;
        if (have + k < 64) return;
        block(s->h, s->buf);
    }
    for (; n >= 64; p += 64, n -= 64) block(s->h, p);
    if (n) memcpy(s->buf, p, n);
}

void agit_sha1_final(agit_sha1_state *s, agit_oid *out) {
    static const uint8_t pad[64] = {0x80};
    const uint64_t bits = s->n * 8;
    uint8_t len[8];
    int i;
    for (i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - 8 * i));
    agit_sha1_update(s, pad, (size_t)(((55 - s->n) & 63) + 1));
    agit_sha1_update(s, len, 8);
    for (i = 0; i < 20; i++) out->b[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i & 3)));
}

void agit_sha1(const void *p, size_t n, agit_oid *out) {
    agit_sha1_state s;
    agit_sha1_init(&s);
    agit_sha1_update(&s, p, n);
    agit_sha1_final(&s, out);
}

void ag_hash(int type, const void *p, size_t n, agit_oid *out) {
    agit_sha1_state s;
    char head[32], *end = head + sizeof head, *h = end; /* "blob 123" and the NUL, from behind */
    const char *name = ag_type_name(type);
    size_t k = strlen(name);
    uint64_t v = n;
    *--h = 0;
    do *--h = (char)('0' + v % 10);
    while (v /= 10);
    *--h = ' ';
    while (k) *--h = name[--k];
    agit_sha1_init(&s);
    agit_sha1_update(&s, h, (size_t)(end - h));
    agit_sha1_update(&s, p, n);
    agit_sha1_final(&s, out);
}

int agit_hash_object(int type, const void *data, size_t n, agit_oid *out) {
    if (type < AGIT_COMMIT || type > AGIT_TAG || !out || (n && !data)) return AGIT_ERR_ARG;
    ag_hash(type, data, n, out);
    return AGIT_OK;
}

const char *ag_type_name(int type) { /* one string: a table of addresses is larger */
    return &"?\0\0\0\0\0\0commit\0tree\0\0\0blob\0\0\0tag"[type >= 1 && type <= 4 ? 7 * type : 0];
}

int ag_type_of(const char *s, size_t n) {
    int i;
    for (i = 1; i <= 4; i++)
        if (strlen(ag_type_name(i)) == n && !memcmp(ag_type_name(i), s, n)) return i;
    return 0;
}
