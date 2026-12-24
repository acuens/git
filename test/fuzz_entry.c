/*
 * fuzz_entry.c - one input is [what][how][data]: a loose object, a pack, an .idx, a tree, a commit or tag,
 * an index, a configuration, patterns and attributes, what a server says, two texts, a delta, names and
 * revisions. Checksums are made right, so that what is behind them is reached. The top bit of `how` makes
 * an allocation fail, the first two bytes of data say which. Whatever comes: an answer or a negative code,
 * the repository is as good as before, no memory and no file is left.
 *
 * ./build.sh fuzz DRIVER.c runs it. The files are made in the directory that AGIT_FUZZ_DIR names
 * (build/fuzz-work). With -DFUZZ_SEEDS this is a program that writes the first samples: fuzz_seeds DIR
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "agit_internal.h"

#include <stdio.h>
#include <stdlib.h>

int ac_fuzz_target(const uint8_t *data, size_t size);

enum { K_LOOSE, K_PACK, K_ENTRIES, K_IDX, K_TREE, K_COMMIT, K_TAG, K_INDEX, K_CONFIG, K_PATTERNS, K_SERVER, K_TEXTS, K_DELTA, K_NAMES, K_REFS, K_COUNT };

typedef struct input {
    const char *p;
    size_t n;
    unsigned how;
} input;

static agit *U; /* for what is around the inputs: never made to fail */
static char *W; /* the repository */
static agit_oid HEAD_ID, BLOB_ID, LAST; /* LAST: the object that this input has made */
static char *PACK; /* three blobs, as they are in the file that K_IDX is about */
static size_t PACK_N;

#define P(...) ag_str(U, __VA_ARGS__)
#define MUST(x) \
    do { \
        if (!(x)) printf("fuzz_entry.c:%d: %s\n", __LINE__, #x), fflush(stdout), abort(); \
    } while (0)

static void env(const char *name, const char *value) {
#if AG_WIN
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}
static void put(const char *path, const void *p, size_t n) {
    FILE *f = fopen(path, "wb");
    MUST(f && fwrite(p, 1, n, f) == n && !fclose(f));
}
static int quiet(void *ctx, int fd, const void *p, size_t n) { return (void)ctx, (void)fd, (void)p, (void)n, 0; }
static int cmd(int n, const char *a, const char *b, const char *c, const char *d) {
    const char *v[6];
    v[0] = "-C", v[1] = W, v[2] = a, v[3] = b, v[4] = c, v[5] = d;
    agit_set_output(U, quiet, 0);
    return agit_run(U, n + 2, v);
}

static void grow(agit *g, void *ctx, const void *p, size_t n) { ag_put(g, (ag_buf *)ctx, p, n); }
static void refs_as_they_were(void) {
    const char *id = P("%H\n", &HEAD_ID);
    static const char *const names[] = {"heads/main", "heads/side", "tags/v1"};
    size_t i;
    remove(P("%s/.git/packed-refs", W));
    ag_mkdirs(U, P("%s/.git/refs/heads", W)), ag_mkdirs(U, P("%s/.git/refs/tags", W)), ag_mkdirs(U, P("%s/.git/logs/refs/heads", W));
    for (i = 0; i < 3; i++) put(P("%s/.git/refs/%s", W, names[i]), id, 41);
    put(P("%s/.git/logs/refs/heads/side", W), "", 0);
}

static void setup(agit *unused, void *arg) {
    const char *dir = getenv("AGIT_FUZZ_DIR");
    static const char three[3][8] = {"one\n", "two\n", "three\n"};
    ag_wants w;
    ag_buf b = {0};
    agit_oid sum;
    size_t i;
    (void)unused, (void)arg;
    W = ag_abs(U, dir ? dir : "build/fuzz-work");
    ag_keep(U, W);
    if (ag_isdir(U, W)) ag_rmtree(U, W);
    env("HOME", W), env("USERPROFILE", W), env("GIT_CONFIG_NOSYSTEM", "1"), env("GIT_CONFIG_GLOBAL", P("%s/global", W)), env("GIT_CEILING_DIRECTORIES", W);
    env("GIT_AUTHOR_NAME", "A"), env("GIT_AUTHOR_EMAIL", "a@example.com"), env("GIT_COMMITTER_NAME", "C"), env("GIT_COMMITTER_EMAIL", "c@example.com");
    env("GIT_AUTHOR_DATE", "1700000000 +0000"), env("GIT_COMMITTER_DATE", "1700000000 +0000"), env("TZ", "UTC");
    ag_mkdirs(U, W);
    put(P("%s/global", W), "", 0);
    MUST(!cmd(1, "init", 0, 0, 0));
    ag_mkdirs(U, P("%s/d", W));
    put(P("%s/a.txt", W), "one\ntwo\nthree\n", 14), put(P("%s/d/b", W), "b\n", 2);
    MUST(!cmd(2, "add", "-A", 0, 0) && !cmd(3, "commit", "-m", "first", 0) && !cmd(2, "tag", "v1", 0, 0));
    put(P("%s/a.txt", W), "one\n2\nthree\n", 12);
    MUST(!cmd(4, "commit", "-a", "-m", "second") && !cmd(2, "branch", "side", 0, 0));
    MUST(!agit_open(U, W) && !agit_rev_parse(U, "HEAD", &HEAD_ID) && !agit_rev_parse(U, "HEAD:a.txt", &BLOB_ID));
    memset(&w, 0, sizeof w);
    for (i = 0; i < 3; i++) {
        agit_oid id;
        MUST(!agit_write(U, AGIT_BLOB, three[i], strlen(three[i]), &id));
        ag_want_add(U, &w, &id, 0);
    }
    ag_pack_objects(U, &w, 1, grow, &b, &sum);
    ag_keep(U, b.p);
    PACK = b.p, PACK_N = b.n;
    refs_as_they_were();
}

/* ------------------------------------------------------------------ one of each */

/* what comes next in the data */
static unsigned byte(input *in) { return in->n ? (in->n--, (uint8_t)*in->p++) : 0; }
static uint64_t varint(input *in) {
    uint64_t v = 0;
    unsigned c, shift = 0;
    do c = byte(in), v |= (uint64_t)(c & 127) << shift, shift += 7;
    while (c & 128 && shift < 63);
    return v;
}

static void loose(agit *g, input *in) {
    const char *path = ag_str(g, "%s/loose", W);
    ag_buf z = {0};
    ag_obj o;
    if (in->how & 1) ag_deflate(g, 0, 0, in->p, in->n, &z); /* else the Deflate data itself */
    else ag_put(g, &z, in->p, in->n);
    put(path, z.p, z.n);
    ag_loose_read(g, path, &BLOB_ID, &o, in->how >> 1 & 1);
    MUST(!o.p[o.n]);
}

static void take_pack(agit *g, const ag_buf *b) {
    ag_ipack ip;
    agit_oid name;
    ag_ipack_begin(g, &ip);
    ag_ipack_data(g, &ip, b->p, AG_MIN(b->n, 7));
    if (b->n > 7) ag_ipack_data(g, &ip, b->p + 7, b->n - 7);
    ag_ipack_end(g, &ip, &name, 0);
}
static void pack_head(agit *g, ag_buf *b, unsigned count) {
    ag_put(g, b, "PACK\0\0\0\2\0\0\0", 11);
    ag_putc(g, b, (int)count);
}
static void sum(agit *g, ag_buf *b) {
    agit_oid id;
    agit_sha1(b->p, b->n, &id);
    ag_put(g, b, id.b, 20);
}
static void pack(agit *g, input *in) {
    ag_buf b = {0};
    pack_head(g, &b, in->how & 15);
    ag_put(g, &b, in->p, in->n);
    sum(g, &b);
    take_pack(g, &b);
}
/* every entry: its type, the size it says (0: the right one), the distance or number of its base, the length of its data */
static void entries(agit *g, input *in) {
    ag_buf b = {0};
    size_t at[32], n = 0;
    pack_head(g, &b, 0);
    while (in->n && n < 32) {
        const unsigned type = byte(in) & 7;
        uint64_t size = varint(in), base = varint(in);
        const size_t want = (size_t)(varint(in) & 0xFFFF), len = AG_MIN(want, in->n);
        int c;
        at[n++] = b.n;
        if (!size) size = len;
        c = (int)(type << 4 | (unsigned)(size & 15));
        for (size >>= 4; size; size >>= 7) ag_putc(g, &b, c | 128), c = (int)(size & 127);
        ag_putc(g, &b, c);
        if (type == 6) {
            uint8_t r[12];
            size_t k = 0;
            uint64_t d = base < n ? at[n - 1] - at[n - 1 - (size_t)base] : base;
            r[k++] = (uint8_t)(d & 127);
            while (d >>= 7) r[k++] = (uint8_t)(128 | (--d & 127));
            while (k) ag_putc(g, &b, r[--k]);
        } else if (type == 7) {
            agit_oid id = base & 1 ? BLOB_ID : HEAD_ID;
            id.b[19] = (uint8_t)(id.b[19] ^ base >> 1);
            ag_put(g, &b, id.b, 20);
        }
        ag_deflate(g, 0, 0, in->p, len, &b);
        in->p += len, in->n -= len;
    }
    b.p[11] = (char)n;
    sum(g, &b);
    take_pack(g, &b);
}

static int packed_one(agit *g, void *ctx, const agit_oid *id, const ag_obj *o) {
    agit_oid x;
    (void)g, (void)ctx;
    ag_hash(o->type, o->p, o->n, &x);
    MUST(ag_oid_eq(&x, id));
    return 0;
}
static void idx(agit *g, input *in) {
    static const char name[] = "pack-1111111111111111111111111111111111111111";
    ag_buf b = {0};
    ag_pack *pk = AG_NEW(g, ag_pack);
    uint32_t i;
    ag_put(g, &b, "\377tOc\0\0\0\2", 8);
    if (in->how & 1) { /* names, checksums and offsets; the table is made from the names */
        const size_t n = in->n / 28;
        unsigned c;
        for (c = 0; c < 256; c++) {
            uint32_t k = 0;
            for (i = 0; i < n; i++) k += (uint8_t)in->p[i * 20] <= c;
            ag_put(g, &b, "\0", 1), ag_putc(g, &b, (int)(k >> 16 & 255)), ag_putc(g, &b, (int)(k >> 8 & 255)), ag_putc(g, &b, (int)(k & 255));
        }
    }
    ag_put(g, &b, in->p, in->n);
    ag_put(g, &b, PACK + PACK_N - 20, 20);
    sum(g, &b);
    pk->path = ag_str(g, "%s/%s", W, name);
    put(ag_str(g, "%s.pack", pk->path), PACK, PACK_N), put(ag_str(g, "%s.idx", pk->path), b.p, b.n);
    ag_pack_load(g, pk);
    for (i = 0; i < pk->count && i < 40; i++) {
        agit_oid id;
        ag_obj o;
        uint64_t size;
        uint32_t at;
        memcpy(id.b, pk->names + (size_t)i * 20, 20);
        ag_pack_find(pk, &id, &at);
        ag_pack_header(g, pk, ag_pack_offset(g, pk, i), &size);
        ag_pack_read(g, pk, ag_pack_offset(g, pk, i), &o);
        ag_free(o.p);
    }
    ag_pack_verify(g, pk, packed_one, 0);
}

static void as_object(agit *g, input *in, int type) { /* into the repository without a check, then what commands do with it */
    agit *h;
    const char *v[8];
    int n = 0;
    ag_obj o;
    o.type = type, o.p = (uint8_t *)ag_strndup(g, in->p, in->n), o.n = in->n;
    if (type == AGIT_TREE) {
        ag_tree t;
        ag_tree_init(&t, &o);
        while (ag_tree_next(g, &t)) MUST(t.len && t.name >= (const char *)o.p && t.name + t.len < (const char *)o.p + o.n && !memchr(t.name, '/', t.len));
    } else if (type == AGIT_COMMIT) {
        ag_commit c;
        ag_buf b = {0};
        ag_commit_parse(g, &o, &c);
        ag_put_subject(g, &b, c.msg, c.msg_n);
        ag_date_put(g, &b, c.author.when, "default"), ag_date_put(g, &b, c.committer.when, "iso-strict"), ag_date_put(g, &b, c.author.when, "relative");
    } else {
        ag_tag t;
        ag_tag_parse(g, &o, &t);
    }
    ag_hash(type, o.p, o.n, &LAST);
    ag_put_obj(g, type, o.p, o.n, &LAST);
    v[n++] = "-C", v[n++] = W;
    if (in->how & 1) v[n++] = "--json";
    v[n++] = type == AGIT_COMMIT && in->how & 2 ? "log" : in->how & 4 ? "diff" : in->how & 8 ? "cat-file" : "show";
    if (in->how & 8 && !(in->how & 6)) v[n++] = "-p";
    if (in->how & 4 && !(type == AGIT_COMMIT && in->how & 2)) v[n++] = "HEAD";
    v[n++] = ag_str(g, "%H", &LAST);
    if (agit_new(&h)) return;
    agit_set_output(h, quiet, 0);
    agit_run(h, n, v);
    agit_free(h);
}

static void an_index(agit *g, input *in) {
    const char *path = ag_str(g, "%s/.git/other-index", W);
    ag_buf b = {0};
    ag_index *ix, *again;
    size_t i;
    if (in->how & 1) ag_put(g, &b, in->p, in->n);
    else { /* header and number of entries as they should be */
        ag_put(g, &b, "DIRC\0\0\0", 7), ag_putc(g, &b, 2 + (int)(in->how >> 1 & 3)), ag_put(g, &b, "\0\0\0", 3), ag_putc(g, &b, (int)(in->how >> 3 & 7));
        ag_put(g, &b, in->p, in->n);
    }
    sum(g, &b);
    put(path, b.p, b.n);
    env("GIT_INDEX_FILE", path);
    ix = ag_index_read(g, 1);
    for (i = 0; i < ix->n; i++) MUST(ag_path_ok(g, ix->a[i].path, 0) && (!i || ag_path_cmp(ix->a[i - 1].path, ix->a[i].path) <= 0));
    ix->changed = 1;
    ag_index_write(g, ix);
    again = ag_index_read(g, 0);
    MUST(again->n == ix->n);
    for (i = 0; i < ix->n; i++) MUST(!strcmp(ix->a[i].path, again->a[i].path) && AG_SAME(&ix->a[i], &again->a[i]) && AG_STAGE(&ix->a[i]) == AG_STAGE(&again->a[i]));
    ag_index_remove(ix, "a"), ag_index_below(g, ix, "d");
    ag_index_add(g, ix, "x/y")->mode = 0100644;
}

static int each(agit *g, void *ctx, const char *key, const char *value) {
    (void)value;
    MUST(strchr(key, '.') && ag_cfg_key(g, key));
    ++*(size_t *)ctx;
    return 0;
}
static void config(agit *g, input *in) {
    const char *file = ag_str(g, "%s/global", W);
    size_t n = 0, more = 0;
    const char *v;
    put(file, in->p, in->n);
    ag_cfg_free(g);
    ag_cfg_load(g);
    ag_get_each(g, "", AG_ANY, each, &n);
    ag_get_int(g, "a.n", 1);
    ag_cfg_set(g, file, "a.b", " x;\"y\\\n\t", 1, 0);
    ag_cfg_free(g);
    ag_cfg_load(g);
    v = ag_get(g, "a.b");
    MUST(v && !strcmp(v, " x;\"y\\\n\t"));
    ag_cfg_set(g, file, "sec.Some Thing.key", "v", 0, 1);
    ag_cfg_section(g, file, "a", in->how & 1 ? "b" : 0);
    ag_cfg_free(g);
    ag_cfg_load(g);
    ag_get_each(g, "", AG_ANY, each, &more);
    MUST(!ag_get(g, "a.b") && ag_get(g, "sec.Some Thing.key"));
    ag_get_bool(g, "b.b", 0);
}

static void patterns(agit *g, input *in) { /* paths, a zero, the file */
    const char *z = (const char *)memchr(in->p, 0, in->n);
    char *path = ag_strndup(g, in->p, z ? (size_t)(z - in->p) : in->n);
    const char *rest = z ? z + 1 : "";
    const size_t n = z ? in->n - (size_t)(z + 1 - in->p) : 0;
    ag_ignore *ig;
    ag_attrs at;
    ag_specs s;
    const char *arg[1];
    char *text = ag_strndup(g, rest, n);
    ag_glob(path, text, (int)(in->how & 1), (int)(in->how >> 1 & 1));
    ag_glob(text, path, (int)(in->how & 1), (int)(in->how >> 1 & 1));
    put(ag_str(g, "%s/.gitignore", W), rest, n), put(ag_str(g, "%s/.gitattributes", W), rest, n), put(ag_str(g, "%s/d/.gitignore", W), rest, n);
    ig = ag_ignore_new(g);
    if (ag_path_ok(g, path, 1)) {
        ag_ignored(g, ig, path, (int)(in->how & 1));
        ag_attr(g, ig, path, 0, 0, &at);
    }
    ag_ignored(g, ig, "d/b", 0);
    ag_attr(g, ig, "d/b", 0, 0, &at);
    memset(&s, 0, sizeof s);
    arg[0] = text;
    ag_specs_parse(g, &s, arg, 1);
    if (ag_path_ok(g, path, 1)) ag_spec_match(g, &s, path, 0), ag_spec_below(g, &s, path);
}

static void server(agit *g, input *in) {
#ifndef AGIT_NO_NET
    ag_remote r;
    char *caps;
    memset(&r, 0, sizeof r);
    switch (in->how & 7) {
        case 0: ag_advert(g, &r, in->p, in->n, "git-upload-pack", &caps); break;
        case 1: ag_advert(g, &r, in->p, in->n, "git-receive-pack", &caps); break;
        case 2: ag_ls_refs(g, &r, in->p, in->n); break;
        case 3:
        case 4: {
            ag_pushed q[2];
            memset(q, 0, sizeof q);
            q[0].ref = ag_strdup(g, "refs/heads/a"), q[1].ref = ag_strdup(g, "refs/heads/b");
            ag_push_report(g, in->p, in->n, (int)(in->how & 1), q, 2);
            break;
        }
        case 5: {
            char *s = ag_strndup(g, in->p, in->n);
            MUST(!strchr(ag_url_clean(g, s), '\n') || strchr(s, '\n'));
            break;
        }
        default: {
            ag_fetch_in f;
            const size_t step = 1 + (in->how >> 4 & 7) * 9;
            size_t i;
            memset(&f, 0, sizeof f);
            f.v2 = (int)(in->how & 1), f.want_shallow = (int)(in->how >> 3 & 1);
            for (i = 0; i < in->n; i += step) ag_fetch_data(g, &f, in->p + i, AG_MIN(step, in->n - i));
            ag_fetch_done(g, &f);
        }
    }
    {
        size_t i;
        for (i = 0; i < r.n_refs; i++) MUST(ag_ref_ok(r.refs[i].name, 1));
    }
#else
    (void)g, (void)in;
#endif
}

static void texts(input *in) { /* one, a zero, the other */
    const char *z = (const char *)memchr(in->p, 0, in->n);
    const size_t an = z ? (size_t)(z - in->p) : in->n, bn = z ? in->n - an - 1 : 0;
    char *d;
    size_t n;
    if (!agit_diff(in->p, an, z ? z + 1 : "", bn, (int)(in->how & 7), &d, &n)) MUST(strlen(d) == n || memchr(in->p + an + (z != 0), 0, bn));
    agit_release(d);
}

static void delta(agit *g, input *in) { /* the length of the base, the base, the delta */
    const uint64_t want = varint(in);
    const size_t bn = want < in->n ? (size_t)want : in->n;
    const uint8_t *base = (const uint8_t *)in->p, *d = base + bn;
    uint8_t *made;
    size_t n, k;
    if (in->how & 1) { /* or the other text: there and back again */
        uint8_t *x = ag_delta_make(g, base, bn, d, in->n - bn, in->n + 100, &n);
        if (!x) return;
        made = ag_delta_apply(g, base, bn, x, n, &k);
        MUST(k == in->n - bn && !memcmp(made, d, k));
        return;
    }
    made = ag_delta_apply(g, base, bn, d, in->n - bn, &n);
    MUST(!made[n]);
}

static void names(agit *g, input *in) {
    char *s = ag_strndup(g, in->p, in->n), *path;
    const char *second = s + strcspn(s, "\n");
    ag_time t;
    ag_buf b = {0};
    ag_person p;
    agit_oid id;
    uint32_t mode;
    path = ag_strndup(g, s, (size_t)(second - s));
    if (*second) second++;
    ag_quote(g, &b, path, 0);
    ag_columns(path, strlen(path));
    if (!agit_check_path(path)) MUST(*path && *path != '/' && !strpbrk(path, "\\:<>\"|?*\n") && !strstr(path, "./") && !strstr(path, " /") && !ag_ends(path, ".") && !ag_ends(path, " "));
    if (!agit_check_ref(path, 1)) MUST(!strstr(path, "..") && !strchr(path, ' ') && !ag_ends(path, ".lock"));
    ag_person_parse(s, strlen(s), &p);
    if (ag_date_parse(g, path, &t)) ag_date_put(g, &b, t, second), ag_date_put(g, &b, t, "rfc");
    ag_refspec_map(g, path, second);
    ag_clean_message(g, s, 1);
    ag_tree_path(g, &HEAD_ID, "", &id, &mode);
    if (ag_rev(g, path, &id)) MUST(ag_has(g, &id) || strspn(path, "0123456789abcdefABCDEF") == 40); /* a whole name is taken as it is */
    ag_rev(g, ag_str(g, "HEAD%s", path), &id), ag_rev(g, ag_str(g, "HEAD^{%s}", path), &id), ag_rev(g, ag_str(g, "@{%s}", path), &id);
}

static void refs(agit *g, input *in) {
    size_t n, i;
    ag_ref_ent *a;
    agit_oid id, old;
    char *msg;
    const char *file = ag_str(g, "%s/.git/%s", W, in->how & 3 ? in->how & 2 ? "logs/refs/heads/side" : "refs/heads/side" : "packed-refs"); /* as it is */
    put(file, in->p, in->n);
    ag_refs_free(g);
    a = ag_refs(g, "", &n);
    for (i = 0; i < n; i++) MUST(ag_ref_ok(a[i].name, 1) && (!i || strcmp(a[i - 1].name, a[i].name) < 0));
    for (i = 0; ag_reflog_at(g, "refs/heads/side", i, &old, &id, &msg) && i < 50; i++) {}
    if (ag_ref(g, "refs/heads/side", &id, 0)) ag_ref_set(g, "refs/heads/other", &HEAD_ID, 0, "x"), ag_ref_del(g, "refs/heads/other", 0);
    ag_pack_refs(g);
}

/* ------------------------------------------------------------------ one input */

static void one(agit *g, void *arg) {
    input *in = (input *)arg;
    const unsigned what = byte(in) % K_COUNT;
    in->how = byte(in);
    if (in->how & 0x80) {
        const unsigned hi = byte(in);
        ag_test_fail_at((int64_t)((hi << 8 | byte(in)) & 0xFFF), -1);
    }
    switch (what) {
        case K_LOOSE: loose(g, in); break;
        case K_PACK: pack(g, in); break;
        case K_ENTRIES: entries(g, in); break;
        case K_IDX: idx(g, in); break;
        case K_TREE: as_object(g, in, AGIT_TREE); break;
        case K_COMMIT: as_object(g, in, AGIT_COMMIT); break;
        case K_TAG: as_object(g, in, AGIT_TAG); break;
        case K_INDEX: an_index(g, in); break;
        case K_CONFIG: config(g, in); break;
        case K_PATTERNS: patterns(g, in); break;
        case K_SERVER: server(g, in); break;
        case K_TEXTS: texts(in); break;
        case K_DELTA: delta(g, in); break;
        case K_NAMES: names(g, in); break;
        default: refs(g, in);
    }
}

static void look_around(agit *g, void *arg) { /* what no input may leave, and what belongs to one input only */
    const unsigned what = *(const unsigned *)arg;
    static const char *const dirs[] = {".git", ".git/objects/pack", ".git/refs/heads"};
    size_t i, k, n;
    ag_name *a;
    (void)g;
    for (i = 0; i < 3; i++) {
        a = ag_list(U, P("%s/%s", W, dirs[i]), &n);
        for (k = 0; k < n; k++) {
            if (ag_ends(a[k].name, ".lock") || ag_starts(a[k].name, "tmp_")) printf("left behind: %s/%s\n", dirs[i], a[k].name), fflush(stdout), abort();
            if (i == 1) ag_unlink(U, P("%s/%s/%s", W, dirs[i], a[k].name));
        }
    }
    if (!ag_oid_zero(&LAST) && !ag_oid_eq(&LAST, &HEAD_ID)) ag_unlink(U, ag_loose_path(U, P("%s/.git/objects", W), &LAST));
    memset(&LAST, 0, sizeof LAST);
    if (what == K_CONFIG) put(P("%s/global", W), "", 0);
    if (what == K_PATTERNS) remove(P("%s/.gitignore", W)), remove(P("%s/.gitattributes", W)), remove(P("%s/d/.gitignore", W));
    if (what == K_INDEX) remove(P("%s/.git/other-index", W)), env("GIT_INDEX_FILE", P("%s/.git/index", W));
    if (what == K_REFS) refs_as_they_were();
}

int ac_fuzz_target(const uint8_t *data, size_t size) {
    static int64_t live;
    agit *g;
    input in;
    unsigned what = size ? data[0] % K_COUNT : 0;
    int code;
    if (!U) MUST(!agit_new(&U) && !ag_try(U, setup, 0, 1));
    live = ag_test_live();
    MUST(!agit_new(&g));
    agit_set_output(g, quiet, 0);
    MUST(!agit_open(g, W));
    in.p = (const char *)data, in.n = size, in.how = 0;
    code = ag_try(g, one, &in, 1);
    ag_test_fail_at(-1, -1);
    MUST(code <= 0 && code >= AGIT_ERR_CANCELLED && code != AGIT_ERR);
    MUST(!code || *g->rt->msg);
    agit_free(g);
    MUST(ag_test_live() == live);
    MUST(!ag_try(U, look_around, &what, 1));
    return 0;
}

/* ------------------------------------------------------------------ the first samples */

#ifdef FUZZ_SEEDS
static const char *OUT;
static int count;
static void seed(int what, int how, const void *p, size_t n) {
    ag_buf b = {0};
    ag_putc(U, &b, what), ag_putc(U, &b, how), ag_put(U, &b, p, n);
    put(P("%s/%02d-%03d", OUT, what, count++), b.p, b.n);
    if (n < 3000 && how < 128) { /* and with an allocation that fails */
        ac_fuzz_target((const uint8_t *)b.p, b.n);
        b.n = 0;
        ag_putc(U, &b, what), ag_putc(U, &b, how | 128), ag_putc(U, &b, 0), ag_putc(U, &b, 5 + count % 50), ag_put(U, &b, p, n);
        put(P("%s/%02d-%03d", OUT, what, count++), b.p, b.n);
        ac_fuzz_target((const uint8_t *)b.p, b.n);
    }
}
#define SEED(what, how, text) seed(what, how, text, sizeof(text) - 1)

static void seeds(agit *g, void *arg) {
#define ID "4b825dc642cb6eb9a060e54bf8d69288fbee4904"
#define WHO "A <a@b> 1700000000 +0100\n"
    size_t n, i;
    char *p;
    ag_buf b = {0};
    (void)g, (void)arg;
    ag_mkdirs(U, OUT);
    SEED(K_LOOSE, 1, "blob 4\0abcd"), SEED(K_LOOSE, 3, "tree 0\0");
    p = ag_slurp(U, ag_loose_path(U, P("%s/.git/objects", W), &HEAD_ID), 1 << 20, &n);
    seed(K_LOOSE, 0, p, n);
    seed(K_PACK, 3, PACK + 12, PACK_N - 32);
    /* type, size, base, length, data */
    SEED(K_ENTRIES, 0, "\3\0\0\6abcdef" "\6\0\1\7\6\7\220\6\1x" "\7\0\1\5\14\2\2ab" "\1\0\0\3abc" "\7\0\3\3xyz");
    SEED(K_ENTRIES, 0, "\3\0\0\4abcd" "\6\0\1\4\4\4\220\4" "\6\0\1\4\4\4\220\4" "\6\0\3\4\4\4\220\4" "\6\0\177\4\4\4\220\4" "\3\177\0\1a");
    for (i = 0; i < 3; i++) {
        ag_buf t = {0};
        int k;
        for (k = 0; k < 3; k++) {
            agit_oid id;
            agit_hash_object(AGIT_BLOB, k == 0 ? "one\n" : k == 1 ? "two\n" : "three\n", k == 2 ? 6 : 4, &id);
            ag_put(U, &t, id.b, 20);
        }
        ag_put(U, &t, "\0\0\0\0\0\0\0\0\0\0\0\0", 12);
        ag_put(U, &t, i ? "\0\0\0\14\200\0\0\0\0\0\0\14\0\0\0\0\0\0\0\14" : "\0\0\0\14\0\0\0\14\0\0\0\14", i ? 20 : 12);
        seed(K_IDX, 1, t.p, t.n);
    }
    for (i = 0; i < 16; i += 3) SEED(K_TREE, (int)i, "100644 a\0aaaaaaaaaaaaaaaaaaaa120000 b\0aaaaaaaaaaaaaaaaaaaa40000 d\0aaaaaaaaaaaaaaaaaaaa160000 e\0aaaaaaaaaaaaaaaaaaaa");
    SEED(K_TREE, 0, "100644 .git\0aaaaaaaaaaaaaaaaaaaa"), SEED(K_TREE, 0, "40000 ..\0aaaaaaaaaaaaaaaaaaaa"), SEED(K_TREE, 0, "100644 .GIT\0aaaaaaaaaaaaaaaaaaaa100755 git~1\0aaaaaaaaaaaaaaaaaaaa");
    for (i = 0; i < 16; i++) SEED(K_COMMIT, (int)i, "tree " ID "\nauthor " WHO "committer " WHO "\nsubject\n\nbody\n");
    SEED(K_COMMIT, 3, "tree " ID "\nparent " ID "\nparent " ID "\nauthor " WHO "committer " WHO "encoding latin1\ngpgsig x\n y\n\nsubject\nmore\n");
    for (i = 0; i < 16; i += 5) SEED(K_TAG, (int)i, "object " ID "\ntype tree\ntag v1\ntagger " WHO "\nwords\n");
    p = ag_slurp(U, P("%s/.git/index", W), 1 << 20, &n);
    seed(K_INDEX, 1, p, n - 20), seed(K_INDEX, 2 << 3, p + 12, n - 32);
    ag_put(U, &b, p + 12, 62), ag_put(U, &b, "a\0b\0", 4);
    seed(K_INDEX, 1 << 3 | 1 << 1, b.p, b.n), seed(K_INDEX, 1 << 3 | 2 << 1, b.p, b.n);
    SEED(K_CONFIG, 0, "[core]\n\tbare = false ; x\n[a \"b c\"]\n\tk = \"v \\\" \\t\" # y\n\tlong = a \\\n  b\n\tflag\n[a]\nn = 12k\n");
    SEED(K_CONFIG, 0, "[.a]\n\tb = 1\n[ \"x\"]\n\tb = 2\n[.]\n\tc\n");
    SEED(K_CONFIG, 1, "[include]\n\tpath = global\n[a]\n\tb = 1\n\tb = 2\n[includeIf \"gitdir:~/\"]\n\tpath = x\n[remote \"o\"]\n\turl = y\n");
    SEED(K_PATTERNS, 0, "d/e.txt\0*.txt\n!/d/*.txt\n**/e*\n\\#x\nd/\n[a-c[:alpha:]]?\n"), SEED(K_PATTERNS, 3, "a/b/c\0a/**/c text=auto eol=crlf -diff\n[attr]bin -text\n*.x bin export-ignore\n");
    SEED(K_SERVER, 0, "001e# service=git-upload-pack\n0000000eversion 2\n0015agent=git/2.40.0\n0012fetch=shallow\n0000");
    SEED(K_SERVER, 0, "001e# service=git-upload-pack\n0000004e" ID " HEAD\0ofs-delta symref=HEAD:refs/heads/a\n003d" ID " refs/heads/a\n0000");
    SEED(K_SERVER, 2, "0051" ID " HEAD symref-target:refs/heads/main\n003d" ID " refs/heads/a\n0000");
    SEED(K_SERVER, 4, "000eunpack ok\n0014ok refs/heads/a\n0017ng refs/heads/b no\n0000"), SEED(K_SERVER, 3, "0031\001000eunpack ok\n0014ok refs/heads/a\n0000000a\2hello0000");
    SEED(K_SERVER, 5, "https://user:secret@example.com:8080/a/b.git?x");
    b.n = 0;
    ag_puts(U, &b, "0014acknowledgments\n0008NAK\n0001000dpackfile\n"), ag_puts(U, &b, P("%04x\1", (unsigned)PACK_N + 5)), ag_put(U, &b, PACK, PACK_N), ag_puts(U, &b, "000a\2done\n0000");
    seed(K_SERVER, 7, b.p, b.n), seed(K_SERVER, 7 | 3 << 4, b.p, b.n);
    b.n = 0;
    ag_puts(U, &b, "0035shallow " ID "\n00000008NAK\n"), ag_put(U, &b, PACK, PACK_N);
    seed(K_SERVER, 6 | 8, b.p, b.n), seed(K_SERVER, 6 | 8 | 1 << 4, b.p, b.n);
    SEED(K_TEXTS, 3, "a\nb\nc\nd\ne\n\0a\nx\nc\ne\nf"), SEED(K_TEXTS, 0, "a\nb\na\nb\na\n\0b\na\nb\n\n");
    SEED(K_DELTA, 0, "\12" "0123456789\12\15\220\12\3abc"), SEED(K_DELTA, 1, "\60" "the quick brown fox jumps over the lazy dog, manythe quick brown fox jumps over a dog, and more many");
    SEED(K_NAMES, 0, "refs/heads/main\nrefs/tags/x"), SEED(K_NAMES, 0, "a/.git/b\nx"), SEED(K_NAMES, 0, "2005-04-07T22:13:13Z\niso"), SEED(K_NAMES, 0, "yesterday\nraw"), SEED(K_NAMES, 0, "~1^{tree}\n"), SEED(K_NAMES, 0, ":a.txt\n"), SEED(K_NAMES, 0, "/first\n"),
        SEED(K_NAMES, 0, "+refs/heads/*:refs/remotes/o/*\nrefs/heads/x"), SEED(K_NAMES, 0, "v1..main\n"), SEED(K_NAMES, 0, "2 weeks ago\nrelative"), SEED(K_NAMES, 0, "Thu Apr 7 15:13:13 2005 -0700\n");
    SEED(K_REFS, 0, "# pack-refs with: peeled fully-peeled sorted \n" ID " refs/heads/p\n" ID " refs/tags/v2\n^" ID "\n"), SEED(K_REFS, 1, "ref: refs/heads/main\n"), SEED(K_REFS, 1, ID "\n");
    SEED(K_REFS, 2, ID " " ID " A <a@b> 1700000000 +0000\tcommit: x\n" ID " " ID " A <a@b> 1700000001 +0000\tcommit: y\n");
}

int main(int argc, char **argv) {
    if (argc != 2) return printf("usage: fuzz_seeds DIR\n"), 2;
    OUT = argv[1];
    ac_fuzz_target((const uint8_t *)"\13\0a", 3);
    if (ag_try(U, seeds, 0, 1)) return printf("%s\n", agit_error(U)), 1;
    printf("fuzz_seeds: %d samples\n", count);
    return 0;
}
#endif
