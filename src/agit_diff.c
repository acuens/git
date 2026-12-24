/*
 * agit_diff.c - differences of text: Myers' shortest edit script in linear space, with a bound on the
 * work for one step; groups of changed lines moved to where people expect them; hunks. And how a list
 * of changed files is shown: patch, --stat, names, JSON; and renames.
 */
#include "agit_internal.h"

#include <stdlib.h>

#define SCORE 60000
#define COST_EXACT 2048 /* edits in one step that are searched for exactly */
#define COST_LINEAR 64  /* the same for files over AGIT_MAX_DIFF_LINES */

/* ------------------------------------------------------------------ lines */

typedef struct side {
    const char *p;
    uint32_t *at;    /* where line i begins, n + 1 of them */
    uint32_t *id;    /* equal lines have equal numbers */
    uint8_t *changed;
    uint32_t n;
    uint32_t *kept, *keep_id; /* the lines that take part in the search */
    uint32_t n_kept;
} side;

typedef struct pair {
    side s[2];
    uint32_t classes;
    int32_t *fwd, *bwd; /* how far diagonal d has come from the front, from the back */
    int32_t limit;
} pair;

static uint32_t count_lines(const char *p, size_t n) {
    uint32_t k = 0;
    const char *end = p + n;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        p = nl ? nl + 1 : end;
        k++;
    }
    return k;
}

static uint32_t hash_line(const char *p, size_t n) {
    uint32_t h = 2166136261u;
    while (n--) h = (h ^ (uint8_t)*p++) * 16777619u;
    return h ^ h >> 15;
}

/* numbers for the lines of both sides */
static void classify(agit *g, pair *d) {
    const uint32_t total = d->s[0].n + d->s[1].n;
    uint32_t cap = 64, *head, *next, *hash, *owner, k, i;
    while (cap < total) cap *= 2;
    head = (uint32_t *)ag_zalloc(g, (size_t)cap * 4);
    next = AG_ARR(g, uint32_t, (size_t)total + 1), hash = AG_ARR(g, uint32_t, (size_t)total + 1), owner = AG_ARR(g, uint32_t, 2 * ((size_t)total + 1));
    for (k = 0; k < 2; k++) {
        side *s = &d->s[k];
        const char *p = s->p;
        for (i = 0; i < s->n; i++) {
            const size_t n = s->at[i + 1] - s->at[i];
            const uint32_t h = hash_line(p + s->at[i], n);
            uint32_t c = head[h & (cap - 1)];
            for (; c; c = next[c]) {
                const side *o = &d->s[owner[2 * c]];
                const uint32_t line = owner[2 * c + 1];
                if (hash[c] == h && o->at[line + 1] - o->at[line] == n && !memcmp(o->p + o->at[line], p + s->at[i], n)) break;
            }
            if (!c) {
                c = ++d->classes;
                hash[c] = h, owner[2 * c] = k, owner[2 * c + 1] = i;
                next[c] = head[h & (cap - 1)], head[h & (cap - 1)] = c;
            }
            s->id[i] = c;
        }
    }
    ag_free(owner), ag_free(hash), ag_free(next), ag_free(head);
}

static void split_lines(agit *g, side *s, const char *p, size_t n) {
    uint32_t i;
    size_t at = 0;
    s->p = p, s->n = count_lines(p, n);
    s->at = AG_ARR(g, uint32_t, (size_t)s->n + 1), s->id = AG_ARR(g, uint32_t, (size_t)s->n + 1);
    s->changed = (uint8_t *)ag_zalloc(g, (size_t)s->n + 2);
    for (i = 0; i < s->n; i++) {
        const char *nl = (const char *)memchr(p + at, '\n', n - at);
        s->at[i] = (uint32_t)at;
        at = nl ? (size_t)(nl - p) + 1 : n;
    }
    s->at[s->n] = (uint32_t)n;
}

static uint32_t rough_root(uint32_t n) {
    uint32_t r = 1;
    for (; n; n >>= 2) r <<= 1;
    return r;
}

/* Lines that the other side does not have are changed whatever happens. A line that is there very often ("}") inside a
 * run of such lines is counted among them: it would only break the run up. The rest goes into the search. */
static void sieve(agit *g, pair *d, uint32_t lo, const uint32_t end[2]) {
    uint32_t k, i;
    for (k = 0; k < 2; k++) {
        side *s = &d->s[k];
        const side *o = &d->s[1 - k];
        uint32_t *seen = (uint32_t *)ag_zalloc(g, ((size_t)d->classes + 1) * 4);
        const uint32_t many = AG_MIN(rough_root(s->n), 1024);
        uint8_t *kind = (uint8_t *)ag_alloc(g, (size_t)s->n + 1); /* 0 nowhere else, 1 some, 2 many */
        for (i = 0; i < o->n; i++) seen[o->id[i]]++;
        for (i = lo; i < end[k]; i++) kind[i] = seen[s->id[i]] ? seen[s->id[i]] >= many ? 2 : 1 : 0;
        s->kept = AG_ARR(g, uint32_t, (size_t)(end[k] - lo) + 1), s->keep_id = AG_ARR(g, uint32_t, (size_t)(end[k] - lo) + 1);
        s->n_kept = 0;
        for (i = lo; i < end[k]; i++) {
            int drop = kind[i] == 0;
            if (kind[i] == 2) {
                uint32_t gone[2] = {0, 0}, often[2] = {1, 1}, j;
                for (j = 1; j <= 100 && i >= lo + j && kind[i - j] != 1; j++) kind[i - j] ? often[0]++ : gone[0]++;
                for (j = 1; j <= 100 && i + j < end[k] && kind[i + j] != 1; j++) kind[i + j] ? often[1]++ : gone[1]++;
                drop = gone[0] && gone[1] && (often[0] + often[1]) * 3 < gone[0] + gone[1];
            }
            if (drop) s->changed[i] = 1;
            else s->kept[s->n_kept] = i, s->keep_id[s->n_kept++] = s->id[i];
        }
        ag_free(kind), ag_free(seen);
    }
}

/* A point on a shortest path through the box a0..a1, b0..b1, from both ends at once. Over the limit the point that has
 * come furthest is taken: still a correct script, perhaps not the shortest. */
static void middle(const pair *d, int32_t a0, int32_t a1, int32_t b0, int32_t b1, int32_t *x, int32_t *y) {
    const uint32_t *a = d->s[0].keep_id, *b = d->s[1].keep_id;
    int32_t *const f = d->fwd, *const r = d->bwd;
    const int32_t dmin = a0 - b1, dmax = a1 - b0, fmid = a0 - b0, rmid = a1 - b1;
    const int odd = (fmid - rmid) & 1;
    int32_t flo = fmid, fhi = fmid, rlo = rmid, rhi = rmid, cost, k, i, j;
    f[fmid] = a0, r[rmid] = a1;
    for (cost = 1;; cost++) {
        if (flo > dmin) f[--flo - 1] = -1;
        else flo++;
        if (fhi < dmax) f[++fhi + 1] = -1;
        else fhi--;
        for (k = fhi; k >= flo; k -= 2) {
            i = f[k - 1] >= f[k + 1] ? f[k - 1] + 1 : f[k + 1];
            j = i - k;
            while (i < a1 && j < b1 && a[i] == b[j]) i++, j++;
            f[k] = i;
            if (odd && k >= rlo && k <= rhi && r[k] <= i) {
                *x = i, *y = j;
                return;
            }
        }
        if (rlo > dmin) r[--rlo - 1] = INT32_MAX;
        else rlo++;
        if (rhi < dmax) r[++rhi + 1] = INT32_MAX;
        else rhi--;
        for (k = rhi; k >= rlo; k -= 2) {
            i = r[k - 1] < r[k + 1] ? r[k - 1] : r[k + 1] - 1;
            j = i - k;
            while (i > a0 && j > b0 && a[i - 1] == b[j - 1]) i--, j--;
            r[k] = i;
            if (!odd && k >= flo && k <= fhi && i <= f[k]) {
                *x = i, *y = j;
                return;
            }
        }
        if (cost >= d->limit) {
            int64_t best = -1, back = -1;
            int32_t bx = a0, by = b0, cx = a1, cy = b1;
            for (k = fhi; k >= flo; k -= 2) {
                i = AG_MIN(f[k], a1), j = i - k;
                if (j > b1) i = b1 + k, j = b1;
                if (j >= b0 && i >= a0 && (int64_t)i + j > best) best = (int64_t)i + j, bx = i, by = j;
            }
            for (k = rhi; k >= rlo; k -= 2) {
                i = AG_MAX(r[k], a0), j = i - k;
                if (j < b0) i = b0 + k, j = b0;
                if (j <= b1 && i <= a1 && (int64_t)a1 + b1 - i - j > back) back = (int64_t)a1 + b1 - i - j, cx = i, cy = j;
            }
            if (best - a0 - b0 >= back) *x = bx, *y = by;
            else *x = cx, *y = cy;
            return;
        }
    }
}

typedef struct box {
    int32_t a0, a1, b0, b1;
} box;

static void search(agit *g, pair *d) {
    const uint32_t *a = d->s[0].keep_id, *b = d->s[1].keep_id;
    box *todo = 0, now;
    size_t n = 0, cap = 0;
    now.a0 = now.b0 = 0, now.a1 = (int32_t)d->s[0].n_kept, now.b1 = (int32_t)d->s[1].n_kept;
    for (;;) {
        while (now.a0 < now.a1 && now.b0 < now.b1 && a[now.a0] == b[now.b0]) now.a0++, now.b0++;
        while (now.a0 < now.a1 && now.b0 < now.b1 && a[now.a1 - 1] == b[now.b1 - 1]) now.a1--, now.b1--;
        if (now.a0 < now.a1 && now.b0 < now.b1) {
            int32_t x = now.a0, y = now.b0;
            ag_tick(g);
            middle(d, now.a0, now.a1, now.b0, now.b1, &x, &y);
            AG_ROOM(g, todo, n, cap, box);
            todo[n].a0 = x, todo[n].a1 = now.a1, todo[n].b0 = y, todo[n].b1 = now.b1;
            n++;
            now.a1 = x, now.b1 = y;
            continue;
        }
        while (now.a0 < now.a1) d->s[0].changed[d->s[0].kept[now.a0++]] = 1;
        while (now.b0 < now.b1) d->s[1].changed[d->s[1].kept[now.b0++]] = 1;
        if (!n) break;
        now = todo[--n];
    }
    ag_free(todo);
}

/* ------------------------------------------------------------------ where a group of changes is shown */

static int indent_of(const side *s, int64_t i) { /* -1: a blank line */
    const char *p = s->p + s->at[i], *end = s->p + s->at[i + 1];
    int n = 0;
    for (; p < end; p++) {
        if (*p == ' ') n++;
        else if (*p == '\t') n += 8 - n % 8;
        else if (!ag_space((uint8_t)*p)) return n;
        if (n >= 200) return 200;
    }
    return -1;
}

/* How bad it is to cut the text before line i: sum of indentation and penalties. Blank lines are good places, and so is
 * the start of a block; the end of a file and the inside of a block are not. The weights are those that Git found on a
 * large body of code, so that both programs choose the same place. */
typedef struct place {
    int indent, penalty;
} place;

static void rate(const side *s, int64_t i, place *out) {
    const int64_t n = s->n;
    int here = i < n ? indent_of(s, i) : -1, above = -1, below = -1, blank_above = 0, blank_below = 0, blanks, level;
    int64_t k;
    for (k = i - 1; k >= 0 && (above = indent_of(s, k)) < 0; k--)
        if (++blank_above == 20) {
            above = 0;
            break;
        }
    for (k = i + 1; k < n && (below = indent_of(s, k)) < 0; k++)
        if (++blank_below == 20) {
            below = 0;
            break;
        }
    if (above < 0 && !blank_above) out->penalty += 1;
    if (i >= n) out->penalty += 21;
    blank_below = here < 0 ? 1 + blank_below : 0;
    blanks = blank_above + blank_below;
    out->penalty += 6 * blank_below - 30 * blanks;
    level = here >= 0 ? here : below;
    out->indent += level;
    if (level < 0 || above < 0 || level == above) return;
    if (level > above) out->penalty += blanks ? 10 : -4;
    else if (below > level) out->penalty += blanks ? 17 : 24;
    else out->penalty += blanks ? 17 : 23;
}

/* A group of changed lines can often be moved up or down without a change of meaning. It goes next to a change of the
 * other side when there is one, else where the text is best cut. */
static void settle(agit *g, side *s, const side *o) {
    uint32_t *gap, i, same = 0, start, end;
    const uint32_t n = s->n;
    gap = (uint32_t *)ag_zalloc(g, ((size_t)o->n + 2) * 4); /* changed lines of the other side before its unchanged line k */
    for (i = 0; i < o->n; i++) {
        if (o->changed[i]) gap[same]++;
        else same++;
    }
    same = 0; /* unchanged lines before start */
    for (start = 0; start < n; start = end) {
        uint32_t size, top, match;
        int has;
        if (!s->changed[start]) {
            same++;
            end = start + 1;
            continue;
        }
        for (end = start; end < n && s->changed[end]; end++) {}
        do {
            size = end - start;
            while (start && s->id[start - 1] == s->id[end - 1]) {
                s->changed[--start] = 1, s->changed[--end] = 0, same--;
                while (start && s->changed[start - 1]) start--;
            }
            top = end, has = gap[same] != 0, match = end;
            while (end < n && s->id[start] == s->id[end]) {
                s->changed[start++] = 0, s->changed[end++] = 1, same++;
                while (end < n && s->changed[end]) end++;
                if (gap[same]) has = 1, match = end;
            }
        } while (size != end - start);
        if (end == top) continue;
        if (!has) {
            uint32_t at = top;
            place best;
            memset(&best, 0, sizeof best);
            match = 0;
            if (end > size + 1 && end - size - 1 > at) at = end - size - 1;
            if (end > 100 && end - 100 > at) at = end - 100;
            for (; at <= end; at++) {
                place p;
                p.indent = p.penalty = 0;
                rate(s, at, &p), rate(s, (int64_t)at - size, &p);
                if (!match || 60 * ((p.indent > best.indent) - (p.indent < best.indent)) + p.penalty - best.penalty <= 0) best = p, match = at;
            }
        }
        while (end > match) s->changed[--start] = 1, s->changed[--end] = 0, same--;
    }
    ag_free(gap);
}

/* ------------------------------------------------------------------ hunks */

static void compare(agit *g, pair *d, const char *a, size_t an, const char *b, size_t bn) {
    uint32_t lo = 0, end[2], i;
    size_t diagonals;
    side *x = &d->s[0], *y = &d->s[1];
    split_lines(g, x, a, an), split_lines(g, y, b, bn);
    classify(g, d);
    end[0] = x->n, end[1] = y->n;
    while (lo < end[0] && lo < end[1] && x->id[lo] == y->id[lo]) lo++;
    while (end[0] > lo && end[1] > lo && x->id[end[0] - 1] == y->id[end[1] - 1]) end[0]--, end[1]--;
    sieve(g, d, lo, end);
    d->limit = x->n > AGIT_MAX_DIFF_LINES || y->n > AGIT_MAX_DIFF_LINES ? COST_LINEAR : COST_EXACT;
    if (x->n_kept && y->n_kept) {
        diagonals = (size_t)x->n_kept + y->n_kept + 3;
        d->fwd = AG_ARR(g, int32_t, 2 * diagonals);
        d->bwd = d->fwd + diagonals;
        d->fwd += y->n_kept + 1, d->bwd += y->n_kept + 1;
        search(g, d);
        ag_free(d->fwd - (y->n_kept + 1));
    } else {
        for (i = 0; i < x->n_kept; i++) x->changed[x->kept[i]] = 1;
        for (i = 0; i < y->n_kept; i++) y->changed[y->kept[i]] = 1;
    }
    for (i = 0; i < 2; i++) ag_free(d->s[i].kept), ag_free(d->s[i].keep_id);
    settle(g, x, y), settle(g, y, x);
}

static void put_line(agit *g, ag_line_fn fn, void *ctx, char kind, const side *s, uint32_t i) {
    const char *p = s->p + s->at[i];
    const size_t n = s->at[i + 1] - s->at[i];
    if (n && p[n - 1] == '\n') {
        fn(g, ctx, kind, p, n - 1);
    } else {
        fn(g, ctx, kind, p, n);
        fn(g, ctx, '\\', " No newline at end of file", 26);
    }
}

typedef struct title { /* the last line above a hunk that looks like the start of a function */
    const char *p;
    size_t n;
    uint32_t seen;
} title;

static void heading(const side *s, uint32_t before, title *t) {
    const uint32_t stop = t->seen;
    t->seen = AG_MAX(before, stop);
    while (before > stop) {
        const char *q = s->p + s->at[--before];
        size_t n = AG_MIN(s->at[before + 1] - s->at[before], 80);
        const int c = n ? ag_lower((uint8_t)*q) : 0;
        if (!((c >= 'a' && c <= 'z') || c == '_' || c == '$')) continue;
        while (n && ag_space((uint8_t)q[n - 1])) n--;
        t->p = q, t->n = n;
        return;
    }
}

static void range(agit *g, ag_buf *b, uint32_t at, uint32_t n) {
    ag_fmt(g, b, "%u", (unsigned)(n ? at + 1 : at));
    if (n != 1) ag_fmt(g, b, ",%u", (unsigned)n);
}

void ag_diff_text(agit *g, const char *a, size_t an, const char *b, size_t bn, int context, ag_line_fn fn, void *ctx, size_t *added, size_t *deleted) {
    pair d;
    side *x = &d.s[0], *y = &d.s[1];
    uint32_t i = 0, j = 0, ctx_n = (uint32_t)AG_MAX(context, 0);
    title t = {"", 0, 0};
    *added = *deleted = 0;
    if (an == bn && (!an || !memcmp(a, b, an))) return;
    if (an > INT32_MAX / 2 || bn > INT32_MAX / 2) ag_fail(g, AGIT_ERR_LIMIT, "a file is too large to be compared");
    memset(&d, 0, sizeof d);
    compare(g, &d, an ? a : "", an, bn ? b : "", bn);
    for (;;) { /* i, j: the next unchanged lines, or changes */
        uint32_t i0, j0, i1, j1, last_i, last_j, k;
        ag_buf h = {0};
        while (i < x->n && j < y->n && !x->changed[i] && !y->changed[j]) i++, j++;
        if (i >= x->n && j >= y->n) break;
        i0 = i, j0 = j;
        k = AG_MIN(ctx_n, AG_MIN(i, j));
        i0 -= k, j0 -= k;
        for (;;) { /* changes with at most twice the context between them are one hunk */
            uint32_t gap = 0;
            while (i < x->n && x->changed[i]) i++, ++*deleted;
            while (j < y->n && y->changed[j]) j++, ++*added;
            last_i = i, last_j = j;
            while (i < x->n && j < y->n && !x->changed[i] && !y->changed[j]) i++, j++, gap++;
            if ((i >= x->n && j >= y->n) || gap > 2 * (uint64_t)ctx_n) break;
        }
        if (!fn) continue;
        k = AG_MIN(ctx_n, x->n - last_i);
        i1 = last_i + k, j1 = last_j + k;
        ag_puts(g, &h, "-");
        range(g, &h, i0, i1 - i0);
        ag_puts(g, &h, " +");
        range(g, &h, j0, j1 - j0);
        heading(x, i0, &t);
        ag_cstr(g, &h);
        fn(g, ctx, '@', h.p, h.n);
        fn(g, ctx, 'f', t.p, t.n);
        ag_free(h.p);
        while (i0 < i1 || j0 < j1) {
            if (i0 < i1 && x->changed[i0]) put_line(g, fn, ctx, '-', x, i0++);
            else if (j0 < j1 && y->changed[j0]) put_line(g, fn, ctx, '+', y, j0++);
            else put_line(g, fn, ctx, ' ', x, i0++), j0++;
        }
    }
    for (i = 0; i < 2; i++) ag_free(d.s[i].at), ag_free(d.s[i].id), ag_free(d.s[i].changed);
}

int ag_is_binary(const char *p, size_t n) { return n && memchr(p, 0, AG_MIN(n, 8000)) != 0; }

/* ------------------------------------------------------------------ renames */

typedef struct span {
    uint32_t hash, n;
} span;
typedef struct content { /* one file of the matrix: how many bytes there are of every line */
    span *a;
    size_t n;
    uint64_t size;
    int loaded;
} content;

static int cmp_span(const void *a, const void *b) {
    const uint32_t x = ((const span *)a)->hash, y = ((const span *)b)->hash;
    return x < y ? -1 : x > y;
}

static void load_spans(agit *g, content *c, const char *p, size_t n) {
    const int text = !ag_is_binary(p, n);
    size_t cap = 0, i = 0, k;
    while (i < n) { /* lines, or pieces of 64 bytes; CR before LF does not count */
        uint32_t h = 2166136261u, len = 0;
        while (i < n) {
            const char x = p[i++];
            if (text && x == '\r' && i < n && p[i] == '\n') continue;
            h = (h ^ (uint8_t)x) * 16777619u;
            if (++len == 64 || x == '\n') break;
        }
        if (!len) continue;
        AG_ROOM(g, c->a, c->n, cap, span);
        c->a[c->n].hash = h, c->a[c->n++].n = len;
    }
    if (c->n) {
        qsort(c->a, c->n, sizeof *c->a, cmp_span);
        for (i = 1, k = 0; i < c->n; i++) {
            if (c->a[i].hash == c->a[k].hash) c->a[k].n += c->a[i].n;
            else c->a[++k] = c->a[i];
        }
        c->n = k + 1;
    }
    c->size = n, c->loaded = 1;
}

static int similar(const content *a, const content *b) {
    const uint64_t most = AG_MAX(a->size, b->size);
    uint64_t same = 0;
    size_t i = 0, j = 0;
    if (!a->size || !b->size) return 0;
    while (i < a->n && j < b->n) {
        if (a->a[i].hash == b->a[j].hash) same += AG_MIN(a->a[i].n, b->a[j].n), i++, j++;
        else if (a->a[i].hash < b->a[j].hash) i++;
        else j++;
    }
    return (int)(same * SCORE / most);
}

static const char *last_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static char *read_side(agit *g, const ag_change *c, int new_side, ag_ignore *ig, const ag_index *ix, size_t *n) {
    const uint32_t mode = new_side ? c->mode : c->old_mode;
    const agit_oid *id = new_side ? &c->id : &c->old_id;
    ag_obj o;
    if (!mode) {
        *n = 0;
        return ag_strdup(g, "");
    }
    if (AG_IS_SUB(mode)) {
        char *s = ag_str(g, "Subproject commit %H\n", id);
        *n = strlen(s);
        return s;
    }
    if (new_side && c->in_work) {
        ag_stat st;
        ag_lstat(g, ag_wpath(g, c->path), &st);
        return ag_load_file(g, ig, ix, c->path, &st, mode, n);
    }
    ag_get_obj(g, id, AGIT_BLOB, &o);
    *n = o.n;
    return (char *)o.p;
}

static void join(ag_change *from, ag_change *to, int score) {
    to->status = 'R', to->score = score * 100 / SCORE;
    to->old_path = from->path, to->old_mode = from->old_mode, to->old_id = from->old_id;
    from->status = 0;
}

typedef struct candidate {
    int score, same_name;
    uint32_t from, to;
} candidate;
static int cmp_candidate(const void *a, const void *b) {
    const candidate *x = (const candidate *)a, *y = (const candidate *)b;
    if (x->score != y->score) return y->score - x->score;
    if (x->same_name != y->same_name) return y->same_name - x->same_name;
    return x->to != y->to ? (x->to < y->to ? -1 : 1) : x->from < y->from ? -1 : x->from > y->from;
}

static const content *spans_of(agit *g, content *all, const ag_changes *c, size_t i, int new_side, ag_ignore *ig, const ag_index *ix) {
    if (!all[i].loaded) {
        size_t n;
        char *p = read_side(g, &c->a[i], new_side, ig, ix, &n);
        load_spans(g, &all[i], p, n);
        ag_free(p);
    }
    return &all[i];
}

void ag_renames(agit *g, ag_changes *c, ag_ignore *ig, const ag_index *ix) {
    size_t *del, *add, n_del = 0, n_add = 0, i, j, k, n_cand = 0;
    const char *limit = ag_get(g, "diff.renames");
    content *all;
    candidate *cand;
    if (limit && !ag_bool(limit)) return;
    del = AG_ARR(g, size_t, c->n + 1), add = AG_ARR(g, size_t, c->n + 1);
    for (i = 0; i < c->n; i++) {
        if (c->a[i].status == 'D' && !AG_IS_SUB(c->a[i].old_mode)) del[n_del++] = i;
        if (c->a[i].status == 'A' && !AG_IS_SUB(c->a[i].mode)) add[n_add++] = i;
    }
    if (!n_del || !n_add) return;
    for (i = 0; i < n_add; i++) /* files of the working tree have no name yet */
        if (c->a[add[i]].in_work) {
            ag_stat st;
            ag_change *x = &c->a[add[i]];
            ag_lstat(g, ag_wpath(g, x->path), &st);
            ag_hash_file(g, ig, ix, x->path, &st, x->mode, 0, &x->id);
        }
    for (i = 0; i < n_add; i++) { /* the same contents */
        ag_change *to = &c->a[add[i]], *best = 0;
        for (j = 0; j < n_del; j++) {
            ag_change *from = &c->a[del[j]];
            if (!from->status || !ag_oid_eq(&from->old_id, &to->id) || AG_IS_LNK(from->old_mode) != AG_IS_LNK(to->mode)) continue;
            if (!best || (strcmp(last_name(best->path), last_name(to->path)) && !strcmp(last_name(from->path), last_name(to->path)))) best = from;
        }
        if (best) join(best, to, SCORE);
    }
    all = (content *)ag_zalloc(g, ag_mul(g, c->n + 1, sizeof *all));
    for (k = 0; k < 2; k++) { /* what is left, regular files only */
        size_t m = 0, *v = k ? add : del, n = k ? n_add : n_del;
        for (i = 0; i < n; i++) {
            const ag_change *x = &c->a[v[i]];
            if (x->status == (k ? 'A' : 'D') && AG_IS_REG(k ? x->mode : x->old_mode)) v[m++] = v[i];
        }
        *(k ? &n_add : &n_del) = m;
    }
    for (i = 0; i < n_add && n_add * n_del <= 1000000; i++) { /* a name that is unique on both sides, moved to another directory */
        ag_change *to = &c->a[add[i]], *from = 0;
        const char *name = last_name(to->path);
        size_t hits = 0;
        for (j = 0; j < n_add; j++) hits += !strcmp(last_name(c->a[add[j]].path), name);
        if (hits > 1) continue;
        for (j = hits = 0; j < n_del; j++)
            if (!strcmp(last_name(c->a[del[j]].path), name)) from = &c->a[del[j]], hits++;
        if (hits != 1) continue;
        j = (size_t)(from - c->a);
        k = (size_t)similar(spans_of(g, all, c, j, 0, ig, ix), spans_of(g, all, c, add[i], 1, ig, ix));
        if (k >= SCORE / 4 * 3 && from->status) to->score = (int)k + 1, to->old_path = from->path; /* joined below: names count as they were */
    }
    for (i = 0; i < n_add; i++)
        if (c->a[add[i]].old_path)
            for (j = 0; j < n_del; j++)
                if (c->a[del[j]].path == c->a[add[i]].old_path) {
                    join(&c->a[del[j]], &c->a[add[i]], c->a[add[i]].score - 1);
                    break;
                }
    if (n_add * n_del > 1000000) return;
    cand = AG_ARR(g, candidate, n_add * n_del + 1);
    for (i = 0; i < n_add; i++)
        for (j = 0; j < n_del; j++) {
            const ag_change *to = &c->a[add[i]], *from = &c->a[del[j]];
            int score;
            if (!to->old_path && from->status) {
                ag_tick(g);
                score = similar(spans_of(g, all, c, del[j], 0, ig, ix), spans_of(g, all, c, add[i], 1, ig, ix));
                if (score < SCORE / 2) continue;
                cand[n_cand].score = score, cand[n_cand].same_name = !strcmp(last_name(from->path), last_name(to->path));
                cand[n_cand].from = (uint32_t)del[j], cand[n_cand].to = (uint32_t)add[i];
                n_cand++;
            }
        }
    if (n_cand) qsort(cand, n_cand, sizeof *cand, cmp_candidate);
    for (i = 0; i < n_cand; i++)
        if (c->a[cand[i].from].status == 'D' && c->a[cand[i].to].status == 'A') join(&c->a[cand[i].from], &c->a[cand[i].to], cand[i].score);
    for (i = k = 0; i < c->n; i++)
        if (c->a[i].status) c->a[k++] = c->a[i];
    c->n = k;
    for (i = 0; i < n_del + n_add; i++) ag_free(all[i < n_del ? del[i] : add[i - n_del]].a);
    ag_free(cand), ag_free(all), ag_free(add), ag_free(del);
}

/* ------------------------------------------------------------------ options */

int ag_color(agit *g, const char *key, int want) { /* want: -1 as configured, 0 never, 1 always, 2 when it is a terminal */
    const char *v;
    char *e;
    if (want < 0) {
        v = ag_get(g, key);
        if (!v) v = ag_get(g, "color.ui");
        want = !v || !ag_icmp(v, "auto") ? 2 : !ag_icmp(v, "always") ? 1 : ag_bool(v) > 0 ? 2 : 0;
    }
    if (want != 2) return want;
    e = ag_getenv(g, "NO_COLOR");
    return g->rt->out_tty == 2 && !(e && *e) && !g->rt->json;
}

void ag_diff_default(agit *g, ag_dopt *o) {
    memset(o, 0, sizeof *o);
    o->context = (int)AG_MIN(AG_MAX(ag_get_int(g, "diff.context", 3), 0), 1000000);
    o->color = -1, o->renames = 1;
}

int ag_diff_option(agit *g, ag_dopt *o, const char *s) {
    uint64_t v;
    switch (ag_pick_opt("p=p,u,patch s=stat n=numstat S=shortstat y=summary r=raw N=name-only a=name-status z=z M=M,find-renames "
                    "m=no-renames c=color,color=always C=no-color,color=never A=color=auto", s)) {
    case 'p': o->patch = 1; break;
    case 's': o->stat = 1; break;
    case 'n': o->numstat = 1; break;
    case 'S': o->shortstat = 1; break;
    case 'y': o->summary = 1; break;
    case 'r': o->raw = 1; break;
    case 'N': o->name_only = 1; break;
    case 'a': o->name_status = 1; break;
    case 'z': o->raw_z = 1; break;
    case 'M': o->renames = 1; break;
    case 'm': o->renames = 0; break;
    case 'c': o->color = 1; break;
    case 'C': o->color = 0; break;
    case 'A': o->color = 2; break;
    default:
        if (!ag_starts(s, "-U") && !ag_starts(s, "--unified=")) return 0;
        s += s[1] == 'U' ? 2 : 10;
        if (!ag_number(s, strlen(s), 10, 1000000, &v)) ag_fail(g, AGIT_ERR_ARG, "'%s' is no number of lines", s);
        o->context = (int)v, o->patch = 1;
    }
    return 1;
}

/* ------------------------------------------------------------------ showing */

typedef struct shown {
    int color;
} shown;

static const char *paint(const shown *s, const char *code) { return s->color ? code : ""; }

static void print_line(agit *g, void *ctx, char kind, const char *p, size_t n) {
    shown *s = (shown *)ctx;
    const char *end = paint(s, "\033[m");
    if (kind == '@') ag_out(g, "%s@@ %S @@%s", paint(s, "\033[36m"), p, n, end);
    else if (kind == 'f') ag_out(g, n ? " %S\n" : "%S\n", p, n);
    else if (kind == '-') ag_out(g, "%s-%S%s\n", paint(s, "\033[31m"), p, n, end);
    else if (kind == '+' && s->color) ag_out(g, n ? "\033[32m+\033[m\033[32m%S\033[m\n" : "\033[32m+\033[m%S\n", p, n);
    else ag_out(g, "%c%S\n", kind, p, n);
}

static char *side_name(agit *g, const char *prefix, const char *path) { return ag_quoted(g, ag_str(g, "%s%s", prefix, path)); }

static void print_patch(agit *g, const ag_change *c, const ag_dopt *o, shown *s, ag_ignore *ig, const ag_index *ix) {
    const char *old = c->old_path ? c->old_path : c->path, *bold = paint(s, "\033[1m"), *end = paint(s, "\033[m");
    size_t an, bn, added, deleted;
    char *a, *b;
    ag_attrs at;
    agit_oid id = c->id;
    if (c->status == 'U') {
        ag_out(g, "* Unmerged path %s\n", ag_quoted(g, c->path));
        return;
    }
    if (c->old_mode && c->mode && (c->old_mode & 0170000) != (c->mode & 0170000)) { /* a file that is a link now: one goes, one comes */
        ag_change x = *c;
        x.mode = 0, x.status = 'D', x.in_work = 0, memset(&x.id, 0, sizeof x.id);
        print_patch(g, &x, o, s, ig, ix);
        x = *c;
        x.old_mode = 0, x.status = 'A', memset(&x.old_id, 0, sizeof x.old_id);
        print_patch(g, &x, o, s, ig, ix);
        return;
    }
    a = read_side(g, c, 0, ig, ix, &an), b = read_side(g, c, 1, ig, ix, &bn);
    if (c->in_work && c->mode && !AG_IS_SUB(c->mode)) ag_hash(AGIT_BLOB, b, bn, &id);
    if (c->status == 'M' && c->old_mode == c->mode && ag_oid_eq(&c->old_id, &id)) return; /* only its stat had changed */
    ag_out(g, "%sdiff --git %s %s%s\n", bold, side_name(g, "a/", old), side_name(g, "b/", c->path), end);
    if (!c->old_mode) ag_out(g, "%snew file mode %06o%s\n", bold, (unsigned)c->mode, end);
    else if (!c->mode) ag_out(g, "%sdeleted file mode %06o%s\n", bold, (unsigned)c->old_mode, end);
    else if (c->mode != c->old_mode) ag_out(g, "%sold mode %06o%s\n%snew mode %06o%s\n", bold, (unsigned)c->old_mode, end, bold, (unsigned)c->mode, end);
    if (c->status == 'R')
        ag_out(g, "%ssimilarity index %d%%%s\n%srename from %s%s\n%srename to %s%s\n", bold, c->score, end, bold, ag_quoted(g, old), end, bold, ag_quoted(g, c->path), end);
    if (!ag_oid_eq(&c->old_id, &id)) {
        char x[41], y[41];
        agit_oid_text(&c->old_id, x), agit_oid_text(&id, y);
        ag_out(g, "%sindex %S..%S", bold, x, ag_abbrev_len(g, &c->old_id, 0), y, ag_abbrev_len(g, &id, 0));
        if (c->mode == c->old_mode) ag_out(g, " %06o", (unsigned)c->mode);
        ag_out(g, "%s\n", end);
        if (an || bn || c->old_mode == 0) {
            const char *x_name = c->old_mode ? side_name(g, "a/", old) : "/dev/null", *y_name = c->mode ? side_name(g, "b/", c->path) : "/dev/null";
            memset(&at, 0, sizeof at), at.diff = -1;
            if (g->work) ag_attr(g, ig, c->path, ix, 0, &at);
            if (at.diff == 0 || (at.diff < 0 && (ag_is_binary(a, an) || ag_is_binary(b, bn)))) {
                ag_out(g, "Binary files %s and %s differ\n", x_name, y_name);
            } else if (an || bn) {
                ag_out(g, "%s--- %s%s%s\n%s+++ %s%s%s\n", bold, x_name, strchr(x_name, ' ') && *x_name != '"' ? "\t" : "", end, bold, y_name, strchr(y_name, ' ') && *y_name != '"' ? "\t" : "", end);
                ag_diff_text(g, a, an, b, bn, o->context, print_line, s, &added, &deleted);
            }
        }
    }
    ag_free(a), ag_free(b);
}

void ag_diff_count(agit *g, ag_changes *c, ag_ignore *ig, const ag_index *ix) {
    size_t i, k = 0;
    for (i = 0; i < c->n; i++) {
        ag_change *x = &c->a[i];
        size_t an, bn;
        char *a, *b;
        ag_attrs at;
        x->added = x->deleted = 0, x->binary = 0;
        if (x->status != 'U') {
            a = read_side(g, x, 0, ig, ix, &an), b = read_side(g, x, 1, ig, ix, &bn);
            memset(&at, 0, sizeof at), at.diff = -1;
            if (g->work) ag_attr(g, ig, x->path, ix, 0, &at);
            x->binary = at.diff == 0 || (at.diff < 0 && (ag_is_binary(a, an) || ag_is_binary(b, bn)));
            if (x->binary) x->added = bn, x->deleted = an;
            else ag_diff_text(g, a, an, b, bn, 0, 0, 0, &x->added, &x->deleted);
            if (x->in_work && x->status == 'M' && x->mode == x->old_mode && an == bn && !memcmp(a, b, an)) x->status = 0;
            ag_free(a), ag_free(b);
        }
        if (x->status) c->a[k++] = *x;
    }
    c->n = k;
}

/* "src/{old => new}/a.c" */
static char *rename_name(agit *g, const char *a, const char *b) {
    const size_t an = strlen(a), bn = strlen(b);
    size_t pre = 0, post = 0, i, room;
    if (strpbrk(a, "\"\\\n\t") || strpbrk(b, "\"\\\n\t")) return ag_str(g, "%s => %s", ag_quoted(g, a), ag_quoted(g, b));
    for (i = 0; a[i] && a[i] == b[i]; i++)
        if (a[i] == '/') pre = i + 1;
    room = pre ? 1 : 0; /* the slash may belong to both */
    for (i = 1; i <= an - pre + room && i <= bn - pre + room && a[an - i] == b[bn - i]; i++)
        if (a[an - i] == '/') post = i;
    if (!pre && !post) return ag_str(g, "%s => %s", a, b);
    {
        const size_t am = an > pre + post ? an - pre - post : 0, bm = bn > pre + post ? bn - pre - post : 0;
        return ag_str(g, "%S{%S => %S}%s", a, pre, a + pre, am, b + pre, bm, a + an - post);
    }
}

static size_t digits(size_t v) {
    size_t n = 1;
    while (v /= 10) n++;
    return n;
}

static size_t scaled(size_t v, size_t width, size_t most) { return v ? 1 + v * (width - 1) / most : 0; }

static void repeat(agit *g, const shown *s, const char *color, char c, size_t n) {
    if (!n) return;
    ag_out(g, "%s", paint(s, color));
    while (n--) ag_outn(g, &c, 1);
    ag_out(g, "%s", paint(s, "\033[m"));
}

static void print_totals(agit *g, const ag_changes *c) {
    size_t files = 0, added = 0, deleted = 0, i;
    for (i = 0; i < c->n; i++) {
        if (c->a[i].status == 'U') continue;
        files++;
        if (!c->a[i].binary) added += c->a[i].added, deleted += c->a[i].deleted;
    }
    if (!files) {
        ag_out(g, " 0 files changed\n");
        return;
    }
    ag_out(g, files == 1 ? " %L file changed" : " %L files changed", (uint64_t)files);
    if (added || !deleted) ag_out(g, added == 1 ? ", %L insertion(+)" : ", %L insertions(+)", (uint64_t)added);
    if (deleted || !added) ag_out(g, deleted == 1 ? ", %L deletion(-)" : ", %L deletions(-)", (uint64_t)deleted);
    ag_out(g, "\n");
}

static void print_stat(agit *g, const ag_changes *c, const shown *s) {
    size_t most = 0, longest = 0, bin = 0, number = 0, width = 80, graph, name_w, i;
    char *cols = ag_getenv(g, "COLUMNS"), **names = AG_ARR(g, char *, c->n + 1);
    uint64_t v;
    if (!c->n) return;
    if (cols && ag_number(cols, strlen(cols), 10, 10000, &v) && v) width = (size_t)v;
    for (i = 0; i < c->n; i++) {
        const ag_change *x = &c->a[i];
        names[i] = x->old_path ? rename_name(g, x->old_path, x->path) : ag_quoted(g, x->path);
        longest = AG_MAX(longest, ag_columns(names[i], strlen(names[i])));
        if (x->status == 'U') bin = AG_MAX(bin, 8);
        else if (x->binary) bin = AG_MAX(bin, 14 + digits(x->added) + digits(x->deleted)), number = AG_MAX(number, 3);
        else most = AG_MAX(most, x->added + x->deleted);
    }
    number = AG_MAX(number, digits(most));
    width = AG_MAX(width, 22 + number);
    graph = most + 4 > bin ? most : bin - 4;
    name_w = longest;
    if (name_w + number + 6 + graph > width) {
        if (graph + number + 6 > width * 3 / 8) graph = width * 3 / 8 > number + 12 ? width * 3 / 8 - number - 6 : 6;
        if (name_w > width - number - 6 - graph) name_w = width - number - 6 - graph;
        else graph = width - number - 6 - name_w;
    }
    for (i = 0; i < c->n; i++) {
        const ag_change *x = &c->a[i];
        const char *name = names[i], *dots = "";
        size_t w = ag_columns(name, strlen(name)), room = name_w, add = x->added, del = x->deleted;
        if (w > name_w) {
            dots = "...";
            room = room > 3 ? room - 3 : 0;
            while (w > room) {
                uint32_t cp;
                const size_t k = ag_utf8(name, strlen(name), &cp);
                w -= ag_columns(name, k ? k : 1);
                name += k ? k : 1;
            }
            if (strchr(name, '/')) name = strchr(name, '/');
            w = ag_columns(name, strlen(name));
        }
        ag_out(g, " %s%s", dots, name);
        for (; w < room; w++) ag_outn(g, " ", 1);
        if (x->status == 'U') {
            ag_out(g, " | Unmerged\n");
            continue;
        }
        if (x->binary) {
            size_t k;
            ag_out(g, " | ");
            for (k = 3; k < number; k++) ag_outn(g, " ", 1);
            ag_out(g, "Bin");
            if (add || del) ag_out(g, " %s%L%s -> %s%L%s bytes", paint(s, "\033[31m"), (uint64_t)del, paint(s, "\033[m"), paint(s, "\033[32m"), (uint64_t)add, paint(s, "\033[m"));
            ag_out(g, "\n");
            continue;
        }
        ag_out(g, " | ");
        for (w = digits(add + del); w < number; w++) ag_outn(g, " ", 1);
        ag_out(g, add + del ? "%L " : "%L", (uint64_t)(add + del));
        if (graph <= most) {
            size_t all = scaled(add + del, graph, most);
            if (all < 2 && add && del) all = 2;
            if (add < del) add = scaled(add, graph, most), del = all - add;
            else del = scaled(del, graph, most), add = all - del;
        }
        repeat(g, s, "\033[32m", '+', add), repeat(g, s, "\033[31m", '-', del);
        ag_out(g, "\n");
    }
    print_totals(g, c);
}

static void print_summary(agit *g, const ag_changes *c) {
    size_t i;
    for (i = 0; i < c->n; i++) {
        const ag_change *x = &c->a[i];
        const char *path = ag_quoted(g, x->path);
        if (x->status == 'A') ag_out(g, " create mode %06o %s\n", (unsigned)x->mode, path);
        else if (x->status == 'D') ag_out(g, " delete mode %06o %s\n", (unsigned)x->old_mode, path);
        else {
            if (x->status == 'R') ag_out(g, " rename %s (%d%%)\n", rename_name(g, x->old_path, x->path), x->score);
            if (x->status != 'U' && x->mode != x->old_mode) {
                ag_out(g, " mode change %06o => %06o", (unsigned)x->old_mode, (unsigned)x->mode);
                ag_out(g, x->status == 'R' ? "\n" : " %s\n", path);
            }
        }
    }
}

void ag_diff_print(agit *g, ag_changes *c, const ag_dopt *o, ag_ignore *ig, const ag_index *ix) {
    shown s;
    size_t i;
    int above = 0;
    s.color = ag_color(g, "color.diff", o->color);
    if (o->stat || o->numstat || o->shortstat) ag_diff_count(g, c, ig, ix);
    for (i = 0; i < c->n && (o->name_only || o->name_status || o->raw); i++) {
        const ag_change *x = &c->a[i];
        const char end = (char)(o->raw_z ? 0 : '\n'), tab = (char)(o->raw_z ? 0 : '\t');
        if (o->raw) ag_out(g, ":%06o %06o %a %a ", (unsigned)x->old_mode, (unsigned)x->mode, &x->old_id, &x->id);
        if (o->name_status || o->raw) {
            ag_out(g, x->status == 'R' ? "%c%03d%c" : "%c", x->status, x->score, tab);
            if (x->status != 'R') ag_outn(g, &tab, 1);
            else ag_out(g, "%s%c", o->raw_z ? x->old_path : ag_quoted(g, x->old_path), tab);
        }
        ag_out(g, "%s%c", o->raw_z ? x->path : ag_quoted(g, x->path), end);
        above = 1;
    }
    for (i = 0; i < c->n && o->numstat; i++) {
        const ag_change *x = &c->a[i];
        if (x->status == 'U') continue;
        if (x->binary) ag_out(g, "-\t-\t");
        else ag_out(g, "%L\t%L\t", (uint64_t)x->added, (uint64_t)x->deleted);
        if (o->raw_z) ag_out(g, x->old_path ? "%c%s%c%s%c" : "", 0, x->old_path, 0, x->path, 0);
        if (!o->raw_z) ag_out(g, "%s\n", x->old_path ? rename_name(g, x->old_path, x->path) : ag_quoted(g, x->path));
        else if (!x->old_path) ag_out(g, "%s%c", x->path, 0);
        above = 1;
    }
    if (o->stat) print_stat(g, c, &s), above = c->n != 0;
    if (o->shortstat && c->n) print_totals(g, c), above = 1;
    if (o->summary) print_summary(g, c), above |= c->n != 0;
    if (!o->patch) return;
    if (above) ag_out(g, "\n");
    for (i = 0; i < c->n; i++) {
        ag_tick(g);
        print_patch(g, &c->a[i], o, &s, ig, ix);
    }
}

void ag_diff_json(agit *g, const ag_changes *c) {
    size_t i;
    ag_out(g, "[");
    for (i = 0; i < c->n; i++) {
        const ag_change *x = &c->a[i];
        ag_out(g, &",{\"status\":\"%c\",\"path\":%j"[!i], x->status, x->path);
        if (x->old_path) ag_out(g, ",\"old_path\":%j,\"similarity\":%d", x->old_path, x->score);
        if (x->old_mode) ag_out(g, ",\"old_mode\":\"%06o\"", (unsigned)x->old_mode);
        if (x->mode) ag_out(g, ",\"mode\":\"%06o\"", (unsigned)x->mode);
        if (x->binary) ag_out(g, ",\"binary\":true,\"old_size\":%L,\"size\":%L", (uint64_t)x->deleted, (uint64_t)x->added);
        else ag_out(g, ",\"added\":%L,\"deleted\":%L", (uint64_t)x->added, (uint64_t)x->deleted);
        ag_out(g, "}");
    }
    ag_out(g, "]");
}

/* ------------------------------------------------------------------ for programs that link the library */

static void collect(agit *g, void *ctx, char kind, const char *p, size_t n) {
    ag_buf *b = (ag_buf *)ctx;
    if (kind == '@') ag_fmt(g, b, "@@ %S @@", p, n);
    else if (kind == 'f') ag_fmt(g, b, n ? " %S\n" : "%S\n", p, n);
    else ag_fmt(g, b, "%c%S\n", kind, p, n);
}

typedef struct request {
    const char *a, *b;
    size_t an, bn, n;
    int context;
    char *out;
} request;

static void make(agit *g, void *arg) {
    request *r = (request *)arg;
    ag_buf out = {0};
    size_t added, deleted;
    ag_diff_text(g, r->a, r->an, r->b, r->bn, r->context, collect, &out, &added, &deleted);
    r->n = out.n;
    r->out = (char *)ag_detach(ag_cstr(g, &out));
}

int agit_diff(const void *a, size_t an, const void *b, size_t bn, int context, char **out, size_t *out_n) {
    agit *g = 0;
    request r;
    int code;
    if ((!a && an) || (!b && bn) || !out || !out_n || context < 0) return AGIT_ERR_ARG;
    memset(&r, 0, sizeof r);
    r.a = an ? (const char *)a : "", r.an = an, r.b = bn ? (const char *)b : "", r.bn = bn, r.context = context;
    *out = 0, *out_n = 0;
    if ((code = agit_new(&g)) != AGIT_OK) return code;
    code = ag_try(g, make, &r, 1);
    agit_free(g);
    *out = r.out, *out_n = r.n;
    return code;
}
