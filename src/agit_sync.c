/*
 * agit_sync.c - remotes: which one is meant, fetch and push over HTTP or to a repository on this
 * machine, and the commands clone, fetch, pull, push, ls-remote and remote.
 */
#include "agit_internal.h"

#include <stdlib.h>

static const agit_oid zero = {{0}};

/* ------------------------------------------------------------------ which remote */

typedef struct rewrite {
    const char *url, *key;
    char *out;
    size_t best;
} rewrite;
static int try_rewrite(agit *g, void *ctx, const char *key, const char *value) { /* url.<base>.insteadOf */
    rewrite *r = (rewrite *)ctx;
    const size_t n = strlen(key), k = strlen(r->key);
    if (value && n > k + 4 && !strcmp(key + n - k, r->key) && strlen(value) > r->best && ag_starts(r->url, value)) {
        r->best = strlen(value);
        r->out = ag_str(g, "%S%s", key + 4, n - k - 4, r->url + r->best);
    }
    return 0;
}

static char *rewritten(agit *g, const char *url, int push) {
    rewrite r;
    memset(&r, 0, sizeof r);
    r.url = url, r.key = ".pushinsteadof";
    if (push) ag_get_each(g, "url.", AG_ANY, try_rewrite, &r);
    r.key = ".insteadof";
    if (!r.out) ag_get_each(g, "url.", AG_ANY, try_rewrite, &r);
    return r.out ? r.out : ag_strdup(g, url);
}

static char *current_branch(agit *g) { /* "main", NULL when HEAD is detached */
    char *h = ag_symref(g, "HEAD");
    return h && ag_starts(h, "refs/heads/") ? h + 11 : 0;
}

static const char *default_remote(agit *g, int push) {
    const char *b = current_branch(g), *v = 0;
    if (b && push) v = ag_get(g, ag_str(g, "branch.%s.pushremote", b));
    if (!v && push) v = ag_get(g, "remote.pushdefault");
    if (!v && b) v = ag_get(g, ag_str(g, "branch.%s.remote", b));
    return v ? v : "origin";
}

static char *file_path(agit *g, const char *url) { /* a path, or file://; NULL: neither */
    const char *s = url;
    if (ag_starts(url, "file://")) {
        s = url + 7;
        if (ag_starts(s, "localhost/")) s += 9;
        if (AG_WIN && s[0] == '/' && s[1] && s[2] == ':') s++;
        return ag_strdup(g, s);
    }
    if (strstr(url, "://")) return 0;
    s = strchr(url, ':');
    if (s && !memchr(url, '/', (size_t)(s - url)) && !(AG_WIN && s == url + 1)) return 0; /* host:path, that is ssh */
    return ag_strdup(g, url);
}

ag_remote *ag_remote_open(agit *g, const char *name, int push) {
    ag_remote *r = AG_NEW(g, ag_remote);
    const char *url = 0, *base = 0, *v;
    char *path;
    ag_stat st;
    r->push = push;
    if (!name) name = default_remote(g, push);
    if (!strcmp(name, ".")) ag_fail(g, AGIT_ERR_ARG, "the upstream of this branch is a branch of this repository: there is nothing to transfer");
    if (g->dir && *name) {
        url = ag_get(g, ag_str(g, "remote.%s.url", name));
        v = ag_get(g, ag_str(g, "remote.%s.pushurl", name));
        if (push && v) url = v;
        if (url) r->name = ag_strdup(g, name), base = g->work ? g->work : g->dir;
    }
    if (!url) url = name;
    r->as = ag_url_clean(g, name);
    r->url = rewritten(g, url, push);
    path = file_path(g, r->url);
    if (path) {
        path = base ? ag_abs(g, ag_join(g, base, path)) : ag_abs(g, path);
        r->local = ag_repo_other(g);
        if (!ag_repo_try(r->local, path)) {
            if (!r->name && ag_lstat(g, path, &st) == AG_NONE) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is neither a remote of this repository nor a repository", name);
            ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is not a Git repository", path);
        }
    } else if (ag_starts(r->url, "http://") || ag_starts(r->url, "https://")) {
#ifdef AGIT_NO_NET
        ag_fail(g, AGIT_ERR_UNSUPPORTED, "this program was built without network support");
#else
        r->http = ag_http_open(g, r->url);
#endif
    } else ag_fail(g, AGIT_ERR_UNSUPPORTED, "'%s': only http://, https://, file:// and paths are supported", ag_url_clean(g, r->url));
    return r;
}

void ag_remote_refs(agit *g, ag_remote *r) {
    agit *o = r->local;
    ag_ref_ent *a;
    agit_oid id;
    size_t n = 0, i;
    char *head = 0;
#ifndef AGIT_NO_NET
    if (r->http) {
        ag_http_refs(g, r);
        return;
    }
#endif
    if (ag_ref(o, "HEAD", &id, &head)) ag_ref_found(g, r, "HEAD", 4, &id, strcmp(head, "HEAD") ? head : 0, strcmp(head, "HEAD") ? strlen(head) : 0);
    else if (head && strcmp(head, "HEAD") && !r->push) ag_ref_found(g, r, "HEAD", 4, &zero, head, strlen(head)); /* no commit yet */
    a = ag_refs(o, "refs/", &n);
    for (i = 0; i < n; i++) {
        uint64_t size;
        ag_rref *x;
        if (!ag_header(o, &a[i].id, &size)) continue;
        ag_ref_found(g, r, a[i].name, strlen(a[i].name), &a[i].id, a[i].sym, a[i].sym ? strlen(a[i].sym) : 0);
        x = &r->refs[r->n_refs - 1];
        if (ag_header(o, &a[i].id, &size) == AGIT_TAG) {
            ag_rev_must(o, ag_str(o, "%s^{}", a[i].name), 0, &x->peeled);
            x->has_peeled = 1;
        }
    }
}

/* ------------------------------------------------------------------ objects between two repositories */

static void to_pack(agit *g, void *ctx, const void *p, size_t n) {
    (void)g;
    ag_ipack_data(((agit **)((void **)ctx)[0])[0], (ag_ipack *)((void **)ctx)[1], p, n);
}

/* everything that ids reach in `from` and `to` does not have */
static void copy_objects(agit *from, agit *to, const agit_oid *ids, size_t n, int depth, ag_fetch_in *in) {
    ag_wants w;
    agit_oid *have = 0, trailer;
    size_t n_have = 0, cap_have = 0, n_refs = 0, i;
    ag_ref_ent *refs = ag_refs(to, "refs/", &n_refs);
    ag_queue q;
    ag_map seen;
    void *ctx[2];
    memset(&w, 0, sizeof w), memset(&q, 0, sizeof q), memset(&seen, 0, sizeof seen);
    ag_shallow_load(from);
    if (!depth) { /* from every ref back to the first commit that both have */
        for (i = 0; i < n_refs; i++) {
            agit_oid c;
            if (!ag_peel(to, &refs[i].id, AGIT_COMMIT, &c) || *ag_map_at(to, &seen, &c, 1)) continue;
            *ag_map_at(to, &seen, &c, 1) = 1;
            if (ag_cm_parse(to, ag_cm_get(to, &c))) ag_q_push(to, &q, ag_cm_get(to, &c));
        }
        while (q.n) {
            const ag_cm *c = ag_q_pop(&q);
            uint32_t k;
            if (ag_has(from, &c->id)) {
                AG_ROOM(to, have, n_have, cap_have, agit_oid);
                have[n_have++] = c->id;
                continue;
            }
            for (k = 0; k < c->n_parents; k++) {
                uint32_t *v = ag_map_at(to, &seen, &c->parents[k]->id, 1);
                if (!*v && ag_cm_parse(to, c->parents[k])) *v = 1, ag_q_push(to, &q, c->parents[k]);
            }
        }
    }
    ag_reach(from, ids, n, have, n_have, depth, &w, &in->shallow, &in->n_shallow);
    for (i = 0; i < from->shallow->n; i++) { /* where the other one's history ends */
        AG_ROOM(to, in->shallow, in->n_shallow, in->cap_shallow, agit_oid);
        in->shallow[in->n_shallow++] = from->shallow->a[i];
    }
    ag_shallow_load(to);
    for (i = 0; depth && i < to->shallow->n; i++) { /* those with parents now */
        const agit_oid *c = &to->shallow->a[i];
        size_t k;
        for (k = 0; k < in->n_shallow && !ag_oid_eq(&in->shallow[k], c); k++) {}
        if (k < in->n_shallow || !ag_map_at(to, &w.seen, c, 0)) continue;
        AG_ROOM(to, in->unshallow, in->n_unshallow, in->cap_unshallow, agit_oid);
        in->unshallow[in->n_unshallow++] = *c;
    }
    if (!w.n) return;
    ag_ipack_begin(to, &in->ip);
    in->began = 1;
    ctx[0] = &to, ctx[1] = &in->ip;
    ag_pack_objects(from, &w, 0, to_pack, ctx, &trailer);
}

static void fetch_done(agit *g, void *arg) {
    ag_fetch_in *in = (ag_fetch_in *)arg;
    agit_oid name, *a;
    size_t n = 0, i, k;
    int changed = 0;
    if (in->in.n || in->state == 1) ag_fail(g, AGIT_ERR_CORRUPT, "the server's answer ends too early");
    if (!g->shallow) ag_shallow_load(g);
    a = AG_ARR(g, agit_oid, g->shallow->n + in->n_shallow + 1);
    for (i = 0; i < g->shallow->n; i++) {
        for (k = 0; k < in->n_unshallow && !ag_oid_eq(&g->shallow->a[i], &in->unshallow[k]); k++) {}
        if (k < in->n_unshallow) changed = 1;
        else a[n++] = g->shallow->a[i];
    }
    for (i = 0; i < in->n_shallow; i++) {
        for (k = 0; k < n && !ag_oid_eq(&a[k], &in->shallow[i]); k++) {}
        if (k == n) a[n++] = in->shallow[i], changed = 1;
    }
    if (changed) { /* index-pack asks whether a commit is one of these */
        ag_free(g->shallow->a);
        g->shallow->a = 0;
        g->shallow->n = 0;
        ag_keep(g, a);
        g->shallow->a = a, g->shallow->n = n;
    }
    if (in->began) ag_ipack_end(g, &in->ip, &name, 1);
    if (!changed) return;
    a = AG_ARR(g, agit_oid, n + 1);
    for (i = k = 0; i < n; i++)
        if (ag_has(g, &g->shallow->a[i])) a[k++] = g->shallow->a[i];
    ag_shallow_save(g, a, k);
}

void ag_fetch_done(agit *g, ag_fetch_in *in) {
    const int code = ag_try(g, fetch_done, in, 0);
    if (code) ag_shallow_free(g), ag_rethrow(g, code); /* what holds is in the file */
}

/* ------------------------------------------------------------------ fetch */

typedef struct item { /* a ref that is fetched */
    const ag_rref *from;
    agit_oid id;
    char *to; /* NULL: only FETCH_HEAD */
    int force, merge, tag;
} item;
typedef struct items {
    item *a;
    size_t n, cap;
} items;

static item *add_item(agit *g, items *l, const ag_rref *from, const agit_oid *id, char *to, int force) {
    item *x;
    size_t i;
    for (i = 0; i < l->n; i++)
        if (from && l->a[i].from == from && (!to || !l->a[i].to || !strcmp(to, l->a[i].to))) {
            if (to && !l->a[i].to) l->a[i].to = to, l->a[i].force |= force;
            return &l->a[i];
        }
    AG_ROOM(g, l->a, l->n, l->cap, item);
    x = &l->a[l->n++];
    memset(x, 0, sizeof *x);
    x->from = from, x->id = *id, x->to = to, x->force = force;
    return x;
}

static const ag_rref *remote_dwim(agit *g, const ag_remote *r, const char *name) {
    static const char rules[] = "%s\0refs/%s\0refs/tags/%s\0refs/heads/%s\0refs/remotes/%s\0";
    const char *rule;
    if (!strcmp(name, "@") || !*name) name = "HEAD";
    AG_EACH(rule, rules) {
        const ag_rref *x = ag_rref_get(r, ag_str(g, rule, name));
        if (x && !ag_oid_zero(&x->id)) return x;
    }
    return 0;
}

typedef struct list {
    const char **a;
    size_t n, cap;
} list;
static int add_value(agit *g, void *ctx, const char *key, const char *value) {
    list *l = (list *)ctx;
    (void)key;
    if (!value) return 0;
    AG_ROOM(g, l->a, l->n, l->cap, const char *);
    l->a[l->n++] = value;
    return 0;
}

/* the refs that a refspec stands for */
static void apply_spec(agit *g, const ag_remote *r, items *l, const char *spec, int merge, const list *track) {
    const int force = *spec == '+';
    const char *s = spec + force, *colon = strchr(s, ':');
    size_t i, k;
    if (*s == '^') { /* "^refs/heads/x": not that one */
        for (i = 0; i < l->n; i++)
            if (l->a[i].from && ag_glob(s + 1, l->a[i].from->name, 0, 0)) l->a[i--] = l->a[--l->n];
        return;
    }
    if (strchr(s, '*')) {
        const char *pat = colon ? spec : ag_str(g, "%s:%s", spec, s);
        for (i = 0; i < r->n_refs; i++) {
            char *to = ag_refspec_map(g, pat, r->refs[i].name);
            if (!to || ag_oid_zero(&r->refs[i].id)) continue;
            if (!ag_ref_ok(to, 0)) ag_fail(g, AGIT_ERR_SECURITY, "'%s' is not a valid name of a ref", to);
            add_item(g, l, &r->refs[i], &r->refs[i].id, colon ? to : 0, force)->merge |= merge;
        }
        return;
    }
    {
        char *name = colon ? ag_strndup(g, s, (size_t)(colon - s)) : ag_strdup(g, s), *to = colon && colon[1] ? ag_strdup(g, colon + 1) : 0;
        const ag_rref *x = remote_dwim(g, r, name);
        agit_oid id;
        item *it;
        if (!x && agit_oid_parse(name, &id)) ag_fail(g, AGIT_ERR_NOTFOUND, "the remote has no ref '%s'", name);
        if (x) id = x->id;
        if (to && !ag_starts(to, "refs/")) to = ag_str(g, x && ag_starts(x->name, "refs/tags/") ? "refs/tags/%s" : "refs/heads/%s", to);
        if (to && !ag_ref_ok(to, 0)) ag_fail(g, AGIT_ERR_ARG, "'%s' is not a valid name of a ref", to);
        it = add_item(g, l, x, &id, to, force);
        it->merge |= merge;
        for (k = 0; x && !to && track && k < track->n; k++) /* what "git fetch origin main" does with origin/main */
            if ((to = ag_refspec_map(g, track->a[k], x->name)) != 0) it->to = to, it->force = *track->a[k] == '+';
    }
}

static void note_update(agit *g, ag_remote *r, const char *ref, const char *src, const agit_oid *old, const agit_oid *id, const char *what) {
    ag_update *u;
    AG_ROOM(g, r->updates, r->n_updates, r->cap_updates, ag_update);
    u = &r->updates[r->n_updates++];
    memset(u, 0, sizeof *u);
    u->ref = ag_strdup(g, ref), u->src = src ? ag_strdup(g, src) : 0, u->old = *old, u->id = *id, u->what = what;
}

static void transfer(agit *g, ag_remote *r, const agit_oid *want, size_t n, int depth, int tags) {
    if (!n) return;
#ifndef AGIT_NO_NET
    if (r->http) {
        ag_http_fetch(g, r, want, n, depth, tags);
        return;
    }
#endif
    (void)tags;
    {
        ag_fetch_in in;
        memset(&in, 0, sizeof in);
        copy_objects(r->local, g, want, n, depth, &in);
        ag_fetch_done(g, &in);
    }
}

static char *shown_url(agit *g, const ag_remote *r) { /* in messages and FETCH_HEAD: without credentials, "/" and ".git" at the end */
    char *u = ag_url_clean(g, r->url);
    size_t n = strlen(u);
    while (n > 1 && u[n - 1] == '/') u[--n] = 0;
    if (n > 4 && ag_ends(u, ".git") && u[n - 5] != '/') u[n - 4] = 0;
    return u;
}

static void say_update(agit *g, const ag_remote *r, int *first, char flag, const char *what, const char *from, const char *to, const char *why) {
    if (*first) ag_note(g, "%s %s", r->push ? "To" : "From", r->push ? ag_url_clean(g, r->url) : shown_url(g, r));
    *first = 0;
    ag_note(g, " %c %-19s %-10s -> %s%s%s%s", flag, what, ag_short_ref(from), ag_short_ref(to), why ? " (" : "", why ? why : "", why ? ")" : "");
}

/* one ref of ours after a fetch; 1 when it was refused */
static int update_ref(agit *g, ag_remote *r, const item *x, const char *msg, int force, int *first) {
    const char *src = x->from ? x->from->name : "";
    agit_oid old;
    const int had = ag_ref(g, x->to, &old, 0), is_tag = ag_starts(x->to, "refs/tags/");
    uint64_t size;
    if (!had) old = zero;
    if (had && ag_oid_eq(&old, &x->id)) return 0;
    if (ag_checked_out(g, x->to)) ag_fail(g, AGIT_ERR_CONFLICT, "'%s' is the branch that is checked out; 'pull' brings it up to date", ag_short_ref(x->to));
    force |= x->force;
    if (!had) {
        ag_ref_set(g, x->to, &x->id, &old, ag_str(g, "%s: storing %s", msg, is_tag ? "tag" : ag_starts(src, "refs/heads/") ? "head" : "ref"));
        say_update(g, r, first, '*', is_tag ? "[new tag]" : ag_starts(src, "refs/heads/") ? "[new branch]" : "[new ref]", src, x->to, 0);
        note_update(g, r, x->to, src, &old, &x->id, "new");
        return 0;
    }
    if (is_tag && !force) {
        say_update(g, r, first, '!', "[rejected]", src, x->to, "would clobber existing tag");
        note_update(g, r, x->to, src, &old, &x->id, "rejected");
        return 1;
    }
    if (!is_tag && ag_header(g, &old, &size) == AGIT_COMMIT && ag_header(g, &x->id, &size) == AGIT_COMMIT && ag_is_ancestor(g, &old, &x->id)) {
        ag_ref_set(g, x->to, &x->id, &old, ag_str(g, "%s: fast-forward", msg));
        say_update(g, r, first, ' ', ag_str(g, "%a..%a", &old, &x->id), src, x->to, 0);
        note_update(g, r, x->to, src, &old, &x->id, "fast-forward");
        return 0;
    }
    if (!force) {
        say_update(g, r, first, '!', "[rejected]", src, x->to, "non-fast-forward");
        note_update(g, r, x->to, src, &old, &x->id, "rejected");
        return 1;
    }
    ag_ref_set(g, x->to, &x->id, &old, ag_str(g, is_tag ? "%s: updating tag" : "%s: forced-update", msg));
    say_update(g, r, first, is_tag ? 't' : '+', is_tag ? "[tag update]" : ag_str(g, "%a...%a", &old, &x->id), src, x->to, is_tag ? 0 : "forced update");
    note_update(g, r, x->to, src, &old, &x->id, is_tag ? "tag" : "forced");
    return 0;
}

static void want(agit *g, ag_map *seen, agit_oid **a, size_t *n, size_t *cap, const agit_oid *id, int always) {
    uint32_t *v = ag_map_at(g, seen, id, 1);
    if (*v || (!always && ag_has(g, id))) return;
    *v = 1;
    AG_ROOM(g, *a, *n, *cap, agit_oid);
    (*a)[(*n)++] = *id;
}

void ag_fetch_run(agit *g, ag_remote *r, const char *const *specs, size_t n_specs, int tags, int prune, int depth, const char *msg) {
    items l;
    list conf;
    ag_map seen;
    agit_oid *ids = 0;
    size_t n = 0, cap = 0, i, k;
    const char *branch = current_branch(g), *merge = branch ? ag_get(g, ag_str(g, "branch.%s.merge", branch)) : 0, *v, *url;
    ag_buf fh = {0};
    int first = 1, refused = 0, tracked = 0;
    memset(&l, 0, sizeof l), memset(&conf, 0, sizeof conf), memset(&seen, 0, sizeof seen);
    if (r->name) {
        ag_get_each(g, ag_str(g, "remote.%s.fetch", r->name), AG_ANY, add_value, &conf);
        v = ag_get(g, ag_str(g, "remote.%s.tagopt", r->name));
        if (!tags && v) tags = !strcmp(v, "--tags") ? 1 : !strcmp(v, "--no-tags") ? -1 : 0;
        if (prune < 0) prune = ag_get_bool(g, ag_str(g, "remote.%s.prune", r->name), ag_get_bool(g, "fetch.prune", 0));
    }
    for (i = 0; i < n_specs + conf.n; i++) { /* anything but branches and tags? */
        const char *s = i < n_specs ? specs[i] : conf.a[i - n_specs];
        s += *s == '+';
        if (ag_starts(s, "refs/") && !ag_starts(s, "refs/heads/") && !ag_starts(s, "refs/tags/")) r->all = 1;
        if (!agit_oid_parse(s, &(agit_oid){{0}})) r->all = 1;
    }
    ag_remote_refs(g, r);
    if (n_specs)
        for (i = 0; i < n_specs; i++) apply_spec(g, r, &l, specs[i], 1, &conf);
    else if (conf.n) {
        const char *of = branch ? ag_get(g, ag_str(g, "branch.%s.remote", branch)) : 0;
        for (i = 0; i < conf.n; i++) apply_spec(g, r, &l, conf.a[i], 0, 0);
        for (i = 0; i < l.n; i++) /* the one that "pull" is about */
            if (l.a[i].from && of && r->name && !strcmp(of, r->name) && merge && !strcmp(merge, l.a[i].from->name)) l.a[i].merge = 1;
    } else apply_spec(g, r, &l, "HEAD", 1, 0);
    for (i = 0; i < l.n; i++) tracked |= l.a[i].to != 0;
    if (tags > 0) apply_spec(g, r, &l, "refs/tags/*:refs/tags/*", 0, 0);
    for (i = 0; i < l.n; i++) want(g, &seen, &ids, &n, &cap, &l.a[i].id, depth > 0);
    transfer(g, r, ids, n, depth, tags == 0 && tracked);
    if (tags == 0 && tracked) { /* tags of commits that are here now */
        n = 0;
        for (i = 0; i < r->n_refs; i++) {
            const ag_rref *x = &r->refs[i];
            agit_oid id;
            uint64_t size;
            if (!ag_starts(x->name, "refs/tags/") || ag_ref(g, x->name, &id, 0) || !ag_header(g, x->has_peeled ? &x->peeled : &x->id, &size)) continue;
            add_item(g, &l, x, &x->id, ag_strdup(g, x->name), 0)->tag = 1;
            want(g, &seen, &ids, &n, &cap, &x->id, 0);
        }
        transfer(g, r, ids, n, 0, 0);
    }
    if (prune > 0)
        for (k = 0; k < (n_specs ? n_specs : conf.n); k++) {
            const char *s = n_specs ? specs[k] : conf.a[k], *colon, *star;
            ag_ref_ent *a;
            size_t m = 0;
            s += *s == '+';
            colon = strchr(s, ':'), star = colon ? strchr(colon, '*') : 0;
            if (!star) continue;
            a = ag_refs(g, ag_strndup(g, colon + 1, (size_t)(star - colon) - 1), &m);
            for (i = 0; i < m; i++) {
                size_t j;
                char *back = ag_refspec_map(g, ag_str(g, "%s:%S", colon + 1, s, (size_t)(colon - s)), a[i].name);
                if (!back || a[i].sym) continue;
                for (j = 0; j < r->n_refs && strcmp(r->refs[j].name, back); j++) {}
                if (j < r->n_refs) continue;
                ag_ref_del(g, a[i].name, &a[i].id);
                say_update(g, r, &first, '-', "[deleted]", "(none)", a[i].name, 0);
                note_update(g, r, a[i].name, back, &a[i].id, &zero, "deleted");
            }
        }
    url = shown_url(g, r);
    for (k = 0; k < 2; k++) /* what is to be merged comes first */
        for (i = 0; i < l.n; i++) {
            const item *x = &l.a[i];
            const char *name = x->from ? x->from->name : "";
            if (x->merge == (int)k || x->tag) continue;
            ag_fmt(g, &fh, "%H\t%s\t", &x->id, x->merge ? "" : "not-for-merge");
            if (ag_starts(name, "refs/heads/")) ag_fmt(g, &fh, "branch '%s' of ", name + 11);
            else if (ag_starts(name, "refs/tags/")) ag_fmt(g, &fh, "tag '%s' of ", name + 10);
            else if (*name && strcmp(name, "HEAD")) ag_fmt(g, &fh, "'%s' of ", name);
            ag_fmt(g, &fh, "%s\n", url);
        }
    ag_spit(g, ag_str(g, "%s/FETCH_HEAD", g->dir), ag_cstr(g, &fh), fh.n);
    for (i = 0; i < l.n; i++)
        if (l.a[i].to) refused |= update_ref(g, r, &l.a[i], msg, 0, &first);
        else if (l.a[i].from && n_specs) say_update(g, r, &first, '*', ag_starts(l.a[i].from->name, "refs/heads/") ? "branch" : "ref", l.a[i].from->name, "FETCH_HEAD", 0);
    if (refused) g->rt->status = 1;
}

static void json_updates(agit *g, const ag_remote *r) {
    size_t i;
    ag_out(g, "[");
    for (i = 0; i < r->n_updates; i++) {
        const ag_update *u = &r->updates[i];
        ag_out(g, &",{\"ref\":%j,\"remote_ref\":%j,\"old\":%i,\"new\":%i,\"result\":\"%s\"}"[!i], u->ref, u->src, &u->old, &u->id, u->what);
    }
    ag_out(g, "]");
}

static int depth_of(agit *g, ag_args *a) {
    const int64_t v = ag_val_int(g, a);
    if (v < 1 || v > INT32_MAX) ag_fail(g, AGIT_ERR_ARG, "--depth needs a number from 1 on");
    return (int)v;
}

static int add_remote_name(agit *g, void *ctx, const char *key, const char *value) {
    list *l = (list *)ctx;
    const char *e = strrchr(key, '.');
    char *name;
    size_t i;
    (void)value;
    if (strcmp(e, ".url") || e <= key + 7) return 0;
    name = ag_strndup(g, key + 7, (size_t)(e - key) - 7);
    for (i = 0; i < l->n; i++)
        if (!strcmp(l->a[i], name)) return 0;
    AG_ROOM(g, l->a, l->n, l->cap, const char *);
    l->a[l->n++] = name;
    return 0;
}

static int cmp_text(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

static list remotes(agit *g) {
    list l;
    memset(&l, 0, sizeof l);
    ag_get_each(g, "remote.", AG_ANY, add_remote_name, &l);
    if (l.n) qsort(l.a, l.n, sizeof *l.a, cmp_text);
    return l;
}

void ag_cmd_fetch(agit *g, ag_args *a) {
    int opt;
    int all = 0, tags = 0, prune = -1, depth = 0;
    size_t i;
    list l;
    memset(&l, 0, sizeof l);
    while ((opt = ag_next(g, a, "a=all t=tags,t n=no-tags,n p=prune,p P=no-prune d=depth u=unshallow !=q,quiet "
                                 ".=v,verbose")) != 0)
        switch (opt) {
        case 'a': all = 1; break;
        case 't': tags = 1; break;
        case 'n': tags = -1; break;
        case 'p': prune = 1; break;
        case 'P': prune = 0; break;
        case 'd': depth = depth_of(g, a); break;
        case 'u': depth = INT32_MAX; break;
        }
    if (all) {
        if (a->n_rest) ag_fail(g, AGIT_ERR_ARG, "--all takes no remote");
        l = remotes(g);
    } else {
        AG_ROOM(g, l.a, l.n, l.cap, const char *);
        l.a[l.n++] = a->n_rest ? a->rest[0] : 0;
    }
    if (g->rt->json) ag_json_begin(g, "fetch", ",\"remotes\":[");
    for (i = 0; i < l.n; i++) {
        ag_remote *r = ag_remote_open(g, l.a[i], 0);
        ag_fetch_run(g, r, a->rest + 1, a->n_rest > 1 ? a->n_rest - 1 : 0, tags, prune, depth, r->name ? ag_str(g, "fetch %s", r->name) : "fetch");
        if (!g->rt->json) continue;
        ag_out(g, &",{\"remote\":%j,\"updates\":"[!i], r->name ? r->name : ag_url_clean(g, r->url)), json_updates(g, r), ag_out(g, "}");
    }
    if (g->rt->json) ag_json_end(g, "]");
}

/* ------------------------------------------------------------------ pull */

void ag_cmd_pull(agit *g, ag_args *a) {
    int opt;
    const char *text;
    int tags = 0, prune = -1, depth = 0;
    ag_remote *r;
    agit_oid old, id, from, to;
    char *branch;
    ag_index *ix;
    int had;
    while ((opt = ag_next(g, a, "t=tags,t T=no-tags p=prune,p d=depth !=q,quiet r=rebase,r,no-ff "
                                 ".=ff-only,ff,no-rebase,v")) != 0)
        switch (opt) {
        case 't': tags = 1; break;
        case 'T': tags = -1; break;
        case 'p': prune = 1; break;
        case 'd': depth = depth_of(g, a); break;
        case 'r': ag_fail(g, AGIT_ERR_UNSUPPORTED, "%s: only fast-forward pulls are supported", a->opt); break;
        }
    ag_need_work(g);
    r = ag_remote_open(g, a->n_rest ? a->rest[0] : 0, 0);
    ag_fetch_run(g, r, a->rest + 1, a->n_rest > 1 ? a->n_rest - 1 : 0, tags, prune, depth, r->name ? ag_str(g, "pull %s", r->name) : "pull");
    text = ag_slurp_own(g, g->dir, "FETCH_HEAD", 1 << 26, 0);
    branch = current_branch(g);
    if (!text || !ag_oid_hex(text, &id) || !ag_starts(text + 40, "\t\t"))
        ag_fail(g, AGIT_ERR_ARG, branch ? "there is nothing to pull into '%s': name the remote and the branch, or set an upstream" : "HEAD is detached: name the remote and the branch",
                branch);
    if (ag_starts(text + strcspn(text, "\n") + 1, "0") || strstr(text + strcspn(text, "\n"), "\t\t")) ag_fail(g, AGIT_ERR_UNSUPPORTED, "only one branch can be pulled at a time");
    ag_rev_must(g, ag_str(g, "%H", &id), AGIT_COMMIT, &id);
    had = ag_ref(g, "HEAD", &old, 0);
    if (had && ag_is_ancestor(g, &id, &old)) {
        if (g->rt->json) ag_json_all(g, "pull", ",\"result\":\"up-to-date\",\"commit\":\"%H\"", &old);
        else if (!g->rt->quiet) ag_out(g, "Already up to date.\n");
        return;
    }
    if (had && !ag_is_ancestor(g, &old, &id)) {
        size_t ahead, behind;
        ag_ahead_behind(g, &old, &id, &ahead, &behind);
        ag_fail(g, AGIT_ERR_CONFLICT, "the branches have diverged: %L commits here, %L there; this version only pulls when it is a fast-forward", (uint64_t)ahead, (uint64_t)behind);
    }
    ix = ag_index_read(g, 1);
    ag_peel(g, &id, AGIT_TREE, &to);
    if (had) ag_peel(g, &old, AGIT_TREE, &from), ag_checkout(g, ix, &from, &to, 0);
    else ag_checkout(g, ix, 0, &to, 0);
    ag_index_write(g, ix);
    if (had) ag_ref_set(g, "ORIG_HEAD", &old, 0, 0);
    ag_ref_set(g, "HEAD", &id, had ? &old : &zero, had ? "pull: Fast-forward" : "initial pull");
    if (g->rt->json) {
        ag_json_begin(g, "pull", ",\"result\":\"%s\",\"old\":%i,\"commit\":\"%H\"", had ? "fast-forward" : "new", had ? &old : 0, &id);
        ag_json_end(g, "");
    } else if (had && !g->rt->quiet) {
        ag_out(g, "Updating %a..%a\nFast-forward\n", &old, &id);
        ag_print_summary(g, &from, &to, 1);
    }
}

/* ------------------------------------------------------------------ push */

static ag_pushed *add_push(agit *g, ag_pushed **p, size_t *n, size_t *cap, char *ref, const agit_oid *id, char *src, int force) {
    ag_pushed *x;
    size_t i;
    if (!ag_ref_ok(ref, 0) || !ag_starts(ref, "refs/")) ag_fail(g, AGIT_ERR_ARG, "'%s' is not a valid name of a ref", ref);
    for (i = 0; i < *n; i++)
        if (!strcmp((*p)[i].ref, ref)) {
            if (!ag_oid_eq(&(*p)[i].id, id)) ag_fail(g, AGIT_ERR_ARG, "two different things are to be pushed to '%s'", ref);
            return &(*p)[i];
        }
    AG_ROOM(g, *p, *n, *cap, ag_pushed);
    x = &(*p)[(*n)++];
    memset(x, 0, sizeof *x);
    x->ref = ref, x->id = *id, x->src = src, x->force = force;
    return x;
}

static void push_spec(agit *g, const ag_remote *r, ag_pushed **p, size_t *n, size_t *cap, const char *spec, int force) {
    const char *s = spec, *colon;
    char *src, *dst, *full = 0;
    agit_oid id;
    size_t i, k = 0;
    if (*s == '+') force = 1, s++;
    colon = strchr(s, ':');
    if (!*s) ag_fail(g, AGIT_ERR_ARG, "'%s' names nothing to push", spec);
    if (strchr(s, '*')) {
        ag_ref_ent *a = ag_refs(g, "refs/", &k);
        const char *pat = colon ? s : ag_str(g, "%s:%s", s, s);
        for (i = 0; i < k; i++) {
            dst = a[i].sym ? 0 : ag_refspec_map(g, pat, a[i].name);
            if (dst) add_push(g, p, n, cap, dst, &a[i].id, a[i].name, force);
        }
        return;
    }
    src = colon ? ag_strndup(g, s, (size_t)(colon - s)) : ag_strdup(g, s);
    dst = colon ? ag_strdup(g, colon + 1) : 0;
    if (colon && !*dst) {
        if (*src) ag_fail(g, AGIT_ERR_ARG, "'%s': where to?", spec);
        for (i = 0; i < r->n_refs; i++) /* ":" the branches that both have */
            if (ag_starts(r->refs[i].name, "refs/heads/") && ag_ref(g, r->refs[i].name, &id, 0)) add_push(g, p, n, cap, r->refs[i].name, &id, r->refs[i].name, force);
        return;
    }
    if (!*src) {
        const ag_rref *x = ag_starts(dst, "refs/") ? ag_rref_get(r, dst) : remote_dwim(g, r, dst);
        if (!x) ag_fail(g, AGIT_ERR_NOTFOUND, "the remote has no ref '%s' to delete", dst);
        add_push(g, p, n, cap, x->name, &zero, 0, force);
        return;
    }
    if (!ag_dwim(g, src, &id, &full) && !ag_rev(g, src, &id)) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no '%s' here to push", src);
    if (full && !strcmp(full, "HEAD")) {
        char *b = ag_symref(g, "HEAD");
        if (b) full = b;
        else full = 0;
    }
    if (!dst) {
        if (!full) ag_fail(g, AGIT_ERR_ARG, "'%s' is not a branch or tag: say where it goes, as in %s:refs/heads/NAME", src, src);
        dst = full;
    } else if (!ag_starts(dst, "refs/")) {
        const ag_rref *x = remote_dwim(g, r, dst);
        uint64_t size;
        if (x && strcmp(x->name, "HEAD")) dst = x->name;
        else if (full && (ag_starts(full, "refs/heads/") || ag_starts(full, "refs/tags/"))) dst = ag_str(g, "%S%s", full, full[5] == 'h' ? (size_t)11 : (size_t)10, dst);
        else if (!full && ag_header(g, &id, &size) == AGIT_COMMIT) dst = ag_str(g, "refs/heads/%s", dst);
        else ag_fail(g, AGIT_ERR_ARG, "'%s' could be a branch or a tag: give its full name, refs/heads/%s or refs/tags/%s", dst, dst, dst);
    }
    add_push(g, p, n, cap, dst, &id, full, force);
}

static void push_default(agit *g, ag_remote *r, ag_pushed **p, size_t *n, size_t *cap, int force, int set_up) {
    char *branch = current_branch(g), *remote = 0, *merge = 0;
    const char *how = ag_get(g, "push.default");
    list conf;
    agit_oid id;
    size_t i;
    memset(&conf, 0, sizeof conf);
    if (r->name) ag_get_each(g, ag_str(g, "remote.%s.push", r->name), AG_ANY, add_value, &conf);
    for (i = 0; i < conf.n; i++) push_spec(g, r, p, n, cap, conf.a[i], force);
    if (conf.n) return;
    if (how && !strcmp(how, "nothing")) ag_fail(g, AGIT_ERR_ARG, "push.default is 'nothing': say what to push");
    if (how && !strcmp(how, "matching")) {
        push_spec(g, r, p, n, cap, ":", force);
        return;
    }
    if (!branch) ag_fail(g, AGIT_ERR_ARG, "HEAD is detached: say what to push, as in HEAD:refs/heads/NAME");
    if (!ag_ref(g, "HEAD", &id, 0)) ag_fail(g, AGIT_ERR_NOTFOUND, "the branch '%s' has no commit yet", branch);
    ag_upstream(g, branch, &remote, &merge);
    if (!(how && !strcmp(how, "current")) && !set_up && !ag_get_bool(g, "push.autosetupremote", 0) && r->name && !strcmp(r->name, default_remote(g, 0))) {
        if (!merge) ag_fail(g, AGIT_ERR_ARG, "the branch '%s' has no upstream; push it with: push -u %s %s", branch, r->name, branch);
        if (how && !strcmp(how, "upstream")) {
            add_push(g, p, n, cap, merge, &id, ag_str(g, "refs/heads/%s", branch), force);
            return;
        }
        if (strcmp(ag_short_ref(merge), branch))
            ag_fail(g, AGIT_ERR_ARG, "the upstream of '%s' has another name, '%s'; say which one is meant: push %s HEAD:%s", branch, merge, r->name, ag_short_ref(merge));
    }
    add_push(g, p, n, cap, ag_str(g, "refs/heads/%s", branch), &id, ag_str(g, "refs/heads/%s", branch), force);
}

static char *tracking(agit *g, const ag_remote *r, const char *ref) { /* refs/remotes/origin/main for refs/heads/main */
    list conf;
    size_t i;
    char *to = 0;
    memset(&conf, 0, sizeof conf);
    if (r->name) ag_get_each(g, ag_str(g, "remote.%s.fetch", r->name), AG_ANY, add_value, &conf);
    for (i = 0; i < conf.n && !to; i++) to = ag_refspec_map(g, conf.a[i], ref);
    return to && ag_starts(to, "refs/remotes/") ? to : 0;
}

/* is this push allowed as it is? x->error says why not */
static void check_push(agit *g, const ag_remote *r, ag_pushed *x, const list *leases, int lease_all) {
    const ag_rref *now = ag_rref_get(r, x->ref);
    uint64_t size;
    size_t i;
    x->old = now ? now->id : zero;
    if (ag_oid_eq(&x->old, &x->id)) {
        x->skip = 1;
        return;
    }
    for (i = 0; i < leases->n + (lease_all != 0); i++) {
        const char *s = i < leases->n ? leases->a[i] : 0, *colon = s ? strchr(s, ':') : 0;
        const size_t k = colon ? (size_t)(colon - s) : s ? strlen(s) : 0;
        agit_oid expect = zero;
        char *t;
        if (s && (strncmp(s, ag_short_ref(x->ref), k) || ag_short_ref(x->ref)[k]) && (strncmp(s, x->ref, k) || x->ref[k])) continue;
        if (colon && colon[1]) ag_rev_must(g, colon + 1, 0, &expect);
        else if (!colon && (!(t = tracking(g, r, x->ref)) || !ag_ref(g, t, &expect, 0))) {
            x->error = ag_strdup(g, "stale info: nothing is known here about it");
            return;
        }
        if (!ag_oid_eq(&expect, &x->old)) x->error = ag_strdup(g, "stale info: somebody else has pushed");
        else x->force = 1;
        return;
    }
    if (x->force || !now || ag_oid_zero(&x->id)) return;
    if (ag_starts(x->ref, "refs/tags/")) x->error = ag_strdup(g, "already exists");
    else if (!ag_header(g, &x->old, &size)) x->error = ag_strdup(g, "fetch first");
    else if (ag_header(g, &x->old, &size) != AGIT_COMMIT || ag_header(g, &x->id, &size) != AGIT_COMMIT || !ag_is_ancestor(g, &x->old, &x->id))
        x->error = ag_strdup(g, "non-fast-forward");
}

static void push_local(agit *g, ag_remote *r, ag_pushed *p, size_t n, const agit_oid *ids, size_t n_ids) {
    agit *o = r->local;
    ag_fetch_in in;
    size_t i;
    const char *deny = ag_get(o, "receive.denycurrentbranch"), *head = ag_symref(o, "HEAD");
    memset(&in, 0, sizeof in);
    for (i = 0; i < n; i++) {
        if (p[i].skip || p[i].error || !o->work || !head || strcmp(head, p[i].ref)) continue;
        if (!deny || (ag_icmp(deny, "ignore") && ag_icmp(deny, "warn") && ag_bool(deny) != 0)) p[i].error = ag_strdup(g, "branch is currently checked out");
    }
    if (n_ids) copy_objects(g, o, ids, n_ids, 0, &in), in.n_shallow = 0, ag_fetch_done(o, &in);
    for (i = 0; i < n; i++) {
        if (p[i].skip || p[i].error) continue;
        if (ag_oid_zero(&p[i].id) && ag_get_bool(o, "receive.denydeletes", 0)) p[i].error = ag_strdup(g, "deletion prohibited");
        else if (p[i].force && !ag_oid_zero(&p[i].old) && !ag_oid_zero(&p[i].id) && ag_get_bool(o, "receive.denynonfastforwards", 0) && !ag_is_ancestor(o, &p[i].old, &p[i].id))
            p[i].error = ag_strdup(g, "non-fast-forward");
        else if (ag_oid_zero(&p[i].id)) ag_ref_del(o, p[i].ref, &p[i].old);
        else ag_ref_set(o, p[i].ref, &p[i].id, &p[i].old, "push");
    }
}

static void set_upstream(agit *g, const char *branch, const char *remote, const char *merge) {
    char *file = ag_cfg_path(g, 0);
    ag_cfg_set(g, file, ag_str(g, "branch.%s.remote", branch), remote, 1, 0);
    ag_cfg_set(g, file, ag_str(g, "branch.%s.merge", branch), merge, 1, 0);
}

void ag_cmd_push(agit *g, ag_args *a) {
    int opt;
    int force = 0, set_up = 0, tags = 0, all = 0, del = 0, dry = 0, lease_all = 0, first = 1, todo = 0, bad = 0;
    list leases;
    ag_remote *r;
    ag_pushed *p = 0;
    agit_oid *ids = 0;
    size_t n = 0, cap = 0, i, k, n_ids = 0;
    ag_ref_ent *refs;
    memset(&leases, 0, sizeof leases);
    while ((opt = ag_next(g, a, "u=u,set-upstream f=f,force F=force-with-lease t=tags a=all,branches d=d,delete n=n,dry-run "
                                 "!=q,quiet .=v,porcelain,progress,no-verify")) != 0)
        switch (opt) {
        case 'u': set_up = 1; break;
        case 'f': force = 1; break;
        case 'F':
            if (a->val) {
                AG_ROOM(g, leases.a, leases.n, leases.cap, const char *);
                leases.a[leases.n++] = ag_val(g, a);
            } else lease_all = 1;
            break;
        case 't': tags = 1; break;
        case 'a': all = 1; break;
        case 'd': del = 1; break;
        case 'n': dry = 1; break;
        }
    r = ag_remote_open(g, a->n_rest ? a->rest[0] : 0, 1);
    ag_remote_refs(g, r);
    for (i = 1; i < a->n_rest; i++) {
        if (!strcmp(a->rest[i], "tag") && i + 1 < a->n_rest) push_spec(g, r, &p, &n, &cap, ag_str(g, "refs/tags/%s", a->rest[++i]), force);
        else push_spec(g, r, &p, &n, &cap, del ? ag_str(g, ":%s", a->rest[i]) : a->rest[i], force);
    }
    if (all) push_spec(g, r, &p, &n, &cap, "refs/heads/*", force);
    if (tags) push_spec(g, r, &p, &n, &cap, "refs/tags/*", force);
    if (a->n_rest < 2 && !all && !tags) {
        if (del) ag_fail(g, AGIT_ERR_ARG, "--delete needs the names of refs");
        push_default(g, r, &p, &n, &cap, force, set_up);
    }
    for (i = 0; i < n; i++) {
        check_push(g, r, &p[i], &leases, lease_all);
        todo |= !p[i].skip && !p[i].error;
    }
    if (todo && !dry) {
        ids = AG_ARR(g, agit_oid, n + 1);
        for (i = 0; i < n; i++)
            if (!p[i].skip && !p[i].error && !ag_oid_zero(&p[i].id)) ids[n_ids++] = p[i].id;
        if (r->local) push_local(g, r, p, n, ids, n_ids);
#ifndef AGIT_NO_NET
        else {
            ag_wants w;
            agit_oid *have = AG_ARR(g, agit_oid, r->n_refs + 1);
            size_t n_have = 0;
            memset(&w, 0, sizeof w);
            for (i = 0; i < r->n_refs; i++)
                if (ag_has(g, &r->refs[i].id)) have[n_have++] = r->refs[i].id;
            if (n_ids) ag_reach(g, ids, n_ids, have, n_have, 0, &w, 0, 0);
            ag_http_push(g, r, p, n, &w);
        }
#endif
    }
    if (g->rt->json) ag_json_begin(g, "push", ",\"remote\":%j,\"refs\":[", r->name ? r->name : ag_url_clean(g, r->url));
    refs = ag_refs(g, "refs/remotes/", &k);
    (void)refs;
    for (i = 0; i < n; i++) {
        ag_pushed *x = &p[i];
        const int gone = ag_oid_zero(&x->id), fresh = ag_oid_zero(&x->old);
        const char *from = x->src ? x->src : gone ? "" : ag_str(g, "%a", &x->id), *what, *result;
        uint64_t size;
        char *t = tracking(g, r, x->ref);
        int forced = 0;
        if (!x->error && !x->skip && !gone && !fresh) forced = !ag_header(g, &x->old, &size) || !ag_is_ancestor(g, &x->old, &x->id);
        what = x->error ? "[rejected]" : gone ? "[deleted]" : fresh ? ag_starts(x->ref, "refs/tags/") ? "[new tag]" : "[new branch]" : ag_str(g, forced ? "%a...%a" : "%a..%a", &x->old, &x->id);
        result = x->error ? "rejected" : x->skip ? "up-to-date" : gone ? "deleted" : fresh ? "new" : forced ? "forced" : "fast-forward";
        if (x->error) bad = 1;
        if (!x->skip) say_update(g, r, &first, x->error ? '!' : gone ? '-' : fresh ? '*' : forced ? '+' : ' ', what, from, x->ref, x->error ? x->error : forced ? "forced update" : 0);
        if (!x->error && !dry && t) {
            agit_oid old;
            const int had = ag_ref(g, t, &old, 0);
            if (gone && had) ag_ref_del(g, t, 0);
            else if (!gone && (!had || !ag_oid_eq(&old, &x->id))) ag_ref_set(g, t, &x->id, 0, "update by push");
        }
        if (!x->error && !dry && !gone && (set_up || (ag_get_bool(g, "push.autosetupremote", 0) && a->n_rest < 2)) && x->src && ag_starts(x->src, "refs/heads/") &&
            ag_starts(x->ref, "refs/heads/")) {
            set_upstream(g, x->src + 11, r->as, x->ref);
            if (!g->rt->json && !g->rt->quiet) ag_out(g, "branch '%s' set up to track '%s'.\n", x->src + 11, t ? ag_short_ref(t) : x->ref);
        }
        if (g->rt->json) {
            ag_out(g, &",{\"ref\":%j,\"old\":%i,\"new\":%i,\"result\":\"%s\""[!i], x->ref, fresh ? 0 : &x->old, gone ? 0 : &x->id, result);
            if (x->error) ag_out(g, ",\"error\":%j", x->error);
            ag_out(g, "}");
        }
    }
    if (g->rt->json) ag_json_end(g, "]");
    else if (!todo && !bad) ag_note(g, "Everything up-to-date");
    if (bad) {
        ag_note(g, "error: some refs were not pushed to '%s'", ag_url_clean(g, r->url));
        g->rt->status = 1;
    }
}

/* ------------------------------------------------------------------ ls-remote, remote */

void ag_cmd_ls_remote(agit *g, ag_args *a) {
    int opt;
    int heads = 0, tags = 0, only = 0, syms = 0, comma = 0, any = 0, code = 0, k;
    size_t i, j;
    ag_remote *r;
    while ((opt = ag_next(g, a, "h=heads,branches,h t=tags,t r=refs s=symref e=exit-code !=q,quiet")) != 0)
        switch (opt) {
        case 'h': heads = 1; break;
        case 't': tags = 1; break;
        case 'r': only = 1; break;
        case 's': syms = 1; break;
        case 'e': code = 1; break;
        }
    r = ag_remote_open(g, a->n_rest ? a->rest[0] : 0, 0);
    r->all = !heads && !tags;
    ag_remote_refs(g, r);
    if (g->rt->json) ag_json_begin(g, "ls-remote", ",\"url\":%j,\"refs\":[", ag_url_clean(g, r->url));
    else if (!a->n_rest) ag_note(g, "From %s", ag_url_clean(g, r->url));
    for (i = 0; i < r->n_refs; i++) {
        const ag_rref *x = &r->refs[i];
        int hit = a->n_rest < 2;
        if (ag_oid_zero(&x->id) || ((heads || tags) && !(heads && ag_starts(x->name, "refs/heads/")) && !(tags && ag_starts(x->name, "refs/tags/")))) continue;
        if (only && !ag_starts(x->name, "refs/")) continue;
        for (j = 1; j < a->n_rest && !hit; j++) hit = ag_glob(ag_str(g, "*/%s", a->rest[j]), ag_str(g, "/%s", x->name), 0, 0);
        if (!hit) continue;
        any = 1;
        if (g->rt->json) {
            ag_out(g, &",{\"ref\":%j,\"id\":\"%H\""[!comma], x->name, &x->id);
            if (x->sym) ag_out(g, ",\"symref\":%j", x->sym);
            if (x->has_peeled) ag_out(g, ",\"peeled\":\"%H\"", &x->peeled);
            ag_out(g, "}");
            comma = 1;
            continue;
        }
        for (k = 0; k < 1 + (x->has_peeled && !only); k++) {
            if (!k && syms && x->sym) ag_out(g, "ref: %s\t%s\n", x->sym, x->name);
            ag_out(g, k ? "%H\t%s^{}\n" : "%H\t%s\n", k ? &x->peeled : &x->id, x->name);
        }
    }
    if (g->rt->json) ag_json_end(g, "]");
    if (code && !any) g->rt->status = 1;
}

static void check_remote_name(agit *g, const char *name) {
    if (!ag_ref_ok(ag_str(g, "refs/remotes/%s/x", name), 0) || *name == '-') ag_fail(g, AGIT_ERR_ARG, "'%s' is not a valid name of a remote", name);
}

static const char *for_disk(agit *g, const char *url) { /* no password is written, not even one that stands where the user name belongs */
    const char *s = ag_url_clean(g, url);
    if (strcmp(s, url)) ag_note(g, "warning: the user name and password in the URL are not written to .git/config");
    return s;
}

void ag_cmd_remote(agit *g, ag_args *a) {
    int opt;
    const char *what, *name;
    int verbose = 0, push = 0, fetch = 0, comma = 0;
    size_t i, k;
    char *file, *key;
    while ((opt = ag_next(g, a, "v=v,verbose p=push f=f,fetch .=all")) != 0)
        switch (opt) {
        case 'v': verbose = 1; break;
        case 'p': push = 1; break;
        case 'f': fetch = 1; break;
        }
    what = a->n_rest ? a->rest[0] : 0;
    if (!what) {
        const list l = remotes(g);
        if (g->rt->json) ag_json_begin(g, "remote", ",\"remotes\":[");
        for (i = 0; i < l.n; i++) {
            const char *url = ag_get(g, ag_str(g, "remote.%s.url", l.a[i])), *pushed = ag_get(g, ag_str(g, "remote.%s.pushurl", l.a[i]));
            char *in = rewritten(g, url, 0), *out = pushed ? rewritten(g, pushed, 0) : rewritten(g, url, 1);
            if (g->rt->json) { /* for programs that keep what they read: no password */
                ag_out(g, &",{\"name\":%j,\"fetch\":%j,\"push\":%j}"[!comma], l.a[i], ag_url_clean(g, in), ag_url_clean(g, out));
                comma = 1;
            } else if (verbose) ag_out(g, "%s\t%s (fetch)\n%s\t%s (push)\n", l.a[i], ag_url_clean(g, in), l.a[i], ag_url_clean(g, out));
            else ag_out(g, "%s\n", l.a[i]);
        }
        if (g->rt->json) ag_json_end(g, "]");
        return;
    }
    if (a->n_rest < 2) ag_fail(g, AGIT_ERR_ARG, "remote %s: the name of a remote is missing", what);
    name = a->rest[1], file = ag_cfg_path(g, 0), key = ag_str(g, "remote.%s.url", name);
    if (!strcmp(what, "add")) {
        if (a->n_rest != 3) ag_fail(g, AGIT_ERR_ARG, "remote add needs a name and a URL");
        check_remote_name(g, name);
        if (ag_get(g, key)) ag_fail(g, AGIT_ERR_EXISTS, "there is a remote '%s' already", name);
        ag_cfg_set(g, file, key, for_disk(g, a->rest[2]), 1, 0);
        ag_cfg_set(g, file, ag_str(g, "remote.%s.fetch", name), ag_str(g, "+refs/heads/*:refs/remotes/%s/*", name), 1, 0);
        if (fetch) ag_fetch_run(g, ag_remote_open(g, name, 0), 0, 0, 0, 0, 0, ag_str(g, "fetch %s", name));
    } else {
        if (!ag_get(g, key)) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no remote '%s'", name);
        if (!strcmp(what, "remove") || !strcmp(what, "rm")) {
            ag_ref_ent *refs = ag_refs(g, ag_str(g, "refs/remotes/%s/", name), &k), *heads;
            size_t n = 0;
            ag_cfg_section(g, file, ag_str(g, "remote.%s", name), 0);
            for (i = 0; i < k; i++) ag_ref_del(g, refs[i].name, 0);
            heads = ag_refs(g, "refs/heads/", &n);
            for (i = 0; i < n; i++) { /* branches that were set up to track one of it */
                char *b = ag_str(g, "branch.%s.remote", heads[i].name + 11);
                const char *v = ag_get(g, b);
                if (!v || strcmp(v, name)) continue;
                ag_cfg_set(g, file, b, 0, 1, 0);
                ag_cfg_set(g, file, ag_str(g, "branch.%s.merge", heads[i].name + 11), 0, 1, 0);
            }
        } else if (!strcmp(what, "get-url")) {
            const char *v = push ? ag_get(g, ag_str(g, "remote.%s.pushurl", name)) : 0;
            char *url = v ? rewritten(g, v, 0) : rewritten(g, ag_get(g, key), push);
            if (g->rt->json) ag_json_all(g, "remote", ",\"name\":%j,\"url\":%j", name, ag_url_clean(g, url));
            else ag_out(g, "%s\n", ag_url_clean(g, url));
            return;
        } else if (!strcmp(what, "set-url")) {
            if (a->n_rest != 3) ag_fail(g, AGIT_ERR_ARG, "remote set-url needs a name and a URL");
            ag_cfg_set(g, file, push ? ag_str(g, "remote.%s.pushurl", name) : key, for_disk(g, a->rest[2]), 1, 0);
        } else ag_fail(g, AGIT_ERR_ARG, "remote %s: only add, remove, get-url and set-url are known", what);
    }
    if (g->rt->json) ag_json_all(g, "remote", ",\"name\":%j", name);
}

/* ------------------------------------------------------------------ clone */

typedef struct cloning {
    ag_args *a;
    const char *url, *branch, *origin;
    char *root;
    int bare, depth, no_checkout, single, tags;
} cloning;

static void do_clone(agit *g, void *arg) {
    const cloning *c = (const cloning *)arg;
    ag_remote *r;
    int again;
    char *dir, *file, *url = ag_url_clean(g, c->url), *path, *msg, *head = 0;
    const ag_rref *h, *b = 0;
    ag_ref_ent *put;
    agit_oid *ids = 0, tip = zero;
    size_t n = 0, cap = 0, i, k = 0;
    ag_map seen;
    const char *tracked = c->bare ? "refs/heads/" : ag_str(g, "refs/remotes/%s/", c->origin);
    memset(&seen, 0, sizeof seen);
    path = file_path(g, c->url);
    if (path && !ag_starts(c->url, "file://")) url = ag_abs(g, path);
    r = ag_remote_open(g, path ? url : c->url, 0); /* before anything is made: relative to here, and it must exist */
    dir = ag_init_repo(g, c->root, 0, c->bare, &again);
    if (again) ag_fail(g, AGIT_ERR_EXISTS, "'%s' is a repository already", c->root);
    ag_repo_open(g, dir, 0);
    file = ag_cfg_path(g, 0);
    ag_cfg_set(g, file, ag_str(g, "remote.%s.url", c->origin), url, 1, 0);
    msg = ag_str(g, "clone: from %s", url);
    r->all = 0;
    ag_remote_refs(g, r);
    h = ag_rref_get(r, "HEAD");
    if (c->branch) {
        b = ag_rref_get(r, ag_str(g, "refs/heads/%s", c->branch));
        if (!b) b = ag_rref_get(r, ag_str(g, "refs/tags/%s", c->branch));
        if (!b) ag_fail(g, AGIT_ERR_NOTFOUND, "the remote has no branch or tag '%s'", c->branch);
    } else if (h && h->sym) {
        b = ag_rref_get(r, h->sym);
        head = h->sym;
    } else if (h) { /* a server that does not say which branch it is, or a detached HEAD */
        b = ag_rref_get(r, "refs/heads/main");
        if (!b || !ag_oid_eq(&b->id, &h->id)) b = ag_rref_get(r, "refs/heads/master");
        if (b && !ag_oid_eq(&b->id, &h->id)) b = 0;
        if (!b) b = h;
    }
    if (b && ag_oid_zero(&b->id)) b = 0;
    if (b) tip = b->id, head = b->name;
    if (!c->bare) {
        if (c->single && b && ag_starts(b->name, "refs/heads/"))
            ag_cfg_set(g, file, ag_str(g, "remote.%s.fetch", c->origin), ag_str(g, "+%s:%s%s", b->name, tracked, b->name + 11), 1, 0);
        else ag_cfg_set(g, file, ag_str(g, "remote.%s.fetch", c->origin), ag_str(g, "+refs/heads/*:%s*", tracked), 1, 0);
    }
    if (c->tags < 0) ag_cfg_set(g, file, ag_str(g, "remote.%s.tagopt", c->origin), "--no-tags", 1, 0);
    put = (ag_ref_ent *)ag_zalloc(g, ag_mul(g, r->n_refs + 1, sizeof *put));
    for (i = 0; i < r->n_refs; i++) {
        const ag_rref *x = &r->refs[i];
        const int is_head = ag_starts(x->name, "refs/heads/"), is_tag = ag_starts(x->name, "refs/tags/");
        if (ag_oid_zero(&x->id) || (!is_head && !is_tag) || (is_tag && c->tags < 0 && x != b) || (c->single && x != b)) continue;
        put[k].name = is_head ? ag_str(g, "%s%s", tracked, x->name + 11) : x->name;
        put[k].id = x->id;
        k++;
        want(g, &seen, &ids, &n, &cap, &x->id, 1);
    }
    if (b) want(g, &seen, &ids, &n, &cap, &tip, 1);
    transfer(g, r, ids, n, c->depth, c->single && c->tags >= 0);
    for (i = 0; c->single && c->tags >= 0 && i < r->n_refs; i++) { /* tags of what has come */
        const ag_rref *x = &r->refs[i];
        if (!ag_starts(x->name, "refs/tags/") || x == b || !ag_has(g, &x->id) || (x->has_peeled && !ag_has(g, &x->peeled))) continue;
        put[k].name = x->name, put[k].id = x->id;
        k++;
    }
    if (k) ag_packed_add(g, put, k);
    if (!b) {
        ag_note(g, "warning: the repository is empty");
        if (head) ag_symref_set(g, "HEAD", head, 0);
        if (head && !c->bare && ag_starts(head, "refs/heads/")) set_upstream(g, head + 11, c->origin, head);
        return;
    }
    if (!c->bare && h && h->sym && ag_starts(h->sym, "refs/heads/") && !c->single)
        ag_symref_set(g, ag_str(g, "%sHEAD", tracked), ag_str(g, "%s%s", tracked, h->sym + 11), msg);
    ag_rev_must(g, ag_str(g, "%H", &tip), AGIT_COMMIT, &tip);
    if (ag_starts(b->name, "refs/heads/")) {
        ag_symref_set(g, "HEAD", b->name, 0);
        if (!c->bare) {
            set_upstream(g, b->name + 11, c->origin, b->name);
            ag_ref_set(g, "HEAD", &tip, 0, msg);
        }
    } else ag_head_detach(g, &tip, msg);
    if (!c->bare && !c->no_checkout) {
        ag_index *ix = ag_index_read(g, 1);
        agit_oid tree;
        ag_peel(g, &tip, AGIT_TREE, &tree);
        ag_checkout(g, ix, 0, &tree, 0);
        ag_index_write(g, ix);
    }
}

void ag_cmd_clone(agit *g, ag_args *a) {
    cloning c;
    int opt;
    char *s;
    size_t n = 0;
    ag_stat st;
    ag_name *in;
    int code, there;
    memset(&c, 0, sizeof c);
    c.origin = "origin", c.single = -1;
    while ((opt = ag_next(g, a, "b=b,branch o=o,origin d=depth B=bare n=n,no-checkout s=single-branch S=no-single-branch "
                                 "T=no-tags !=q,quiet .=v,no-hardlinks,no-local,progress")) != 0)
        switch (opt) {
        case 'b': c.branch = ag_val(g, a); break;
        case 'o': c.origin = ag_val(g, a), check_remote_name(g, c.origin); break;
        case 'd': c.depth = depth_of(g, a); break;
        case 'B': c.bare = 1; break;
        case 'n': c.no_checkout = 1; break;
        case 's': c.single = 1; break;
        case 'S': c.single = 0; break;
        case 'T': c.tags = -1; break;
        }
    if (c.single < 0) c.single = c.depth > 0;
    if (a->n_rest < 1 || a->n_rest > 2) ag_fail(g, AGIT_ERR_ARG, "clone needs a URL or path, and may have a directory");
    c.url = a->rest[0];
    if (a->n_rest == 2) s = ag_strdup(g, a->rest[1]);
    else {
        char *e;
        s = ag_url_clean(g, c.url);
        while (strlen(s) > 1 && strchr("/\\", s[strlen(s) - 1])) s[strlen(s) - 1] = 0;
        if (ag_ends(s, "/.git")) s[strlen(s) - 5] = 0;
        if (ag_ends(s, ".git")) s[strlen(s) - 4] = 0;
        for (e = s + strlen(s); e > s && !strchr("/\\:", e[-1]); e--) {}
        s = c.bare ? ag_str(g, "%s.git", e) : e;
        if (!*s || !ag_name_ok(g, s, strlen(s), 1)) ag_fail(g, AGIT_ERR_ARG, "give the clone a directory: '%s' has no usable name", ag_url_clean(g, c.url));
    }
    c.root = ag_abs_new(g, s);
    there = ag_lstat(g, c.root, &st) != AG_NONE;
    in = ag_list(g, c.root, &n);
    if (there && (!in || n)) ag_fail(g, AGIT_ERR_EXISTS, "'%s' exists and is not an empty directory", c.root);
    ag_note(g, c.bare ? "Cloning into bare repository '%s'..." : "Cloning into '%s'...", s);
    s = c.bare ? c.root : ag_str(g, "%s/.git", c.root);
    if (!there) ag_mkdirs(g, c.root);
    g->rt->junk_root = there ? 0 : c.root;
    g->rt->junk = s;
    code = ag_try(g, do_clone, &c, 1);
    g->rt->junk = 0;
    if (code) { /* nothing is left of a clone that failed */
        char msg[sizeof g->rt->msg];
        const int stopped = g->rt->cancel;
        g->rt->cancel = 0;
        memcpy(msg, g->rt->msg, sizeof msg);
        ag_repo_close(g);
        in = ag_list(g, c.root, &n);
        while (n--) {
            char *p = ag_in(g, c.root, in[n].name);
            if (in[n].kind == AG_DIR) ag_rmtree(g, p);
            else ag_unlink(g, p);
        }
        if (!there) ag_rmdir(g, c.root);
        memcpy(g->rt->msg, msg, sizeof msg);
        g->rt->cancel = stopped;
        ag_rethrow(g, code);
    }
    if (g->rt->json) {
        agit_oid id;
        const int had = ag_ref(g, "HEAD", &id, 0);
        ag_json_begin(g, "clone", ",\"path\":%j,\"branch\":%j,\"commit\":%i", c.root, current_branch(g), had ? &id : 0);
        ag_json_end(g, "");
    }
}
