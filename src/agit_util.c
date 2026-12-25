/*
 * agit_util.c - the plumbing: memory that knows how to give itself back, failures, text and its
 * formats, output, JSON, a table of object names, dates. No system call: those are in agit_os.c.
 */
#include "agit_internal.h"

/* ------------------------------------------------------------------ memory */

#define BLK(p) ((ag_blk *)(void *)(p) - 1)

static void link_after(ag_blk *at, ag_blk *b) {
    b->prev = at, b->next = at->next;
    at->next->prev = b, at->next = b;
}

static void unlink_blk(ag_blk *b) {
    b->prev->next = b->next, b->next->prev = b->prev;
    b->prev = b->next = b;
}

static void drop_blk(ag_rt *rt, ag_blk *b) {
    void (*drop)(ag_rt *, void *) = b->drop;
    b->drop = 0;
    if (drop) drop(rt, b + 1);
    unlink_blk(b);
    ag_sys_free(b);
}

void ag_nomem(ag_rt *rt) {
    static const char text[] = "out of memory";
    rt->code = AGIT_ERR_NOMEM;
    memcpy(rt->msg, text, sizeof text);
    longjmp(rt->top->jb, 1);
}

static void *new_blk(ag_rt *rt, size_t n, int zero) {
    ag_blk *b;
    if (n > SIZE_MAX / 2 - sizeof *b) ag_nomem(rt);
    b = (ag_blk *)(zero ? ag_sys_calloc(1, sizeof *b + n + !n) : ag_sys_malloc(sizeof *b + n + !n));
    if (!b) ag_nomem(rt);
    b->size = n, b->drop = 0;
    link_after(&rt->temp, b);
    return b + 1;
}

void *ag_alloc(agit *g, size_t n) { return new_blk(g->rt, n, 0); }
void *ag_zalloc(agit *g, size_t n) { return new_blk(g->rt, n, 1); }

void *ag_zalloc_drop(agit *g, size_t n, void (*drop)(ag_rt *rt, void *p)) {
    void *p = new_blk(g->rt, n, 1);
    BLK(p)->drop = drop;
    return p;
}

void *ag_realloc(agit *g, void *p, size_t n) {
    ag_blk *b, *prev, *next;
    if (!p) return ag_alloc(g, n);
    if (n > SIZE_MAX / 2 - sizeof *b) ag_nomem(g->rt);
    b = BLK(p), prev = b->prev, next = b->next;
    b = (ag_blk *)ag_sys_realloc(b, sizeof *b + n + !n);
    if (!b) ag_nomem(g->rt);
    b->size = n;
    prev->next = b, next->prev = b;
    return b + 1;
}

void ag_free(void *p) {
    if (!p) return;
    unlink_blk(BLK(p));
    ag_sys_free(BLK(p));
}

void ag_keep(agit *g, void *p) {
    if (!p) return;
    unlink_blk(BLK(p));
    link_after(&g->rt->keep, BLK(p));
}

void *ag_detach(void *p) {
    if (p) unlink_blk(BLK(p));
    return p;
}

void agit_release(void *p) { ag_free(p); }

void ag_instead(void *p, void *old) { /* it lives as long as the old one would have */
    unlink_blk(BLK(p));
    link_after(BLK(old), BLK(p));
    ag_free(old);
}

size_t ag_mul(agit *g, size_t a, size_t b) {
    if (b && a > SIZE_MAX / 2 / b) ag_nomem(g->rt);
    return a * b;
}

char *ag_strndup(agit *g, const char *s, size_t n) {
    char *p = (char *)ag_alloc(g, n + 1);
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return p;
}

void *ag_more(agit *g, void *p, size_t *cap, size_t size) {
    const size_t c = *cap + *cap / 2 + 16;
    p = ag_realloc(g, p, ag_mul(g, c, size));
    *cap = c;
    return p;
}

char *ag_strdup(agit *g, const char *s) { return ag_strndup(g, s, strlen(s)); }

/* ------------------------------------------------------------------ failures */

static void ring(ag_blk *b) { b->prev = b->next = b; }

int ag_try(agit *g, void (*fn)(agit *g, void *arg), void *arg, int scope) {
    ag_rt *rt = g->rt;
    ag_frame f;
    memset(&f, 0, sizeof f);
    f.scope = scope;
    link_after(&rt->temp, &f.mark);
    f.up = rt->top, rt->top = &f;
    if (!AG_CATCH(f.jb)) {
        fn(g, arg);
    } else {
        f.code = rt->code;
        f.scope = 1;
    }
    if (f.scope)
        while (rt->temp.next != &f.mark) drop_blk(rt, rt->temp.next);
    unlink_blk(&f.mark);
    rt->top = f.up;
    return f.code;
}

void ag_fail(agit *g, int code, const char *fmt, ...) {
    ag_rt *rt = g->rt;
    ag_buf b = {0};
    size_t n;
    va_list ap;
    va_start(ap, fmt);
    ag_vfmt(g, &b, fmt, ap);
    va_end(ap);
    n = AG_MIN(b.n, sizeof rt->msg - 1);
    if (n) memcpy(rt->msg, b.p, n);
    rt->msg[n] = 0;
    rt->code = code;
    longjmp(rt->top->jb, 1);
}

void ag_damaged(agit *g, const char *path) { ag_fail(g, AGIT_ERR_CORRUPT, "'%s' is damaged", path); }
void ag_lost(agit *g, const agit_oid *id) { ag_fail(g, AGIT_ERR_NOTFOUND, "the object %H is missing", id); }
void ag_unknown(agit *g, const char *rev) { ag_fail(g, AGIT_ERR_NOTFOUND, "'%s' is no revision that is known here", rev); }

void ag_rethrow(agit *g, int code) {
    g->rt->code = code;
    longjmp(g->rt->top->jb, 1);
}

void ag_tick(agit *g) {
    if (g->rt->cancel) ag_fail(g, AGIT_ERR_CANCELLED, "interrupted");
}

static const char NAMES[] = "failed\0bad argument\0out of memory\0damaged data\0over a limit\0refused for safety\0input or output failed\0"
                            "not found\0exists already\0conflict\0not supported\0network failure\0authentication failed\0"
                            "refused by the remote\0interrupted\0";

const char *agit_strerror(int code) {
    const char *s = NAMES;
    if (code == 0) return "ok";
    if (code > 0 || code < AGIT_ERR_CANCELLED) return "unknown error";
    while (++code) s += strlen(s) + 1;
    return s;
}

const char *agit_version(void) { return AGIT_VERSION; }

/* ------------------------------------------------------------------ the library's object */

int agit_new(agit **out) {
    agit *g;
    ag_rt *rt;
    if (!out) return AGIT_ERR_ARG;
    *out = 0;
    g = (agit *)ag_sys_calloc(1, sizeof *g);
    rt = (ag_rt *)ag_sys_calloc(1, sizeof *rt);
    if (!g || !rt) {
        ag_sys_free(g), ag_sys_free(rt);
        return AGIT_ERR_NOMEM;
    }
    ring(&rt->temp), ring(&rt->keep);
    g->rt = rt, g->own_rt = 1;
    *out = g;
    return AGIT_OK;
}

void agit_free(agit *g) {
    ag_rt *rt;
    if (!g) return;
    rt = g->rt;
    while (rt->temp.next != &rt->temp) drop_blk(rt, rt->temp.next);
    while (rt->keep.next != &rt->keep) drop_blk(rt, rt->keep.next);
    ag_sys_free(rt);
    ag_sys_free(g);
}

const char *agit_error(const agit *g) { return g ? g->rt->msg : ""; }
const char *agit_git_dir(const agit *g) { return g && g->dir ? g->dir : ""; }
const char *agit_work_tree(const agit *g) { return g && g->work ? g->work : ""; }
void agit_cancel(agit *g) {
    if (g) g->rt->cancel = 1;
}
void agit_abandon(agit *g) {
    if (g) ag_os_abandon(g->rt);
}
void agit_set_output(agit *g, agit_write_fn fn, void *ctx) {
    if (g) g->rt->write = fn, g->rt->write_ctx = ctx;
}
void agit_set_input(agit *g, agit_read_fn fn, void *ctx) {
    if (g) g->rt->read = fn, g->rt->read_ctx = ctx;
}

/* ------------------------------------------------------------------ characters */

int ag_lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
int ag_space(int c) { return c == ' ' || (c >= 9 && c <= 13); }
int ag_starts(const char *s, const char *with) { return !strncmp(s, with, strlen(with)); }

int ag_ends(const char *s, const char *with) {
    const size_t n = strlen(s), k = strlen(with);
    return n >= k && !memcmp(s + n - k, with, k);
}

int ag_icmpn(const char *a, const char *b, size_t n) {
    for (; n; n--, a++, b++) {
        const int x = ag_lower((unsigned char)*a), y = ag_lower((unsigned char)*b);
        if (x != y) return x - y;
        if (!x) break;
    }
    return 0;
}
int ag_icmp(const char *a, const char *b) { return ag_icmpn(a, b, SIZE_MAX); }

int ag_hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 32;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

int ag_number(const char *s, size_t n, unsigned base, uint64_t max, uint64_t *v) {
    uint64_t r = 0;
    size_t i;
    if (!n) return 0;
    for (i = 0; i < n; i++) {
        const int d = ag_hexval((unsigned char)s[i]);
        if (d < 0 || (unsigned)d >= base || r > (max - (uint64_t)d) / base) return 0;
        r = r * base + (uint64_t)d;
    }
    *v = r;
    return 1;
}

size_t ag_utf8(const char *str, size_t n, uint32_t *cp) {
    const uint8_t *s = (const uint8_t *)str;
    uint32_t c;
    size_t k, i;
    if (!n) return 0;
    if (s[0] < 0x80) {
        *cp = s[0];
        return 1;
    }
    k = s[0] >= 0xF0 ? 4 : s[0] >= 0xE0 ? 3 : 2;
    if (s[0] < 0xC2 || s[0] > 0xF4 || n < k) return 0;
    c = s[0] & (0x7Fu >> k);
    for (i = 1; i < k; i++) {
        if ((s[i] & 0xC0) != 0x80) return 0;
        c = c << 6 | (s[i] & 0x3Fu);
    }
    if ((k == 3 && (c < 0x800 || (c >= 0xD800 && c < 0xE000))) || (k == 4 && (c < 0x10000 || c > 0x10FFFF))) return 0;
    *cp = c;
    return k;
}

static int wide(uint32_t c) {
    static const uint32_t r[][2] = {{0x1100, 0x115F}, {0x2E80, 0x303E}, {0x3041, 0xA4CF}, {0xA960, 0xA97F}, {0xAC00, 0xD7A3}, {0xF900, 0xFAFF},
                                    {0xFE30, 0xFE6F}, {0xFF00, 0xFF60}, {0xFFE0, 0xFFE6}, {0x1F300, 0x1F64F}, {0x1F680, 0x1F6FF}, {0x1F900, 0x1F9FF}, {0x20000, 0x3FFFD}};
    size_t i;
    for (i = 0; i < AG_COUNT(r); i++)
        if (c >= r[i][0] && c <= r[i][1]) return 2;
    return (c >= 0x300 && c <= 0x36F) || (c >= 0x200B && c <= 0x200F) || (c >= 0xFE00 && c <= 0xFE0F) ? 0 : 1;
}

size_t ag_columns(const char *s, size_t n) {
    size_t i = 0, w = 0;
    while (i < n) {
        uint32_t c = 0;
        const size_t k = ag_utf8(s + i, n - i, &c);
        w += k ? (size_t)wide(c) : 1;
        i += k ? k : 1;
    }
    return w;
}

/* ------------------------------------------------------------------ text */

void ag_room(agit *g, ag_buf *b, size_t more) {
    if (more >= SIZE_MAX / 4 || b->n >= SIZE_MAX / 4) ag_nomem(g->rt);
    if (b->cap - b->n <= more || !b->p) { /* one more for a NUL */
        const size_t cap = AG_MAX(b->n + more + 1, b->cap + b->cap / 2 + 48);
        b->p = (char *)ag_realloc(g, b->p, cap);
        b->cap = cap;
    }
}

void ag_put(agit *g, ag_buf *b, const void *p, size_t n) {
    ag_room(g, b, n);
    if (n) memcpy(b->p + b->n, p, n);
    b->n += n;
}
void ag_puts(agit *g, ag_buf *b, const char *s) { ag_put(g, b, s, strlen(s)); }
void ag_putc(agit *g, ag_buf *b, int c) {
    const char x = (char)c;
    ag_put(g, b, &x, 1);
}
char *ag_cstr(agit *g, ag_buf *b) {
    ag_room(g, b, 0);
    b->p[b->n] = 0;
    return b->p;
}

static void put_json(agit *g, ag_buf *b, const char *s, size_t n) {
    size_t i = 0, from = 0;
    ag_putc(g, b, '"');
    while (i < n) {
        uint32_t c = 0;
        const size_t k = ag_utf8(s + i, n - i, &c);
        if (k && c >= 32 && c != '"' && c != '\\' && c != 127) {
            i += k;
            continue;
        }
        ag_put(g, b, s + from, i - from);
        if (!k) ag_puts(g, b, "\\ufffd");
        else if (c == 127 || (c < 32 && c != '\n' && c != '\t')) ag_fmt(g, b, "\\u%04x", c);
        else ag_fmt(g, b, "\\%c", c == '\n' ? 'n' : c == '\t' ? 't' : (int)c);
        i += k ? k : 1;
        from = i;
    }
    ag_put(g, b, s + from, n - from);
    ag_putc(g, b, '"');
}

void ag_vfmt(agit *g, ag_buf *b, const char *f, va_list ap) {
    while (*f) {
        const char *e = f;
        char tmp[48];
        const char *s = tmp;
        size_t n = 0, w = 0;
        int zero, left;
        uint64_t v = 0;
        unsigned base = 10;
        while (*e && *e != '%') e++;
        ag_put(g, b, f, (size_t)(e - f));
        if (!*e) return;
        f = e + 1;
        if ((left = *f == '-') != 0) f++;
        zero = *f == '0';
        while (*f >= '0' && *f <= '9') w = w * 10 + (size_t)(*f++ - '0');
        switch (*f++) {
        case 's':
            s = va_arg(ap, const char *);
            if (!s) s = "(none)";
            n = strlen(s);
            break;
        case 'S':
            s = va_arg(ap, const char *);
            n = va_arg(ap, size_t);
            break;
        case 'j':
            s = va_arg(ap, const char *);
            if (s) put_json(g, b, s, strlen(s)), s = "";
            else s = "null";
            n = strlen(s);
            break;
        case 'J':
            s = va_arg(ap, const char *);
            put_json(g, b, s, va_arg(ap, size_t));
            break;
        case 'i': {
            const agit_oid *id = va_arg(ap, const agit_oid *);
            if (id && !ag_oid_zero(id)) tmp[0] = '"', agit_oid_text(id, tmp + 1), tmp[41] = '"', n = 42;
            else s = "null", n = 4;
            break;
        }
        case 'b':
            s = va_arg(ap, int) ? "true" : "false";
            n = strlen(s);
            break;
        case 'c': tmp[0] = (char)va_arg(ap, int), n = 1; break;
        case 'H': agit_oid_text(va_arg(ap, const agit_oid *), tmp), n = 40; break;
        case 'a': {
            const agit_oid *id = va_arg(ap, const agit_oid *);
            agit_oid_text(id, tmp);
            n = ag_abbrev_len(g, id, 0);
            break;
        }
        case 'd': {
            const int x = va_arg(ap, int);
            v = x < 0 ? (uint64_t)0 - (uint64_t)(int64_t)x : (uint64_t)x;
            if (x < 0) tmp[n++] = '-';
            goto number;
        }
        case 'l': {
            const int64_t x = va_arg(ap, int64_t);
            v = x < 0 ? (uint64_t)0 - (uint64_t)x : (uint64_t)x;
            if (x < 0) tmp[n++] = '-';
            goto number;
        }
        case 'L': v = va_arg(ap, uint64_t); goto number;
        case 'x': base = 16, v = va_arg(ap, unsigned); goto number;
        case 'o': base = 8, v = va_arg(ap, unsigned); goto number;
        case 'u': v = va_arg(ap, unsigned);
        number: {
            char d[24];
            size_t k = 0;
            do d[k++] = "0123456789abcdef"[v % base];
            while (v /= base);
            if (zero)
                while (n + k < w && w < sizeof tmp) tmp[n++] = '0';
            while (k) tmp[n++] = d[--k];
            break;
        }
        default: tmp[0] = '%', n = 1; break;
        }
        if (!left)
            for (; w > n; w--) ag_putc(g, b, ' ');
        ag_put(g, b, s, n);
        for (; w > n; w--) ag_putc(g, b, ' ');
    }
}

void ag_fmt(agit *g, ag_buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    ag_vfmt(g, b, fmt, ap);
    va_end(ap);
}

char *ag_str(agit *g, const char *fmt, ...) {
    ag_buf b = {0};
    va_list ap;
    va_start(ap, fmt);
    ag_vfmt(g, &b, fmt, ap);
    va_end(ap);
    return ag_cstr(g, &b);
}

/* ------------------------------------------------------------------ input and output */

static void send(agit *g, int fd, const void *p, size_t n) {
    ag_rt *rt = g->rt;
    if (n && rt->write && rt->write(rt->write_ctx, fd, p, n)) ag_fail(g, AGIT_ERR_IO, "writing to the output failed");
}

void ag_flush(agit *g) {
    const size_t n = g->rt->out.n;
    if (g->rt->json) return; /* one answer, whole or not at all: agit_run() */
    g->rt->out.n = 0;
    send(g, 1, g->rt->out.p, n);
}

/* the buffer outlives failures: it is made whole once and never grows */
void ag_outn(agit *g, const void *p, size_t n) {
    ag_buf *b = &g->rt->out;
    if (!b->p) {
        b->p = (char *)ag_alloc(g, 32768);
        b->cap = 32768;
        ag_keep(g, b->p);
    }
    if (n > b->cap - b->n && g->rt->json) {
        ag_room(g, b, n + b->cap);
        ag_keep(g, b->p);
    }
    if (n > b->cap - b->n) ag_flush(g);
    if (n > b->cap) {
        send(g, 1, p, n);
    } else if (n) {
        memcpy(b->p + b->n, p, n);
        b->n += n;
    }
}

void ag_out(agit *g, const char *fmt, ...) {
    ag_buf b = {0};
    va_list ap;
    va_start(ap, fmt);
    ag_vfmt(g, &b, fmt, ap);
    va_end(ap);
    ag_outn(g, b.p, b.n);
    ag_free(b.p);
}

void ag_note(agit *g, const char *fmt, ...) {
    ag_buf b = {0};
    va_list ap;
    if (g->rt->quiet || g->rt->json) return;
    va_start(ap, fmt);
    ag_vfmt(g, &b, fmt, ap);
    va_end(ap);
    ag_putc(g, &b, '\n');
    ag_flush(g);
    send(g, 2, b.p, b.n);
    ag_free(b.p);
}

size_t ag_input(agit *g, void *buf, size_t cap) {
    size_t n = 0;
    if (g->rt->read && g->rt->read(g->rt->read_ctx, buf, cap, &n)) ag_fail(g, AGIT_ERR_IO, "reading the input failed");
    return n;
}

void ag_read_all(agit *g, ag_buf *b, size_t max) {
    size_t k;
    do {
        ag_room(g, b, 65536);
        k = ag_input(g, b->p + b->n, 65536);
        b->n += k;
        if (b->n > max) ag_fail(g, AGIT_ERR_LIMIT, "the input is larger than %L bytes", (uint64_t)max);
    } while (k);
    ag_cstr(g, b);
}

/* ------------------------------------------------------------------ JSON, quoted paths */

void ag_json_key(agit *g, int *comma, const char *key) {
    ag_out(g, *comma ? ",\"%s\":" : "\"%s\":", key);
    *comma = 1;
}

static void json_begin(agit *g, const char *command, const char *fmt, va_list ap) {
    ag_buf b = {0};
    ag_fmt(g, &b, "{\"schema\":\"" AGIT_SCHEMA "\",\"command\":\"%s\",\"ok\":true", command);
    ag_vfmt(g, &b, fmt, ap);
    ag_outn(g, b.p, b.n);
    ag_free(b.p);
}
void ag_json_begin(agit *g, const char *command, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    json_begin(g, command, fmt, ap);
    va_end(ap);
}
void ag_json_all(agit *g, const char *command, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    json_begin(g, command, fmt, ap);
    va_end(ap);
    ag_json_end(g, "");
}
void ag_json_end(agit *g, const char *more) { ag_out(g, "%s}\n", more); }

void ag_quote(agit *g, ag_buf *b, const char *path, int always) {
    const char *s;
    int need = 0;
    for (s = path; *s; s++) {
        const uint8_t c = (uint8_t)*s;
        need |= c < 32 || c == '"' || c == '\\' || c == 127 || (c > 127 && g->quotepath) || (always && c == ' ');
    }
    if (!need) {
        ag_puts(g, b, path);
        return;
    }
    ag_putc(g, b, '"');
    for (s = path; *s; s++) {
        const uint8_t c = (uint8_t)*s;
        if (c >= 7 && c <= 13) ag_fmt(g, b, "\\%c", "abtnvfr"[c - 7]);
        else if (c == '"' || c == '\\') ag_fmt(g, b, "\\%c", c);
        else if (c < 32 || c == 127 || (c > 127 && g->quotepath)) ag_fmt(g, b, "\\%03o", (unsigned)c);
        else ag_putc(g, b, c);
    }
    ag_putc(g, b, '"');
}

char *ag_quoted(agit *g, const char *path) {
    ag_buf b = {0};
    ag_quote(g, &b, path, 0);
    return ag_cstr(g, &b);
}

/* ------------------------------------------------------------------ object names */

int ag_oid_zero(const agit_oid *a) {
    size_t i;
    uint8_t x = 0;
    for (i = 0; i < 20; i++) x |= a->b[i];
    return !x;
}

int ag_oid_hex(const char *hex, agit_oid *out) {
    int i;
    for (i = 0; i < 20; i++) {
        const int a = ag_hexval((unsigned char)hex[2 * i]), b = a < 0 ? -1 : ag_hexval((unsigned char)hex[2 * i + 1]);
        if (b < 0) return 0;
        out->b[i] = (uint8_t)(a << 4 | b);
    }
    return 1;
}

int agit_oid_parse(const char *hex, agit_oid *out) {
    if (!hex || !out || !ag_oid_hex(hex, out) || hex[40]) return AGIT_ERR_ARG;
    return AGIT_OK;
}

void agit_oid_text(const agit_oid *id, char out[41]) {
    int i;
    for (i = 0; i < 40; i++) out[i] = "0123456789abcdef"[id->b[i / 2] >> (i & 1 ? 0 : 4) & 15];
    out[40] = 0;
}

static size_t slot(const agit_oid *id) {
    uint32_t h;
    memcpy(&h, id->b, 4);
    return h;
}

uint32_t *ag_map_at(agit *g, ag_map *m, const agit_oid *id, int add) {
    size_t i;
    if (add && m->n >= m->cap / 4 * 3) {
        ag_map o = *m;
        const size_t cap = o.cap ? o.cap * 2 : 64;
        agit_oid *k = AG_ARR(g, agit_oid, cap);
        m->v = (uint32_t *)ag_zalloc(g, ag_mul(g, cap, sizeof *m->v));
        m->k = k, m->cap = cap;
        for (i = 0; i < o.cap; i++)
            if (o.v[i]) {
                size_t j = slot(&o.k[i]) & (cap - 1);
                while (m->v[j]) j = (j + 1) & (cap - 1);
                m->k[j] = o.k[i], m->v[j] = o.v[i];
            }
        if (o.cap) ag_instead(m->k, o.k), ag_instead(m->v, o.v);
    }
    if (!m->cap) return 0;
    for (i = slot(id) & (m->cap - 1); m->v[i]; i = (i + 1) & (m->cap - 1))
        if (ag_oid_eq(&m->k[i], id)) return &m->v[i];
    if (!add) return 0;
    m->k[i] = *id;
    m->n++;
    return &m->v[i];
}

void ag_map_free(ag_map *m) {
    ag_free(m->k), ag_free(m->v);
    memset(m, 0, sizeof *m);
}

/* ------------------------------------------------------------------ dates */

void ag_civil(int64_t t, int64_t c[7]) {
    int64_t days = t / 86400, s = t % 86400, era, doe, yoe, doy, mp;
    if (s < 0) s += 86400, days--;
    c[3] = s / 3600, c[4] = s / 60 % 60, c[5] = s % 60;
    c[6] = ((days + 4) % 7 + 7) % 7;
    days += 719468;
    era = (days >= 0 ? days : days - 146096) / 146097;
    doe = days - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    c[2] = doy - (153 * mp + 2) / 5 + 1;
    c[1] = mp < 10 ? mp + 3 : mp - 9;
    c[0] = yoe + era * 400 + (c[1] <= 2);
}

int64_t ag_seconds(const int64_t c[6]) {
    const int64_t y = c[0] - (c[1] <= 2), era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
    const int64_t doy = (153 * (c[1] + (c[1] > 2 ? -3 : 9)) + 2) / 5 + c[2] - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (era * 146097 + doe - 719468) * 86400 + c[3] * 3600 + c[4] * 60 + c[5];
}

static const char MONTHS[] = "JanFebMarAprMayJunJulAugSepOctNovDec", DAYS[] = "SunMonTueWedThuFriSat";

static int64_t tz_seconds(int tz) {
    const int a = tz < 0 ? -tz : tz, s = (a / 100 * 60 + a % 100) * 60;
    return tz < 0 ? -s : s;
}

/* "+0800", "+08:00", "+08", "Z", "UTC", "GMT" */
static int zone(const char *s, size_t n, int *tz) {
    uint64_t h, m = 0;
    if ((n == 1 && (*s | 32) == 'z') || (n == 3 && (!ag_icmpn(s, "UTC", 3) || !ag_icmpn(s, "GMT", 3)))) {
        *tz = 0;
        return 1;
    }
    if (n < 3 || (*s != '+' && *s != '-') || !ag_number(s + 1, 2, 10, 14, &h)) return 0;
    if (n == 6 && s[3] == ':') {
        if (!ag_number(s + 4, 2, 10, 59, &m)) return 0;
    } else if (n != 3 && (n != 5 || !ag_number(s + 3, 2, 10, 59, &m))) {
        return 0;
    }
    *tz = (int)(h * 100 + m) * (*s == '-' ? -1 : 1);
    return 1;
}

static int name3(const char *table, const char *s, size_t n) { /* 0: none, else from 1 */
    int i;
    if (n < 3) return 0;
    for (i = 0; table[3 * i]; i++)
        if (!ag_icmpn(table + 3 * i, s, 3)) return i + 1;
    return 0;
}

/* "2 weeks ago", "2.weeks.ago", "now", "yesterday" */
static int ago(const char *s, int64_t *t) {
    static const struct {
        char name[8];
        int32_t secs;
    } unit[] = {{"second", 1}, {"minute", 60}, {"hour", 3600}, {"day", 86400}, {"week", 604800}, {"month", 2629746}, {"year", 31556952}};
    const int64_t now = ag_now(0);
    size_t n = 0, i, k;
    uint64_t v;
    if (!strcmp(s, "now")) *t = now;
    else if (!strcmp(s, "yesterday")) *t = now - 86400;
    else {
        while (s[n] >= '0' && s[n] <= '9') n++;
        if (!ag_number(s, n, 10, 1000000, &v) || (s[n] != ' ' && s[n] != '.')) return 0;
        s += n + 1;
        for (i = 0; i < AG_COUNT(unit); i++) {
            k = strlen(unit[i].name);
            if (strncmp(s, unit[i].name, k)) continue;
            s += k;
            if (*s == 's') s++;
            if ((*s != ' ' && *s != '.') || strcmp(s + 1, "ago")) return 0;
            *t = now - (int64_t)v * unit[i].secs;
            return 1;
        }
        return 0;
    }
    return 1;
}

int ag_date_parse(agit *g, const char *s, ag_time *out) {
    int64_t c[6] = {-1, -1, -1, 0, 0, 0};
    int tz = 0, has_tz = 0, m;
    uint64_t v;
    (void)g;
    while (ag_space((unsigned char)*s)) s++;
    if (ago(s, &out->t)) {
        out->tz = ag_tz(out->t);
        return 1;
    }
    if (*s == '@' || (strspn(s, "0123456789") >= 9)) { /* seconds, and a zone */
        size_t n = strspn(s += *s == '@', "0123456789");
        if (!ag_number(s, n, 10, (uint64_t)1 << 40, &v)) return 0;
        s += n;
        while (*s == ' ') s++;
        out->t = (int64_t)v, out->tz = 0;
        return !*s || zone(s, strlen(s), &out->tz);
    }
    while (*s) {
        size_t n = 0, k;
        uint64_t a = 0, b = 0, d = 0;
        while (ag_space((unsigned char)*s) || *s == ',') s++;
        while (s[n] && !ag_space((unsigned char)s[n]) && s[n] != ',') n++;
        if (!n) break;
        k = strspn(s, "0123456789");
        if (k == 4 && n >= 10 && strchr("-/.", s[4]) && s[7] == s[4]) { /* 2026-12-24, and T and the time */
            if (!ag_number(s, 4, 10, 9999, &a) || !ag_number(s + 5, 2, 10, 12, &b) || !ag_number(s + 8, 2, 10, 31, &d) || !b || !d) return 0;
            c[0] = (int64_t)a, c[1] = (int64_t)b, c[2] = (int64_t)d;
            n = s[10] == 'T' ? 11 : 10;
        } else if ((k == 1 || k == 2) && s[k] == ':') { /* 08:18[:00[.123]] and a zone */
            if (!ag_number(s, k, 10, 23, &a) || !ag_number(s + k + 1, 2, 10, 59, &b)) return 0;
            c[3] = (int64_t)a, c[4] = (int64_t)b;
            k += 3;
            if (s[k] == ':') {
                if (!ag_number(s + k + 1, 2, 10, 60, &d)) return 0;
                c[5] = (int64_t)d;
                k += 3;
                if (s[k] == '.') k += 1 + strspn(s + k + 1, "0123456789");
            }
            n = k;
        } else if (k == n && k == 4) {
            ag_number(s, 4, 10, 9999, &a);
            c[0] = (int64_t)a;
        } else if (k == n && k <= 2) {
            if (!ag_number(s, k, 10, 31, &a) || !a) return 0;
            c[2] = (int64_t)a;
        } else if (zone(s, n, &tz)) {
            has_tz = 1;
        } else if ((m = name3(MONTHS, s, n)) != 0) {
            c[1] = m;
        } else if (!name3(DAYS, s, n)) {
            return 0;
        }
        s += n;
    }
    if (c[0] < 1970 || c[1] < 1 || c[2] < 1) return 0;
    out->t = ag_seconds(c);
    if (!has_tz) tz = ag_tz(out->t);
    out->tz = tz;
    out->t -= tz_seconds(tz);
    return 1;
}

static void relative(agit *g, ag_buf *b, int64_t t) {
    int64_t d = ag_now(0) - t, k;
    const char *unit;
    if (d < 0) {
        ag_puts(g, b, "in the future");
        return;
    }
    if (d < 90) k = d, unit = "second";
    else if ((k = (d + 30) / 60) < 90) unit = "minute";
    else if ((k = (k + 30) / 60) < 36) unit = "hour";
    else if ((d = (k + 12) / 24) < 14) k = d, unit = "day";
    else if (d < 70) k = (d + 3) / 7, unit = "week";
    else if (d < 365) k = (d + 15) / 30, unit = "month";
    else if (d < 1825) {
        const int64_t months = (d * 24 + 365) / 730;
        ag_fmt(g, b, months / 12 == 1 ? "%l year" : "%l years", months / 12);
        if (months % 12) ag_fmt(g, b, months % 12 == 1 ? ", %l month" : ", %l months", months % 12);
        ag_puts(g, b, " ago");
        return;
    } else k = (d + 183) / 365, unit = "year";
    ag_fmt(g, b, k == 1 ? "%l %s ago" : "%l %ss ago", k, unit);
}

int ag_date_put(agit *g, ag_buf *b, ag_time when, const char *mode) {
    int64_t c[7];
    const int m = ag_pick("r=relative l=local u=unix w=raw s=short i=iso,iso8601 I=iso-strict,iso8601-strict m=rfc,rfc2822 d=default", mode);
    int az;
    char sign;
    if (m == 'r') {
        relative(g, b, when.t);
        return 1;
    }
    if (m == 'l') when.tz = ag_tz(when.t);
    az = when.tz < 0 ? -when.tz : when.tz;
    sign = when.tz < 0 ? '-' : '+';
    ag_civil(when.t + tz_seconds(when.tz), c);
    if (m == 'u') ag_fmt(g, b, "%l", when.t);
    else if (m == 'w') ag_fmt(g, b, "%l %c%04d", when.t, sign, az);
    else if (m == 's' || m == 'i' || m == 'I') {
        ag_fmt(g, b, "%04l-%02l-%02l", c[0], c[1], c[2]);
        if (m == 's') return 1;
        ag_fmt(g, b, "%c%02l:%02l:%02l", m == 'i' ? ' ' : 'T', c[3], c[4], c[5]);
        if (m == 'i') ag_fmt(g, b, " %c%04d", sign, az);
        else if (!az) ag_putc(g, b, 'Z');
        else ag_fmt(g, b, "%c%02d:%02d", sign, az / 100, az % 100);
    } else if (m == 'm') {
        ag_fmt(g, b, "%S, %l %S %l %02l:%02l:%02l %c%04d", DAYS + 3 * c[6], (size_t)3, c[2], MONTHS + 3 * (c[1] - 1), (size_t)3, c[0], c[3], c[4], c[5],
               sign, az);
    } else if (m) {
        ag_fmt(g, b, "%S %S %l %02l:%02l:%02l %l", DAYS + 3 * c[6], (size_t)3, MONTHS + 3 * (c[1] - 1), (size_t)3, c[2], c[3], c[4], c[5], c[0]);
        if (m == 'd') ag_fmt(g, b, " %c%04d", sign, az);
    } else return 0;
    return 1;
}
