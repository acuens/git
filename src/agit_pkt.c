/*
 * agit_pkt.c - what Git servers say: packets ("pkt-line"), side bands, lists of refs, the answers to a
 * fetch (versions 2 and 1) and to a push. No connection here, so all of it can be tested and fuzzed.
 */
#include "agit_internal.h"

int ag_pkt(agit *g, const char *p, size_t n, const char **line, size_t *len, size_t *used) {
    size_t size = 0, i;
    if (n < 4) {
        for (i = 0; i < n; i++)
            if (ag_hexval((uint8_t)p[i]) < 0) goto wrong;
        return -1;
    }
    for (i = 0; i < 4; i++) {
        const int d = ag_hexval((uint8_t)p[i]);
        if (d < 0) goto wrong;
        size = size << 4 | (size_t)d;
    }
    *line = p + 4, *len = 0, *used = 4;
    if (size < 3) return (int)size;
    if (size == 3 || size > AGIT_MAX_PKT_LINE) goto wrong;
    if (size > n) return -1;
    *len = size - 4, *used = size;
    return AG_PKT_DATA;
wrong:
    ag_fail(g, AGIT_ERR_CORRUPT, "the server does not speak Git's protocol: a bad packet length");
}

void ag_pkt_put(agit *g, ag_buf *b, const char *fmt, ...) {
    const size_t at = b->n;
    size_t n;
    char head[4];
    int i;
    va_list ap;
    ag_put(g, b, "0000", 4);
    va_start(ap, fmt);
    ag_vfmt(g, b, fmt, ap);
    va_end(ap);
    n = b->n - at;
    if (n > AGIT_MAX_PKT_LINE) ag_fail(g, AGIT_ERR_LIMIT, "a packet of %L bytes is too long", (uint64_t)n);
    for (i = 3; i >= 0; i--, n >>= 4) head[i] = "0123456789abcdef"[n & 15];
    memcpy(b->p + at, head, 4);
}

static size_t chomp(const char *p, size_t n) { return n && p[n - 1] == '\n' ? n - 1 : n; }

static int is(const char *p, size_t n, const char *word) { return n == strlen(word) && !memcmp(p, word, n); }
static int begins(const char *p, size_t n, const char *word) { return n >= strlen(word) && !memcmp(p, word, strlen(word)); }

/* text of the other side for people: no escape sequences reach the terminal */
char *ag_safe(agit *g, const char *p, size_t n) {
    char *s = ag_strndup(g, p, AG_MIN(n, 1000));
    size_t i, k, left = strlen(s);
    uint32_t c;
    for (i = 0; left; i += k, left -= k) {
        k = ag_utf8(s + i, left, &c);
        if (!k) s[i] = '?', k = 1;
        else if (c < 32 || (c >= 127 && c < 160)) memset(s + i, ' ', k);
    }
    return s;
}

AG_NORETURN static void refused(agit *g, const char *p, size_t n) { ag_fail(g, AGIT_ERR_REMOTE, "the server says: %s", ag_safe(g, p, chomp(p, n))); }

/* ------------------------------------------------------------------ lists of refs */

char *ag_url_clean(agit *g, const char *url) {
    const char *s = strstr(url, "://"), *at, *e;
    if (!s) return ag_strdup(g, url);
    s += 3;
    e = s + strcspn(s, "/?#");
    for (at = e; at > s && at[-1] != '@'; at--) {}
    return at == s ? ag_strdup(g, url) : ag_str(g, "%S%s", url, (size_t)(s - url), at);
}

const char *ag_cap(const char *caps, const char *name) {
    const size_t n = strlen(name);
    const char *s = caps;
    while (s && (s = strstr(s, name)) != 0) {
        if (s > caps && s[-1] == ' ' && (s[n] == ' ' || s[n] == '=')) return s + n;
        s += n;
    }
    return 0;
}

void ag_ref_found(agit *g, ag_remote *r, const char *name, size_t n, const agit_oid *id, const char *sym, size_t sym_n) {
    ag_rref *x;
    char *s = ag_strndup(g, name, n);
    if (strlen(s) != n || !ag_ref_ok(s, 1)) ag_fail(g, AGIT_ERR_SECURITY, "the server has a ref with the forbidden name '%s'", ag_safe(g, name, n));
    if (r->n_refs >= AGIT_MAX_REFS) ag_fail(g, AGIT_ERR_LIMIT, "the server has more than %u refs", (unsigned)AGIT_MAX_REFS);
    AG_ROOM(g, r->refs, r->n_refs, r->cap_refs, ag_rref);
    x = &r->refs[r->n_refs++];
    memset(x, 0, sizeof *x);
    x->name = s, x->id = *id;
    if (sym_n) {
        x->sym = ag_strndup(g, sym, sym_n);
        if (strlen(x->sym) != sym_n || !ag_ref_ok(x->sym, 0)) ag_fail(g, AGIT_ERR_SECURITY, "the server has a ref with the forbidden name '%s'", ag_safe(g, sym, sym_n));
    }
}

const ag_rref *ag_rref_get(const ag_remote *r, const char *name) {
    size_t i;
    for (i = 0; i < r->n_refs; i++)
        if (!strcmp(r->refs[i].name, name)) return &r->refs[i];
    return 0;
}

int ag_advert(agit *g, ag_remote *r, const char *p, size_t n, const char *service, char **caps) {
    const char *line;
    size_t len, used, i;
    int kind, first = 1, version = 0;
    ag_buf words = {0};
    ag_putc(g, &words, ' ');
    kind = n < 4 ? -1 : ag_pkt(g, p, n, &line, &len, &used);
    if (kind == AG_PKT_DATA && begins(line, len, "# service=")) {
        if (strlen(service) != chomp(line, len) - 10 || memcmp(line + 10, service, strlen(service))) ag_fail(g, AGIT_ERR_CORRUPT, "the server answered for another service");
        p += used, n -= used;
        kind = ag_pkt(g, p, n, &line, &len, &used);
        if (kind != AG_PKT_FLUSH) ag_fail(g, AGIT_ERR_CORRUPT, "the server's list of refs is damaged");
        p += used, n -= used;
    }
    for (;;) {
        kind = n ? ag_pkt(g, p, n, &line, &len, &used) : -1;
        if (kind < 0) ag_fail(g, AGIT_ERR_CORRUPT, "the server's list of refs is not complete");
        if (kind != AG_PKT_DATA) break;
        p += used, n -= used;
        len = chomp(line, len);
        if (begins(line, len, "ERR ")) refused(g, line + 4, len - 4);
        if (first && begins(line, len, "version ")) {
            version = is(line, len, "version 2") ? 2 : 1;
            continue;
        }
        if (version == 2) {
            ag_put(g, &words, line, len), ag_putc(g, &words, ' ');
            continue;
        }
        if (begins(line, len, "shallow ")) continue;
        {
            const char *z = (const char *)memchr(line, 0, len), *name = line + 41;
            size_t name_n = (z ? (size_t)(z - line) : len);
            agit_oid id;
            if (name_n < 42 || !ag_oid_hex(line, &id) || line[40] != ' ') ag_fail(g, AGIT_ERR_CORRUPT, "the server's list of refs is damaged");
            name_n -= 41;
            if (first && z) ag_put(g, &words, z + 1, len - (size_t)(z + 1 - line)), ag_putc(g, &words, ' ');
            first = 0;
            if (is(name, name_n, "capabilities^{}")) continue;
            if (is(name, name_n, ".have")) { /* objects that a push need not send */
                continue;
            }
            if (name_n > 3 && !memcmp(name + name_n - 3, "^{}", 3)) {
                ag_rref *last = r->n_refs ? &r->refs[r->n_refs - 1] : 0;
                if (last && strlen(last->name) == name_n - 3 && !memcmp(last->name, name, name_n - 3)) last->peeled = id, last->has_peeled = 1;
                continue;
            }
            ag_ref_found(g, r, name, name_n, &id, 0, 0);
        }
    }
    for (i = 0; i < words.n; i++)
        if (!words.p[i] || words.p[i] == '\n') words.p[i] = ' ';
    *caps = ag_cstr(g, &words);
    if (version != 2) { /* symref=HEAD:refs/heads/main */
        const char *s = *caps;
        while ((s = strstr(s, " symref=")) != 0) {
            const char *colon, *e;
            s += 8;
            e = s + strcspn(s, " ");
            colon = (const char *)memchr(s, ':', (size_t)(e - s));
            for (i = 0; colon && i < r->n_refs; i++)
                if (is(s, (size_t)(colon - s), r->refs[i].name)) {
                    r->refs[i].sym = ag_strndup(g, colon + 1, (size_t)(e - colon) - 1);
                    if (!ag_ref_ok(r->refs[i].sym, 0)) ag_fail(g, AGIT_ERR_SECURITY, "the server has a ref with a forbidden name");
                }
            s = e;
        }
    }
    return version;
}

void ag_ls_refs(agit *g, ag_remote *r, const char *p, size_t n) {
    for (;;) {
        const char *line, *end, *s, *sym = 0;
        size_t len, used, sym_n = 0, name_n;
        agit_oid id, peeled;
        int has_peeled = 0;
        const int kind = n ? ag_pkt(g, p, n, &line, &len, &used) : -1;
        if (kind < 0) ag_fail(g, AGIT_ERR_CORRUPT, "the server's list of refs is not complete");
        if (kind != AG_PKT_DATA) return;
        p += used, n -= used;
        len = chomp(line, len), end = line + len;
        if (begins(line, len, "ERR ")) refused(g, line + 4, len - 4);
        memset(&id, 0, sizeof id);
        if (begins(line, len, "unborn ")) s = line + 7;
        else if (len > 41 && ag_oid_hex(line, &id) && line[40] == ' ') s = line + 41;
        else ag_fail(g, AGIT_ERR_CORRUPT, "the server's list of refs is damaged");
        for (name_n = 0; s + name_n < end && s[name_n] != ' ';) name_n++;
        for (line = s + name_n; line < end;) {
            const char *w = line + 1;
            size_t k = 0;
            while (w + k < end && w[k] != ' ') k++;
            if (begins(w, k, "symref-target:")) sym = w + 14, sym_n = k - 14;
            else if (begins(w, k, "peeled:") && k == 47 && ag_oid_hex(w + 7, &peeled)) has_peeled = 1;
            line = w + k;
        }
        ag_ref_found(g, r, s, name_n, &id, sym, sym_n);
        if (has_peeled) r->refs[r->n_refs - 1].peeled = peeled, r->refs[r->n_refs - 1].has_peeled = 1;
    }
}

/* ------------------------------------------------------------------ the answer to a fetch */

void ag_progress(agit *g, ag_buf *line, const char *p, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) {
        if (p[i] != '\n' && p[i] != '\r') {
            if (line->n < 1000) ag_putc(g, line, p[i]);
            continue;
        }
        /* "Counting objects:  5%" again and again is for terminals */
        if (line->n && (p[i] == '\n')) ag_note(g, "remote: %s", ag_safe(g, line->p, line->n));
        line->n = 0;
    }
}

static void pack_data(agit *g, ag_fetch_in *in, const char *p, size_t n) {
    if (!in->began) ag_ipack_begin(g, &in->ip), in->began = 1;
    ag_ipack_data(g, &in->ip, p, n);
}

static void add_id(agit *g, agit_oid **a, size_t *n, size_t *cap, const char *hex, size_t len) {
    agit_oid id;
    if (len < 40 || !ag_oid_hex(hex, &id)) ag_fail(g, AGIT_ERR_CORRUPT, "the server's answer is damaged");
    AG_ROOM(g, *a, *n, *cap, agit_oid);
    (*a)[(*n)++] = id;
}

static void banded(agit *g, ag_fetch_in *in, const char *line, size_t len) {
    if (!len) return;
    if (*line == 1) pack_data(g, in, line + 1, len - 1);
    else if (*line == 2) ag_progress(g, &in->line, line + 1, len - 1);
    else if (*line == 3) refused(g, line + 1, len - 1);
    else ag_fail(g, AGIT_ERR_CORRUPT, "the server sent data on the unknown band %d", (int)(uint8_t)*line);
}

/* one packet; 1 when the rest of the stream is the pack without packets */
static void answer(agit *g, ag_fetch_in *in, int kind, const char *line, size_t len) {
    if (in->state == 3) ag_fail(g, AGIT_ERR_CORRUPT, "the server sent more than it should");
    if (kind != AG_PKT_DATA) {
        if (kind == AG_PKT_FLUSH && in->want_shallow && !in->v2 && !in->state && !*in->section) memcpy(in->section, "acks", 5); /* the end of the list of shallow commits */
        else if (kind == AG_PKT_FLUSH) in->state = 3;
        else if (kind == AG_PKT_DELIM && in->v2) in->section[0] = 0;
        else ag_fail(g, AGIT_ERR_CORRUPT, "the server's answer is damaged");
        return;
    }
    if (in->state == 1) {
        banded(g, in, line, len);
        return;
    }
    if (!in->v2 && len && *line >= 1 && *line <= 3) {
        in->state = 1;
        banded(g, in, line, len);
        return;
    }
    len = chomp(line, len);
    if (begins(line, len, "ERR ")) refused(g, line + 4, len - 4);
    if (in->v2 && !in->section[0]) {
        if (!len || len >= sizeof in->section) ag_fail(g, AGIT_ERR_CORRUPT, "the server's answer is damaged");
        memcpy(in->section, line, len), in->section[len] = 0;
        if (!strcmp(in->section, "packfile")) in->state = 1;
        else if (strcmp(in->section, "acknowledgments") && strcmp(in->section, "shallow-info") && strcmp(in->section, "wanted-refs"))
            ag_fail(g, AGIT_ERR_CORRUPT, "the server's answer has an unknown section '%s'", ag_safe(g, line, len));
        return;
    }
    if (begins(line, len, "shallow ")) add_id(g, &in->shallow, &in->n_shallow, &in->cap_shallow, line + 8, len - 8);
    else if (begins(line, len, "unshallow ")) add_id(g, &in->unshallow, &in->n_unshallow, &in->cap_unshallow, line + 10, len - 10);
    else if (is(line, len, "ready")) in->ready = 1;
    else if (begins(line, len, "ACK ")) {
        add_id(g, &in->common, &in->n_common, &in->cap_common, line + 4, len - 4);
        in->acks++;
    } else if (!is(line, len, "NAK") && strcmp(in->section, "wanted-refs"))
        ag_fail(g, AGIT_ERR_CORRUPT, "the server's answer is damaged");
}

void ag_fetch_data(agit *g, ag_fetch_in *in, const char *p, size_t n) {
    while (n) {
        const char *line;
        size_t len, used;
        int kind;
        if (in->state == 2) {
            pack_data(g, in, p, n);
            return;
        }
        if (in->in.n) { /* the rest of a packet */
            const size_t old = in->in.n;
            char *b;
            ag_put(g, &in->in, p, AG_MIN(n, (size_t)AGIT_MAX_PKT_LINE));
            b = in->in.p;
            if (!in->v2 && !in->state && in->in.n >= 4 && !memcmp(b, "PACK", 4)) {
                in->state = 2, in->in.n = 0;
                pack_data(g, in, b, old);
                continue;
            }
            kind = !in->v2 && !in->state && in->in.n < 4 && !memcmp(b, "PACK", in->in.n) ? -1 : ag_pkt(g, b, in->in.n, &line, &len, &used);
            if (kind < 0) {
                n -= in->in.n - old, p += in->in.n - old;
                continue;
            }
            in->in.n = 0;
            answer(g, in, kind, line, len);
            p += used - old, n -= used - old;
            continue;
        }
        if (!in->v2 && !in->state && n >= 4 && !memcmp(p, "PACK", 4)) { /* an old server without side bands */
            in->state = 2;
            continue;
        }
        if (n < 4 && !in->v2 && !in->state && !memcmp(p, "PACK", n)) kind = -1;
        else kind = ag_pkt(g, p, n, &line, &len, &used);
        if (kind < 0) {
            ag_put(g, &in->in, p, n);
            return;
        }
        answer(g, in, kind, line, len);
        p += used, n -= used;
    }
}

/* ------------------------------------------------------------------ the answer to a push */

void ag_push_report(agit *g, const char *p, size_t n, int sideband, ag_pushed *q, size_t nq) {
    ag_buf inner = {0}, line = {0};
    const char *l;
    size_t len, used, i;
    int kind = 0, unpacked = 0;
    uint8_t *told = (uint8_t *)ag_zalloc(g, nq + 1);
    if (sideband) {
        while (n && (kind = ag_pkt(g, p, n, &l, &len, &used)) > AG_PKT_FLUSH) {
            p += used, n -= used;
            if (kind != AG_PKT_DATA || !len) continue;
            if (*l == 1) ag_put(g, &inner, l + 1, len - 1);
            else if (*l == 2) ag_progress(g, &line, l + 1, len - 1);
            else if (*l == 3) refused(g, l + 1, len - 1);
            else goto wrong;
        }
        if (kind < 0) goto wrong;
        p = ag_cstr(g, &inner), n = inner.n;
    }
    while (n && (kind = ag_pkt(g, p, n, &l, &len, &used)) == AG_PKT_DATA) {
        p += used, n -= used;
        len = chomp(l, len);
        if (begins(l, len, "unpack ")) {
            if (!is(l, len, "unpack ok")) ag_fail(g, AGIT_ERR_REMOTE, "the server could not take the objects: %s", ag_safe(g, l + 7, len - 7));
            unpacked = 1;
        } else if (begins(l, len, "ok ") || begins(l, len, "ng ")) {
            const char *name = l + 3, *sp;
            size_t k = len - 3;
            sp = *l == 'n' ? (const char *)memchr(name, ' ', k) : 0;
            if (sp) k = (size_t)(sp - name);
            for (i = 0; i < nq && !(!told[i] && !q[i].error && !q[i].skip && is(name, k, q[i].ref)); i++) {}
            if (i == nq) ag_fail(g, AGIT_ERR_CORRUPT, "the server's answer names a ref that was not pushed: '%s'", ag_safe(g, name, k));
            told[i] = 1;
            if (*l == 'n') q[i].error = sp ? ag_safe(g, sp + 1, len - 3 - k - 1) : ag_strdup(g, "refused");
        } else if (begins(l, len, "ERR ")) refused(g, l + 4, len - 4);
        else if (!begins(l, len, "option ")) goto wrong;
    }
    if (kind < 0) goto wrong; /* it ends inside a packet */
    if (!unpacked) ag_fail(g, AGIT_ERR_REMOTE, "the server did not say whether it took the push");
    for (i = 0; i < nq; i++)
        if (!told[i] && !q[i].error && !q[i].skip) q[i].error = ag_strdup(g, "the server said nothing about it");
    return;
wrong:
    ag_fail(g, AGIT_ERR_CORRUPT, "the server's answer to the push is damaged");
}
