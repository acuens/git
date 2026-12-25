/*
 * agit_gc.c - fsck, which reads every object there is and follows every link, and gc, which packs what
 * is in use into one file and removes what has been out of use for some time.
 */
#include "agit_internal.h"

#include <stdlib.h>

/* ------------------------------------------------------------------ what is in use */

typedef struct ids {
    agit_oid *a;
    size_t n, cap;
} ids;

static void add_id(agit *g, ids *l, const agit_oid *id) {
    if (ag_oid_zero(id)) return;
    AG_ROOM(g, l->a, l->n, l->cap, agit_oid);
    l->a[l->n++] = *id;
}

static void add_logs(agit *g, ids *l, const char *dir, int depth) {
    size_t n = 0, i, size;
    ag_name *a = ag_list(g, dir, &n);
    ag_tick(g);
    if (depth > 64) ag_fail(g, AGIT_ERR_LIMIT, "'%s' is too deep", dir);
    for (i = 0; i < n; i++) {
        char *path = ag_own(g, dir, a[i].name), *text, *s;
        agit_oid id;
        if (a[i].kind == AG_DIR) add_logs(g, l, path, depth + 1);
        if (a[i].kind != AG_FILE || !(text = ag_slurp(g, path, (size_t)1 << 28, &size))) continue;
        for (s = text; *s; s += strcspn(s, "\n"), s += *s == '\n') {
            if (strcspn(s, "\n") < 82) continue;
            if (ag_oid_hex(s, &id)) add_id(g, l, &id);
            if (ag_oid_hex(s + 41, &id)) add_id(g, l, &id);
        }
        ag_free(text), ag_free(path);
    }
}

static void add_heads(agit *g, ids *l, const char *dir, int what) { /* of one working tree, 1: HEAD and the like, 2: logs, 4: index */
    size_t i, n = 0;
    const ag_name *a = what & 1 ? ag_list(g, dir, &n) : 0;
    agit_oid id;
    char *s;
    ag_index ix;
    for (i = 0; i < n; i++) {
        if (!ag_ref_place(a[i].name) && strcmp(a[i].name, "AUTO_MERGE")) continue;
        for (s = ag_slurp_own(g, dir, a[i].name, 1 << 26, 0); s && *s; s += strcspn(s, "\n"), s += *s == '\n')
            if (strcspn(s, "\n") >= 40 && ag_oid_hex(s, &id) && ag_has(g, &id)) add_id(g, l, &id); /* FETCH_HEAD may be old */
    }
    if (what & 2) add_logs(g, l, ag_own(g, dir, "logs"), 0);
    memset(&ix, 0, sizeof ix);
    s = what & 4 ? ag_slurp_own(g, dir, "index", (size_t)1 << 30, &n) : 0;
    if (s) ag_index_parse(g, &ix, (uint8_t *)s, n);
    for (i = 0; i < ix.n; i++)
        if (!AG_IS_SUB(ix.a[i].mode)) add_id(g, l, &ix.a[i].id);
}

ag_name *ag_trees(agit *g, size_t *n) {
    char *dir = ag_str(g, "%s/worktrees", g->common);
    ag_stat st;
    const int link = ag_lstat(g, dir, &st) == AG_LINK;
    ag_name *w = link ? 0 : ag_list(g, dir, n), *a;
    size_t i, k = 0;
    a = (ag_name *)ag_alloc(g, ag_mul(g, *n + 2, sizeof *a));
    a[k].name = g->common, a[k++].kind = AG_DIR;
    if (link) a[k].name = dir, a[k++].kind = AG_LINK;
    for (i = 0; w && i < *n; i++)
        if (w[i].kind == AG_DIR || w[i].kind == AG_LINK) a[k].name = ag_str(g, "%s/%s", dir, w[i].name), a[k++].kind = w[i].kind;
    *n = k;
    return a;
}

static void live(agit *g, ids *l, const char *name, const agit_oid *id) {
    if (ag_oid_zero(id) || !ag_has(g, id)) ag_fail(g, AGIT_ERR_CORRUPT, "'%s' names %H, but there is no such object: nothing is removed", name, id);
    add_id(g, l, id);
}

static ag_ref_ent *live_refs(agit *g, ids *l, const char *dir, int raw, size_t *n) {
    size_t i;
    ag_ref_ent *a = ag_refs_raw(g, dir, "refs/", raw, n);
    if (g->bad_refs) ag_fail(g, AGIT_ERR_CORRUPT, "a ref is damaged, fsck says which: nothing is removed");
    for (i = 0; i < *n; i++)
        if (*dir || !a[i].sym) live(g, l, *dir ? ag_str(g, "%s/%s", dir, a[i].name) : a[i].name, &a[i].id);
    return a;
}

/* what nobody names is removed: so all that can name something must be read, or nothing is */
static void roots(agit *g, ids *l) {
    size_t n = 0, m = 0, own, i, k;
    agit_oid id;
    char *last;
    const ag_name *tree = ag_trees(g, &n);
    const ag_ref_ent *refs = live_refs(g, l, "", 0, &m);
    for (i = 0; i < n; i++) {
        const char *dir = tree[i].name;
        live_refs(g, l, dir, 2, &own); /* fails for a link */
        for (k = 0; k < m; k++) /* one that leads to BISECT_HEAD, say, leads to another place in each of them */
            if (refs[k].sym && ag_ref_in(g, dir, refs[k].name, &id, 0)) live(g, l, refs[k].name, &id);
        if (ag_ref_in(g, dir, "HEAD", &id, &last)) live(g, l, ag_str(g, "%s/HEAD", dir), &id);
        else if (!ag_starts(last, "refs/heads/")) ag_fail(g, AGIT_ERR_CORRUPT, "'%s/HEAD' leads to '%s', and that is not there: nothing is removed", dir, last);
        add_heads(g, l, dir, 7);
    }
}

/* ------------------------------------------------------------------ fsck */

enum { TYPE = 7, USED = 8, REACHED = 16, BROKEN = 32, SAID = 5 }; /* and the bit SAID + type: something says that it is of this type */

typedef struct check {
    ag_map map; /* the type of every object that is there and good */
    ids left;   /* to be followed */
    int strict, errors, warnings, comma, blind; /* blind: not all that is in use is known */
    uint64_t objects;
    const char *path; /* of a loose one */
    const agit_oid *id;
} check;

static void complain(agit *g, check *k, const agit_oid *id, const char *what) {
    k->errors++;
    if (g->rt->json) {
        ag_out(g, &",{\"id\":%i,\"message\":%j}"[!k->comma], id, what);
        k->comma = 1;
    } else if (id) ag_note(g, "error in %H: %s", id, what);
    else ag_note(g, "error: %s", what);
}

static void use(agit *g, check *k, const agit_oid *id, int type) { *ag_map_at(g, &k->map, id, 1) |= USED | 1u << (SAID + type); }

static const char *person(const char *s, const char *end) { /* "Name <mail> 1700000000 +0100\n" */
    const char *p = s, *d;
    if (p == end || *p == '<') return "no name before the address";
    while (p < end && !strchr("<>\n", *p)) p++;
    if (p == end || *p != '<' || p == s || p[-1] != ' ') return "a bad name";
    for (p++; p < end && !strchr("<>\n", *p); p++) {}
    if (p == end || *p != '>' || end - p < 4 || p[1] != ' ') return "a bad address";
    for (d = p += 2; p < end && *p >= '0' && *p <= '9'; p++) {}
    if (p == d || p - d > 18 || (*d == '0' && p - d > 1) || p == end || *p != ' ') return "a bad date";
    if (end - p < 7 || (p[1] != '+' && p[1] != '-') || strspn(p + 2, "0123456789") != 4 || p[6] != '\n') return "a bad time zone";
    return 0;
}

static void line_of(agit *g, const char *p, const char *end, const char *word) {
    const char *why;
    while (p < end && *p != '\n' && !ag_starts(p, word)) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        p = nl ? nl + 1 : end;
    }
    if (p >= end || *p == '\n') ag_fail(g, AGIT_ERR_CORRUPT, "the line '%s' is missing", word);
    if ((why = person(p + strlen(word), end)) != 0) ag_fail(g, AGIT_ERR_CORRUPT, "%s in the line '%s'", why, word);
}

static void look(agit *g, check *k, const agit_oid *id, const ag_obj *o) {
    const char *p = (const char *)o->p, *end = p + o->n;
    size_t i;
    k->objects++;
    if (o->type == AGIT_TREE) {
        ag_tree t;
        ag_tree_check(g, o);
        ag_tree_init(&t, o);
        while (ag_tree_next(g, &t)) {
            if (ag_oid_zero(&t.id)) ag_fail(g, AGIT_ERR_CORRUPT, "the entry %s is all zeros", ag_quoted(g, ag_strndup(g, t.name, t.len)));
            if (!ag_name_ok(0, t.name, t.len, 0)) ag_fail(g, AGIT_ERR_SECURITY, "the forbidden name %s", ag_quoted(g, ag_strndup(g, t.name, t.len)));
            if (k->strict && t.raw != t.mode) ag_fail(g, AGIT_ERR_CORRUPT, "the mode %o of %s", (unsigned)t.raw, ag_quoted(g, ag_strndup(g, t.name, t.len)));
            if (!AG_IS_SUB(t.mode)) use(g, k, &t.id, AG_IS_DIR(t.mode) ? AGIT_TREE : AGIT_BLOB);
        }
    } else if (o->type == AGIT_COMMIT) {
        ag_commit c;
        ag_commit_parse(g, o, &c);
        line_of(g, p, end, "author "), line_of(g, p, end, "committer ");
        use(g, k, &c.tree, AGIT_TREE);
        for (i = 0; i < c.n_parents && !ag_is_shallow(g, id); i++) use(g, k, &c.parents[i], AGIT_COMMIT);
        ag_free(c.parents);
    } else if (o->type == AGIT_TAG) {
        ag_tag t;
        ag_tag_parse(g, o, &t);
        if (t.has_tagger) line_of(g, p, end, "tagger ");
        if (!ag_ref_ok(ag_str(g, "refs/tags/%S", t.name, t.name_n), 0)) ag_fail(g, AGIT_ERR_CORRUPT, "the name of the tag");
        use(g, k, &t.id, t.type);
    }
    *ag_map_at(g, &k->map, id, 1) |= (uint32_t)o->type;
}

typedef struct one {
    check *k;
    const agit_oid *id;
    const ag_obj *o;
    const char *path; /* of a loose object; the name of a ref */
    const char *dir;  /* of the working tree that this HEAD belongs to */
    ag_pack *pk;
    int what; /* for ag_refs_raw() or add_heads() */
} one;

/* what cannot be read is written down, and the rest is looked at all the same; but that memory is short is no fault of an object */
static int try_one(agit *g, void (*fn)(agit *, void *), one *x) {
    const int code = ag_try(g, fn, x, 0);
    if (code == AGIT_ERR_NOMEM || code == AGIT_ERR_CANCELLED) ag_rethrow(g, code);
    if (code) {
        complain(g, x->k, x->id, g->rt->msg);
        if (x->id) *ag_map_at(g, &x->k->map, x->id, 1) |= BROKEN;
    }
    return code;
}

static void look_at(agit *g, void *arg) {
    const one *x = (const one *)arg;
    look(g, x->k, x->id, x->o);
}

static int packed_one(agit *g, void *ctx, const agit_oid *id, const ag_obj *o) {
    one x;
    memset(&x, 0, sizeof x);
    x.k = (check *)ctx, x.id = id, x.o = o;
    try_one(g, look_at, &x);
    return 0;
}

static void read_loose(agit *g, void *arg) {
    const one *x = (const one *)arg;
    ag_obj o;
    ag_loose_read(g, x->path, x->id, &o, 1);
    look(g, x->k, x->id, &o);
    ag_free(o.p);
}

static int loose_one(agit *g, void *ctx, const agit_oid *id, const char *path) {
    one x;
    memset(&x, 0, sizeof x);
    x.k = (check *)ctx, x.id = id, x.path = path;
    ag_tick(g);
    try_one(g, read_loose, &x);
    return 0;
}

static void read_pack(agit *g, void *arg) {
    const one *x = (const one *)arg;
    ag_pack_verify(g, x->pk, packed_one, x->k);
}

static void reach(agit *g, const one *x, const agit_oid *id) {
    if (ag_oid_zero(id)) complain(g, x->k, x->id, "it names an object that is all zeros"); /* add_id() leaves it out */
    else add_id(g, &x->k->left, id);
}

static void follow(agit *g, void *arg) { /* what is reached must be there, and what it names is reached, too */
    const one *x = (const one *)arg;
    check *k = x->k;
    uint32_t *v = ag_map_at(g, &k->map, x->id, 1);
    ag_obj o;
    size_t i;
    if (*v & (REACHED | BROKEN)) return;
    *v |= REACHED;
    ag_tick(g);
    if (!(*v & TYPE)) { /* an alternate has it, or nobody */
        uint64_t size;
        if (!ag_header(g, x->id, &size)) complain(g, k, x->id, "this object is missing");
        return;
    }
    if ((*v & TYPE) == AGIT_BLOB) return;
    ag_get_obj(g, x->id, 0, &o);
    if (o.type == AGIT_TREE) {
        ag_tree t;
        ag_tree_init(&t, &o);
        while (ag_tree_next(g, &t))
            if (!AG_IS_SUB(t.mode)) add_id(g, &k->left, &t.id);
    } else if (o.type == AGIT_COMMIT) {
        ag_commit c;
        ag_commit_parse(g, &o, &c);
        reach(g, x, &c.tree);
        for (i = 0; i < c.n_parents && !ag_is_shallow(g, x->id); i++) reach(g, x, &c.parents[i]);
        ag_free(c.parents);
    } else {
        ag_tag t;
        ag_tag_parse(g, &o, &t);
        reach(g, x, &t.id);
    }
    ag_free(o.p);
}

static int type_of(agit *g, const agit_oid *id, uint32_t v) { /* 0: broken, or not there; an alternate can have it */
    uint64_t size;
    return v & (TYPE | BROKEN) ? (int)(v & TYPE) : ag_header(g, id, &size);
}

static void compare(agit *g, void *arg) { /* what it is with what is said of it, once */
    const one *x = (const one *)arg;
    uint32_t *v = ag_map_at(g, &x->k->map, x->id, 0), said = *v >> SAID;
    int type, t;
    *v &= TYPE | USED | REACHED | BROKEN;
    type = type_of(g, x->id, *v);
    for (t = AGIT_COMMIT; type && t <= AGIT_TAG; t++)
        if (t != type && said >> t & 1) complain(g, x->k, x->id, ag_str(g, "this %s is named as a %s", ag_type_name(type), ag_type_name(t)));
}

static void look_at_ref(agit *g, void *arg) {
    const one *x = (const one *)arg;
    check *k = x->k;
    const char *path = x->dir && strcmp(x->dir, g->dir) ? ag_str(g, "%s/%s", x->dir, x->path) : x->path, *name = ag_safe(g, path, strlen(path));
    const int head = !strcmp(x->path, "HEAD");
    agit_oid id;
    char *last = 0;
    uint32_t v;
    int type;
    if (x->id) id = *x->id;
    else if (!ag_ref_in(g, x->dir ? x->dir : g->dir, x->path, &id, &last)) {
        if (!ag_ref_ok(last, 1)) complain(g, k, 0, ag_str(g, ag_ends(last, "/") ? "'%s' is a symbolic link, and not followed" : "'%s' is no name of a ref", name));
        else if (head ? !ag_starts(last, "refs/heads/") : strcmp(last, x->path)) complain(g, k, 0, ag_str(g, "%s is damaged: it leads to '%s', and that is not there", name, last));
        return; /* or it is not yet born, or gone since */
    }
    add_id(g, &k->left, &id);
    if (!k->blind && head && ag_starts(last, "refs/heads/")) return; /* it is looked at as a branch */
    v = *ag_map_at(g, &k->map, &id, 1), type = type_of(g, &id, v);
    if (v & BROKEN) return;
    if (head) { /* when there is no such object, follow() says it */
        if (ag_oid_zero(&id)) complain(g, k, &id, ag_str(g, "%s is all zeros", name)); /* but not this: add_id() leaves it out */
        else if (type && type != AGIT_COMMIT) complain(g, k, &id, ag_str(g, "%s is no commit", name));
    } else if (!type) complain(g, k, &id, ag_str(g, "the ref '%s' names it, but there is no such object", name));
    else if (type != AGIT_COMMIT && ag_starts(name, "refs/heads/")) complain(g, k, &id, ag_str(g, "the branch '%s' is no commit", name));
}

static void look_at_refs(agit *g, void *arg) { /* each is read on its own: one that is damaged does not hide the others */
    one x = *(const one *)arg;
    size_t i, n = 0;
    ag_ref_ent *refs = ag_refs_raw(g, x.dir, "refs/", x.what, &n);
    for (i = 0; i < n; i++) x.id = refs[i].sym ? 0 : &refs[i].id, x.path = refs[i].name, try_one(g, look_at_ref, &x);
}

static void look_at_heads(agit *g, void *arg) { add_heads(g, &((const one *)arg)->k->left, ((const one *)arg)->dir, ((const one *)arg)->what); }

static void look_at_trees(agit *g, void *arg) {
    one x = *(const one *)arg;
    size_t i, n = 0;
    const ag_name *tree = ag_trees(g, &n);
    for (i = 0; i < n; i++) {
        x.dir = tree[i].name, x.path = "HEAD", x.what = 3;
        if (tree[i].kind == AG_LINK) {
            complain(g, x.k, 0, ag_str(g, "'%s' is a symbolic link, and not followed", ag_safe(g, x.dir, strlen(x.dir)))), x.k->blind = 1;
            continue;
        }
        try_one(g, look_at_ref, &x);
        if (strcmp(x.dir, g->dir)) x.k->blind |= try_one(g, look_at_refs, &x);
        for (x.what = 1; x.what < 8; x.what *= 2) x.k->blind |= try_one(g, look_at_heads, &x);
    }
}

void ag_cmd_fsck(agit *g, ag_args *a) {
    int opt;
    check k;
    ag_pack *pk;
    size_t i, n = 0;
    agit_oid id;
    int dangling = 1, comma = 0;
    one x;
    memset(&k, 0, sizeof k), memset(&x, 0, sizeof x), memset(&id, 0, sizeof id);
    x.k = &k;
    while ((opt = ag_next(g, a, "s=strict D=no-dangling .=full,no-progress")) != 0)
        switch (opt) {
        case 's': k.strict = 1; break;
        case 'D': dangling = 0; break;
        }
    if (a->n_rest) ag_fail(g, AGIT_ERR_ARG, "fsck looks at everything, not at single objects");
    ag_shallow_load(g);
    ag_map_at(g, &k.map, &id, 1); /* what a failure gives back is newer than these */
    AG_ROOM(g, k.left.a, k.left.n, k.left.cap, agit_oid);
    if (g->rt->json) ag_json_begin(g, "fsck", ",\"errors\":[");
    ag_loose_each(g, loose_one, &k);
    ag_odb_scan(g);
    for (pk = g->odb->packs; pk; pk = pk->next) {
        if (!ag_starts(pk->path, g->odb->dirs[0])) continue; /* an alternate's is checked there */
        x.id = 0, x.pk = pk;
        try_one(g, read_pack, &x);
    }
    do /* a failure can make the map larger: then everything is in another place */
        for (n = k.map.cap, i = 0; i < k.map.cap; i++)
            if (k.map.v[i] >> (SAID + 1)) id = k.map.k[i], x.id = &id, try_one(g, compare, &x);
    while (n != k.map.cap);
    x.id = 0, x.what = 1;
    if (try_one(g, look_at_refs, &x)) k.blind = 1, x.what = 3, try_one(g, look_at_refs, &x);
    k.blind |= try_one(g, look_at_trees, &x);
    for (i = 0; i < k.left.n; i++) *ag_map_at(g, &k.map, &k.left.a[i], 1) |= USED;
    while (k.left.n) id = k.left.a[--k.left.n], x.id = &id, try_one(g, follow, &x);
    if (g->rt->json) ag_out(g, "],\"dangling\":[");
    for (i = 0; dangling && !k.blind && i < k.map.cap; i++) {
        const uint32_t v = k.map.v[i];
        if (!(v & TYPE) || v & USED) continue;
        if (!g->rt->json) ag_out(g, "dangling %s %H\n", ag_type_name((int)(v & TYPE)), &k.map.k[i]);
        else ag_out(g, &",{\"type\":\"%s\",\"id\":\"%H\"}"[!comma], ag_type_name((int)(v & TYPE)), &k.map.k[i]), comma = 1;
    }
    if (g->rt->json) ag_out(g, "],\"objects\":%L,\"clean\":%b", k.objects, !k.errors), ag_json_end(g, "");
    if (k.errors) g->rt->status = 1;
    ag_api(g);
}

/* ------------------------------------------------------------------ gc */

typedef struct cleaning {
    int64_t expire; /* what is older and not in use goes */
    ag_wants used, old;
    int64_t old_time;
    ag_map gone; /* loose objects that may be removed, 1: when they are old enough */
    uint64_t pruned, unpacked, packs, kept;
    char *new_pack[2];
} cleaning;

static void to_pack(agit *g, void *ctx, const void *p, size_t n) { ag_ipack_data(g, (ag_ipack *)ctx, p, n); }

static char *write_pack(agit *g, ag_wants *w) {
    ag_ipack ip;
    agit_oid sum, name;
    if (!w->n) return 0;
    ag_ipack_begin(g, &ip);
    ag_pack_objects(g, w, 1, to_pack, &ip, &sum);
    ag_ipack_end(g, &ip, &name, 0);
    return ag_str(g, "%s/pack/pack-%H", g->odb->dirs[0], &name);
}

static int in_kept_pack(agit *g, const agit_oid *id) {
    ag_pack *pk;
    uint32_t at;
    for (pk = g->odb->packs; pk; pk = pk->next) {
        if (!pk->keep) continue;
        ag_pack_load(g, pk);
        if (ag_pack_find(pk, id, &at)) return 1;
    }
    return 0;
}

static int sweep(agit *g, void *ctx, const agit_oid *id, const char *path) { /* loose objects, after the packs are in place */
    cleaning *c = (cleaning *)ctx;
    ag_stat st;
    ag_pack *pk;
    uint32_t at;
    for (pk = g->odb->packs; pk; pk = pk->next) {
        ag_pack_load(g, pk);
        if (!ag_pack_find(pk, id, &at)) continue;
        ag_unlink(g, path);
        c->unpacked++;
        return 0;
    }
    if (ag_map_at(g, &c->used.seen, id, 0)) return 0; /* in use, but not packed: an alternate has it, or it is new */
    if (ag_lstat(g, path, &st) == AG_FILE && st.mtime <= c->expire) ag_unlink(g, path), c->pruned++;
    else c->kept++;
    return 0;
}

static void remove_temporary(agit *g, const char *dir, int64_t expire) {
    size_t n = 0, i;
    ag_name *a = ag_list(g, dir, &n);
    for (i = 0; i < n; i++) {
        const char *path = ag_str(g, "%s/%s", dir, a[i].name);
        ag_stat st;
        if (a[i].kind == AG_FILE && ag_starts(a[i].name, "tmp_") && ag_lstat(g, path, &st) == AG_FILE && st.mtime < expire) ag_unlink(g, path);
    }
}

static void clean(agit *g, cleaning *c) {
    static const char parts[] = ".idx\0.pack\0.rev\0.bitmap\0.mtimes\0.promisor\0";
    const char *part;
    ids start;
    size_t i, k, n = 0;
    ag_pack *pk;
    ag_wants all;
    char **old = 0;
    size_t n_old = 0, cap_old = 0;
    ag_stat st;
    const char *objects = g->odb->dirs[0];
    memset(&start, 0, sizeof start), memset(&all, 0, sizeof all);
    ag_shallow_load(g);
    ag_odb_scan(g);
    roots(g, &start);
    for (i = k = 0; i < start.n; i++) /* old logs may name what is long gone */
        if (ag_has(g, &start.a[i])) start.a[k++] = start.a[i];
    ag_reach(g, start.a, k, 0, 0, 0, &all, 0, 0);
    for (pk = g->odb->packs; pk; pk = pk->next) { /* one that has not been read looks empty, and would go with all that is in it */
        ag_pack_load(g, pk);
        if (!pk->idx_n) ag_fail(g, AGIT_ERR_CONFLICT, "the pack '%s' has gone: nothing is removed", pk->path);
    }
    for (i = 0; i < all.n; i++) { /* what an alternate or a pack with .keep has stays there */
        char *path = 0;
        if (!in_kept_pack(g, &all.a[i].id)) {
            uint32_t at;
            for (pk = g->odb->packs; pk && !ag_pack_find(pk, &all.a[i].id, &at); pk = pk->next) {}
            if (pk || ag_lstat(g, path = ag_loose_path(g, objects, &all.a[i].id), &st) == AG_FILE) ag_want_add(g, &c->used, &all.a[i].id, all.a[i].hint);
            else if (g->odb->n_dirs < 2) ag_fail(g, AGIT_ERR_NOTFOUND, "the object %H is missing", &all.a[i].id);
            ag_free(path);
        }
    }
    for (pk = g->odb->packs; pk; pk = pk->next) {
        if (pk->keep) continue;
        AG_ROOM(g, old, n_old, cap_old, char *);
        old[n_old++] = ag_strdup(g, pk->path);
        for (i = 0; i < pk->count; i++) { /* not in use, but only for a short time */
            agit_oid id;
            memcpy(id.b, pk->names + 20 * i, 20);
            if (ag_map_at(g, &all.seen, &id, 0)) continue;
            if (pk->mtime <= c->expire) {
                c->pruned++;
                continue;
            }
            ag_want_add(g, &c->old, &id, 0);
            c->old_time = AG_MAX(c->old_time, pk->mtime);
        }
    }
    c->kept = c->old.n;
    c->new_pack[0] = write_pack(g, &c->used);
    c->new_pack[1] = write_pack(g, &c->old);
    if (c->new_pack[1]) ag_utime(g, ag_str(g, "%s.pack", c->new_pack[1]), c->old_time);
    c->used.seen = all.seen;
    ag_odb_free(g); /* closes the files */
    ag_odb_open(g); /* fails when objects/ or objects/info is a link */
    ag_unlink(g, ag_str(g, "%s/pack/multi-pack-index", objects = g->odb->dirs[0]));
    for (i = 0; i < n_old; i++) {
        if ((c->new_pack[0] && !strcmp(old[i], c->new_pack[0])) || (c->new_pack[1] && !strcmp(old[i], c->new_pack[1]))) continue;
        AG_EACH(part, parts) ag_unlink(g, ag_str(g, "%s%s", old[i], part));
        c->packs++;
    }
    ag_odb_rescan(g);
    ag_loose_each(g, sweep, c);
    for (i = 0; i < 256; i++) ag_rmdir(g, ag_str(g, "%s/%02x", objects, (unsigned)i));
    if (c->pruned) ag_unlink(g, ag_str(g, "%s/info/commit-graph", objects)), ag_rmtree(g, ag_str(g, "%s/info/commit-graphs", objects));
    remove_temporary(g, objects, c->expire), remove_temporary(g, ag_str(g, "%s/pack", objects), c->expire);
    if (ag_lstat(g, ag_str(g, "%s/info/packs", objects), &st) == AG_FILE) { /* for servers that only hand out files */
        ag_buf b = {0};
        ag_name *a = ag_list(g, ag_str(g, "%s/pack", objects), &n);
        for (i = 0; i < n; i++)
            if (ag_ends(a[i].name, ".pack")) ag_fmt(g, &b, "P %s\n", a[i].name);
        ag_putc(g, &b, '\n');
        ag_spit(g, ag_str(g, "%s/info/packs", objects), b.p, b.n);
    }
}

void ag_cmd_gc(agit *g, ag_args *a) {
    int opt;
    const char *prune = ag_get(g, "gc.pruneexpire");
    cleaning c;
    ids live_ones;
    ag_file *lock;
    char *pid = ag_str(g, "%s/gc.pid", g->common);
    ag_stat st;
    int automatic = 0, i;
    memset(&c, 0, sizeof c), memset(&live_ones, 0, sizeof live_ones);
    while ((opt = ag_next(g, a, "p=prune P=no-prune a=auto !=q,quiet .=aggressive,force")) != 0)
        switch (opt) {
        case 'p': prune = a->val ? ag_val(g, a) : 0; break;
        case 'P': prune = "never"; break;
        case 'a': automatic = 1; break;
        }
    ag_own(g, g->common, "objects/info"), ag_own(g, g->common, "objects/pack"); /* all that it writes and removes is here, or nothing is done */
    for (i = 0; i < 256; i++) ag_own(g, g->common, ag_str(g, "objects/%02x", (unsigned)i));
    if (automatic) {
        const int64_t most = ag_get_int(g, "gc.auto", 6700);
        size_t n = 0, packs = 0;
        const ag_pack *p;
        ag_list(g, ag_str(g, "%s/17", g->odb->dirs[0]), &n); /* one directory of 256 tells enough */
        ag_odb_scan(g);
        for (p = g->odb->packs; p; p = p->next) packs += !p->keep;
        if (most <= 0 || ((int64_t)n * 256 <= most && (int64_t)packs <= ag_get_int(g, "gc.autopacklimit", 50))) {
            if (g->rt->json) ag_json_all(g, "gc", ",\"needed\":false");
            return;
        }
    }
    if (!prune) c.expire = ag_now(0) - 14 * 86400;
    else if (!strcmp(prune, "now") || !strcmp(prune, "all")) c.expire = INT64_MAX;
    else if (!strcmp(prune, "never")) c.expire = INT64_MIN;
    else {
        ag_time t;
        if (!ag_date_parse(g, prune, &t)) ag_fail(g, AGIT_ERR_ARG, "--prune=%s: that is no date, 'now' or 'never'", prune);
        c.expire = t.t;
    }
    if (ag_lstat(g, pid, &st) == AG_FILE && st.mtime < ag_now(0) - 12 * 3600) ag_unlink(g, pid); /* left behind */
    if (!(lock = ag_open(g, pid, AG_CREATE, 0))) ag_fail(g, AGIT_ERR_CONFLICT, "another gc is at work here; if that is not so, remove '%s'", pid);
    {
        const char *text = ag_str(g, "%u acuens-git", (unsigned)ag_pid());
        ag_write(g, lock, text, strlen(text));
    }
    ag_shallow_load(g), roots(g, &live_ones); /* before anything is written: it fails here, or not for what a file says */
    ag_pack_refs(g);
    if (g->precious) ag_note(g, "warning: extensions.preciousObjects is set: only the refs are packed");
    else clean(g, &c);
    ag_close(lock);
    ag_unlink(g, pid);
    if (g->rt->json)
        ag_json_begin(g, "gc", ",\"needed\":true,\"packed\":%L,\"pruned\":%L,\"unreachable_kept\":%L,\"loose_removed\":%L,\"packs_removed\":%L", (uint64_t)c.used.n, c.pruned, c.kept, c.unpacked, c.packs),
            ag_json_end(g, "");
}
