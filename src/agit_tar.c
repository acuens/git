/*
 * agit_tar.c - archive: a tree as a tar file, byte for byte what "git archive" writes, or the same
 * inside gzip.
 */
#include "agit_internal.h"

#include "acuens_pack.h"

#include <stdlib.h>

typedef struct tar {
    ag_file *f;       /* NULL: standard output */
    apack_zenc **z;   /* gzip */
    uint8_t *out;     /* what comes out of it */
    uint64_t n, sent; /* bytes of the tar file; and of what has been written */
    uint8_t block[10240];
    size_t used;
    int64_t time;
    size_t files;
} tar;

#define OUT_MAX 65536

static void zenc_drop(ag_rt *rt, void *p) {
    (void)rt;
    apack_zenc_free(*(apack_zenc **)p);
}

static void send(agit *g, tar *t, const void *p, size_t n) {
    t->sent += n;
    if (t->f) ag_write(g, t->f, p, n);
    else ag_outn(g, p, n);
}

static void squeeze(agit *g, tar *t, const uint8_t *p, size_t n, int last) {
    size_t used, made;
    int rc;
    if (!t->z) {
        send(g, t, p, n);
        return;
    }
    do {
        rc = apack_zenc_run(*t->z, p, n, &used, t->out, OUT_MAX, &made, last);
        if (rc != APACK_OK && rc != APACK_END) ag_nomem(g->rt);
        p += used, n -= used;
        if (made) send(g, t, t->out, made);
    } while (n || (last && rc != APACK_END));
}

static void put(agit *g, tar *t, const void *data, size_t n) { /* and zeros up to a whole record */
    const uint8_t *p = (const uint8_t *)data;
    size_t pad = (512 - n % 512) % 512;
    while (n || pad) {
        const size_t k = AG_MIN(n ? n : pad, sizeof t->block - t->used);
        if (n) memcpy(t->block + t->used, p, k), p += k, n -= k;
        else memset(t->block + t->used, 0, k), pad -= k;
        t->used += k;
        if (t->used == sizeof t->block) squeeze(g, t, t->block, t->used, 0), t->used = 0;
    }
}

static void field(agit *g, uint8_t *h, size_t at, const char *text) {
    (void)g;
    memcpy(h + at, text, strlen(text));
}

static void header(agit *g, tar *t, uint8_t *h, char type, uint32_t mode, uint64_t size) {
    unsigned sum = 0;
    size_t i;
    field(g, h, 100, ag_str(g, "%07o", (unsigned)(mode & 07777)));
    field(g, h, 108, "0000000"), field(g, h, 116, "0000000");
    field(g, h, 124, ag_str(g, "%011o", (unsigned)(type == '0' || type == 'x' || type == 'g' ? size : 0)));
    {
        char octal[12];
        uint64_t v = (uint64_t)t->time;
        for (i = 11; i--;) octal[i] = (char)('0' + (v & 7)), v >>= 3;
        octal[11] = 0;
        field(g, h, 136, octal);
    }
    h[156] = (uint8_t)type;
    field(g, h, 257, "ustar"), field(g, h, 263, "00");
    field(g, h, 265, "root"), field(g, h, 297, "root");
    field(g, h, 329, "0000000"), field(g, h, 337, "0000000");
    memset(h + 148, ' ', 8);
    for (i = 0; i < 512; i++) sum += h[i];
    field(g, h, 148, ag_str(g, "%07o", sum));
    h[155] = 0;
    put(g, t, h, 512);
}

static void pax(agit *g, ag_buf *b, const char *key, const char *value, size_t n) { /* "LENGTH key=value\n", the length counts itself */
    const size_t rest = strlen(key) + n + 3;
    size_t len = rest + 1, digits = 1, k;
    for (;;) {
        for (digits = 0, k = len; k; k /= 10) digits++;
        if (rest + digits == len) break;
        len = rest + digits;
    }
    ag_fmt(g, b, "%L %s=%S\n", (uint64_t)len, key, value, n);
}

static void entry(agit *g, tar *t, const agit_oid *id, const char *path, uint32_t mode, const uint8_t *data, size_t size) {
    uint8_t h[512], x[512];
    ag_buf ext = {0};
    const size_t n = strlen(path);
    char type = '0';
    memset(h, 0, sizeof h), memset(x, 0, sizeof x);
    if (AG_IS_DIR(mode) || AG_IS_SUB(mode)) type = '5', mode = (mode | 0777) & ~(uint32_t)2;
    else if (AG_IS_LNK(mode)) type = '2', mode |= 0777;
    else mode = (mode | (mode & 0100 ? 0777 : 0666)) & ~(uint32_t)2;
    if (n > 100) {
        size_t i = n;
        if (path[i - 1] == '/') i--;
        i = AG_MIN(i, 155);
        do i--;
        while (i && path[i] != '/');
        if (i && n - i - 1 <= 100) memcpy(h + 345, path, i), memcpy(h, path + i + 1, n - i - 1);
        else field(g, h, 0, ag_str(g, "%H.data", id)), pax(g, &ext, "path", path, n);
    } else memcpy(h, path, n);
    if (type == '2') {
        if (size > 100) field(g, h, 157, ag_str(g, "see %H.paxheader", id)), pax(g, &ext, "linkpath", (const char *)data, size);
        else memcpy(h + 157, data, size);
    }
    if (ext.n) {
        field(g, x, 0, ag_str(g, "%H.paxheader", id));
        header(g, t, x, 'x', 0666, ext.n);
        put(g, t, ext.p, ext.n);
        ag_free(ext.p);
    }
    header(g, t, h, type, mode, size);
    if (type == '0') put(g, t, data, size);
}

void ag_cmd_archive(agit *g, ag_args *a) {
    int opt;
    const char *format = 0, *prefix = "", *out = 0;
    agit_oid id, tree;
    ag_index ix;
    ag_ignore *ig;
    ag_specs s;
    ag_buf dir = {0};
    size_t i, k;
    int gz, is_commit;
    static uint8_t zeros[1024]; /* not const: it takes no room in the program */
    tar *t;
    while ((opt = ag_next(g, a, "f=format p=prefix o=o,output .=v,verbose *")) != 0)
        switch (opt) {
        case 'f': format = ag_val(g, a); break;
        case 'p': prefix = ag_val(g, a); break;
        case 'o': out = ag_val(g, a); break;
        default:
            if (!(a->opt[1] >= '0' && a->opt[1] <= '9')) ag_bad_opt(g, a->opt);
        }
    if (!a->n_rest) ag_fail(g, AGIT_ERR_ARG, "archive needs a revision");
    if (!format) format = out && (ag_ends(out, ".tar.gz") || ag_ends(out, ".tgz")) ? "tar.gz" : "tar";
    gz = !strcmp(format, "tar.gz") || !strcmp(format, "tgz");
    if (!gz && strcmp(format, "tar")) ag_fail(g, AGIT_ERR_ARG, "--format=%s: only tar and tar.gz are supported", format);
    if (g->rt->json && !out) ag_fail(g, AGIT_ERR_ARG, "--json needs -o <file>: the archive goes there");
    k = strlen(prefix);
    if (k && !ag_path_ok(0, ag_strndup(g, prefix, k - (size_t)ag_ends(prefix, "/")), 1)) ag_fail(g, AGIT_ERR_SECURITY, "--prefix=%s is no path that is safe everywhere", prefix);
    ag_rev_must(g, a->rest[0], 0, &id);
    is_commit = ag_peel(g, &id, AGIT_COMMIT, &id);
    if (!ag_peel(g, &id, AGIT_TREE, &tree)) ag_fail(g, AGIT_ERR_ARG, "'%s' is neither a commit nor a tree", a->rest[0]);
    t = AG_NEW(g, tar);
    memset(&s, 0, sizeof s), memset(&ix, 0, sizeof ix);
    if (a->n_rest > 1) ag_specs_parse(g, &s, a->rest + 1, a->n_rest - 1);
    else s.all = 1;
    if (is_commit) {
        ag_obj c;
        ag_commit p;
        ag_get_obj(g, &id, AGIT_COMMIT, &c);
        ag_commit_parse(g, &c, &p);
        t->time = AG_MAX(p.committer.when.t, 0);
    } else t->time = ag_now(0);
    ag_index_from_tree(g, &ix, &tree);
    for (i = 0; i < ix.n; i++) ag_spec_match(g, &s, ix.a[i].path, 0);
    ag_specs_check(g, &s);
    if (out) {
        ag_stat st;
        out = ag_abs_new(g, out);
        ag_stat_follow(g, out, &st);
        t->f = ag_open(g, out, AG_TRUNC, 0);
        t->f->remove = st.kind == AG_NONE || st.kind == AG_FILE; /* half of an archive is of no use */
    }
    if (gz) {
        t->out = (uint8_t *)ag_alloc(g, OUT_MAX);
        t->z = (apack_zenc **)ag_zalloc_drop(g, sizeof *t->z, zenc_drop);
        if (apack_zenc_new(t->z, APACK_GZIP, 6) != APACK_OK) ag_nomem(g->rt);
    }
    if (is_commit) {
        uint8_t h[512];
        ag_buf b = {0};
        memset(h, 0, sizeof h);
        field(g, h, 0, "pax_global_header");
        pax(g, &b, "comment", ag_str(g, "%H", &id), 40);
        header(g, t, h, 'g', 0666, b.n);
        put(g, t, b.p, b.n);
    }
    ig = ag_ignore_new(g);
    if (ag_ends(prefix, "/")) entry(g, t, &tree, prefix, 0040000, 0, 0);
    for (i = 0; i < ix.n; i++) {
        const ag_ent *e = &ix.a[i];
        ag_attrs at;
        ag_obj x;
        char *changed;
        int hidden = 0;
        ag_tick(g);
        if (!ag_spec_match(g, &s, e->path, 0)) continue;
        for (k = 0; e->path[k] && !hidden; k++) /* export-ignore of a directory is about everything in it */
            if (e->path[k] == '/') ag_attr(g, ig, ag_strndup(g, e->path, k), &ix, 2, &at), hidden = at.export_ignore;
        if (!hidden) ag_attr(g, ig, e->path, &ix, 2, &at), hidden = at.export_ignore;
        if (hidden) continue;
        for (k = 0; k < dir.n && dir.p[k] == e->path[k]; k++) {} /* its directories, those that are not there yet */
        while (k && e->path[k - 1] != '/') k--;
        dir.n = k;
        for (; strchr(e->path + dir.n, '/');) {
            agit_oid d;
            uint32_t mode;
            const size_t n = strcspn(e->path + dir.n, "/") + 1;
            ag_put(g, &dir, e->path + dir.n, n);
            ag_tree_path(g, &tree, ag_strndup(g, e->path, dir.n - 1), &d, &mode);
            entry(g, t, &d, ag_str(g, "%s%S", prefix, dir.p, dir.n), 0040000, 0, 0);
        }
        t->files++;
        if (AG_IS_SUB(e->mode)) {
            entry(g, t, &e->id, ag_str(g, "%s%s/", prefix, e->path), 0040000, 0, 0);
            continue;
        }
        ag_get_obj(g, &e->id, AGIT_BLOB, &x);
        if (AG_IS_REG(e->mode) && (changed = ag_to_work(g, ig, &ix, e->path, (char *)x.p, &x.n, 2)) != 0) ag_free(x.p), x.p = (uint8_t *)changed;
        entry(g, t, &e->id, ag_str(g, "%s%s", prefix, e->path), e->mode, x.p, x.n);
        ag_free(x.p);
    }
    put(g, t, zeros, sizeof zeros);
    if (t->used) memset(t->block + t->used, 0, sizeof t->block - t->used), squeeze(g, t, t->block, sizeof t->block, 0);
    if (t->z) squeeze(g, t, t->block, 0, 1);
    if (t->f) ag_close(t->f);
    if (g->rt->json) {
        ag_json_all(g, "archive", ",\"output\":%j,\"format\":\"%s\",\"files\":%L,\"size\":%L", out, gz ? "tar.gz" : "tar", (uint64_t)t->files, t->sent);
    }
}
