/*
 * agit_index.c - .git/index, versions 2 and 3: read with every length, order, name and the checksum
 * checked, written through index.lock.
 */
#include "agit_internal.h"

#include <stdlib.h>

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }

char *ag_index_path(agit *g) {
    const char *e = ag_getenv(g, "GIT_INDEX_FILE");
    return e && *e ? ag_abs(g, e) : ag_str(g, "%s/index", g->dir);
}

static int cmp(const ag_ent *a, const char *path, int stage) {
    const int c = strcmp(a->path, path);
    return c ? c : (int)AG_STAGE(a) - stage;
}

/* ------------------------------------------------------------------ reading */

void ag_index_parse(agit *g, ag_index *ix, const uint8_t *p, size_t n) {
    uint32_t version, count, i;
    size_t at = 12, total = 0;
    agit_oid sum;
    static const agit_oid zero = {{0}};
    if (n < 32 || memcmp(p, "DIRC", 4)) ag_fail(g, AGIT_ERR_CORRUPT, "the index is damaged: no header");
    version = be32(p + 4), count = be32(p + 8);
    if (version < 2 || version > 4) ag_fail(g, AGIT_ERR_UNSUPPORTED, "the index has version %u", (unsigned)version);
    if (count > AGIT_MAX_INDEX_ENTRIES) ag_fail(g, AGIT_ERR_LIMIT, "the index has %u entries, more than the limit of %u", (unsigned)count, (unsigned)AGIT_MAX_INDEX_ENTRIES);
    agit_sha1(p, n - 20, &sum);
    if (memcmp(sum.b, p + n - 20, 20) && !(!memcmp(p + n - 20, zero.b, 20) && ag_get_bool(g, "index.skiphash", 0)))
        ag_fail(g, AGIT_ERR_CORRUPT, "the index is damaged: its checksum is wrong");
    n -= 20;
    if (count > (n - 12) / 62) ag_fail(g, AGIT_ERR_CORRUPT, "the index is damaged: it is too short for %u entries", (unsigned)count);
    ix->a = AG_ARR(g, ag_ent, (size_t)count + 16);
    ix->cap = (size_t)count + 16;
    for (i = 0; i < count; i++) {
        ag_ent *e = &ix->a[ix->n];
        const uint8_t *q = p + at;
        size_t name = 62, len, whole;
        const uint8_t *z;
        if (n - at < 64) goto wrong;
        e->ctime = be32(q), e->ctime_ns = be32(q + 4), e->mtime = be32(q + 8), e->mtime_ns = be32(q + 12);
        e->dev = be32(q + 16), e->ino = be32(q + 20), e->mode = be32(q + 24), e->uid = be32(q + 28), e->gid = be32(q + 32), e->size = be32(q + 36);
        memcpy(e->id.b, q + 40, 20);
        e->flags = (uint16_t)(q[60] << 8 | q[61]);
        e->ext = 0;
        if (e->flags & 0x4000) {
            if (version < 3 || n - at < 67) goto wrong;
            e->ext = (uint16_t)(q[62] << 8 | q[63]);
            if (e->ext & ~(AG_SKIP | AG_ITA)) ag_fail(g, AGIT_ERR_UNSUPPORTED, "the index has an entry with unknown flags");
            name = 64;
        }
        if (version == 4) { /* so many bytes less than the last path, and what follows; no padding */
            size_t less = q[name] & 127, last = ix->n ? strlen(e[-1].path) : 0;
            while (q[name++] & 128) {
                if (name >= n - at || less > 1u << 20) goto wrong;
                less = (less + 1) << 7 | (q[name] & 127);
            }
            z = less <= last ? (const uint8_t *)memchr(q + name, 0, n - at - name) : 0;
            if (!z) goto wrong;
            len = last - less + (size_t)(z - q) - name;
            total += len;
            if (total > AGIT_MAX_OBJECT_BYTES) ag_fail(g, AGIT_ERR_LIMIT, "the paths of the index are longer than %u bytes together", (unsigned)AGIT_MAX_OBJECT_BYTES);
            e->path = (char *)ag_alloc(g, len + 1);
            if (last > less) memcpy(e->path, e[-1].path, last - less);
            memcpy(e->path + (last - less), q + name, (size_t)(z - q) - name + 1);
            if ((e->flags & 0xFFF) != AG_MIN(len, 0xFFF)) goto wrong;
            whole = (size_t)(z - q) + 1;
            goto check;
        }
        z = (const uint8_t *)memchr(q + name, 0, n - at - name);
        if (!z) goto wrong;
        len = (size_t)(z - q) - name;
        if ((e->flags & 0xFFF) != AG_MIN(len, 0xFFF)) goto wrong;
        whole = (name + len + 8) & ~(size_t)7;
        if (whole > n - at) goto wrong;
        e->path = (char *)(uintptr_t)(q + name);
    check:
        e->flags &= AG_VALID | 0x3000;
        if (AG_IS_DIR(e->mode)) ag_fail(g, AGIT_ERR_UNSUPPORTED, "the index is sparse; 'git sparse-checkout reapply --no-sparse-index' changes that");
        if (e->mode != 0100644 && e->mode != 0100755 && e->mode != 0120000 && e->mode != 0160000) goto wrong;
        if (!ag_path_ok(g, e->path, 0)) ag_fail(g, AGIT_ERR_SECURITY, "the index has the forbidden path %s", ag_quoted(g, e->path));
        if (ix->n && cmp(e - 1, e->path, (int)AG_STAGE(e)) >= 0) ag_fail(g, AGIT_ERR_CORRUPT, "the index is damaged: its entries are not in order");
        ix->n++;
        at += whole;
    }
    while (at < n) { /* extensions: only those in capitals may be ignored */
        uint32_t len;
        if (n - at < 8) goto wrong;
        len = be32(p + at + 4);
        if (len > n - at - 8) goto wrong;
        if (p[at] < 'A' || p[at] > 'Z') ag_fail(g, AGIT_ERR_UNSUPPORTED, "the index uses '%S', which is not supported", (const char *)p + at, (size_t)4);
        at += 8 + (size_t)len;
    }
    return;
wrong:
    ag_fail(g, AGIT_ERR_CORRUPT, "the index is damaged at entry %u", (unsigned)ix->n);
}

ag_index *ag_index_read(agit *g, int lock) {
    ag_index *ix = AG_NEW(g, ag_index);
    char *file = ag_index_path(g);
    uint8_t *p;
    size_t n = 0;
    ag_stat st;
    if (lock) ix->lock = ag_lock(g, file);
    if (ag_lstat(g, file, &st) != AG_NONE) ix->mtime = st.mtime, ix->mtime_ns = st.mtime_ns;
    p = (uint8_t *)ag_slurp(g, file, (size_t)1 << 30, &n);
    if (p) ag_index_parse(g, ix, p, n); /* the paths stay in p */
    ag_free(file);
    return ix;
}

/* ------------------------------------------------------------------ finding and changing */

size_t ag_index_pos(const ag_index *ix, const char *path, int stage, int *found) {
    size_t lo = 0, hi = ix->n;
    while (lo < hi) {
        const size_t m = lo + (hi - lo) / 2;
        const int c = cmp(&ix->a[m], path, stage);
        if (!c) {
            if (found) *found = 1;
            return m;
        }
        if (c < 0) lo = m + 1;
        else hi = m;
    }
    if (found) *found = 0;
    return lo;
}

ag_ent *ag_index_get(const ag_index *ix, const char *path) {
    int found;
    const size_t at = ag_index_pos(ix, path, 0, &found);
    return found ? &ix->a[at] : 0;
}

static int cmp_fold(const void *a, const void *b) { return ag_icmp((*(ag_ent *const *)a)->path, (*(ag_ent *const *)b)->path); }

static size_t fold_pos(agit *g, ag_index *ix, const char *path) {
    size_t lo = 0, hi, i;
    if (!ix->fold || ix->n_fold != ix->n) {
        ix->fold = (ag_ent **)ag_realloc(g, ix->fold, ag_mul(g, ix->n + 1, sizeof *ix->fold));
        for (i = 0; i < ix->n; i++) ix->fold[i] = &ix->a[i];
        if (ix->n) qsort(ix->fold, ix->n, sizeof *ix->fold, cmp_fold);
        ix->n_fold = ix->n;
    }
    hi = ix->n;
    while (lo < hi) {
        const size_t m = lo + (hi - lo) / 2;
        if (ag_icmp(ix->fold[m]->path, path) < 0) lo = m + 1;
        else hi = m;
    }
    return lo;
}

ag_ent *ag_index_near(agit *g, ag_index *ix, const char *path) {
    int found;
    size_t at = ag_index_pos(ix, path, 0, &found);
    if (found || (at < ix->n && !strcmp(ix->a[at].path, path))) return &ix->a[at]; /* or one that is not merged */
    if (!g->icase) return 0;
    at = fold_pos(g, ix, path);
    return at < ix->n && !ag_icmp(ix->fold[at]->path, path) ? ix->fold[at] : 0;
}

int ag_index_below(agit *g, ag_index *ix, const char *dir) {
    char *p = ag_str(g, "%s/", dir);
    const size_t n = strlen(p);
    size_t at = ag_index_pos(ix, p, 0, 0);
    int yes = at < ix->n && !strncmp(ix->a[at].path, p, n);
    if (!yes && g->icase) {
        at = fold_pos(g, ix, p);
        yes = at < ix->n && !ag_icmpn(ix->fold[at]->path, p, n);
    }
    ag_free(p);
    return yes;
}

ag_ent *ag_index_put(agit *g, ag_index *ix, const char *path) {
    ag_ent *e;
    if (ix->n >= AGIT_MAX_INDEX_ENTRIES) ag_fail(g, AGIT_ERR_LIMIT, "more than %u files in the index", (unsigned)AGIT_MAX_INDEX_ENTRIES);
    AG_ROOM(g, ix->a, ix->n, ix->cap, ag_ent);
    e = &ix->a[ix->n++];
    memset(e, 0, sizeof *e);
    e->path = ag_strdup(g, path);
    ix->n_fold = SIZE_MAX;
    return e;
}

static void cut(ag_index *ix, size_t at, size_t n) {
    if (!n) return;
    memmove(ix->a + at, ix->a + at + n, (ix->n - at - n) * sizeof *ix->a);
    ix->n -= n;
    ix->changed = 1, ix->n_fold = SIZE_MAX;
}

size_t ag_index_remove(ag_index *ix, const char *path) {
    const size_t at = ag_index_pos(ix, path, 0, 0);
    size_t n = 0;
    while (at + n < ix->n && !strcmp(ix->a[at + n].path, path)) n++;
    cut(ix, at, n);
    return n;
}

ag_ent *ag_index_add(agit *g, ag_index *ix, const char *path) {
    int found;
    size_t at = ag_index_pos(ix, path, 0, &found), n = 0;
    const size_t len = strlen(path);
    ag_ent e;
    char *up;
    if (found) {
        ix->changed = 1;
        ix->a[at].ext = 0;
        return &ix->a[at];
    }
    if (!ag_path_ok(g, path, 1)) ag_fail(g, AGIT_ERR_SECURITY, "%s is not a name for a file of a repository", ag_quoted(g, path));
    ag_index_remove(ix, path); /* the stages of a merge */
    up = ag_str(g, "%s/", path);
    at = ag_index_pos(ix, up, 0, 0);
    while (at + n < ix->n && !strncmp(ix->a[at + n].path, up, len + 1)) n++;
    cut(ix, at, n); /* a directory that is a file now */
    for (up[len] = 0; strrchr(up, '/');) {
        *strrchr(up, '/') = 0;
        ag_index_remove(ix, up); /* a file that is a directory now */
    }
    ag_free(up);
    ag_index_put(g, ix, path);
    e = ix->a[ix->n - 1];
    ix->n--;
    at = ag_index_pos(ix, path, 0, 0);
    memmove(ix->a + at + 1, ix->a + at, (ix->n - at) * sizeof *ix->a);
    ix->n++;
    ix->a[at] = e;
    ix->changed = 1;
    return &ix->a[at];
}

int ag_index_unmerged(const ag_index *ix) {
    size_t i;
    for (i = 0; i < ix->n; i++)
        if (AG_STAGE(&ix->a[i])) return 1;
    return 0;
}

/* ------------------------------------------------------------------ stat */

void ag_index_stat(ag_ent *e, const ag_stat *st) {
    e->ctime = (uint32_t)st->ctime, e->ctime_ns = st->ctime_ns, e->mtime = (uint32_t)st->mtime, e->mtime_ns = st->mtime_ns;
    e->dev = st->dev, e->ino = st->ino, e->uid = st->uid, e->gid = st->gid, e->size = (uint32_t)st->size;
}

int ag_index_racy(const ag_index *ix, const ag_ent *e) {
    const uint32_t t = (uint32_t)ix->mtime;
    return !ix->mtime || e->mtime > t || (e->mtime == t && e->mtime_ns >= ix->mtime_ns);
}

int ag_index_same_stat(const ag_index *ix, const ag_ent *e, const ag_stat *st) {
    static const agit_oid empty = {{0xe6, 0x9d, 0xe2, 0x9b, 0xb2, 0xd1, 0xd6, 0x43, 0x4b, 0x8b, 0x29, 0xae, 0x77, 0x5a, 0xd8, 0xc2, 0xe4, 0x8c, 0x53, 0x91}};
    if (e->mtime != (uint32_t)st->mtime || e->mtime_ns != st->mtime_ns || e->size != (uint32_t)st->size) return 0;
    if (!e->size && !AG_IS_SUB(e->mode) && !ag_oid_eq(&e->id, &empty)) return 0;
    if (!AG_WIN && (e->ctime != (uint32_t)st->ctime || e->ctime_ns != st->ctime_ns || e->ino != st->ino || e->uid != st->uid || e->gid != st->gid)) return 0;
    return !ag_index_racy(ix, e);
}

/* ------------------------------------------------------------------ writing */

static void settle(agit *g, ag_index *ix) {
    ag_ignore *ig = 0;
    size_t i;
    if (!g->work || !ix->mtime) return;
    for (i = 0; i < ix->n; i++) { /* the new index is younger than these files: whether they have changed must be seen now */
        ag_ent *e = &ix->a[i];
        ag_stat st;
        agit_oid id;
        if (!e->mtime || !e->size || AG_STAGE(e) || AG_IS_SUB(e->mode) || !ag_index_racy(ix, e)) continue;
        if (ag_wstat(g, ix, e->path, &st) != (AG_IS_LNK(e->mode) && g->symlinks ? AG_LINK : AG_FILE) || e->mtime != (uint32_t)st.mtime ||
            e->mtime_ns != st.mtime_ns || e->size != (uint32_t)st.size)
            continue;
        if (!ig) ig = ag_ignore_new(g);
        ag_hash_file(g, ig, ix, e->path, &st, e->mode, 0, &id);
        if (!ag_oid_eq(&id, &e->id)) e->size = 0;
    }
}

void ag_index_write(agit *g, ag_index *ix) {
    uint8_t *b, *p;
    const size_t cap = 65536;
    size_t i, version = 2;
    agit_sha1_state s;
    agit_oid sum;
    ag_file *f;
    char *file = ag_index_path(g);
    ag_stat st;
    settle(g, ix);
    if (!ix->lock) ix->lock = ag_lock(g, file);
    f = ix->lock;
    for (i = 0; i < ix->n; i++)
        if (ix->a[i].ext) version = 3;
    p = b = (uint8_t *)ag_alloc(g, cap);
    agit_sha1_init(&s);
    memcpy(p, "DIRC", 4), put32(p + 4, (uint32_t)version), put32(p + 8, (uint32_t)ix->n);
    p += 12;
    for (i = 0; i < ix->n; i++) {
        const ag_ent *e = &ix->a[i];
        const size_t len = strlen(e->path), name = e->ext ? 64 : 62, whole = (name + len + 8) & ~(size_t)7;
        const uint16_t flags = (uint16_t)(e->flags | (e->ext ? 0x4000 : 0) | AG_MIN(len, 0xFFF));
        const uint32_t v[10] = {e->ctime, e->ctime_ns, e->mtime, e->mtime_ns, e->dev, e->ino, e->mode, e->uid, e->gid, e->size};
        size_t k;
        if (len > cap - 128) ag_fail(g, AGIT_ERR_LIMIT, "a path of %L bytes is too long", (uint64_t)len);
        if ((size_t)(p - b) + whole > cap) {
            agit_sha1_update(&s, b, (size_t)(p - b));
            ag_write(g, f, b, (size_t)(p - b));
            p = b;
        }
        memset(p, 0, whole);
        for (k = 0; k < 10; k++) put32(p + 4 * k, v[k]);
        memcpy(p + 40, e->id.b, 20);
        p[60] = (uint8_t)(flags >> 8), p[61] = (uint8_t)flags;
        if (e->ext) p[62] = (uint8_t)(e->ext >> 8), p[63] = (uint8_t)e->ext;
        memcpy(p + name, e->path, len);
        p += whole;
    }
    agit_sha1_update(&s, b, (size_t)(p - b));
    agit_sha1_final(&s, &sum);
    ag_write(g, f, b, (size_t)(p - b));
    ag_write(g, f, sum.b, 20);
    ag_finish(g, f, 0);
    ix->lock = 0, ix->changed = 0;
    if (ag_lstat(g, file, &st) != AG_NONE) ix->mtime = st.mtime, ix->mtime_ns = st.mtime_ns;
    ag_free(b), ag_free(file);
}

/* what a command that only looks has learned about the files, if nobody else is writing */
static void refresh(agit *g, void *arg) {
    ag_index *ix = (ag_index *)arg;
    ag_stat st;
    ix->lock = ag_lock(g, ag_index_path(g));
    if (ag_lstat(g, ag_index_path(g), &st) == AG_FILE && st.mtime == ix->mtime && st.mtime_ns == ix->mtime_ns) ag_index_write(g, ix);
    else ag_fail(g, AGIT_ERR_CONFLICT, "the index has changed");
}

void ag_index_refresh(agit *g, ag_index *ix) {
    const char *optional = ag_getenv(g, "GIT_OPTIONAL_LOCKS");
    if (ix->lock) {
        if (ix->changed) ag_index_write(g, ix);
    } else if (ix->changed && !(optional && ag_bool(optional) == 0)) {
        if (ag_try(g, refresh, ix, 1)) ix->lock = 0, ag_api(g);
    }
}

/* ------------------------------------------------------------------ trees */

static void from_tree(agit *g, ag_index *ix, const agit_oid *tree, ag_buf *path, int depth) {
    ag_obj o;
    ag_tree t;
    const size_t n = path->n;
    size_t count = 0;
    if (depth > AGIT_MAX_TREE_DEPTH) ag_fail(g, AGIT_ERR_LIMIT, "trees are more than %u deep in each other", (unsigned)AGIT_MAX_TREE_DEPTH);
    ag_get_obj(g, tree, AGIT_TREE, &o);
    ag_tree_init(&t, &o);
    while (ag_tree_next(g, &t)) {
        if (++count > AGIT_MAX_TREE_ENTRIES) ag_fail(g, AGIT_ERR_LIMIT, "a tree has more than %u entries", (unsigned)AGIT_MAX_TREE_ENTRIES);
        path->n = n;
        ag_put(g, path, t.name, t.len);
        ag_cstr(g, path);
        if (AG_IS_DIR(t.mode)) {
            if (ag_index_get(ix, path->p)) ag_fail(g, AGIT_ERR_CORRUPT, "a tree has a file and a directory of the same name, %s", ag_quoted(g, path->p));
            ag_putc(g, path, '/');
            from_tree(g, ix, &t.id, path, depth + 1);
        } else {
            ag_ent *e = ag_index_put(g, ix, path->p);
            e->id = t.id, e->mode = t.mode;
        }
    }
    path->n = n;
    ag_free(o.p);
}

void ag_index_from_tree(agit *g, ag_index *ix, const agit_oid *tree) {
    ag_buf path = {0};
    ix->n = 0, ix->changed = 1;
    if (tree && !ag_oid_zero(tree)) from_tree(g, ix, tree, &path, 1);
    ag_free(path.p);
}

/* the tree of the entries from *at on whose paths begin with the first n bytes of the first; 0 when it is empty */
static int make_tree(agit *g, ag_index *ix, size_t *at, size_t n, int depth, agit_oid *out) {
    const char *base = ix->a[*at].path;
    ag_buf b = {0};
    int any = 0;
    if (depth > AGIT_MAX_TREE_DEPTH) ag_fail(g, AGIT_ERR_LIMIT, "directories are more than %u deep in each other", (unsigned)AGIT_MAX_TREE_DEPTH);
    while (*at < ix->n && !strncmp(ix->a[*at].path, base, n)) {
        const ag_ent *e = &ix->a[*at];
        const char *name = e->path + n, *s = strchr(name, '/');
        agit_oid id = e->id;
        uint32_t mode = e->mode;
        size_t len = strlen(name);
        if (s) {
            len = (size_t)(s - name);
            mode = 040000;
            if (!make_tree(g, ix, at, n + len + 1, depth + 1, &id)) continue;
        } else {
            ++*at;
            if (e->ext & AG_ITA) continue;
            if (!AG_IS_SUB(mode) && !ag_has(g, &id)) ag_fail(g, AGIT_ERR_NOTFOUND, "the object %H of %s is missing", &id, ag_quoted(g, e->path));
        }
        ag_fmt(g, &b, "%o %S%c", (unsigned)mode, name, len, 0);
        ag_put(g, &b, id.b, 20);
        any = 1;
    }
    if (any || depth == 1) ag_put_obj(g, AGIT_TREE, b.p, b.n, out);
    ag_free(b.p);
    return any;
}

void ag_index_tree(agit *g, ag_index *ix, agit_oid *tree) {
    size_t at = 0;
    if (ag_index_unmerged(ix)) ag_fail(g, AGIT_ERR_CONFLICT, "files with conflicts must be settled first; see 'acuens-git status'");
    if (!ix->n) ag_put_obj(g, AGIT_TREE, "", 0, tree);
    else make_tree(g, ix, &at, 0, 1, tree);
}
