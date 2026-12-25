/*
 * agit_repo.c - finding, opening and making repositories, and the functions of acuens_git.h that work
 * with one.
 */
#include "agit_internal.h"

/* ------------------------------------------------------------------ opening */

/* nothing in a .git directory is a link: what path has below the first one, or below top. With another top x.git is one, too */
static void no_link(agit *g, const char *path, const char *top) {
    size_t n, at = 0;
    for (; n = at + strcspn(path + at, "/"), path[n]; at = n + 1)
        if (ag_is_dotgit(path + at, n - at, 0) || (path != top && n > 4 && ag_is_dotgit(path + n - 4, 4, 0)) || (!ag_icmpn(path, top, n) && !top[n + (top[n] == '/')])) {
            ag_own(g, ag_strndup(g, path, n), path + n + 1);
            return;
        }
}

static char *common_of(agit *g, const char *dir) { /* the .git directory; dir can be what one working tree has of its own */
    char *file = ag_own(g, dir, "commondir"), *s;
    ag_stat st;
    no_link(g, dir, dir);
    if (ag_lstat(g, file, &st) != AG_FILE) return ag_strdup(g, dir);
    s = ag_slurp(g, file, 65536, 0);
    if (!s) ag_damaged(g, file);
    s[strcspn(s, "\r\n")] = 0;
    s = ag_abs(g, ag_join(g, dir, s));
    no_link(g, dir, s), no_link(g, s, dir);
    return s;
}

static int is_git_dir(agit *g, const char *dir) {
    ag_stat st;
    if (ag_lstat(g, ag_str(g, "%s/HEAD", dir), &st) == AG_NONE || st.kind == AG_DIR) return 0;
    dir = common_of(g, dir);
    return ag_isdir(g, ag_str(g, "%s/objects", dir)) && ag_isdir(g, ag_str(g, "%s/refs", dir));
}

/* ".git" of a linked working tree or a submodule is a file: "gitdir: ../.git/worktrees/x" */
static char *git_dir_at(agit *g, const char *path) {
    ag_stat st;
    char *s;
    if (ag_stat_follow(g, path, &st) == AG_DIR) return is_git_dir(g, path) ? ag_strdup(g, path) : 0;
    if (st.kind != AG_FILE || !(s = ag_slurp(g, path, 65536, 0)) || !ag_starts(s, "gitdir: ")) return 0;
    s[strcspn(s, "\r\n")] = 0;
    s = ag_abs(g, ag_join(g, ag_dir_of(g, path), s + 8));
    if (!is_git_dir(g, s)) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' leads to '%s', and there is no repository", path, s);
    return s;
}

static int check_extension(agit *g, void *ctx, const char *key, const char *value) {
    const char *name = key + 11;
    const int64_t version = *(const int64_t *)ctx;
    if (!value) value = "true";
    if (!strcmp(name, "noop") || !strcmp(name, "worktreeconfig") || !strcmp(name, "preciousobjects") || !strcmp(name, "relativeworktrees")) return 0;
    if ((!strcmp(name, "objectformat") && !ag_icmp(value, "sha1")) || (!strcmp(name, "refstorage") && !ag_icmp(value, "files"))) return 0;
    if (version < 1 && strcmp(name, "partialclone")) return 0;
    ag_fail(g, AGIT_ERR_UNSUPPORTED, "the repository uses the extension %s=%s, which this version does not support", name, value);
}

static char *kept(agit *g, char *s) {
    ag_keep(g, s);
    return s;
}

typedef struct opening {
    agit next;
    const char *dir, *work;
} opening;

static void assemble(agit *old, void *arg) {
    opening *o = (opening *)arg;
    agit *g = &o->next;
    const char *dir = o->dir, *work = o->work, *v;
    int64_t version;
    (void)old;
    g->dir = kept(g, ag_strdup(g, dir));
    g->common = kept(g, common_of(g, dir));
    ag_cfg_load(g);
    version = ag_get_int(g, "core.repositoryformatversion", 0);
    if (version < 0 || version > 1) ag_fail(g, AGIT_ERR_UNSUPPORTED, "the repository has the format version %l", version);
    ag_get_each(g, "extensions.", AG_LOCAL, check_extension, &version);
    v = ag_get(g, "core.worktree");
    if (!work && v) work = ag_abs(g, ag_join(g, dir, v));
    if (!work && !ag_get_bool(g, "core.bare", !ag_ends(dir, "/.git")) && ag_ends(dir, "/.git")) work = strlen(dir) > 5 ? ag_strndup(g, dir, strlen(dir) - 5) : "/";
    if (work && ag_ends(work, ":")) work = ag_str(g, "%s/", work); /* the root of a drive */
    g->work = work ? kept(g, ag_strdup(g, work)) : 0;
    g->prefix = kept(g, ag_strdup(g, ""));
    g->precious = ag_get_bool(g, "extensions.preciousobjects", 0);
    g->protect_ntfs = ag_get_bool(g, "core.protectntfs", 1);
    g->icase = ag_get_bool(g, "core.ignorecase", 0);
    g->symlinks = ag_get_bool(g, "core.symlinks", 1);
    g->filemode = !AG_WIN && ag_get_bool(g, "core.filemode", 1);
    g->quotepath = ag_get_bool(g, "core.quotepath", 1);
    ag_odb_open(g);
}

/* all of it or nothing: after a failure g is what it was before */
void ag_repo_open(agit *g, const char *dir, const char *work) {
    opening o;
    int code;
    memset(&o, 0, sizeof o);
    o.next.rt = g->rt, o.next.own_rt = g->own_rt, o.dir = dir, o.work = work;
    code = ag_try(g, assemble, &o, 0);
    if (code) {
        ag_repo_close(&o.next);
        ag_rethrow(g, code);
    }
    ag_repo_close(g);
    *g = o.next;
}

void ag_repo_close(agit *g) {
    agit empty = {0};
    size_t i;
    ag_refs_free(g);
    ag_odb_free(g);
    ag_cfg_free(g);
    ag_shallow_free(g);
    if (g->commits) {
        for (i = 0; i < g->commits->n; i++) ag_free(g->commits->a[i]->parents), ag_free(g->commits->a[i]);
        ag_map_free(&g->commits->map);
        ag_free(g->commits->a), ag_free(g->commits);
    }
    ag_free(g->dir), ag_free(g->common), ag_free(g->work), ag_free(g->prefix);
    empty.rt = g->rt, empty.own_rt = g->own_rt;
    *g = empty; /* bad_refs, precious and the like too: nothing of it is true of the next one */
}

static void drop_other(ag_rt *rt, void *p) {
    (void)rt;
    ag_repo_close((agit *)p);
}

agit *ag_repo_other(agit *g) {
    agit *o = (agit *)ag_zalloc_drop(g, sizeof *o, drop_other);
    o->rt = g->rt;
    return o;
}

int ag_repo_try(agit *g, const char *path) {
    static const char forms[] = "%s/.git\0%s\0%s.git/.git\0%s.git\0";
    const char *form;
    char *p = ag_abs(g, path);
    AG_EACH(form, forms) {
        char *d = git_dir_at(g, ag_str(g, form, p));
        if (!d) continue;
        ag_repo_open(g, d, form == forms && !ag_ends(d, "/.git") ? p : 0);
        return 1;
    }
    return 0;
}

static void set_prefix(agit *g, const char *at) {
    size_t n;
    if (!g->work) return;
    n = strlen(g->work);
    if (ag_ends(g->work, "/")) n--;
    if (strlen(at) <= n + 1 || (AG_WIN ? ag_icmpn(at, g->work, n) : strncmp(at, g->work, n)) || at[n] != '/') return;
    ag_free(g->prefix);
    g->prefix = kept(g, ag_str(g, "%s/", at + n + 1));
}

/* GIT_CEILING_DIRECTORIES: the length of the longest of them that is above at; it and what is above it is not looked at */
static size_t ceiling(agit *g, const char *at) {
    const char *s = ag_getenv(g, "GIT_CEILING_DIRECTORIES");
    size_t best = 0;
    while (s && *s) {
        const size_t n = strcspn(s, AG_WIN ? ";" : ":");
        if (n) {
            const char *dir = ag_abs(g, ag_strndup(g, s, n));
            const size_t k = strlen(dir) - (size_t)ag_ends(dir, "/");
            if (k >= best && !(AG_WIN ? ag_icmpn : strncmp)(at, dir, k) && at[k] == '/' && at[k + 1]) best = k + 1;
        }
        s += n + (s[n] != 0);
    }
    return best;
}

void ag_find_repo(agit *g, const char *start) {
    char *at = ag_abs(g, start ? start : "."), *up, *d, *work = 0;
    const char *e = g->rt->git_dir ? g->rt->git_dir : ag_getenv(g, "GIT_DIR"), *w = g->rt->work_tree ? g->rt->work_tree : ag_getenv(g, "GIT_WORK_TREE");
    size_t top;
    if (w && *w) work = ag_abs(g, ag_join(g, at, w));
    if (e && *e) {
        d = git_dir_at(g, ag_abs(g, ag_join(g, at, e)));
        if (!d) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is not a Git repository", e);
        ag_repo_open(g, d, work);
        if (!work && !g->work && !ag_get(g, "core.bare")) g->work = kept(g, ag_strdup(g, at));
        set_prefix(g, at);
        return;
    }
    for (up = ag_strdup(g, at), top = ceiling(g, at);;) {
        char *slash;
        d = git_dir_at(g, ag_str(g, ag_ends(up, "/") ? "%s.git" : "%s/.git", up));
        if (d) {
            ag_repo_open(g, d, work ? work : ag_ends(d, "/.git") ? 0 : up);
            break;
        }
        if (is_git_dir(g, up)) {
            ag_repo_open(g, up, work);
            break;
        }
        slash = strrchr(up, '/');
        if (!slash || !slash[1] || (size_t)(slash - up) < top) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is not in a Git repository", at);
        if (slash == up || slash[-1] == ':') slash++; /* "/" and "C:/" */
        *slash = 0;
    }
    set_prefix(g, at);
}

void ag_need_work(agit *g) {
    if (!g->work) ag_fail(g, AGIT_ERR_ARG, "this needs a working tree, and the repository is bare");
}

/* ------------------------------------------------------------------ making one */

char *ag_init_repo(agit *g, const char *path, const char *branch, int bare, int *again) {
    char *root = ag_abs_new(g, path), *dir = bare ? root : ag_str(g, ag_ends(root, "/") ? "%s.git" : "%s/.git", root), *name;
    static const char dirs[] = "objects/info\0objects/pack\0refs/heads\0refs/tags\0info\0hooks\0";
    const char *d;
    static const char about[] = "Unnamed repository; edit this file 'description' to name the repository.\n";
    static const char exclude[] = "# patterns of files that are not tracked, for this repository alone\n";
    ag_buf c = {0};
    ag_stat st;
    *again = is_git_dir(g, dir);
    if (*again) return dir;
    if (!g->cfg) ag_cfg_load(g);
    if (!branch) branch = ag_get(g, "init.defaultbranch");
    if (!branch || !*branch) branch = "main";
    name = ag_branch_ref(g, branch);
    AG_EACH(d, dirs) ag_mkdirs(g, ag_own(g, dir, d));
    ag_fmt(g, &c, "[core]\n\trepositoryformatversion = 0\n\tfilemode = %s\n\tbare = %s\n", AG_WIN ? "false" : "true", bare ? "true" : "false");
    if (!bare) ag_puts(g, &c, "\tlogallrefupdates = true\n");
    ag_spit(g, ag_str(g, "%s/description", dir), about, sizeof about - 1);
    ag_spit(g, ag_str(g, "%s/info/exclude", dir), exclude, sizeof exclude - 1);
    name = ag_str(g, "%s/tmp_link", dir);
    if (AG_WIN && !ag_symlink(g, "HEAD", name)) ag_puts(g, &c, "\tsymlinks = false\n");
    ag_unlink(g, name);
    if (ag_lstat(g, ag_str(g, "%s/DeScRiPtIoN", dir), &st) != AG_NONE) ag_puts(g, &c, "\tignorecase = true\n");
    ag_spit(g, ag_str(g, "%s/config", dir), c.p, c.n);
    c.n = 0;
    ag_fmt(g, &c, "ref: refs/heads/%s\n", branch);
    ag_spit(g, ag_str(g, "%s/HEAD", dir), c.p, c.n); /* the last one: only now it is a repository */
    return dir;
}

/* ------------------------------------------------------------------ the functions of the library */

typedef struct request {
    const char *name, *msg;
    const agit_oid *id, *old;
    const void *p;
    size_t n;
    int type;
    agit_oid out;
    uint8_t *data;
    char *text;
    int found;
} request;

void ag_api(agit *g) { g->rt->msg[0] = 0, g->rt->code = 0, g->rt->cancel = 0; }

static int call(agit *g, void (*fn)(agit *g, void *arg), request *r, int need) {
    if (!g) return AGIT_ERR_ARG;
    ag_api(g);
    if (need && !g->dir) {
        static const char text[] = "no repository is open";
        memcpy(g->rt->msg, text, sizeof text);
        return AGIT_ERR_ARG;
    }
    return ag_try(g, fn, r, 1);
}

static void do_open(agit *g, void *arg) { ag_find_repo(g, ((request *)arg)->name); }
int agit_open(agit *g, const char *path) {
    request r;
    int code;
    memset(&r, 0, sizeof r);
    r.name = path;
    code = call(g, do_open, &r, 0);
    if (code && g) ag_repo_close(g);
    return code;
}

static void do_init(agit *g, void *arg) {
    const request *r = (const request *)arg;
    int again;
    char *dir = ag_init_repo(g, r->name ? r->name : ".", r->msg, r->type, &again);
    ag_repo_open(g, dir, 0);
}
int agit_init(agit *g, const char *path, const char *branch, int bare) {
    request r;
    int code;
    memset(&r, 0, sizeof r);
    r.name = path, r.msg = branch, r.type = bare;
    code = call(g, do_init, &r, 0);
    if (code && g) ag_repo_close(g);
    return code;
}

static void do_read(agit *g, void *arg) {
    request *r = (request *)arg;
    ag_obj o;
    ag_get_obj(g, r->id, 0, &o);
    r->type = o.type, r->n = o.n, r->data = (uint8_t *)ag_detach(o.p);
}
int agit_read(agit *g, const agit_oid *id, int *type, uint8_t **data, size_t *n) {
    request r;
    int code;
    if (!id || !data || !n) return AGIT_ERR_ARG;
    memset(&r, 0, sizeof r);
    r.id = id;
    code = call(g, do_read, &r, 1);
    *data = r.data, *n = r.n;
    if (type) *type = r.type;
    return code;
}

static void do_write(agit *g, void *arg) {
    request *r = (request *)arg;
    ag_obj o;
    o.type = r->type, o.p = (uint8_t *)ag_strndup(g, (const char *)r->p, r->n), o.n = r->n;
    if (o.type == AGIT_TREE) ag_tree_check(g, &o); /* no damaged object is made */
    else if (o.type == AGIT_COMMIT) {
        ag_commit c;
        ag_commit_parse(g, &o, &c);
    } else if (o.type == AGIT_TAG) {
        ag_tag t;
        ag_tag_parse(g, &o, &t);
    }
    ag_put_obj(g, r->type, o.p, o.n, &r->out);
}
int agit_write(agit *g, int type, const void *data, size_t n, agit_oid *out) {
    request r;
    int code;
    if ((!data && n) || !out || type < AGIT_COMMIT || type > AGIT_TAG) return AGIT_ERR_ARG;
    memset(&r, 0, sizeof r);
    r.type = type, r.p = data, r.n = n;
    code = call(g, do_write, &r, 1);
    *out = r.out;
    return code;
}

static void do_exists(agit *g, void *arg) {
    uint64_t size;
    ((request *)arg)->found = ag_header(g, ((request *)arg)->id, &size) != 0;
}
int agit_exists(agit *g, const agit_oid *id) {
    request r;
    memset(&r, 0, sizeof r);
    r.id = id;
    return id && call(g, do_exists, &r, 1) == AGIT_OK && r.found;
}

static void do_pack(agit *g, void *arg) {
    request *r = (request *)arg;
    ag_ipack ip;
    ag_ipack_begin(g, &ip);
    ag_ipack_data(g, &ip, r->p, r->n);
    ag_ipack_end(g, &ip, &r->out, 0);
}
int agit_add_pack(agit *g, const void *pack, size_t n, agit_oid *name) {
    request r;
    int code;
    if (!pack && n) return AGIT_ERR_ARG;
    memset(&r, 0, sizeof r);
    r.p = pack, r.n = n;
    code = call(g, do_pack, &r, 1);
    if (name) *name = r.out;
    return code;
}

static void do_ref_read(agit *g, void *arg) {
    request *r = (request *)arg;
    if (!ag_ref(g, r->name, &r->out, 0)) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no ref '%s'", r->name);
}
int agit_ref_read(agit *g, const char *name, agit_oid *out) {
    request r;
    int code;
    if (!name || !out) return AGIT_ERR_ARG;
    memset(&r, 0, sizeof r);
    r.name = name;
    code = call(g, do_ref_read, &r, 1);
    *out = r.out;
    return code;
}

static void do_ref_update(agit *g, void *arg) {
    const request *r = (const request *)arg;
    ag_ref_set(g, r->name, r->id, r->old, r->msg);
}
int agit_ref_update(agit *g, const char *name, const agit_oid *id, const agit_oid *old, const char *msg) {
    request r;
    if (!name || !id) return AGIT_ERR_ARG;
    memset(&r, 0, sizeof r);
    r.name = name, r.id = id, r.old = old, r.msg = msg ? msg : "";
    return call(g, do_ref_update, &r, 1);
}

static void do_ref_delete(agit *g, void *arg) {
    const request *r = (const request *)arg;
    agit_oid id;
    char *last;
    ag_ref(g, r->name, &id, &last); /* HEAD stands for its branch: without the file HEAD there is no repository */
    if (!strcmp(last, "HEAD")) ag_fail(g, AGIT_ERR_ARG, "HEAD is on no branch, and cannot be deleted");
    if (!ag_ref_del(g, last, r->old)) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no ref '%s'", last);
}
int agit_ref_delete(agit *g, const char *name, const agit_oid *old) {
    request r;
    if (!name) return AGIT_ERR_ARG;
    memset(&r, 0, sizeof r);
    r.name = name, r.old = old;
    return call(g, do_ref_delete, &r, 1);
}

static void do_refs(agit *g, void *arg) {
    request *r = (request *)arg;
    r->p = ag_detach(ag_refs(g, r->name, &r->n));
}
int agit_ref_each(agit *g, const char *prefix, agit_ref_fn fn, void *ctx) {
    request r;
    int code;
    size_t i;
    if (!fn || !g || !g->dir) return AGIT_ERR_ARG;
    memset(&r, 0, sizeof r);
    r.name = prefix ? prefix : "";
    ag_api(g);
    code = ag_try(g, do_refs, &r, 0); /* the names stay until fn has seen them: fn may use g */
    for (i = 0; !code && i < r.n; i++) code = fn(ctx, ((const ag_ref_ent *)r.p)[i].name, &((const ag_ref_ent *)r.p)[i].id);
    for (i = 0; i < r.n; i++) ag_free(((const ag_ref_ent *)r.p)[i].name), ag_free(((const ag_ref_ent *)r.p)[i].sym);
    ag_free((void *)(uintptr_t)r.p);
    return code;
}

static void do_rev(agit *g, void *arg) { ag_rev_must(g, ((request *)arg)->name, 0, &((request *)arg)->out); }
int agit_rev_parse(agit *g, const char *rev, agit_oid *out) {
    request r;
    int code;
    if (!rev || !out) return AGIT_ERR_ARG;
    memset(&r, 0, sizeof r);
    r.name = rev;
    code = call(g, do_rev, &r, 1);
    *out = r.out;
    return code;
}

static void do_config(agit *g, void *arg) {
    request *r = (request *)arg;
    char *key = ag_cfg_key(g, r->name);
    const char *v;
    if (!key) ag_fail(g, AGIT_ERR_ARG, "'%s' is not a key of the form section.name", r->name);
    if (!g->cfg) ag_cfg_load(g);
    if (!(v = ag_get(g, key))) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is not set", r->name);
    r->text = (char *)ag_detach(ag_strdup(g, v));
}
int agit_config_get(agit *g, const char *key, char **value) {
    request r;
    int code;
    if (!key || !value) return AGIT_ERR_ARG;
    memset(&r, 0, sizeof r);
    r.name = key;
    code = call(g, do_config, &r, 0);
    *value = r.text;
    return code;
}
