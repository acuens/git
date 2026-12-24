/*
 * agit_rev.c - from words to objects ("HEAD~3", "main@{1}", "v1^{tree}", "HEAD:src"), and walks over
 * the history: merge bases, ahead and behind, everything that some commits reach and others do not.
 */
#include "agit_internal.h"

/* ------------------------------------------------------------------ names */

int ag_dwim(agit *g, const char *name, agit_oid *id, char **full) {
    static const char rules[] = "%s\0refs/%s\0refs/tags/%s\0refs/heads/%s\0refs/remotes/%s\0refs/remotes/%s/HEAD\0";
    const char *rule;
    if (!strcmp(name, "@")) name = "HEAD";
    AG_EACH(rule, rules) {
        char *s = ag_str(g, rule, name);
        if (rule == rules && !ag_starts(s, "refs/") && strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_") != strlen(s)) continue; /* not .git/config */
        if (ag_ref_ok(s, 1) && ag_ref(g, s, id, 0)) {
            if (full) *full = s;
            return 1;
        }
        ag_free(s);
    }
    return 0;
}

char *ag_refspec_map(agit *g, const char *spec, const char *name) {
    const char *colon, *star, *to;
    size_t pre, post, n = strlen(name);
    if (*spec == '+') spec++;
    if (*spec == '^' || !(colon = strchr(spec, ':')) || !colon[1]) return 0;
    to = colon + 1;
    star = (const char *)memchr(spec, '*', (size_t)(colon - spec));
    if (!star) return n == (size_t)(colon - spec) && !memcmp(spec, name, n) ? ag_strdup(g, to) : 0;
    pre = (size_t)(star - spec), post = (size_t)(colon - star) - 1;
    if (n < pre + post || memcmp(spec, name, pre) || memcmp(star + 1, name + n - post, post) || !(star = strchr(to, '*'))) return 0;
    return ag_str(g, "%S%S%s", to, (size_t)(star - to), name + pre, n - pre - post, star + 1);
}

typedef struct mapped {
    const char *name;
    char *to;
} mapped;
static int map_one(agit *g, void *ctx, const char *key, const char *value) {
    mapped *m = (mapped *)ctx;
    (void)key;
    return value && (m->to = ag_refspec_map(g, value, m->name)) != 0;
}

char *ag_upstream(agit *g, const char *branch, char **remote, char **merge) {
    const char *r, *m;
    mapped x;
    r = ag_get(g, ag_str(g, "branch.%s.remote", branch));
    m = ag_get(g, ag_str(g, "branch.%s.merge", branch));
    if (remote) *remote = r ? ag_strdup(g, r) : 0;
    if (merge) *merge = m ? ag_strdup(g, m) : 0;
    if (!r || !m) return 0;
    if (!strcmp(r, ".")) return ag_strdup(g, m);
    x.name = m, x.to = 0;
    ag_get_each(g, ag_str(g, "remote.%s.fetch", r), AG_ANY, map_one, &x);
    return x.to;
}

/* the nth branch before this one, from "checkout: moving from A to B" in the log of HEAD */
char *ag_earlier(agit *g, uint64_t nth) {
    agit_oid a, b;
    char *msg;
    size_t i;
    for (i = 0; ag_reflog_at(g, "HEAD", i, &a, &b, &msg); i++) {
        char *to;
        if (!ag_starts(msg, "checkout: moving from ") || --nth) continue;
        to = strstr(msg + 22, " to ");
        return to ? ag_strndup(g, msg + 22, (size_t)(to - msg - 22)) : 0;
    }
    return 0;
}

static int from_index(agit *g, const char *path, int stage, agit_oid *id) {
    ag_index *ix = ag_index_read(g, 0);
    int found;
    const size_t at = ag_index_pos(ix, path, stage, &found);
    if (found) *id = ix->a[at].id;
    return found;
}

/* a path after the colon: "./x" and "../x" are below the current directory */
static char *tree_path(agit *g, const char *s) {
    char *p, *q;
    if (s[0] != '.' || (s[1] != '/' && (s[1] != '.' || s[2] != '/'))) {
        p = ag_strdup(g, s);
    } else {
        q = ag_str(g, "/%s%s", g->prefix ? g->prefix : "", s); /* ag_abs() takes the dots out; the letter keeps "/" as it is */
        p = ag_strdup(g, ag_abs(g, ag_str(g, "%s%s", AG_WIN ? "X:" : "", q)) + (AG_WIN ? 3 : 1));
    }
    while (*p && ag_ends(p, "/")) p[strlen(p) - 1] = 0;
    return p;
}

static int hex_digits(const char *s) {
    int n = 0;
    while (ag_hexval((uint8_t)s[n]) >= 0) n++;
    return n;
}

static int abbreviated(agit *g, const char *s, size_t n, agit_oid *id) {
    int k;
    if (n < 4 || n > 40 || (size_t)hex_digits(s) < n) return 0;
    k = ag_abbrev_find(g, s, n, id);
    if (!k) ag_odb_rescan(g), k = ag_abbrev_find(g, s, n, id);
    if (k > 1) ag_fail(g, AGIT_ERR_ARG, "the short name %S stands for more than one object", s, n);
    return k;
}

/* the word before "^", "~", "@{" and ":" */
static int base(agit *g, const char *w, agit_oid *id, char **full) {
    const size_t n = strlen(w);
    const char *s;
    *full = 0;
    if (n == 40 && ag_oid_hex(w, id)) return 1;
    if (ag_dwim(g, w, id, full)) return 1;
    for (s = w + n; s > w + 1 && s[-1] != '-'; s--) {} /* as "git describe" prints it: v1.0-3-g1234567 */
    if (s > w + 1 && *s == 'g' && abbreviated(g, s + 1, strlen(s + 1), id)) return 1;
    return abbreviated(g, w, n, id);
}

enum { AG_F_A = 1, AG_F_B = 2, AG_F_STALE = 4, AG_F_RESULT = 8 };

/* ":/text" and "^{/text}": the youngest commit with that in its message, from any ref or only from one commit */
static int by_text(agit *g, const char *s, size_t n, const agit_oid *from, agit_oid *id) {
    ag_queue q;
    ag_cm *c;
    size_t k = 0, i;
    char *text = ag_strndup(g, s, n);
    ag_ref_ent *a = 0;
    agit_oid x;
    if (!n || strpbrk(text, "\\^$.*+?()[]{}|!")) ag_fail(g, AGIT_ERR_UNSUPPORTED, "'%s': only plain text can be looked for", text);
    memset(&q, 0, sizeof q);
    ag_cm_reset(g);
    if (!from) a = ag_refs(g, "refs/", &k);
    for (i = 0; i <= k; i++) {
        if (i < k ? !ag_peel(g, &a[i].id, AGIT_COMMIT, &x) : from ? (x = *from, 0) : !ag_ref(g, "HEAD", &x, 0) || !ag_peel(g, &x, AGIT_COMMIT, &x)) continue;
        c = ag_cm_get(g, &x);
        if (!c->flags && ag_cm_parse(g, c)) c->flags = AG_F_A, ag_q_push(g, &q, c);
    }
    while ((c = ag_q_pop(&q)) != 0) {
        ag_obj o;
        ag_commit m;
        int found;
        ag_get_obj(g, &c->id, AGIT_COMMIT, &o);
        ag_commit_parse(g, &o, &m);
        found = strstr(m.msg, text) != 0;
        ag_free(m.parents), ag_free(o.p);
        if (found) {
            *id = c->id;
            return 1;
        }
        for (i = 0; i < c->n_parents; i++) {
            ag_cm *p = c->parents[i];
            if (!p->flags && ag_cm_parse(g, p)) p->flags = AG_F_A, ag_q_push(g, &q, p);
        }
    }
    return 0;
}

int ag_rev(agit *g, const char *spec, agit_oid *id) {
    const char *s = spec, *colon = 0, *p;
    char *w, *full = 0;
    size_t n = 0;
    int depth = 0, ok;
    if (*s == ':') {
        const int stage = s[1] >= '0' && s[1] <= '3' && s[2] == ':';
        if (s[1] == '/') return by_text(g, s + 2, strlen(s + 2), 0, id);
        return g->work && from_index(g, tree_path(g, s + (stage ? 3 : 1)), stage ? s[1] - '0' : 0, id);
    }
    for (p = s; *p; p++) {
        depth += *p == '{', depth -= *p == '}';
        if (*p == ':' && !depth) {
            colon = p;
            break;
        }
    }
    w = colon ? ag_strndup(g, s, (size_t)(colon - s)) : ag_strdup(g, s);
    s = w;
    while (s[n] && s[n] != '^' && s[n] != '~' && !(s[n] == '@' && s[n + 1] == '{')) n++;
    if (!n && s[0] != '@') return 0;
    ok = base(g, n ? ag_strndup(g, s, n) : "HEAD", id, &full);
    s += n;
    if (s[0] == '@' && s[1] == '{') {
        const char *e = strchr(s, '}');
        char *in;
        uint64_t k;
        if (!e) return 0;
        in = ag_strndup(g, s + 2, (size_t)(e - s - 2));
        s = e + 1;
        if (!strcmp(in, "u") || !strcmp(in, "upstream") || !strcmp(in, "push")) {
            char *b = n ? full : ag_symref(g, "HEAD"), *up;
            if (b && !strcmp(b, "HEAD")) b = ag_symref(g, "HEAD");
            up = b && ag_starts(b, "refs/heads/") ? ag_upstream(g, b + 11, 0, 0) : 0;
            if (!up) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s': the branch has no upstream", spec);
            ok = ag_ref(g, up, id, 0);
        } else if (in[0] == '-' && ag_number(in + 1, strlen(in + 1), 10, 100000, &k) && k && !n) {
            char *b = ag_earlier(g, k);
            ok = b && base(g, b, id, &full);
        } else {
            agit_oid old, now;
            char *msg;
            if (!n) full = ag_symref(g, "HEAD");
            if (!full) full = ag_strdup(g, "HEAD");
            if (ag_number(in, strlen(in), 10, 1u << 30, &k)) {
                if (k && ag_reflog_at(g, full, (size_t)k, &old, &now, &msg)) *id = now, ok = 1;
                else if (k) {
                    ok = ag_reflog_at(g, full, (size_t)k - 1, &old, &now, &msg) && !ag_oid_zero(&old);
                    if (!ok) ag_fail(g, AGIT_ERR_NOTFOUND, "the log of '%s' has not so many entries", ag_short_ref(full));
                    *id = old;
                }
            } else {
                ag_fail(g, AGIT_ERR_UNSUPPORTED, "'@{%s}' is not supported", in);
            }
        }
    }
    if (!ok) return 0;
    while (*s) {
        ag_obj o;
        ag_commit c;
        uint64_t k = 1;
        size_t d;
        if (s[0] == '^' && s[1] == '{') {
            const char *e = strchr(s, '}');
            int type;
            if (!e) return 0;
            if (s[2] == '/') {
                if (!ag_peel(g, id, AGIT_COMMIT, id) || !by_text(g, s + 3, (size_t)(e - s - 3), id, id)) return 0;
                s = e + 1;
                continue;
            }
            type = ag_type_of(s + 2, (size_t)(e - s - 2));
            if (e == s + 2) { /* ^{}: whatever the tags lead to */
                uint64_t size;
                while (ag_header(g, id, &size) == AGIT_TAG) {
                    ag_tag t;
                    ag_get_obj(g, id, AGIT_TAG, &o);
                    ag_tag_parse(g, &o, &t);
                    *id = t.id;
                    ag_free(o.p);
                }
            } else if (e - s == 8 && !memcmp(s + 2, "object", 6)) {
                uint64_t size;
                if (!ag_header(g, id, &size)) return 0;
            } else if (!type || !ag_peel(g, id, type, id)) return 0;
            s = e + 1;
            continue;
        }
        d = strspn(s + 1, "0123456789");
        if (d && !ag_number(s + 1, d, 10, 1u << 30, &k)) return 0;
        if (*s != '^' && *s != '~') return 0;
        if (!ag_peel(g, id, AGIT_COMMIT, id)) return 0;
        if (*s == '^' && k) {
            ag_get_obj(g, id, AGIT_COMMIT, &o);
            ag_commit_parse(g, &o, &c);
            if (k > c.n_parents || ag_is_shallow(g, id)) return 0;
            *id = c.parents[k - 1];
            ag_free(c.parents), ag_free(o.p);
        }
        for (; *s == '~' && k; k--) {
            const ag_cm *m = ag_cm_get(g, id);
            if (!ag_cm_parse(g, (ag_cm *)m) || !m->n_parents) return 0;
            *id = m->parents[0]->id;
        }
        s += d + 1;
    }
    if (colon) {
        uint32_t mode;
        agit_oid tree;
        return ag_peel(g, id, AGIT_TREE, &tree) && ag_tree_path(g, &tree, tree_path(g, colon + 1), id, &mode);
    }
    return 1;
}

void ag_rev_must(agit *g, const char *spec, int type, agit_oid *id) {
    if (!ag_rev(g, spec, id)) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is no revision that is known here", spec);
    if (type && !ag_peel(g, id, type, id)) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is no %s", spec, ag_type_name(type));
}

/* ------------------------------------------------------------------ shallow */

void ag_shallow_load(agit *g) {
    char *file = ag_str(g, "%s/shallow", g->common), *text = ag_slurp(g, file, 1 << 26, 0), *s;
    size_t cap = 0, n;
    if (g->shallow) ag_free(g->shallow->a), ag_free(g->shallow);
    g->shallow = 0;
    g->shallow = AG_NEW(g, struct ag_shallow);
    ag_keep(g, g->shallow);
    for (s = text; s && *s; s += n + (s[n] == '\n')) {
        agit_oid id;
        n = strcspn(s, "\n");
        if (!n) continue;
        if (n < 40 || !ag_oid_hex(s, &id)) ag_fail(g, AGIT_ERR_CORRUPT, "'%s' is damaged", file);
        AG_ROOM(g, g->shallow->a, g->shallow->n, cap, agit_oid);
        ag_keep(g, g->shallow->a);
        g->shallow->a[g->shallow->n++] = id;
    }
    ag_free(text), ag_free(file);
}

int ag_is_shallow(agit *g, const agit_oid *id) {
    size_t i;
    if (!g->shallow) ag_shallow_load(g);
    for (i = 0; i < g->shallow->n; i++)
        if (ag_oid_eq(&g->shallow->a[i], id)) return 1;
    return 0;
}

void ag_shallow_save(agit *g, agit_oid *a, size_t n) {
    char *file = ag_str(g, "%s/shallow", g->common);
    ag_buf b = {0};
    size_t i;
    for (i = 0; i < n; i++) ag_fmt(g, &b, "%H\n", &a[i]);
    if (n) ag_spit(g, file, b.p, b.n);
    else ag_unlink(g, file);
    ag_free(b.p), ag_free(file);
    ag_shallow_load(g);
    if (g->commits) { /* what was read has other parents now */
        for (i = 0; i < g->commits->n; i++) {
            ag_free(g->commits->a[i]->parents);
            g->commits->a[i]->parents = 0, g->commits->a[i]->n_parents = 0, g->commits->a[i]->parsed = 0;
        }
    }
}

/* ------------------------------------------------------------------ commits in walks */

ag_cm *ag_cm_get(agit *g, const agit_oid *id) {
    struct ag_commits *s = g->commits;
    uint32_t *v;
    ag_cm *c;
    if (!s) {
        s = g->commits = AG_NEW(g, struct ag_commits);
        ag_keep(g, s);
    }
    v = ag_map_at(g, &s->map, id, 0);
    if (v) return s->a[*v - 1];
    AG_ROOM(g, s->a, s->n, s->cap, ag_cm *);
    ag_keep(g, s->a);
    c = AG_NEW(g, ag_cm);
    c->id = *id;
    v = ag_map_at(g, &s->map, id, 1);
    ag_keep(g, s->map.k), ag_keep(g, s->map.v), ag_keep(g, c);
    s->a[s->n++] = c;
    *v = (uint32_t)s->n;
    return c;
}

int ag_cm_parse(agit *g, ag_cm *c) {
    ag_obj o;
    ag_commit x;
    size_t i;
    ag_cm **parents;
    if (c->parsed) return c->parsed == 1;
    if (!ag_find(g, &c->id, &o)) {
        c->parsed = 2;
        return 0;
    }
    if (o.type != AGIT_COMMIT) ag_fail(g, AGIT_ERR_CORRUPT, "the object %H is a %s, not a commit", &c->id, ag_type_name(o.type));
    ag_commit_parse(g, &o, &x);
    if (ag_is_shallow(g, &c->id)) x.n_parents = 0;
    parents = AG_ARR(g, ag_cm *, x.n_parents + 1);
    for (i = 0; i < x.n_parents; i++) parents[i] = ag_cm_get(g, &x.parents[i]);
    ag_keep(g, parents);
    c->parents = parents, c->n_parents = (uint32_t)x.n_parents;
    c->tree = x.tree, c->date = x.committer.when.t;
    c->parsed = 1;
    ag_free(x.parents), ag_free(o.p);
    ag_tick(g);
    return 1;
}

void ag_cm_reset(agit *g) {
    size_t i;
    for (i = 0; g->commits && i < g->commits->n; i++) g->commits->a[i]->flags = 0;
}

static int before(const ag_cm *a, const ag_cm *b) { return a->date != b->date ? a->date > b->date : a->order < b->order; }

void ag_q_push(agit *g, ag_queue *q, ag_cm *c) {
    size_t i;
    AG_ROOM(g, q->a, q->n, q->cap, ag_cm *);
    c->order = q->count++;
    for (i = q->n++; i && before(c, q->a[(i - 1) / 2]); i = (i - 1) / 2) q->a[i] = q->a[(i - 1) / 2];
    q->a[i] = c;
}

ag_cm *ag_q_pop(ag_queue *q) {
    ag_cm *top, *x;
    size_t i = 0;
    if (!q->n) return 0;
    top = q->a[0], x = q->a[--q->n];
    for (;;) {
        size_t k = 2 * i + 1;
        if (k >= q->n) break;
        if (k + 1 < q->n && before(q->a[k + 1], q->a[k])) k++;
        if (!before(q->a[k], x)) break;
        q->a[i] = q->a[k];
        i = k;
    }
    q->a[i] = x;
    return top;
}


static int all_stale(const ag_queue *q) {
    size_t i;
    for (i = 0; i < q->n; i++)
        if (!(q->a[i]->flags & AG_F_STALE)) return 0;
    return 1;
}

/* marks what a and b reach, down to where only common history is left; the best common ancestor */
static ag_cm *paint(agit *g, ag_cm *a, ag_cm *b, ag_queue *seen) {
    ag_queue q;
    ag_cm *c, *best = 0;
    size_t i;
    memset(&q, 0, sizeof q);
    ag_cm_reset(g);
    if (!ag_cm_parse(g, a) || !ag_cm_parse(g, b)) return 0;
    a->flags |= AG_F_A, b->flags |= AG_F_B;
    ag_q_push(g, &q, a);
    if (a != b) ag_q_push(g, &q, b);
    while (!all_stale(&q)) {
        uint32_t f;
        c = ag_q_pop(&q);
        f = c->flags & (AG_F_A | AG_F_B | AG_F_STALE);
        if (f == (AG_F_A | AG_F_B)) {
            c->flags |= AG_F_RESULT;
            f |= AG_F_STALE;
        }
        if (seen) {
            AG_ROOM(g, seen->a, seen->n, seen->cap, ag_cm *);
            seen->a[seen->n++] = c;
        }
        for (i = 0; i < c->n_parents; i++) {
            ag_cm *p = c->parents[i];
            if ((p->flags & f) == f || !ag_cm_parse(g, p)) continue;
            p->flags |= f;
            ag_q_push(g, &q, p);
        }
    }
    ag_free(q.a);
    for (i = 0; i < g->commits->n; i++) {
        c = g->commits->a[i];
        if ((c->flags & (AG_F_RESULT | AG_F_STALE)) == AG_F_RESULT && (!best || c->date > best->date)) best = c;
    }
    return best;
}

ag_cm *ag_merge_base(agit *g, ag_cm *a, ag_cm *b) { return paint(g, a, b, 0); }

int ag_is_ancestor(agit *g, const agit_oid *old, const agit_oid *id) {
    ag_cm *a = ag_cm_get(g, old), *b = ag_cm_get(g, id);
    if (a == b) return 1;
    paint(g, a, b, 0);
    return (a->flags & AG_F_B) != 0;
}

void ag_ahead_behind(agit *g, const agit_oid *a, const agit_oid *b, size_t *ahead, size_t *behind) {
    ag_queue seen;
    size_t i;
    memset(&seen, 0, sizeof seen);
    *ahead = *behind = 0;
    paint(g, ag_cm_get(g, a), ag_cm_get(g, b), &seen);
    for (i = 0; i < seen.n; i++) {
        ag_cm *c = seen.a[i];
        const uint32_t f = c->flags;
        if ((f & AG_F_A) && !(f & AG_F_B)) ++*ahead;
        else if ((f & AG_F_B) && !(f & AG_F_A)) ++*behind;
        c->flags |= AG_F_A | AG_F_B; /* one that was seen twice counts once */
    }
    ag_free(seen.a);
}

/* ------------------------------------------------------------------ what is reachable */

void ag_want_add(agit *g, ag_wants *w, const agit_oid *id, uint32_t hint) {
    uint32_t *v = ag_map_at(g, &w->seen, id, 1);
    if (*v) return;
    AG_ROOM(g, w->a, w->n, w->cap, ag_want);
    w->a[w->n].id = *id, w->a[w->n].hint = hint;
    w->n++;
    *v = (uint32_t)w->n;
}

uint32_t ag_path_hint(const char *path, size_t n) { /* the end of a name counts most */
    uint32_t h = 0;
    size_t i;
    for (i = 0; i < n; i++)
        if (!ag_space((uint8_t)path[i])) h = (h >> 2) + ((uint32_t)(uint8_t)path[i] << 24);
    return h;
}

#define SKIPPED UINT32_MAX /* in seen: the other side has it */

typedef struct reach {
    ag_wants *out;
    int skip; /* what is found is only marked */
} reach;

static void add_tree(agit *g, reach *r, const agit_oid *id, uint32_t hint, int depth) {
    uint32_t *v = ag_map_at(g, &r->out->seen, id, 1);
    ag_obj o;
    ag_tree t;
    if (*v) return;
    if (depth > AGIT_MAX_TREE_DEPTH) ag_fail(g, AGIT_ERR_LIMIT, "trees are more than %u deep in each other", (unsigned)AGIT_MAX_TREE_DEPTH);
    if (r->skip) {
        *v = SKIPPED;
        if (!ag_find(g, id, &o)) return;
    } else {
        ag_want_add(g, r->out, id, hint);
        ag_get_obj(g, id, AGIT_TREE, &o);
    }
    ag_tick(g);
    ag_tree_init(&t, &o);
    while (ag_tree_next(g, &t)) {
        if (AG_IS_SUB(t.mode)) continue;
        if (AG_IS_DIR(t.mode)) add_tree(g, r, &t.id, ag_path_hint(t.name, t.len), depth + 1);
        else if (r->skip) *ag_map_at(g, &r->out->seen, &t.id, 1) = SKIPPED;
        else ag_want_add(g, r->out, &t.id, ag_path_hint(t.name, t.len));
    }
    ag_free(o.p);
}

enum { AG_F_WANT = 1, AG_F_HAVE = 2, AG_F_IN = 4 };

void ag_reach(agit *g, const agit_oid *want, size_t n_want, const agit_oid *have, size_t n_have, int depth, ag_wants *out, agit_oid **edge,
              size_t *n_edge) {
    ag_queue q, commits;
    ag_cm *c;
    reach r;
    agit_oid *others = 0;
    size_t i, k, n_others = 0, cap_others = 0, cap_edge = 0, live = 0;
    memset(&q, 0, sizeof q), memset(&commits, 0, sizeof commits), memset(&r, 0, sizeof r);
    r.out = out;
    ag_cm_reset(g);
    for (i = 0; i < n_want + n_have; i++) {
        agit_oid id = i < n_want ? want[i] : have[i - n_want];
        const uint32_t f = i < n_want ? AG_F_WANT : AG_F_HAVE;
        uint64_t size;
        int type = ag_header(g, &id, &size);
        while (type == AGIT_TAG) {
            ag_obj o;
            ag_tag t;
            if (f == AG_F_WANT) ag_want_add(g, out, &id, 0);
            else if (!*ag_map_at(g, &out->seen, &id, 1)) *ag_map_at(g, &out->seen, &id, 1) = SKIPPED;
            ag_get_obj(g, &id, AGIT_TAG, &o);
            ag_tag_parse(g, &o, &t);
            id = t.id;
            ag_free(o.p);
            type = ag_header(g, &id, &size);
        }
        if (!type && f == AG_F_WANT) ag_fail(g, AGIT_ERR_NOTFOUND, "the object %H is missing", &id);
        if (type == AGIT_COMMIT) {
            c = ag_cm_get(g, &id);
            if (!ag_cm_parse(g, c) || (c->flags & f)) continue;
            if (!(c->flags & AG_F_IN)) ag_q_push(g, &q, c);
            if (f == AG_F_WANT) live++;
            else if (c->flags & AG_F_WANT) live--;
            c->flags |= f | AG_F_IN;
        } else if (type && f == AG_F_WANT) {
            AG_ROOM(g, others, n_others, cap_others, agit_oid);
            others[n_others++] = id;
        }
    }
    if (depth) { /* a cut at a distance: level by level */
        size_t from = 0;
        int level;
        for (i = 0; i < q.n; i++) {
            AG_ROOM(g, commits.a, commits.n, commits.cap, ag_cm *);
            commits.a[commits.n++] = q.a[i];
        }
        for (level = 1; from < commits.n; level++) {
            const size_t end = commits.n;
            for (; from < end; from++) {
                c = commits.a[from];
                if (level >= depth && c->n_parents) {
                    AG_ROOM(g, *edge, *n_edge, cap_edge, agit_oid);
                    (*edge)[(*n_edge)++] = c->id;
                    continue;
                }
                for (k = 0; k < c->n_parents; k++) {
                    if (c->parents[k]->flags & AG_F_IN) continue;
                    if (!ag_cm_parse(g, c->parents[k])) ag_fail(g, AGIT_ERR_NOTFOUND, "the commit %H is missing", &c->parents[k]->id);
                    c->parents[k]->flags |= AG_F_IN;
                    AG_ROOM(g, commits.a, commits.n, commits.cap, ag_cm *);
                    commits.a[commits.n++] = c->parents[k];
                }
            }
        }
    } else {
        while (live && (c = ag_q_pop(&q)) != 0) { /* until only what the other side has is left */
            const uint32_t f = c->flags & (AG_F_WANT | AG_F_HAVE);
            c->flags &= ~(uint32_t)AG_F_IN;
            if (f == AG_F_WANT) {
                live--;
                AG_ROOM(g, commits.a, commits.n, commits.cap, ag_cm *);
                commits.a[commits.n++] = c;
            }
            for (k = 0; k < c->n_parents; k++) {
                ag_cm *p = c->parents[k];
                const uint32_t old = p->flags;
                if ((old & f) == f) continue;
                if (!ag_cm_parse(g, p)) {
                    if (f & AG_F_HAVE) continue;
                    ag_fail(g, AGIT_ERR_NOTFOUND, "the commit %H is missing", &p->id);
                }
                p->flags |= f | AG_F_IN;
                if ((old & AG_F_IN) && (old & AG_F_WANT) && !(old & AG_F_HAVE) && (f & AG_F_HAVE)) live--;
                if (!(old & AG_F_IN)) {
                    ag_q_push(g, &q, p);
                    if (f == AG_F_WANT && !(old & AG_F_HAVE)) live++;
                }
            }
        }
        r.skip = 1; /* trees at the border are there too */
        for (i = 0; i < commits.n; i++)
            for (k = 0; k < commits.a[i]->n_parents; k++) {
                c = commits.a[i]->parents[k];
                if ((c->flags & AG_F_HAVE) && c->parsed == 1) add_tree(g, &r, &c->tree, 0, 0);
            }
        for (i = 0; i < n_have; i++) {
            const uint32_t *v = ag_map_at(g, &g->commits->map, &have[i], 0);
            if (v && g->commits->a[*v - 1]->parsed == 1) add_tree(g, &r, &g->commits->a[*v - 1]->tree, 0, 0);
        }
        r.skip = 0;
    }
    for (i = 0; i < commits.n; i++)
        if (depth || !(commits.a[i]->flags & AG_F_HAVE)) ag_want_add(g, out, &commits.a[i]->id, 0);
    for (i = 0; i < commits.n; i++)
        if (depth || !(commits.a[i]->flags & AG_F_HAVE)) add_tree(g, &r, &commits.a[i]->tree, 0, 0);
    for (i = 0; i < n_others; i++) {
        uint64_t size;
        if (ag_header(g, &others[i], &size) == AGIT_TREE) add_tree(g, &r, &others[i], 0, 0);
        else ag_want_add(g, out, &others[i], 0);
    }
    ag_free(others), ag_free(commits.a), ag_free(q.a);
}
