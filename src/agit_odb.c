/*
 * agit_odb.c - the object database: loose files, and the packs by way of agit_pack.c. What is read
 * from a loose file is only believed when its length and its name are right.
 */
#include "agit_internal.h"

#include "acuens_pack.h"

#define LOOSE_MAX ((size_t)AGIT_MAX_OBJECT_BYTES + (AGIT_MAX_OBJECT_BYTES >> 8) + 4096) /* Deflate can make data longer */

/* ------------------------------------------------------------------ where objects are */

/* path is in the directory i. The first one is written to, and things are removed there: neither it nor what is in it may be
 * a link. The others are only read */
static void own(agit *g, size_t i, const char *path) {
    if (!i) ag_free(ag_own(g, g->common, path + strlen(g->common) + 1));
}

static void add_dir(agit *g, const char *dir, int depth) {
    ag_odb *d = g->odb;
    char *file, *text, *s, *kept;
    size_t i;
    for (i = 0; i < d->n_dirs; i++)
        if (!strcmp(d->dirs[i], dir)) return;
    kept = ag_strdup(g, dir);
    d->dirs = (char **)ag_realloc(g, d->dirs, (d->n_dirs + 1) * sizeof *d->dirs);
    d->dirs[d->n_dirs++] = kept;
    ag_keep(g, kept), ag_keep(g, d->dirs);
    if (depth >= 5) return;
    file = ag_str(g, "%s/info/alternates", dir);
    own(g, (size_t)depth, file);
    text = ag_slurp(g, file, 1 << 20, 0);
    for (s = text; s && *s;) {
        char *e = s + strcspn(s, "\n"), *next = *e ? e + 1 : e;
        if (e > s && e[-1] == '\r') e[-1] = 0;
        *e = 0;
        if (*s && *s != '#') {
            char *j = ag_join(g, dir, s), *p = ag_abs(g, j);
            if (ag_isdir(g, p)) add_dir(g, p, depth + 1);
            ag_free(p), ag_free(j);
        }
        s = next;
    }
    ag_free(text), ag_free(file);
}

void ag_odb_open(agit *g) {
    char *dir = ag_str(g, "%s/objects", g->common);
    g->odb = AG_NEW(g, ag_odb);
    ag_keep(g, g->odb);
    add_dir(g, dir, 0);
    ag_free(dir);
}

static void forget_packs(ag_odb *d) {
    size_t i;
    for (i = 0; i < AG_COUNT(d->cache); i++) ag_free(d->cache[i].p);
    memset(d->cache, 0, sizeof d->cache);
    d->cached = 0;
    while (d->packs) {
        ag_pack *p = d->packs;
        d->packs = p->next;
        ag_pack_close(p);
    }
    d->scanned = 0;
}

void ag_odb_shut(agit *g) {
    size_t i;
    forget_packs(g->odb);
    for (i = 0; i < 256; i++) g->odb->loose[i].read = 0;
}

void ag_odb_free(agit *g) {
    ag_odb *d = g->odb;
    size_t i;
    if (!d) return;
    forget_packs(d);
    for (i = 0; i < 256; i++) ag_free(d->loose[i].a);
    for (i = 0; i < d->n_dirs; i++) ag_free(d->dirs[i]);
    ag_free(d->dirs), ag_free(d);
    g->odb = 0;
}

/* new packs of every directory; those that are known stay as they are */
void ag_odb_scan(agit *g) {
    ag_odb *d = g->odb;
    size_t i, k, n;
    for (i = 0; i < d->n_dirs; i++) {
        char *dir = ag_str(g, "%s/pack", d->dirs[i]);
        ag_name *a = (own(g, i, dir), ag_list(g, dir, &n));
        for (k = 0; k < n; k++) {
            char *s = a[k].name, *path, *file;
            ag_pack *p, **at;
            ag_stat st;
            if (a[k].kind != AG_FILE || !ag_ends(s, ".idx") || !ag_starts(s, "pack-")) continue;
            path = ag_str(g, "%s/%S", dir, s, strlen(s) - 4);
            for (p = d->packs; p && strcmp(p->path, path); p = p->next) {}
            file = ag_str(g, "%s.pack", path);
            if (!p && ag_lstat(g, file, &st) == AG_FILE) {
                ag_stat keep;
                p = AG_NEW(g, ag_pack);
                p->path = path, p->size = st.size, p->mtime = st.mtime;
                memcpy(file + strlen(path), ".keep", 6);
                p->keep = ag_lstat(g, file, &keep) != AG_NONE || i > 0;
                for (at = &d->packs; *at && (*at)->mtime > p->mtime; at = &(*at)->next) {} /* the newest first */
                p->next = *at, *at = p;
                ag_keep(g, path), ag_keep(g, p);
            } else ag_free(path);
            ag_free(file);
        }
        ag_free(dir);
        while (n) ag_free(a[--n].name);
        ag_free(a);
    }
    d->scanned = 1;
}

void ag_odb_rescan(agit *g) {
    size_t i;
    for (i = 0; i < 256; i++) g->odb->loose[i].read = 0;
    ag_odb_scan(g);
}

char *ag_loose_path(agit *g, const char *dir, const agit_oid *id) {
    char hex[41];
    agit_oid_text(id, hex);
    return ag_str(g, "%s/%S/%s", dir, hex, (size_t)2, hex + 2);
}

static ag_pack *in_pack(agit *g, const agit_oid *id, uint32_t *at) {
    ag_pack *p;
    int tries;
    for (tries = 0; tries < 5; tries++) {
        if (!g->odb->scanned) ag_odb_scan(g);
        for (p = g->odb->packs; p; p = p->next) {
            ag_pack_load(g, p);
            if (ag_pack_find(p, id, at)) return p;
        }
        if (g->odb->scanned) break; /* else one has vanished */
    }
    return 0;
}

static char *in_file(agit *g, const agit_oid *id) {
    size_t i;
    for (i = 0; i < g->odb->n_dirs; i++) {
        char *path = ag_loose_path(g, g->odb->dirs[i], id);
        ag_stat st;
        if (ag_lstat(g, path, &st) == AG_FILE) {
            own(g, i, path);
            return path;
        }
        ag_free(path);
    }
    return 0;
}

int ag_has(agit *g, const agit_oid *id) {
    uint32_t at;
    char *path;
    if (in_pack(g, id, &at)) return 1;
    path = in_file(g, id);
    ag_free(path);
    return path != 0;
}

/* ------------------------------------------------------------------ loose objects */

static void zdec_drop(ag_rt *rt, void *p) {
    (void)rt;
    apack_zdec_free(*(apack_zdec **)p);
}

/* "commit 123" and a zero: its length, 0 when it is not that */
static size_t loose_header(const char *p, size_t n, int *type, uint64_t *size) {
    const char *z = (const char *)memchr(p, 0, n), *sp = z ? (const char *)memchr(p, ' ', (size_t)(z - p)) : 0;
    if (!sp || (*type = ag_type_of(p, (size_t)(sp - p))) == 0 || (sp[1] == '0' && z - sp != 2) || !ag_number(sp + 1, (size_t)(z - sp - 1), 10, UINT64_MAX, size)) return 0;
    return (size_t)(z - p) + 1;
}

/* o->p stays NULL when only the header is wanted */
static void loose(agit *g, const char *path, ag_obj *o, uint64_t *size, int only_header) {
    size_t n = 0, at = 0, used, made, head, got = 0;
    char *z = ag_slurp(g, path, LOOSE_MAX, &n), first[64];
    apack_zdec **d = (apack_zdec **)ag_zalloc_drop(g, sizeof *d, zdec_drop);
    int rc;
    memset(o, 0, sizeof *o);
    if (!z) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' has disappeared", path);
    if (apack_zdec_new(d, APACK_ZLIB, (uint64_t)AGIT_MAX_OBJECT_BYTES + 64) != APACK_OK) ag_nomem(g->rt);
    do {
        rc = apack_zdec_run(*d, z + at, n - at, &used, first + got, sizeof first - got, &made, 1);
        at += used, got += made;
    } while (rc == APACK_OK && got < sizeof first && (used || made));
    head = rc < 0 ? 0 : loose_header(first, got, &o->type, size);
    if (rc == APACK_ERR_NOMEM) ag_nomem(g->rt);
    if (!head) ag_fail(g, AGIT_ERR_CORRUPT, "the object file '%s' is damaged", path);
    if (*size > AGIT_MAX_OBJECT_BYTES) ag_fail(g, AGIT_ERR_LIMIT, "the object in '%s' has %L bytes, more than the limit", path, *size);
    if (!only_header) {
        const size_t want = (size_t)*size;
        uint8_t over;
        got -= head;
        if (got > want) ag_fail(g, AGIT_ERR_CORRUPT, "the object file '%s' has more in it than it says", path);
        o->p = (uint8_t *)ag_alloc(g, want + 1), o->n = want;
        memcpy(o->p, first + head, got);
        while (rc == APACK_OK) {
            const int full = got == want;
            rc = apack_zdec_run(*d, z + at, n - at, &used, full ? &over : o->p + got, full ? 1 : want - got, &made, 1);
            at += used;
            if (full && made) rc = APACK_ERR_CORRUPT;
            else got += made;
            if (rc == APACK_OK && !used && !made) rc = APACK_ERR_CORRUPT;
        }
        if (rc == APACK_ERR_NOMEM) ag_nomem(g->rt);
        if (rc != APACK_END || got != want || at != n) ag_fail(g, AGIT_ERR_CORRUPT, "the object file '%s' is damaged", path);
        o->p[want] = 0;
    }
    apack_zdec_free(*d);
    *d = 0;
    ag_free(d), ag_free(z);
}

void ag_loose_read(agit *g, const char *path, const agit_oid *id, ag_obj *o, int check) {
    uint64_t size;
    agit_oid real;
    loose(g, path, o, &size, 0);
    if (!check) return;
    ag_hash(o->type, o->p, o->n, &real);
    if (!ag_oid_eq(&real, id)) ag_fail(g, AGIT_ERR_CORRUPT, "the object file '%s' holds another object, %H", path, &real);
}

static int is_empty_tree(const agit_oid *id) { /* git knows this one without having it: git diff 4b825dc... shows everything */
    static const agit_oid empty = {{0x4b, 0x82, 0x5d, 0xc6, 0x42, 0xcb, 0x6e, 0xb9, 0xa0, 0x60, 0xe5, 0x4b, 0xf8, 0xd6, 0x92, 0x88, 0xfb, 0xee, 0x49, 0x04}};
    return ag_oid_eq(id, &empty);
}

int ag_find(agit *g, const agit_oid *id, ag_obj *o) {
    uint32_t at;
    ag_pack *p = in_pack(g, id, &at);
    char *path;
    if (p) {
        ag_pack_read(g, p, ag_pack_offset(g, p, at), o);
        return 1;
    }
    if (!(path = in_file(g, id))) {
        if (!is_empty_tree(id)) return 0;
        o->type = AGIT_TREE, o->n = 0, o->p = (uint8_t *)ag_strdup(g, "");
        return 1;
    }
    ag_loose_read(g, path, id, o, 1);
    ag_free(path);
    return 1;
}

void ag_get_obj(agit *g, const agit_oid *id, int type, ag_obj *o) {
    if (!ag_find(g, id, o)) {
        ag_odb_rescan(g); /* another process may have packed it */
        if (!ag_find(g, id, o)) ag_lost(g, id);
    }
    if (type && o->type != type) ag_fail(g, AGIT_ERR_CORRUPT, "the object %H is a %s, not a %s", id, ag_type_name(o->type), ag_type_name(type));
}

int ag_header(agit *g, const agit_oid *id, uint64_t *size) {
    uint32_t at;
    ag_pack *p = in_pack(g, id, &at);
    ag_obj o;
    char *path;
    if (p) return ag_pack_header(g, p, ag_pack_offset(g, p, at), size);
    if (!(path = in_file(g, id))) return *size = 0, is_empty_tree(id) ? AGIT_TREE : 0;
    loose(g, path, &o, size, 1);
    ag_free(path);
    return o.type;
}

/* an object that nobody has used for long is used again: a gc that is running must not take it for waste */
static void freshen(agit *g, const agit_oid *id) {
    uint32_t at;
    char *path = in_file(g, id);
    const ag_pack *pk = path ? 0 : in_pack(g, id, &at);
    ag_stat st;
    if (pk) path = ag_str(g, "%s.pack", pk->path);
    if (path && ag_lstat(g, path, &st) == AG_FILE && st.mtime < ag_now(0) - 86400) ag_utime(g, path, ag_now(0));
    ag_free(path);
}

int ag_put_obj(agit *g, int type, const void *p, size_t n, agit_oid *out) {
    char *path, *dir;
    ag_buf z = {0}, head = {0};
    ag_file *f;
    ag_stat st;
    if (n > AGIT_MAX_OBJECT_BYTES) ag_fail(g, AGIT_ERR_LIMIT, "an object of %L bytes is over the limit of %u", (uint64_t)n, (unsigned)AGIT_MAX_OBJECT_BYTES);
    if (!n) p = "";
    ag_hash(type, p, n, out);
    if (ag_has(g, out)) {
        freshen(g, out);
        return 0;
    }
    path = ag_loose_path(g, g->odb->dirs[0], out);
    own(g, 0, path);
    dir = ag_strndup(g, path, strlen(path) - 39);
    ag_mkdirs(g, dir);
    ag_fmt(g, &head, "%s %L%c", ag_type_name(type), (uint64_t)n, 0);
    ag_deflate(g, head.p, head.n, p, n, &z);
    f = ag_temp(g, dir, "tmp_obj_");
    ag_write(g, f, z.p, z.n);
    if (ag_lstat(g, path, &st) == AG_NONE) ag_finish(g, f, path);
    else ag_drop(g, f);
    if (g->odb->loose[out->b[0]].read) g->odb->loose[out->b[0]].read = 0;
    ag_free(head.p), ag_free(z.p), ag_free(dir), ag_free(path);
    return 1;
}

/* one directory "xx": its names, fn != 0 stops */
static int each_in(agit *g, size_t at, unsigned first, int (*fn)(agit *g, void *ctx, const agit_oid *id, const char *path), void *ctx) {
    char *sub = ag_str(g, "%s/%02x", g->odb->dirs[at], first), hex[41];
    size_t n = 0, i;
    int rc = 0;
    ag_name *a = (own(g, at, sub), ag_list(g, sub, &n));
    for (i = 0; i < n; i++) {
        agit_oid id;
        if (!rc && a[i].kind == AG_FILE && strlen(a[i].name) == 38) {
            memcpy(hex, sub + strlen(sub) - 2, 2), memcpy(hex + 2, a[i].name, 39);
            if (ag_oid_hex(hex, &id)) {
                char *path = ag_in(g, sub, a[i].name);
                rc = fn(g, ctx, &id, path);
                ag_free(path);
            }
        }
        ag_free(a[i].name);
    }
    ag_free(a), ag_free(sub);
    return rc;
}

int ag_loose_each(agit *g, int (*fn)(agit *g, void *ctx, const agit_oid *id, const char *path), void *ctx) {
    unsigned i;
    int rc = 0;
    for (i = 0; i < 256 && !rc; i++) rc = each_in(g, 0, i, fn, ctx);
    return rc;
}

/* ------------------------------------------------------------------ abbreviations */

static int note_name(agit *g, void *ctx, const agit_oid *id, const char *path) {
    const unsigned k = *(const unsigned *)ctx;
    ag_odb *d = g->odb;
    (void)path;
    AG_ROOM(g, d->loose[k].a, d->loose[k].n, d->loose[k].cap, agit_oid);
    ag_keep(g, d->loose[k].a);
    d->loose[k].a[d->loose[k].n++] = *id;
    return 0;
}

static void read_names(agit *g, unsigned k) {
    ag_odb *d = g->odb;
    size_t i;
    if (d->loose[k].read) return;
    d->loose[k].n = 0;
    for (i = 0; i < d->n_dirs; i++) each_in(g, i, k, note_name, &k);
    d->loose[k].read = 1;
}

static size_t common(const agit_oid *a, const agit_oid *b) { /* digits that are the same */
    size_t i;
    for (i = 0; i < 20 && a->b[i] == b->b[i]; i++) {}
    return i == 20 ? 40 : 2 * i + ((a->b[i] ^ b->b[i]) < 16);
}

/* the first name in a pack that is not below id */
static uint32_t lower(const ag_pack *p, const agit_oid *id) {
    uint32_t lo = 0, hi = p->count;
    while (lo < hi) {
        const uint32_t m = lo + (hi - lo) / 2;
        if (memcmp(p->names + 20 * (size_t)m, id->b, 20) < 0) lo = m + 1;
        else hi = m;
    }
    return lo;
}

int ag_abbrev_find(agit *g, const char *hex, size_t n, agit_oid *out) {
    agit_oid lo;
    char full[41];
    ag_pack *p;
    size_t i;
    int found = 0;
    if (n > 40) return 0;
    memset(full, '0', 40), full[40] = 0;
    memcpy(full, hex, n);
    if (!ag_oid_hex(full, &lo)) return 0;
    if (!g->odb->scanned) ag_odb_scan(g);
    for (p = g->odb->packs; p && found < 2; p = p->next) {
        uint32_t at;
        ag_pack_load(g, p);
        for (at = lower(p, &lo); at < p->count && found < 2; at++) {
            agit_oid id;
            memcpy(id.b, p->names + 20 * (size_t)at, 20);
            if (common(&id, &lo) < n) break;
            if (!found) *out = id, found = 1;
            else if (!ag_oid_eq(&id, out)) found = 2;
        }
    }
    read_names(g, lo.b[0]);
    for (i = 0; i < g->odb->loose[lo.b[0]].n && found < 2; i++) {
        const agit_oid *id = &g->odb->loose[lo.b[0]].a[i];
        if (common(id, &lo) < n) continue;
        if (!found) *out = *id, found = 1;
        else if (!ag_oid_eq(id, out)) found = 2;
    }
    return found;
}

size_t ag_abbrev_len(agit *g, const agit_oid *id, size_t least) {
    ag_pack *p;
    uint64_t total = 0;
    size_t i, len = least;
    if (!g->odb) return 7;
    if (!g->odb->scanned) ag_odb_scan(g);
    if (!len) {
        const char *v = ag_get(g, "core.abbrev");
        uint64_t x;
        if (v && ag_number(v, strlen(v), 10, 40, &x) && x >= 4) len = (size_t)x;
        else if (v && !ag_icmp(v, "no")) len = 40;
    }
    if (!len) { /* so many that two of the objects are not likely to share them */
        unsigned bits = 1;
        for (p = g->odb->packs; p; p = p->next) ag_pack_load(g, p), total += p->count;
        while (total >>= 1) bits++;
        len = AG_MAX(7, (bits + 1) / 2);
    }
    if (!id) return AG_MIN(len, 40);
    for (p = g->odb->packs; p; p = p->next) {
        uint32_t at, k;
        ag_pack_load(g, p);
        at = lower(p, id);
        for (k = at ? at - 1 : 0; k < p->count && k <= at + 1; k++) {
            agit_oid x;
            size_t c;
            memcpy(x.b, p->names + 20 * (size_t)k, 20);
            c = common(&x, id);
            if (c < 40) len = AG_MAX(len, c + 1);
        }
    }
    read_names(g, id->b[0]);
    for (i = 0; i < g->odb->loose[id->b[0]].n; i++) {
        const size_t c = common(&g->odb->loose[id->b[0]].a[i], id);
        if (c < 40) len = AG_MAX(len, c + 1);
    }
    return AG_MIN(len, 40);
}
