/*
 * agit_log.c - the history: log and show with their formats, and diff.
 */
#include "agit_internal.h"

#include <stdlib.h>

enum { ONELINE, SHORT, MEDIUM, FULL, FULLER, RAW, REFERENCE, USER };

typedef struct deco { /* the refs of a commit */
    char *name;
    int kind; /* 1 HEAD, 2 the branch HEAD is on, 3 a tag, 0 others */
    uint32_t next;
} deco;

typedef struct style {
    int kind;
    const char *format, *date;
    int terminator;  /* every entry ends with a line end; else one stands between two of them */
    int abbrev, decorate, color, first_parent, one_of_many;
    char end;
    int shown;       /* entries so far */
    ag_dopt d;
    int diffs;
    ag_specs *specs;
    deco *decos;
    size_t n_decos, cap_decos;
    ag_map map;
} style;

/* ------------------------------------------------------------------ names of commits */

static void add_deco(agit *g, style *s, const agit_oid *id, char *name, int kind) {
    uint32_t *v = ag_map_at(g, &s->map, id, 1);
    AG_ROOM(g, s->decos, s->n_decos, s->cap_decos, deco);
    s->decos[s->n_decos].name = name, s->decos[s->n_decos].kind = kind, s->decos[s->n_decos].next = *v;
    *v = (uint32_t)++s->n_decos;
}

static void load_decos(agit *g, style *s) {
    size_t n = 0, i;
    ag_ref_ent *a;
    char *head = ag_symref(g, "HEAD");
    agit_oid id;
    if (s->n_decos) return;
    a = ag_refs(g, "refs/", &n);
    for (i = 0; i < n; i++) {
        const int tag = ag_starts(a[i].name, "refs/tags/");
        if (!tag && !ag_starts(a[i].name, "refs/heads/") && !ag_starts(a[i].name, "refs/remotes/") && strcmp(a[i].name, "refs/stash")) continue;
        id = a[i].id;
        if (tag && !ag_peel(g, &id, AGIT_COMMIT, &id)) continue;
        add_deco(g, s, &id, a[i].name, tag ? 3 : head && !strcmp(head, a[i].name) ? 2 : 0);
    }
    if (ag_ref(g, "HEAD", &id, 0)) add_deco(g, s, &id, ag_strdup(g, "HEAD"), 1);
    else if (!s->n_decos) memset(&id, 0xff, sizeof id), add_deco(g, s, &id, ag_strdup(g, ""), 0); /* looked up only once */
}

static const char *deco_name(const style *s, const deco *d) { return s->decorate > 1 || !strcmp(d->name, "refs/stash") ? d->name : ag_short_ref(d->name); }
static const char *deco_color(const style *s, const deco *d) {
    return !s->color ? "" : d->kind == 1 ? "\033[1;36m" : d->kind == 3 ? "\033[1;33m" : ag_starts(d->name, "refs/heads/") ? "\033[1;32m" : ag_starts(d->name, "refs/remotes/") ? "\033[1;31m" : "\033[1;35m";
}

static void put_decos(agit *g, style *s, ag_buf *b, const agit_oid *id, const char *before, const char *after) {
    const uint32_t *v;
    uint32_t i, branch = 0;
    const char *comma = s->color ? "\033[33m, \033[m" : ", ", *end = s->color ? "\033[m" : "", *yellow = s->color ? "\033[33m" : "";
    int head = 0, any = 0;
    load_decos(g, s);
    v = ag_map_at(g, &s->map, id, 0);
    if (!v) return;
    for (i = *v; i; i = s->decos[i - 1].next) {
        head |= s->decos[i - 1].kind == 1;
        if (s->decos[i - 1].kind == 2) branch = i;
    }
    ag_fmt(g, b, "%s%s%s", *before ? yellow : "", before, *before ? end : "");
    for (i = *v; i; i = s->decos[i - 1].next) {
        const deco *d = &s->decos[i - 1];
        if (head && d->kind == 2) continue;
        ag_fmt(g, b, "%s%s%s%s%s", any ? comma : "", deco_color(s, d), d->kind == 3 ? "tag: " : "", deco_name(s, d), end);
        if (d->kind == 1 && branch) d = &s->decos[branch - 1], ag_fmt(g, b, "%s -> %s%s%s%s", yellow, end, deco_color(s, d), deco_name(s, d), end);
        any = 1;
    }
    ag_fmt(g, b, "%s%s%s", *after ? yellow : "", after, *after ? end : "");
}

/* ------------------------------------------------------------------ formats */

typedef struct entry {
    const ag_cm *m;
    ag_obj o;
    ag_commit c;
    const char *body;
} entry;

static void load_entry(agit *g, entry *e, const ag_cm *m) {
    size_t n;
    e->m = m;
    ag_get_obj(g, &m->id, AGIT_COMMIT, &e->o);
    ag_commit_parse(g, &e->o, &e->c);
    e->body = ag_subject(e->c.msg, e->c.msg_n, &n) + n;
    while (*e->body && ag_space((uint8_t)*e->body)) { /* empty lines, but not the spaces of an indented one */
        const char *nl = e->body + strspn(e->body, " \t\r\v\f");
        if (*nl != '\n') break;
        e->body = nl + 1;
    }
}

static void free_entry(entry *e) { ag_free(e->c.parents), ag_free(e->o.p); }

static void put_color(agit *g, const style *s, ag_buf *b, const char *name, size_t n) {
    static const char codes[] = "black=30 red=31 green=32 yellow=33 blue=34 magenta=35 cyan=36 white=37 reset= bold=1 dim=2 ul=4 blink=5 reverse=7 ";
    int first = 1;
    if (!s->color) return;
    if (n > 5 && !memcmp(name, "auto,", 5)) name += 5, n -= 5;
    if (n > 7 && !memcmp(name, "always,", 7)) name += 7, n -= 7;
    if (n == 4 && !memcmp(name, "auto", 4)) return;
    ag_puts(g, b, "\033[");
    while (n) {
        const char *s2;
        size_t k = 0;
        while (k < n && name[k] != ' ') k++;
        for (s2 = codes; k && *s2; s2 += strcspn(s2, " ") + 1)
            if (!strncmp(s2, name, k) && s2[k] == '=') ag_fmt(g, b, &";%S"[first], s2 + k + 1, strcspn(s2 + k + 1, " ")), first = 0;
        name += k, n -= k;
        while (n && *name == ' ') name++, n--;
    }
    ag_putc(g, b, 'm');
}

static void put_person(agit *g, const style *s, ag_buf *b, const ag_person *p, char what) {
    if (what == 'n' || what == 'N') ag_put(g, b, p->name, p->name_n);
    else if (what == 'e' || what == 'E') ag_put(g, b, p->mail, p->mail_n);
    else if (what == 'l' || what == 'L') {
        const char *at = p->mail_n ? (const char *)memchr(p->mail, '@', p->mail_n) : 0;
        ag_put(g, b, p->mail, at ? (size_t)(at - p->mail) : p->mail_n);
    } else {
        static const char forms[] = "Drfc\0tunix\0iiso\0Iiso-strict\0sshort\0rrelative\0hhuman\0";
        const char *f, *m = s->date;
        ag_time t = {0, 0};
        if (p->whole > 1) t = p->when;
        AG_EACH(f, forms)
            if (*f == what) m = f + 1;
        if (!ag_date_put(g, b, t, m)) ag_date_put(g, b, t, "default");
    }
}

static void put_lines(agit *g, const style *s, ag_buf *b, const ag_person *p, const char *word, const char *date) { /* date NULL: not that line */
    if (!p->whole) return;
    ag_fmt(g, b, "%s %S <%S>\n", word, p->name, p->name_n, p->mail, p->mail_n);
    if (date) ag_puts(g, b, date), put_person(g, s, b, p, 0), ag_putc(g, b, '\n');
}

static void put_ids(agit *g, ag_buf *b, const ag_cm *m, int abbrev) {
    uint32_t i;
    for (i = 0; i < m->n_parents; i++) ag_fmt(g, b, abbrev ? "%s%a" : "%s%H", i ? " " : "", &m->parents[i]->id);
}

/* one placeholder after the "%": how many characters it takes, 0 when it is none */
static size_t put_one(agit *g, style *s, ag_buf *b, const entry *e, const char *f) {
    const ag_cm *m = e->m;
    const ag_person *who;
    uint64_t v;
    size_t n;
    switch (*f) {
    case 'H': ag_fmt(g, b, "%H", &m->id); return 1;
    case 'h': ag_fmt(g, b, "%a", &m->id); return 1;
    case 'T': ag_fmt(g, b, "%H", &m->tree); return 1;
    case 't': ag_fmt(g, b, "%a", &m->tree); return 1;
    case 'P': put_ids(g, b, m, 0); return 1;
    case 'p': put_ids(g, b, m, 1); return 1;
    case 'n': ag_putc(g, b, '\n'); return 1;
    case '%': ag_putc(g, b, '%'); return 1;
    case 'm': ag_putc(g, b, '>'); return 1;
    case 's': ag_put_subject(g, b, e->c.msg, e->c.msg_n); return 1;
    case 'b': ag_puts(g, b, e->body); return 1;
    case 'B': ag_put(g, b, e->c.msg, e->c.msg_n); return 1;
    case 'e': ag_put(g, b, e->c.encoding, e->c.encoding_n); return 1;
    case 'd': put_decos(g, s, b, &m->id, " (", ")"); return 1;
    case 'D': put_decos(g, s, b, &m->id, "", ""); return 1;
    case 'N': return 1;
    case 'x':
        if (!ag_number(f + 1, 2, 16, 255, &v)) return 0;
        ag_putc(g, b, (int)v);
        return 3;
    case 'a':
    case 'c':
        if (!f[1] || !strchr("nNeElLdDtiIsrh", f[1])) return 0;
        who = *f == 'a' ? &e->c.author : &e->c.committer;
        if (who->whole < (strchr("nNeElL", f[1]) ? 1 : 2)) return strchr("nedDtir", f[1]) ? 2 : 0; /* git leaves the others as they stand */
        put_person(g, s, b, who, f[1]);
        return 2;
    case 'f': {
        ag_buf t = {0};
        int dash = 0;
        ag_put_subject(g, &t, e->c.msg, e->c.msg_n);
        for (n = 0; n < t.n; n++) {
            const char c = t.p[n];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_') {
                if (dash == 2) ag_putc(g, b, '-');
                if (c != '.' || !b->n || b->p[b->n - 1] != '.') ag_putc(g, b, c);
                dash = 1;
            } else if (dash) dash = 2;
        }
        return 1;
    }
    case 'C':
        if (f[1] == '(' && (n = strcspn(f, ")")) != strlen(f)) {
            put_color(g, s, b, f + 2, n - 2);
            return n + 1;
        }
        n = ag_starts(f, "Cred") ? 3 : ag_starts(f, "Cblue") ? 4 : ag_starts(f, "Cgreen") || ag_starts(f, "Creset") ? 5 : 0;
        if (!n) return 0;
        put_color(g, s, b, f + 1, n);
        return n + 1;
    default: return 0;
    }
}

static void put_format(agit *g, style *s, ag_buf *b, const entry *e, const char *f) {
    for (; *f; f++) {
        const char how = f[0] == '%' && (f[1] == '+' || f[1] == '-' || f[1] == ' ') ? f[1] : 0;
        const size_t at = b->n;
        size_t k;
        if (*f != '%') {
            ag_putc(g, b, *f);
            continue;
        }
        k = put_one(g, s, b, e, f + 1 + (how != 0));
        if (!k) {
            ag_putc(g, b, '%');
            continue;
        }
        if (how == '-' && b->n == at)
            while (b->n && b->p[b->n - 1] == '\n') b->n--;
        if ((how == '+' || how == ' ') && b->n > at) {
            ag_putc(g, b, 0);
            memmove(b->p + at + 1, b->p + at, b->n - at - 1);
            b->p[at] = how == '+' ? '\n' : ' ';
        }
        f += k + (how != 0);
    }
}

static void put_message(agit *g, ag_buf *b, const entry *e, int subject_only) { /* four spaces in front of every line */
    const char *s = e->c.msg, *end;
    size_t n;
    int blank = 1;
    if (subject_only) {
        s = ag_subject(e->c.msg, e->c.msg_n, &n);
        end = s + n;
    } else {
        end = s + e->c.msg_n;
        while (end > s && ag_space((uint8_t)end[-1])) end--;
    }
    while (s < end) {
        const char *nl = (const char *)memchr(s, '\n', (size_t)(end - s)), *e2 = nl ? nl : end;
        while (e2 > s && ag_space((uint8_t)e2[-1])) e2--;
        if (e2 > s || !blank) ag_fmt(g, b, "    %S\n", s, (size_t)(e2 - s)), blank = 0;
        s = nl ? nl + 1 : end;
    }
}

static void put_entry(agit *g, style *s, ag_buf *b, const entry *e) {
    const ag_cm *m = e->m;
    const char *yellow = s->color ? "\033[33m" : "", *off = s->color ? "\033[m" : "";
    if (s->kind == USER) {
        put_format(g, s, b, e, s->format);
        return;
    }
    if (s->kind == REFERENCE) {
        style t = *s;
        if (!strcmp(s->date, "default")) t.date = "short";
        put_format(g, &t, b, e, "%h (%s, %ad)");
        return;
    }
    if (s->kind == ONELINE) ag_fmt(g, b, s->abbrev ? "%s%a" : "%s%H", yellow, &m->id);
    else ag_fmt(g, b, s->abbrev ? "%scommit %a" : "%scommit %H", yellow, &m->id);
    if (s->decorate) put_decos(g, s, b, &m->id, " (", ")");
    ag_puts(g, b, off);
    if (s->kind == ONELINE) {
        ag_putc(g, b, ' ');
        ag_put_subject(g, b, e->c.msg, e->c.msg_n);
        return;
    }
    ag_putc(g, b, '\n');
    if (s->kind == RAW) {
        ag_put(g, b, e->o.p, (size_t)((uint8_t *)(uintptr_t)e->c.msg - e->o.p));
        put_message(g, b, e, 0);
        return;
    }
    if (m->n_parents > 1) ag_puts(g, b, "Merge: "), put_ids(g, b, m, 1), ag_putc(g, b, '\n');
    put_lines(g, s, b, &e->c.author, s->kind == FULLER ? "Author:    " : "Author:", s->kind == FULLER ? "AuthorDate: " : s->kind == MEDIUM ? "Date:   " : 0);
    if (s->kind == FULL || s->kind == FULLER) put_lines(g, s, b, &e->c.committer, s->kind == FULLER ? "Commit:    " : "Commit:", s->kind == FULLER ? "CommitDate: " : 0);
    ag_putc(g, b, '\n');
    put_message(g, b, e, s->kind == SHORT);
}

/* ------------------------------------------------------------------ one commit */

/* what it changed: against its parent, nothing for the first one. show: a merge against its first parent for --stat */
static int changes_of(agit *g, const style *s, const ag_cm *m, int show, ag_changes *c) {
    memset(c, 0, sizeof *c);
    if (m->n_parents > 1 && !s->first_parent) {
        const ag_dopt *d = &s->d;
        if (!show || !(d->stat || d->numstat || d->shortstat || d->summary || g->rt->json)) return 0;
    }
    if (m->n_parents && !ag_cm_parse(g, m->parents[0])) ag_fail(g, AGIT_ERR_NOTFOUND, "the commit %H is missing", &m->parents[0]->id);
    ag_diff_trees(g, m->n_parents ? &m->parents[0]->tree : 0, &m->tree, s->specs, c);
    if (s->d.renames) ag_renames(g, c, 0, 0);
    return 1;
}

static void json_person(agit *g, const char *key, const ag_person *p) {
    ag_buf b = {0};
    ag_out(g, ",\"%s\":{\"name\":%J,\"email\":%J", key, p->name, p->name_n, p->mail, p->mail_n);
    ag_date_put(g, &b, p->when, "iso-strict");
    ag_out(g, ",\"date\":%j}", ag_cstr(g, &b));
}

static void json_patch(agit *g, ag_changes *c, const ag_dopt *d, ag_ignore *ig, const ag_index *ix) { /* the text that would be printed */
    const size_t at = g->rt->out.n + 9;
    ag_dopt o = *d;
    char *text;
    size_t n;
    ag_out(g, ",\"patch\":");
    memset(&o, 0, sizeof o);
    o.patch = 1, o.context = d->context;
    ag_diff_print(g, c, &o, ig, ix);
    n = g->rt->out.n - at;
    text = ag_strndup(g, g->rt->out.p + at, n);
    g->rt->out.n = at;
    ag_out(g, "%J", text, n);
    ag_free(text);
}

static void show_commit(agit *g, style *s, const ag_cm *m, int show) {
    entry e;
    ag_changes c;
    ag_buf b = {0};
    ag_ignore *ig = ag_ignore_new(g);
    int has = 0;
    uint32_t i;
    memset(&c, 0, sizeof c);
    load_entry(g, &e, m);
    if (s->diffs) has = changes_of(g, s, m, show, &c);
    if (g->rt->json) {
        const uint32_t *v;
        int comma = 0;
        ag_out(g, s->shown++ ? ",{\"commit\":\"%H\",\"tree\":\"%H\",\"parents\":[" : "{\"commit\":\"%H\",\"tree\":\"%H\",\"parents\":[", &m->id, &m->tree);
        for (i = 0; i < m->n_parents; i++) ag_out(g, i ? ",\"%H\"" : "\"%H\"", &m->parents[i]->id);
        ag_out(g, "]");
        json_person(g, "author", &e.c.author), json_person(g, "committer", &e.c.committer);
        load_decos(g, s);
        ag_out(g, ",\"refs\":[");
        for (v = ag_map_at(g, &s->map, &m->id, 0), i = v ? *v : 0; i; i = s->decos[i - 1].next) ag_out(g, &",%j"[!comma], s->decos[i - 1].name), comma = 1;
        ag_out(g, "],\"subject\":"), ag_put_subject(g, &b, e.c.msg, e.c.msg_n), ag_out(g, "%j", ag_cstr(g, &b));
        ag_out(g, ",\"body\":%j", e.body);
        if (has) {
            ag_diff_count(g, &c, ig, 0);
            ag_out(g, ",\"files\":"), ag_diff_json(g, &c);
            if (s->d.patch) json_patch(g, &c, &s->d, ig, 0);
        }
        ag_out(g, "}");
    } else {
        if (s->shown++ && !s->terminator) ag_outn(g, &s->end, 1);
        put_entry(g, s, &b, &e);
        ag_outn(g, b.p, b.n);
        if (s->terminator && (s->kind != USER || *s->format)) ag_outn(g, &s->end, 1);
        if (has && c.n) {
            if (s->kind != ONELINE && !(s->kind == USER && !*s->format)) ag_out(g, s->d.patch && s->d.stat ? "---\n" : "\n");
            ag_diff_print(g, &c, &s->d, ig, 0);
        } else if (show && s->diffs && m->n_parents > 1 && s->d.patch) {
            ag_note(g, "note: the patch of a merge is not shown; see: diff %a^1 %a", &m->id, &m->id);
        }
    }
    ag_free(b.p), ag_free(c.a);
    free_entry(&e);
}

/* ------------------------------------------------------------------ options that log and show share */

static void style_default(agit *g, style *s) {
    memset(s, 0, sizeof *s);
    s->kind = MEDIUM, s->end = '\n', s->decorate = -1, s->color = -1;
    s->date = ag_get(g, "log.date");
    if (!s->date) s->date = "default";
    ag_diff_default(g, &s->d);
}

static void set_format(agit *g, style *s, const char *f) {
    const int known = ag_pick("0=oneline 1=short 2=medium 3=full 4=fuller 5=raw 6=reference", f); /* as in the enum */
    if (known) {
        s->kind = known - '0', s->terminator = s->kind == ONELINE || s->kind == REFERENCE;
        return;
    }
    s->kind = USER, s->terminator = 1;
    if (ag_starts(f, "format:")) s->format = f + 7, s->terminator = 0;
    else if (ag_starts(f, "tformat:")) s->format = f + 8;
    else if (!*f || strchr(f, '%')) s->format = f;
    else {
        const char *v = ag_get(g, ag_str(g, "pretty.%s", f));
        if (!v || !strcmp(v, f)) ag_fail(g, AGIT_ERR_ARG, "'%s' is no format", f);
        set_format(g, s, v);
    }
}

static int style_option(agit *g, ag_args *a, style *s, const char *o) {
    int c;
    switch (ag_pick_opt("o=oneline f=format p=pretty d=decorate D=no-decorate a=abbrev-commit A=no-abbrev-commit t=date z=z s=s,no-patch", o)) {
    case 'o': s->kind = ONELINE, s->terminator = 1, s->abbrev = 1; break;
    case 'f': set_format(g, s, ag_val(g, a)); break;
    case 'p': set_format(g, s, a->val ? ag_val(g, a) : "medium"); break;
    case 'd':
        c = ag_pick("2=full 0=no a=auto", a->val ? ag_val(g, a) : "");
        s->decorate = !c ? 1 : c == 'a' ? -1 : c - '0';
        break;
    case 'D': s->decorate = 0; break;
    case 'a': s->abbrev = 1; break;
    case 'A': s->abbrev = 0; break;
    case 't': {
        ag_buf b = {0};
        ag_time t = {0, 0};
        s->date = ag_val(g, a);
        if (!ag_date_put(g, &b, t, s->date)) ag_fail(g, AGIT_ERR_UNSUPPORTED, "--date=%s: known are default, iso, iso-strict, short, unix, raw, rfc, relative, local", s->date);
        break;
    }
    case 'z': s->end = 0, s->d.raw_z = 1; break;
    case 's': s->diffs = -1; break;
    default: {
        const ag_dopt *d = &s->d;
        if (!ag_diff_opt(g, a, &s->d, o)) return 0;
        if (d->patch || d->stat || d->numstat || d->shortstat || d->summary || d->name_only || d->name_status || d->raw) s->diffs = 1;
    }
    }
    return 1;
}

static void style_ready(agit *g, style *s) {
    const int color = ag_color(g, "color.diff", s->d.color);
    s->color = s->d.color = color;
    if (s->decorate < 0) {
        const char *v = ag_get(g, "log.decorate");
        s->decorate = v && !strcmp(v, "full") ? 2 : v && ag_bool(v) == 1 ? 1 : v && ag_bool(v) == 0 ? 0 : g->rt->out_tty == 2;
    }
}

/* ------------------------------------------------------------------ the walk */

enum { SEEN = 1, OUT = 2, QUEUED = 4, SHOWN_ONCE = 8 };

typedef struct tips {
    agit_oid *in, *out;
    size_t n_in, cap_in, n_out, cap_out;
} tips;

static void add_tip(agit *g, tips *t, const agit_oid *id, int out) {
    if (out) {
        AG_ROOM(g, t->out, t->n_out, t->cap_out, agit_oid);
        t->out[t->n_out++] = *id;
    } else {
        AG_ROOM(g, t->in, t->n_in, t->cap_in, agit_oid);
        t->in[t->n_in++] = *id;
    }
}

static int add_word(agit *g, tips *t, const char *s) { /* "a", "^a", "a..b", "a...b", "a^!"; 0 when it is no revision */
    const char *dots = strstr(s, "..");
    agit_oid a, b;
    if (dots && !strchr(s, ':')) {
        const int three = dots[2] == '.';
        const char *x = dots > s ? ag_strndup(g, s, (size_t)(dots - s)) : "HEAD", *y = dots[2 + three] ? dots + 2 + three : "HEAD";
        if (!ag_rev(g, x, &a) || !ag_rev(g, y, &b) || !ag_peel(g, &a, AGIT_COMMIT, &a) || !ag_peel(g, &b, AGIT_COMMIT, &b)) return 0;
        if (three) {
            const ag_cm *m = ag_merge_base(g, ag_cm_get(g, &a), ag_cm_get(g, &b));
            add_tip(g, t, &a, 0);
            if (m) add_tip(g, t, &m->id, 1);
        } else add_tip(g, t, &a, 1);
        add_tip(g, t, &b, 0);
        return 1;
    }
    if (ag_ends(s, "^!")) {
        ag_cm *m;
        uint32_t i;
        if (!ag_rev(g, ag_strndup(g, s, strlen(s) - 2), &a) || !ag_peel(g, &a, AGIT_COMMIT, &a)) return 0;
        add_tip(g, t, &a, 0);
        m = ag_cm_get(g, &a);
        for (i = 0; ag_cm_parse(g, m) && i < m->n_parents; i++) add_tip(g, t, &m->parents[i]->id, 1);
        return 1;
    }
    if (!ag_rev(g, s + (*s == '^'), &a)) return 0;
    if (!ag_peel(g, &a, AGIT_COMMIT, &a)) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is no commit", s);
    add_tip(g, t, &a, *s == '^');
    return 1;
}

static ag_cm *parsed(agit *g, const agit_oid *id) {
    ag_cm *c = ag_cm_get(g, id);
    if (!ag_cm_parse(g, c)) ag_fail(g, AGIT_ERR_NOTFOUND, "the commit %H is missing", id);
    return c;
}

/* marks what the excluded ones reach, as far as it can matter */
static void exclude(agit *g, const tips *t) {
    ag_queue q;
    size_t i, live = 0;
    int64_t oldest = INT64_MAX;
    int slop = 5;
    memset(&q, 0, sizeof q);
    for (i = 0; i < t->n_in + t->n_out; i++) {
        ag_cm *c = i < t->n_out ? ag_cm_get(g, &t->out[i]) : parsed(g, &t->in[i - t->n_out]);
        if (!ag_cm_parse(g, c) || c->flags & QUEUED) continue;
        c->flags |= QUEUED | SEEN | (i < t->n_out ? OUT : 0);
        live += i >= t->n_out;
        ag_q_push(g, &q, c);
    }
    while (q.n && (live || q.a[0]->date >= oldest || slop-- > 0)) {
        ag_cm *c = ag_q_pop(&q);
        c->flags &= ~(uint32_t)QUEUED;
        if (!(c->flags & OUT)) live--, slop = 5, oldest = AG_MIN(oldest, c->date);
        for (i = 0; i < c->n_parents; i++) {
            ag_cm *p = c->parents[i];
            if (c->flags & OUT ? p->flags & OUT : p->flags & SEEN) continue;
            if (!ag_cm_parse(g, p)) {
                if (c->flags & OUT) continue;
                ag_fail(g, AGIT_ERR_NOTFOUND, "the commit %H is missing", &p->id);
            }
            if (p->flags & QUEUED && !(p->flags & OUT) && c->flags & OUT) live--;
            p->flags |= SEEN | (c->flags & OUT);
            if (p->flags & QUEUED) continue;
            p->flags |= QUEUED;
            live += !(c->flags & OUT);
            ag_q_push(g, &q, p);
        }
    }
    ag_free(q.a);
}

/* does the commit change something about the paths? *only: the one parent to go on with, when that one is the same */
static int touches(agit *g, const ag_cm *c, ag_specs *s, int first_parent, ag_cm **only) {
    const uint32_t n = first_parent && c->n_parents ? 1 : c->n_parents;
    uint32_t i;
    int near = 0, near_change = 0, far_change = 0;
    *only = 0;
    if (!n) return ag_trees_differ(g, 0, &c->tree, s);
    for (i = 0; i < n; i++) {
        ag_cm *p = c->parents[i];
        const int in = !(p->flags & OUT);
        near += in;
        if (!ag_cm_parse(g, p)) ag_fail(g, AGIT_ERR_NOTFOUND, "the commit %H is missing", &p->id);
        if (ag_trees_differ(g, &p->tree, &c->tree, s)) {
            if (in) near_change = 1;
            else far_change = 1;
        } else if (in) {
            *only = p;
            return 0;
        }
    }
    return near ? near_change : far_change;
}

static int contains(const char *s, size_t n, const char *what, int icase) {
    const size_t k = strlen(what);
    size_t i;
    for (i = 0; i + k <= n; i++)
        if (icase ? !ag_icmpn(s + i, what, k) : !memcmp(s + i, what, k)) return 1;
    return !k;
}

/* ------------------------------------------------------------------ log */

typedef struct picks {
    int64_t since, until;
    const char *author, *committer, *grep;
    int merges, icase; /* merges: 1 only these, -1 none */
} picks;

static int picked(agit *g, const picks *p, const ag_cm *c) {
    entry e;
    int ok;
    if ((p->merges > 0 && c->n_parents < 2) || (p->merges < 0 && c->n_parents > 1) || c->date > p->until) return 0;
    if (!p->author && !p->committer && !p->grep) return 1;
    load_entry(g, &e, c);
    ok = (!p->author || contains(e.c.author.name, e.c.author.who_n, p->author, p->icase)) &&
         (!p->committer || contains(e.c.committer.name, e.c.committer.who_n, p->committer, p->icase)) &&
         (!p->grep || contains(e.c.msg, e.c.msg_n, p->grep, p->icase));
    free_entry(&e);
    return ok;
}

/* the words before the paths: how many of them are revisions */
static size_t split(agit *g, const ag_args *a, int (*is_rev)(agit *g, void *ctx, const char *s), void *ctx) {
    size_t i;
    for (i = 0; i < (a->dashdash >= 0 ? (size_t)a->dashdash : a->n_rest); i++) {
        ag_stat st;
        if (is_rev(g, ctx, a->rest[i])) continue;
        if (a->dashdash >= 0) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is no revision that is known here", a->rest[i]);
        if (*a->rest[i] == ':' || strpbrk(a->rest[i], "*?[") || ag_lstat(g, ag_abs(g, a->rest[i]), &st) != AG_NONE) break;
        ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is neither a revision nor a file here; put '--' before a path that has gone", a->rest[i]);
    }
    return i;
}

static int word_is_rev(agit *g, void *ctx, const char *s) { return add_word(g, (tips *)ctx, s); }

static int64_t date_of(agit *g, const char *s) {
    ag_time t;
    if (!ag_date_parse(g, s, &t)) ag_fail(g, AGIT_ERR_ARG, "'%s' is no date", s);
    return t.t;
}

static void add_refs(agit *g, tips *t, const char *prefix) {
    size_t n = 0, i;
    ag_ref_ent *a = ag_refs(g, prefix, &n);
    agit_oid id;
    for (i = 0; i < n; i++)
        if (ag_peel(g, &a[i].id, AGIT_COMMIT, &id)) add_tip(g, t, &id, 0);
}

void ag_cmd_log(agit *g, ag_args *a) {
    int opt;
    style s;
    tips t;
    picks p;
    ag_specs specs;
    int64_t most = -1, skip = 0;
    int reverse = 0, from_refs = 0;
    size_t i, n;
    ag_queue q;
    ag_cm *c, **list = 0;
    size_t n_list = 0, cap_list = 0;
    agit_oid id;
    memset(&t, 0, sizeof t), memset(&p, 0, sizeof p), memset(&q, 0, sizeof q);
    p.since = INT64_MIN, p.until = INT64_MAX;
    style_default(g, &s);
    while ((opt = ag_next(g, a, "n=n,max-count s=skip a=all b=branches t=tags r=remotes f=first-parent R=reverse m=merges "
                                 "M=no-merges S=since,after u=until,before A=author c=committer g=grep i=i,regexp-ignore-case "
                                 ".=F,fixed-strings *")) != 0)
        switch (opt) {
        case 'n': most = ag_val_int(g, a); break;
        case 's': skip = ag_val_int(g, a); break;
        case 'a':
            from_refs = 1, add_refs(g, &t, "refs/");
            if (ag_ref(g, "HEAD", &id, 0)) add_tip(g, &t, &id, 0);
            break;
        case 'b': from_refs = 1, add_refs(g, &t, "refs/heads/"); break;
        case 't': from_refs = 1, add_refs(g, &t, "refs/tags/"); break;
        case 'r': from_refs = 1, add_refs(g, &t, "refs/remotes/"); break;
        case 'f': s.first_parent = 1; break;
        case 'R': reverse = 1; break;
        case 'm': p.merges = 1; break;
        case 'M': p.merges = -1; break;
        case 'S': p.since = date_of(g, ag_val(g, a)); break;
        case 'u': p.until = date_of(g, ag_val(g, a)); break;
        case 'A': p.author = ag_val(g, a); break;
        case 'c': p.committer = ag_val(g, a); break;
        case 'g': p.grep = ag_val(g, a); break;
        case 'i': p.icase = 1; break;
        default:
            if (a->opt[1] >= '0' && a->opt[1] <= '9') a->more--, most = ag_val_int(g, a); /* -5 */
            else if (!style_option(g, a, &s, a->opt)) ag_bad_opt(g, a->opt);
        }
    style_ready(g, &s);
    if (s.diffs < 0) s.diffs = 0;
    n = split(g, a, word_is_rev, &t);
    memset(&specs, 0, sizeof specs);
    if (n < a->n_rest) ag_specs_parse(g, &specs, a->rest + n, a->n_rest - n), s.specs = &specs;
    if (!t.n_in && !from_refs) {
        const char *b = ag_head_name(g);
        if (!ag_ref(g, "HEAD", &id, 0)) ag_fail(g, AGIT_ERR_NOTFOUND, "the branch '%s' has no commit yet", b ? b : "HEAD");
        add_tip(g, &t, &id, 0);
    }
    ag_cm_reset(g);
    if (t.n_out) exclude(g, &t);
    for (i = 0; i < t.n_in; i++) {
        c = parsed(g, &t.in[i]);
        if (c->flags & (SHOWN_ONCE | OUT)) continue;
        c->flags |= SHOWN_ONCE;
        ag_q_push(g, &q, c);
    }
    if (g->rt->json) ag_json_begin(g, "log", ",\"commits\":[");
    while (most && (c = ag_q_pop(&q)) != 0) {
        ag_cm *only = 0;
        int show = 1;
        ag_tick(g);
        if (c->date < p.since) continue;
        if (s.specs) show = touches(g, c, s.specs, s.first_parent, &only);
        for (i = 0; i < (only || s.first_parent ? AG_MIN(c->n_parents, 1) : c->n_parents); i++) {
            ag_cm *x = only ? only : c->parents[i];
            if (x->flags & (SHOWN_ONCE | OUT)) continue;
            if (!ag_cm_parse(g, x)) ag_fail(g, AGIT_ERR_NOTFOUND, "the commit %H is missing", &x->id);
            x->flags |= SHOWN_ONCE;
            ag_q_push(g, &q, x);
        }
        if (!show || !picked(g, &p, c)) continue;
        if (skip > 0) {
            skip--;
            continue;
        }
        if (most > 0) most--;
        if (!reverse) show_commit(g, &s, c, 0);
        else {
            AG_ROOM(g, list, n_list, cap_list, ag_cm *);
            list[n_list++] = c;
        }
    }
    while (n_list) show_commit(g, &s, list[--n_list], 0);
    if (g->rt->json) ag_json_end(g, "]");
}

/* ------------------------------------------------------------------ show */

void ag_cmd_show(agit *g, ag_args *a) {
    style s;
    ag_specs specs;
    size_t n, i;
    static const char *const head[] = {"HEAD"};
    const char *const *what;
    int between = 0;
    style_default(g, &s);
    while (ag_next(g, a, "*"))
        if (!style_option(g, a, &s, a->opt)) ag_bad_opt(g, a->opt);
    style_ready(g, &s);
    if (!s.diffs) s.diffs = s.d.patch = 1;
    else if (s.diffs < 0) s.diffs = 0;
    for (n = 0; n < (a->dashdash >= 0 ? (size_t)a->dashdash : a->n_rest); n++) {
        agit_oid id;
        ag_stat st;
        if (ag_rev(g, a->rest[n], &id)) continue;
        if (a->dashdash >= 0 || !n || ag_lstat(g, ag_abs(g, a->rest[n]), &st) == AG_NONE) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is no revision that is known here", a->rest[n]);
        break;
    }
    memset(&specs, 0, sizeof specs);
    if (n < a->n_rest) ag_specs_parse(g, &specs, a->rest + n, a->n_rest - n), s.specs = &specs;
    what = n ? a->rest : head;
    if (!n) n = 1;
    if (g->rt->json) ag_json_begin(g, "show", ",\"objects\":[");
    for (i = 0; i < n; i++) {
        agit_oid id;
        ag_obj x;
        int steps = 0;
        ag_rev_must(g, what[i], 0, &id);
        for (;;) { /* a tag, then what it is a tag of */
            ag_get_obj(g, &id, 0, &x);
            if (x.type != AGIT_TAG) break;
            {
                ag_tag t;
                ag_buf b = {0};
                ag_tag_parse(g, &x, &t);
                if (g->rt->json) {
                    ag_out(g, &",{\"tag\":%J,\"id\":\"%H\",\"object\":\"%H\""[!s.shown++], t.name, t.name_n, &id, &t.id);
                    if (t.has_tagger) json_person(g, "tagger", &t.tagger);
                    ag_out(g, ",\"message\":%J}", t.msg, t.msg_n);
                } else {
                    if (between) ag_out(g, "\n");
                    ag_out(g, "%stag %S%s\n", s.color ? "\033[33m" : "", t.name, t.name_n, s.color ? "\033[m" : "");
                    if (t.has_tagger) put_lines(g, &s, &b, &t.tagger, "Tagger:", "Date:   ");
                    ag_out(g, "%s\n%S", ag_cstr(g, &b), t.msg, t.msg_n);
                    between = 1, s.shown = 0;
                }
                ag_free(b.p), ag_free(x.p);
                ag_untag(g, &id, &steps);
            }
        }
        if (x.type == AGIT_COMMIT) {
            if (between && !g->rt->json) ag_out(g, "\n");
            between = 0;
            show_commit(g, &s, parsed(g, &id), 1);
            if (i + 1 < n && !s.terminator) between = 0;
        } else if (g->rt->json) {
            ag_out(g, s.shown++ ? ",{\"type\":\"%s\",\"id\":\"%H\",\"size\":%L}" : "{\"type\":\"%s\",\"id\":\"%H\",\"size\":%L}", ag_type_name(x.type), &id, (uint64_t)x.n);
        } else if (x.type == AGIT_TREE) {
            ag_tree t;
            if (between || s.shown) ag_out(g, "\n");
            ag_out(g, "%stree %s%s\n\n", s.color ? "\033[33m" : "", what[i], s.color ? "\033[m" : "");
            ag_tree_init(&t, &x);
            while (ag_tree_next(g, &t)) ag_out(g, AG_IS_DIR(t.mode) ? "%S/\n" : "%S\n", t.name, t.len);
            between = 1, s.shown = 0;
        } else {
            ag_outn(g, x.p, x.n);
        }
        ag_free(x.p);
    }
    if (g->rt->json) ag_json_end(g, "]");
}

/* ------------------------------------------------------------------ diff */

typedef struct ends_ {
    agit_oid id[2];
    const char *word[2];
    int n;
} ends_;

static int diff_word(agit *g, void *ctx, const char *s) {
    ends_ *e = (ends_ *)ctx;
    const char *dots = strstr(s, "..");
    agit_oid a, b;
    if (dots && !strchr(s, ':')) {
        const int three = dots[2] == '.';
        const char *x = dots > s ? ag_strndup(g, s, (size_t)(dots - s)) : "HEAD", *y = dots[2 + three] ? dots + 2 + three : "HEAD";
        if (e->n || !ag_rev(g, x, &a) || !ag_rev(g, y, &b)) return 0;
        if (three) {
            const ag_cm *m;
            if (!ag_peel(g, &a, AGIT_COMMIT, &a) || !ag_peel(g, &b, AGIT_COMMIT, &b)) return 0;
            m = ag_merge_base(g, ag_cm_get(g, &a), ag_cm_get(g, &b));
            if (!m) ag_fail(g, AGIT_ERR_NOTFOUND, "%s: these two have no common history", s);
            a = m->id;
        }
        e->id[0] = a, e->id[1] = b, e->word[0] = x, e->word[1] = y, e->n = 2;
        return 1;
    }
    if (!ag_rev(g, s, &a)) return 0;
    if (e->n > 1) ag_fail(g, AGIT_ERR_ARG, "diff compares two revisions, not more");
    e->word[e->n] = s, e->id[e->n++] = a;
    return 1;
}

void ag_cmd_diff(agit *g, ag_args *a) {
    int opt;
    int cached = 0, code = 0, quiet = 0;
    ag_dopt d;
    ag_specs s;
    ag_changes c;
    ends_ e;
    ag_index *ix = 0;
    ag_ignore *ig = ag_ignore_new(g);
    size_t n;
    int k;
    uint64_t size;
    memset(&c, 0, sizeof c), memset(&e, 0, sizeof e), memset(&s, 0, sizeof s);
    ag_diff_default(g, &d);
    while ((opt = ag_next(g, a, "c=cached,staged e=exit-code q=quiet s=s,no-patch .=no-ext-diff,no-textconv *")) != 0)
        switch (opt) {
        case 'c': cached = 1; break;
        case 'e': code = 1; break;
        case 'q': code = quiet = 1; break;
        case 's': quiet = 1; break;
        default:
            if (!ag_diff_opt(g, a, &d, a->opt)) ag_bad_opt(g, a->opt);
        }
    if (!d.stat && !d.numstat && !d.shortstat && !d.summary && !d.name_only && !d.name_status && !d.raw && !g->rt->json) d.patch = 1;
    n = split(g, a, diff_word, &e);
    if (n < a->n_rest) ag_specs_parse(g, &s, a->rest + n, a->n_rest - n);
    else s.all = 1;
    if (e.n == 2 && ag_header(g, &e.id[0], &size) == AGIT_BLOB && ag_header(g, &e.id[1], &size) == AGIT_BLOB) { /* two files wherever they are */
        const char *x = strchr(e.word[0], ':'), *y = strchr(e.word[1], ':');
        if (!ag_oid_eq(&e.id[0], &e.id[1])) {
            c.a = AG_NEW(g, ag_change), c.n = c.cap = 1;
            c.a->status = 'M', c.a->old_path = ag_strdup(g, x ? x + 1 : e.word[0]), c.a->path = ag_strdup(g, y ? y + 1 : e.word[1]);
            c.a->old_mode = c.a->mode = 0100644, c.a->old_id = e.id[0], c.a->id = e.id[1];
        }
        d.renames = 0;
    } else {
        for (k = 0; k < e.n; k++)
            if (!ag_peel(g, &e.id[k], AGIT_TREE, &e.id[k])) ag_fail(g, AGIT_ERR_ARG, "'%s' is neither a commit nor a tree", e.word[k]);
        if (e.n == 2) {
            if (cached) ag_fail(g, AGIT_ERR_ARG, "--cached compares the index with one revision");
            ag_diff_trees(g, &e.id[0], &e.id[1], &s, &c);
        } else {
            ix = ag_index_read(g, 0);
            if (!cached) ag_need_work(g);
            if (cached) {
                agit_oid head;
                if (!e.n) e.n = ag_ref(g, "HEAD", &head, 0) && ag_peel(g, &head, AGIT_TREE, &e.id[0]);
                ag_diff_index(g, e.n ? &e.id[0] : 0, ix, &s, &c);
            } else if (e.n) ag_diff_tree_work(g, &e.id[0], ix, ig, &s, &c);
            else c.ours = !d.patch, ag_diff_work(g, ix, ig, &s, &c);
        }
    }
    if (d.renames) ag_renames(g, &c, ig, ix);
    if (g->rt->json) {
        ag_diff_count(g, &c, ig, ix);
        ag_json_begin(g, "diff", ",\"files\":"), ag_diff_json(g, &c);
        if (d.patch) json_patch(g, &c, &d, ig, ix);
        ag_json_end(g, "");
    } else if (!quiet) ag_diff_print(g, &c, &d, ig, ix);
    if (code && c.n) g->rt->status = 1;
    if (ix) ag_index_refresh(g, ix);
}
