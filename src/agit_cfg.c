/*
 * agit_cfg.c - the configuration: files of the system, the user and the repository, the environment
 * and -c, in that order; [section "sub"], include and includeIf; and changes that leave the rest of a
 * file as it is.
 */
#include "agit_internal.h"

#include <stdlib.h>

typedef struct entry {
    char *key, *value; /* value NULL: the key alone */
    int level;
} entry;

struct ag_cfg {
    entry *a;
    size_t n, cap;
    ag_cfg *old; /* read before: callers may still have pointers into it */
};

/* ------------------------------------------------------------------ the grammar */

typedef struct scan {
    const char *s, *file;
    size_t n, at, line;
    ag_buf section, name, value;
    int has_value;
    size_t start, end; /* of what was found last */
} scan;

AG_NORETURN static void bad_line(agit *g, const scan *c) {
    ag_fail(g, AGIT_ERR_CORRUPT, "bad configuration in line %L of '%s'", (uint64_t)c->line, c->file);
}

static int peek(const scan *c) {
    if (c->at >= c->n) return -1;
    if (c->s[c->at] == '\r' && c->at + 1 < c->n && c->s[c->at + 1] == '\n') return '\n';
    return (uint8_t)c->s[c->at];
}

static int next(scan *c) {
    const int x = peek(c);
    if (x < 0) return x;
    c->at += x == '\n' && c->s[c->at] == '\r' ? 2 : 1;
    c->line += x == '\n';
    return x;
}

static int is_space(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; } /* as git has it: not the other two of ag_space */
static int is_word(int c) { return (ag_lower(c) >= 'a' && ag_lower(c) <= 'z') || (c >= '0' && c <= '9') || c == '-'; }

static void header(agit *g, scan *c) {
    int x;
    c->section.n = 0;
    while ((x = next(c)) != ']') {
        if (x == ' ' || x == '\t') {
            while ((x = next(c)) == ' ' || x == '\t') {}
            if (x != '"') bad_line(g, c);
            ag_putc(g, &c->section, '.');
            while ((x = next(c)) != '"') {
                if (x == '\\') x = next(c);
                if (x <= 0 || x == '\n') bad_line(g, c);
                ag_putc(g, &c->section, x);
            }
            if (next(c) != ']') bad_line(g, c);
            break;
        }
        if (x < 0 || (!is_word(x) && x != '.')) bad_line(g, c);
        ag_putc(g, &c->section, ag_lower(x));
    }
    if (!c->section.n) bad_line(g, c);
    ag_cstr(g, &c->section);
}

static void variable(agit *g, scan *c) {
    int x, quoted = 0;
    size_t keep = 0;
    c->name.n = c->value.n = 0;
    c->has_value = 0;
    if (!c->section.n) bad_line(g, c);
    while (is_word(peek(c))) ag_putc(g, &c->name, next(c));
    ag_cstr(g, &c->name);
    while ((x = peek(c)) == ' ' || x == '\t') next(c);
    if (x == '=') {
        c->has_value = 1;
        next(c);
        while ((x = peek(c)) == ' ' || x == '\t') next(c);
        for (;;) {
            x = next(c);
            if (x < 0 || x == '\n') {
                if (quoted) bad_line(g, c);
                break;
            }
            if (x == 0) bad_line(g, c);
            if (!quoted && (x == ';' || x == '#')) {
                while ((x = next(c)) >= 0 && x != '\n') {}
                break;
            }
            if (x == '"') {
                quoted = !quoted;
                keep = c->value.n;
                continue;
            }
            if (x == '\\') {
                x = next(c);
                if (x == '\n') continue;
                x = x == 'n' ? '\n' : x == 't' ? '\t' : x == 'b' ? '\b' : x == '"' || x == '\\' ? x : -1;
                if (x < 0) bad_line(g, c);
                ag_putc(g, &c->value, x);
                keep = c->value.n;
                continue;
            }
            ag_putc(g, &c->value, x);
            if (quoted || !is_space(x)) keep = c->value.n;
        }
        c->value.n = keep; /* no spaces at the end */
    } else {
        if (x == ';' || x == '#')
            while ((x = peek(c)) >= 0 && x != '\n') next(c);
        if (x >= 0 && next(c) != '\n') bad_line(g, c);
    }
    ag_cstr(g, &c->value);
}

/* the next thing in the file: 1 a section, 2 a variable, 0 the end */
static int step(agit *g, scan *c) {
    int x;
    if (!c->at && c->n >= 3 && !memcmp(c->s, "\xEF\xBB\xBF", 3)) c->at = 3;
    if (!c->line) c->line = 1;
    for (;;) {
        c->start = c->at;
        x = peek(c);
        if (x < 0) return 0;
        if (is_space(x)) next(c);
        else if (x == ';' || x == '#') {
            while ((x = next(c)) >= 0 && x != '\n') {}
        } else break;
    }
    if (x == '[') {
        next(c);
        header(g, c);
        c->end = c->at;
        return 1;
    }
    if (ag_lower(x) < 'a' || ag_lower(x) > 'z') bad_line(g, c);
    variable(g, c);
    c->end = c->at;
    return 2;
}

static char *lower_ends(agit *g, const char *key) { /* "Core.AutoCRLF", "branch.Main.Merge" */
    char *k = ag_strdup(g, key), *last = strrchr(k, '.'), *s;
    for (s = k; *s && *s != '.'; s++) *s = (char)ag_lower(*s);
    for (s = last; s && *s; s++) *s = (char)ag_lower(*s);
    return k;
}

char *ag_cfg_key(agit *g, const char *key) {
    const char *first = strchr(key, '.'), *last = strrchr(key, '.'), *s;
    if (!first || last == key || !last[1] || !((ag_lower(last[1]) >= 'a' && ag_lower(last[1]) <= 'z'))) return 0;
    for (s = key; *s; s++)
        if (((s < first || s > last) && !is_word(*s)) || *s == '\n') return 0;
    return lower_ends(g, key);
}

/* ------------------------------------------------------------------ reading */

static void add(agit *g, const char *key, const char *value, int level) {
    ag_cfg *c = g->cfg;
    AG_ROOM(g, c->a, c->n, c->cap, entry);
    ag_keep(g, c->a);
    c->a[c->n].key = ag_strdup(g, key);
    c->a[c->n].value = value ? ag_strdup(g, value) : 0;
    c->a[c->n].level = level;
    ag_keep(g, c->a[c->n].key), ag_keep(g, c->a[c->n].value);
    c->n++;
}

char *ag_expand(agit *g, const char *path) {
    char *home;
    if (path[0] != '~' || (path[1] && path[1] != '/')) return ag_strdup(g, path);
    home = ag_home(g);
    if (!home) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s': HOME is not set", path);
    return ag_str(g, "%s%s", home, path + 1);
}

static char *dir_of(agit *g, const char *file) {
    const char *s = strrchr(file, '/');
    return s ? ag_strndup(g, file, (size_t)(s - file)) : ag_strdup(g, ".");
}

static int condition(agit *g, const char *c, const char *file) {
    char *pat, *t;
    const char *subject;
    int icase = 0, ok;
    if (ag_starts(c, "onbranch:")) {
        char *head = g->dir ? ag_symref(g, "HEAD") : 0;
        if (!head || !ag_starts(head, "refs/heads/")) return 0;
        subject = head + 11, pat = ag_strdup(g, c + 9);
    } else if (ag_starts(c, "gitdir:") || ag_starts(c, "gitdir/i:")) {
        if (!g->dir) return 0;
        icase = c[6] == '/' || g->icase;
        c = strchr(c, ':') + 1;
        subject = g->dir;
        pat = c[0] == '.' && c[1] == '/' ? ag_str(g, "%s/%s", dir_of(g, file), c + 2) : ag_expand(g, c);
        if (ag_is_abs(pat)) {
            t = ag_abs(g, pat);
            if (ag_ends(pat, "/")) t = ag_str(g, "%s/", t);
            pat = t;
        } else pat = ag_str(g, "**/%s", pat);
    } else return 0;
    if (ag_ends(pat, "/")) pat = ag_str(g, "%s**", pat);
    ok = ag_glob(pat, subject, 1, icase);
    if (!ok && subject == g->dir) { /* ~/work/ stands for the directory itself too */
        t = ag_str(g, "%s/", g->dir);
        ok = ag_glob(pat, t, 1, icase);
    }
    return ok;
}

static void read_file(agit *g, const char *file, int level, int depth);

static void read_text(agit *g, const char *text, size_t n, const char *file, int level, int depth) {
    scan c;
    int what;
    memset(&c, 0, sizeof c);
    c.s = text, c.n = n, c.file = file;
    while ((what = step(g, &c)) != 0) {
        char *full, *key;
        const char *value = c.has_value ? c.value.p : 0;
        if (what != 2) continue;
        full = ag_str(g, "%s.%s", c.section.p, c.name.p);
        key = lower_ends(g, full);
        ag_free(full);
        add(g, key, value, level);
        if (value && (!strcmp(key, "include.path") ||
                      (ag_starts(key, "includeif.") && ag_ends(key, ".path") && strlen(key) > 15 &&
                       condition(g, ag_strndup(g, key + 10, strlen(key) - 15), file)))) {
            char *p = ag_expand(g, value), *dir = dir_of(g, file), *q = ag_join(g, dir, p);
            if (depth >= AGIT_MAX_CONFIG_DEPTH) ag_fail(g, AGIT_ERR_LIMIT, "'%s': more than %u files include each other", file, (unsigned)AGIT_MAX_CONFIG_DEPTH);
            read_file(g, q, level, depth + 1);
            ag_free(p), ag_free(dir), ag_free(q);
        }
        ag_free(key);
    }
    ag_free(c.section.p), ag_free(c.name.p), ag_free(c.value.p);
}

static void read_file(agit *g, const char *file, int level, int depth) {
    size_t n = 0;
    char *text = ag_slurp(g, file, AGIT_MAX_CONFIG_BYTES, &n);
    if (!text) return;
    read_text(g, text, n, file, level, depth);
    ag_free(text);
}

static char *user_file(agit *g, int second) { /* first $XDG_CONFIG_HOME/git/config, then ~/.gitconfig */
    char *home = ag_home(g), *xdg = ag_getenv(g, "XDG_CONFIG_HOME");
    if (second) return home ? ag_str(g, "%s/.gitconfig", home) : 0;
    if (xdg && *xdg) return ag_str(g, "%s/git/config", xdg);
    return home ? ag_str(g, "%s/.config/git/config", home) : 0;
}

static void load(agit *g, void *arg) {
    char *f, *k;
    const char *s;
    uint64_t n = 0, i;
    (void)arg;
    /* the system's: on Windows there is no one place, and that of Git for Windows is for its own programs */
    if ((f = ag_getenv(g, "GIT_CONFIG_SYSTEM")) != 0) read_file(g, f, AG_SYSTEM, 0);
    else if (!AG_WIN && ag_bool((k = ag_getenv(g, "GIT_CONFIG_NOSYSTEM")) ? k : "0") != 1) read_file(g, "/etc/gitconfig", AG_SYSTEM, 0);
    if ((f = ag_getenv(g, "GIT_CONFIG_GLOBAL")) != 0) {
        if (*f) read_file(g, f, AG_GLOBAL, 0);
    } else {
        if ((f = user_file(g, 0)) != 0) read_file(g, f, AG_GLOBAL, 0);
        if ((f = user_file(g, 1)) != 0) read_file(g, f, AG_GLOBAL, 0);
    }
    if (g->common) {
        read_file(g, ag_str(g, "%s/config", g->common), AG_LOCAL, 0);
        if (ag_get_bool(g, "extensions.worktreeconfig", 0)) read_file(g, ag_str(g, "%s/config.worktree", g->dir), AG_LOCAL, 0);
    }
    k = ag_getenv(g, "GIT_CONFIG_COUNT");
    if (k && *k && !ag_number(k, strlen(k), 10, 1000, &n)) ag_fail(g, AGIT_ERR_ARG, "GIT_CONFIG_COUNT is '%s'", k);
    for (i = 0; i < n; i++) {
        char *key = ag_getenv(g, ag_str(g, "GIT_CONFIG_KEY_%L", i)), *value = ag_getenv(g, ag_str(g, "GIT_CONFIG_VALUE_%L", i));
        if (!key || !(k = ag_cfg_key(g, key))) ag_fail(g, AGIT_ERR_ARG, "GIT_CONFIG_KEY_%L is missing or no key", i);
        add(g, k, value ? value : "", AG_COMMAND);
    }
    for (s = g->rt->overrides.p; s && s < g->rt->overrides.p + g->rt->overrides.n; s += strlen(s) + 1) {
        const char *e = strchr(s, '=');
        char *key = e ? ag_strndup(g, s, (size_t)(e - s)) : ag_strdup(g, s);
        if (!(k = ag_cfg_key(g, key))) ag_fail(g, AGIT_ERR_ARG, "-c %s: not a key of the form section.name", key);
        add(g, k, e ? e + 1 : 0, AG_COMMAND);
    }
}

void ag_cfg_load(agit *g) {
    ag_cfg *c = AG_NEW(g, ag_cfg);
    int code;
    ag_keep(g, c);
    c->old = g->cfg;
    g->cfg = c;
    code = ag_try(g, load, 0, 1);
    if (code) ag_rethrow(g, code);
}

void ag_cfg_free(agit *g) {
    while (g->cfg) {
        ag_cfg *c = g->cfg;
        g->cfg = c->old;
        while (c->n) c->n--, ag_free(c->a[c->n].key), ag_free(c->a[c->n].value);
        ag_free(c->a), ag_free(c);
    }
}

/* ------------------------------------------------------------------ asking */

static const entry *find(agit *g, const char *key) {
    size_t i;
    if (!g->cfg) return 0;
    for (i = g->cfg->n; i-- > 0;)
        if (!strcmp(g->cfg->a[i].key, key)) return &g->cfg->a[i];
    return 0;
}

const char *ag_get(agit *g, const char *key) {
    const entry *e = find(g, key);
    return !e ? 0 : e->value ? e->value : "";
}

int ag_bool(const char *v) {
    uint64_t x;
    size_t n;
    if (!ag_icmp(v, "true") || !ag_icmp(v, "yes") || !ag_icmp(v, "on")) return 1;
    if (!*v || !ag_icmp(v, "false") || !ag_icmp(v, "no") || !ag_icmp(v, "off")) return 0;
    v += *v == '-';
    n = strlen(v);
    if (n > 1 && strchr("kKmMgG", v[n - 1])) n--;
    return ag_number(v, n, 10, INT32_MAX, &x) ? x != 0 : -1;
}

int ag_get_bool(agit *g, const char *key, int dflt) {
    const entry *e = find(g, key);
    int v;
    if (!e) return dflt;
    if (!e->value) return 1;
    if ((v = ag_bool(e->value)) < 0) ag_fail(g, AGIT_ERR_ARG, "bad boolean value '%s' for '%s'", e->value, key);
    return v;
}

int64_t ag_get_int(agit *g, const char *key, int64_t dflt) {
    const char *v = ag_get(g, key);
    size_t n, minus;
    uint64_t x;
    int unit;
    if (!v) return dflt;
    minus = *v == '-', v += minus;
    n = strspn(v, "0123456789");
    unit = ag_lower(v[n]);
    if (!ag_number(v, n, 10, (uint64_t)1 << 32, &x) || (v[n] && (v[n + 1] || !strchr("kmg", unit)))) ag_fail(g, AGIT_ERR_ARG, "bad number '%s' for '%s'", v, key);
    x <<= unit == 'k' ? 10 : unit == 'm' ? 20 : unit == 'g' ? 30 : 0;
    return minus ? -(int64_t)x : (int64_t)x;
}

int ag_get_each(agit *g, const char *key, int from, int (*fn)(agit *g, void *ctx, const char *key, const char *value), void *ctx) {
    const ag_cfg *c = g->cfg;
    const int below = !*key || ag_ends(key, ".");
    size_t i;
    int rc = 0;
    for (i = 0; c && i < c->n && !rc; i++) {
        const entry *e = &c->a[i];
        if (from == AG_SAFE ? e->level == AG_LOCAL : from != AG_ANY && e->level != from) continue;
        if (below ? ag_starts(e->key, key) : !strcmp(e->key, key)) rc = fn(g, ctx, e->key, e->value);
    }
    return rc;
}

/* ------------------------------------------------------------------ writing */

char *ag_cfg_path(agit *g, int global) {
    char *f;
    ag_stat st;
    if (!global) return ag_str(g, "%s/config", g->common);
    if ((f = ag_getenv(g, "GIT_CONFIG_GLOBAL")) != 0 && *f) return f;
    f = user_file(g, 0);
    if (f && ag_stat_follow(g, f, &st) == AG_FILE && ag_stat_follow(g, user_file(g, 1), &st) != AG_FILE) return f;
    f = user_file(g, 1);
    if (!f) ag_fail(g, AGIT_ERR_NOTFOUND, "HOME is not set");
    return f;
}

static void put_section(agit *g, ag_buf *b, const char *section) {
    const char *dot = strchr(section, '.'), *s;
    if (!dot) {
        ag_fmt(g, b, "[%s]\n", section);
        return;
    }
    ag_fmt(g, b, "[%S \"", section, (size_t)(dot - section));
    for (s = dot + 1; *s; s++) {
        if (*s == '"' || *s == '\\') ag_putc(g, b, '\\');
        ag_putc(g, b, *s);
    }
    ag_puts(g, b, "\"]\n");
}

static void put_variable(agit *g, ag_buf *b, const char *name, const char *value) {
    const size_t n = strlen(value);
    const int quote = n && (value[0] == ' ' || strchr(" \v\f", value[n - 1]) || strpbrk(value, ";#\r"));
    const char *s;
    ag_fmt(g, b, quote ? "\t%s = \"" : "\t%s = ", name);
    for (s = value; *s; s++) {
        if (*s == '\n') ag_puts(g, b, "\\n");
        else if (*s == '\t') ag_puts(g, b, "\\t");
        else {
            if (*s == '"' || *s == '\\') ag_putc(g, b, '\\');
            ag_putc(g, b, *s);
        }
    }
    ag_puts(g, b, quote ? "\"\n" : "\n");
}

typedef struct change {
    const char *file, *key, *value;
    int all, add, done;
} change;

static size_t line_start(const char *s, size_t at) {
    while (at && (s[at - 1] == ' ' || s[at - 1] == '\t')) at--;
    return at;
}

typedef struct span {
    size_t from, to;
} span;

static void set(agit *g, void *arg) {
    change *c = (change *)arg;
    ag_file *f;
    scan sc;
    ag_buf out = {0};
    char *text, *section, *key = ag_cfg_key(g, c->key), *shown;
    const char *name;
    size_t n = 0, copied = 0, i, n_cut = 0, cap = 0, last = SIZE_MAX, from = 0, after = 0, first = 0, vars = 0, found = 0;
    span *cut = 0, x;
    int what, inside = 0;
    if (!key) ag_fail(g, AGIT_ERR_ARG, "'%s' is not a key of the form section.name", c->key);
    ag_mkparents(g, c->file);
    f = ag_lock(g, c->file);
    text = ag_slurp(g, c->file, AGIT_MAX_CONFIG_BYTES, &n);
    if (!text) text = ag_strdup(g, "");
    name = strrchr(c->key, '.') + 1;
    section = ag_strndup(g, key, (size_t)(strrchr(key, '.') - key));
    memset(&sc, 0, sizeof sc);
    sc.s = text, sc.n = n, sc.file = c->file;
    do {
        what = step(g, &sc);
        if (what != 2) { /* a section that is empty after its last variable has gone is removed too */
            if (inside && !vars && !c->value && n_cut > first) {
                size_t k = after;
                for (i = first; k < sc.start; k++) {
                    while (i < n_cut && k == cut[i].from) k = cut[i++].to; /* one may begin where the other ends */
                    if (k < sc.start && !is_space((uint8_t)text[k])) break;
                }
                if (k >= sc.start) cut[first].from = line_start(text, from), cut[first].to = sc.start, n_cut = first + 1;
            }
            inside = what && !strcmp(sc.section.p, section);
            from = sc.start, after = sc.end, first = n_cut, vars = 0;
            if (inside) last = sc.end;
            if (inside && last < n && text[last] == '\r') last++;
            if (inside && last < n && text[last] == '\n') last++;
            continue;
        }
        if (!inside) continue;
        last = sc.end;
        if (ag_icmp(sc.name.p, name) || (c->add && c->value)) {
            vars++;
            continue;
        }
        if (n_cut + 1 >= cap) {
            cap = cap * 2 + 8;
            cut = (span *)ag_realloc(g, cut, ag_mul(g, cap, sizeof *cut));
        }
        x.from = line_start(text, sc.start), x.to = sc.end;
        cut[n_cut++] = x, found++;
    } while (what);
    c->done = n_cut > 0 || c->value;
    if (found > 1 && !c->all) ag_fail(g, AGIT_ERR_CONFLICT, "'%s' has more than one value", c->key);
    shown = ag_strndup(g, name, strlen(name));
    for (i = 0; i < n_cut; i++) {
        ag_put(g, &out, text + copied, cut[i].from - copied);
        copied = cut[i].to;
        if (c->value && i + 1 == n_cut) {
            if (out.n && out.p[out.n - 1] != '\n') ag_putc(g, &out, '\n');
            put_variable(g, &out, shown, c->value);
        }
    }
    if (c->value && !n_cut) {
        const size_t at = last == SIZE_MAX ? n : last;
        ag_put(g, &out, text, at);
        copied = at;
        if (out.n && out.p[out.n - 1] != '\n') ag_putc(g, &out, '\n');
        if (last == SIZE_MAX) put_section(g, &out, section);
        put_variable(g, &out, shown, c->value);
    }
    ag_put(g, &out, text + copied, n - copied);
    if (!c->done) {
        char *t = ag_strdup(g, f->path);
        ag_close(f);
        ag_unlink(g, t);
        return;
    }
    ag_write(g, f, out.p, out.n);
    ag_finish(g, f, 0);
}

int ag_cfg_set(agit *g, const char *file, const char *key, const char *value, int all, int add_) {
    change c;
    int code;
    memset(&c, 0, sizeof c);
    c.file = file, c.key = key, c.value = value, c.all = all, c.add = add_;
    code = ag_try(g, set, &c, 1);
    if (code) ag_rethrow(g, code);
    if (c.done) ag_cfg_load(g);
    return c.done;
}

static void move_section(agit *g, void *arg) {
    change *c = (change *)arg;
    ag_file *f = ag_lock(g, c->file);
    scan sc;
    ag_buf out = {0};
    size_t n = 0, copied = 0;
    char *text = ag_slurp(g, c->file, AGIT_MAX_CONFIG_BYTES, &n);
    int what, inside = 0;
    memset(&sc, 0, sizeof sc);
    sc.s = text ? text : "", sc.n = n, sc.file = c->file;
    do {
        what = step(g, &sc);
        if (what == 2) continue;
        if (inside) copied = sc.start; /* one that is removed ends here */
        inside = what && !strcmp(sc.section.p, c->key);
        if (inside) {
            const size_t from = line_start(sc.s, sc.start);
            ag_put(g, &out, sc.s + copied, from > copied ? from - copied : 0);
            c->done = 1;
            if (c->value) {
                put_section(g, &out, c->value);
                copied = sc.end;
                if (copied < n && sc.s[copied] == '\r') copied++;
                if (copied < n && sc.s[copied] == '\n') copied++;
                inside = 0;
            }
        }
    } while (what);
    ag_put(g, &out, sc.s + copied, n - copied);
    ag_write(g, f, out.p, out.n);
    ag_finish(g, f, 0);
}

int ag_cfg_section(agit *g, const char *file, const char *section, const char *to) {
    change c;
    int code;
    memset(&c, 0, sizeof c);
    c.file = file, c.key = section, c.value = to;
    code = ag_try(g, move_section, &c, 1);
    if (code) ag_rethrow(g, code);
    if (c.done) ag_cfg_load(g);
    return c.done;
}
