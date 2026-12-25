/*
 * agit_tree.c - the commands about the working tree and the index: status, add, rm, mv, commit,
 * checkout, switch, restore, reset. What they print is what git prints.
 */
#include "agit_internal.h"

#include <stdlib.h>

static const agit_oid zero = {{0}};

/* of a commit, not of a tag or a tree: there is no going on without it. tree NULL: it only has to be a commit */
static void tree_of(agit *g, const agit_oid *id, agit_oid *tree) {
    uint64_t size;
    const int t = ag_header(g, id, &size);
    if (!t) ag_fail(g, AGIT_ERR_NOTFOUND, "object %H not found", id);
    if (t != AGIT_COMMIT || (tree && !ag_peel(g, id, AGIT_TREE, tree))) ag_fail(g, AGIT_ERR_CORRUPT, "the object %H is a %s, not a commit", id, ag_type_name(t));
}

/* the tree of HEAD; 0 (and all zeros) before the first commit */
static int head_tree(agit *g, agit_oid *commit, agit_oid *tree) {
    *commit = *tree = zero;
    if (!ag_ref(g, "HEAD", commit, 0)) return 0;
    tree_of(g, commit, tree);
    return 1;
}

static int state(agit *g, const char *name) { /* .git/MERGE_HEAD and the like */
    ag_stat st;
    return ag_lstat(g, ag_own(g, g->dir, name), &st) != AG_NONE;
}

static void end_merge(agit *g, int now) { /* 0: only whether these files are what they should be */
    const char *name;
    AG_EACH(name, "MERGE_HEAD\0MERGE_MSG\0MERGE_MODE\0AUTO_MERGE\0SQUASH_MSG\0CHERRY_PICK_HEAD\0REVERT_HEAD\0") now ? ag_unlink(g, ag_str(g, "%s/%s", g->dir, name)) : state(g, name);
}

static void put_line(agit *g, ag_buf *b, const agit_oid *id) { /* the first line of a commit's message */
    ag_obj o;
    ag_commit c;
    ag_get_obj(g, id, AGIT_COMMIT, &o);
    ag_commit_parse(g, &o, &c);
    ag_put_subject(g, b, c.msg, c.msg_n);
    ag_free(c.parents), ag_free(o.p);
}

/* ------------------------------------------------------------------ status */

typedef struct row {
    char *path, *old_path;
    char x, y; /* index against HEAD, working tree against index; ' ' the same */
    int unmerged; /* the stages there are, as bits */
} row;

typedef struct state_of {
    ag_changes staged, work;
    row *a;
    size_t n;
    ag_paths out, ignored;
    agit_oid head;
    int has_head, merging;
} state_of;

static int cmp_row(const void *a, const void *b) { return strcmp(((const row *)a)->path, ((const row *)b)->path); }

static void examine(agit *g, state_of *s, ag_index *ix, ag_specs *specs, int untracked, int ignored) {
    agit_oid tree;
    ag_ignore *ig = ag_ignore_new(g);
    size_t i, k;
    memset(s, 0, sizeof *s);
    s->has_head = head_tree(g, &s->head, &tree);
    s->merging = state(g, "MERGE_HEAD");
    ag_diff_index(g, s->has_head ? &tree : 0, ix, specs, &s->staged);
    if (ag_get_bool(g, "status.renames", ag_get_bool(g, "diff.renames", 1))) ag_renames(g, &s->staged, ig, ix);
    ag_diff_work(g, ix, ig, specs, &s->work);
    s->a = (row *)ag_zalloc(g, ag_mul(g, s->staged.n + s->work.n + 1, sizeof *s->a));
    for (i = 0; i < s->staged.n; i++) {
        const ag_change *c = &s->staged.a[i];
        s->a[i].path = c->path, s->a[i].old_path = c->old_path, s->a[i].x = (char)c->status, s->a[i].y = ' ';
    }
    s->n = i;
    if (s->n) qsort(s->a, s->n, sizeof *s->a, cmp_row);
    for (i = k = 0; i < s->work.n; i++) {
        const ag_change *c = &s->work.a[i];
        row *r;
        size_t at;
        int found, stage;
        while (k < s->staged.n && strcmp(s->a[k].path, c->path) < 0) k++;
        if (k < s->staged.n && !strcmp(s->a[k].path, c->path)) r = &s->a[k];
        else r = &s->a[s->n++], r->path = c->path, r->x = ' ';
        r->y = (char)c->status;
        if (c->status != 'U') continue;
        for (stage = 1; stage < 4; stage++) {
            at = ag_index_pos(ix, c->path, stage, &found);
            (void)at;
            if (found) r->unmerged |= 1 << (stage - 1);
        }
        r->x = " DAUUDAU"[r->unmerged], r->y = " DUDAUAU"[r->unmerged];
    }
    if (s->n) qsort(s->a, s->n, sizeof *s->a, cmp_row);
    if (untracked || ignored) ag_untracked(g, ix, ig, specs, untracked > 1, untracked ? &s->out : 0, ignored ? &s->ignored : 0);
}

static const char *what_happened(int bits) {
    const char *s = "\0both deleted:\0added by us:\0deleted by them:\0added by them:\0deleted by us:\0both added:\0both modified:";
    while (bits--) s += strlen(s) + 1;
    return s;
}

/* to standard output, as "status" and after a checkout */
static void print_tracking(agit *g, const char *branch, int hints) {
    char *up = ag_upstream(g, branch, 0, 0);
    const char *name;
    agit_oid a, b;
    size_t ahead, behind;
    if (!up) return;
    name = ag_short_ref(up);
    if (!ag_ref(g, up, &b, 0)) {
        ag_out(g, "Your branch is based on '%s', but the upstream is gone.\n", name);
        if (hints) ag_out(g, "  (use \"git branch --unset-upstream\" to fixup)\n");
        return;
    }
    if (!ag_ref(g, "HEAD", &a, 0)) return;
    ag_ahead_behind(g, &a, &b, &ahead, &behind);
    if (!ahead && !behind) ag_out(g, "Your branch is up to date with '%s'.\n", name);
    else if (!behind) {
        ag_out(g, "Your branch is ahead of '%s' by %L commit%s.\n", name, (uint64_t)ahead, ahead > 1 ? "s" : "");
        if (hints) ag_out(g, "  (use \"git push\" to publish your local commits)\n");
    } else if (!ahead) {
        ag_out(g, "Your branch is behind '%s' by %L commit%s, and can be fast-forwarded.\n", name, (uint64_t)behind, behind > 1 ? "s" : "");
        if (hints) ag_out(g, "  (use \"git pull\" to update your local branch)\n");
    } else {
        ag_out(g, "Your branch and '%s' have diverged,\nand have %L and %L different commits each, respectively.\n", name, (uint64_t)ahead, (uint64_t)behind);
        if (hints) ag_out(g, "  (use \"git pull\" if you want to integrate the remote branch with yours)\n");
    }
}

static void print_changes(agit *g, const ag_changes *c, int color) {
    size_t i;
    for (i = 0; i < c->n; i++) {
        const ag_change *x = &c->a[i];
        const char *what = x->status == 'A' ? "new file:   " : x->status == 'D' ? "deleted:    " : x->status == 'R' ? "renamed:    " : x->status == 'T' ? "typechange: " : "modified:   ";
        if (x->status == 'U') continue;
        ag_out(g, "\t%s%s%s%s%s%s\n", color ? (color > 1 ? "\033[31m" : "\033[32m") : "", what, x->old_path ? ag_quoted(g, ag_rel(g, x->old_path)) : "", x->old_path ? " -> " : "", ag_quoted(g, ag_rel(g, x->path)), color ? "\033[m" : "");
    }
    ag_out(g, "\n");
}

static void print_paths(agit *g, const ag_paths *p, int color) {
    size_t i;
    for (i = 0; i < p->n; i++) ag_out(g, "\t%s%s%s\n", color ? "\033[31m" : "", ag_quoted(g, ag_rel(g, p->a[i])), color ? "\033[m" : "");
    ag_out(g, "\n");
}

static void print_long(agit *g, const state_of *s, int untracked, int amend) {
    const int color = ag_color(g, "color.status", -1);
    const char *branch = ag_head_name(g);
    size_t i, unmerged = 0, staged = 0, work = 0;
    int gone = 0, at, both = 0, one = 0;
    for (i = 0; i < s->n; i++) {
        unmerged += s->a[i].unmerged != 0;
        both |= s->a[i].unmerged == 1, one |= s->a[i].unmerged == 3 || s->a[i].unmerged == 5;
    }
    for (i = 0; i < s->staged.n; i++) staged += s->staged.a[i].status != 'U';
    for (i = 0; i < s->work.n; i++) work += s->work.a[i].status != 'U', gone |= s->work.a[i].status == 'D';
    if (branch) ag_out(g, "On branch %s\n", branch);
    else {
        const char *from = ag_detached(g, &at);
        if (*from) ag_out(g, "%sHEAD detached %s %s%s\n", color ? "\033[31m" : "", at ? "at" : "from", color ? "\033[m" : "", from);
        else ag_out(g, "Not currently on any branch.\n");
    }
    if (branch) {
        const size_t n = g->rt->out.n;
        if (s->has_head) print_tracking(g, branch, 1);
        if (g->rt->out.n != n) ag_out(g, "\n");
    }
    if (s->merging)
        ag_out(g, unmerged ? "You have unmerged paths.\n  (fix conflicts and run \"git commit\")\n  (use \"git merge --abort\" to abort the merge)\n\n"
                           : "All conflicts fixed but you are still merging.\n  (use \"git commit\" to conclude merge)\n\n");
    if (!s->has_head) ag_out(g, "\nNo commits yet\n\n");
    if (staged) {
        ag_out(g, "Changes to be committed:\n");
        if (!s->merging) ag_out(g, s->has_head ? "  (use \"git restore --staged <file>...\" to unstage)\n" : "  (use \"git rm --cached <file>...\" to unstage)\n");
        print_changes(g, &s->staged, color ? 1 : 0);
    }
    if (unmerged) {
        ag_out(g, "Unmerged paths:\n");
        if (!s->merging) ag_out(g, s->has_head ? "  (use \"git restore --staged <file>...\" to unstage)\n" : "  (use \"git rm --cached <file>...\" to unstage)\n");
        ag_out(g, !both && !one                ? "  (use \"git add <file>...\" to mark resolution)\n"
                  : both && !one && unmerged == 1 ? "  (use \"git rm <file>...\" to mark resolution)\n"
                                                  : "  (use \"git add/rm <file>...\" as appropriate to mark resolution)\n");
        for (i = 0; i < s->n; i++)
            if (s->a[i].unmerged) ag_out(g, "\t%s%-17s%s%s\n", color ? "\033[31m" : "", what_happened(s->a[i].unmerged), ag_quoted(g, ag_rel(g, s->a[i].path)), color ? "\033[m" : "");
        ag_out(g, "\n");
    }
    if (work) {
        ag_out(g, "Changes not staged for commit:\n  (use \"git add%s <file>...\" to update what will be committed)\n  (use \"git restore <file>...\" to discard changes in working directory)\n", gone ? "/rm" : "");
        print_changes(g, &s->work, color ? 2 : 0);
    }
    if (s->out.n) ag_out(g, "Untracked files:\n  (use \"git add <file>...\" to include in what will be committed)\n"), print_paths(g, &s->out, color);
    if (s->ignored.n) ag_out(g, "Ignored files:\n  (use \"git add -f <file>...\" to include in what will be committed)\n"), print_paths(g, &s->ignored, color);
    if (!untracked && staged) ag_out(g, "Untracked files not listed (use -u option to show untracked files)\n");
    if (staged || (s->merging && !unmerged)) return;
    if (amend) ag_out(g, "No changes\n");
    else if (work || unmerged) ag_out(g, "no changes added to commit (use \"git add\" and/or \"git commit -a\")\n");
    else if (s->out.n) ag_out(g, "nothing added to commit but untracked files present (use \"git add\" to track)\n");
    else if (!s->has_head) ag_out(g, "nothing to commit (create/copy files and use \"git add\" to track)\n");
    else if (!untracked) ag_out(g, "nothing to commit (use -u to show untracked files)\n");
    else ag_out(g, "nothing to commit, working tree clean\n");
}

static void short_path(agit *g, const char *path, int full, int z, char end) {
    ag_buf b = {0};
    if (!full) path = ag_rel(g, path);
    if (z) ag_puts(g, &b, path);
    else ag_quote(g, &b, path, 1);
    ag_outn(g, b.p, b.n);
    ag_outn(g, &end, 1);
    ag_free(b.p);
}

static void print_short(agit *g, const state_of *s, int header, int full, int z) {
    const int color = full ? 0 : ag_color(g, "color.status", -1);
    const char end = (char)(z ? 0 : '\n'), *branch = ag_head_name(g), *red = color ? "\033[31m" : "", *green = color ? "\033[32m" : "", *off = color ? "\033[m" : "";
    size_t i;
    if (header) {
        char *up = branch ? ag_upstream(g, branch, 0, 0) : 0;
        agit_oid id;
        ag_out(g, "## %s%s%s%s", s->has_head ? "" : "No commits yet on ", green, branch ? branch : "HEAD (no branch)", off);
        if (up) {
            ag_out(g, "...%s%s%s", red, ag_short_ref(up), off);
            if (!ag_ref(g, up, &id, 0)) ag_out(g, " [gone]");
            else if (s->has_head) {
                size_t ahead, behind;
                ag_ahead_behind(g, &s->head, &id, &ahead, &behind);
                if (ahead || behind) ag_out(g, " [");
                if (ahead) ag_out(g, "ahead %s%L%s%s", green, (uint64_t)ahead, off, behind ? ", " : "");
                if (behind) ag_out(g, "behind %s%L%s", red, (uint64_t)behind, off);
                if (ahead || behind) ag_out(g, "]");
            }
        }
        ag_outn(g, &end, 1);
    }
    for (i = 0; i < s->n; i++) {
        const row *r = &s->a[i];
        ag_out(g, "%s%c%s%s%c%s ", r->x != ' ' ? r->unmerged ? red : green : "", r->x, r->x != ' ' ? off : "", r->y != ' ' ? red : "", r->y, r->y != ' ' ? off : "");
        if (r->old_path && !z) short_path(g, r->old_path, full, 0, ' '), ag_out(g, "-> ");
        short_path(g, r->path, full, z, end);
        if (r->old_path && z) short_path(g, r->old_path, full, 1, 0);
    }
    for (i = 0; i < s->out.n; i++) ag_out(g, "%s??%s ", red, off), short_path(g, s->out.a[i], full, z, end);
    for (i = 0; i < s->ignored.n; i++) ag_out(g, "%s!!%s ", red, off), short_path(g, s->ignored.a[i], full, z, end);
}

static void json_paths(agit *g, const char *key, const ag_paths *p) {
    size_t i;
    ag_out(g, ",\"%s\":[", key);
    for (i = 0; i < p->n; i++) ag_out(g, &",%j"[!i], p->a[i]);
    ag_out(g, "]");
}

static void json_changes(agit *g, const char *key, const ag_changes *c) {
    size_t i;
    int comma = 0;
    ag_out(g, ",\"%s\":[", key);
    for (i = 0; i < c->n; i++) {
        if (c->a[i].status == 'U') continue;
        ag_out(g, &",{\"status\":\"%c\",\"path\":%j"[!comma], c->a[i].status, c->a[i].path);
        if (c->a[i].old_path) ag_out(g, ",\"old_path\":%j", c->a[i].old_path);
        ag_out(g, "}");
        comma = 1;
    }
    ag_out(g, "]");
}

static void print_json(agit *g, const state_of *s) {
    const char *branch = ag_head_name(g);
    char *up = branch ? ag_upstream(g, branch, 0, 0) : 0;
    agit_oid id;
    size_t i;
    int comma = 0;
    ag_json_begin(g, "status", ",\"branch\":%j,\"commit\":%i,\"upstream\":%j", branch, s->has_head ? &s->head : 0, up ? ag_short_ref(up) : 0);
    if (up && s->has_head && ag_ref(g, up, &id, 0)) {
        size_t ahead, behind;
        ag_ahead_behind(g, &s->head, &id, &ahead, &behind);
        ag_out(g, ",\"ahead\":%L,\"behind\":%L", (uint64_t)ahead, (uint64_t)behind);
    }
    ag_out(g, ",\"merging\":%b,\"clean\":%b", s->merging, !(s->n || s->out.n));
    json_changes(g, "staged", &s->staged), json_changes(g, "unstaged", &s->work);
    ag_out(g, ",\"unmerged\":[");
    for (i = 0; i < s->n; i++) {
        const char *what = what_happened(s->a[i].unmerged);
        if (!*what) continue;
        ag_out(g, &",{\"path\":%j,\"conflict\":\"%S\"}"[!comma], s->a[i].path, what, strlen(what) - 1);
        comma = 1;
    }
    ag_out(g, "]");
    json_paths(g, "untracked", &s->out), json_paths(g, "ignored", &s->ignored);
    ag_json_end(g, "");
}

void ag_cmd_status(agit *g, ag_args *a) {
    int opt;
    const char *how = ag_get(g, "status.showuntrackedfiles");
    int form = ag_get_bool(g, "status.short", 0), header = -1, ignored = 0, z = 0;
    ag_specs s;
    ag_index *ix;
    state_of st;
    int untracked;
    while ((opt = ag_next(g, a, "s=s,short l=long p=porcelain b=b,branch B=no-branch i=ignored z=z u=u U=untracked-files "
                                 ".=ahead-behind,no-column,no-renames")) != 0)
        switch (opt) {
        case 's': form = 1; break;
        case 'l': form = 0; break;
        case 'p': {
            const char *v = a->val ? ag_val(g, a) : "v1";
            if (strcmp(v, "v1") && strcmp(v, "1")) ag_fail(g, AGIT_ERR_UNSUPPORTED, "--porcelain=%s: only v1 is supported; --json says more", v);
            form = 2;
            break;
        }
        case 'b': header = 1; break;
        case 'B': header = 0; break;
        case 'i': ignored = 1, a->val = 0; break;
        case 'z': z = 1, form = form ? form : 2; break;
        case 'u': how = *a->more ? ag_val(g, a) : "all"; break;
        case 'U': how = a->val ? ag_val(g, a) : "all"; break;
        }
    untracked = !how || !strcmp(how, "normal") ? 1 : !strcmp(how, "all") ? 2 : !strcmp(how, "no") ? 0 : ag_bool(how) >= 0 ? ag_bool(how) : 1;
    if (header < 0) header = form != 2 && ag_get_bool(g, "status.branch", 0);
    ag_need_work(g);
    ag_specs_parse(g, &s, a->rest, a->n_rest);
    ix = ag_index_read(g, 0);
    examine(g, &st, ix, &s, untracked, ignored);
    if (g->rt->json) print_json(g, &st);
    else if (form) print_short(g, &st, header, form == 2 || !ag_get_bool(g, "status.relativepaths", 1), z);
    else print_long(g, &st, untracked, 0);
    ag_index_refresh(g, ix);
}

/* ------------------------------------------------------------------ add */

typedef struct adding {
    ag_index *ix;
    ag_ignore *ig;
    int verbose, dry, intent;
    ag_paths added, removed;
    ag_ent *fresh; /* new entries, put into the index all at once */
    size_t n, cap;
} adding;

static void note_path(agit *g, ag_paths *l, const char *path) {
    AG_ROOM(g, l->a, l->n, l->cap, char *);
    l->a[l->n++] = ag_strdup(g, path);
}

static uint32_t old_mode(const ag_index *ix, const char *path) { /* also of one that is not merged */
    size_t at = ag_index_pos(ix, path, 0, 0);
    return at < ix->n && !strcmp(ix->a[at].path, path) ? ix->a[at].mode : 0;
}

static void add_file(agit *g, adding *a, const char *path) {
    ag_stat st;
    ag_ent e, *x;
    size_t n = strlen(path);
    char *p = ag_strndup(g, path, n && path[n - 1] == '/' ? n - 1 : n);
    memset(&e, 0, sizeof e);
    ag_tick(g);
    if (!ag_path_ok(g, p, 1)) ag_fail(g, AGIT_ERR_SECURITY, "%s cannot be in a repository: a forbidden name", ag_quoted(g, p));
    if (ag_wstat(g, a->ix, p, &st) == AG_NONE) return; /* gone in the meantime */
    e.mode = old_mode(a->ix, p);
    if (st.kind == AG_DIR && path[n - 1] == '/' && !e.mode) ag_note(g, "warning: %s is a repository of its own: only the name of its commit is added", ag_quoted(g, p));
    e.mode = ag_file_mode(g, e.mode ? &e : 0, &st);
    x = ag_index_get(a->ix, p);
    if (a->intent && x && !a->dry) return; /* it is known already */
    if (a->verbose) ag_out(g, "add '%s'\n", p);
    note_path(g, &a->added, p);
    if (a->dry) return;
    if (a->intent) ag_put_obj(g, AGIT_BLOB, "", 0, &e.id), e.ext = AG_ITA;
    else ag_hash_file(g, a->ig, a->ix, p, &st, e.mode, 1, &e.id), ag_index_stat(&e, &st);
    if (x) {
        e.path = x->path;
        *x = e;
        a->ix->changed = 1;
        return;
    }
    e.path = p;
    AG_ROOM(g, a->fresh, a->n, a->cap, ag_ent);
    a->fresh[a->n++] = e;
}

static int cmp_ent(const void *a, const void *b) {
    const ag_ent *x = (const ag_ent *)a, *y = (const ag_ent *)b;
    const int c = strcmp(x->path, y->path);
    return c ? c : (int)AG_STAGE(x) - (int)AG_STAGE(y); /* the three of a conflict stay in order */
}

static void put_fresh(agit *g, adding *a) {
    size_t i, before;
    if (a->n < 16) {
        for (i = 0; i < a->n; i++) {
            ag_ent *x = ag_index_add(g, a->ix, a->fresh[i].path);
            a->fresh[i].path = x->path;
            *x = a->fresh[i];
        }
        return;
    }
    for (i = 0; i < a->n; i++) { /* what is in the way: a file where a directory is now, stages, and the other way round */
        char *up = ag_strdup(g, a->fresh[i].path), *s;
        ag_index_remove(a->ix, up);
        while ((s = strrchr(up, '/')) != 0) *s = 0, ag_index_remove(a->ix, up);
        ag_free(up);
        if (ag_index_below(g, a->ix, a->fresh[i].path)) {
            ag_ent *x = ag_index_add(g, a->ix, a->fresh[i].path);
            a->fresh[i].path = x->path;
            *x = a->fresh[i];
            a->fresh[i--] = a->fresh[--a->n];
        }
    }
    before = a->ix->n;
    for (i = 0; i < a->n; i++) {
        ag_ent *x = ag_index_put(g, a->ix, a->fresh[i].path);
        a->fresh[i].path = x->path;
        *x = a->fresh[i];
    }
    if (a->ix->n != before) qsort(a->ix->a, a->ix->n, sizeof *a->ix->a, cmp_ent), a->ix->changed = 1;
}

/* the index as the files that are tracked: what "add -u" and "commit -a" do */
static void add_tracked(agit *g, adding *a, ag_specs *s) {
    ag_changes c;
    size_t i;
    memset(&c, 0, sizeof c);
    ag_diff_work(g, a->ix, a->ig, s, &c);
    for (i = 0; i < c.n; i++) {
        const char *path = c.a[i].path;
        ag_stat st;
        const int kind = ag_wstat(g, a->ix, path, &st);
        if (kind == AG_FILE || kind == AG_LINK || (kind == AG_DIR && AG_IS_SUB(old_mode(a->ix, path)))) {
            add_file(g, a, path);
            continue;
        }
        if (a->verbose) ag_out(g, "remove '%s'\n", path);
        note_path(g, &a->removed, path);
        if (!a->dry) ag_index_remove(a->ix, path);
    }
}

static void add_json(agit *g, const ag_paths *added, const ag_paths *removed, const ag_paths *ignored) {
    ag_json_begin(g, "add", "");
    json_paths(g, "added", added), json_paths(g, "removed", removed), json_paths(g, "ignored", ignored);
    ag_json_end(g, "");
}

void ag_cmd_add(agit *g, ag_args *a) {
    int opt;
    int all = 0, update = 0, force = 0, chmod_ = 0;
    adding x;
    ag_specs s;
    ag_paths out, ignored;
    size_t i;
    memset(&x, 0, sizeof x), memset(&out, 0, sizeof out), memset(&ignored, 0, sizeof ignored);
    while ((opt = ag_next(g, a, "A=A,all u=u,update f=f,force n=n,dry-run v=v,verbose N=N,intent-to-add c=chmod")) != 0)
        switch (opt) {
        case 'A': all = 1; break;
        case 'u': update = 1; break;
        case 'f': force = 1; break;
        case 'n': x.dry = x.verbose = 1; break;
        case 'v': x.verbose = 1; break;
        case 'N': x.intent = 1; break;
        case 'c':
            chmod_ = ag_pick("x=+x X=-x", ag_val(g, a));
            chmod_ = chmod_ ? chmod_ == 'x' ? 0100755 : 0100644 : 0;
            if (!chmod_) ag_fail(g, AGIT_ERR_ARG, "--chmod is +x or -x");
            break;
        }
    if (g->rt->json) x.verbose = 0;
    ag_need_work(g);
    if (all && update) ag_fail(g, AGIT_ERR_ARG, "-A and -u exclude each other");
    if (!a->n_rest && !all && !update) {
        ag_note(g, "Nothing specified, nothing added.");
        if (g->rt->json) add_json(g, &out, &out, &out);
        return;
    }
    ag_specs_parse(g, &s, a->rest, a->n_rest);
    x.ix = ag_index_read(g, !x.dry), x.ig = ag_ignore_new(g);
    if (!update) ag_untracked(g, x.ix, force ? 0 : x.ig, &s, 1, &out, 0);
    for (i = 0; i < x.ix->n; i++) ag_spec_match(g, &s, x.ix->a[i].path, 0); /* which of them mean something */
    for (i = 0; i < s.n; i++) {
        const ag_spec *p = &s.a[i];
        ag_stat st;
        int kind;
        if (p->glob || p->not_ || !p->n) continue;
        kind = ag_wstat(g, x.ix, p->p, &st);
        if (st.beyond_link) ag_fail(g, AGIT_ERR_SECURITY, "'%s' is beyond a symbolic link", p->p);
        if (!force && !update && kind != AG_NONE && !ag_index_near(g, x.ix, p->p) && !ag_index_below(g, x.ix, p->p) && ag_ignored(g, x.ig, p->p, kind == AG_DIR)) note_path(g, &ignored, p->p);
        else if (!p->used && (kind == AG_NONE || update)) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' did not match any files", p->p);
    }
    add_tracked(g, &x, &s);
    for (i = 0; i < out.n; i++) add_file(g, &x, out.a[i]);
    put_fresh(g, &x);
    for (i = 0; chmod_ && i < x.ix->n; i++) {
        ag_ent *e = &x.ix->a[i];
        if (AG_IS_REG(e->mode) && e->mode != (uint32_t)chmod_ && !AG_STAGE(e) && ag_spec_match(g, &s, e->path, 0)) e->mode = (uint32_t)chmod_, x.ix->changed = 1;
    }
    if (x.ix->changed && !x.dry) ag_index_write(g, x.ix);
    if (ignored.n) {
        ag_note(g, "The following paths are ignored by one of your .gitignore files:");
        for (i = 0; i < ignored.n; i++) ag_note(g, "%s", ignored.a[i]);
        ag_note(g, "hint: -f adds them all the same");
        g->rt->status = 1;
    }
    if (g->rt->json) add_json(g, &x.added, &x.removed, &ignored);
}

/* ------------------------------------------------------------------ rm, mv */

void ag_cmd_rm(agit *g, ag_args *a) {
    int opt;
    int cached = 0, force = 0, deep = 0, dry = 0, unmatch = 0;
    ag_specs s;
    ag_index *ix;
    ag_ignore *ig;
    agit_oid commit, tree;
    ag_paths out;
    size_t i, k;
    int has_head;
    memset(&out, 0, sizeof out);
    while ((opt = ag_next(g, a, "c=cached f=f,force r=r n=n,dry-run !=q,quiet i=ignore-unmatch")) != 0)
        switch (opt) {
        case 'c': cached = 1; break;
        case 'f': force = 1; break;
        case 'r': deep = 1; break;
        case 'n': dry = 1; break;
        case 'i': unmatch = 1; break;
        }
    if (!a->n_rest) ag_fail(g, AGIT_ERR_ARG, "rm needs paths");
    if (!cached) ag_need_work(g);
    ag_specs_parse(g, &s, a->rest, a->n_rest);
    ix = ag_index_read(g, !dry), ig = ag_ignore_new(g);
    has_head = head_tree(g, &commit, &tree);
    for (i = 0; i < ix->n; i++) {
        ag_ent *e = &ix->a[i];
        if (!ag_spec_match(g, &s, e->path, 0) || (out.n && !strcmp(out.a[out.n - 1], e->path))) continue;
        for (k = 0; !deep && k < s.n; k++)
            if (!s.a[k].glob && !s.a[k].not_ && strlen(e->path) > s.a[k].n && ag_starts(e->path, s.a[k].p) && (!s.a[k].n || e->path[s.a[k].n] == '/'))
                ag_fail(g, AGIT_ERR_ARG, "'%s' is a directory: -r is needed to remove it", s.a[k].n ? s.a[k].p : ".");
        note_path(g, &out, e->path);
        if (!force && !AG_STAGE(e)) {
            agit_oid id = zero;
            uint32_t mode = 0;
            ag_stat st;
            const int what = g->work ? ag_changed(g, ig, ix, e, &st) : 0;
            const int staged = !has_head || !ag_tree_path(g, &tree, e->path, &id, &mode) || !ag_oid_eq(&id, &e->id) || mode != e->mode, local = what && what != 'D';
            if (e->ext & AG_ITA) continue;
            if (staged && local) ag_fail(g, AGIT_ERR_CONFLICT, "'%s' has staged content that is neither in the file nor in HEAD; -f removes it", e->path);
            if (!cached && what != 'D' && (staged || local)) ag_fail(g, AGIT_ERR_CONFLICT, staged ? "'%s' has changes in the index; --cached keeps the file, -f removes it" : "'%s' has local changes; --cached keeps the file, -f removes it", e->path);
        }
    }
    if (!unmatch) ag_specs_check(g, &s);
    for (i = 0; i < out.n; i++) {
        if (!g->rt->quiet && !g->rt->json) ag_out(g, "rm '%s'\n", out.a[i]);
        if (!cached && !dry) ag_remove_file(g, ix, out.a[i]);
    }
    if (!dry) {
        for (i = k = 0; i < ix->n; i++) { /* both are in order */
            size_t j = 0, hi = out.n;
            while (j < hi) {
                const size_t m = (j + hi) / 2;
                if (strcmp(out.a[m], ix->a[i].path) < 0) j = m + 1;
                else hi = m;
            }
            if (j == out.n || strcmp(out.a[j], ix->a[i].path)) ix->a[k++] = ix->a[i];
        }
        ix->n = k, ix->n_fold = SIZE_MAX;
        ag_index_write(g, ix);
    }
    if (g->rt->json) ag_json_begin(g, "rm", ""), json_paths(g, "removed", &out), ag_json_end(g, "");
}

static char *repo_path(agit *g, const char *arg) { /* of one file, relative to the root */
    ag_specs s;
    const char *const one[] = {arg};
    ag_specs_parse(g, &s, one, 1);
    if (ag_starts(arg, ":")) ag_fail(g, AGIT_ERR_ARG, "'%s' must be a plain path", arg);
    return s.a[0].p;
}

static void move(agit *g, ag_index *ix, char *from, char *to, int force, int dry, int verbose, ag_paths *done) {
    ag_stat a, b;
    size_t i, n = strlen(from), found = 0;
    ag_ent *moved;
    const int kind = ag_wstat(g, ix, from, &a);
    if (!*from) ag_fail(g, AGIT_ERR_ARG, "the root cannot be moved");
    if (a.beyond_link || (ag_wstat(g, ix, to, &b), b.beyond_link)) ag_fail(g, AGIT_ERR_SECURITY, "'%s' is beyond a symbolic link", a.beyond_link ? from : to);
    if (kind == AG_NONE) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no '%s'", from);
    if (!strcmp(from, to) || (ag_starts(to, from) && to[n] == '/')) ag_fail(g, AGIT_ERR_ARG, "'%s' cannot be moved into itself", from);
    if (!ag_path_ok(g, to, 1)) ag_fail(g, AGIT_ERR_SECURITY, "'%s' is a forbidden name", to);
    for (i = 0; i < ix->n; i++) {
        const char *p = ix->a[i].path;
        if (strncmp(p, from, n) || (p[n] && p[n] != '/')) continue;
        if (AG_STAGE(&ix->a[i])) ag_fail(g, AGIT_ERR_CONFLICT, "'%s' has conflicts", p);
        found++;
    }
    if (!found) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is not tracked", from);
    if (b.kind != AG_NONE && !(g->icase && !ag_icmp(from, to))) {
        if (!force || b.kind == AG_DIR || kind == AG_DIR) ag_fail(g, AGIT_ERR_EXISTS, "'%s' exists already", to);
    }
    if (verbose && !g->rt->json) ag_out(g, "Renaming %s to %s\n", from, to);
    note_path(g, done, from), note_path(g, done, to);
    if (dry) return;
    if (strrchr(to, '/') && !ag_isdir(g, ag_wpath(g, ag_dir_of(g, to)))) ag_fail(g, AGIT_ERR_NOTFOUND, "the directory of '%s' does not exist", to);
    ag_rename(g, ag_wpath(g, from), ag_wpath(g, to));
    ix->real = 0;
    moved = AG_ARR(g, ag_ent, found);
    for (i = found = 0; i < ix->n; i++) {
        const char *p = ix->a[i].path;
        if (!strncmp(p, from, n) && (!p[n] || p[n] == '/')) moved[found++] = ix->a[i];
        else ix->a[i - found] = ix->a[i];
    }
    ix->n -= found, ix->changed = 1, ix->n_fold = SIZE_MAX;
    for (i = 0; i < found; i++) {
        ag_ent *x = ag_index_add(g, ix, ag_str(g, "%s%s", to, moved[i].path + n));
        moved[i].path = x->path;
        *x = moved[i];
        x->ctime = 0, x->size = moved[i].size; /* looked at again the next time */
    }
}

void ag_cmd_mv(agit *g, ag_args *a) {
    int opt;
    int force = 0, dry = 0, verbose = 0, into;
    char *to;
    const char *last;
    size_t i;
    ag_index *ix;
    ag_paths done;
    ag_stat st;
    memset(&done, 0, sizeof done);
    while ((opt = ag_next(g, a, "f=f,force n=n,dry-run v=v,verbose")) != 0)
        switch (opt) {
        case 'f': force = 1; break;
        case 'n': dry = verbose = 1; break;
        case 'v': verbose = 1; break;
        }
    ag_need_work(g);
    if (a->n_rest < 2) ag_fail(g, AGIT_ERR_ARG, "mv needs a source and a destination");
    ix = ag_index_read(g, !dry);
    last = a->rest[a->n_rest - 1];
    to = repo_path(g, last);
    into = !*to || ag_wstat(g, ix, to, &st) == AG_DIR;
    if (into && a->n_rest == 2 && g->icase && !ag_icmp(to, repo_path(g, a->rest[0]))) into = 0; /* only its case changes */
    if (!into && (a->n_rest > 2 || ((ag_ends(last, "/") || (AG_WIN && ag_ends(last, "\\"))) && ag_wstat(g, ix, repo_path(g, a->rest[0]), &st) != AG_DIR)))
        ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is no directory", last); /* a directory may get the name "new/" */
    for (i = 0; i + 1 < a->n_rest; i++) {
        char *from = repo_path(g, a->rest[i]);
        last = strrchr(from, '/');
        move(g, ix, from, into ? ag_str(g, *to ? "%s/%s" : "%s%s", to, last ? last + 1 : from) : to, force, dry, verbose, &done);
    }
    if (!dry) ag_index_write(g, ix);
    if (g->rt->json) {
        ag_json_begin(g, "mv", ",\"moved\":[");
        for (i = 0; i < done.n; i += 2) ag_out(g, &",{\"from\":%j,\"to\":%j}"[!i], done.a[i], done.a[i + 1]);
        ag_json_end(g, "]");
    }
}

/* ------------------------------------------------------------------ commit */

void ag_print_summary(agit *g, const agit_oid *from, const agit_oid *to, int stat) {
    ag_changes c;
    ag_dopt o;
    memset(&c, 0, sizeof c);
    ag_diff_default(g, &o);
    ag_diff_trees(g, from, to, 0, &c);
    ag_renames(g, &c, 0, 0);
    o.stat = stat, o.shortstat = !stat, o.summary = 1;
    ag_diff_print(g, &c, &o, ag_ignore_new(g), 0);
}

static void warn_hooks(agit *g) {
    const char *path = ag_get(g, "core.hookspath"), *name;
    ag_stat st;
    path = path ? ag_abs(g, ag_join(g, g->work ? g->work : g->dir, ag_expand(g, path))) : ag_str(g, "%s/hooks", g->common);
    AG_EACH(name, "pre-commit\0prepare-commit-msg\0commit-msg\0post-commit\0")
        if (ag_stat_follow(g, ag_str(g, "%s/%s", path, name), &st) == AG_FILE && (AG_WIN || st.exec)) ag_note(g, "warning: the hook '%s' is not run by this program", name);
}

static char *redate(agit *g, const char *ident, ag_time t) { /* another time for "Name <mail> time zone" */
    ag_person p;
    ag_person_parse(ident, strlen(ident), &p);
    return ag_str(g, "%S %l %c%04d", p.name, p.who_n, t.t, t.tz < 0 ? '-' : '+', t.tz < 0 ? -t.tz : t.tz);
}

static void sign_off(agit *g, ag_buf *msg) {
    const char *who = ag_ident(g, 0, 0, 1), *line, *last;
    ag_person p;
    ag_person_parse(who, strlen(who), &p);
    line = ag_str(g, "Signed-off-by: %S\n", p.name, p.who_n);
    if (msg->n >= strlen(line) && ag_ends(ag_cstr(g, msg), line)) return;
    last = strstr(ag_cstr(g, msg), "\nSigned-off-by: ");
    if (!last) ag_putc(g, msg, '\n');
    ag_puts(g, msg, line);
}

void ag_cmd_commit(agit *g, ag_args *a) {
    int opt;
    const char *who = 0, *date = 0, *branch;
    int all = 0, amend = 0, empty = 0, empty_msg = 0, has_msg = 0, reset_author = 0, verify = 1, sign = ag_get_bool(g, "commit.gpgsign", 0), signoff = 0;
    ag_buf msg = {0}, out = {0}, subject = {0}, log = {0};
    agit_oid head, tree, base, id, *parents = 0;
    size_t n = 0, cap = 0, i;
    int has_head;
    ag_index *ix;
    ag_specs s;
    adding x;
    char *author = 0, *committer, *text;
    ag_obj obj;
    ag_commit old;
    ag_time at = {0, 0};
    memset(&x, 0, sizeof x), memset(&old, 0, sizeof old);
    while ((opt = ag_next(g, a, "m=m,message F=F,file a=a,all A=amend e=allow-empty l=allow-empty-message u=author d=date "
                                 "r=reset-author s=s,signoff n=n,no-verify G=no-gpg-sign S=S,gpg-sign !=q,quiet .=no-edit")) != 0)
        switch (opt) {
        case 'm': ag_message(g, &msg, ag_val(g, a), 0), has_msg = 1; break;
        case 'F': ag_message(g, &msg, ag_val(g, a), 1), has_msg = 1; break;
        case 'a': all = 1; break;
        case 'A': amend = 1; break;
        case 'e': empty = 1; break;
        case 'l': empty_msg = 1; break;
        case 'u': who = ag_val(g, a); break;
        case 'd': date = ag_val(g, a); break;
        case 'r': reset_author = 1; break;
        case 's': signoff = 1; break;
        case 'n': verify = 0; break;
        case 'G': sign = 0; break;
        case 'S': sign = 1, a->val = a->more = 0; break;
        }
    ag_need_work(g);
    if (sign) ag_fail(g, AGIT_ERR_UNSUPPORTED, "signed commits are not supported; --no-gpg-sign makes one without a signature");
    if (all && a->n_rest) ag_fail(g, AGIT_ERR_ARG, "-a and paths exclude each other");
    if (who && reset_author) ag_fail(g, AGIT_ERR_ARG, "--author and --reset-author exclude each other");
    if (state(g, "CHERRY_PICK_HEAD") || state(g, "REVERT_HEAD") || state(g, "rebase-merge") || state(g, "rebase-apply"))
        ag_fail(g, AGIT_ERR_UNSUPPORTED, "a cherry-pick, revert or rebase of git is under way: finish it with git");
    end_merge(g, 0);
    ix = ag_index_read(g, 1);
    has_head = head_tree(g, &head, &base);
    x.ix = ix, x.ig = ag_ignore_new(g);
    ag_specs_parse(g, &s, a->rest, a->n_rest);
    if (state(g, "MERGE_HEAD") && (amend || a->n_rest)) ag_fail(g, AGIT_ERR_CONFLICT, amend ? "a merge is under way: it cannot be amended" : "a merge is under way: it can only be committed as a whole");
    if (all || a->n_rest) add_tracked(g, &x, &s), put_fresh(g, &x);
    if (a->n_rest) { /* HEAD with these paths as they are now */
        ag_index part;
        for (i = 0; i < ix->n; i++) ag_spec_match(g, &s, ix->a[i].path, 0);
        memset(&part, 0, sizeof part);
        ag_index_from_tree(g, &part, has_head ? &base : 0);
        for (i = 0; i < part.n; i++)
            if (ag_spec_match(g, &s, part.a[i].path, 0) && !ag_index_get(ix, part.a[i].path)) ag_index_remove(&part, ag_strdup(g, part.a[i].path)), i--;
        for (i = 0; i < ix->n; i++)
            if (ag_spec_match(g, &s, ix->a[i].path, 0)) {
                ag_ent *e = ag_index_add(g, &part, ix->a[i].path), *from = &ix->a[i];
                if (AG_STAGE(from)) ag_fail(g, AGIT_ERR_CONFLICT, "%s has conflicts that must be settled first", ag_quoted(g, from->path));
                from->ext &= (uint16_t)~AG_ITA;
                e->id = from->id, e->mode = from->mode;
            }
        ag_specs_check(g, &s);
        ag_index_tree(g, &part, &tree);
    } else {
        for (i = 0; i < ix->n; i++)
            if (AG_STAGE(&ix->a[i])) ag_fail(g, AGIT_ERR_CONFLICT, "%s has conflicts: settle them and 'add' the file", ag_quoted(g, ix->a[i].path));
        ag_index_tree(g, ix, &tree);
    }
    if (amend) {
        if (!has_head) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no commit yet to amend");
        ag_get_obj(g, &head, AGIT_COMMIT, &obj);
        ag_commit_parse(g, &obj, &old);
        if (!ag_is_shallow(g, &head)) parents = old.parents, n = old.n_parents; /* where the history is cut, it begins */
        for (i = 0; i < n; i++) tree_of(g, &parents[i], i ? 0 : &base);
        if (!n) agit_hash_object(AGIT_TREE, "", 0, &base);
        if (n < 2 && !empty && ag_oid_eq(&base, &tree)) ag_fail(g, AGIT_ERR, "the commit would be empty now; --allow-empty makes it, 'reset HEAD^' removes it");
        if (!has_msg) ag_put(g, &msg, old.msg, old.msg_n), has_msg = 1;
        if (!reset_author) { /* the author stays, or with --author at least the date */
            if (old.author.whole < (date ? 1 : 2)) ag_fail(g, AGIT_ERR_CORRUPT, "the commit %H has a damaged author: see --reset-author", &head);
            if (!who) author = ag_strndup(g, old.author.name, strcspn(old.author.name, "\n"));
            at = old.author.when;
        }
    } else {
        if (has_head) {
            AG_ROOM(g, parents, n, cap, agit_oid);
            parents[n++] = head;
        }
        if (state(g, "MERGE_HEAD")) { /* a commit on each line, and nothing else: the merge ends below */
            size_t size = 0;
            const char *s = ag_slurp_own(g, g->dir, "MERGE_HEAD", 65536, &size), *start = s;
            do {
                if (!s || !ag_oid_hex(s, &id)) ag_fail(g, AGIT_ERR_CORRUPT, "MERGE_HEAD is corrupt");
                s += 40, s += *s == '\r';
                if ((size_t)(s - start) < size && *s++ != '\n') ag_fail(g, AGIT_ERR_CORRUPT, "MERGE_HEAD is corrupt");
                tree_of(g, &id, 0);
                AG_ROOM(g, parents, n, cap, agit_oid);
                parents[n++] = id;
            } while ((size_t)(s - start) < size);
        }
        if (n > 1 && !has_msg && (text = ag_slurp_own(g, g->dir, "MERGE_MSG", 1 << 24, 0)) != 0) ag_puts(g, &msg, ag_clean_message(g, text, 1)), has_msg = 1;
        if (n < 2 && !empty && (has_head ? ag_oid_eq(&base, &tree) : !ix->n)) {
            state_of st;
            if (g->rt->json) ag_fail(g, AGIT_ERR, "nothing to commit");
            if (ix->changed) ag_index_write(g, ix);
            examine(g, &st, ix, 0, 1, 0);
            print_long(g, &st, 1, 0);
            g->rt->status = 1;
            return;
        }
    }
    if (!has_msg) ag_fail(g, AGIT_ERR_ARG, "a message is needed: -m or -F (this program starts no editor)");
    text = ag_clean_message(g, ag_cstr(g, &msg), 0);
    if (!*text && !empty_msg) ag_fail(g, AGIT_ERR_ARG, "the message is empty");
    msg.n = 0, ag_puts(g, &msg, text);
    if (signoff) sign_off(g, &msg);
    if (!author) author = ag_ident(g, 1, who, 1);
    if (date && !ag_date_parse(g, date, &at)) ag_fail(g, AGIT_ERR_ARG, "'%s' is no date", date);
    if (date || (amend && who)) author = redate(g, author, at);
    committer = ag_ident(g, 0, 0, 1);
    if (verify) warn_hooks(g);
    ag_fmt(g, &out, "tree %H\n", &tree);
    for (i = 0; i < n; i++) ag_fmt(g, &out, "parent %H\n", &parents[i]);
    ag_fmt(g, &out, "author %s\ncommitter %s\n\n%s", author, committer, ag_cstr(g, &msg));
    ag_put_obj(g, AGIT_COMMIT, out.p, out.n, &id);
    ag_put_subject(g, &subject, msg.p, msg.n);
    ag_fmt(g, &log, "commit%s: %s", amend ? " (amend)" : !has_head ? " (initial)" : n > 1 ? " (merge)" : "", ag_cstr(g, &subject));
    ag_ref_set(g, "HEAD", &id, has_head ? &head : &zero, ag_cstr(g, &log));
    ag_index_write(g, ix);
    end_merge(g, 1);
    branch = ag_head_name(g);
    if (g->rt->json) {
        ag_changes c;
        size_t added = 0, deleted = 0;
        memset(&c, 0, sizeof c);
        if (n < 2) ag_diff_trees(g, n ? &base : 0, &tree, 0, &c), ag_renames(g, &c, 0, 0), ag_diff_count(g, &c, x.ig, 0);
        for (i = 0; i < c.n; i++)
            if (!c.a[i].binary) added += c.a[i].added, deleted += c.a[i].deleted;
        ag_json_begin(g, "commit", ",\"commit\":\"%H\",\"tree\":\"%H\",\"branch\":%j,\"parents\":[", &id, &tree, branch);
        for (i = 0; i < n; i++) ag_out(g, i ? ",\"%H\"" : "\"%H\"", &parents[i]);
        ag_out(g, "],\"subject\":%j,\"files\":%L,\"insertions\":%L,\"deletions\":%L", ag_cstr(g, &subject), (uint64_t)c.n, (uint64_t)added, (uint64_t)deleted), ag_json_end(g, "");
    } else if (!g->rt->quiet) {
        ag_person p, q;
        ag_person_parse(author, strlen(author), &p), ag_person_parse(committer, strlen(committer), &q);
        ag_out(g, "[%s%s %a] %s\n", branch ? branch : "detached HEAD", !has_head ? " (root-commit)" : "", &id, ag_cstr(g, &subject));
        if (p.who_n != q.who_n || memcmp(author, committer, p.who_n)) ag_out(g, " Author: %S\n", author, p.who_n);
        if (amend || date) {
            ag_buf when = {0};
            ag_date_put(g, &when, p.when, "default");
            ag_out(g, " Date: %s\n", ag_cstr(g, &when));
        }
        if (n < 2 && !(n && ag_oid_eq(&base, &tree))) ag_print_summary(g, n ? &base : 0, &tree, 0);
    }
}

/* ------------------------------------------------------------------ checkout, switch */

typedef struct going {
    int force, detach, quiet;
    const char *create; /* a new branch */
    int reset;          /* -B, -C */
    int track;
} going;

static void show_local(agit *g, ag_index *ix, const agit_oid *tree) { /* the changes that come along */
    ag_changes c;
    size_t i;
    memset(&c, 0, sizeof c);
    ag_diff_tree_work(g, tree, ix, ag_ignore_new(g), 0, &c);
    for (i = 0; i < c.n; i++) ag_out(g, "%c\t%s\n", c.a[i].status, ag_quoted(g, c.a[i].path));
}

static char *remote_branch(agit *g, const char *name) { /* refs/remotes/X/name when only one remote has it */
    size_t n = 0, i;
    ag_ref_ent *a = ag_refs(g, "refs/remotes/", &n);
    char *hit = 0;
    for (i = 0; i < n; i++) {
        const char *s = strchr(a[i].name + 13, '/');
        if (!s || strcmp(s + 1, name) || a[i].sym) continue;
        if (hit) return 0;
        hit = a[i].name;
    }
    return hit;
}

/* HEAD, index and files to what `to` names: a branch, or a commit when it is none */
static void go(agit *g, const char *to, const going *w) {
    agit_oid id = zero, tree = zero, old, old_tree;
    char *ref = 0, *from = ag_head_name(g), *name;
    const int had = head_tree(g, &old, &old_tree);
    ag_index *ix;
    ag_buf b = {0};
    const char *target = w->create ? w->create : to;
    if (!strcmp(to, "-") || ag_starts(to, "@{-")) {
        const char *k = *to == '-' ? "1" : ag_strndup(g, to + 3, strcspn(to + 3, "}"));
        uint64_t v;
        name = ag_number(k, strlen(k), 10, 10000, &v) && v ? ag_earlier(g, v) : 0;
        if (!name) ag_fail(g, AGIT_ERR_NOTFOUND, "there was no other branch before this one");
        to = name;
        if (!w->create) target = to;
    }
    if (!w->create && !w->detach && ag_ref_ok(ref = ag_str(g, "refs/heads/%s", to), 0) && ag_ref(g, ref, &id, 0)) {
        if (ag_checked_out(g, ref) == 2) ag_fail(g, AGIT_ERR_CONFLICT, "'%s' is checked out in another working tree", to);
    } else {
        ref = 0;
        if (had || strcmp(to, "HEAD")) ag_rev_must(g, to, AGIT_COMMIT, &id);
        else if (!w->create) ag_fail(g, AGIT_ERR_NOTFOUND, "there is no commit yet");
        else { /* a new branch before the first commit: only the name changes */
            ag_symref_set(g, "HEAD", ag_str(g, "refs/heads/%s", w->create), 0);
            ag_note(g, "Switched to a new branch '%s'", w->create);
            return;
        }
    }
    if (w->create) {
        ref = ag_branch_ref(g, w->create);
        if (!w->reset && ag_ref(g, ref, &tree, 0)) ag_fail(g, AGIT_ERR_EXISTS, "there is a branch '%s' already", w->create);
    }
    if (!w->force && state(g, "MERGE_HEAD")) ag_fail(g, AGIT_ERR_CONFLICT, "a merge is under way: commit it first, or -f gives it up");
    tree_of(g, &id, &tree);
    ix = ag_index_read(g, 1);
    if (!w->force && ag_index_unmerged(ix)) ag_fail(g, AGIT_ERR_CONFLICT, "the index has conflicts that must be settled first");
    if (w->force || !had || !ag_oid_eq(&tree, &old_tree)) ag_checkout(g, ix, had ? &old_tree : 0, &tree, w->force), ag_index_write(g, ix);
    else ag_index_refresh(g, ix);
    if (w->force) end_merge(g, 1);
    name = ag_str(g, "checkout: moving from %s to %s", from ? from : had ? ag_str(g, "%H", &old) : "(initial)", target);
    if (w->create) {
        const int existed = ag_ref(g, ref, &old_tree, 0);
        if (from && !strcmp(from, w->create)) ag_ref_set(g, "HEAD", &id, 0, ag_str(g, "branch: Reset to %s", to));
        else ag_new_branch(g, w->create, to, w->reset, w->track);
        ag_symref_set(g, "HEAD", ref, name);
        ag_note(g, existed ? from && !strcmp(from, w->create) ? "Reset branch '%s'" : "Switched to and reset branch '%s'" : "Switched to a new branch '%s'", w->create);
    } else if (ref) {
        if (from && !strcmp(from, to)) ag_note(g, "Already on '%s'", to);
        if (!from && had && !ag_is_ancestor(g, &old, &id)) put_line(g, &b, &old), ag_note(g, "Previous HEAD position was %a %s", &old, ag_cstr(g, &b));
        ag_symref_set(g, "HEAD", ref, name);
        if (!from || strcmp(from, to)) ag_note(g, "Switched to branch '%s'", to);
    } else {
        if (!from && had && !ag_oid_eq(&old, &id)) put_line(g, &b, &old), ag_note(g, "Previous HEAD position was %a %s", &old, ag_cstr(g, &b));
        else if (from && !w->detach && ag_get_bool(g, "advice.detachedhead", 1)) ag_note(g, "Note: switching to '%s'. HEAD is detached now: commits belong to no branch until one is made with: switch -c <name>", to);
        ag_head_detach(g, &id, name);
        b.n = 0, put_line(g, &b, &id);
        ag_note(g, "HEAD is now at %a %s", &id, ag_cstr(g, &b));
    }
    if (g->rt->json) {
        ag_json_all(g, w->quiet ? "switch" : "checkout", ",\"branch\":%j,\"commit\":\"%H\"", ag_head_name(g), &id);
    } else if (!g->rt->quiet) {
        if (!w->force && !(w->create && had && ag_oid_eq(&old, &id))) show_local(g, ix, &tree);
        if (ref && !w->create) print_tracking(g, to, 1);
    }
}

/* files from the index (tree NULL) or a tree, to the index and to the working tree. overlay: what the source does not have stays */
static size_t restore(agit *g, ag_index *ix, const agit_oid *tree, ag_specs *s, int staged, int work, int overlay) {
    ag_ignore *ig = ag_ignore_new(g);
    ag_index t;
    size_t i, k, n = 0, n_gone = 0;
    ag_paths gone;
    int links;
    ag_stat st;
    memset(&t, 0, sizeof t), memset(&gone, 0, sizeof gone);
    if (tree) ag_index_from_tree(g, &t, tree);
    else {
        t.a = AG_ARR(g, ag_ent, ix->n + 1);
        for (i = 0; i < ix->n; i++) {
            if (AG_STAGE(&ix->a[i]) && ag_spec_match(g, s, ix->a[i].path, 0)) ag_fail(g, AGIT_ERR_CONFLICT, "%s has conflicts", ag_quoted(g, ix->a[i].path));
            if (!AG_STAGE(&ix->a[i]) && !(ix->a[i].ext & AG_ITA)) t.a[t.n++] = ix->a[i];
        }
    }
    for (i = k = 0; i < t.n; i++)
        if (ag_spec_match(g, s, t.a[i].path, 0)) t.a[k++] = t.a[i];
    t.n = k;
    for (i = 0; tree && !overlay && i < ix->n; i++) {
        int found;
        if (!ag_spec_match(g, s, ix->a[i].path, 0) || (gone.n && !strcmp(gone.a[gone.n - 1], ix->a[i].path))) continue;
        ag_index_pos(&t, ix->a[i].path, 0, &found);
        if (!found) note_path(g, &gone, ix->a[i].path);
    }
    ag_specs_check(g, s);
    if (!t.n && !gone.n) ag_fail(g, AGIT_ERR_NOTFOUND, "no file matches");
    for (i = 0; i < t.n && work; i++)
        if (!ag_path_ok(g, t.a[i].path, 1)) ag_fail(g, AGIT_ERR_SECURITY, "%s is not written: a forbidden name", ag_quoted(g, t.a[i].path));
    for (i = 0; i < gone.n; i++) {
        if (work) ag_remove_file(g, ix, gone.a[i]);
        if (staged) ag_index_remove(ix, gone.a[i]);
        n_gone++;
    }
    for (i = 0; i < t.n && staged && tree; i++) {
        ag_ent *e = ag_index_get(ix, t.a[i].path);
        if (e && AG_SAME(e, &t.a[i]) && !(e->ext & AG_ITA)) continue;
        e = ag_index_add(g, ix, t.a[i].path);
        t.a[i].path = e->path;
        *e = t.a[i];
    }
    for (links = 0; links < 2 && work; links++)
        for (i = 0; i < t.n; i++) {
            ag_ent *e = ag_index_get(ix, t.a[i].path), x = t.a[i];
            if (AG_IS_LNK(x.mode) != links) continue;
            ag_tick(g);
            if (e && AG_SAME(e, &x) && !ag_changed(g, ig, ix, e, &st)) continue;
            ag_write_file(g, ix, ig, &x);
            if (e && AG_SAME(e, &x)) x.ext = e->ext, x.flags = e->flags, *e = x, ix->changed = 1;
            n++;
        }
    ag_free(t.a);
    return n + n_gone;
}

void ag_cmd_checkout(agit *g, ag_args *a) {
    int opt;
    const char *orphan = 0, *to;
    going w;
    agit_oid id, tree;
    ag_specs s;
    ag_index *ix;
    size_t n, skip;
    ag_stat st;
    memset(&w, 0, sizeof w);
    w.track = 1;
    while ((opt = ag_next(g, a, "b=b B=B f=f,force d=detach,d t=t,track T=no-track o=orphan !=q,quiet "
                                 ".=no-guess,progress,overlay")) != 0)
        switch (opt) {
        case 'b': w.create = ag_val(g, a); break;
        case 'B': w.create = ag_val(g, a), w.reset = 1; break;
        case 'f': w.force = 1; break;
        case 'd': w.detach = 1; break;
        case 't': w.track = 2; break;
        case 'T': w.track = 0; break;
        case 'o': orphan = ag_val(g, a); break;
        }
    ag_need_work(g);
    if (orphan) {
        char *ref = ag_str(g, "refs/heads/%s", orphan);
        if (a->n_rest) ag_fail(g, AGIT_ERR_UNSUPPORTED, "--orphan takes only the name of the branch");
        if (*orphan == '-' || ag_ref(g, ref, &id, 0)) ag_fail(g, AGIT_ERR_EXISTS, "'%s' cannot be a new branch", orphan);
        ag_symref_set(g, "HEAD", ref, 0);
        ag_note(g, "Switched to a new branch '%s'", orphan);
        if (g->rt->json) ag_json_all(g, "checkout", ",\"branch\":%j,\"commit\":null", orphan);
        return;
    }
    to = a->n_rest && a->dashdash ? a->rest[0] : 0;
    if (w.create || w.detach || !a->n_rest || (a->dashdash == 1 && a->n_rest == 1)) {
        if (a->n_rest > 1) ag_fail(g, AGIT_ERR_ARG, "one place to start from is enough");
        go(g, to ? to : "HEAD", &w);
        return;
    }
    if (a->dashdash > 1) ag_fail(g, AGIT_ERR_ARG, "only one revision may stand before '--'");
    if (to && (!strcmp(to, "-") || ag_rev(g, to, &id))) {
        if (a->n_rest == 1) {
            if (strcmp(to, "-") && !ag_peel(g, &id, AGIT_COMMIT, &id)) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is no commit", to);
            go(g, to, &w);
            return;
        }
        skip = 1;
    } else if (a->dashdash == 1) {
        ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is no revision that is known here", to);
    } else {
        char *remote = to && a->n_rest == 1 ? remote_branch(g, to) : 0;
        if (remote && ag_stat_follow(g, ag_abs(g, to), &st) == AG_NONE) { /* the branch of a remote: a local one that follows it */
            w.create = to;
            go(g, remote, &w);
            return;
        }
        skip = 0;
    }
    ag_specs_parse(g, &s, a->rest + skip, a->n_rest - skip);
    if (skip) ag_rev_must(g, to, AGIT_TREE, &tree);
    ix = ag_index_read(g, 1);
    n = restore(g, ix, skip ? &tree : 0, &s, 1, 1, 1);
    if (ix->changed) ag_index_write(g, ix);
    if (g->rt->json) ag_json_all(g, "checkout", ",\"updated\":%L", (uint64_t)n);
    else if (skip) ag_note(g, "Updated %L path%s from %a", (uint64_t)n, n == 1 ? "" : "s", &tree);
    else ag_note(g, "Updated %L path%s from the index", (uint64_t)n, n == 1 ? "" : "s");
}

void ag_cmd_switch(agit *g, ag_args *a) {
    int opt;
    const char *to;
    going w;
    agit_oid id;
    memset(&w, 0, sizeof w);
    w.track = 1, w.quiet = 1;
    while ((opt = ag_next(g, a, "c=c,create C=C,force-create f=f,force,discard-changes d=detach,d t=t,track T=no-track "
                                 "!=q,quiet .=no-guess,progress")) != 0)
        switch (opt) {
        case 'c': w.create = ag_val(g, a); break;
        case 'C': w.create = ag_val(g, a), w.reset = 1; break;
        case 'f': w.force = 1; break;
        case 'd': w.detach = 1; break;
        case 't': w.track = 2; break;
        case 'T': w.track = 0; break;
        }
    ag_need_work(g);
    if (a->n_rest > 1 || (!a->n_rest && !w.create && !w.detach)) ag_fail(g, AGIT_ERR_ARG, "switch needs the name of one branch");
    to = a->n_rest ? a->rest[0] : "HEAD";
    if (!w.create && !w.detach && *to != '-' && !ag_starts(to, "@{-") && !ag_ref(g, ag_str(g, "refs/heads/%s", to), &id, 0)) {
        char *remote = remote_branch(g, to);
        if (!remote) ag_fail(g, AGIT_ERR_NOTFOUND, ag_rev(g, to, &id) ? "'%s' is no branch; -d goes to a commit without one" : "there is no branch '%s'", to);
        w.create = to, to = remote;
    }
    go(g, to, &w);
}

void ag_cmd_restore(agit *g, ag_args *a) {
    int opt;
    const char *source = 0;
    int staged = 0, work = 0, overlay = 0;
    ag_specs s;
    ag_index *ix;
    agit_oid tree = zero, commit;
    size_t n;
    while ((opt = ag_next(g, a, "S=S,staged W=W,worktree s=s,source o=overlay .=no-overlay,q,quiet,progress")) != 0)
        switch (opt) {
        case 'S': staged = 1; break;
        case 'W': work = 1; break;
        case 's': source = ag_val(g, a); break;
        case 'o': overlay = 1; break;
        }
    if (!staged) work = 1;
    if (work) ag_need_work(g);
    if (!a->n_rest) ag_fail(g, AGIT_ERR_ARG, "restore needs paths");
    ag_specs_parse(g, &s, a->rest, a->n_rest);
    if (source) ag_rev_must(g, source, AGIT_TREE, &tree);
    else if (staged) head_tree(g, &commit, &tree);
    ix = ag_index_read(g, 1);
    n = restore(g, ix, source || staged ? &tree : 0, &s, staged, work, overlay);
    if (ix->changed) ag_index_write(g, ix);
    if (g->rt->json) ag_json_all(g, "restore", ",\"updated\":%L", (uint64_t)n);
}

/* ------------------------------------------------------------------ reset */

static void index_to(agit *g, ag_index *ix, const agit_oid *tree) { /* the entries of a tree, with what is known of their files */
    ag_index t;
    size_t i, k = 0;
    memset(&t, 0, sizeof t);
    ag_index_from_tree(g, &t, tree);
    for (i = 0; i < t.n; i++) {
        while (k < ix->n && (strcmp(ix->a[k].path, t.a[i].path) < 0 || AG_STAGE(&ix->a[k]))) k++;
        if (k < ix->n && !strcmp(ix->a[k].path, t.a[i].path) && AG_SAME(&ix->a[k], &t.a[i])) t.a[i] = ix->a[k], t.a[i].ext &= AG_SKIP;
    }
    ix->a = t.a, ix->n = t.n, ix->cap = t.cap, ix->changed = 1, ix->n_fold = SIZE_MAX;
}

static void show_unstaged(agit *g, const ag_changes *c) {
    size_t i;
    if (c->n) ag_out(g, "Unstaged changes after reset:\n");
    for (i = 0; i < c->n; i++) ag_out(g, "%c\t%s\n", c->a[i].status, ag_quoted(g, c->a[i].path));
}

void ag_cmd_reset(agit *g, ag_args *a) {
    int opt;
    const char *rev = "HEAD", *how = "";
    size_t skip = 0;
    agit_oid old, old_tree, id = zero, tree = zero;
    int had;
    ag_index *ix;
    ag_changes c;
    ag_buf b = {0};
    memset(&c, 0, sizeof c);
    while ((opt = ag_next(g, a, "s=soft,mixed,hard !=q,quiet .=no-refresh,refresh")) != 0)
        if (opt == 's') how = a->opt + 2;
    had = head_tree(g, &old, &old_tree);
    if (a->dashdash > 1) ag_fail(g, AGIT_ERR_ARG, "only one revision may stand before '--'");
    if (a->n_rest && a->dashdash) {
        if (ag_rev(g, a->rest[0], &id)) rev = a->rest[0], skip = 1;
        else if (a->dashdash == 1 || a->n_rest == 1) {
            ag_stat st;
            if (a->dashdash == 1 || ag_lstat(g, ag_abs(g, a->rest[0]), &st) == AG_NONE) {
                ix = ag_index_read(g, 0);
                if (a->dashdash == 1 || !g->work || !ag_index_near(g, ix, repo_path(g, a->rest[0]))) ag_rev_must(g, a->rest[0], 0, &id);
            }
        }
    }
    if (a->n_rest > skip) { /* some paths of the index only */
        ag_specs s;
        if (*how && strcmp(how, "mixed")) ag_fail(g, AGIT_ERR_ARG, "--%s is about everything, not about paths", how);
        ag_specs_parse(g, &s, a->rest + skip, a->n_rest - skip);
        if (had || skip) ag_rev_must(g, rev, AGIT_TREE, &tree);
        ix = ag_index_read(g, 1);
        restore(g, ix, &tree, &s, 1, 0, 0);
        if (g->work) ag_diff_work(g, ix, ag_ignore_new(g), 0, &c);
        ag_index_write(g, ix);
        if (g->rt->json) ag_json_begin(g, "reset", ",\"mode\":\"paths\",\"commit\":%i", had ? &old : 0), json_changes(g, "unstaged", &c), ag_json_end(g, "");
        else if (!g->rt->quiet) show_unstaged(g, &c);
        return;
    }
    if (!*how) how = "mixed";
    if (*how != 's' && (*how == 'h' || !g->work)) ag_need_work(g);
    if (had || skip) ag_rev_must(g, rev, AGIT_COMMIT, &id), tree_of(g, &id, &tree);
    if (*how == 's' && state(g, "MERGE_HEAD")) ag_fail(g, AGIT_ERR_CONFLICT, "a merge is under way: --soft does not end it");
    if (*how != 's') {
        ix = ag_index_read(g, 1);
        if (*how == 'h') ag_checkout(g, ix, 0, &tree, 1);
        else {
            index_to(g, ix, &tree);
            ag_diff_work(g, ix, ag_ignore_new(g), 0, &c);
        }
        ag_index_write(g, ix);
    }
    if (had || skip) {
        if (had) ag_ref_set(g, "ORIG_HEAD", &old, 0, 0);
        ag_ref_set(g, "HEAD", &id, had ? &old : &zero, ag_str(g, "reset: moving to %s", rev));
    }
    if (*how != 's') end_merge(g, 1);
    if (g->rt->json) {
        ag_json_begin(g, "reset", ",\"mode\":\"%s\",\"commit\":%i", how, had || skip ? &id : 0), json_changes(g, "unstaged", &c), ag_json_end(g, "");
    } else if (!g->rt->quiet) {
        if (*how == 'h' && (had || skip)) put_line(g, &b, &id), ag_out(g, "HEAD is now at %a %s\n", &id, ag_cstr(g, &b));
        if (*how == 'm') show_unstaged(g, &c);
    }
}
