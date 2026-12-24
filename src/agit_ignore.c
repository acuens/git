/*
 * agit_ignore.c - patterns: the glob of Git, .gitignore, .gitattributes, and paths on a command line.
 */
#include "agit_internal.h"

/* ------------------------------------------------------------------ the glob */

/* "[a-z]" at p against c: the length of the class, 0 when it is not closed */
static size_t klass(const char *p, uint8_t c, int icase, int *hit) {
    static const char names[] = "alnum\0alpha\0blank\0cntrl\0digit\0graph\0lower\0print\0punct\0space\0upper\0xdigit\0";
    size_t i = 1;
    int neg = 0, first = 1, ok = 0;
    if (p[i] == '!' || p[i] == '^') neg = 1, i++;
    for (; p[i] && (first || p[i] != ']'); first = 0) {
        uint8_t lo, hi;
        if (p[i] == '[' && p[i + 1] == ':') {
            const char *e = strstr(p + i + 2, ":]"), *n;
            const int l = ag_lower(c), al = l >= 'a' && l <= 'z', dg = c >= '0' && c <= '9';
            int k = 0;
            if (e) {
                for (n = names; *n && (strlen(n) != (size_t)(e - p) - i - 2 || memcmp(n, p + i + 2, strlen(n))); n += strlen(n) + 1) k++;
                ok |= k == 0   ? al || dg
                      : k == 1 ? al
                      : k == 2 ? c == ' ' || c == '\t'
                      : k == 3 ? c < 32 || c == 127
                      : k == 4 ? dg
                      : k == 5 ? c > 32 && c < 127
                      : k == 6 ? al && (icase || c >= 'a')
                      : k == 7 ? c >= 32 && c < 127
                      : k == 8 ? c > 32 && c < 127 && !al && !dg
                      : k == 9 ? ag_space(c)
                      : k == 10 ? al && (icase || c <= 'Z')
                      : k == 11 ? dg || (l >= 'a' && l <= 'f')
                                : 0;
                i = (size_t)(e - p) + 2;
                continue;
            }
        }
        if (p[i] == '\\' && p[i + 1]) i++;
        lo = hi = (uint8_t)p[i++];
        if (p[i] == '-' && p[i + 1] && p[i + 1] != ']') {
            i++;
            if (p[i] == '\\' && p[i + 1]) i++;
            hi = (uint8_t)p[i++];
        }
        ok |= c >= lo && c <= hi;
        if (icase) {
            const int l = ag_lower(c), u = c >= 'a' && c <= 'z' ? c - 32 : c;
            ok |= (l >= lo && l <= hi) || (u >= lo && u <= hi);
        }
    }
    *hit = ok != neg;
    return p[i] ? i + 1 : 0;
}

/* no recursion: one point to go back to for "*" and one for "**" are enough */
int ag_glob(const char *pat, const char *s, int path, int icase) {
    const char *p = pat, *star = 0, *star_s = 0, *deep = 0, *deep_s = 0;
    for (;;) {
        int hit = 0;
        size_t n = 1;
        if (*p == '*') {
            const char *q = p;
            while (*q == '*') q++;
            if (path && q - p >= 2 && (p == pat || p[-1] == '/') && (!*q || *q == '/')) {
                if (!*q) return 1;
                deep = p = q + 1, deep_s = s, star = 0;
                continue;
            }
            star = p = q, star_s = s;
            if (!*p) {
                if (!path || !strchr(s, '/')) return 1;
                goto back;
            }
            continue;
        }
        if (!*s) {
            if (!*p) return 1;
            return 0; /* what is left of the pattern needs more, and going back only leaves more of s */
        }
        if (*p == '?') hit = !path || *s != '/';
        else if (*p == '[' && (n = klass(p, (uint8_t)*s, icase, &hit)) != 0) {
            if (path && *s == '/') hit = 0;
        } else {
            n = 1;
            if (*p == '\\' && p[1]) p++;
            hit = *p && (*p == *s || (icase && ag_lower((uint8_t)*p) == ag_lower((uint8_t)*s)));
        }
        if (hit) {
            p += n, s++;
            continue;
        }
    back:
        if (star && *star_s && !(path && *star_s == '/')) {
            s = ++star_s, p = star;
        } else if (deep && (deep_s = strchr(deep_s, '/')) != 0) {
            s = ++deep_s, p = deep, star = 0;
        } else return 0;
    }
}

/* ------------------------------------------------------------------ files of patterns */

typedef struct rule {
    char *pat;
    int not_, dir, whole; /* whole: against the path from here, not against the last name */
    char *attrs;          /* of .gitattributes */
} rule;

typedef struct macro { /* "[attr]name attributes" */
    struct macro *next;
    const char *name, *attrs;
} macro;

typedef struct rules { /* one file */
    struct rules *up;  /* of the directory above */
    char *base;        /* "" or "src/" */
    rule *a;
    size_t n, cap;
    macro *macros; /* the last one first */
} rules;

struct ag_ignore {
    rules *ignore, *attr;     /* of the directory asked about last; the root is at the end */
    rules *exclude[2];        /* core.excludesFile, info/exclude */
    rules *attributes[2];     /* core.attributesFile, info/attributes */
    char *clear;              /* a directory that is not ignored, nor any above it */
    const ag_index *index;    /* where attr was read */
    int index_first, ready;
    const char *autocrlf, *eol;
};

static void add_rule(agit *g, rules *r, char *s, int attrs) {
    rule x;
    char *e, *slash;
    size_t n;
    memset(&x, 0, sizeof x);
    if (attrs) {
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '"') { /* quoted as git prints paths */
            char *w = ++s, *d = s;
            while (*w && *w != '"') {
                if (*w == '\\' && w[1]) w++;
                *d++ = *w++;
            }
            e = *w ? w + 1 : w;
            if (d < e) *d = 0;
        } else e = s + strcspn(s, " \t");
        if (*e) *e++ = 0;
        x.attrs = e;
        if (ag_starts(s, "[attr]") && !*r->base) { /* only in the root and the files of the user */
            macro *m = AG_NEW(g, macro);
            m->name = s + 6, m->attrs = e, m->next = r->macros, r->macros = m;
        }
        if (*s == '!' || ag_starts(s, "[attr]")) return;
    } else {
        n = strlen(s);
        while (n && s[n - 1] == ' ' && !(n > 1 && s[n - 2] == '\\')) s[--n] = 0;
        if (*s == '!') x.not_ = 1, s++;
    }
    if (!*s || *s == '#') return;
    n = strlen(s);
    if (s[n - 1] == '/') x.dir = 1, s[n - 1] = 0;
    slash = strchr(s, '/');
    if (slash) x.whole = 1;
    if (*s == '/') s++;
    if (!*s) return;
    x.pat = s;
    AG_ROOM(g, r->a, r->n, r->cap, rule);
    r->a[r->n++] = x;
}

static rules *parse(agit *g, char *text, const char *base, int attrs) {
    rules *r = AG_NEW(g, rules);
    r->base = ag_strdup(g, base);
    if (text && ag_starts(text, "\xEF\xBB\xBF")) text += 3;
    while (text && *text) {
        char *e = text + strcspn(text, "\n"), *next = *e ? e + 1 : e;
        if (e > text && e[-1] == '\r') e[-1] = 0;
        *e = 0;
        if (*text && *text != '#') add_rule(g, r, text, attrs);
        text = next;
    }
    return r;
}

static char *user_file(agit *g, const char *key, const char *name) {
    const char *v = ag_get(g, key);
    char *home;
    if (v) return ag_expand(g, v);
    home = ag_getenv(g, "XDG_CONFIG_HOME");
    if (home && *home) return ag_str(g, "%s/git/%s", home, name);
    home = ag_home(g);
    return home ? ag_str(g, "%s/.config/git/%s", home, name) : ag_str(g, "%s/info/none", g->common);
}

ag_ignore *ag_ignore_new(agit *g) {
    ag_ignore *ig = AG_NEW(g, ag_ignore);
    ig->exclude[0] = parse(g, ag_slurp(g, user_file(g, "core.excludesfile", "ignore"), 1 << 24, 0), "", 0);
    ig->exclude[1] = parse(g, ag_slurp(g, ag_str(g, "%s/info/exclude", g->common), 1 << 24, 0), "", 0);
    ig->attributes[0] = parse(g, ag_slurp(g, user_file(g, "core.attributesfile", "attributes"), 1 << 24, 0), "", 1);
    ig->attributes[1] = parse(g, ag_slurp(g, ag_str(g, "%s/info/attributes", g->common), 1 << 24, 0), "", 1);
    ig->autocrlf = ag_get(g, "core.autocrlf");
    ig->eol = ag_get(g, "core.eol");
    return ig;
}

static char *read_in_tree(agit *g, const ag_ignore *ig, const char *dir, const char *name, int attrs) {
    char *path = ag_str(g, "%s%s", dir, name), *file, *text = 0;
    ag_stat st;
    int turn;
    for (turn = 0; turn < 2 && !text; turn++) {
        if (attrs && ig->index && (turn == 1) != (ig->index_first != 0)) {
            const ag_ent *e = ag_index_get(ig->index, path);
            ag_obj o;
            if (!e || !AG_IS_REG(e->mode) || !ag_find(g, &e->id, &o) || o.type != AGIT_BLOB || o.n > 1 << 24) continue;
            text = (char *)o.p;
        } else if (g->work && (turn == 0 || attrs) && !(attrs && ig->index_first > 1)) {
            file = ag_str(g, "%s/%s", g->work, path);
            if (ag_lstat(g, file, &st) == AG_FILE) text = ag_slurp(g, file, 1 << 24, 0); /* a link is not followed */
            ag_free(file);
        }
    }
    ag_free(path);
    return text;
}

/* the files of all directories above path, the nearest first */
static rules *chain(agit *g, ag_ignore *ig, rules *r, const char *path, const char *name, int attrs) {
    size_t at;
    while (r && strncmp(path, r->base, strlen(r->base))) r = r->up;
    if (!r) r = parse(g, read_in_tree(g, ig, "", name, attrs), "", attrs);
    for (at = strlen(r->base);;) {
        const char *s = strchr(path + at, '/');
        char *dir;
        rules *x;
        if (!s) return r;
        at = (size_t)(s - path) + 1;
        dir = ag_strndup(g, path, at);
        x = parse(g, read_in_tree(g, ig, dir, name, attrs), dir, attrs);
        x->up = r, r = x;
    }
}

static int matches(const agit *g, const rules *r, const rule *x, const char *path, const char *last, int is_dir) {
    if (x->dir && !is_dir) return 0;
    if (x->whole) return ag_glob(x->pat, path + strlen(r->base), 1, g->icase);
    return ag_glob(x->pat, last, 0, g->icase);
}

/* 1 ignored, 0 not, -1 this file says nothing */
static int judge(const agit *g, const rules *r, const char *path, const char *last, int is_dir) {
    size_t i;
    for (i = r->n; i-- > 0;)
        if (matches(g, r, &r->a[i], path, last, is_dir)) return !r->a[i].not_;
    return -1;
}

static int ignored_here(agit *g, ag_ignore *ig, const char *path, int is_dir) {
    const char *last = strrchr(path, '/');
    const rules *r;
    int i, v;
    last = last ? last + 1 : path;
    ig->ignore = chain(g, ig, ig->ignore, path, ".gitignore", 0);
    for (r = ig->ignore; r; r = r->up)
        if ((v = judge(g, r, path, last, is_dir)) >= 0) return v;
    for (i = 1; i >= 0; i--)
        if ((v = judge(g, ig->exclude[i], path, last, is_dir)) >= 0) return v;
    return 0;
}

int ag_ignored(agit *g, ag_ignore *ig, const char *path, int is_dir) {
    const char *s = strrchr(path, '/');
    const size_t n = s ? (size_t)(s - path) : 0;
    if (!ig) return 0;
    if (n && !(ig->clear && strlen(ig->clear) == n && !memcmp(ig->clear, path, n))) {
        char *dir = ag_strndup(g, path, n);
        if (ag_ignored(g, ig, dir, 1)) return 1;
        ig->clear = dir;
    }
    return ignored_here(g, ig, path, is_dir);
}

/* ------------------------------------------------------------------ attributes */

typedef struct found {
    const char *text, *crlf, *eol, *diff, *filter, *encoding, *export_ignore; /* NULL not said, "" set, "-" unset, or a value */
    size_t filter_n;
    const macro *macros[3]; /* of info/attributes, the root, core.attributesFile */
} found;

static void set_attrs(found *f, const char *s, int depth) {
    while (*(s += strspn(s, " \t"))) {
        const size_t n = strcspn(s, " \t");
        const char *name = s + (*s == '-' || *s == '!'), *eq = (const char *)memchr(s, '=', n);
        const size_t k = (size_t)((eq ? eq : s + n) - name);
        const char *v = *s == '-' ? "-" : *s == '!' ? 0 : eq ? eq + 1 : "";
#define IS(word) (k == sizeof word - 1 && !memcmp(name, word, k))
        if (IS("text")) f->text = v;
        else if (IS("crlf")) f->crlf = v;
        else if (IS("eol")) f->eol = v;
        else if (IS("diff")) f->diff = v;
        else if (IS("filter")) f->filter = v, f->filter_n = eq ? (size_t)(s + n - eq) - 1 : 0;
        else if (IS("working-tree-encoding")) f->encoding = v;
        else if (IS("export-ignore")) f->export_ignore = v;
        else if (v && !*v && depth < 8) {
            const macro *m = 0;
            size_t i;
            for (i = 0; i < 3 && !m; i++)
                for (m = f->macros[i]; m && (strlen(m->name) != k || memcmp(m->name, name, k)); m = m->next) {}
            if (m) set_attrs(f, m->attrs, depth + 1);
            else if (IS("binary")) f->text = f->diff = "-";
        }
#undef IS
        s += n;
    }
}

static void apply(const agit *g, const rules *r, const char *path, const char *last, found *f) {
    size_t i;
    for (i = 0; i < r->n; i++)
        if (!r->a[i].dir && matches(g, r, &r->a[i], path, last, 0)) set_attrs(f, r->a[i].attrs, 0);
}

static void apply_up(const agit *g, const rules *r, const char *path, const char *last, found *f) { /* the root first */
    if (r->up) apply_up(g, r->up, path, last, f);
    apply(g, r, path, last, f);
}

static int is_word(const char *v, const char *word) {
    const size_t n = strlen(word);
    return v && !strncmp(v, word, n) && (!v[n] || v[n] == ' ' || v[n] == '\t');
}

void ag_attr(agit *g, ag_ignore *ig, const char *path, const ag_index *index, int index_first, ag_attrs *out) {
    const char *last = strrchr(path, '/');
    const rules *root;
    found f;
    memset(&f, 0, sizeof f), memset(out, 0, sizeof *out);
    last = last ? last + 1 : path;
    if (!ig->ready || ig->index != index || ig->index_first != index_first) ig->attr = 0, ig->index = index, ig->index_first = index_first, ig->ready = 1;
    ig->attr = chain(g, ig, ig->attr, path, ".gitattributes", 1);
    for (root = ig->attr; root->up; root = root->up) {}
    f.macros[0] = ig->attributes[1]->macros, f.macros[1] = root->macros, f.macros[2] = ig->attributes[0]->macros;
    apply(g, ig->attributes[0], path, last, &f);
    apply_up(g, ig->attr, path, last, &f);
    apply(g, ig->attributes[1], path, last, &f);
    if (!f.text) f.text = f.crlf; /* the old name of the attribute; crlf=input is text eol=lf */
    if (is_word(f.text, "input")) f.text = "", f.eol = "lf";
    if (!f.text && (is_word(f.eol, "lf") || is_word(f.eol, "crlf"))) f.text = "";
    out->crlf = ig->autocrlf && !ag_icmp(ig->autocrlf, "input") ? 0
                : ig->autocrlf && ag_bool(ig->autocrlf) != 0    ? 1
                : ig->eol && !ag_icmp(ig->eol, "crlf")          ? 1
                : ig->eol && !ag_icmp(ig->eol, "native")        ? AG_WIN
                                                                : 0;
    if (is_word(f.eol, "crlf")) out->crlf = 1;
    else if (is_word(f.eol, "lf")) out->crlf = 0;
    if (!f.text) out->text = ig->autocrlf && (!ag_icmp(ig->autocrlf, "input") || ag_bool(ig->autocrlf) != 0) ? 2 : 0;
    else out->text = *f.text == '-' ? 0 : is_word(f.text, "auto") ? 2 : 1;
    out->diff = !f.diff ? -1 : *f.diff != '-';
    out->export_ignore = f.export_ignore && *f.export_ignore != '-';
    if (f.filter && f.filter_n) {
        char *name = ag_strndup(g, f.filter, f.filter_n);
        if (ag_get(g, ag_str(g, "filter.%s.clean", name)) || ag_get(g, ag_str(g, "filter.%s.process", name))) out->filter = name;
    }
    if (f.encoding && *f.encoding && *f.encoding != '-' && !is_word(f.encoding, "UTF-8") && !is_word(f.encoding, "utf-8")) out->filter = "working-tree-encoding";
}

/* ------------------------------------------------------------------ paths of a command line */

void ag_specs_parse(agit *g, ag_specs *s, const char *const *args, size_t n) {
    size_t i;
    memset(s, 0, sizeof *s);
    s->a = (ag_spec *)ag_zalloc(g, ag_mul(g, n + 1, sizeof *s->a));
    s->all = 1;
    for (i = 0; i < n; i++) {
        ag_spec *x = &s->a[s->n++];
        const char *a = args[i];
        char *p, *q;
        int top = 0, literal = 0, glob = 0;
        size_t k;
        if (!*a) ag_fail(g, AGIT_ERR_ARG, "an empty word is no path; '.' is everything here"); /* rm -r "$unset" */
        if (*a == ':' && a[1] == '(') {
            const char *e = strchr(a, ')');
            for (a += 2; e && a < e; a += k + (a[k] == ',')) {
                k = strcspn(a, ",)");
                if (k == 3 && !memcmp(a, "top", 3)) top = 1;
                else if (k == 7 && !memcmp(a, "exclude", 7)) x->not_ = 1;
                else if (k == 7 && !memcmp(a, "literal", 7)) literal = 1;
                else if (k == 4 && !memcmp(a, "glob", 4)) glob = 1;
                else e = 0;
            }
            if (!e) ag_fail(g, AGIT_ERR_UNSUPPORTED, "'%s': only top, exclude, glob and literal are supported here", args[i]);
            a = e + 1;
        } else if (*a == ':' && a[1]) {
            for (a++; *a == '/' || *a == '!' || *a == '^'; a++) {
                if (*a == '/') top = 1;
                else x->not_ = 1;
            }
            if (*a == ':') a++;
        }
        p = ag_strdup(g, a);
        if (AG_WIN)
            for (q = p; *q; q++)
                if (*q == '\\') *q = '/';
        k = strlen(p);
        x->dir = k && p[k - 1] == '/';
        if (!g->work) ag_fail(g, AGIT_ERR_ARG, "paths need a working tree");
        if (!ag_is_abs(p)) p = ag_str(g, "%s/%s%s", g->work, top ? "" : g->prefix, p);
        p = ag_abs(g, p);
        k = strlen(g->work);
        if (g->icase ? ag_icmpn(p, g->work, k) : strncmp(p, g->work, k)) k = SIZE_MAX;
        else if (p[k] == '/') k++;
        else if (p[k] && !ag_ends(g->work, "/")) k = SIZE_MAX;
        if (k == SIZE_MAX) ag_fail(g, AGIT_ERR_SECURITY, "'%s' is outside the repository '%s'", args[i], g->work);
        x->p = p + k, x->n = strlen(x->p);
        x->glob = literal || !strpbrk(x->p, "*?[") ? 0 : glob ? 2 : 1;
        if (x->not_) s->any_not = 1;
        else s->all = 0;
    }
}

static int one(const agit *g, const ag_spec *x, const char *path, int is_dir) {
    const size_t n = strlen(path);
    if (!x->n) return 1;
    if (n >= x->n && !memcmp(path, x->p, x->n) && (path[x->n] == '/' || (!path[x->n] && (!x->dir || is_dir)))) return 1;
    if (!x->glob) return 0;
    (void)g;
    return ag_glob(x->p, path, x->glob == 2, 0);
}

int ag_spec_match(agit *g, ag_specs *s, const char *path, int is_dir) {
    size_t i;
    int yes;
    if (!s) return 1;
    yes = s->all;
    for (i = 0; i < s->n; i++)
        if (!s->a[i].not_ && (!yes || !s->a[i].used) && one(g, &s->a[i], path, is_dir)) yes = 1, s->a[i].used = 1;
    if (yes && s->any_not)
        for (i = 0; i < s->n; i++)
            if (s->a[i].not_ && one(g, &s->a[i], path, is_dir)) return 0;
    return yes;
}

int ag_spec_below(agit *g, const ag_specs *s, const char *dir) {
    const size_t n = strlen(dir);
    size_t i;
    (void)g;
    if (!s || s->all || !n) return 1;
    for (i = 0; i < s->n; i++) {
        const ag_spec *x = &s->a[i];
        const size_t k = x->glob ? strcspn(x->p, "*?[\\") : x->n, m = AG_MIN(n, k);
        if (x->not_ || memcmp(dir, x->p, m)) continue;
        if (n < k ? x->p[n] == '/' : x->glob || dir[k] == '/' || !dir[k]) return 1;
        if (!k) return 1;
    }
    return 0;
}

void ag_specs_check(agit *g, const ag_specs *s) {
    size_t i;
    for (i = 0; i < s->n; i++)
        if (!s->a[i].used && !s->a[i].not_ && s->a[i].n) ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' did not match any files", s->a[i].p);
}
