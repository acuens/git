/*
 * agit_work.c - the working tree against the index and trees: what has changed, what is not tracked,
 * and moving from one tree to another without losing anybody's changes and without following a link.
 */
#include "agit_internal.h"

#include <stdlib.h>

char *ag_wpath(agit *g, const char *path) {
    if (!g->work) ag_fail(g, AGIT_ERR_ARG, "this needs a working tree");
    return ag_str(g, ag_ends(g->work, "/") ? "%s%s" : "%s/%s", g->work, path);
}

/* is every directory above path a real one? Links are never followed on the way to a file. *kind: what is in the way */
static int reachable(agit *g, ag_index *ix, const char *path, int *kind, char **where) {
    const char *s = strrchr(path, '/');
    size_t n = s ? (size_t)(s - path) : 0, at = 0;
    char *dir;
    if (!n || (ix->real && strlen(ix->real) == n && !memcmp(ix->real, path, n))) return 1;
    dir = ag_strndup(g, path, n);
    while (at < n) {
        ag_stat st;
        char *full, c;
        at += strcspn(dir + at, "/");
        c = dir[at], dir[at] = 0;
        full = ag_wpath(g, dir);
        if (ag_lstat(g, full, &st) != AG_DIR) {
            if (kind) *kind = st.kind;
            if (where) *where = dir;
            return 0;
        }
        ag_free(full);
        dir[at++] = c;
    }
    ix->real = dir;
    return 1;
}

int ag_wstat(agit *g, ag_index *ix, const char *path, ag_stat *st) {
    char *full;
    int way = AG_NONE;
    if (!reachable(g, ix, path, &way, 0)) {
        memset(st, 0, sizeof *st);
        st->beyond_link = way == AG_LINK;
        return AG_NONE;
    }
    full = ag_wpath(g, path);
    ag_lstat(g, full, st);
    ag_free(full);
    return st->kind;
}

/* ------------------------------------------------------------------ contents */

typedef struct ends {
    size_t crlf, lf, cr;
    int binary;
} ends;

static ends look(const char *p, size_t n) {
    ends e = {0, 0, 0, 0};
    size_t i, plain = 0, odd = 0;
    for (i = 0; i < n; i++) {
        const uint8_t c = (uint8_t)p[i];
        if (c == '\r' && i + 1 < n && p[i + 1] == '\n') e.crlf++, i++;
        else if (c == '\r') e.cr++;
        else if (c == '\n') e.lf++;
        else if (!c) e.binary = 1;
        else if (c == 127 || (c < 32 && c != '\b' && c != '\t' && c != 27 && c != 12)) odd += !(c == 26 && i + 1 == n);
        else plain++;
    }
    if (e.cr || plain / 128 < odd) e.binary = 1;
    return e;
}

char *ag_to_work(agit *g, ag_ignore *ig, const ag_index *ix, const char *path, const char *p, size_t *n, int index_first) {
    ag_attrs a;
    ends e;
    char *out;
    size_t i, k = 0;
    ag_attr(g, ig, path, ix, index_first, &a);
    if (!a.text || a.crlf != 1) return 0;
    e = look(p, *n);
    if (!e.lf || (a.text == 2 && (e.binary || e.crlf))) return 0;
    out = (char *)ag_alloc(g, *n + e.lf + 1);
    for (i = 0; i < *n; i++) {
        if (p[i] == '\n' && !(i && p[i - 1] == '\r')) out[k++] = '\r';
        out[k++] = p[i];
    }
    out[k] = 0;
    *n = k;
    return out;
}

static void from_work(agit *g, ag_ignore *ig, const ag_index *ix, const char *path, char *p, size_t *n) {
    ag_attrs a;
    ends e;
    size_t i, k = 0;
    ag_attr(g, ig, path, ix, 0, &a);
    if (a.filter) ag_fail(g, AGIT_ERR_UNSUPPORTED, "%s has the filter or encoding '%s', which only git can run", ag_quoted(g, path), a.filter);
    if (!a.text) return;
    e = look(p, *n);
    if (!e.crlf) return;
    if (a.text == 2) {
        const ag_ent *old = ix ? ag_index_get(ix, path) : 0;
        if (e.binary) return;
        if (old && AG_IS_REG(old->mode)) { /* one that has CRLF in the repository keeps them */
            ag_obj o;
            int kept;
            if (ag_find(g, &old->id, &o)) {
                kept = look((char *)o.p, o.n).crlf != 0;
                ag_free(o.p);
                if (kept) return;
            }
        }
    }
    for (i = 0; i < *n; i++)
        if (p[i] != '\r' || i + 1 == *n || p[i + 1] != '\n') p[k++] = p[i];
    p[k] = 0;
    *n = k;
}

int ag_sub_head(agit *g, const char *path, agit_oid *id) { /* the commit of a repository inside this one */
    agit sub = {0};
    const int code = g->rt->code;
    char *full = ag_wpath(g, path);
    int ok = 0;
    sub.rt = g->rt;
    if (ag_repo_try(&sub, full) && sub.dir) {
        ok = ag_ref(&sub, "HEAD", id, 0) ? 1 : -1;
        ag_repo_close(&sub);
    }
    g->rt->code = code;
    ag_free(full);
    return ok;
}

char *ag_load_file(agit *g, ag_ignore *ig, const ag_index *ix, const char *path, const ag_stat *st, uint32_t mode, size_t *n) {
    char *full = ag_wpath(g, path), *p = 0, *s;
    if (AG_IS_SUB(mode)) {
        agit_oid id;
        memset(&id, 0, sizeof id);
        ag_sub_head(g, path, &id);
        p = ag_str(g, "Subproject commit %H\n", &id);
        *n = strlen(p);
    } else if (st->kind == AG_LINK) {
        p = ag_readlink(g, full);
        if (AG_WIN)
            for (s = p; *s; s++)
                if (*s == '\\') *s = '/';
        *n = strlen(p);
    } else if (st->kind == AG_FILE) {
        p = ag_slurp(g, full, AGIT_MAX_OBJECT_BYTES, n);
        if (p && AG_IS_REG(mode)) from_work(g, ig, ix, path, p, n);
    }
    if (!p) ag_fail(g, AGIT_ERR_IO, "cannot read %s: it is no file, or it has gone", ag_quoted(g, path));
    ag_free(full);
    return p;
}

void ag_hash_file(agit *g, ag_ignore *ig, const ag_index *ix, const char *path, const ag_stat *st, uint32_t mode, int write, agit_oid *id) {
    size_t n;
    char *p;
    if (AG_IS_SUB(mode)) {
        if (ag_sub_head(g, path, id) != 1) ag_fail(g, AGIT_ERR_NOTFOUND, "the repository %s has no commit", ag_quoted(g, path));
        return;
    }
    p = ag_load_file(g, ig, ix, path, st, mode, &n);
    if (write) ag_put_obj(g, AGIT_BLOB, p, n, id);
    else ag_hash(AGIT_BLOB, p, n, id);
    ag_free(p);
}

uint32_t ag_file_mode(agit *g, const ag_ent *e, const ag_stat *st) {
    if (st->kind == AG_LINK) return 0120000;
    if (st->kind == AG_DIR) return 0160000;
    if (e && AG_IS_LNK(e->mode) && !g->symlinks) return 0120000; /* a link that stands as a file */
    if (!g->filemode) return e && AG_IS_REG(e->mode) ? e->mode : 0100644; /* Windows has no such bit: what is recorded stays */
    return st->exec ? 0100755 : 0100644;
}

int ag_changed(agit *g, ag_ignore *ig, ag_index *ix, ag_ent *e, ag_stat *st) {
    uint32_t mode;
    agit_oid id;
    ag_wstat(g, ix, e->path, st);
    if (e->ext & AG_SKIP || e->flags & AG_VALID) return 0;
    if (AG_IS_SUB(e->mode)) {
        if (st->kind != AG_DIR) return st->kind == AG_NONE ? 'D' : 'T';
        return ag_sub_head(g, e->path, &id) == 1 && !ag_oid_eq(&id, &e->id) ? 'M' : 0;
    }
    if (st->kind != AG_FILE && st->kind != AG_LINK) return 'D';
    mode = ag_file_mode(g, e, st);
    if ((mode & 0170000) != (e->mode & 0170000)) return 'T';
    if (mode != e->mode) return 'M';
    if (ag_index_same_stat(ix, e, st)) return 0;
    ag_hash_file(g, ig, ix, e->path, st, mode, 0, &id);
    if (!ag_oid_eq(&id, &e->id)) return 'M';
    if (e->mtime != (uint32_t)st->mtime || e->mtime_ns != st->mtime_ns || e->size != (uint32_t)st->size) ix->changed = 1;
    ag_index_stat(e, st);
    return 0;
}

/* ------------------------------------------------------------------ differences */

static ag_change *change(agit *g, ag_changes *c, int status, const char *path) {
    ag_change *x;
    AG_ROOM(g, c->a, c->n, c->cap, ag_change);
    x = &c->a[c->n++];
    memset(x, 0, sizeof *x);
    x->status = status, x->path = ag_strdup(g, path);
    return x;
}

typedef struct walk {
    ag_specs *s;
    ag_changes *out;
    ag_buf path;
    int found; /* only whether there is a difference */
} walk;

static void one_side(agit *g, walk *w, const ag_tree *t, int is_new, int depth);

static void report(agit *g, walk *w, const ag_tree *a, const ag_tree *b) { /* files of one name; one may be NULL */
    ag_change *x;
    if (!ag_spec_match(g, w->s, w->path.p, 0)) return;
    w->found = 1;
    if (!w->out) return;
    x = change(g, w->out, !a ? 'A' : !b ? 'D' : (a->mode & 0170000) != (b->mode & 0170000) ? 'T' : 'M', w->path.p);
    if (a) x->old_mode = a->mode, x->old_id = a->id;
    if (b) x->mode = b->mode, x->id = b->id;
}

static void trees(agit *g, walk *w, const agit_oid *a, const agit_oid *b, int depth) {
    ag_obj oa = {0}, ob = {0};
    ag_tree ta, tb;
    const size_t n = w->path.n;
    int more_a, more_b;
    if (depth > AGIT_MAX_TREE_DEPTH) ag_fail(g, AGIT_ERR_LIMIT, "trees are more than %u deep in each other", (unsigned)AGIT_MAX_TREE_DEPTH);
    ag_tick(g);
    if (a) ag_get_obj(g, a, AGIT_TREE, &oa);
    if (b) ag_get_obj(g, b, AGIT_TREE, &ob);
    if (!oa.p) oa.p = (uint8_t *)ag_strdup(g, "");
    if (!ob.p) ob.p = (uint8_t *)ag_strdup(g, "");
    ag_tree_init(&ta, &oa), ag_tree_init(&tb, &ob);
    more_a = ag_tree_next(g, &ta), more_b = ag_tree_next(g, &tb);
    while ((more_a || more_b) && !(w->found && !w->out)) {
        const int c = !more_a ? 1 : !more_b ? -1 : ag_name_cmp(ta.name, ta.len, AG_IS_DIR(ta.mode), tb.name, tb.len, AG_IS_DIR(tb.mode));
        const ag_tree *t = c <= 0 ? &ta : &tb;
        w->path.n = n;
        ag_put(g, &w->path, t->name, t->len);
        ag_cstr(g, &w->path);
        if (c) one_side(g, w, t, c > 0, depth);
        else if (!AG_SAME(&ta, &tb)) {
            if (AG_IS_DIR(ta.mode)) {
                if (ag_spec_below(g, w->s, w->path.p)) {
                    ag_putc(g, &w->path, '/');
                    trees(g, w, &ta.id, &tb.id, depth + 1);
                }
            } else report(g, w, &ta, &tb);
        }
        if (c <= 0) more_a = ag_tree_next(g, &ta);
        if (c >= 0) more_b = ag_tree_next(g, &tb);
    }
    w->path.n = n;
    ag_free(oa.p), ag_free(ob.p);
}

static void one_side(agit *g, walk *w, const ag_tree *t, int is_new, int depth) {
    if (AG_IS_DIR(t->mode)) {
        if (!ag_spec_below(g, w->s, w->path.p)) return;
        ag_putc(g, &w->path, '/');
        trees(g, w, is_new ? 0 : &t->id, is_new ? &t->id : 0, depth + 1);
    } else report(g, w, is_new ? 0 : t, is_new ? t : 0);
}

void ag_diff_trees(agit *g, const agit_oid *a, const agit_oid *b, ag_specs *s, ag_changes *out) {
    walk w;
    memset(&w, 0, sizeof w);
    w.s = s, w.out = out;
    if (a && b && ag_oid_eq(a, b)) return;
    trees(g, &w, a, b, 1);
    ag_free(w.path.p);
}

int ag_trees_differ(agit *g, const agit_oid *a, const agit_oid *b, ag_specs *s) {
    walk w;
    memset(&w, 0, sizeof w);
    w.s = s;
    if (a && b && ag_oid_eq(a, b)) return 0;
    trees(g, &w, a, b, 1);
    ag_free(w.path.p);
    return w.found;
}

/* entry by entry: a from the tree, b from the index; either may be NULL */
typedef void (*both_fn)(agit *g, void *ctx, const ag_ent *a, ag_ent *b);
static void merge(agit *g, const ag_index *t, ag_index *ix, both_fn fn, void *ctx) {
    size_t i = 0, j = 0;
    while (i < t->n || j < ix->n) {
        const int c = i == t->n ? 1 : j == ix->n ? -1 : strcmp(t->a[i].path, ix->a[j].path);
        fn(g, ctx, c <= 0 ? &t->a[i] : 0, c >= 0 ? &ix->a[j] : 0);
        if (c >= 0) {
            const char *path = ix->a[j].path;
            const int stage = AG_STAGE(&ix->a[j]);
            for (j++; stage && j < ix->n && !strcmp(ix->a[j].path, path); j++) {} /* the stages of one path count once */
        }
        i += c <= 0;
    }
}

typedef struct against {
    ag_specs *s;
    ag_changes *out;
    ag_index *ix;
    ag_ignore *ig;
    int work;
} against;

static void compare(agit *g, void *ctx, const ag_ent *a, ag_ent *b) {
    against *w = (against *)ctx;
    ag_change *x;
    ag_stat st;
    int what = 0;
    if (!ag_spec_match(g, w->s, b ? b->path : a->path, 0)) return;
    if (b && AG_STAGE(b)) {
        change(g, w->out, 'U', b->path);
        return;
    }
    if (b && b->ext & AG_ITA && !w->work) b = 0;
    if (b && w->work) {
        what = ag_changed(g, w->ig, w->ix, b, &st);
        if (what == 'D') b = 0;
        if (b && b->ext & AG_ITA) what = 'M';
        if (b && a && what && a->mode == ag_file_mode(g, b, &st)) { /* it may be what the tree has */
            ag_ent e = *a;
            e.mtime = e.mtime_ns = e.size = 0;
            if (!ag_changed(g, w->ig, w->ix, &e, &st)) return;
        }
    }
    if ((!a && !b) || (a && b && !what && AG_SAME(a, b))) return;
    x = change(g, w->out, !a ? 'A' : !b ? 'D' : 'M', b ? b->path : a->path);
    if (a) x->old_mode = a->mode, x->old_id = a->id;
    if (!b) return;
    x->mode = b->mode, x->id = b->id;
    if (what) x->mode = ag_file_mode(g, b, &st), x->in_work = 1, memset(&x->id, 0, sizeof x->id);
    if (a && (a->mode & 0170000) != (x->mode & 0170000)) x->status = 'T';
}

void ag_diff_index(agit *g, const agit_oid *tree, ag_index *ix, ag_specs *s, ag_changes *out) {
    ag_index t;
    against w;
    memset(&t, 0, sizeof t), memset(&w, 0, sizeof w);
    w.s = s, w.out = out, w.ix = ix;
    ag_index_from_tree(g, &t, tree);
    merge(g, &t, ix, compare, &w);
    ag_free(t.a);
}

void ag_diff_tree_work(agit *g, const agit_oid *tree, ag_index *ix, ag_ignore *ig, ag_specs *s, ag_changes *out) {
    ag_index t;
    against w;
    memset(&t, 0, sizeof t), memset(&w, 0, sizeof w);
    w.s = s, w.out = out, w.ix = ix, w.ig = ig, w.work = 1;
    ag_index_from_tree(g, &t, tree);
    merge(g, &t, ix, compare, &w);
    ag_free(t.a);
}

void ag_diff_work(agit *g, ag_index *ix, ag_ignore *ig, ag_specs *s, ag_changes *out) {
    size_t i;
    for (i = 0; i < ix->n; i++) {
        ag_ent *e = &ix->a[i];
        ag_change *x;
        ag_stat st;
        int what;
        ag_tick(g);
        if (!ag_spec_match(g, s, e->path, 0)) continue;
        if (AG_STAGE(e)) {
            change(g, out, 'U', e->path);
            for (; i + 1 < ix->n && !strcmp(ix->a[i + 1].path, e->path); i++)
                if (AG_STAGE(e) != 2) e = &ix->a[i + 1];
            if (!out->ours || AG_STAGE(e) != 2) continue;
        }
        what = ag_changed(g, ig, ix, e, &st);
        if (e->ext & AG_ITA) what = what == 'D' ? 'D' : 'A';
        if (!what) continue;
        x = change(g, out, what, e->path);
        if (what != 'A') x->old_mode = e->mode, x->old_id = e->id;
        if (what != 'D') x->mode = ag_file_mode(g, e, &st), x->in_work = 1;
        if (AG_IS_SUB(x->mode)) ag_sub_head(g, e->path, &x->id);
    }
}

/* ------------------------------------------------------------------ files that are not tracked */

static void add_path(agit *g, ag_paths *l, char *path) {
    AG_ROOM(g, l->a, l->n, l->cap, char *);
    l->a[l->n++] = path;
}

typedef struct tour {
    ag_index *ix;
    ag_ignore *ig;
    ag_specs *s;
    int all, drop; /* drop: inside an ignored directory */
    ag_paths *out, *ignored;
} tour;

static int is_repo(agit *g, const char *path) { /* "path/.git" is there: a repository of its own */
    ag_stat st;
    return ag_lstat(g, ag_wpath(g, ag_str(g, "%s/.git", path)), &st) != AG_NONE;
}

static void visit(agit *g, tour *t, const char *dir, int tracked, int depth) {
    size_t n = 0, i;
    char *full = *dir ? ag_wpath(g, dir) : ag_strdup(g, g->work);
    ag_name *a = ag_list(g, full, &n);
    ag_tick(g);
    if (depth > AGIT_MAX_TREE_DEPTH) ag_fail(g, AGIT_ERR_LIMIT, "directories are more than %u deep in each other", (unsigned)AGIT_MAX_TREE_DEPTH);
    ag_free(full);
    for (i = 0; i < n; i++) {
        char *path = *dir ? ag_str(g, "%s/%s", dir, a[i].name) : ag_strdup(g, a[i].name);
        const int is_dir = a[i].kind == AG_DIR;
        ag_free(a[i].name);
        if (!ag_icmp(strrchr(path, '/') ? strrchr(path, '/') + 1 : path, ".git") || a[i].kind == AG_OTHER || (tracked && ag_index_near(g, t->ix, path))) {
            ag_free(path);
            continue;
        }
        if (!is_dir) {
            if (!ag_spec_match(g, t->s, path, 0)) continue;
            if (t->drop || ag_ignored(g, t->ig, path, 0)) {
                if (t->ignored) add_path(g, t->ignored, path);
            } else if (t->out) add_path(g, t->out, path);
            continue;
        }
        if (!ag_spec_below(g, t->s, path)) continue;
        if (tracked && ag_index_below(g, t->ix, path)) {
            visit(g, t, path, 1, depth + 1);
            continue;
        }
        if (t->drop || ag_ignored(g, t->ig, path, 1)) {
            if (t->ignored && t->all) {
                tour in = *t;
                in.drop = 1;
                visit(g, &in, path, 0, depth + 1);
            } else if (t->ignored && ag_spec_match(g, t->s, path, 1)) add_path(g, t->ignored, ag_str(g, "%s/", path));
            else if (t->ignored) visit(g, t, path, 0, depth + 1);
        } else if (is_repo(g, path)) {
            if (t->out && ag_spec_match(g, t->s, path, 1)) add_path(g, t->out, ag_str(g, "%s/", path));
        } else if (t->all || !ag_spec_match(g, t->s, path, 1)) {
            visit(g, t, path, 0, depth + 1);
        } else { /* one line for the directory, if there is anything in it */
            ag_paths out, ignored;
            tour in = *t;
            size_t k;
            memset(&out, 0, sizeof out), memset(&ignored, 0, sizeof ignored);
            in.out = &out, in.ignored = &ignored;
            visit(g, &in, path, 0, depth + 1);
            if (out.n && t->out) add_path(g, t->out, ag_str(g, "%s/", path));
            if (!out.n && ignored.n && t->ignored) add_path(g, t->ignored, ag_str(g, "%s/", path));
            for (k = 0; out.n && t->ignored && k < ignored.n; k++) add_path(g, t->ignored, ignored.a[k]);
        }
    }
    ag_free(a);
}

static int cmp_text(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

void ag_untracked(agit *g, ag_index *ix, ag_ignore *ig, ag_specs *s, int all, ag_paths *out, ag_paths *ignored) {
    tour t;
    memset(&t, 0, sizeof t);
    t.ix = ix, t.ig = ig, t.s = s, t.all = all, t.out = out, t.ignored = ignored;
    visit(g, &t, "", 1, 1);
    if (out && out->n) qsort(out->a, out->n, sizeof *out->a, cmp_text);
    if (ignored && ignored->n) qsort(ignored->a, ignored->n, sizeof *ignored->a, cmp_text);
}

/* ------------------------------------------------------------------ writing files */

void ag_remove_file(agit *g, ag_index *ix, const char *path) {
    char *p, *s;
    ag_stat st;
    if (ag_wstat(g, ix, path, &st) == AG_NONE) return; /* gone, or behind a link: not ours */
    ix->real = 0;
    if (st.kind == AG_DIR) ag_rmdir(g, ag_wpath(g, path)); /* a submodule */
    else ag_unlink(g, ag_wpath(g, path));
    p = ag_strdup(g, path);
    while ((s = strrchr(p, '/')) != 0) {
        *s = 0;
        if (!ag_rmdir(g, ag_wpath(g, p))) break;
    }
}

/* directories for path: made, and what is in their way (a file, a link) removed */
static void make_room(agit *g, ag_index *ix, const char *path) {
    int kind;
    char *where;
    while (!reachable(g, ix, path, &kind, &where)) {
        char *full = ag_wpath(g, where);
        if (kind != AG_NONE) ag_unlink(g, full);
        ag_mkdir(g, full);
    }
}

void ag_write_file(agit *g, ag_index *ix, ag_ignore *ig, ag_ent *e) {
    char *full, *data, *changed;
    size_t n;
    ag_obj o;
    ag_stat st;
    ag_file *f;
    if (!ag_path_ok(g, e->path, 1)) ag_fail(g, AGIT_ERR_SECURITY, "%s is not written: a forbidden name", ag_quoted(g, e->path));
    full = ag_wpath(g, e->path);
    if (AG_IS_SUB(e->mode)) {
        make_room(g, ix, e->path);
        if (ag_lstat(g, full, &st) != AG_DIR) {
            if (st.kind != AG_NONE) ag_unlink(g, full);
            ag_mkdir(g, full);
        }
        return;
    }
    ag_get_obj(g, &e->id, AGIT_BLOB, &o);
    data = (char *)o.p, n = o.n;
    if (AG_IS_REG(e->mode) && (changed = ag_to_work(g, ig, ix, e->path, data, &n, 1)) != 0) ag_free(data), data = changed;
    make_room(g, ix, e->path);
    ag_lstat(g, full, &st);
    if (st.kind == AG_DIR) ag_rmtree(g, full), ix->real = 0;
    else if (st.kind != AG_NONE) ag_unlink(g, full);
    if (AG_IS_LNK(e->mode)) {
        if (strlen(data) != n || !n) ag_fail(g, AGIT_ERR_SECURITY, "the link %s has no usable target", ag_quoted(g, e->path));
        ix->real = 0;
    }
    if (!AG_IS_LNK(e->mode) || !g->symlinks || !ag_symlink(g, data, full)) {
        f = ag_open(g, full, AG_CREATE, e->mode == 0100755);
        if (!f) ag_fail(g, AGIT_ERR_CONFLICT, "%s has appeared in the meantime", ag_quoted(g, e->path));
        ag_write(g, f, data, n);
        ag_close(f);
    }
    ag_free(data);
    ag_lstat(g, full, &st);
    ag_index_stat(e, &st);
    ag_free(full);
}

/* ------------------------------------------------------------------ from tree to tree */

typedef struct plan {
    ag_index *ix, next;
    ag_ignore *ig;
    const ag_index *from;
    int force;
    ag_buf lost, over; /* paths whose changes would be lost; files that are not tracked */
    size_t n_lost;
    ag_paths gone;
} plan;

/* something in this directory that is not in the index? */
static int has_untracked(agit *g, plan *p, const char *dir) {
    size_t n = 0, i;
    ag_name *a = ag_list(g, ag_wpath(g, dir), &n);
    for (i = 0; i < n; i++) {
        const char *path = ag_str(g, "%s/%s", dir, a[i].name);
        if (a[i].kind == AG_DIR ? has_untracked(g, p, path) : !ag_index_near(g, p->ix, path) && !ag_ignored(g, p->ig, path, 0)) return 1;
    }
    return 0;
}

static void lose(agit *g, plan *p, ag_buf *list, const char *path) {
    if (p->n_lost++ < 100) ag_fmt(g, list, "\n\t%s", ag_quoted(g, path));
}

/* a file will be made at path where none was tracked: what is there now? */
static void check_new(agit *g, plan *p, const ag_ent *t) {
    ag_stat st;
    int kind;
    char *where = 0;
    agit_oid id;
    if (!reachable(g, p->ix, t->path, &kind, &where)) {
        if (kind != AG_NONE && !ag_index_near(g, p->ix, where) && !ag_ignored(g, p->ig, where, 0)) lose(g, p, &p->over, where);
        return;
    }
    ag_lstat(g, ag_wpath(g, t->path), &st);
    if (st.kind == AG_NONE || ag_index_near(g, p->ix, t->path)) return;
    if (st.kind == AG_DIR) {
        if (!AG_IS_SUB(t->mode) && has_untracked(g, p, t->path)) lose(g, p, &p->over, t->path);
        return;
    }
    if (ag_ignored(g, p->ig, t->path, 0)) return;
    if ((st.kind == AG_FILE || st.kind == AG_LINK) && ag_file_mode(g, t, &st) == t->mode) {
        ag_hash_file(g, p->ig, p->ix, t->path, &st, t->mode, 0, &id);
        if (ag_oid_eq(&id, &t->id)) return;
    }
    lose(g, p, &p->over, t->path);
}

static ag_ent *keep(agit *g, plan *p, const ag_ent *e) {
    ag_ent *x;
    AG_ROOM(g, p->next.a, p->next.n, p->next.cap, ag_ent);
    x = &p->next.a[p->next.n++];
    *x = *e;
    return x;
}

#define TO_WRITE 0x1000 /* in ext while the plan is made */

static void decide(agit *g, void *ctx, const ag_ent *t, ag_ent *cur) {
    plan *p = (plan *)ctx;
    const char *path = t ? t->path : cur->path;
    const ag_ent *f = p->from ? ag_index_get(p->from, path) : 0;
    ag_stat st;
    ag_tick(g);
    if (cur && AG_STAGE(cur)) {
        if (!p->force) ag_fail(g, AGIT_ERR_CONFLICT, "%s has conflicts that must be settled first", ag_quoted(g, path));
        if (!t) {
            add_path(g, &p->gone, cur->path);
            return;
        }
        cur = 0;
    }
    if (t && !ag_path_ok(g, path, 1)) ag_fail(g, AGIT_ERR_SECURITY, "%s is not written: a forbidden name", ag_quoted(g, path));
    if (t && cur && AG_SAME(t, cur)) {
        ag_ent *x = keep(g, p, cur);
        if (p->force && ag_changed(g, p->ig, p->ix, x, &st)) x->ext |= TO_WRITE;
        x->ext &= (uint16_t)~AG_ITA;
        return;
    }
    if (!p->force) {
        if (cur) {
            if (f && t && AG_SAME(f, t)) { /* staged here, the same on both sides */
                keep(g, p, cur);
                return;
            }
            if (!f && !t) { /* added here, neither side has it */
                keep(g, p, cur);
                return;
            }
            if (!f || !AG_SAME(f, cur) || cur->ext & AG_ITA) {
                lose(g, p, &p->lost, path);
                return;
            }
            if (ag_changed(g, p->ig, p->ix, cur, &st) && st.kind != AG_NONE) {
                lose(g, p, &p->lost, path);
                return;
            }
        } else if (f) { /* removed here */
            if (t && !AG_SAME(f, t)) lose(g, p, &p->lost, path);
            return;
        } else check_new(g, p, t);
    }
    if (t) keep(g, p, t)->ext = TO_WRITE | (cur ? cur->ext & AG_SKIP : 0);
    else add_path(g, &p->gone, cur->path);
}

void ag_checkout(agit *g, ag_index *ix, const agit_oid *from, const agit_oid *to, int force) {
    plan p;
    ag_index t, f;
    size_t i;
    int links;
    memset(&p, 0, sizeof p), memset(&t, 0, sizeof t), memset(&f, 0, sizeof f);
    p.ix = ix, p.force = force, p.ig = ag_ignore_new(g);
    ag_index_from_tree(g, &t, to);
    if (from && !force) ag_index_from_tree(g, &f, from), p.from = &f;
    merge(g, &t, ix, decide, &p);
    if (p.n_lost)
        ag_fail(g, AGIT_ERR_CONFLICT, "%s%s%s%s%s", p.lost.n ? "local changes to these files would be overwritten:" : "", p.lost.n ? ag_cstr(g, &p.lost) : "",
                p.lost.n && p.over.n ? "\n" : "", p.over.n ? "these files are not tracked and would be overwritten:" : "", p.over.n ? ag_cstr(g, &p.over) : "");
    for (i = 0; i < p.gone.n; i++) ag_remove_file(g, ix, p.gone.a[i]);
    ag_free(ix->a);
    ix->a = p.next.a, ix->n = p.next.n, ix->cap = p.next.cap, ix->changed = 1, ix->n_fold = SIZE_MAX, ix->real = 0;
    for (links = 0; links < 2; links++) /* links last, so that nothing is written through them */
        for (i = 0; i < ix->n; i++) {
            ag_ent *e = &ix->a[i];
            if (!(e->ext & TO_WRITE) || AG_IS_LNK(e->mode) != links) continue;
            ag_tick(g);
            e->ext &= (uint16_t)~TO_WRITE;
            if (!(e->ext & AG_SKIP)) ag_write_file(g, ix, p.ig, e);
        }
    ag_free(t.a), ag_free(f.a);
}
