/*
 * agit_ref.c - refs: files below refs/, packed-refs, symbolic ones, and their logs. Every change is
 * written to "<ref>.lock" and renamed, so that a ref is either the old one or the new one.
 */
#include "agit_internal.h"

#include <stdlib.h>

struct ag_packed {
    char *text; /* the names point into it */
    ag_ref_ent *a;
    size_t n, cap;
    ag_stat st;
};

/* ------------------------------------------------------------------ names */

int ag_ref_ok(const char *s, int one_level) {
    size_t parts = 0;
    if (!strcmp(s, "@") || !*s) return 0;
    for (;;) {
        const size_t n = strcspn(s, "/");
        size_t i;
        if (!n || s[0] == '.' || s[n - 1] == '.' || (n >= 5 && !memcmp(s + n - 5, ".lock", 5))) {
            if (!n || s[0] == '.' || s[n - 1] != '.') return 0;
            if (!s[n]) return 0; /* a dot at the very end; one before a slash is allowed */
        }
        for (i = 0; i < n; i++) {
            const uint8_t c = (uint8_t)s[i];
            if (c <= 32 || c == 127 || strchr("~^:?*[\\", c) || (c == '.' && s[i + 1] == '.') || (c == '@' && s[i + 1] == '{')) return 0;
        }
        parts++;
        if (!s[n]) return parts > 1 || one_level;
        s += n + 1;
    }
}

int ag_ref_place(const char *s) {
    if (!ag_ref_ok(s, 1)) return 0;
    return ag_starts(s, "refs/") || !strcmp(s, "HEAD") || (ag_ends(s, "_HEAD") && strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_") == strlen(s));
}

int agit_check_ref(const char *name, int one_level) { return name && ag_ref_ok(name, one_level) ? AGIT_OK : AGIT_ERR_ARG; }

const char *ag_short_ref(const char *full) {
    if (ag_starts(full, "refs/heads/")) return full + 11;
    if (ag_starts(full, "refs/tags/")) return full + 10;
    if (ag_starts(full, "refs/remotes/")) return full + 13;
    return full;
}

/* HEAD and its like belong to one working tree, with the .git directory dir, the others to all */
static const char *home_of(const agit *g, const char *dir, const char *name) {
    return ag_starts(name, "refs/") && !ag_starts(name, "refs/bisect/") && !ag_starts(name, "refs/worktree/") && !ag_starts(name, "refs/rewritten/") ? g->common
                                                                                                                                                     : dir;
}

static int linked(agit *g, char *file, size_t n) { /* is a part of it that ends behind the first n bytes a symbolic link? */
    ag_stat st;
    char c = '/';
    int kind = AG_DIR;
    while (kind == AG_DIR && c) {
        n += 1 + strcspn(file + n + 1, "/"), c = file[n], file[n] = 0;
        kind = ag_lstat(g, file, &st), file[n] = c;
    }
    return kind == AG_LINK;
}

static char *log_of(agit *g, const char *name) { /* what is behind a link is no log of this repository: neither read nor changed */
    const char *home = home_of(g, g->dir, name);
    char *file = ag_str(g, "%s/logs/%s", home, name);
    if (linked(g, file, strlen(home))) ag_fail(g, AGIT_ERR_SECURITY, "the log '%s' is behind a symbolic link", file);
    return file;
}

/* a link can lead anywhere: what is behind it is no ref. refs/ itself can be one, when repositories share it */
static int astray(agit *g, const char *dir, const char *name) {
    const char *home = home_of(g, dir, name);
    char *file = ag_str(g, "%s/%s", home, name);
    const int is = *home && linked(g, file, strlen(home) + (ag_starts(name, "refs/") && !strcmp(home, g->common) ? 5 : 0));
    ag_free(file);
    return is;
}

static char *file_of(agit *g, const char *name) { /* to be written: nothing is made before this is known */
    if (astray(g, g->dir, name)) ag_fail(g, AGIT_ERR_CORRUPT, "the ref '%s' is damaged", name);
    return ag_str(g, "%s/%s", home_of(g, g->dir, name), name);
}

/* ------------------------------------------------------------------ packed-refs */

static void unload(agit *g) {
    if (!g->packed) return;
    ag_free(g->packed->a), ag_free(g->packed->text), ag_free(g->packed);
    g->packed = 0;
}
void ag_refs_free(agit *g) { unload(g); }

static int cmp_packed(const void *a, const void *b) { /* the name comes first in the struct */
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static struct ag_packed *packed(agit *g) {
    char *file = ag_str(g, "%s/packed-refs", g->common), *s, *text;
    struct ag_packed *p = g->packed;
    ag_stat st;
    size_t n = 0;
    int sorted = 1;
    ag_lstat(g, file, &st);
    if (p && p->st.kind == st.kind && p->st.size == st.size && p->st.mtime == st.mtime && p->st.mtime_ns == st.mtime_ns && p->st.ino == st.ino) {
        ag_free(file);
        return p;
    }
    unload(g);
    p = AG_NEW(g, struct ag_packed);
    p->st = st;
    text = ag_slurp(g, file, (size_t)AGIT_MAX_REFS * 512, &n);
    p->text = text;
    for (s = text; s && *s;) {
        char *e = s + strcspn(s, "\n"), *next = *e ? e + 1 : e;
        if (e > s && e[-1] == '\r') e[-1] = 0;
        *e = 0;
        if (*s == '^') {
            if (!p->n || p->a[p->n - 1].has_peeled || agit_oid_parse(s + 1, &p->a[p->n - 1].peeled)) goto wrong;
            p->a[p->n - 1].has_peeled = 1;
        } else if (*s && *s != '#') {
            if (p->n >= AGIT_MAX_REFS) ag_fail(g, AGIT_ERR_LIMIT, "more than %u refs", (unsigned)AGIT_MAX_REFS);
            AG_ROOM(g, p->a, p->n, p->cap, ag_ref_ent);
            memset(&p->a[p->n], 0, sizeof *p->a);
            if (!ag_oid_hex(s, &p->a[p->n].id) || s[40] != ' ' || !ag_starts(s + 41, "refs/") || !ag_ref_ok(s + 41, 0)) goto wrong;
            p->a[p->n].name = s + 41;
            if (p->n && strcmp(p->a[p->n - 1].name, s + 41) >= 0) sorted = 0;
            p->n++;
        }
        s = next;
    }
    if (!sorted) qsort(p->a, p->n, sizeof *p->a, cmp_packed);
    ag_free(file);
    ag_keep(g, p->text), ag_keep(g, p->a), ag_keep(g, p);
    return g->packed = p;
wrong:
    ag_fail(g, AGIT_ERR_CORRUPT, "'%s' is damaged", file);
}

static size_t packed_at(const struct ag_packed *p, const char *name) { /* the first that is not below name */
    size_t lo = 0, hi = p->n;
    while (lo < hi) {
        const size_t m = lo + (hi - lo) / 2;
        if (strcmp(p->a[m].name, name) < 0) lo = m + 1;
        else hi = m;
    }
    return lo;
}

/* ------------------------------------------------------------------ reading */

/* the file of a ref: 0 none, 1 an object, 2 symbolic, -1 neither; dir: of the working tree */
static int loose(agit *g, const char *dir, const char *name, agit_oid *id, char **target) {
    char *file = ag_str(g, "%s/%s", home_of(g, dir, name), name), *s = astray(g, dir, name) ? ag_strdup(g, "") : ag_slurp(g, file, (size_t)1 << 26, 0);
    int kind = -1;
    ag_free(file);
    if (!s) return 0;
    if (ag_starts(s, "ref:")) {
        char *t = s + 4, *e;
        while (*t == ' ' || *t == '\t') t++;
        e = t + strlen(t);
        while (e > t && ag_space((uint8_t)e[-1])) e--;
        *target = ag_strndup(g, t, (size_t)(e - t));
        kind = 2;
    } else if (strlen(s) >= 40 && ag_oid_hex(s, id) && (!s[40] || ag_space((uint8_t)s[40]))) kind = 1;
    ag_free(s);
    return kind;
}

char *ag_symref(agit *g, const char *name) {
    agit_oid id;
    char *t = 0;
    return ag_ref_place(name) && loose(g, g->dir, name, &id, &t) == 2 ? t : 0;
}

static int resolve(agit *g, const char *dir, const char *name, agit_oid *id, char **last) { /* ag_ref_in(), but what is wrong is returned */
    char *t = ag_strdup(g, name);
    int depth;
    for (depth = 0; depth <= AGIT_MAX_SYMREF_DEPTH; depth++) {
        int kind;
        *last = t;
        if (!ag_ref_place(t)) return depth ? AGIT_ERR_SECURITY : 0;
        kind = loose(g, dir, t, id, &t);
        if (kind < 0) return AGIT_ERR_CORRUPT;
        if (kind == 2) continue;
        if (!kind) {
            const struct ag_packed *p = packed(g);
            const size_t i = packed_at(p, t);
            if (i == p->n || strcmp(p->a[i].name, t)) return 0;
            *id = p->a[i].id;
        }
        return 1;
    }
    return AGIT_ERR_LIMIT;
}

int ag_ref(agit *g, const char *name, agit_oid *id, char **last) { return ag_ref_in(g, g->dir, name, id, last); }

int ag_ref_in(agit *g, const char *dir, const char *name, agit_oid *id, char **last) {
    char *at;
    const int code = resolve(g, dir, name, id, &at), first = !strcmp(at, name);
    if (last) *last = at;
    if (code >= 0) return code;
    if (strcmp(dir, g->dir)) name = ag_str(g, "%s/%s", home_of(g, dir, name), name);
    if (code == AGIT_ERR_SECURITY) ag_fail(g, code, "the symbolic ref '%s' leads to '%s', no name of a ref", name, ag_safe(g, at, strlen(at)));
    if (code == AGIT_ERR_CORRUPT) ag_fail(g, code, "the ref '%s' is damaged", first ? name : strcmp(dir, g->dir) ? ag_str(g, "%s/%s", home_of(g, dir, at), at) : at);
    ag_fail(g, code, "the symbolic ref '%s' leads nowhere: more than %u steps", name, (unsigned)AGIT_MAX_SYMREF_DEPTH);
}

typedef struct listing {
    ag_ref_ent *a;
    size_t n, cap;
    const char *prefix, *dir;
    int raw;
} listing;

static void enter(agit *g, listing *l, char *full) { /* one file, or a link, which is not followed: with a slash at the end it is no name of a ref */
    char *t = l->raw ? full : 0, *last;
    ag_ref_ent *e;
    agit_oid id = {{0}};
    int skip = 0;
    if (!l->raw) {
        int kind = ag_ref_ok(full, 1) ? loose(g, l->dir, full, &id, &t) : -1;
        if (!kind) return;
        if (kind == 2 && *l->dir) kind = resolve(g, l->dir, full, &id, &last); /* else that depends on the working tree */
        if (kind < 0) g->bad_refs = 1, ag_note(g, "warning: the ref '%s' is damaged and ignored", ag_safe(g, full, strlen(full)));
        skip = kind <= 0; /* 0: origin/HEAD when that branch has gone */
    }
    if (l->n >= AGIT_MAX_REFS) ag_fail(g, AGIT_ERR_LIMIT, "more than %u refs", (unsigned)AGIT_MAX_REFS);
    AG_ROOM(g, l->a, l->n, l->cap, ag_ref_ent);
    e = &l->a[l->n++];
    memset(e, 0, sizeof *e);
    e->name = full, e->id = id, e->sym = t, e->skip = skip; /* until it is known what packed-refs has of that name */
}

static void walk(agit *g, listing *l, const char *root, const char *name, int depth) {
    size_t n = 0, i;
    char *dir = ag_str(g, "%s/%s", root, name);
    ag_name *a = ag_list(g, dir, &n);
    ag_tick(g);
    if (depth > 64) ag_fail(g, AGIT_ERR_LIMIT, "'%s' is too deep", dir);
    for (i = 0; i < n; i++) {
        char *full = ag_str(g, a[i].kind == AG_LINK ? "%s/%s/" : "%s/%s", name, a[i].name);
        const size_t k = strlen(full), p = strlen(l->prefix);
        if (strncmp(full, l->prefix, AG_MIN(k, p)) || ag_ends(a[i].name, ".lock") || (*a[i].name == '.' && !l->raw)) continue;
        if (a[i].kind == AG_DIR) walk(g, l, root, full, depth + 1);
        else if (k >= p && !strcmp(home_of(g, l->dir, full), root)) enter(g, l, full);
    }
    ag_free(a), ag_free(dir);
}

static int cmp_ent(const void *a, const void *b) { return strcmp(((const ag_ref_ent *)a)->name, ((const ag_ref_ent *)b)->name); }

ag_ref_ent *ag_refs(agit *g, const char *prefix, size_t *count) { return ag_refs_raw(g, 0, prefix, 0, count); }

ag_ref_ent *ag_refs_raw(agit *g, const char *dir, const char *prefix, int raw, size_t *count) {
    static const char own[] = "refs/bisect/\0refs/rewritten/\0refs/worktree/\0";
    listing l;
    size_t i, files, at = 0, k = 0;
    const struct ag_packed *p;
    memset(&l, 0, sizeof l);
    l.prefix = prefix, l.dir = dir ? dir : g->dir, l.raw = raw & 1;
    g->bad_refs = 0;
    AG_ROOM(g, l.a, l.n, l.cap, ag_ref_ent);
    if (dir && *dir) {
        if (strcmp(dir, g->common) && linked(g, ag_str(g, "%s/refs", dir), strlen(g->common))) ag_fail(g, AGIT_ERR_SECURITY, "'%s/refs' is behind a symbolic link", dir);
        AG_EACH(l.prefix, own) walk(g, &l, dir, "refs", 0);
    } else walk(g, &l, g->common, "refs", 0);
    if (!dir && strcmp(g->common, g->dir)) {
        if (!linked(g, ag_str(g, "%s/refs", g->dir), strlen(ag_starts(g->dir, g->common) ? g->common : g->dir))) walk(g, &l, g->dir, "refs", 0);
        else if (ag_starts("refs/", prefix)) enter(g, &l, ag_strdup(g, "refs/"));
    }
    files = l.n;
    if (files) qsort(l.a, files, sizeof *l.a, cmp_ent);
    p = raw & 2 ? 0 : packed(g);
    for (i = p ? packed_at(p, prefix) : 0; p && i < p->n && ag_starts(p->a[i].name, prefix); i++) {
        int c = 1;
        while (at < files && (c = cmp_ent(&l.a[at], &p->a[i])) < 0) at++;
        if (at < files && !c) continue; /* the file counts */
        if (g->bad_refs && astray(g, l.dir, p->a[i].name)) continue;
        AG_ROOM(g, l.a, l.n, l.cap, ag_ref_ent);
        l.a[l.n] = p->a[i];
        l.a[l.n++].name = ag_strdup(g, p->a[i].name);
    }
    for (i = 0; i < l.n; i++)
        if (!l.a[i].skip) l.a[k++] = l.a[i];
    if (k && l.n > files) qsort(l.a, k, sizeof *l.a, cmp_ent);
    *count = k;
    return l.a;
}

/* ------------------------------------------------------------------ logs */

void ag_reflog(agit *g, const char *name, const agit_oid *old, const agit_oid *id, const char *msg) {
    char *file = log_of(g, name), *ident;
    const char *all = ag_get(g, "core.logallrefupdates");
    ag_buf b = {0};
    ag_stat st;
    ag_file *f;
    const int exists = ag_lstat(g, file, &st) == AG_FILE, always = all && !ag_icmp(all, "always");
    if (!exists && !always &&
        (!(all ? ag_get_bool(g, "core.logallrefupdates", 1) : g->work != 0) ||
         (strcmp(name, "HEAD") && !ag_starts(name, "refs/heads/") && !ag_starts(name, "refs/remotes/") && !ag_starts(name, "refs/notes/"))))
        return;
    ident = ag_ident(g, 0, 0, 0);
    ag_fmt(g, &b, "%H %H %s", old, id, ident);
    if (msg && *msg) {
        ag_putc(g, &b, '\t');
        for (; *msg; msg++) {
            if (!ag_space((uint8_t)*msg)) ag_putc(g, &b, *msg);
            else if (b.p[b.n - 1] != ' ') ag_putc(g, &b, ' ');
        }
        while (b.p[b.n - 1] == ' ') b.n--;
    }
    ag_putc(g, &b, '\n');
    if (!exists) {
        ag_mkparents(g, file);
        if (st.kind == AG_DIR) ag_rmtree(g, file); /* of a branch "a/b" that has gone, now there is "a" */
    }
    f = ag_open(g, file, AG_APPEND, 0);
    if (!f) ag_fail(g, AGIT_ERR_IO, "cannot write '%s'", file);
    ag_write(g, f, b.p, b.n);
    ag_close(f);
    ag_free(b.p), ag_free(ident), ag_free(file);
}

int ag_reflog_at(agit *g, const char *name, size_t nth, agit_oid *old, agit_oid *id, char **msg) {
    char *file = ag_ref_ok(name, 1) ? log_of(g, name) : 0, *s, *e;
    size_t n = 0;
    int ok = 0;
    s = file ? ag_slurp(g, file, (size_t)1 << 28, &n) : 0;
    ag_free(file);
    if (!s) return 0;
    for (e = s + n; e > s;) {
        char *b;
        if (e[-1] == '\n') *--e = 0;
        for (b = e; b > s && b[-1] != '\n'; b--) {}
        if (e - b > 82 && ag_oid_hex(b, old) && b[40] == ' ' && ag_oid_hex(b + 41, id) && nth-- == 0) {
            char *t = strchr(b, '\t');
            if (msg) *msg = ag_strdup(g, t ? t + 1 : "");
            ok = 1;
            break;
        }
        e = b;
    }
    ag_free(s);
    return ok;
}

static void prune_dirs(agit *g, const char *file, const char *stop) { /* the empty ones above it, but not refs/heads itself */
    char *p = ag_strdup(g, file), *s;
    while ((s = strrchr(p, '/')) != 0) {
        *s = 0;
        if (strlen(p) <= strlen(stop) || !ag_starts(p, stop) || !ag_rmdir(g, p)) break;
    }
    ag_free(p);
}

static char *stop_at(agit *g, const char *name, const char *file) { /* .../refs/heads of .../refs/heads/a/b */
    const char *s = strchr(name, '/');
    s = s ? strchr(s + 1, '/') : 0;
    return ag_strndup(g, file, strlen(file) - (s ? strlen(s) : 0));
}

void ag_reflog_move(agit *g, const char *from, const char *to) {
    char *a = from ? log_of(g, from) : 0, *b = log_of(g, to), *tmp = ag_str(g, "%s/logs/refs/.tmp-renamed-log", g->common);
    ag_stat st;
    if (ag_lstat(g, a ? a : tmp, &st) == AG_FILE) {
        if (a) { /* a to a/b goes over another name */
            ag_rename(g, a, tmp);
            prune_dirs(g, a, stop_at(g, from, a));
        }
        ag_mkparents(g, b);
        if (ag_lstat(g, b, &st) == AG_DIR) ag_rmtree(g, b);
        ag_rename(g, tmp, b);
    }
    ag_free(tmp), ag_free(b), ag_free(a);
}

/* ------------------------------------------------------------------ writing */

typedef struct update {
    const char *name, *target, *msg;
    const agit_oid *id, *old;
    int detach, found;
} update;

static void check_name(agit *g, const char *name) {
    if (!ag_ref_place(name)) ag_fail(g, AGIT_ERR_ARG, "'%s' is not a valid name of a ref", name);
}

/* "a" and "a/b" cannot both be refs */
static void check_room(agit *g, const char *name) {
    char *p = ag_strdup(g, name), *s;
    size_t n = 0;
    agit_oid id;
    char *t;
    const ag_ref_ent *e;
    if (!ag_starts(name, "refs/")) return;
    while ((s = strrchr(p, '/')) != 0) {
        *s = 0;
        if (!strchr(p, '/')) break;
        if (loose(g, g->dir, p, &id, &t) || ag_ref(g, p, &id, 0)) ag_fail(g, AGIT_ERR_CONFLICT, "cannot make '%s': there is a ref '%s'", name, p);
    }
    p = ag_str(g, "%s/", name);
    e = ag_refs(g, p, &n);
    if (n) ag_fail(g, AGIT_ERR_CONFLICT, "cannot make '%s': there is a ref '%s'", name, e[0].name);
}

static void remove_empty_tree(agit *g, const char *dir) {
    size_t n = 0, i;
    ag_name *a = ag_list(g, dir, &n);
    for (i = 0; i < n; i++)
        if (a[i].kind == AG_DIR) remove_empty_tree(g, ag_str(g, "%s/%s", dir, a[i].name));
    ag_rmdir(g, dir);
}

static void write_ref(agit *g, void *arg) {
    const update *u = (const update *)arg;
    static const agit_oid zero = {{0}};
    agit_oid old = zero;
    char *last = 0, *file, *head = 0;
    ag_buf b = {0};
    ag_file *f;
    ag_stat st;
    int had;
    check_name(g, u->name);
    if (u->detach || u->target) last = ag_strdup(g, u->name);
    else {
        ag_ref(g, u->name, &old, &last);
        check_name(g, last), check_room(g, last);
    }
    file = file_of(g, last);
    if (u->msg) ag_free(log_of(g, u->name)); /* HEAD has one, too: both can be written, or none is */
    ag_mkparents(g, file);
    f = ag_lock(g, file);
    had = ag_ref(g, last, &old, 0); /* again, now that nobody else changes it */
    if (!had) old = zero;
    if (u->old && !ag_oid_eq(&old, u->old)) {
        if (ag_oid_zero(u->old)) ag_fail(g, AGIT_ERR_EXISTS, "the ref '%s' exists already", last);
        ag_fail(g, AGIT_ERR_CONFLICT, "the ref '%s' has changed: it is %H, not %H", last, &old, u->old);
    }
    if (u->id) {
        uint64_t size;
        const int type = ag_header(g, u->id, &size);
        if (!type) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' cannot be %H: there is no such object", last, u->id);
        if (type != AGIT_COMMIT && (!strcmp(u->name, "HEAD") || !strcmp(last, "HEAD") || ag_starts(last, "refs/heads/"))) ag_fail(g, AGIT_ERR_ARG, "'%s' cannot be %H, a %s", last, u->id, ag_type_name(type));
        ag_fmt(g, &b, "%H\n", u->id);
    } else ag_fmt(g, &b, "ref: %s\n", u->target);
    ag_write(g, f, b.p, b.n);
    ag_sync(g, f);
    if (u->msg) {
        agit_oid now = zero;
        if (u->id) now = *u->id;
        else ag_ref(g, u->target, &now, 0);
        if (u->id || !ag_oid_zero(&now)) {
            ag_reflog(g, last, &old, &now, u->msg);
            if (strcmp(last, u->name)) ag_reflog(g, u->name, &old, &now, u->msg);
            else if (strcmp(last, "HEAD") && (head = ag_symref(g, "HEAD")) != 0 && !strcmp(head, last)) ag_reflog(g, "HEAD", &old, &now, u->msg);
        }
    }
    if (ag_lstat(g, file, &st) == AG_DIR) remove_empty_tree(g, file);
    ag_finish(g, f, 0);
}

static void run(agit *g, void (*fn)(agit *g, void *arg), update *u) {
    const int code = ag_try(g, fn, u, 1);
    if (code) ag_rethrow(g, code);
}

void ag_ref_set(agit *g, const char *name, const agit_oid *id, const agit_oid *old, const char *msg) {
    update u;
    memset(&u, 0, sizeof u);
    u.name = name, u.id = id, u.old = old, u.msg = msg;
    run(g, write_ref, &u);
}

void ag_head_detach(agit *g, const agit_oid *id, const char *msg) {
    update u;
    memset(&u, 0, sizeof u);
    u.name = "HEAD", u.id = id, u.msg = msg, u.detach = 1;
    run(g, write_ref, &u);
}

void ag_symref_set(agit *g, const char *name, const char *target, const char *msg) {
    update u;
    memset(&u, 0, sizeof u);
    if (!ag_ref_ok(target, 0) || !ag_starts(target, "refs/")) ag_fail(g, AGIT_ERR_ARG, "'%s' is not a valid name of a ref", target);
    u.name = name, u.target = target, u.msg = msg;
    run(g, write_ref, &u);
}

/* ------------------------------------------------------------------ packed-refs, written */

static void put_packed(agit *g, ag_file *f, const ag_ref_ent *a, size_t n) {
    ag_buf b = {0};
    size_t i;
    ag_puts(g, &b, "# pack-refs with: peeled fully-peeled sorted \n");
    for (i = 0; i < n; i++) {
        agit_oid peeled;
        uint64_t size;
        int has = 0;
        if (ag_header(g, &a[i].id, &size) == AGIT_TAG) { /* what the file said of it is not believed */
            ag_peel(g, &a[i].id, 0, &peeled);
            has = ag_has(g, &peeled);
        }
        ag_fmt(g, &b, "%H %s\n", &a[i].id, a[i].name);
        if (has) ag_fmt(g, &b, "^%H\n", &peeled);
    }
    ag_write(g, f, b.p, b.n);
    ag_sync(g, f);
    ag_finish(g, f, 0);
    ag_free(b.p);
    unload(g);
}

/* what packed-refs has now, with room for more */
static ag_ref_ent *unpacked(agit *g, size_t more, size_t *n) {
    const struct ag_packed *p = packed(g);
    ag_ref_ent *a = (ag_ref_ent *)ag_zalloc(g, ag_mul(g, p->n + more + 1, sizeof *a));
    size_t i;
    for (i = 0; i < p->n; i++) {
        a[i] = p->a[i];
        a[i].name = ag_strdup(g, a[i].name);
    }
    *n = p->n;
    return a;
}

static void delete_ref(agit *g, void *arg) {
    update *u = (update *)arg;
    char *file, *log, *t = 0, *lock;
    agit_oid id;
    ag_file *f;
    const struct ag_packed *p;
    ag_stat st;
    size_t i;
    int kind;
    check_name(g, u->name);
    file = file_of(g, u->name), log = log_of(g, u->name);
    ag_mkparents(g, file);
    f = ag_lock(g, file);
    kind = loose(g, g->dir, u->name, &id, &t);
    if (kind < 0) ag_fail(g, AGIT_ERR_CORRUPT, "the ref '%s' is damaged, and stays", u->name); /* whatever that file is */
    p = packed(g);
    i = packed_at(p, u->name);
    if (i < p->n && strcmp(p->a[i].name, u->name)) i = p->n;
    u->found = kind != 0 || i < p->n;
    if (!kind && u->found) id = p->a[i].id;
    if (u->old && kind != 2 && (!u->found || !ag_oid_eq(&id, u->old))) ag_fail(g, AGIT_ERR_CONFLICT, "the ref '%s' has changed", u->name);
    if (i < p->n) { /* first here, or the old value would come back */
        ag_file *pf = ag_lock(g, ag_str(g, "%s/packed-refs", g->common));
        size_t n;
        ag_ref_ent *a = unpacked(g, 0, &n);
        for (i = 0; i < n && strcmp(a[i].name, u->name); i++) {}
        if (i < n) memmove(a + i, a + i + 1, (--n - i) * sizeof *a);
        put_packed(g, pf, a, n);
    }
    if (kind) ag_unlink(g, file);
    if (ag_lstat(g, log, &st) != AG_DIR) ag_unlink(g, log); /* a directory: of the branch that this one was renamed to */
    lock = ag_strdup(g, f->path);
    ag_close(f);
    ag_unlink(g, lock);
    prune_dirs(g, log, stop_at(g, u->name, log));
    prune_dirs(g, file, stop_at(g, u->name, file));
}

int ag_ref_del(agit *g, const char *name, const agit_oid *old) {
    update u;
    memset(&u, 0, sizeof u);
    u.name = name, u.old = old;
    run(g, delete_ref, &u);
    return u.found;
}

void ag_packed_add(agit *g, const ag_ref_ent *add, size_t more) {
    ag_file *f = ag_lock(g, ag_str(g, "%s/packed-refs", g->common));
    size_t n, i, k;
    ag_ref_ent *a = unpacked(g, more, &n);
    for (i = 0; i < more; i++) check_name(g, add[i].name), a[n + i] = add[i], a[n + i].score = 1;
    n += more;
    if (n) qsort(a, n, sizeof *a, cmp_ent);
    for (i = k = 0; i < n; i++) { /* the new one of two */
        if (k && !strcmp(a[k - 1].name, a[i].name)) {
            if (a[i].score) a[k - 1] = a[i];
        } else a[k++] = a[i];
    }
    put_packed(g, f, a, k);
}

void ag_pack_refs(agit *g) { /* none is left out because its object is missing: gc looks for that first */
    ag_file *f = ag_lock(g, ag_str(g, "%s/packed-refs", g->common));
    size_t n = 0, k = 0, i;
    ag_ref_ent *a = ag_refs_raw(g, "", "refs/", 0, &n);
    for (i = 0; i < n; i++)
        if (!a[i].sym) a[k++] = a[i];
    if (!k) {
        char *t = ag_strdup(g, f->path);
        ag_close(f);
        ag_unlink(g, t);
        return;
    }
    put_packed(g, f, a, k);
    for (i = 0; i < k; i++) { /* now the files are not needed, unless they have changed since */
        char *file = ag_str(g, "%s/%s", g->common, a[i].name), *t = 0, *lock;
        agit_oid id;
        ag_stat st;
        ag_file *l;
        if (!*home_of(g, "", a[i].name) || linked(g, file, strlen(g->common))) continue; /* through a link it is a file of somebody else */
        if (ag_lstat(g, file, &st) != AG_FILE) continue;
        l = ag_lock(g, file);
        if (loose(g, g->dir, a[i].name, &id, &t) == 1 && ag_oid_eq(&id, &a[i].id)) ag_unlink(g, file);
        lock = ag_strdup(g, l->path);
        ag_close(l);
        ag_unlink(g, lock);
        prune_dirs(g, file, stop_at(g, a[i].name, file));
    }
}
