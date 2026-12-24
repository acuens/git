/*
 * agit_obj.c - what is inside trees, commits and tags, and which names a tree may contain.
 */
#include "agit_internal.h"

/* ------------------------------------------------------------------ names */

/* what HFS+ ignores in a name: a ".git" with one of these in it is .git there */
static int hfs_ignored(uint32_t c) {
    return (c >= 0x200C && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x206A && c <= 0x206F) || c == 0xFEFF;
}

static int is_dotgit(const char *s, size_t n) {
    size_t i = 0, k = 0;
    if (n >= 4 && !ag_icmpn(s, ".git", 4)) i = 4;
    else if (n >= 5 && !ag_icmpn(s, "git~1", 5)) i = 5; /* its short name on FAT and NTFS */
    if (i) {
        while (i < n && (s[i] == ' ' || s[i] == '.')) i++;
        if (i == n || s[i] == ':') return 1;
    }
    for (i = 0; i < n;) {
        uint32_t c = 0;
        const size_t m = ag_utf8(s + i, n - i, &c);
        if (!m) return 0;
        i += m;
        if (hfs_ignored(c)) continue;
        if (k == 4 || c > 127 || ag_lower((int)c) != ".git"[k]) return 0;
        k++;
    }
    return k == 4;
}

static int is_device(const char *s, size_t n) {
    static const char names[] = "con\0prn\0aux\0nul\0conin$\0conout$\0clock$\0";
    const char *p;
    size_t k = 0;
    while (k < n && s[k] != '.' && s[k] != ':') k++;
    while (k && s[k - 1] == ' ') k--;
    for (p = names; *p; p += strlen(p) + 1)
        if (strlen(p) == k && !ag_icmpn(s, p, k)) return 1;
    if (k < 4 || (ag_icmpn(s, "com", 3) && ag_icmpn(s, "lpt", 3))) return 0;
    if (k == 4) return s[3] >= '0' && s[3] <= '9';
    return k == 5 && (uint8_t)s[3] == 0xC2 && ((uint8_t)s[4] == 0xB9 || (uint8_t)s[4] == 0xB2 || (uint8_t)s[4] == 0xB3); /* superscript digits count too */
}

static int win_ok(const char *s, size_t n) { return !is_device(s, n) && s[n - 1] != '.' && s[n - 1] != ' '; }

int ag_name_ok(const agit *g, const char *s, size_t n, int strict) {
    const int ntfs = !g || AG_WIN || g->protect_ntfs;
    size_t i;
    if (!n || (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.')) return 0;
    for (i = 0; i < n; i++)
        if (!s[i] || s[i] == '/' || (ntfs && s[i] == '\\')) return 0;
    if (is_dotgit(s, n)) return 0;
    if (!strict || (g && !AG_WIN)) return 1;
    if (memchr(s, ':', n) || is_device(s, n)) return 0;
    if (AG_WIN && g) {
        if (!win_ok(s, n)) return 0;
        for (i = 0; i < n; i++)
            if ((uint8_t)s[i] < 32 || strchr("<>\"|?*", s[i])) return 0;
    }
    return 1;
}

int ag_path_ok(const agit *g, const char *path, int strict) {
    size_t depth = 0;
    for (;;) {
        const size_t n = strcspn(path, "/");
        if (!ag_name_ok(g, path, n, strict) || ++depth > AGIT_MAX_TREE_DEPTH) return 0;
        if (!path[n]) return 1;
        path += n + 1;
    }
}

char *ag_abs_new(agit *g, const char *path) {
    char *p = ag_abs(g, path);
    const char *s = p;
    ag_stat st;
    if (AG_WIN && ag_lstat(g, p, &st) == AG_NONE)
        for (; *s; s += strcspn(s, "/")) {
            while (*s == '/') s++;
            if (*s && !win_ok(s, strcspn(s, "/"))) ag_fail(g, AGIT_ERR_ARG, "'%s' is no name for a file on Windows", path);
        }
    return p;
}

int agit_check_path(const char *path) { return path && ag_path_ok(0, path, 1) ? AGIT_OK : AGIT_ERR_SECURITY; }

/* ------------------------------------------------------------------ trees */

int ag_name_cmp(const char *a, size_t an, int adir, const char *b, size_t bn, int bdir) {
    const size_t n = AG_MIN(an, bn);
    const int c = memcmp(a, b, n);
    int x, y;
    if (c) return c;
    x = an > n ? (uint8_t)a[n] : adir ? '/' : 0;
    y = bn > n ? (uint8_t)b[n] : bdir ? '/' : 0;
    return x - y;
}

int ag_path_cmp(const char *a, const char *b) { return strcmp(a, b); }

void ag_tree_init(ag_tree *t, const ag_obj *o) {
    memset(t, 0, sizeof *t);
    t->p = (const char *)o->p, t->end = t->p + o->n;
}

int ag_tree_next(agit *g, ag_tree *t) {
    const char *z;
    uint32_t m = 0;
    size_t i;
    int dir;
    if (t->p == t->end) return 0;
    for (i = 0; t->p + i < t->end && t->p[i] >= '0' && t->p[i] <= '7' && i < 7; i++) m = m << 3 | (uint32_t)(t->p[i] - '0');
    if (!i || t->p + i >= t->end || t->p[i] != ' ') ag_fail(g, AGIT_ERR_CORRUPT, "a tree is damaged: a bad mode");
    t->name = t->p + i + 1;
    z = (const char *)memchr(t->name, 0, (size_t)(t->end - t->name));
    if (!z || t->end - z < 21) ag_fail(g, AGIT_ERR_CORRUPT, "a tree is damaged: it ends too early");
    t->len = (size_t)(z - t->name);
    t->raw = m;
    if (AG_IS_REG(m)) m = m & 0100 ? 0100755 : 0100644;
    else if (AG_IS_DIR(m) || AG_IS_LNK(m) || AG_IS_SUB(m)) m &= 0170000;
    else ag_fail(g, AGIT_ERR_SECURITY, "a tree has an entry of the mode %o", (unsigned)m);
    t->mode = m;
    if (!ag_name_ok(g, t->name, t->len, 0)) ag_fail(g, AGIT_ERR_SECURITY, "a tree has an entry with the forbidden name %s", ag_quoted(g, t->name));
    dir = AG_IS_DIR(m);
    if (t->last && (ag_name_cmp(t->last, t->last_n, t->last_dir, t->name, t->len, dir) >= 0 || (t->last_n == t->len && !memcmp(t->last, t->name, t->len))))
        ag_fail(g, AGIT_ERR_CORRUPT, "a tree is damaged: its entries are not in order, or one is there twice");
    t->last = t->name, t->last_n = t->len, t->last_dir = dir;
    memcpy(t->id.b, z + 1, 20);
    t->p = z + 21;
    return 1;
}

int ag_tree_path(agit *g, const agit_oid *tree, const char *path, agit_oid *id, uint32_t *mode) {
    *id = *tree, *mode = 0040000;
    while (*path) {
        const size_t n = strcspn(path, "/");
        ag_obj o;
        ag_tree t;
        int found = 0;
        if (!AG_IS_DIR(*mode)) return 0;
        ag_get_obj(g, id, AGIT_TREE, &o);
        ag_tree_init(&t, &o);
        while (!found && ag_tree_next(g, &t))
            if (t.len == n && !memcmp(t.name, path, n)) *id = t.id, *mode = t.mode, found = 1;
        ag_free(o.p);
        if (!found) return 0;
        path += n;
        if (*path == '/') path++;
    }
    return 1;
}

/* ------------------------------------------------------------------ commits and tags */

void ag_person_parse(const char *s, size_t n, ag_person *p) {
    const char *end = s + n, *lt = (const char *)memchr(s, '<', n), *gt = end, *q;
    uint64_t t = 0, z = 0;
    memset(p, 0, sizeof *p);
    p->name = p->mail = "";
    if (!lt) {
        p->name = s, p->name_n = n;
        return;
    }
    while (gt > lt && *gt != '>') gt--; /* the last one: a mail address may hold anything */
    if (gt == lt) gt = end;
    p->name = s, p->name_n = (size_t)(lt - s);
    while (p->name_n && p->name[p->name_n - 1] == ' ') p->name_n--;
    p->mail = lt + 1, p->mail_n = (size_t)(gt - lt - 1);
    if (gt == end) return;
    for (q = gt + 1; q < end && *q == ' ';) q++;
    n = 0;
    while (q + n < end && q[n] >= '0' && q[n] <= '9') n++;
    if (!ag_number(q, n, 10, (uint64_t)1 << 40, &t)) return;
    p->when.t = (int64_t)t;
    for (q += n; q < end && *q == ' ';) q++;
    if (end - q == 5 && (*q == '+' || *q == '-') && ag_number(q + 1, 4, 10, 9999, &z)) p->when.tz = *q == '-' ? -(int)z : (int)z;
}

/* "word value\n": the value, *p goes to the next line. NULL when the line begins with another word */
static const char *field(const char **p, const char *end, const char *word, size_t *n) {
    const size_t k = strlen(word);
    const char *s = *p, *e;
    if ((size_t)(end - s) <= k || memcmp(s, word, k) || s[k] != ' ') return 0;
    e = (const char *)memchr(s, '\n', (size_t)(end - s));
    if (!e) return 0;
    *n = (size_t)(e - s) - k - 1;
    *p = e + 1;
    return s + k + 1;
}

static int object_id(const char *v, size_t n, agit_oid *id) { return v && n == 40 && ag_oid_hex(v, id); }

void ag_commit_parse(agit *g, const ag_obj *o, ag_commit *c) {
    const char *p = (const char *)o->p, *end = p + o->n, *v;
    size_t n = 0, cap = 0;
    agit_oid id;
    memset(c, 0, sizeof *c);
    v = field(&p, end, "tree", &n);
    if (!object_id(v, n, &c->tree)) goto wrong;
    while ((v = field(&p, end, "parent", &n)) != 0) {
        if (!object_id(v, n, &id)) goto wrong;
        AG_ROOM(g, c->parents, c->n_parents, cap, agit_oid);
        c->parents[c->n_parents++] = id;
    }
    if (!(v = field(&p, end, "author", &n))) goto wrong;
    ag_person_parse(v, n, &c->author);
    if (!(v = field(&p, end, "committer", &n))) goto wrong;
    ag_person_parse(v, n, &c->committer);
    while (p < end && *p != '\n') { /* encoding, gpgsig, mergetag and what else there may be */
        const char *line = p;
        if ((v = field(&p, end, "encoding", &n)) != 0) {
            c->encoding = v, c->encoding_n = n;
            continue;
        }
        if (ag_starts(line, "gpgsig")) c->signed_ = 1;
        v = (const char *)memchr(p, '\n', (size_t)(end - p));
        if (!v) goto wrong;
        p = v + 1;
    }
    if (p < end) p++;
    c->msg = p, c->msg_n = (size_t)(end - p);
    return;
wrong:
    ag_fail(g, AGIT_ERR_CORRUPT, "a commit is damaged");
}

void ag_tag_parse(agit *g, const ag_obj *o, ag_tag *t) {
    const char *p = (const char *)o->p, *end = p + o->n, *v;
    size_t n = 0;
    memset(t, 0, sizeof *t);
    v = field(&p, end, "object", &n);
    if (!object_id(v, n, &t->id) || !(v = field(&p, end, "type", &n)) || !(t->type = ag_type_of(v, n)) ||
        !(t->name = field(&p, end, "tag", &t->name_n)))
        ag_fail(g, AGIT_ERR_CORRUPT, "a tag is damaged");
    if ((v = field(&p, end, "tagger", &n)) != 0) ag_person_parse(v, n, &t->tagger), t->has_tagger = 1;
    while (p < end && *p != '\n') {
        v = (const char *)memchr(p, '\n', (size_t)(end - p));
        p = v ? v + 1 : end;
    }
    if (p < end) p++;
    t->msg = p, t->msg_n = (size_t)(end - p);
}

int ag_peel(agit *g, const agit_oid *id, int type, agit_oid *out) {
    agit_oid at = *id;
    int steps;
    for (steps = 0; steps < 64; steps++) {
        uint64_t size;
        const int t = ag_header(g, &at, &size);
        ag_obj o;
        if (t == type) {
            *out = at;
            return 1;
        }
        if (t == AGIT_TAG) {
            ag_tag x;
            ag_get_obj(g, &at, t, &o);
            ag_tag_parse(g, &o, &x);
            at = x.id;
        } else if (t == AGIT_COMMIT && type == AGIT_TREE) {
            ag_commit x;
            ag_get_obj(g, &at, t, &o);
            ag_commit_parse(g, &o, &x);
            at = x.tree;
            ag_free(x.parents);
        } else if (!t) {
            ag_fail(g, AGIT_ERR_NOTFOUND, "the object %H is missing", &at);
        } else return 0;
        ag_free(o.p);
    }
    return 0;
}

/* ------------------------------------------------------------------ writing them */

static int crud(int c) { return c <= 32 || strchr(".,:;<>\"\\'", c) != 0; }

/* without what would break the line, and without dots and the like at both ends, as git does */
static char *clean(agit *g, const char *s, int mail) {
    size_t n = strlen(s), i, k = 0;
    char *t;
    while (n && crud((uint8_t)*s)) s++, n--;
    while (n && crud((uint8_t)s[n - 1])) n--;
    t = (char *)ag_alloc(g, n + 1);
    for (i = 0; i < n; i++)
        if (s[i] != '\n' && s[i] != '<' && s[i] != '>' && !(mail && s[i] == ' ')) t[k++] = s[i];
    t[k] = 0;
    return t;
}

static const char *first_of(agit *g, const char *env, const char *key1, const char *key2) {
    const char *v = ag_getenv(g, env);
    if (v && *v) return v;
    v = ag_get(g, key1);
    return v && *v ? v : ag_get(g, key2);
}

char *ag_ident(agit *g, int author, const char *who, int must) {
    const char *name, *mail, *date = ag_getenv(g, author ? "GIT_AUTHOR_DATE" : "GIT_COMMITTER_DATE");
    ag_time t;
    int az;
    if (who) {
        ag_person p;
        ag_person_parse(who, strlen(who), &p);
        if (!strchr(who, '<') || !p.mail_n || !p.name_n) ag_fail(g, AGIT_ERR_ARG, "'%s' is not of the form 'Name <mail>'", who);
        name = ag_strndup(g, p.name, p.name_n), mail = ag_strndup(g, p.mail, p.mail_n);
    } else {
        name = first_of(g, author ? "GIT_AUTHOR_NAME" : "GIT_COMMITTER_NAME", author ? "author.name" : "committer.name", "user.name");
        mail = first_of(g, author ? "GIT_AUTHOR_EMAIL" : "GIT_COMMITTER_EMAIL", author ? "author.email" : "committer.email", "user.email");
        if (!mail && (!must || !ag_get_bool(g, "user.useconfigonly", 0))) mail = ag_getenv(g, "EMAIL");
    }
    if (must && (!name || !mail || !*clean(g, name, 0)))
        ag_fail(g, AGIT_ERR, "who are you? Set it with: acuens-git config --global user.name \"Your Name\" and user.email you@example.com");
    if (!date || !*date) t.t = ag_now(0), t.tz = ag_tz(t.t);
    else if (!ag_date_parse(g, date, &t)) ag_fail(g, AGIT_ERR_ARG, "'%s' is no date", date);
    az = t.tz < 0 ? -t.tz : t.tz;
    return ag_str(g, "%s <%s> %l %c%04d", clean(g, name ? name : "unknown", 0), clean(g, mail ? mail : "", 1), t.t, t.tz < 0 ? '-' : '+', az);
}

const char *ag_subject(const char *msg, size_t n, size_t *len) {
    const char *end = msg + n, *s = msg, *e;
    while (s < end && ag_space((uint8_t)*s)) s++;
    while (s > msg && s[-1] != '\n') s--; /* spaces in front of the first line stay */
    for (e = s; e < end;) {
        const char *nl = (const char *)memchr(e, '\n', (size_t)(end - e)), *q = e, *le = nl ? nl : end;
        while (q < le && ag_space((uint8_t)*q)) q++;
        if (q == le) break;
        e = nl ? nl + 1 : end;
    }
    while (e > s && ag_space((uint8_t)e[-1])) e--;
    *len = (size_t)(e - s);
    return s;
}

void ag_put_subject(agit *g, ag_buf *b, const char *msg, size_t n) {
    size_t len, i;
    const char *s = ag_subject(msg, n, &len);
    for (i = 0; i < len; i++) {
        if (s[i] != '\n') {
            ag_putc(g, b, s[i]);
            continue;
        }
        while (b->n && ag_space((uint8_t)b->p[b->n - 1])) b->n--;
        ag_putc(g, b, ' ');
    }
}

char *ag_clean_message(agit *g, const char *s, int comments) {
    ag_buf b = {0};
    int blank = 0;
    while (*s) {
        const size_t n = strcspn(s, "\n");
        size_t k = n;
        while (k && ag_space((uint8_t)s[k - 1])) k--;
        if (!(comments && *s == '#')) {
            if (!k) blank = 1;
            else {
                if (blank && b.n) ag_putc(g, &b, '\n');
                blank = 0;
                ag_put(g, &b, s, k);
                ag_putc(g, &b, '\n');
            }
        }
        s += n + (s[n] == '\n');
    }
    return ag_cstr(g, &b);
}
