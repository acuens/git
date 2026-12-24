/*
 * agit_cmd.c - the command line: options, the table of commands, how failures are reported, and the
 * commands that look at or change names and single objects: init, config, branch, tag, rev-parse,
 * ls-files, cat-file, hash-object.
 */
#include "agit_internal.h"

#include <stdlib.h>

/* ------------------------------------------------------------------ words */

static void add_rest(agit *g, ag_args *a, const char *s) {
    if (!a->rest) a->rest = (const char **)ag_zalloc(g, ag_mul(g, (size_t)a->n + 2, sizeof *a->rest));
    a->rest[a->n_rest++] = s;
}

static const char *ag_opt(agit *g, ag_args *a) { /* the next option as "-x" or "--name"; NULL at the end */
    if (a->val) ag_fail(g, AGIT_ERR_ARG, "'%s' takes no value", a->v[a->at - 1]);
    if (a->more && *a->more) {
        a->small[1] = *a->more++;
        return a->small;
    }
    if (!a->rest) add_rest(g, a, 0), a->n_rest = 0, a->dashdash = -1;
    while (a->at < a->n) {
        const char *s = a->v[a->at++], *e;
        if (a->dashdash >= 0 || *s != '-' || !s[1]) {
            add_rest(g, a, s);
        } else if (s[1] != '-') {
            a->small[0] = '-', a->small[1] = s[1], a->small[2] = 0, a->more = s + 2;
            return a->small;
        } else if (!s[2]) {
            a->dashdash = (int)a->n_rest;
        } else if (!strcmp(s, "--json")) {
            g->rt->json = 1;
        } else {
            e = strchr(s, '=');
            a->val = e ? e + 1 : 0;
            a->more = 0;
            return e ? ag_strndup(g, s, (size_t)(e - s)) : s;
        }
    }
    a->rest[a->n_rest] = 0;
    return 0;
}

int ag_pick(const char *spec, const char *word) {
    const size_t n = strlen(word);
    const char *s = spec;
    while (*s && *s != '*') {
        const int c = *s++;
        do {
            if (!strncmp(++s, word, n) && (!s[n] || s[n] == ',' || s[n] == ' ')) return c;
            s += strcspn(s, ", ");
        } while (*s == ',');
        s += *s == ' ';
    }
    return *s;
}

int ag_pick_opt(const char *spec, const char *opt) {
    const int both = opt[0] == '-' && opt[1] == '-';
    if (*opt != '-' || (both ? !opt[2] || !opt[3] : opt[1] && opt[2])) return 0; /* neither -x nor --name */
    return ag_pick(spec, opt + 1 + both);
}

int ag_next(agit *g, ag_args *a, const char *spec) {
    int c;
    while ((a->opt = ag_opt(g, a)) != 0) {
        c = ag_pick_opt(spec, a->opt);
        if (c == '!') g->rt->quiet = 1;
        else if (!c) ag_bad_opt(g, a->opt);
        else if (c != '.') return c;
    }
    return 0;
}

const char *ag_val(agit *g, ag_args *a) {
    const char *v = a->val;
    if (!v && a->more && *a->more) v = a->more;
    a->val = a->more = 0;
    if (v) return v;
    if (a->at >= a->n) ag_fail(g, AGIT_ERR_ARG, "'%s' needs a value", a->v[a->at - 1]);
    return a->v[a->at++];
}

int64_t ag_val_int(agit *g, ag_args *a) {
    const char *s = ag_val(g, a);
    const int neg = *s == '-';
    uint64_t v;
    if (!ag_number(s + neg, strlen(s + neg), 10, INT64_MAX, &v)) ag_fail(g, AGIT_ERR_ARG, "'%s' is no number", s);
    return neg ? -(int64_t)v : (int64_t)v;
}

void ag_bad_opt(agit *g, const char *opt) { ag_fail(g, AGIT_ERR_ARG, "the option '%s' is not known here", opt); }

int ag_diff_opt(agit *g, ag_args *a, ag_dopt *o, const char *opt) {
    if (!strcmp(opt, "-U")) opt = ag_str(g, "-U%s", ag_val(g, a));
    else if (!strcmp(opt, "--unified")) opt = ag_str(g, "--unified=%s", ag_val(g, a));
    else if (a->val && !strcmp(opt, "--color")) opt = ag_str(g, "--color=%s", ag_val(g, a));
    else if (!strcmp(opt, "-M")) a->more = 0; /* -M90%: the limit is always one half */
    return ag_diff_option(g, o, opt);
}

/* ------------------------------------------------------------------ the table */

/* X(function, needs and name, arguments). Needs: 0 no repository, 1 one, 2 one when there is one */
#ifndef AGIT_NO_NET
#define AG_COMMANDS_NET(X) \
    X(clone, "0clone", "[-b <branch>] [--depth <n>] [--bare] [--single-branch] [--no-tags] [-n] [-o <name>] <url|path> [<dir>]") \
    X(remote, "1remote", "[-v] | add <name> <url> | remove <name> | get-url <name> | set-url [--push] <name> <url>") \
    X(ls_remote, "2ls-remote", "[--heads] [--tags] [--refs] [--symref] [--exit-code] [<url|remote> [<pattern>...]]") \
    X(fetch, "1fetch", "[--all] [--tags] [--prune] [--depth <n>] [<remote> [<refspec>...]]") \
    X(pull, "1pull", "[--ff-only] [<remote> [<branch>]]") \
    X(push, "1push", "[-u] [-f] [--force-with-lease] [--tags] [--all] [-d] [-n] [<remote> [<refspec>...]]")
#else
#define AG_COMMANDS_NET(X)
#endif
#ifndef AGIT_NO_NET
#define AG_NO_COMMAND "'%s' is no command; --help lists them"
#else
#define AG_NO_COMMAND "'%s' is no command of this program without network support; --help lists them"
#endif
#define AG_COMMANDS(X) \
    X(init, "0init", "[-b <branch>] [--bare] [<dir>]") \
    X(status, "1status", "[-s] [-b] [--porcelain[=v1]] [--ignored] [-u<no|normal|all>] [-z] [<path>...]") \
    X(add, "1add", "[-A] [-u] [-f] [-n] [-v] [-N] [--chmod=(+|-)x] <path>...") \
    X(rm, "1rm", "[--cached] [-f] [-r] [-n] [-q] <path>...") \
    X(mv, "1mv", "[-f] [-n] [-v] <source>... <destination>") \
    X(commit, "1commit", "(-m <msg> | -F <file>)... [-a] [--amend] [--no-edit] [--allow-empty] [--author=<who>] [--date=<date>] [-q] [<path>...]") \
    X(log, "1log", "[-n <n>] [--oneline] [--decorate] [--stat] [-p] [--format=<format>] [--all] [--first-parent] [--reverse] [<rev>|<a>..<b>]... [-- <path>...]") \
    X(show, "1show", "[--stat] [--name-only] [--format=<format>] [<object>...]") \
    X(diff, "1diff", "[--cached] [--stat] [--name-only] [--name-status] [--exit-code] [--color=<when>] [<rev> [<rev>]] [-- <path>...]") \
    X(branch, "1branch", "[-a|-r] [-v] [--show-current] | [-f] <name> [<start>] | (-d|-D) <name>... | (-m|-M) [<old>] <new> | -u <upstream>") \
    X(checkout, "1checkout", "[-f] <branch|rev> | -b <new> [<start>] | [<rev>] -- <path>...") \
    X(switch, "1switch", "[-f] <branch> | -c <new> [<start>] | -d <rev>") \
    X(restore, "1restore", "[--staged] [--worktree] [--source=<rev>] <path>...") \
    X(reset, "1reset", "[--soft|--mixed|--hard] [<rev>] | [<rev>] -- <path>...") \
    X(tag, "1tag", "[-l [<pattern>...]] [--sort=<key>] | [-a] [-f] [-m <msg>] <name> [<object>] | -d <name>...") \
    X(archive, "1archive", "[--format=tar|tar.gz] [--prefix=<dir>/] [-o <file>] <rev> [<path>...]") \
    X(rev_parse, "1rev-parse", "[--verify] [--short[=<n>]] [--abbrev-ref] [--show-toplevel] [--git-dir] [--is-inside-work-tree] [<rev>...]") \
    X(ls_files, "1ls-files", "[-z] [-s] [-o [--exclude-standard]] [-m] [-d] [-u] [--error-unmatch] [<path>...]") \
    X(cat_file, "1cat-file", "(-t|-s|-p|-e|<type>) <object>") \
    X(hash_object, "2hash-object", "[-w] [-t <type>] [--stdin] [--no-filters] [<file>...]") \
    X(config, "2config", "[--local|--global] (--list | [--get|--get-all|--unset|--unset-all|--add] <key> [<value>])") \
    X(fsck, "1fsck", "[--strict]") \
    X(gc, "1gc", "[--prune=<date|now>]") \
    AG_COMMANDS_NET(X)

#define AG_TEXT(fn, name, usage) name "\0" usage "\0"
#define AG_CASE(fn, name, usage) CMD_##fn,
#define AG_CALL(fn, name, usage) \
    case CMD_##fn: ag_cmd_##fn(g, a); break;
enum { AG_COMMANDS(AG_CASE) CMD_COUNT };
static const char commands[] = AG_COMMANDS(AG_TEXT);

static void call(agit *g, int c, ag_args *a) {
    switch (c) {
        AG_COMMANDS(AG_CALL)
    }
}

/* the command of a name: its line in the table, behind the digit; *c its number */
static const char *find(const char *name, int *c) {
    const char *s;
    for (*c = 0, s = commands; *s; s += strlen(s) + 1, s += strlen(s) + 1, ++*c)
        if (!strcmp(s + 1, name)) return s + 1;
    return 0;
}

static void help(agit *g, const char *s) {
    if (s) {
        ag_out(g, "usage: acuens-git %s %s [--json]\n", s, s + strlen(s) + 1);
        return;
    }
    ag_out(g, "acuens-git " AGIT_VERSION " - a Git client in one file\n\n"
              "usage: acuens-git [-C <dir>] [--git-dir=<dir>] [--work-tree=<dir>] [-c <key>=<value>] [--no-pager]\n"
              "                  [--json] <command> [<args>]\n"
              "       acuens-git --version | --help | --selftest\n\n");
    for (s = commands; *s; s += strlen(s) + 1, s += strlen(s) + 1) ag_out(g, "  %-11s %s\n", s + 1, s + strlen(s) + 1);
    ag_out(g, "\nWith --json the answer is one JSON object on standard output, failures too.\n"
#ifndef AGIT_NO_NET
              "Credentials: user and password in the URL, GIT_USERNAME and GIT_PASSWORD, GH_TOKEN (github.com),\n"
              "credential.helper, or a question on the terminal. None of them is ever stored by this program.\n"
#endif
              "Exit status: 0 done, 1 failed (or a difference with diff --exit-code), 2 bad arguments.\n");
}

typedef struct line {
    int argc, had;
    const char *const *argv;
    const char *name;
} line;

static void version(agit *g) {
    if (g->rt->json) ag_json_all(g, "version", ",\"version\":\"" AGIT_VERSION "\"");
    else ag_out(g, "acuens-git version " AGIT_VERSION "\n");
}

static void selftest(agit *g) {
    char *report = (char *)ag_zalloc(g, 65536);
    const int bad = agit_selftest(report, 65536);
    if (g->rt->json) ag_json_all(g, "selftest", ",\"failed\":%d,\"report\":%j", bad, report);
    else ag_out(g, "%s", report);
    if (bad) g->rt->status = 1;
}

static void find_any(agit *g, void *arg) {
    (void)arg;
    ag_find_repo(g, 0);
}

static void run(agit *g, void *arg) {
    line *l = (line *)arg;
    ag_rt *rt = g->rt;
    ag_args a;
    const char *found = 0;
    int i, k, cmd = 0, needs, asks = 0;
    for (i = 0; i < l->argc && *l->argv[i] == '-'; i++) {
        const char *s = l->argv[i], *v = strchr(s, '=');
        const int c = ag_pick_opt("C=C c=c g=git-dir w=work-tree j=json 1=version,v 2=help,h 3=selftest .=no-pager,P", v ? ag_strndup(g, s, (size_t)(v - s)) : s);
        const int with = c == 'g' || c == 'w';
        if (!c || (v && !with)) ag_bad_opt(g, s);
        if (v) v++;
        else if (with || c == 'C' || c == 'c') {
            if (i + 1 >= l->argc) ag_fail(g, AGIT_ERR_ARG, "'%s' needs a value", s);
            v = l->argv[++i];
        }
        switch (c) {
        case 'C': rt->start = ag_abs(g, v); break; /* relative to the one before */
        case 'c': ag_put(g, &rt->overrides, v, strlen(v) + 1); break;
        case 'g': rt->git_dir = ag_strdup(g, v); break;
        case 'w': rt->work_tree = ag_strdup(g, v); break;
        case 'j': rt->json = 1; break;
        case '.': break;
        default: asks = c - '0';
        }
    }
    if (i < l->argc && !asks) l->name = l->argv[i++];
    for (k = i; k < l->argc && strcmp(l->argv[k], "--"); k++)
        if (!strcmp(l->argv[k], "--json") && (asks || !strcmp(l->name, "help") || !strcmp(l->name, "version"))) rt->json = 1;
    if (asks == 1 || (l->name && !strcmp(l->name, "version"))) {
        version(g);
        return;
    }
    if (asks == 3) {
        selftest(g);
        return;
    }
    if (!asks && !l->name) {
        help(g, 0);
        ag_fail(g, AGIT_ERR_ARG, "no command");
    }
    if (asks || !strcmp(l->name, "help")) l->name = i < l->argc && *l->argv[i] != '-' ? l->argv[i] : 0, asks = 2;
    if (l->name && !(found = find(l->name, &cmd))) ag_fail(g, AGIT_ERR_ARG, AG_NO_COMMAND, l->name);
    for (k = i; k < l->argc && strcmp(l->argv[k], "--"); k++) asks |= !strcmp(l->argv[k], "--help");
    if (asks) {
        help(g, found);
        return;
    }
    needs = found[-1] - '0';
    memset(&a, 0, sizeof a);
    a.v = l->argv, a.n = l->argc, a.at = i;
    if (needs && l->had && !rt->start && !rt->git_dir) { /* the one of agit_open, read again */
        char *dir = ag_strdup(g, g->dir), *work = g->work ? ag_strdup(g, g->work) : 0;
        rt->start = work ? work : dir;
        ag_repo_open(g, dir, work);
    } else {
        ag_repo_close(g);
        if (needs == 1) ag_find_repo(g, 0);
        else if (needs) {
            const int code = ag_try(g, find_any, 0, 0);
            if (code && code != AGIT_ERR_NOTFOUND) ag_rethrow(g, code);
            ag_api(g);
        }
        if (!g->dir) ag_repo_close(g), ag_cfg_load(g);
    }
    call(g, cmd, &a);
}

static void report(agit *g, void *arg) {
    const line *l = (const line *)arg;
    const int code = g->rt->code;
    char *msg = ag_strdup(g, g->rt->msg);
    if (g->rt->json) {
        g->rt->out.n = 0; /* half an answer is none */
        ag_out(g, "{\"schema\":\"" AGIT_SCHEMA "\",\"command\":%j,\"ok\":false,\"error\":{\"code\":%d,\"name\":\"%s\",\"message\":%j}}\n", l->name, code, agit_strerror(code), msg);
    } else {
        g->rt->quiet = 0;
        ag_note(g, "error: %s", msg);
    }
}

static void finish(agit *g, void *arg) {
    (void)arg;
    g->rt->json = 0;
    ag_flush(g);
}

int agit_run(agit *g, int argc, const char *const *argv) {
    line l;
    ag_rt *rt;
    int code, i;
    char msg[sizeof g->rt->msg];
    if (!g || argc < 0 || (argc && !argv)) return 2;
    rt = g->rt;
    ag_api(g);
    memset(&l, 0, sizeof l);
    l.argc = argc, l.argv = argv, l.had = g->dir != 0;
    rt->json = rt->quiet = rt->status = 0, rt->out.n = 0;
    code = ag_try(g, run, &l, 1);
    memcpy(msg, rt->msg, sizeof msg);
    if (code) {
        for (i = 0; i < argc && strcmp(argv[i], "--"); i++) rt->json |= !strcmp(argv[i], "--json");
        rt->code = code;
        ag_try(g, report, &l, 1);
        memcpy(rt->msg, msg, sizeof msg);
    }
    rt->start = rt->git_dir = rt->work_tree = 0; /* they were freed with everything else */
    memset(&rt->overrides, 0, sizeof rt->overrides);
    rt->cancel = 0;
    if (ag_try(g, finish, 0, 1) && !code) code = AGIT_ERR_IO;
    rt->quiet = rt->json = 0;
    if (!l.had) ag_repo_close(g);
    return code ? code == AGIT_ERR_ARG ? 2 : 1 : rt->status;
}

/* ------------------------------------------------------------------ shared by the commands */

char *ag_rel(agit *g, const char *path) { /* a path of the repository as it is written in the current directory */
    const char *p = g->prefix, *s = path;
    ag_buf b = {0};
    size_t k;
    while (*p && (k = strcspn(p, "/")) != 0 && !strncmp(p, s, k) && s[k] == '/') p += k + 1, s += k + 1;
    for (; *p; p++)
        if (*p == '/') ag_puts(g, &b, "../");
    ag_puts(g, &b, s);
    return b.n ? ag_cstr(g, &b) : ag_strdup(g, "./");
}

char *ag_detached(agit *g, int *at) { /* what HEAD was detached at, "" when nobody knows */
    agit_oid old, id, head, x;
    char *msg, *to, *full;
    size_t i;
    *at = 1;
    for (i = 0; ag_reflog_at(g, "HEAD", i, &old, &id, &msg); i++) {
        if (!ag_starts(msg, "checkout: moving from ") || !(to = strstr(msg + 22, " to "))) continue;
        *at = ag_ref(g, "HEAD", &head, 0) && ag_oid_eq(&head, &id);
        if (ag_dwim(g, to + 4, &x, &full) && strcmp(full, "HEAD") && (ag_oid_eq(&x, &id) || (ag_peel(g, &x, AGIT_COMMIT, &x) && ag_oid_eq(&x, &id))))
            return ag_strdup(g, ag_short_ref(full));
        return ag_str(g, "%a", &id);
    }
    return ag_strdup(g, "");
}

char *ag_head_name(agit *g) { /* the branch, NULL when detached */
    char *s = ag_symref(g, "HEAD");
    return s && ag_starts(s, "refs/heads/") ? s + 11 : 0;
}

int ag_checked_out(agit *g, const char *full) {
    const char *s = g->work ? ag_symref(g, "HEAD") : 0, *dir = g->common;
    ag_name *a;
    size_t n, i = 0;
    if (s && !strcmp(s, full)) return 1;
    a = ag_list(g, ag_str(g, "%s/worktrees", g->common), &n);
    for (;;) { /* the main working tree, then the linked ones */
        if (strcmp(dir, g->dir) && (i || !ag_get_bool(g, "core.bare", 0))) {
            char *head = ag_slurp(g, ag_str(g, "%s/HEAD", dir), 4096, 0);
            if (head && ag_starts(head, "ref: ") && !strcmp(head + 5, ag_str(g, "%s\n", full))) return 2;
        }
        if (i == n) return 0;
        dir = ag_str(g, "%s/worktrees/%s", g->common, a[i++].name);
    }
}

static void not_checked_out(agit *g, const char *ref) {
    if (ag_checked_out(g, ref)) ag_fail(g, AGIT_ERR_CONFLICT, "'%s' is the branch that is checked out here or in another working tree", ag_short_ref(ref));
}

char *ag_branch_ref(agit *g, const char *name) {
    char *s = ag_str(g, "refs/heads/%s", name);
    if (!ag_ref_ok(s, 0) || *name == '-' || !strcmp(name, "HEAD")) ag_fail(g, AGIT_ERR_ARG, "'%s' is not a valid name of a branch", name);
    return s;
}

void ag_new_branch(agit *g, const char *name, const char *start, int force, int track) {
    char *full = ag_branch_ref(g, name), *from = 0;
    agit_oid id, old;
    int had;
    if (!start) start = "HEAD";
    if (!ag_dwim(g, start, &id, &from)) from = 0;
    ag_rev_must(g, start, AGIT_COMMIT, &id);
    had = ag_ref(g, full, &old, 0);
    if (had && !force) ag_fail(g, AGIT_ERR_EXISTS, "there is a branch '%s' already", name);
    if (had) not_checked_out(g, full);
    ag_ref_set(g, full, &id, had ? &old : 0, ag_str(g, had ? "branch: Reset to %s" : "branch: Created from %s", start));
    if (track && from && (ag_starts(from, "refs/remotes/") || track > 1) && ag_get_bool(g, "branch.autosetupmerge", 1)) ag_track(g, name, from);
}

typedef struct tracked {
    const char *ref;
    char *remote, *merge;
} tracked;
static int track_one(agit *g, void *ctx, const char *key, const char *value) { /* remote.X.fetch, read backwards */
    tracked *t = (tracked *)ctx;
    const char *colon;
    if (!value || !ag_starts(key, "remote.") || !ag_ends(key, ".fetch") || !(colon = strchr(value, ':'))) return 0;
    value += *value == '+';
    t->merge = ag_refspec_map(g, ag_str(g, "%s:%S", colon + 1, value, (size_t)(colon - value)), t->ref);
    if (t->merge) t->remote = ag_strndup(g, key + 7, strlen(key) - 13);
    return t->merge != 0;
}

void ag_track(agit *g, const char *branch, const char *ref) {
    tracked t;
    char *file = ag_cfg_path(g, 0);
    memset(&t, 0, sizeof t);
    t.ref = ref;
    if (ag_starts(ref, "refs/heads/")) t.remote = ag_strdup(g, "."), t.merge = ag_strdup(g, ref);
    else if (!ag_get_each(g, "remote.", AG_ANY, track_one, &t)) return;
    ag_cfg_set(g, file, ag_str(g, "branch.%s.remote", branch), t.remote, 1, 0);
    ag_cfg_set(g, file, ag_str(g, "branch.%s.merge", branch), t.merge, 1, 0);
    if (!g->rt->json && !g->rt->quiet) ag_out(g, "branch '%s' set up to track '%s'.\n", branch, ag_short_ref(ref));
}

/* ------------------------------------------------------------------ init */

void ag_cmd_init(agit *g, ag_args *a) {
    int opt;
    const char *branch = 0;
    int bare = 0, again;
    char *dir;
    while ((opt = ag_next(g, a, "b=b,initial-branch B=bare !=q,quiet")) != 0)
        switch (opt) {
        case 'b': branch = ag_val(g, a); break;
        case 'B': bare = 1; break;
        }
    if (a->n_rest > 1) ag_fail(g, AGIT_ERR_ARG, "init takes one directory");
    dir = ag_init_repo(g, a->n_rest ? a->rest[0] : ".", branch, bare, &again);
    if (g->rt->json) {
        ag_repo_open(g, dir, 0);
        ag_json_all(g, "init", ",\"git_dir\":%j,\"bare\":%b,\"reinitialized\":%b,\"branch\":%j", dir, !g->work, again, ag_head_name(g));
    } else if (!g->rt->quiet) ag_out(g, "%s Git repository in %s/\n", again ? "Reinitialized existing" : "Initialized empty", dir);
}

/* ------------------------------------------------------------------ config */

typedef struct listing {
    int comma, n, all;
    char end;
    char *last;
} listing;

static int show_entry(agit *g, void *ctx, const char *key, const char *value) {
    listing *l = (listing *)ctx;
    l->n++;
    if (g->rt->json) {
        ag_out(g, &",{\"key\":%j,\"value\":%j}"[!l->comma], key, value);
        l->comma = 1;
    } else if (!value) ag_out(g, "%s%c", key, l->end);
    else ag_out(g, "%s%c%s%c", key, l->end ? '=' : '\n', value, l->end);
    return 0;
}

static int show_value(agit *g, void *ctx, const char *key, const char *value) {
    listing *l = (listing *)ctx;
    (void)key;
    l->n++;
    if (l->all) ag_out(g, "%s%c", value ? value : "", l->end);
    else l->last = ag_strdup(g, value ? value : "");
    return 0;
}

void ag_cmd_config(agit *g, ag_args *a) {
    int opt;
    const char *type = 0, *dflt = 0;
    enum { ANY, GET, GET_ALL, LIST, UNSET, UNSET_ALL, ADD, REPLACE };
    int what = ANY;
    int from = AG_ANY, global = 0;
    listing l;
    char *key, *shown;
    memset(&l, 0, sizeof l);
    l.end = '\n';
    while ((opt = ag_next(g, a, "l=local g=global s=system G=get a=get-all L=list,l u=unset U=unset-all A=add "
                                 "r=replace-all z=z,null d=default t=type b=bool,int,path")) != 0)
        switch (opt) {
        case 'l': from = AG_LOCAL; break;
        case 'g': from = AG_GLOBAL, global = 1; break;
        case 's': from = AG_SYSTEM; break;
        case 'G': what = GET; break;
        case 'a': what = GET_ALL; break;
        case 'L': what = LIST; break;
        case 'u': what = UNSET; break;
        case 'U': what = UNSET_ALL; break;
        case 'A': what = ADD; break;
        case 'r': what = REPLACE; break;
        case 'z': l.end = 0; break;
        case 'd': dflt = ag_val(g, a); break;
        case 't': type = ag_val(g, a); break;
        case 'b': type = a->opt + 2; break;
        }
    if (what == LIST) {
        if (g->rt->json) ag_json_begin(g, "config", ",\"entries\":[");
        ag_get_each(g, "", from, show_entry, &l);
        if (g->rt->json) ag_json_end(g, "]");
        return;
    }
    if (what == ANY) what = a->n_rest > 1 ? REPLACE + 1 : GET;
    if (a->n_rest != (what <= GET_ALL || what == UNSET || what == UNSET_ALL ? 1u : 2u)) ag_fail(g, AGIT_ERR_ARG, "config needs a key, and a value to set");
    key = ag_cfg_key(g, a->rest[0]);
    if (!key) ag_fail(g, AGIT_ERR_ARG, "'%s' is not a key of the form section.name", a->rest[0]);
    if (what == GET || what == GET_ALL) {
        l.all = what == GET_ALL && !g->rt->json;
        ag_get_each(g, key, from, show_value, &l);
        if (!l.n && dflt) l.last = ag_strdup(g, dflt), l.n = 1;
        shown = l.last;
        if (shown && type) {
            const int c = ag_pick("b=bool i=int p=path", type);
            if (c == 'b') {
                const int v = *shown || dflt ? ag_bool(shown) : 1;
                if (v < 0) ag_fail(g, AGIT_ERR_ARG, "'%s' is neither true nor false: '%s'", a->rest[0], shown);
                shown = ag_strdup(g, v ? "true" : "false");
            } else if (c == 'i') shown = ag_str(g, "%l", ag_get_int(g, key, 0));
            else if (c == 'p') shown = ag_expand(g, shown);
            else ag_fail(g, AGIT_ERR_ARG, "--type is bool, int or path");
        }
        if (g->rt->json) ag_json_all(g, "config", ",\"key\":%j,\"value\":%j", key, shown);
        else if (shown) ag_out(g, "%s%c", shown, l.end);
        if (!l.n) g->rt->status = 1;
        return;
    }
    if (!global && !g->dir) ag_fail(g, AGIT_ERR_NOTFOUND, "this is no Git repository; --global writes your own configuration");
    if (from == AG_SYSTEM) ag_fail(g, AGIT_ERR_UNSUPPORTED, "the system's configuration is not written");
    if (!ag_cfg_set(g, ag_cfg_path(g, global), a->rest[0], what == UNSET || what == UNSET_ALL ? 0 : a->rest[1], what == UNSET_ALL || what == REPLACE, what == ADD)) g->rt->status = 1;
    if (g->rt->json) ag_json_all(g, "config", ",\"key\":%j,\"changed\":%b", key, !g->rt->status);
}

/* ------------------------------------------------------------------ rev-parse */

static void answer(agit *g, int *comma, const char *arg, const char *value, int raw) {
    if (!g->rt->json) {
        ag_out(g, "%s\n", value);
        return;
    }
    ag_out(g, &",{\"arg\":%j,\"value\":"[!*comma], arg);
    if (raw) ag_out(g, "%s}", value);
    else ag_out(g, "%j}", value);
    *comma = 1;
}

static char *full_name(agit *g, const char *s) { /* the ref that a word names, NULL when it is none */
    char *full = 0;
    agit_oid id;
    const char *at = strstr(s, "@{");
    if (at && (!strcmp(at, "@{u}") || !strcmp(at, "@{upstream}"))) {
        const char *b = at == s ? ag_head_name(g) : ag_strndup(g, s, (size_t)(at - s));
        full = b ? ag_upstream(g, b, 0, 0) : 0;
        if (!full || !ag_ref(g, full, &id, 0)) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s': the branch has no upstream", s);
        return full;
    }
    if (!ag_dwim(g, s, &id, &full)) return 0;
    ag_ref(g, full, &id, &full);
    return full;
}

void ag_cmd_rev_parse(agit *g, ag_args *a) {
    int i, comma = 0, abbrev = 0, symbolic = 0, verify = 0, quiet = 0, done = 0;
    size_t digits = 0;
    char *cwd = ag_abs(g, "."), *work = g->work;
    const int inside = work && (*g->prefix || !(AG_WIN ? ag_icmp(cwd, work) : strcmp(cwd, work)));
    const char *dir = inside && !*g->prefix && !strcmp(g->dir, ag_str(g, "%s/.git", work)) ? ".git" : !strcmp(cwd, g->dir) ? "." : g->dir;
    for (i = a->at; i < a->n; i++) { /* --json may be the last word */
        const int c = ag_pick_opt("j=json v=verify q=q,quiet", a->v[i]);
        if (c == 'j') g->rt->json = 1;
        if (c == 'v') verify = 1;
        if (c == 'q') quiet = 1;
    }
    if (g->rt->json) ag_json_begin(g, "rev-parse", ",\"results\":[");
    for (i = a->at; i < a->n; i++) {
        const char *s = a->v[i], *dots;
        agit_oid id;
        uint64_t v;
        int k;
        if (*s == '-') {
            const char *what = 0;
            int yes = -1; /* the answer to a question */
            if (!strcmp(s, "--")) continue;
            switch (ag_pick_opt("4=short a=abbrev-ref f=symbolic-full-name t=show-toplevel p=show-prefix c=show-cdup g=git-dir "
                            "A=absolute-git-dir C=git-common-dir w=is-inside-work-tree i=is-inside-git-dir b=is-bare-repository "
                            "s=is-shallow-repository o=show-object-format .=json,verify,q,quiet", s)) {
            case '.': break;
            case '4': digits = 4; break;
            case 'a': abbrev = 1; break;
            case 'f': symbolic = 1; break;
            case 't': ag_need_work(g), what = work; break;
            case 'p': what = inside ? g->prefix : ""; break;
            case 'c': what = inside && *g->prefix ? ag_rel(g, "") : ""; break;
            case 'g': what = dir; break;
            case 'A': what = g->dir; break;
            case 'C': what = strcmp(g->common, g->dir) ? g->common : dir; break;
            case 'w': yes = inside; break;
            case 'i': yes = ag_starts(cwd, g->dir) && strchr("/", cwd[strlen(g->dir)]); break;
            case 'b': yes = !work; break;
            case 's': ag_shallow_load(g), yes = g->shallow->n != 0; break;
            case 'o': what = "sha1"; break;
            default:
                if (!ag_starts(s, "--short=") || !ag_number(s + 8, strlen(s + 8), 10, 40, &v)) ag_bad_opt(g, s);
                digits = AG_MAX((size_t)v, 4) + 100;
            }
            if (yes >= 0) what = yes ? "true" : "false";
            if (what) answer(g, &comma, s, what, yes >= 0);
            continue;
        }
        if (verify && done) ag_fail(g, AGIT_ERR_ARG, "--verify needs one revision");
        done = 1;
        dots = strstr(s, "..");
        if (dots && !verify && !strchr(s, ':')) { /* a..b: b and not a; a...b: both without what they share */
            const int three = dots[2] == '.';
            agit_oid to;
            ag_rev_must(g, dots[2 + three] ? dots + 2 + three : "HEAD", three ? AGIT_COMMIT : 0, &to);
            answer(g, &comma, s, ag_str(g, "%H", &to), 0);
            ag_rev_must(g, dots > s ? ag_strndup(g, s, (size_t)(dots - s)) : "HEAD", three ? AGIT_COMMIT : 0, &id);
            answer(g, &comma, s, ag_str(g, three ? "%H" : "^%H", &id), 0);
            if (three) {
                const ag_cm *m = ag_merge_base(g, ag_cm_get(g, &id), ag_cm_get(g, &to));
                if (m) answer(g, &comma, s, ag_str(g, "^%H", &m->id), 0);
            }
            continue;
        }
        if (!verify && (ag_ends(s, "^@") || ag_ends(s, "^!"))) { /* the parents; the commit without them */
            const int all = s[strlen(s) - 1] == '@';
            const ag_cm *m;
            uint32_t j;
            ag_rev_must(g, ag_strndup(g, s, strlen(s) - 2), AGIT_COMMIT, &id);
            if (!all) answer(g, &comma, s, ag_str(g, "%H", &id), 0);
            m = ag_cm_get(g, &id);
            if (!ag_cm_parse(g, (ag_cm *)m)) ag_fail(g, AGIT_ERR_NOTFOUND, "the commit %H is missing", &id);
            for (j = 0; j < m->n_parents; j++) answer(g, &comma, s, ag_str(g, all ? "%H" : "^%H", &m->parents[j]->id), 0);
            continue;
        }
        if (abbrev || symbolic) {
            char *full = full_name(g, s);
            if (full) {
                answer(g, &comma, s, abbrev ? ag_short_ref(full) : full, 0);
                continue;
            }
        }
        k = *s == '^' && s[1];
        if (!ag_rev(g, s + k, &id)) {
            if (!quiet) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is no revision that is known here", s);
            g->rt->status = 1;
            continue;
        }
        if (abbrev || symbolic) continue; /* git prints an empty line or nothing for what is no ref */
        if (digits) {
            char hex[41];
            agit_oid_text(&id, hex);
            hex[ag_abbrev_len(g, &id, digits > 100 ? digits - 100 : 0)] = 0;
            answer(g, &comma, s, ag_str(g, k ? "^%s" : "%s", hex), 0);
        } else answer(g, &comma, s, ag_str(g, k ? "^%H" : "%H", &id), 0);
    }
    if (verify && !done) ag_fail(g, AGIT_ERR_ARG, "--verify needs one revision");
    if (g->rt->json) ag_json_end(g, "]");
}

/* ------------------------------------------------------------------ ls-files */

static void file_line(agit *g, int *comma, const char *path, const ag_ent *e, const char *tag, int full, int z) {
    if (g->rt->json) {
        ag_out(g, &",{\"path\":%j"[!*comma], path);
        if (e) ag_out(g, ",\"mode\":\"%06o\",\"id\":\"%H\",\"stage\":%d", (unsigned)e->mode, &e->id, AG_STAGE(e));
        ag_out(g, ",\"state\":\"%s\"}", tag);
        *comma = 1;
        return;
    }
    if (!full) path = ag_rel(g, path);
    ag_out(g, z ? "%s%c" : "%s\n", z ? path : ag_quoted(g, path), 0);
}

void ag_cmd_ls_files(agit *g, ag_args *a) {
    int opt;
    int z = 0, stage = 0, others = 0, deleted = 0, modified = 0, unmerged = 0, cached = 0, standard = 0, ignored = 0, full = 0, must = 0, comma = 0, dirs = 0;
    size_t i;
    ag_index *ix;
    ag_ignore *ig;
    ag_specs s;
    static const char *const here[] = {"."};
    while ((opt = ag_next(g, a, "z=z s=s,stage c=c,cached o=o,others d=d,deleted m=m,modified u=u,unmerged i=i,ignored "
                                 "e=exclude-standard D=directory f=full-name E=error-unmatch")) != 0)
        switch (opt) {
        case 'z': z = 1; break;
        case 's': stage = 1; break;
        case 'c': cached = 1; break;
        case 'o': others = 1; break;
        case 'd': deleted = 1; break;
        case 'm': modified = 1; break;
        case 'u': unmerged = stage = 1; break;
        case 'i': ignored = 1; break;
        case 'e': standard = 1; break;
        case 'D': dirs = 1; break;
        case 'f': full = 1; break;
        case 'E': must = 1; break;
        }
    if (!g->work && (others || deleted || modified)) ag_need_work(g);
    ix = ag_index_read(g, 0), ig = ag_ignore_new(g);
    memset(&s, 0, sizeof s), s.all = 1;
    if (a->n_rest) ag_specs_parse(g, &s, a->rest, a->n_rest);
    else if (*g->prefix) ag_specs_parse(g, &s, here, 1);
    if (g->rt->json) ag_json_begin(g, "ls-files", ",\"files\":[");
    if (others) {
        ag_paths out, skipped;
        memset(&out, 0, sizeof out), memset(&skipped, 0, sizeof skipped);
        ag_untracked(g, ix, standard || ignored ? ig : 0, &s, !dirs, &out, ignored ? &skipped : 0);
        if (ignored) out = skipped;
        for (i = 0; i < out.n; i++) file_line(g, &comma, out.a[i], 0, ignored ? "ignored" : "untracked", full, z);
    }
    if (cached || stage || !(others || deleted || modified))
        for (i = 0; i < ix->n; i++) {
            const ag_ent *e = &ix->a[i];
            if (!ag_spec_match(g, &s, e->path, 0) || (unmerged && !AG_STAGE(e))) continue;
            if (stage && !g->rt->json) ag_out(g, "%06o %H %d\t", (unsigned)e->mode, &e->id, AG_STAGE(e));
            file_line(g, &comma, e->path, e, AG_STAGE(e) ? "unmerged" : "cached", full, z);
        }
    if (deleted || modified) {
        ag_changes c;
        memset(&c, 0, sizeof c);
        ag_diff_work(g, ix, ig, &s, &c);
        for (i = 0; i < c.n; i++) {
            if (deleted && c.a[i].status == 'D') file_line(g, &comma, c.a[i].path, 0, "deleted", full, z);
            if (modified) file_line(g, &comma, c.a[i].path, 0, c.a[i].status == 'D' ? "deleted" : "modified", full, z);
        }
    }
    if (g->rt->json) ag_json_end(g, "]");
    if (must) ag_specs_check(g, &s);
}

/* ------------------------------------------------------------------ cat-file, hash-object */

void ag_cmd_cat_file(agit *g, ag_args *a) {
    const char *o, *type = 0;
    int what = 0, opt;
    agit_oid id;
    ag_obj x;
    uint64_t size;
    int t;
    while ((opt = ag_next(g, a, "t=t s=s p=p e=e")) != 0) {
        if (what) ag_fail(g, AGIT_ERR_ARG, "-t, -s, -p and -e exclude each other");
        what = opt;
    }
    if (a->n_rest != (what ? 1u : 2u)) ag_fail(g, AGIT_ERR_ARG, "cat-file needs one of -t, -s, -p, -e or a type, and an object");
    if (!what) type = a->rest[0];
    o = a->rest[!what];
    if (what == 'e') {
        const int ok = ag_rev(g, o, &id) && ag_header(g, &id, &size);
        if (g->rt->json) ag_json_all(g, "cat-file", ",\"exists\":%b", ok);
        if (!ok) g->rt->status = 1;
        return;
    }
    ag_rev_must(g, o, 0, &id);
    if (type) {
        t = ag_type_of(type, strlen(type));
        if (!t || !ag_peel(g, &id, t, &id)) ag_fail(g, AGIT_ERR_ARG, "'%s' is no %s", o, type);
    } else if (!(t = ag_header(g, &id, &size))) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no object %H", &id);
    if (what == 't' || what == 's') {
        if (g->rt->json) ag_json_all(g, "cat-file", ",\"id\":\"%H\",\"type\":\"%s\",\"size\":%L", &id, ag_type_name(t), size);
        else if (what == 't') ag_out(g, "%s\n", ag_type_name(t));
        else ag_out(g, "%L\n", size);
        return;
    }
    ag_get_obj(g, &id, t, &x);
    if (g->rt->json) ag_json_begin(g, "cat-file", ",\"id\":\"%H\",\"type\":\"%s\",\"size\":%L", &id, ag_type_name(t), (uint64_t)x.n);
    if (t == AGIT_TREE && (what || g->rt->json)) {
        ag_tree r;
        int comma = 0;
        ag_tree_init(&r, &x);
        if (g->rt->json) ag_out(g, ",\"entries\":[");
        while (ag_tree_next(g, &r)) {
            const char *kind = AG_IS_DIR(r.mode) ? "tree" : AG_IS_SUB(r.mode) ? "commit" : "blob";
            char *name = ag_strndup(g, r.name, r.len);
            if (g->rt->json) {
                ag_out(g, &",{\"mode\":\"%06o\",\"type\":\"%s\",\"id\":\"%H\",\"name\":%j}"[!comma], (unsigned)r.raw, kind, &r.id, name);
                comma = 1;
            } else ag_out(g, "%06o %s %H\t%s\n", (unsigned)r.raw, kind, &r.id, ag_quoted(g, name));
        }
        if (g->rt->json) ag_out(g, "]");
    } else if (g->rt->json) {
        size_t i = 0, k = 1;
        uint32_t cp;
        while (i < x.n && k) k = x.p[i] ? ag_utf8((char *)x.p + i, x.n - i, &cp) : 0, i += k;
        ag_out(g, k ? ",\"binary\":false,\"content\":" : ",\"binary\":true,\"content\":");
        if (k) ag_out(g, "%J", (char *)x.p, x.n);
        else ag_out(g, "null");
    } else ag_outn(g, x.p, x.n);
    if (g->rt->json) ag_json_end(g, "");
}

void ag_cmd_hash_object(agit *g, ag_args *a) {
    int opt;
    const char *type = "blob";
    int write = 0, in = 0, raw = 0, comma = 0, t;
    size_t i;
    while ((opt = ag_next(g, a, "w=w t=t s=stdin F=no-filters")) != 0)
        switch (opt) {
        case 'w': write = 1; break;
        case 't': type = ag_val(g, a); break;
        case 's': in = 1; break;
        case 'F': raw = 1; break;
        }
    t = ag_type_of(type, strlen(type));
    if (!t) ag_fail(g, AGIT_ERR_ARG, "'%s' is no type of object", type);
    if (write && !g->dir) ag_fail(g, AGIT_ERR_NOTFOUND, "-w needs a Git repository");
    if (!in && !a->n_rest) ag_fail(g, AGIT_ERR_ARG, "hash-object needs files or --stdin");
    if (g->rt->json) ag_json_begin(g, "hash-object", ",\"objects\":[");
    for (i = in ? 0 : 1; i <= a->n_rest; i++) {
        const char *name = i ? a->rest[i - 1] : 0;
        ag_buf b = {0};
        ag_obj x;
        agit_oid id;
        x.type = t;
        if (!name) ag_read_all(g, &b, AGIT_MAX_OBJECT_BYTES), x.p = (uint8_t *)b.p, x.n = b.n;
        else {
            char *path = ag_abs(g, name);
            const size_t k = g->work ? strlen(g->work) : 0;
            ag_stat st;
            if (ag_stat_follow(g, path, &st) != AG_FILE) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is no file", name);
            if (k && !raw && t == AGIT_BLOB && ag_starts(path, g->work) && path[k] == '/' && ag_lstat(g, path, &st) == AG_FILE)
                x.p = (uint8_t *)ag_load_file(g, ag_ignore_new(g), ag_index_read(g, 0), path + k + 1, &st, 0100644, &x.n);
            else x.p = (uint8_t *)ag_slurp(g, path, AGIT_MAX_OBJECT_BYTES, &x.n);
            if (!x.p) ag_fail(g, AGIT_ERR_IO, "cannot read '%s'", name);
        }
        if (t == AGIT_TREE) {
            ag_tree r;
            ag_tree_init(&r, &x);
            while (ag_tree_next(g, &r)) {}
        } else if (t == AGIT_COMMIT) {
            ag_commit c;
            ag_commit_parse(g, &x, &c);
        } else if (t == AGIT_TAG) {
            ag_tag c;
            ag_tag_parse(g, &x, &c);
        }
        if (write) ag_put_obj(g, t, x.p, x.n, &id);
        else ag_hash(t, x.p, x.n, &id);
        ag_free(x.p);
        if (g->rt->json) ag_out(g, &",{\"path\":%j,\"id\":\"%H\"}"[!comma], name, &id), comma = 1;
        else ag_out(g, "%H\n", &id);
    }
    if (g->rt->json) ag_json_end(g, "]");
}

/* ------------------------------------------------------------------ branch */

static int matches(const char *const *pat, size_t n, const char *name) {
    size_t i;
    for (i = 0; i < n; i++)
        if (ag_glob(pat[i], name, 0, 0)) return 1;
    return !n;
}

static void subject_of(agit *g, const agit_oid *id, ag_buf *b) {
    ag_obj o;
    ag_commit c;
    agit_oid x;
    b->n = 0;
    if (!ag_peel(g, id, AGIT_COMMIT, &x)) return;
    ag_get_obj(g, &x, AGIT_COMMIT, &o);
    ag_commit_parse(g, &o, &c);
    ag_put_subject(g, b, c.msg, c.msg_n);
    ag_free(c.parents), ag_free(o.p);
}

typedef struct filter {
    int which; /* 1 local, 2 remote */
    int verbose;
    const char *const *pat;
    size_t n_pat;
    const agit_oid *contains, *merged;
} filter;

static void list_branches(agit *g, const filter *f) {
    size_t n = 0, i, k = 0, width = 0;
    ag_ref_ent *a = ag_refs(g, "refs/", &n);
    const char *head = ag_head_name(g);
    const int color = ag_color(g, "color.branch", -1), json = g->rt->json;
    int comma = 0, at;
    agit_oid id;
    char **shown;
    ag_buf b = {0};
    if (!head && (f->which & 1) && !f->n_pat && !json && ag_ref(g, "HEAD", &id, 0)) { /* first in the list */
        char *from = ag_detached(g, &at);
        a = (ag_ref_ent *)ag_realloc(g, a, ag_mul(g, n + 1, sizeof *a));
        memmove(a + 1, a, n * sizeof *a);
        n++;
        memset(&a[0], 0, sizeof a[0]);
        a[0].name = ag_strdup(g, *from ? ag_str(g, "(HEAD detached %s %s)", at ? "at" : "from", from) : "(no branch)"), a[0].id = id, a[0].score = 1;
    }
    shown = AG_ARR(g, char *, n + 1);
    for (i = 0; i < n; i++) {
        const int local = ag_starts(a[i].name, "refs/heads/"), remote = ag_starts(a[i].name, "refs/remotes/");
        if (!a[i].score) {
            const char *name = local ? a[i].name + 11 : a[i].name + 13;
            if (!(local && f->which & 1) && !(remote && f->which & 2)) continue;
            if (!matches(f->pat, f->n_pat, name)) continue;
            if (f->contains && !ag_is_ancestor(g, f->contains, &a[i].id)) continue;
            if (f->merged && !ag_is_ancestor(g, &a[i].id, f->merged)) continue;
            shown[k] = remote && f->which == 3 && !json ? ag_str(g, "remotes/%s", name) : ag_strdup(g, name);
        } else shown[k] = a[i].name;
        width = AG_MAX(width, ag_columns(shown[k], strlen(shown[k])));
        a[k++] = a[i];
    }
    if (json) ag_json_begin(g, "branch", ",\"current\":%j,\"branches\":[", head);
    for (i = 0; i < k; i++) {
        const int local = ag_starts(a[i].name, "refs/heads/"), current = a[i].score || (local && head && !strcmp(head, a[i].name + 11));
        char *up = local && (f->verbose || json) ? ag_upstream(g, a[i].name + 11, 0, 0) : 0;
        const int gone = up && !ag_ref(g, up, &id, 0);
        size_t ahead = 0, behind = 0, w;
        if (up && !gone) ag_ahead_behind(g, &a[i].id, &id, &ahead, &behind);
        if (json) {
            ag_out(g, &",{\"name\":%j"[!comma], shown[i]), comma = 1;
            ag_out(g, ",\"ref\":%j,\"commit\":\"%H\",\"current\":%b,\"remote\":%b", a[i].name, &a[i].id, current, !local);
            if (a[i].sym) ag_out(g, ",\"symref\":%j", a[i].sym);
            if (local) ag_out(g, ",\"upstream\":%j", up ? ag_short_ref(up) : 0);
            if (up && !gone) ag_out(g, ",\"ahead\":%L,\"behind\":%L", (uint64_t)ahead, (uint64_t)behind);
            if (gone) ag_out(g, ",\"gone\":true");
            subject_of(g, &a[i].id, &b);
            ag_out(g, ",\"subject\":%j}", ag_cstr(g, &b));
            continue;
        }
        const int other = local && !current && ag_checked_out(g, a[i].name); /* in another working tree */
        ag_out(g, "%c %s%s%s", current ? '*' : other ? '+' : ' ', !color ? "" : current ? "\033[32m" : other ? "\033[36m" : local ? "" : "\033[31m", shown[i], color && (current || other || !local) ? "\033[m" : "");
        if (f->verbose && !a[i].sym) {
            for (w = ag_columns(shown[i], strlen(shown[i])); w < width; w++) ag_outn(g, " ", 1);
            ag_out(g, " %a ", &a[i].id);
            if (up && (f->verbose > 1 || gone || ahead || behind)) {
                ag_out(g, "[%s%s", f->verbose > 1 ? ag_short_ref(up) : "", f->verbose > 1 && (gone || ahead || behind) ? ": " : "");
                if (gone) ag_out(g, "gone");
                if (ahead) ag_out(g, "ahead %L%s", (uint64_t)ahead, behind ? ", " : "");
                if (behind) ag_out(g, "behind %L", (uint64_t)behind);
                ag_out(g, "] ");
            }
            subject_of(g, &a[i].id, &b);
            ag_out(g, "%s", ag_cstr(g, &b));
        } else if (a[i].sym) {
            for (w = ag_columns(shown[i], strlen(shown[i])); f->verbose && w < width; w++) ag_outn(g, " ", 1);
            ag_out(g, " -> %s", ag_short_ref(a[i].sym));
        }
        ag_out(g, "\n");
    }
    if (json) ag_json_end(g, "]");
}

typedef struct renaming {
    const char *from, *to, *msg;
    const agit_oid *id;
    int current;
} renaming;
static void move_ref(agit *g, void *arg) {
    const renaming *r = (const renaming *)arg;
    ag_reflog_move(g, r->from, r->to);
    ag_ref_del(g, r->from, r->id);
    ag_ref_set(g, r->to, r->id, 0, r->msg);
    if (r->current) ag_symref_set(g, "HEAD", r->to, r->msg);
}
static void move_back(agit *g, void *arg) {
    const renaming *r = (const renaming *)arg;
    ag_reflog_move(g, r->to, r->from);
    ag_reflog_move(g, 0, r->from);
    ag_ref_del(g, r->to, 0);
    ag_ref_set(g, r->from, r->id, 0, 0);
}

static void rename_branch(agit *g, const char *from, const char *to, int force) {
    char *a = ag_str(g, "refs/heads/%s", from), *b = ag_branch_ref(g, to), *file = ag_cfg_path(g, 0), *head = ag_symref(g, "HEAD");
    agit_oid id, there;
    renaming r;
    const int current = head && !strcmp(head, a), same_file = g->icase && !ag_icmp(a, b);
    int code;
    if (!strcmp(a, b)) return;
    if (!ag_ref(g, a, &id, 0)) {
        if (!current) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no branch '%s'", from);
        ag_symref_set(g, "HEAD", b, 0); /* no commit yet */
        return;
    }
    if (ag_checked_out(g, a) == 2) ag_fail(g, AGIT_ERR_CONFLICT, "'%s' is checked out in another working tree", from);
    if (!same_file && ag_ref(g, b, &there, 0)) {
        if (!force) ag_fail(g, AGIT_ERR_EXISTS, "there is a branch '%s' already", to);
        not_checked_out(g, b);
        ag_ref_del(g, b, 0);
    }
    r.from = a, r.to = b, r.id = &id, r.msg = ag_str(g, "Branch: renamed %s to %s", a, b), r.current = current;
    code = ag_try(g, move_ref, &r, 1);
    if (code) { /* the old one again */
        char msg[sizeof g->rt->msg];
        memcpy(msg, g->rt->msg, sizeof msg);
        ag_try(g, move_back, &r, 1);
        memcpy(g->rt->msg, msg, sizeof msg);
        ag_rethrow(g, code);
    }
    ag_cfg_section(g, file, ag_str(g, "branch.%s", from), ag_str(g, "branch.%s", to));
}

static void delete_branch(agit *g, const char *name, int force, int remote, int *comma) {
    char *full = ag_str(g, remote ? "refs/remotes/%s" : "refs/heads/%s", name), *up, *sym = ag_symref(g, full);
    agit_oid id, base;
    if (!sym && !ag_ref(g, full, &id, 0)) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no branch '%s'", name);
    if (sym && !ag_ref(g, full, &id, 0)) memset(&id, 0, sizeof id);
    not_checked_out(g, full);
    if (!force && !remote) {
        up = ag_upstream(g, name, 0, 0);
        if (!(up && ag_ref(g, up, &base, 0)) && !ag_ref(g, "HEAD", &base, 0)) base = id;
        if (!ag_is_ancestor(g, &id, &base)) ag_fail(g, AGIT_ERR_CONFLICT, "the branch '%s' is not fully merged; -D deletes it all the same", name);
    }
    ag_ref_del(g, full, sym ? 0 : &id);
    if (!remote) ag_cfg_section(g, ag_cfg_path(g, 0), ag_str(g, "branch.%s", name), 0);
    if (g->rt->json) ag_out(g, &",{\"name\":%j,\"was\":\"%H\"}"[!*comma], name, &id), *comma = 1;
    else if (!g->rt->quiet) ag_out(g, "Deleted %sbranch %s (was %s).\n", remote ? "remote-tracking " : "", name, sym ? sym : ag_str(g, "%a", &id));
}

void ag_cmd_branch(agit *g, ag_args *a) {
    int opt;
    const char *up = 0;
    filter f;
    int del = 0, move = 0, force = 0, list = 0, current = 0, untrack = 0, comma = 0, track = 1;
    agit_oid contains, merged;
    char *head = ag_head_name(g);
    size_t i;
    memset(&f, 0, sizeof f);
    f.which = 1;
    while ((opt = ag_next(g, a, "a=a,all r=r,remotes v=v,verbose l=l,list s=show-current d=d,delete D=D m=m,move M=M "
                                 "f=f,force t=t,track T=no-track u=u,set-upstream-to U=unset-upstream c=contains,merged "
                                 "!=q,quiet .=no-color")) != 0)
        switch (opt) {
        case 'a': f.which = 3; break;
        case 'r': f.which = 2; break;
        case 'v': f.verbose++; break;
        case 'l': list = 1; break;
        case 's': current = 1; break;
        case 'd': del = 1; break;
        case 'D': del = 1, force = 1; break;
        case 'm': move = 1; break;
        case 'M': move = 1, force = 1; break;
        case 'f': force = 1; break;
        case 't': track = 2; break;
        case 'T': track = 0; break;
        case 'u': up = ag_val(g, a); break;
        case 'U': untrack = 1; break;
        case 'c': {
            agit_oid *to = a->opt[2] == 'c' ? &contains : &merged;
            ag_rev_must(g, a->val || (a->at < a->n && *a->v[a->at] != '-') ? ag_val(g, a) : "HEAD", AGIT_COMMIT, to);
            if (to == &merged) f.merged = to;
            else f.contains = to;
            list = 1;
            break;
        }
        }
    if (current) {
        if (g->rt->json) ag_json_all(g, "branch", ",\"current\":%j", head);
        else if (head) ag_out(g, "%s\n", head);
        return;
    }
    if (del) {
        if (!a->n_rest) ag_fail(g, AGIT_ERR_ARG, "which branch?");
        if (g->rt->json) ag_json_begin(g, "branch", ",\"deleted\":[");
        for (i = 0; i < a->n_rest; i++) delete_branch(g, a->rest[i], force, f.which == 2, &comma);
        if (g->rt->json) ag_json_end(g, "]");
        return;
    }
    if (move) {
        if (a->n_rest < 1 || a->n_rest > 2) ag_fail(g, AGIT_ERR_ARG, "-m needs a new name, and may have the old one before it");
        if (a->n_rest == 1 && !head) ag_fail(g, AGIT_ERR_ARG, "HEAD is detached: say which branch to rename");
        rename_branch(g, a->n_rest == 2 ? a->rest[0] : head, a->rest[a->n_rest - 1], force);
    } else if (up || untrack) {
        const char *b = a->n_rest ? a->rest[0] : head;
        agit_oid id;
        char *full;
        if (!b || !ag_ref(g, ag_str(g, "refs/heads/%s", b), &id, 0)) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no branch '%s'", b ? b : "HEAD");
        if (up) {
            if (!ag_dwim(g, up, &id, &full) || (!ag_starts(full, "refs/remotes/") && !ag_starts(full, "refs/heads/"))) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no branch '%s'", up);
            ag_track(g, b, full);
        } else {
            char *file = ag_cfg_path(g, 0);
            const int n = ag_cfg_set(g, file, ag_str(g, "branch.%s.remote", b), 0, 1, 0) + ag_cfg_set(g, file, ag_str(g, "branch.%s.merge", b), 0, 1, 0);
            if (!n) ag_fail(g, AGIT_ERR_NOTFOUND, "the branch '%s' has no upstream", b);
        }
    } else if (!list && a->n_rest) {
        if (a->n_rest > 2) ag_fail(g, AGIT_ERR_ARG, "branch takes a name and where it starts");
        ag_new_branch(g, a->rest[0], a->n_rest > 1 ? a->rest[1] : head ? head : "HEAD", force, track);
    } else {
        f.pat = a->rest, f.n_pat = a->n_rest;
        list_branches(g, &f);
        return;
    }
    if (g->rt->json) ag_json_all(g, "branch", ",\"name\":%j", a->n_rest ? a->rest[move ? a->n_rest - 1 : 0] : head);
}

/* ------------------------------------------------------------------ tag */

static int cmp_version(const char *a, const char *b) { /* v1.9 before v1.10 */
    while (*a && *b) {
        const size_t m = strspn(a, "0123456789"), n = strspn(b, "0123456789");
        if (m && n) {
            size_t i = 0, j = 0;
            int c;
            while (i + 1 < m && a[i] == '0') i++;
            while (j + 1 < n && b[j] == '0') j++;
            if (m - i != n - j) return m - i < n - j ? -1 : 1;
            c = memcmp(a + i, b + j, m - i);
            if (c) return c;
            a += m, b += n;
            continue;
        }
        if (*a != *b) break;
        a++, b++;
    }
    return (uint8_t)*a - (uint8_t)*b;
}

typedef struct tag_line {
    ag_ref_ent *e;
    int64_t date;
} tag_line;
static int by_version(const void *x, const void *y) {
    const char *a = ((const tag_line *)x)->e->name, *b = ((const tag_line *)y)->e->name;
    const int c = cmp_version(a, b);
    return c ? c : strcmp(a, b);
}
static int by_date(const void *x, const void *y) {
    const tag_line *a = (const tag_line *)x, *b = (const tag_line *)y;
    return a->date != b->date ? (a->date < b->date ? -1 : 1) : strcmp(a->e->name, b->e->name);
}
static int by_version_down(const void *x, const void *y) {
    const char *a = ((const tag_line *)x)->e->name, *b = ((const tag_line *)y)->e->name;
    const int c = cmp_version(b, a);
    return c ? c : strcmp(a, b);
}
static int by_date_down(const void *x, const void *y) {
    const tag_line *a = (const tag_line *)x, *b = (const tag_line *)y;
    return a->date != b->date ? (a->date > b->date ? -1 : 1) : strcmp(a->e->name, b->e->name);
}

/* date and message of a tag, or of the commit it is */
static void tag_facts(agit *g, const agit_oid *id, ag_time *when, ag_buf *msg, ag_buf *all) {
    ag_obj o;
    memset(when, 0, sizeof *when), msg->n = 0;
    ag_get_obj(g, id, 0, &o);
    if (o.type == AGIT_TAG) {
        ag_tag t;
        ag_tag_parse(g, &o, &t);
        if (t.has_tagger) *when = t.tagger.when;
        ag_put_subject(g, msg, t.msg, t.msg_n);
        if (all) ag_put(g, all, t.msg, t.msg_n);
    } else if (o.type == AGIT_COMMIT) {
        ag_commit c;
        ag_commit_parse(g, &o, &c);
        *when = c.committer.when;
        ag_put_subject(g, msg, c.msg, c.msg_n);
        if (all) ag_put(g, all, c.msg, c.msg_n);
        ag_free(c.parents);
    }
    ag_free(o.p);
}

static void list_tags(agit *g, const char *const *pat, size_t n_pat, const char *sort, int lines, const agit_oid *at) {
    size_t n = 0, i, k = 0;
    ag_ref_ent *a = ag_refs(g, "refs/tags/", &n);
    tag_line *t = AG_ARR(g, tag_line, n + 1);
    const int down = *sort == '-';
    int comma = 0;
    ag_buf b = {0}, text = {0};
    ag_time when;
    sort += down;
    for (i = 0; i < n; i++) {
        agit_oid x;
        if (!matches(pat, n_pat, a[i].name + 10)) continue;
        if (at && !ag_oid_eq(&a[i].id, at) && !(ag_peel(g, &a[i].id, AGIT_COMMIT, &x) && ag_oid_eq(&x, at))) continue;
        t[k].e = &a[i], t[k].date = 0;
        if (ag_ends(sort, "date")) tag_facts(g, &a[i].id, &when, &b, 0), t[k].date = when.t;
        k++;
    }
    if (!strcmp(sort, "version:refname") || !strcmp(sort, "v:refname")) {
        if (k) qsort(t, k, sizeof *t, down ? by_version_down : by_version);
    } else if (!strcmp(sort, "creatordate") || !strcmp(sort, "taggerdate")) {
        if (k) qsort(t, k, sizeof *t, down ? by_date_down : by_date);
    } else if (strcmp(sort, "refname")) ag_fail(g, AGIT_ERR_ARG, "--sort is refname, version:refname or creatordate, with '-' in front for the other way");
    else if (down)
        for (i = 0; i < k / 2; i++) {
            const tag_line x = t[i];
            t[i] = t[k - 1 - i], t[k - 1 - i] = x;
        }
    if (g->rt->json) ag_json_begin(g, "tag", ",\"tags\":[");
    for (i = 0; i < k; i++) {
        const ag_ref_ent *e = t[i].e;
        uint64_t size;
        agit_oid x;
        if (!g->rt->json && !lines) {
            ag_out(g, "%s\n", e->name + 10);
            continue;
        }
        text.n = 0;
        tag_facts(g, &e->id, &when, &b, &text);
        if (!g->rt->json) {
            const char *s = ag_cstr(g, &text);
            int k;
            s += strspn(s, "\n");
            ag_out(g, "%-15s ", e->name + 10);
            for (k = 0; k < lines && *s; k++) {
                const size_t len = strcspn(s, "\n");
                ag_out(g, k ? "\n    %S" : "%S", s, len);
                s += len, s += *s == '\n';
            }
            ag_out(g, "\n");
            continue;
        }
        ag_out(g, &",{\"name\":%j"[!comma], e->name + 10), comma = 1;
        ag_out(g, ",\"id\":\"%H\",\"type\":\"%s\"", &e->id, ag_type_name(ag_header(g, &e->id, &size)));
        if (ag_peel(g, &e->id, AGIT_COMMIT, &x)) ag_out(g, ",\"commit\":\"%H\"", &x);
        ag_out(g, ",\"subject\":%j", ag_cstr(g, &b));
        b.n = 0;
        if (when.t) ag_date_put(g, &b, when, "iso-strict"), ag_out(g, ",\"date\":%j", ag_cstr(g, &b));
        ag_out(g, "}");
    }
    if (g->rt->json) ag_json_end(g, "]");
}

void ag_message(agit *g, ag_buf *b, const char *text, int file) { /* -m and -F, a paragraph each */
    if (b->n) ag_putc(g, b, '\n');
    if (file) {
        ag_buf in = {0};
        size_t n = 0;
        if (!strcmp(text, "-")) ag_read_all(g, &in, 1 << 24);
        else if (!(in.p = ag_slurp(g, ag_abs(g, text), 1 << 24, &n))) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no file '%s'", text);
        else in.n = n;
        if (in.n && memchr(in.p, 0, in.n)) ag_fail(g, AGIT_ERR_ARG, "the message has a zero byte");
        ag_put(g, b, in.p, in.n);
        ag_free(in.p);
    } else ag_puts(g, b, text);
    if (b->n && b->p[b->n - 1] != '\n') ag_putc(g, b, '\n');
}

void ag_cmd_tag(agit *g, ag_args *a) {
    int opt;
    const char *sort = ag_get(g, "tag.sort"), *name;
    int annotate = 0, force = 0, del = 0, list = 0, lines = 0, has_msg = 0, sign = ag_get_bool(g, "tag.gpgsign", 0), comma = 0, had;
    agit_oid at, id, old;
    const agit_oid *points = 0;
    ag_buf msg = {0}, out = {0};
    size_t i;
    char *ref;
    uint64_t size;
    int type;
    if (!sort) sort = "refname";
    while ((opt = ag_next(g, a, "a=a,annotate m=m,message F=F,file f=f,force d=d,delete l=l,list n=n s=sort p=points-at "
                                 "S=s,sign N=no-sign")) != 0)
        switch (opt) {
        case 'a': annotate = 1; break;
        case 'm': ag_message(g, &msg, ag_val(g, a), 0), has_msg = 1; break;
        case 'F': ag_message(g, &msg, ag_val(g, a), 1), has_msg = 1; break;
        case 'f': force = 1; break;
        case 'd': del = 1; break;
        case 'l': list = 1; break;
        case 'n': list = 1, lines = a->more && *a->more ? (int)(ag_val_int(g, a) & 0xFFFF) : 1; break;
        case 's': sort = ag_val(g, a), list = 1; break;
        case 'p': ag_rev_must(g, ag_val(g, a), 0, &at), points = &at, list = 1; break;
        case 'S': sign = 1; break;
        case 'N': sign = 0; break;
        }
    if (del) {
        if (!a->n_rest) ag_fail(g, AGIT_ERR_ARG, "which tag?");
        if (g->rt->json) ag_json_begin(g, "tag", ",\"deleted\":[");
        for (i = 0; i < a->n_rest; i++) {
            ref = ag_str(g, "refs/tags/%s", a->rest[i]);
            if (!ag_ref(g, ref, &id, 0)) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no tag '%s'", a->rest[i]);
            ag_ref_del(g, ref, &id);
            if (g->rt->json) ag_out(g, &",{\"name\":%j,\"was\":\"%H\"}"[!comma], a->rest[i], &id), comma = 1;
            else ag_out(g, "Deleted tag '%s' (was %a)\n", a->rest[i], &id);
        }
        if (g->rt->json) ag_json_end(g, "]");
        return;
    }
    if (list || !a->n_rest) {
        if (annotate || has_msg) ag_fail(g, AGIT_ERR_ARG, "a name for the tag is missing");
        list_tags(g, a->rest, a->n_rest, sort, lines, points);
        return;
    }
    if (a->n_rest > 2) ag_fail(g, AGIT_ERR_ARG, "tag takes a name and an object");
    name = a->rest[0], ref = ag_str(g, "refs/tags/%s", name);
    if (!ag_ref_ok(ref, 0) || *name == '-' || !strcmp(name, "HEAD")) ag_fail(g, AGIT_ERR_ARG, "'%s' is not a valid name of a tag", name);
    if (sign) ag_fail(g, AGIT_ERR_UNSUPPORTED, "signed tags are not supported; --no-sign makes one without");
    ag_rev_must(g, a->n_rest > 1 ? a->rest[1] : "HEAD", 0, &id);
    type = ag_header(g, &id, &size);
    if (!type) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no object %H", &id);
    had = ag_ref(g, ref, &old, 0);
    if (had && !force) ag_fail(g, AGIT_ERR_EXISTS, "there is a tag '%s' already", name);
    if (annotate || has_msg) {
        const char *text = ag_clean_message(g, ag_cstr(g, &msg), 0);
        if (!has_msg) ag_fail(g, AGIT_ERR_ARG, "an annotated tag needs a message: -m or -F");
        ag_fmt(g, &out, "object %H\ntype %s\ntag %s\ntagger %s\n\n%s", &id, ag_type_name(type), name, ag_ident(g, 0, 0, 1), text);
        ag_put_obj(g, AGIT_TAG, out.p, out.n, &id);
    }
    if (!had) memset(&old, 0, sizeof old);
    ag_ref_set(g, ref, &id, &old, 0);
    if (g->rt->json) {
        ag_json_begin(g, "tag", ",\"name\":%j,\"id\":\"%H\",\"type\":\"%s\"", name, &id, ag_type_name(ag_header(g, &id, &size)));
        ag_json_end(g, "");
    } else if (had && !ag_oid_eq(&old, &id)) ag_out(g, "Updated tag '%s' (was %a)\n", name, &old);
}
