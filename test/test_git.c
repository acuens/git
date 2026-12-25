/*
 * test_git.c - the library from inside: known answers, the public functions, hostile objects, packs,
 * indexes, names, configurations and servers, and every allocation and every write failing in turn.
 *
 *   test_git --work DIR [--share K/N] [PART...]
 *
 * DIR is emptied. Parts: all of them by default. With --share only every Nth part, and in the sweeps
 * every Nth failure, beginning with number K: N of them can run at the same time.
 *
 * Built with -DAGIT_TEST (./build.sh test unit does), which has the counters that make a call fail.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "agit_internal.h"

#include <stdio.h>
#include <stdlib.h>

/* ------------------------------------------------------------------ what the tests are made of */

static int checks, fails;
static const char *now_at = ""; /* what is being tested, for the message */
static int share, shares = 1, units;
static int check(int ok, const char *what, int line) {
    checks++;
    if (!ok) {
        fails++;
        printf("FAIL test_git.c:%d: %s [%s]\n", line, what, now_at);
        fflush(stdout);
        if (fails > 60) printf("too many failures\n"), exit(1);
    }
    return ok;
}
#define CHECK(x) check((x) != 0, #x, __LINE__)
#define CODE(want, x) code_is(want, x, #x, __LINE__)

static agit *U; /* for the files of the tests: nothing that it does is made to fail */
static const char *W;
#define P(...) ag_str(U, __VA_ARGS__)

static int code_is(int want, int got, const char *what, int line) {
    if (want != got) printf("     %d (%s) instead of %d (%s)\n", got, agit_strerror(got), want, agit_strerror(want));
    return check(want == got, what, line);
}

static void env(const char *name, const char *value) {
#if AG_WIN
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

typedef struct text { /* outside of every context: it must not count as something that was left behind */
    char *p;
    size_t n, cap;
} text;
static void add(text *t, const void *p, size_t n) {
    if (t->cap - t->n <= n) {
        t->cap = t->cap * 2 + n + 256;
        t->p = (char *)realloc(t->p, t->cap);
        if (!t->p) exit(3);
    }
    if (n) memcpy(t->p + t->n, p, n);
    t->p[t->n += n] = 0;
}
static void add_s(text *t, const char *s) { add(t, s, strlen(s)); }
static void add_32(text *t, uint32_t v) {
    const uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    add(t, b, 4);
}
static void add_sum(text *t) { /* the SHA-1 of what is there */
    agit_oid id;
    agit_sha1(t->p, t->n, &id);
    add(t, id.b, 20);
}
static void done(text *t) {
    free(t->p);
    memset(t, 0, sizeof *t);
}

static int collect(void *ctx, int fd, const void *p, size_t n) {
    (void)fd;
    if (ctx) add((text *)ctx, p, n);
    return 0;
}

/* a command as in a shell, with '' around words */
static int cmd(agit *g, text *out, const char *line) {
    char b[1024];
    const char *v[40];
    int n = 0;
    size_t i = 0;
    if (strlen(line) >= sizeof b) exit(3);
    memcpy(b, line, strlen(line) + 1);
    while (b[i]) {
        while (b[i] == ' ') i++;
        if (!b[i]) break;
        if (b[i] == '\'') {
            v[n++] = b + ++i;
            while (b[i] != '\'') i++;
        } else {
            v[n++] = b + i;
            while (b[i] && b[i] != ' ') i++;
        }
        if (b[i]) b[i++] = 0;
    }
    if (out) out->n = 0, add(out, "", 0);
    agit_set_output(g, collect, out);
    return agit_run(g, n, v);
}
/* in the directory dir, with a context of its own */
static int in(const char *dir, text *out, const char *line) {
    agit *g;
    int rc;
    if (agit_new(&g)) exit(3);
    rc = cmd(g, out, P("-C %s %s", dir, line));
    agit_free(g);
    return rc;
}
static int is(const char *dir, const char *line, const char *want) {
    text t = {0};
    const int rc = in(dir, &t, line);
    const int ok = !rc && !strcmp(t.p, want);
    if (!ok) printf("     %s: status %d\n%s", line, rc, t.p);
    done(&t);
    return ok;
}

static void put(const char *path, const void *p, size_t n) {
    FILE *f;
    ag_mkparents(U, path);
    ag_unlink(U, path);
    f = fopen(path, "wb");
    if (!f || fwrite(p, 1, n, f) != n || fclose(f)) printf("cannot write %s\n", path), exit(3);
}
static void puts_to(const char *path, const char *s) { put(path, s, strlen(s)); }
static int has(const char *path) {
    ag_stat st;
    return ag_lstat(U, path, &st) != AG_NONE;
}
static int holds(const char *path, const char *want) {
    char *s = ag_slurp(U, path, 1 << 20, 0);
    return s && !strcmp(s, want);
}

/* fn with a context of its own: the code of its failure */
static int run_in(const char *dir, void (*fn)(agit *g, void *arg), void *arg) {
    agit *g;
    int code;
    if (agit_new(&g)) exit(3);
    code = dir ? agit_open(g, dir) : 0;
    if (!code) code = ag_try(g, fn, arg, 1);
    agit_free(g);
    return code;
}

/* every file below dir */
typedef struct file {
    char *path, *p;
    size_t n;
    int kind, same; /* same: its name says what is in it */
} file;
typedef struct tree {
    file *a;
    size_t n, cap;
} tree;
static void walk(tree *t, const char *dir, int contents) {
    size_t n = 0, i;
    ag_name *a = ag_list(U, dir, &n);
    for (i = 0; i < n; i++) {
        file *f;
        AG_ROOM(U, t->a, t->n, t->cap, file);
        f = &t->a[t->n++];
        memset(f, 0, sizeof *f);
        f->path = P("%s/%s", dir, a[i].name), f->kind = a[i].kind;
        f->same = strstr(f->path, "/objects/") != 0;
        if (f->kind == AG_FILE && contents) f->p = ag_slurp(U, f->path, 1 << 28, &f->n);
        if (a[i].kind == AG_DIR) walk(t, f->path, contents);
    }
}

typedef struct state {
    const char *dir;
    const tree *was;
} state;
static void restore_in(agit *g, void *arg) { /* what is not as it was; the rest is not touched */
    const state *s = (const state *)arg;
    tree t = {0};
    size_t i, k;
    (void)g;
    walk(&t, s->dir, 0);
    for (i = t.n; i--;) { /* the insides of a directory come behind it */
        for (k = 0; k < s->was->n && strcmp(s->was->a[k].path, t.a[i].path); k++) {}
        if (k < s->was->n && s->was->a[k].kind == t.a[i].kind) continue;
        if (t.a[i].kind == AG_DIR) ag_rmtree(U, t.a[i].path);
        else ag_unlink(U, t.a[i].path);
    }
    for (i = 0; i < s->was->n; i++) {
        const file *f = &s->was->a[i];
        if (f->kind == AG_DIR) {
            if (!has(f->path)) ag_mkdirs(U, f->path);
        } else if (f->kind == AG_FILE) {
            size_t n = 0;
            char *p = f->same && has(f->path) ? 0 : ag_slurp(U, f->path, 1 << 28, &n);
            if ((!p && !(f->same && has(f->path))) || (p && (n != f->n || memcmp(p, f->p, n)))) put(f->path, f->p, f->n);
        }
    }
}
static void restore(const char *dir, const tree *was) {
    state s;
    s.dir = dir, s.was = was;
    if (ag_try(U, restore_in, &s, 1)) printf("%s\n", agit_error(U)), exit(3);
}

static void litter_in(agit *g, void *arg) {
    tree t = {0};
    size_t i;
    (void)g;
    walk(&t, (const char *)arg, 0);
    for (i = 0; i < t.n; i++) {
        const char *name = strrchr(t.a[i].path, '/') + 1;
        if (ag_ends(name, ".lock") || ag_starts(name, "tmp_") || strstr(name, ".tmp")) {
            printf("     left behind: %s\n", t.a[i].path);
            ag_fail(U, AGIT_ERR, "left behind");
        }
    }
}
/* no lock and no temporary file is left */
static int clean(const char *dir) { return !ag_try(U, litter_in, (void *)(uintptr_t)dir, 1); }

static const char *const REPO_CONFIG = "[user]\n\tname = A U Thor\n\temail = author@example.com\n[core]\n\tautocrlf = false\n";

static void fixture(const char *dir) { /* two branches, a tag, a tag object, a directory, a program, files to be committed */
    text many = {0};
    int i;
    for (i = 0; i < 400; i++) add_s(&many, P("line %d of a file that is long enough for a delta\n", i * 7919 % 1000));
    CHECK(!in(W, 0, P("init -b main %s", dir)));
    put(P("%s/many.txt", dir), many.p, many.n);
    puts_to(P("%s/a.txt", dir), "one\ntwo\nthree\n");
    puts_to(P("%s/src/main.c", dir), "int main(void) { return 0; }\n");
    puts_to(P("%s/src/deep/er/x", dir), "x\n");
    puts_to(P("%s/run.sh", dir), "#!/bin/sh\necho run\n");
    puts_to(P("%s/.gitignore", dir), "*.o\n/out/\n");
    CHECK(!in(dir, 0, "add -A") && !in(dir, 0, "add --chmod=+x run.sh") && !in(dir, 0, "commit -m first"));
    CHECK(!in(dir, 0, "tag v1") && !in(dir, 0, "branch side"));
    add_s(&many, "one more line\n");
    put(P("%s/many.txt", dir), many.p, many.n);
    puts_to(P("%s/a.txt", dir), "one\n2\nthree\n");
    CHECK(!in(dir, 0, "commit -a -m 'second one'") && !in(dir, 0, "tag -a v2 -m 'the second'"));
    CHECK(!in(dir, 0, "switch side"));
    puts_to(P("%s/side.txt", dir), "side\n");
    ag_unlink(U, P("%s/src/deep/er/x", dir));
    CHECK(!in(dir, 0, "add -A") && !in(dir, 0, "commit -m 'on the side'") && !in(dir, 0, "switch main"));
    done(&many);
}

/* ------------------------------------------------------------------ what needs no repository */

static void basics(void) {
    static const struct {
        const char *text;
        size_t times;
        const char *hex;
    } sums[] = {{"", 1, "da39a3ee5e6b4b0d3255bfef95601890afd80709"},
                {"abc", 1, "a9993e364706816aba3e25717850c26c9cd0d89d"},
                {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 1, "84983e441c3bd26ebaae4aa1f95129e5e54670f1"},
                {"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 10000, "34aa973cd4c4daa4f61eeb2bdbad27316534016f"}};
    static const char *const good[] = {"refs/heads/main", "refs/heads/a/b", "refs/tags/v1.0", "refs/heads/a@b", "refs/heads/@", "refs/heads/\346\226\207", "refs/x", 0};
    static const char *const wrong[] = {"", "HEAD", "refs/../HEAD", "../HEAD", "refs/heads/a..b", "refs/heads/@{", "refs/heads/a@{1}", "refs/heads/.a", "refs/heads/a.", "refs/heads/a.lock", "refs/heads/a.lock/b", "refs/heads/a/.b",
                                        "refs/heads/a b", "refs/heads/a~1", "refs/heads/a^", "refs/heads/a:b", "refs/heads/a?", "refs/heads/a*", "refs/heads/[a", "refs/heads/a\\b", "/refs/heads/a", "refs/heads/a/", "refs//a",
                                        "refs/heads/a\001", "refs/heads/a\177", "@", "refs/heads/a\n", 0};
    static const char *const paths[] = {"a", "a/b", ".gitignore", ".github/x", "a/.gitmodules", "git", "a.git", "GIT~10", "\346\226\207/\345\255\227", "a b", "com", "console", 0};
    static const char *const evil[] = {"", "/", "/a", "a/", "a//b", ".", "..", "../a", "a/..", "a/../b", "a/.", "./a", ".git", ".git/config", "a/.git", "a/.GIT/x", ".Git", ".git.", ".git ", ".git. .", ".git/", ".git::$INDEX_ALLOCATION",
                                       ".git:x", "GIT~1", "git~1/x", "a\\b", "..\\a", ".git\\config", "C:a", "C:/a", "a:b", "con", "NUL", "aux.txt", "a/com1", "lpt9.x", ".g\342\200\214it", "a/.g\342\200\214it/b", 0};
    agit_sha1_state s;
    agit_oid id, x;
    char hex[41], *d;
    size_t i, k, n;
    now_at = "basics";
    CHECK(!strcmp(agit_version(), AGIT_VERSION));
    for (i = 0; i < AG_COUNT(sums); i++) {
        agit_sha1_init(&s);
        for (k = 0; k < sums[i].times; k++) agit_sha1_update(&s, sums[i].text, strlen(sums[i].text));
        agit_sha1_final(&s, &id);
        agit_oid_text(&id, hex);
        CHECK(!strcmp(hex, sums[i].hex));
        CHECK(!agit_oid_parse(hex, &x) && ag_oid_eq(&x, &id));
    }
    for (i = 0; i < 300; i++) { /* every length around the blocks, in two pieces */
        uint8_t b[300];
        memset(b, (int)i, sizeof b);
        agit_sha1(b, i, &id);
        agit_sha1_init(&s);
        agit_sha1_update(&s, b, i / 3), agit_sha1_update(&s, b, i - i / 3);
        agit_sha1_final(&s, &x);
        if (!ag_oid_eq(&x, &id)) CHECK(!"the same in two pieces");
    }
    CHECK(!agit_hash_object(AGIT_TREE, "", 0, &id));
    agit_oid_text(&id, hex);
    CHECK(!strcmp(hex, "4b825dc642cb6eb9a060e54bf8d69288fbee4904"));
    CHECK(agit_hash_object(9, "", 0, &id) == AGIT_ERR_ARG && agit_hash_object(AGIT_BLOB, 0, 1, &id) == AGIT_ERR_ARG);
    CHECK(agit_oid_parse("4b825dc642cb6eb9a060e54bf8d69288fbee490", &id) == AGIT_ERR_ARG);
    CHECK(agit_oid_parse("4b825dc642cb6eb9a060e54bf8d69288fbee49040", &id) == AGIT_ERR_ARG);
    CHECK(agit_oid_parse("4b825dc642cb6eb9a060e54bf8d69288fbee490g", &id) == AGIT_ERR_ARG);
    CHECK(agit_oid_parse(0, &id) == AGIT_ERR_ARG);
    for (i = 0; good[i]; i++) now_at = good[i], CODE(0, agit_check_ref(good[i], 0));
    for (i = 0; wrong[i]; i++) now_at = wrong[i], CODE(AGIT_ERR_ARG, agit_check_ref(wrong[i], 0));
    now_at = "basics";
    CHECK(!agit_check_ref("HEAD", 1) && agit_check_ref("a..b", 1) && agit_check_ref("@", 1) && agit_check_ref(0, 1));
    for (i = 0; paths[i]; i++) now_at = paths[i], CODE(0, agit_check_path(paths[i]));
    for (i = 0; evil[i]; i++) now_at = evil[i], CODE(AGIT_ERR_SECURITY, agit_check_path(evil[i]));
    now_at = "basics";
    CODE(AGIT_ERR_SECURITY, agit_check_path(0));
    CHECK(!agit_diff("a\nb\nc\n", 6, "a\nc\nd", 5, 1, &d, &n) && !strcmp(d, "@@ -1,3 +1,3 @@\n a\n-b\n c\n+d\n\\ No newline at end of file\n") && strlen(d) == n);
    agit_release(d);
    CHECK(!agit_diff("a", 1, "a", 1, 3, &d, &n) && !n && !*d);
    agit_release(d);
    CHECK(agit_diff(0, 1, "a", 1, 3, &d, &n) == AGIT_ERR_ARG && agit_diff("a", 1, "a", 1, -1, &d, &n) == AGIT_ERR_ARG && agit_diff("a", 1, "a", 1, 3, 0, &n) == AGIT_ERR_ARG);
    CHECK(agit_selftest(0, 0) == 0);
    CHECK(*agit_strerror(-99) && *agit_strerror(0) && *agit_strerror(7));
    agit_release(0), agit_free(0);
}

/* random texts: what the hunks say must make one out of the other, and with few changes */
static void apply_and_compare(const char *a, size_t an, const char *b, size_t bn, const char *d, size_t *changed) {
    text t = {0};
    size_t at = 0;
    const char *p = d;
    *changed = 0;
    while (*p) {
        const char *e = strchr(p, '\n') + 1;
        if (*p == '@') {
            unsigned long from = strtoul(p + 4, 0, 10), count = 1;
            const char *q = strchr(p, ' ') + 1;
            if (strchr(q, ',') && strchr(q, ',') < strchr(q, ' ')) count = strtoul(strchr(q, ',') + 1, 0, 10);
            for (from -= count != 0; from; from--) { /* up to that line */
                const char *z = a, *l;
                unsigned long k = strtoul(p + 4, 0, 10) - (count != 0);
                for (l = z; k; k--) l = strchr(l, '\n') + 1;
                add(&t, a + at, (size_t)(l - a) - at), at = (size_t)(l - a);
                break;
            }
        } else if (*p != '\\') {
            const size_t n = (size_t)(e - p) - 1 - (*e == '\\');
            if (*p != '+') at += n;
            if (*p != '-') add(&t, p + 1, n);
            *changed += *p != ' ';
        }
        p = e;
    }
    add(&t, a + at, an - at);
    CHECK(t.n == bn && !memcmp(t.p, b, bn));
    done(&t);
}
static uint32_t seed = 1;
static uint32_t rnd(uint32_t n) {
    seed = seed * 1103515245u + 12345u;
    return (seed >> 8) % n;
}
static void diffs(void) {
    int round;
    now_at = "diffs";
    for (round = 0; round < 3000; round++) {
        text a = {0}, b = {0};
        const uint32_t letters = 1 + rnd(6), n = rnd(30);
        uint32_t i;
        size_t len, c1, c2;
        char *d;
        add(&a, "", 0), add(&b, "", 0);
        for (i = 0; i < n; i++) {
            const char c[3] = {(char)('a' + rnd(letters)), '\n', 0};
            const uint32_t what = rnd(6);
            if (what != 0) add_s(&a, c);
            if (what != 1) add_s(&b, c);
        }
        if (a.n && !rnd(4)) a.p[--a.n] = 0;
        if (b.n && !rnd(4)) b.p[--b.n] = 0;
        CHECK(!agit_diff(a.p, a.n, b.p, b.n, (int)rnd(4), &d, &len) && strlen(d) == len);
        apply_and_compare(a.p, a.n, b.p, b.n, d, &c1);
        agit_release(d);
        CHECK(!agit_diff(b.p, b.n, a.p, a.n, 0, &d, &len));
        apply_and_compare(b.p, b.n, a.p, a.n, d, &c2);
        CHECK(c1 == c2); /* the shortest one is as long in both directions */
        agit_release(d);
        done(&a), done(&b);
    }
}

/* deltas between random and changed texts, back to what they were made of */
static void deltas_in(agit *g, void *arg) {
    int round;
    (void)arg;
    for (round = 0; round < 400; round++) {
        text a = {0}, b = {0};
        size_t i, n = rnd(5000), dn, bn;
        uint8_t *d, *back;
        add(&a, "", 0);
        for (i = 0; i < n; i++) {
            const char c = (char)rnd(1 + (uint32_t)round % 200);
            add(&a, &c, 1);
        }
        for (i = 0; i < n;) { /* pieces of it, with something between */
            const size_t want = (size_t)rnd(900) + 1, k = AG_MIN(n - i, want);
            const char c = (char)rnd(256);
            if (rnd(4)) add(&b, a.p + i, k);
            if (!rnd(3)) add(&b, &c, 1);
            i += k;
        }
        add(&b, "", 0);
        d = ag_delta_make(g, (const uint8_t *)a.p, a.n, (const uint8_t *)b.p, b.n, b.n + 100, &dn);
        if (d) {
            back = ag_delta_apply(g, (const uint8_t *)a.p, a.n, d, dn, &bn);
            CHECK(bn == b.n && !memcmp(back, b.p, bn));
            for (i = 0; i < 20 && dn; i++) { /* damaged ones: an error or another result, within bounds */
                d[rnd((uint32_t)dn)] ^= (uint8_t)(1u << rnd(8));
                (void)rnd(3);
            }
        }
        done(&a), done(&b);
    }
}
static void bad_delta(agit *g, void *arg) {
    const text *t = (const text *)arg;
    size_t n;
    ag_delta_apply(g, (const uint8_t *)"0123456789", 10, (const uint8_t *)t->p, t->n, &n);
}
static void deltas(void) {
    static const struct {
        const char *p;
        size_t n;
        int code;
    } t[] = {{"\12\12\220\12", 4, 0},          /* all of it */
             {"\12\12\220\13", 4, -4},         /* one byte too many */
             {"\12\12\221\1\12", 5, -4},       /* the same, from 1 */
             {"\12\3\3abc", 6, 0},             /* new bytes */
             {"\12\3\4abc", 6, -4},            /* fewer than announced */
             {"\12\3\2ab", 5, -4},             /* the result is too short */
             {"\12\2\3abc", 6, -4},            /* too long */
             {"\12\3\0", 3, -4},               /* the reserved instruction */
             {"\13\12\220\12", 4, -4},         /* for another base */
             {"\12", 1, -4},                   /* no size */
             {"\12\12\220", 3, -4},            /* no length */
             {"\12\12\217\1\1", 5, -4},        /* no offset */
             {"\377\377\377\377\377\377\377\377\377\377\377\1\1", 13, -4}, /* a size of 77 bits */
             {"\12\377\377\377\377\177\1a", 8, -5},                        /* a result of 32 GiB */
             {"", 0, -4}};
    size_t i;
    now_at = "deltas";
    CHECK(!ag_try(U, deltas_in, 0, 1));
    for (i = 0; i < AG_COUNT(t); i++) {
        text x = {0};
        add(&x, t[i].p, t[i].n);
        now_at = P("delta %u", (unsigned)i);
        CODE(t[i].code, run_in(0, bad_delta, &x));
        done(&x);
    }
    seed = 7;
    for (i = 0; i < 4000; i++) { /* noise */
        text x = {0};
        size_t k, n = rnd(12);
        int code;
        add(&x, "\12\12", 2);
        for (k = 0; k < n; k++) {
            const char c = (char)(rnd(3) ? rnd(256) : rnd(12));
            add(&x, &c, 1);
        }
        code = ag_try(U, bad_delta, &x, 1);
        if (code && code != AGIT_ERR_CORRUPT && code != AGIT_ERR_LIMIT) CHECK(!"a delta of noise is damaged");
        done(&x);
    }
}

/* ------------------------------------------------------------------ the public functions */

typedef struct seen {
    text t;
    int stop;
} seen;
static int each(void *ctx, const char *name, const agit_oid *id) {
    seen *s = (seen *)ctx;
    (void)id;
    add_s(&s->t, name), add_s(&s->t, " ");
    return s->stop && --s->stop == 0 ? 42 : 0;
}
static int refuse_output(void *ctx, int fd, const void *p, size_t n) { return (void)ctx, (void)fd, (void)p, (void)n, 1; }
static int cancel_output(void *ctx, int fd, const void *p, size_t n) { /* with the first piece that is written */
    (void)fd, (void)p, (void)n;
    agit_cancel((agit *)ctx);
    return 0;
}
static int give(void *ctx, void *buf, size_t cap, size_t *n) {
    text *t = (text *)ctx;
    *n = AG_MIN(cap, AG_MIN(t->n - t->cap, 7)); /* cap: how much was read */
    memcpy(buf, t->p + t->cap, *n);
    t->cap += *n;
    return 0;
}

static void api(void) {
    static const char commit[] = "tree 4b825dc642cb6eb9a060e54bf8d69288fbee4904\nauthor A <a@b> 1 +0000\ncommitter A <a@b> 1 +0000\n\nm\n";
    const char *dir = P("%s/api", W), *v[] = {"cat-file", "-t", "HEAD"};
    agit_oid blob, c1, c2, zero, id, tree;
    agit *g = 0, *h = 0;
    uint8_t *p;
    size_t n;
    int type;
    char *s;
    text out = {0}, input = {0};
    seen names;
    now_at = "api";
    memset(&names, 0, sizeof names), memset(&zero, 0, sizeof zero);
    CHECK(agit_new(0) == AGIT_ERR_ARG && !agit_new(&g));
    CHECK(!*agit_git_dir(g) && !*agit_work_tree(g) && !*agit_error(g));
    CODE(AGIT_ERR_ARG, agit_write(g, AGIT_BLOB, "x", 1, &blob));
    CHECK(!strcmp(agit_error(g), "no repository is open"));
    CHECK(agit_exists(g, &zero) == 0 && agit_ref_each(g, "", each, &names) == AGIT_ERR_ARG && agit_exists(0, 0) == 0 && agit_open(0, 0) == AGIT_ERR_ARG);
    ag_mkdirs(U, dir);
    CODE(AGIT_ERR_NOTFOUND, agit_open(g, P("%s/none", dir)));
    CODE(0, agit_init(g, dir, "trunk", 0));
    CHECK(ag_ends(agit_git_dir(g), "/api/.git") && ag_ends(agit_work_tree(g), "/api") && holds(P("%s/.git/HEAD", dir), "ref: refs/heads/trunk\n"));
    CODE(AGIT_ERR_ARG, agit_init(g, P("%s/other", dir), "a..b", 0));
    CHECK(!has(P("%s/other", dir)));
    CODE(0, agit_open(g, dir));
    CODE(0, agit_write(g, AGIT_BLOB, "hello\n", 6, &blob));
    CHECK(agit_exists(g, &blob) && !agit_exists(g, &zero));
    CODE(0, agit_read(g, &blob, &type, &p, &n));
    CHECK(type == AGIT_BLOB && n == 6 && !memcmp(p, "hello\n", 7));
    agit_release(p);
    CODE(AGIT_ERR_NOTFOUND, agit_read(g, &zero, &type, &p, &n));
    CHECK(!p && !n && strstr(agit_error(g), "is missing"));
    CODE(AGIT_ERR_CORRUPT, agit_write(g, AGIT_TREE, "nonsense", 8, &tree));
    CODE(AGIT_ERR_CORRUPT, agit_write(g, AGIT_COMMIT, "nonsense", 8, &tree));
    CODE(AGIT_ERR_CORRUPT, agit_write(g, AGIT_TAG, "nonsense", 8, &tree));
    CODE(AGIT_ERR_ARG, agit_write(g, 5, "nonsense", 8, &tree));
    CODE(0, agit_write(g, AGIT_TREE, "", 0, &tree));
    CODE(0, agit_write(g, AGIT_COMMIT, commit, sizeof commit - 1, &c1));
    CODE(0, agit_write(g, AGIT_COMMIT, P("%Sparent %H\n%s", commit, (size_t)46, &c1, commit + 46), sizeof commit - 1 + 48, &c2));
    /* refs */
    CODE(AGIT_ERR_NOTFOUND, agit_ref_read(g, "HEAD", &id));
    CODE(0, agit_ref_update(g, "HEAD", &c1, &zero, "first"));
    CODE(AGIT_ERR_EXISTS, agit_ref_update(g, "refs/heads/trunk", &c2, &zero, 0));
    CODE(AGIT_ERR_CONFLICT, agit_ref_update(g, "refs/heads/trunk", &c2, &c2, 0));
    CODE(0, agit_ref_update(g, "refs/heads/trunk", &c2, &c1, "second"));
    CHECK(!agit_ref_read(g, "HEAD", &id) && ag_oid_eq(&id, &c2));
    CODE(AGIT_ERR_ARG, agit_ref_update(g, "refs/heads/../x", &c1, 0, 0));
    CODE(AGIT_ERR_CONFLICT, agit_ref_update(g, "refs/heads/trunk/x", &c1, 0, 0));
    CODE(AGIT_ERR_NOTFOUND, agit_ref_update(g, "refs/heads/x", &zero, 0, 0));
    CODE(0, agit_ref_update(g, "refs/tags/t", &c1, 0, 0));
    CODE(0, agit_ref_update(g, "refs/tags/u", &c1, 0, 0));
    CODE(0, agit_ref_each(g, "", each, &names));
    CHECK(!strcmp(names.t.p, "refs/heads/trunk refs/tags/t refs/tags/u "));
    names.t.n = 0, names.stop = 1;
    CODE(42, agit_ref_each(g, "refs/tags/", each, &names));
    CHECK(!strcmp(names.t.p, "refs/tags/t "));
    CODE(AGIT_ERR_CONFLICT, agit_ref_delete(g, "refs/tags/t", &c2));
    CODE(0, agit_ref_delete(g, "refs/tags/t", &c1));
    CODE(AGIT_ERR_NOTFOUND, agit_ref_delete(g, "refs/tags/t", 0));
    /* revisions */
    CHECK(!agit_rev_parse(g, "HEAD~1", &id) && ag_oid_eq(&id, &c1));
    CHECK(!agit_rev_parse(g, "trunk^{tree}", &id) && ag_oid_eq(&id, &tree));
    CHECK(!agit_rev_parse(g, "HEAD@{1}", &id) && ag_oid_eq(&id, &c1));
    CHECK(!agit_rev_parse(g, P("%a", &c2), &id) && ag_oid_eq(&id, &c2));
    CODE(AGIT_ERR_NOTFOUND, agit_rev_parse(g, "HEAD~2", &id));
    CODE(AGIT_ERR_NOTFOUND, agit_rev_parse(g, "nothing", &id));
    CHECK(agit_rev_parse(g, "^{", &id) < 0 && agit_rev_parse(g, "HEAD^{x", &id) < 0 && agit_rev_parse(g, "HEAD~99999999999999999999", &id) < 0 && agit_rev_parse(g, "", &id) < 0);
    /* configuration */
    CODE(AGIT_ERR_NOTFOUND, agit_config_get(g, "a.b", &s));
    CODE(AGIT_ERR_ARG, agit_config_get(g, "ab", &s));
    CHECK(!cmd(g, 0, "config sub.Some.Key 'a value'") && !agit_config_get(g, "SUB.Some.kEY", &s) && !strcmp(s, "a value"));
    agit_release(s);
    /* commands in the repository that is open; it stays open, and paths begin at its root */
    CHECK(!cmd(g, &out, "rev-parse HEAD~0") && !strcmp(out.p, P("%H\n", &c2)));
    puts_to(P("%s/f/g", dir), "g\n");
    CHECK(!cmd(g, &out, "add f/g") && !cmd(g, &out, "status --porcelain") && !strcmp(out.p, "A  f/g\n") && *agit_git_dir(g));
    CHECK(cmd(g, &out, "nonsense") == 2 && strstr(out.p, "nonsense") && *agit_error(g) && cmd(g, 0, "") == 2 && cmd(g, 0, "status --nonsense") == 2);
    CHECK(cmd(g, &out, "--json cat-file -p none") == 1 && strstr(out.p, "\"ok\":false") && strstr(out.p, "\"code\":-8") && strchr(out.p, '\n') == out.p + out.n - 1);
    CHECK(agit_run(g, 3, v) == 0 && agit_run(g, -1, v) == 2 && agit_run(g, 1, 0) == 2 && agit_run(0, 3, v) == 2);
    add_s(&input, "hello\n"), input.cap = 0;
    agit_set_input(g, give, &input);
    CHECK(!cmd(g, &out, "hash-object --stdin") && !strcmp(out.p, "ce013625030ba8dba906f756967f9e9ca394464a\n"));
    agit_set_output(g, refuse_output, 0);
    CHECK(agit_run(g, 3, v) == 1);
    agit_set_output(g, cancel_output, g);
    fixture(P("%s/long", dir));
    CODE(0, agit_open(g, P("%s/long", dir)));
    v[0] = "log", v[1] = "-p", v[2] = "-U999";
    CHECK(agit_run(g, 3, v) == 1 && !strcmp(agit_error(g), "interrupted"));
    CHECK(!cmd(g, &out, "log -p -U999") && out.n > 40000); /* it holds for one command */
    agit_cancel(g); /* nothing runs: nothing happens */
    CODE(0, agit_open(g, dir));
    CODE(0, agit_read(g, &blob, &type, &p, &n));
    agit_release(p);
    /* two at once */
    CHECK(!agit_new(&h) && !agit_open(h, P("%s/f", dir)) && !strcmp(agit_git_dir(h), agit_git_dir(g)));
    CODE(0, agit_write(h, AGIT_BLOB, "other\n", 6, &id));
    CHECK(agit_exists(g, &id));
    CODE(0, agit_init(h, P("%s/bare.git", dir), 0, 1));
    CHECK(!*agit_work_tree(h) && ag_ends(agit_git_dir(h), "/bare.git") && !agit_exists(h, &id));
    agit_free(h), agit_free(g);
    done(&out), done(&names.t), free(input.p);
}

/* ------------------------------------------------------------------ packs made by hand */

static void zip_in(agit *g, void *arg) {
    text *const *t = (text *const *)arg; /* what, to where */
    ag_buf b = {0};
    ag_deflate(g, 0, 0, t[0]->p, t[0]->n, &b);
    add(t[1], b.p, b.n);
}
static void zip(text *out, const void *p, size_t n) {
    text in_ = {0}, *t[2];
    add(&in_, p, n);
    t[0] = &in_, t[1] = out;
    if (ag_try(U, zip_in, t, 1)) exit(3);
    done(&in_);
}

typedef struct pack {
    text t;
    uint32_t n;
    uint32_t at[300], crc[300];
    agit_oid id[300];
} pack;
static void pack_begin(pack *k, uint32_t count) {
    memset(k, 0, sizeof *k);
    add(&k->t, "PACK", 4), add_32(&k->t, 2), add_32(&k->t, count);
}
static void entry(pack *k, int type, uint64_t size, const void *extra, size_t extra_n) {
    uint8_t c = (uint8_t)(type << 4 | (int)(size & 15));
    k->at[k->n++] = (uint32_t)k->t.n;
    for (size >>= 4; size; size >>= 7) {
        c |= 0x80, add(&k->t, &c, 1);
        c = (uint8_t)(size & 127);
    }
    add(&k->t, &c, 1);
    add(&k->t, extra, extra_n);
}
static void object(pack *k, int type, const void *p, size_t n) {
    agit_hash_object(type, p, n, &k->id[k->n]);
    entry(k, type, n, 0, 0);
    zip(&k->t, p, n);
}
static size_t back(uint8_t *b, uint64_t d) { /* the distance of an OFS_DELTA */
    uint8_t r[12];
    size_t n = 0, i;
    r[n++] = (uint8_t)(d & 127);
    while (d >>= 7) r[n++] = (uint8_t)(128 | (--d & 127));
    for (i = 0; i < n; i++) b[i] = r[n - 1 - i];
    return n;
}
static void ofs(pack *k, uint64_t distance, const void *delta, size_t n) {
    uint8_t b[12];
    entry(k, 6, n, b, back(b, distance));
    zip(&k->t, delta, n);
}
static void ref(pack *k, const agit_oid *base, const void *delta, size_t n) {
    entry(k, 7, n, base->b, 20);
    zip(&k->t, delta, n);
}
static void pack_end(pack *k) { /* and the CRC-32 of every entry, for an index */
    uint32_t i, j, c, at;
    for (i = 0; i < k->n; i++) {
        for (c = 0xffffffff, at = k->at[i]; at < (i + 1 < k->n ? k->at[i + 1] : k->t.n); at++)
            for (c ^= (uint8_t)k->t.p[at], j = 0; j < 8; j++) c = c & 1 ? c >> 1 ^ 0xedb88320 : c >> 1;
        k->crc[i] = ~c;
    }
    add_sum(&k->t);
}

static int add_pack(const char *dir, const void *p, size_t n) {
    agit *g;
    agit_oid name;
    int code;
    if (agit_new(&g) || agit_open(g, dir)) exit(3);
    code = agit_add_pack(g, p, n, &name);
    agit_free(g);
    CHECK(clean(P("%s/.git", dir)));
    return code;
}

/* an .idx that says what the test wants it to */
static void make_idx(text *t, const pack *k, const uint32_t *offsets) {
    uint32_t order[300], i, j, c;
    t->n = 0;
    for (i = 0; i < k->n; i++) order[i] = i;
    for (i = 0; i < k->n; i++)
        for (j = i + 1; j < k->n; j++)
            if (ag_oid_cmp(&k->id[order[i]], &k->id[order[j]]) > 0) c = order[i], order[i] = order[j], order[j] = c;
    add(t, "\377tOc\0\0\0\2", 8);
    for (c = 0; c < 256; c++) {
        for (i = j = 0; i < k->n; i++) j += k->id[i].b[0] <= c;
        add_32(t, j);
    }
    for (i = 0; i < k->n; i++) add(t, k->id[order[i]].b, 20);
    for (i = 0; i < k->n; i++) add_32(t, k->crc[order[i]]);
    for (i = 0; i < k->n; i++) add_32(t, offsets ? offsets[order[i]] : k->at[order[i]]);
    add(t, k->t.p + k->t.n - 20, 20);
    add_sum(t);
}
static void install(const char *dir, const pack *k, const text *idx) {
    const char *name = P("%s/.git/objects/pack/pack-1111111111111111111111111111111111111111", dir);
    put(P("%s.pack", name), k->t.p, k->t.n);
    put(P("%s.idx", name), idx->p, idx->n);
}
static int read_one(const char *dir, const agit_oid *id) {
    agit *g;
    uint8_t *p;
    size_t n;
    int type, code;
    if (agit_new(&g) || agit_open(g, dir)) exit(3);
    code = agit_read(g, id, &type, &p, &n);
    agit_release(p);
    agit_free(g);
    return code;
}

static void packs(void) {
    static const char base[] = "the quick brown fox jumps over the lazy dog\n";
    static const char delta[] = "\54\55\220\54\1!"; /* all of base (44 bytes) and '!' */
    static const char same[] = "\54\54\220\54";
    const char *dir = P("%s/packs", W);
    pack k;
    agit_oid id, other;
    text idx = {0};
    uint32_t off[300];
    int i;
    size_t n;
    now_at = "packs";
    CHECK(!in(W, 0, P("init %s", dir)));
    /* good ones */
    pack_begin(&k, 0), pack_end(&k);
    CODE(0, add_pack(dir, k.t.p, k.t.n));
    done(&k.t);
    pack_begin(&k, 3);
    object(&k, AGIT_BLOB, base, 44);
    agit_hash_object(AGIT_BLOB, "the quick brown fox jumps over the lazy dog\n!", 45, &id);
    ofs(&k, k.t.n - 12, delta, 6);
    agit_hash_object(AGIT_BLOB, "other\n", 6, &other);
    object(&k, AGIT_BLOB, "other\n", 6);
    pack_end(&k);
    CODE(0, add_pack(dir, k.t.p, k.t.n));
    CODE(0, read_one(dir, &id));
    CODE(0, read_one(dir, &other));
    CHECK(!in(dir, 0, "fsck --strict"));
    /* every byte of it damaged, with the checksum of the damaged pack: an error or, where it does not matter, none */
    for (n = 0; n < k.t.n - 20; n++) {
        text x = {0};
        int code;
        add(&x, k.t.p, k.t.n - 20);
        x.p[n] ^= (char)(1 << (n % 8));
        add_sum(&x);
        now_at = P("byte %L of a pack changed", (uint64_t)n);
        code = add_pack(dir, x.p, x.n);
        CHECK(code <= 0 && code != AGIT_ERR_IO && code != AGIT_ERR);
        CHECK(code < 0 || n >= 12); /* the header is always looked at */
        done(&x);
    }
    for (n = 0; n < k.t.n; n++) { /* and every length */
        now_at = P("a pack cut at %L", (uint64_t)n);
        CODE(AGIT_ERR_CORRUPT, add_pack(dir, k.t.p, n));
        if (n >= 12 && n % 3 == 0) {
            text x = {0};
            add(&x, k.t.p, n), add_sum(&x);
            CODE(n == k.t.n - 20 ? 0 : AGIT_ERR_CORRUPT, add_pack(dir, x.p, x.n));
            done(&x);
        }
    }
    done(&k.t);

    now_at = "thin";
    pack_begin(&k, 1);
    ref(&k, &id, "\55\56\220\55\1?", 6); /* the base is in another pack */
    agit_hash_object(AGIT_BLOB, "the quick brown fox jumps over the lazy dog\n!?", 46, &other);
    pack_end(&k);
    CODE(0, add_pack(dir, k.t.p, k.t.n));
    CODE(0, read_one(dir, &other));
    done(&k.t);
    now_at = "a base that is nowhere";
    pack_begin(&k, 1);
    memset(&other, 0x77, sizeof other);
    ref(&k, &other, delta, 6);
    pack_end(&k);
    CODE(AGIT_ERR_CORRUPT, add_pack(dir, k.t.p, k.t.n));
    done(&k.t);
    now_at = "an unknown type";
    for (i = 0; i <= 5; i += 5) {
        pack_begin(&k, 1);
        entry(&k, i, 3, 0, 0);
        zip(&k.t, "abc", 3);
        pack_end(&k);
        CODE(AGIT_ERR_CORRUPT, add_pack(dir, k.t.p, k.t.n));
        done(&k.t);
    }
    now_at = "distances";
    for (i = 0; i < 6; i++) { /* itself, into the header, before the file, between two entries, far too much */
        static const uint64_t d[] = {0, 1, 1000, 60, (uint64_t)1 << 62, UINT64_MAX};
        pack_begin(&k, 2);
        object(&k, AGIT_BLOB, base, 44);
        ofs(&k, i == 1 ? k.t.n - 4 : d[i], same, 4);
        pack_end(&k);
        CODE(AGIT_ERR_CORRUPT, add_pack(dir, k.t.p, k.t.n));
        done(&k.t);
    }
    now_at = "sizes";
    pack_begin(&k, 1);
    entry(&k, AGIT_BLOB, 10, 0, 0), zip(&k.t, "abc", 3), pack_end(&k); /* less than announced */
    CODE(AGIT_ERR_CORRUPT, add_pack(dir, k.t.p, k.t.n));
    done(&k.t);
    pack_begin(&k, 1);
    entry(&k, AGIT_BLOB, 2, 0, 0), zip(&k.t, "abc", 3), pack_end(&k); /* more */
    CODE(AGIT_ERR_CORRUPT, add_pack(dir, k.t.p, k.t.n));
    done(&k.t);
    pack_begin(&k, 1);
    entry(&k, AGIT_BLOB, (uint64_t)AGIT_MAX_OBJECT_BYTES + 1, 0, 0), zip(&k.t, "abc", 3), pack_end(&k);
    CODE(AGIT_ERR_LIMIT, add_pack(dir, k.t.p, k.t.n));
    done(&k.t);
    pack_begin(&k, 1);
    entry(&k, AGIT_BLOB, UINT64_MAX, 0, 0), zip(&k.t, "abc", 3), pack_end(&k);
    CHECK(add_pack(dir, k.t.p, k.t.n) < 0);
    done(&k.t);
    { /* a bomb: 40 MB that say they are 100 bytes, and a delta on them */
        text big = {0}, zipped = {0};
        char *zeros = (char *)calloc(1, 1 << 20);
        for (i = 0; i < 40; i++) add(&big, zeros, 1 << 20);
        free(zeros);
        zip(&zipped, big.p, big.n);
        done(&big);
        pack_begin(&k, 1);
        entry(&k, AGIT_BLOB, 100, zipped.p, zipped.n), pack_end(&k);
        CODE(AGIT_ERR_CORRUPT, add_pack(dir, k.t.p, k.t.n));
        done(&k.t), done(&zipped);
    }
    now_at = "the number of objects";
    pack_begin(&k, 2), object(&k, AGIT_BLOB, base, 44), pack_end(&k);
    CODE(AGIT_ERR_CORRUPT, add_pack(dir, k.t.p, k.t.n));
    done(&k.t);
    pack_begin(&k, 1), object(&k, AGIT_BLOB, base, 44), object(&k, AGIT_BLOB, "x", 1), pack_end(&k);
    CODE(AGIT_ERR_CORRUPT, add_pack(dir, k.t.p, k.t.n));
    done(&k.t);
    pack_begin(&k, AGIT_MAX_PACK_OBJECTS + 1), object(&k, AGIT_BLOB, base, 44), pack_end(&k);
    CODE(AGIT_ERR_LIMIT, add_pack(dir, k.t.p, k.t.n));
    done(&k.t);
    pack_begin(&k, AGIT_MAX_PACK_OBJECTS), object(&k, AGIT_BLOB, base, 44), pack_end(&k); /* no memory for what is not there */
    CODE(AGIT_ERR_CORRUPT, add_pack(dir, k.t.p, k.t.n));
    done(&k.t);
    pack_begin(&k, 1), k.t.p[7] = 3, object(&k, AGIT_BLOB, base, 44), pack_end(&k);
    CODE(AGIT_ERR_UNSUPPORTED, add_pack(dir, k.t.p, k.t.n));
    done(&k.t);

    for (i = 127; i <= 129; i++) { /* deltas on deltas: 128 and one more */
        int j;
        now_at = P("%d deltas on each other", i);
        pack_begin(&k, (uint32_t)i + 1);
        object(&k, AGIT_BLOB, P("%d %s", i, base), 48);
        for (j = 1; j <= i; j++) {
            const char d[] = {48, 48, (char)0x90, 47, 1, (char)('0' + j % 70)};
            ofs(&k, k.t.n - k.at[k.n - 1], d, 6);
        }
        pack_end(&k);
        CODE(i > AGIT_MAX_DELTA_DEPTH ? AGIT_ERR_LIMIT : 0, add_pack(dir, k.t.p, k.t.n));
        /* the same from an index that nobody has checked */
        for (j = 0; j <= i; j++) memset(&k.id[j], j, 20);
        make_idx(&idx, &k, 0);
        install(dir, &k, &idx);
        CODE(i > AGIT_MAX_DELTA_DEPTH ? AGIT_ERR_LIMIT : 0, read_one(dir, &k.id[i]));
        CHECK(in(dir, 0, "fsck") == 1);
        done(&k.t);
    }

    now_at = "a ring of deltas";
    pack_begin(&k, 3);
    for (i = 0; i < 3; i++) memset(&k.id[i], 0x20 + i, 20);
    ref(&k, &k.id[1], same, 4), ref(&k, &k.id[2], same, 4), ref(&k, &k.id[0], same, 4);
    pack_end(&k);
    CODE(AGIT_ERR_CORRUPT, add_pack(dir, k.t.p, k.t.n));
    make_idx(&idx, &k, 0);
    install(dir, &k, &idx);
    for (i = 0; i < 3; i++) CHECK(read_one(dir, &k.id[i]) < 0);
    CHECK(in(dir, 0, "fsck") == 1 && in(dir, 0, "cat-file -t 2020202020202020202020202020202020202020") == 1);
    done(&k.t);

    now_at = "an .idx with lies";
    pack_begin(&k, 3);
    object(&k, AGIT_BLOB, "the first of them is only in this pack\n", 39), object(&k, AGIT_BLOB, "second", 6), object(&k, AGIT_BLOB, "third", 5);
    pack_end(&k);
    make_idx(&idx, &k, 0);
    install(dir, &k, &idx);
    for (i = 0; i < 3; i++) CODE(0, read_one(dir, &k.id[i]));
    CHECK(in(dir, 0, "fsck") == 1); /* no CRC is right */
    for (i = 0; i < 7; i++) { /* offsets */
        static const uint32_t lies[] = {0, 5, 0x7FFFFFFF, 0x80000000u, 0x80000005u, 0xFFFFFFFFu, 1000};
        off[0] = off[1] = off[2] = lies[i];
        make_idx(&idx, &k, off);
        install(dir, &k, &idx);
        CHECK(read_one(dir, &k.id[1]) < 0 && in(dir, 0, "fsck") == 1);
    }
    off[0] = k.at[1], off[1] = k.at[0], off[2] = k.at[2]; /* exchanged */
    make_idx(&idx, &k, off);
    install(dir, &k, &idx);
    CHECK(in(dir, 0, "fsck") == 1);
    /* 64-bit offsets */
    for (i = 0; i < 4; i++) {
        static const uint32_t high[] = {0, 0, 0x7FFFFFFF, 0xFFFFFFFFu};
        text x = {0};
        off[0] = k.at[0], off[1] = 0x80000000u, off[2] = k.at[2];
        make_idx(&idx, &k, off);
        add(&x, idx.p, idx.n - 40), add_32(&x, high[i]), add_32(&x, i ? 0xFFFFFFFFu : k.at[1]);
        add(&x, k.t.p + k.t.n - 20, 20), add_sum(&x);
        install(dir, &k, &x);
        CHECK(i ? read_one(dir, &k.id[1]) < 0 : !read_one(dir, &k.id[1]));
        done(&x);
    }
    make_idx(&idx, &k, 0);
    for (n = 0; n < idx.n - 20; n += n < 1020 ? 41 : 1) { /* bytes changed, checksum right */
        text x = {0};
        now_at = P("byte %L of an .idx changed", (uint64_t)n);
        add(&x, idx.p, idx.n - 20);
        x.p[n] ^= (char)0x81;
        add_sum(&x);
        install(dir, &k, &x);
        CHECK(in(dir, 0, "fsck") == 1);
        for (i = 0; i < 3; i++) CHECK(read_one(dir, &k.id[i]) <= 0);
        done(&x);
    }
    for (n = 0; n < idx.n; n += n < 1020 ? 97 : 5) { /* cut */
        text x = {0};
        now_at = P("an .idx cut at %L", (uint64_t)n);
        put(P("%s/.git/objects/pack/pack-1111111111111111111111111111111111111111.idx", dir), idx.p, n);
        CHECK(read_one(dir, &k.id[0]) < 0);
        if (n > 20) {
            add(&x, idx.p, n - 20), add_sum(&x);
            put(P("%s/.git/objects/pack/pack-1111111111111111111111111111111111111111.idx", dir), x.p, x.n);
            CHECK(read_one(dir, &k.id[0]) < 0);
        }
        done(&x);
    }
    now_at = "a pack that is shorter than its .idx says";
    install(dir, &k, &idx);
    put(P("%s/.git/objects/pack/pack-1111111111111111111111111111111111111111.pack", dir), k.t.p, 40);
    CHECK(read_one(dir, &k.id[2]) < 0 && in(dir, 0, "fsck") == 1);
    done(&k.t), done(&idx);
}

/* ------------------------------------------------------------------ loose objects */

static void loose(void) {
    const char *dir = P("%s/loose", W), *path;
    text t = {0}, z = {0};
    agit_oid id;
    size_t i;
    int luck = 0;
    char hex[41];
    static const struct {
        const char *head;
        size_t n;
        const char *rest;
    } bad[] = {{"blob 3", 7, "abcd"}, {"blob 5", 7, "abcd"}, {"blob 04", 8, "abcd"}, {"blob  4", 8, "abcd"}, {"blob -4", 8, "abcd"}, {"blob 4 ", 8, "abcd"}, {"blob4", 6, "abcd"}, {"blab 4", 7, "abcd"}, {"blob 4", 6, "abcd"}, {"", 1, "abcd"},
               {"blob ", 6, "abcd"}, {"blob 18446744073709551620", 26, "abcd"}, {"blob 268435457", 15, "abcd"}, {"blob 99999999999999999999999999999999999999999999999999999999999999999999", 74, "abcd"}};
    now_at = "loose";
    CHECK(!in(W, 0, P("init %s", dir)));
    agit_hash_object(AGIT_BLOB, "abcd", 4, &id);
    agit_oid_text(&id, hex);
    path = P("%s/.git/objects/%S/%s", dir, hex, (size_t)2, hex + 2);
    add(&t, "blob 4\0abcd", 11);
    zip(&z, t.p, t.n);
    put(path, z.p, z.n);
    CODE(0, read_one(dir, &id));
    for (i = 0; i < z.n; i++) {
        text x = {0};
        add(&x, z.p, z.n);
        x.p[i] ^= 0x10;
        put(path, x.p, x.n);
        luck += read_one(dir, &id) == 0; /* which is only possible when nothing in the object has changed: SHA-1 */
        put(path, z.p, i);
        CHECK(read_one(dir, &id) < 0 && in(dir, 0, "fsck") == 1);
        done(&x);
    }
    CHECK(luck < 3); /* the bits that fill the last byte of the Deflate data */
    add(&z, "x", 1); /* something behind the end */
    put(path, z.p, z.n);
    CHECK(read_one(dir, &id) < 0);
    for (i = 0; i < AG_COUNT(bad); i++) {
        now_at = bad[i].head;
        t.n = z.n = 0;
        add(&t, bad[i].head, bad[i].n), add(&t, bad[i].rest, 4);
        zip(&z, t.p, t.n);
        put(path, z.p, z.n);
        CHECK(read_one(dir, &id) < 0 && in(dir, 0, "fsck") == 1 && in(dir, 0, P("cat-file -p %s", hex)) == 1);
    }
    now_at = "a bomb";
    t.n = z.n = 0;
    add(&t, "blob 4", 7);
    for (i = 0; i < 40000; i++) add(&t, "0000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000", 100);
    zip(&z, t.p, t.n);
    put(path, z.p, z.n);
    CODE(AGIT_ERR_CORRUPT, read_one(dir, &id));
    CHECK(in(dir, 0, "fsck") == 1);
    now_at = "another object";
    t.n = z.n = 0;
    add(&t, "blob 4\0abce", 11), zip(&z, t.p, t.n);
    put(path, z.p, z.n);
    CODE(AGIT_ERR_CORRUPT, read_one(dir, &id));
    done(&t), done(&z);
}

/* ------------------------------------------------------------------ trees and commits from an enemy */

typedef struct raw { /* an object that nobody checks */
    int type;
    const void *p;
    size_t n;
    agit_oid id;
} raw;
static void raw_in(agit *g, void *arg) {
    raw *r = (raw *)arg;
    ag_put_obj(g, r->type, r->p, r->n, &r->id);
}
static agit_oid put_raw(const char *dir, int type, const void *p, size_t n) {
    raw r;
    memset(&r, 0, sizeof r);
    r.type = type, r.p = p, r.n = n;
    if (run_in(dir, raw_in, &r)) exit(3);
    return r.id;
}
static void tree_entry(text *t, const char *mode, const char *name, const agit_oid *id) {
    add_s(t, mode), add_s(t, " "), add(t, name, strlen(name) + 1), add(t, id->b, 20);
}
static agit_oid commit_of(const char *dir, const agit_oid *tree) {
    const char *s = P("tree %H\nauthor E <e@example.com> 1 +0000\ncommitter E <e@example.com> 1 +0000\n\nevil\n", tree);
    return put_raw(dir, AGIT_COMMIT, s, strlen(s));
}
static void parse_tree(agit *g, void *arg) {
    const text *t = (const text *)arg;
    ag_obj o;
    ag_tree x;
    o.type = AGIT_TREE, o.p = (uint8_t *)ag_strndup(g, t->p, t->n), o.n = t->n;
    ag_tree_init(&x, &o);
    while (ag_tree_next(g, &x)) {}
}

static void trees(void) {
    static const char *const names[] = {".git", ".GIT", ".gIt", "GIT~1", "git~1", ".git.", ".git ", ".git...", ".git::$INDEX_ALLOCATION", "..", ".", "", "a/b", "a\\b", "/etc", "..\\x", ".g\342\200\214it", ".git\342\200\217", 0};
    const char *dir = P("%s/trees", W);
    static const char *const visits[] = {"checkout", "switch --detach", "reset --hard", "archive -o %s/out.tar", 0};
    size_t i, k;
    agit_oid blob, tree, c, sub;
    text t = {0};
    tree_entry(&t, "100644", "a", &(agit_oid){{0}});
    now_at = "trees";
    fixture(dir);
    blob = put_raw(dir, AGIT_BLOB, "evil\n", 5);
    for (i = 0; names[i]; i++) {
        now_at = P("the name '%s'", names[i]);
        t.n = 0;
        tree_entry(&t, "100644", names[i], &blob);
        CODE(AGIT_ERR_SECURITY, run_in(dir, parse_tree, &t));
        tree = put_raw(dir, AGIT_TREE, t.p, t.n);
        c = commit_of(dir, &tree);
        for (k = 0; visits[k]; k++) CHECK(in(dir, 0, P("%s %H", ag_str(U, visits[k], dir), &c)) == 1);
        CHECK(in(dir, 0, P("cat-file -p %H^{tree}", &c)) == 1);
        CHECK(in(dir, 0, P("log --stat %H", &c)) == 1);
        CHECK(in(dir, 0, P("diff HEAD %H", &c)) == 1);
        CHECK(in(dir, 0, P("restore --source=%H .", &c)) == 1);
        /* one level down */
        t.n = 0;
        tree_entry(&t, "40000", "d", &tree);
        sub = put_raw(dir, AGIT_TREE, t.p, t.n);
        c = commit_of(dir, &sub);
        CHECK(in(dir, 0, P("checkout %H", &c)) == 1 && in(dir, 0, P("checkout %H -- d", &c)) == 1);
        CHECK(in(dir, 0, "fsck") == 1);
        CHECK(!has(P("%s/d", dir)) && !has(P("%s/out.tar", dir)) && !has(P("%s/evil", W)) && !has(P("%s/x", W)));
        CHECK(is(dir, "status --porcelain", "") && is(dir, "rev-parse --abbrev-ref HEAD", "main\n"));
    }
    now_at = "a drive"; /* a file like any other, but not on Windows */
    t.n = 0;
    tree_entry(&t, "100644", "C:x", &blob);
    tree = put_raw(dir, AGIT_TREE, t.p, t.n), c = commit_of(dir, &tree);
    CHECK(in(dir, 0, P("checkout %H", &c)) == AG_WIN && !in(dir, 0, "switch main") && !has(P("%s/C:x", dir)));
    now_at = "shapes of trees";
    {
        static const struct {
            const char *what, *p;
            size_t n;
            int code;
        } bad[] = {{"no mode", " a\0XXXXXXXXXXXXXXXXXXXX", 23, -4},
                   {"a mode of letters", "1006x4 a\0XXXXXXXXXXXXXXXXXXXX", 29, -4},
                   {"a mode of 9", "100694 a\0XXXXXXXXXXXXXXXXXXXX", 29, -4},
                   {"a long mode", "0000000100644 a\0XXXXXXXXXXXXXXXXXXXX", 36, -4},
                   {"a device", "60644 a\0XXXXXXXXXXXXXXXXXXXX", 28, -6},
                   {"no zero", "100644 aXXXXXXXXXXXXXXXXXXXX", 28, -4},
                   {"no space", "100644", 6, -4},
                   {"a name cut", "100644 a\0XXXXXXXXXXXXXXXXXXX", 28, -4},
                   {"order", "100644 b\0XXXXXXXXXXXXXXXXXXXX100644 a\0XXXXXXXXXXXXXXXXXXXX", 58, -4},
                   {"twice", "100644 a\0XXXXXXXXXXXXXXXXXXXX100644 a\0XXXXXXXXXXXXXXXXXXXX", 58, -4},
                   {"a file and a directory", "100644 a\0XXXXXXXXXXXXXXXXXXXX40000 a\0XXXXXXXXXXXXXXXXXXXX", 57, -4},
                   {"the order of directories", "40000 a\0XXXXXXXXXXXXXXXXXXXX100644 a.b\0XXXXXXXXXXXXXXXXXXXX", 59, -4}};
        for (i = 0; i < AG_COUNT(bad); i++) {
            now_at = bad[i].what;
            t.n = 0, add(&t, bad[i].p, bad[i].n);
            CODE(bad[i].code, run_in(dir, parse_tree, &t));
            tree = put_raw(dir, AGIT_TREE, t.p, t.n), c = commit_of(dir, &tree);
            CHECK(in(dir, 0, P("checkout %H", &c)) == 1 && is(dir, "status --porcelain", ""));
        }
    }
    { /* a link out of the working tree, and then something "in" it */
        agit_oid link = put_raw(dir, AGIT_BLOB, "../outside", 10), in_it, first, second;
        ag_mkdirs(U, P("%s/outside", W));
        puts_to(P("%s/outside/keep", W), "keep\n");
        t.n = 0, tree_entry(&t, "120000", "way", &link), tree = put_raw(dir, AGIT_TREE, t.p, t.n), first = commit_of(dir, &tree);
        t.n = 0, tree_entry(&t, "100644", "new", &blob), in_it = put_raw(dir, AGIT_TREE, t.p, t.n);
        t.n = 0, tree_entry(&t, "40000", "way", &in_it), tree = put_raw(dir, AGIT_TREE, t.p, t.n), second = commit_of(dir, &tree);
        now_at = "both in one tree";
        t.n = 0, tree_entry(&t, "120000", "way", &link), tree_entry(&t, "100644", "way.x", &blob), tree_entry(&t, "40000", "way", &in_it);
        tree = put_raw(dir, AGIT_TREE, t.p, t.n), c = commit_of(dir, &tree);
        CHECK(in(dir, 0, P("checkout %H", &c)) == 1 && is(dir, "status --porcelain", "") && !has(P("%s/outside/new", W)));
        now_at = "one after the other";
        CHECK(!in(dir, 0, P("checkout %H", &first)) && has(P("%s/way", dir)));
        CHECK(!in(dir, 0, P("checkout %H", &second)) && holds(P("%s/way/new", dir), "evil\n") && !has(P("%s/outside/new", W)));
        CHECK(!in(dir, 0, "switch main") && !has(P("%s/way", dir)) && has(P("%s/outside/keep", W)));
        now_at = "a link that was there before";
        if (ag_symlink(U, "../outside", P("%s/way", dir))) { /* Windows: when this user may make links */
            CHECK(in(dir, 0, P("checkout %H", &second)) == 1 && !has(P("%s/outside/new", W)));
            CHECK(!in(dir, 0, P("reset --hard %H", &second)) && !has(P("%s/outside/new", W)) && holds(P("%s/way/new", dir), "evil\n"));
            ag_rmtree(U, P("%s/way", dir));
            CHECK(!!ag_symlink(U, "../outside", P("%s/way", dir)));
            puts_to(P("%s/outside/new", W), "keep\n"); /* a file of the index, but behind a link: it is not that file */
            CHECK(in(dir, 0, "add way/new") == 1 && !in(dir, 0, "checkout -f main") && holds(P("%s/outside/new", W), "keep\n"));
            ag_rmtree(U, P("%s/way", dir));
        }
    }
    now_at = "deep trees";
    CHECK(!in(dir, 0, "checkout -f main"));
    tree = put_raw(dir, AGIT_TREE, "", 0);
    for (i = 0; i < AGIT_MAX_TREE_DEPTH + 5; i++) t.n = 0, tree_entry(&t, "40000", "d", &tree), tree = put_raw(dir, AGIT_TREE, t.p, t.n);
    c = commit_of(dir, &tree);
    CHECK(in(dir, 0, P("checkout %H", &c)) == 1);
    CHECK(in(dir, 0, P("archive -o %s/out.tar %H", dir, &c)) == 1);
    CHECK(in(dir, 0, P("diff HEAD %H", &c)) == 1);
    CHECK(in(dir, 0, P("log --stat %H", &c)) == 1);
    CHECK(in(dir, 0, P("branch deep %H", &c)) == 0);
    CHECK(in(dir, 0, "gc") == 1);
    done(&t);
}

typedef struct both {
    int type;
    const char *p;
} both;
static void parse_text(agit *g, void *arg) {
    const both *b = (const both *)arg;
    ag_obj o;
    ag_commit c;
    ag_tag t;
    o.type = b->type, o.p = (uint8_t *)ag_strdup(g, b->p), o.n = strlen(b->p);
    if (b->type == AGIT_COMMIT) ag_commit_parse(g, &o, &c);
    else ag_tag_parse(g, &o, &t);
}
static void commits(void) {
#define T40 "4b825dc642cb6eb9a060e54bf8d69288fbee4904"
#define WHO "A <a@b> 1 +0000\n"
    static const both good[] = {{AGIT_COMMIT, "tree " T40 "\nauthor " WHO "committer " WHO "\n"},
                                {AGIT_COMMIT, "tree " T40 "\nparent " T40 "\nparent " T40 "\nauthor " WHO "committer " WHO "gpgsig a\n b\n c\nencoding x\n\nm"},
                                {AGIT_COMMIT, "tree " T40 "\nauthor <> 99999999999999999999999 +99999\ncommitter x\n\nm"},
                                {AGIT_TAG, "object " T40 "\ntype tree\ntag t\ntagger " WHO "\nm"},
                                {AGIT_TAG, "object " T40 "\ntype commit\ntag t\n\n"}};
    static const both bad[] = {{AGIT_COMMIT, ""}, {AGIT_COMMIT, "tree"}, {AGIT_COMMIT, "tree " T40}, {AGIT_COMMIT, "tree " T40 "\n"}, {AGIT_COMMIT, "tree 4b825dc642cb6eb9a060e54bf8d69288fbee490\nauthor " WHO "committer " WHO "\nm"},
                               {AGIT_COMMIT, "tree " T40 "0\nauthor " WHO "committer " WHO "\nm"}, {AGIT_COMMIT, "tree " T40 "\nparent x\nauthor " WHO "committer " WHO "\nm"}, {AGIT_COMMIT, "author " WHO "committer " WHO "\nm"},
                               {AGIT_COMMIT, "tree " T40 "\ncommitter " WHO "\nm"}, {AGIT_COMMIT, "tree " T40 "\nauthor " WHO "\nm"}, {AGIT_TAG, ""}, {AGIT_TAG, "object " T40 "\n"}, {AGIT_TAG, "object " T40 "\ntype x\ntag t\n\nm"},
                               {AGIT_TAG, "object " T40 "\ntype commit\n\nm"}, {AGIT_TAG, "type commit\nobject " T40 "\ntag t\n\nm"}};
    size_t i;
    now_at = "commits";
    for (i = 0; i < AG_COUNT(good); i++) now_at = good[i].p, CODE(0, run_in(0, parse_text, (void *)(uintptr_t)&good[i]));
    for (i = 0; i < AG_COUNT(bad); i++) now_at = bad[i].p, CODE(AGIT_ERR_CORRUPT, run_in(0, parse_text, (void *)(uintptr_t)&bad[i]));
}

/* ------------------------------------------------------------------ the index */

static void parse_index(agit *g, void *arg) {
    const text *t = (const text *)arg;
    ag_index *ix = AG_NEW(g, ag_index);
    ag_index_parse(g, ix, (const uint8_t *)t->p, t->n);
}
static void index_entry(text *t, const char *path, uint32_t mode, uint32_t flags, const char *extra) {
    const size_t start = t->n;
    int i;
    for (i = 0; i < 6; i++) add_32(t, 0);
    add_32(t, mode);
    for (i = 0; i < 3; i++) add_32(t, 0);
    add(t, "aaaaaaaaaaaaaaaaaaaa", 20);
    add(t, (const char[]){(char)(flags >> 8), (char)flags}, 2);
    if (extra) add(t, extra, 2);
    add_s(t, path);
    do add(t, "", 1);
    while ((t->n - start) % 8);
}
static void index_begin(text *t, uint32_t version, uint32_t count) {
    t->n = 0;
    add(t, "DIRC", 4), add_32(t, version), add_32(t, count);
}
static int index_code(text *t) {
    add_sum(t);
    return run_in(0, parse_index, t);
}
static void indexes(void) {
    static const char *const evil[] = {".git/config", ".GIT/x", "GIT~1/x", "../x", "a/../b", "/x", "a//b", "a/", "", "a\\b", ".git", "a/./b", 0};
    const char *dir = P("%s/index", W), *path = P("%s/.git/index", dir);
    text t = {0}, x = {0};
    char *was;
    size_t n = 0, i;
    now_at = "index";
    index_begin(&t, 2, 0), CODE(0, index_code(&t));
    index_begin(&t, 2, 2), index_entry(&t, "a", 0100644, 1, 0), index_entry(&t, "b", 0100755, 1, 0);
    CODE(0, index_code(&t));
    index_begin(&t, 3, 2), index_entry(&t, "a", 0100644, 0x4001, "\100\0"), index_entry(&t, "b", 0120000, 1, 0);
    CODE(0, index_code(&t));
    index_begin(&t, 2, 3), index_entry(&t, "a", 0100644, 0x1001, 0), index_entry(&t, "a", 0100644, 0x2001, 0), index_entry(&t, "a", 0100644, 0x3001, 0);
    CODE(0, index_code(&t));
    index_begin(&t, 2, 2), index_entry(&t, "b", 0100644, 1, 0), index_entry(&t, "a", 0100644, 1, 0);
    CODE(AGIT_ERR_CORRUPT, index_code(&t));
    index_begin(&t, 2, 2), index_entry(&t, "a", 0100644, 1, 0), index_entry(&t, "a", 0100644, 1, 0);
    CODE(AGIT_ERR_CORRUPT, index_code(&t));
    index_begin(&t, 2, 1), index_entry(&t, "a", 0100644, 0x4001, "\100\0"); /* extended flags are for version 3 */
    CHECK(index_code(&t) < 0);
    index_begin(&t, 3, 1), index_entry(&t, "a", 0100644, 0x4001, "\200\0"); /* unknown ones */
    CODE(AGIT_ERR_UNSUPPORTED, index_code(&t));
    index_begin(&t, 2, 1), index_entry(&t, "a", 0060644, 1, 0);
    CHECK(index_code(&t) < 0);
    index_begin(&t, 2, 2), index_entry(&t, "a", 0100644, 1, 0);
    CODE(AGIT_ERR_CORRUPT, index_code(&t));
    index_begin(&t, 2, 0xFFFFFFFF), index_entry(&t, "a", 0100644, 1, 0);
    CODE(AGIT_ERR_LIMIT, index_code(&t));
    index_begin(&t, 2, AGIT_MAX_INDEX_ENTRIES), index_entry(&t, "a", 0100644, 1, 0);
    CODE(AGIT_ERR_CORRUPT, index_code(&t));
    index_begin(&t, 5, 0), CODE(AGIT_ERR_UNSUPPORTED, index_code(&t));
    index_begin(&t, 2, 1), index_entry(&t, "a", 0100644, 1, 0), add(&t, "TREE", 4), add_32(&t, 0xFFFFFFF0);
    CHECK(index_code(&t) < 0);
    index_begin(&t, 2, 1), index_entry(&t, "a", 0100644, 1, 0), add(&t, "TREE", 4), add_32(&t, 100);
    CHECK(index_code(&t) < 0);
    index_begin(&t, 2, 1), index_entry(&t, "a", 0100644, 1, 0), add(&t, "zzzz", 4), add_32(&t, 0);
    CODE(AGIT_ERR_UNSUPPORTED, index_code(&t));
    index_begin(&t, 2, 1), index_entry(&t, "a", 0100644, 1, 0), add(&t, "ZZZZ", 4), add_32(&t, 0);
    CODE(0, index_code(&t));
    now_at = "index, version 4";
    { /* names that take over a part of the one before */
        static const struct {
            const char *p;
            size_t n;
            int code;
        } v4[] = {{"\0b", 3, 0}, {"\1b", 3, 0}, {"\2b", 3, AGIT_ERR_CORRUPT}, {"\177b", 3, AGIT_ERR_CORRUPT}, {"\377\377\377\377\377\377\377\377\377\177b", 12, AGIT_ERR_CORRUPT}, {"\1a", 3, AGIT_ERR_CORRUPT}, {"\377", 1, AGIT_ERR_CORRUPT}, {"\0b", 2, AGIT_ERR_CORRUPT}};
        for (i = 0; i < AG_COUNT(v4); i++) {
            int k, j;
            index_begin(&t, 4, 2);
            for (j = 0; j < 2; j++) {
                for (k = 0; k < 10; k++) add_32(&t, k == 6 ? 0100644 : 0);
                add(&t, j && !v4[i].p[0] ? "aaaaaaaaaaaaaaaaaaaa\0\2" : "aaaaaaaaaaaaaaaaaaaa\0\1", 22);
                if (j) add(&t, v4[i].p, v4[i].n);
                else add(&t, "\0a", 3);
            }
            CODE(v4[i].code, index_code(&t));
        }
    }
    fixture(dir);
    for (i = 0; evil[i]; i++) {
        now_at = P("the path '%s' in the index", evil[i]);
        index_begin(&t, 2, 1), index_entry(&t, evil[i], 0100644, (uint32_t)strlen(evil[i]), 0);
        add_sum(&t);
        CHECK(run_in(dir, parse_index, &t) < 0);
    }
    /* a real one: cut anywhere, changed anywhere, with a checksum that is right and one that is not */
    was = ag_slurp(U, path, 1 << 20, &n);
    for (i = 0; i < n; i++) {
        int code;
        now_at = P("an index cut at %L", (uint64_t)i);
        x.n = 0, add(&x, was, i);
        if (i) CHECK(run_in(0, parse_index, &x) < 0);
        code = index_code(&x);
        CHECK(code <= 0 && code != AGIT_ERR);
        now_at = P("byte %L of an index changed", (uint64_t)i);
        x.n = 0, add(&x, was, n), x.p[i] ^= 0x20;
        CHECK(run_in(0, parse_index, &x) < 0);
        x.n = n - 20, code = index_code(&x);
        CHECK(code <= 0 && code != AGIT_ERR && code != AGIT_ERR_NOMEM);
    }
    now_at = "an index that is damaged stays as it is";
    x.n = 0, add(&x, was, n), x.p[n / 2] ^= 1;
    put(path, x.p, x.n);
    CHECK(in(dir, 0, "status") == 1 && in(dir, 0, "add a.txt") == 1 && in(dir, 0, "commit -m x") == 1 && in(dir, 0, "checkout side") == 1 && in(dir, 0, "fsck") == 1);
    {
        size_t m = 0;
        char *s = ag_slurp(U, path, 1 << 20, &m);
        CHECK(m == n && !memcmp(s, x.p, n) && clean(P("%s/.git", dir)));
    }
    done(&t), done(&x);
}

/* ------------------------------------------------------------------ refs, HEAD, configuration */

static void files(void) {
    static const char *const heads[] = {"", "x", "ref: ", "ref: ../../secret\n", "ref: refs/heads/../../../secret\n", "ref: /etc/passwd\n", "ref: refs/heads/a..b\n", "ref: refs/heads/a.lock\n", "ref: refs/heads/a\001\n", "0123456789\n", 0};
    static const char *const packed[] = {"x\n", "4b825dc642cb6eb9a060e54bf8d69288fbee4904\n", "4b825dc642cb6eb9a060e54bf8d69288fbee4904refs/heads/a\n", "^4b825dc642cb6eb9a060e54bf8d69288fbee4904\n",
                                         "4b825dc642cb6eb9a060e54bf8d69288fbee4904 refs/heads/a\n^4b8\n", "4b825dc642cb6eb9a060e54bf8d69288fbee490x refs/heads/a\n", 0};
    static const char *const broken[] = {"[core", "[core]\n\tx = \"a\n", "[co_re]\n", "[core \"a]\n", "[core]\n\t1x = 2\n", "[core]\n\tx = \\q\n", "x = 1\n", "[core]\n\tbare = perhaps\n", "[core]\n\trepositoryformatversion = 2\n",
                                         "[core]\n\trepositoryformatversion = 1\n[extensions]\n\tunknown = 1\n", "[core]\n\trepositoryformatversion = 1\n[extensions]\n\tobjectformat = sha256\n", 0};
    const char *dir = P("%s/files", W), *config = P("%s/.git/config", dir), *head = P("%s/.git/HEAD", dir);
    text t = {0};
    char *was;
    size_t i;
    agit *g;
    agit_oid id;
    now_at = "files";
    fixture(dir);
    puts_to(P("%s/secret", W), T40 "\n");
    puts_to(P("%s/secret", dir), T40 "\n");
    CHECK(!agit_new(&g) && !agit_open(g, dir));
    CHECK(agit_ref_read(g, "../secret", &id) < 0 && agit_ref_read(g, "../../secret", &id) < 0 && agit_ref_read(g, "refs/../../secret", &id) < 0 && agit_rev_parse(g, "../../secret", &id) < 0 && agit_rev_parse(g, "../secret", &id) < 0);
    CHECK(agit_ref_update(g, "../x", &id, 0, 0) < 0 && agit_ref_delete(g, "../secret", 0) < 0 && has(P("%s/secret", dir)));
    agit_free(g);
    for (i = 0; heads[i]; i++) {
        now_at = P("HEAD is '%s'", heads[i]);
        puts_to(head, heads[i]);
        CHECK(in(dir, 0, "status") == 1 && in(dir, 0, "commit --allow-empty -m x") == 1 && holds(head, heads[i]));
    }
    puts_to(head, "ref: refs/heads/main\n");
    now_at = "symbolic refs in a ring";
    puts_to(P("%s/.git/refs/heads/r1", dir), "ref: refs/heads/r2\n"), puts_to(P("%s/.git/refs/heads/r2", dir), "ref: refs/heads/r1\n");
    CHECK(in(dir, 0, "rev-parse r1") == 1 && in(dir, 0, "log r2") == 1 && in(dir, 0, "branch -f r1 main") == 1);
    puts_to(head, "ref: refs/heads/r1\n");
    CHECK(in(dir, 0, "status") == 1 && in(dir, 0, "commit --allow-empty -m x") == 1);
    puts_to(head, "ref: refs/heads/main\n");
    ag_unlink(U, P("%s/.git/refs/heads/r1", dir)), ag_unlink(U, P("%s/.git/refs/heads/r2", dir));
    now_at = "a ref with noise";
    puts_to(P("%s/.git/refs/heads/bad", dir), "nonsense");
    CHECK(in(dir, 0, "rev-parse bad") == 1 && in(dir, 0, "fsck") == 1);
    ag_unlink(U, P("%s/.git/refs/heads/bad", dir));
    for (i = 0; packed[i]; i++) {
        now_at = packed[i];
        puts_to(P("%s/.git/packed-refs", dir), packed[i]);
        CHECK(in(dir, 0, "branch -a") == 1 && in(dir, 0, "gc") == 1 && holds(P("%s/.git/packed-refs", dir), packed[i]));
    }
    ag_unlink(U, P("%s/.git/packed-refs", dir));
    was = ag_slurp(U, config, 1 << 20, 0);
    for (i = 0; broken[i]; i++) {
        now_at = broken[i];
        puts_to(config, broken[i]);
        CHECK(in(dir, 0, "status") != 0);
        if (i < 7) CHECK(in(dir, 0, "config a.b c") == 1 && holds(config, broken[i]));
    }
    now_at = "files that include each other";
    puts_to(config, "[include]\n\tpath = other\n");
    puts_to(P("%s/.git/other", dir), "[include]\n\tpath = config\n");
    CHECK(in(dir, 0, "status") == 1);
    now_at = "many values";
    for (i = 0; i < 20000; i++) add_s(&t, "[a \"b\"]\n\tc = d ; e\n");
    put(config, t.p, t.n);
    CHECK(!in(dir, 0, "status"));
    puts_to(config, was);
    CHECK(!in(dir, 0, "fsck --strict"));
    /* what a repository says about programs is not listened to */
    now_at = "programs that a repository names";
    puts_to(config, P("%s[credential]\n\thelper = !echo ran > %s/ran\n[core]\n\tpager = echo ran > %s/ran\n\tfsmonitor = echo ran > %s/ran\n\tsshCommand = echo ran > %s/ran\n[diff]\n\texternal = echo ran > %s/ran\n", was, W, W, W, W, W));
    puts_to(P("%s/a.txt", dir), "changed\n");
    CHECK(!in(dir, 0, "status") && !in(dir, 0, "diff") && !in(dir, 0, "log -p") && !has(P("%s/ran", W)));
    puts_to(config, was);
    done(&t);
}

/* ------------------------------------------------------------------ servers */

#ifndef AGIT_NO_NET
typedef struct answer {
    const char *p;
    size_t n;
    int v2, shallow, code, step;
} answer;
static void one_packet(agit *g, void *arg) {
    const answer *a = (const answer *)arg;
    const char *line;
    size_t len, used;
    int kind = ag_pkt(g, a->p, a->n, &line, &len, &used);
    CHECK(kind < 0 || (used <= a->n && line >= a->p && line + len <= a->p + a->n));
    if (kind < 0) ag_fail(g, 1, "not whole");
}
static void take(agit *g, void *arg) { /* step: so many bytes at once */
    const answer *a = (const answer *)arg;
    ag_fetch_in f;
    size_t i;
    memset(&f, 0, sizeof f);
    f.v2 = a->v2, f.want_shallow = a->shallow;
    for (i = 0; i < a->n; i += (size_t)a->step) ag_fetch_data(g, &f, a->p + i, AG_MIN((size_t)a->step, a->n - i));
    if (!f.began) ag_fail(g, AGIT_ERR_CORRUPT, "no pack");
    ag_fetch_done(g, &f);
}
static void advert(agit *g, void *arg) {
    const answer *a = (const answer *)arg;
    ag_remote r;
    char *caps;
    memset(&r, 0, sizeof r);
    if (a->v2 == 9) ag_ls_refs(g, &r, a->p, a->n);
    else ag_advert(g, &r, a->p, a->n, "git-upload-pack", &caps);
}
static void report(agit *g, void *arg) {
    const answer *a = (const answer *)arg;
    ag_pushed q[2];
    memset(q, 0, sizeof q);
    q[0].ref = ag_strdup(g, "refs/heads/a"), q[1].ref = ag_strdup(g, "refs/heads/b");
    ag_push_report(g, a->p, a->n, a->v2, q, 2);
    if (q[0].error || q[1].error) ag_fail(g, 2, "one was refused");
}
static void pkt(text *t, const char *s, size_t n) { add_s(t, P("%04x", (unsigned)n + 4)), add(t, s, n); }

static void servers(void) {
#define ID "1111111111111111111111111111111111111111"
    static const answer packets[] = {{"0000", 4, 0, 0, 0, 0}, {"0004", 4, 0, 0, 0, 0}, {"0005a", 5, 0, 0, 0, 0}, {"000", 3, 0, 0, 1, 0}, {"", 0, 0, 0, 1, 0}, {"0006a", 5, 0, 0, 1, 0}, {"ffff", 4, 0, 0, -4, 0}, {"fff1", 4, 0, 0, -4, 0},
                                     {"0003", 4, 0, 0, -4, 0}, {"-001", 4, 0, 0, -4, 0}, {"00 5a", 5, 0, 0, -4, 0}, {"zzzz", 4, 0, 0, -4, 0}, {"0x10", 4, 0, 0, -4, 0}, {"000A123456", 10, 0, 0, 0, 0}};
    static const answer fetches[] = {
        {"", 0, 1, 0, AGIT_ERR_CORRUPT, 1},
        {"0000", 4, 1, 0, AGIT_ERR_CORRUPT, 4},
        {"000dpackfile\n0000", 17, 1, 0, AGIT_ERR_CORRUPT, 3},
        {"000dpackfile\n0009\1PACK0000", 26, 1, 0, AGIT_ERR_CORRUPT, 5},
        {"000dpackfile\n0006\4x0000", 23, 1, 0, AGIT_ERR_CORRUPT, 7},
        {"000dpackfile\n000b\3broken0000", 28, 1, 0, AGIT_ERR_REMOTE, 1},
        {"000cunknown\n0000", 16, 1, 0, AGIT_ERR_CORRUPT, 99},
        {"0010ERR go away\n", 16, 1, 0, AGIT_ERR_REMOTE, 6},
        {"0010ERR go away\n", 16, 0, 0, AGIT_ERR_REMOTE, 6},
        {"0008NAK\nPACK", 12, 0, 0, AGIT_ERR_CORRUPT, 1},
        {"0008NAK\nPACK", 12, 0, 0, AGIT_ERR_CORRUPT, 10},
        {"0008NAK\n00000008NAK\n", 20, 0, 0, AGIT_ERR_CORRUPT, 20},
        {"000eACK 11111\n", 14, 0, 0, AGIT_ERR_CORRUPT, 14},
        {"0014shallow 1111111\n0000", 24, 0, 1, AGIT_ERR_CORRUPT, 14},
        {"0009weird", 9, 0, 0, AGIT_ERR_CORRUPT, 14}};
    static const answer lists[] = {{"0000", 4, 9, 0, 0, 0},
                                   {"0032" ID " HEAD\n0000", 54, 9, 0, 0, 0},
                                   {"0032" ID " HEAD\n", 50, 9, 0, AGIT_ERR_CORRUPT, 0},
                                   {"003d" ID " refs/heads/a..b\n0000", 65, 9, 0, AGIT_ERR_SECURITY, 0},
                                   {"0039" ID " ../../secret0000", 61, 9, 0, AGIT_ERR_SECURITY, 0},
                                   {"003d" ID " refs/heads/a\0bc\n0000", 65, 9, 0, AGIT_ERR_SECURITY, 0},
                                   {"000cnonsense0000", 16, 9, 0, AGIT_ERR_CORRUPT, 0},
                                   {"001e# service=git-upload-pack\n0000000eversion 2\n000bfetch=x0000", 63, 0, 0, 0, 0},
                                   {"001e# service=git-upload-pack\n0000", 34, 0, 0, AGIT_ERR_CORRUPT, 0},
                                   {"001f# service=git-receive-pack\n0000", 35, 0, 0, AGIT_ERR_CORRUPT, 0},
                                   {"001e# service=git-upload-pack\n00000009ERR no0000", 47, 0, 0, AGIT_ERR_REMOTE, 0},
                                   {"<html>", 6, 0, 0, AGIT_ERR_CORRUPT, 0}};
    static const answer reports[] = {{"000eunpack ok\n0014ok refs/heads/a\n0014ok refs/heads/b\n0000", 58, 0, 0, 0, 0},
                                     {"000eunpack ok\n0014ok refs/heads/a\n0000", 38, 0, 0, 2, 0},
                                     {"000eunpack ok\n0014ok refs/heads/a\n0017ng refs/heads/b no\n0000", 61, 0, 0, 2, 0},
                                     {"000eunpack ok\n0014ok refs/heads/z\n0000", 38, 0, 0, AGIT_ERR_CORRUPT, 0},
                                     {"0011unpack failed0000", 21, 0, 0, AGIT_ERR_REMOTE, 0},
                                     {"0000", 4, 0, 0, AGIT_ERR_REMOTE, 0},
                                     {"", 0, 0, 0, AGIT_ERR_REMOTE, 0},
                                     {"0009weird0000", 13, 0, 0, AGIT_ERR_CORRUPT, 0},
                                     {"0009\3nope", 9, 1, 0, AGIT_ERR_REMOTE, 0}};
    const char *dir = P("%s/servers", W);
    text t = {0};
    pack k;
    size_t i;
    int step;
    now_at = "packets";
    CHECK(!in(W, 0, P("init %s", dir)));
    for (i = 0; i < AG_COUNT(packets); i++) now_at = P("packet '%s'", packets[i].p), CODE(packets[i].code, run_in(0, one_packet, (void *)(uintptr_t)&packets[i]));
    for (i = 0; i < AG_COUNT(fetches); i++) now_at = P("the answer '%s'", fetches[i].p), CODE(fetches[i].code, run_in(dir, take, (void *)(uintptr_t)&fetches[i]));
    for (i = 0; i < AG_COUNT(lists); i++) now_at = P("the list '%s'", lists[i].p), CODE(lists[i].code, run_in(dir, advert, (void *)(uintptr_t)&lists[i]));
    for (i = 0; i < AG_COUNT(reports); i++) now_at = P("the report '%s'", reports[i].p), CODE(reports[i].code, run_in(dir, report, (void *)(uintptr_t)&reports[i]));
    CHECK(clean(P("%s/.git", dir)));
    /* a whole answer, in pieces of every size; then changed and cut */
    pack_begin(&k, 1), object(&k, AGIT_BLOB, "from a server\n", 14), pack_end(&k);
    pkt(&t, "packfile\n", 9), pkt(&t, "\2counting\n", 10);
    {
        text x = {0};
        add(&x, "\1", 1), add(&x, k.t.p, k.t.n);
        pkt(&t, x.p, 20);
        x.p[19] = 1;
        pkt(&t, x.p + 19, x.n - 19);
        done(&x);
    }
    add_s(&t, "0000");
    for (step = 1; step < 90; step++) {
        answer a;
        a.p = t.p, a.n = t.n, a.v2 = 1, a.shallow = 0, a.code = 0, a.step = step;
        now_at = P("in pieces of %d", step);
        CODE(0, run_in(dir, take, &a));
    }
    CODE(0, read_one(dir, &k.id[0]));
    for (i = 0; i < t.n; i++) {
        answer a;
        text x = {0};
        a.p = t.p, a.n = i, a.v2 = 1, a.shallow = 0, a.code = 0, a.step = 11;
        now_at = P("cut at %L", (uint64_t)i);
        CHECK(run_in(dir, take, &a) < 0);
        add(&x, t.p, t.n), x.p[i] ^= 4;
        now_at = P("byte %L changed", (uint64_t)i);
        a.p = x.p, a.n = x.n;
        step = run_in(dir, take, &a);
        CHECK(step < 0 || (i > 16 && i < 27)); /* but for the words that are only shown */
        done(&x);
    }
    CHECK(clean(P("%s/.git", dir)));
    done(&t), done(&k.t);
}
#endif

/* ------------------------------------------------------------------ every allocation, every write */

typedef struct job {
    const char *line;
    int rc;           /* when nothing fails */
    const char *more; /* a directory that must not be there after a failure */
    int reads;        /* it changes nothing: not looked at every time */
} job;

/* what must be true whatever happened: no litter, nothing damaged, HEAD where it was or where it was to go */
static void sound(const char *dir, const char *old, const char *next) {
    text t = {0};
    CHECK(clean(P("%s/.git", dir)));
    if (!CHECK(!in(dir, &t, "fsck --strict"))) printf("     %s\n", t.p);
    CHECK(!in(dir, &t, "status --porcelain"));
    CHECK(!in(dir, &t, "rev-parse HEAD") && (!strcmp(t.p, old) || !strcmp(t.p, next)));
    done(&t);
}

typedef struct sweep_arg {
    const char *dir, *all;
    const tree *was;
    const job *j;
    int io;
    int64_t runs;
} sweep_arg;
static void sweep_in(agit *unused, void *arg) {
    sweep_arg *s = (sweep_arg *)arg;
    text out = {0}, right = {0}, old = {0}, next = {0};
    const char *line = P("-C %s %s", s->dir, ag_str(U, s->j->line, s->all));
    const char *more = s->j->more ? P("%s/%s", s->all, s->j->more) : 0, *again = P("-C %s status", s->dir);
    agit *g;
    int64_t n, live;
    int rc, k;
    (void)unused;
    CHECK(!in(s->dir, &old, "rev-parse HEAD"));
    if (agit_new(&g)) exit(3);
    rc = cmd(g, &right, line);
    agit_free(g);
    now_at = s->j->line;
    if (!CHECK(rc == s->j->rc)) printf("     %s", right.p);
    CHECK(!in(s->dir, &next, "rev-parse HEAD"));
    restore(s->all, s->was);
    for (n = share;; n += shares) {
        now_at = P("%s, %s %l fails", s->j->line, s->io ? "write" : "allocation", n);
        live = ag_test_live();
        g = 0;
        ag_test_fail_at(s->io ? -1 : n, s->io ? n : -1);
        rc = agit_new(&g);
        if (!rc) rc = cmd(g, &out, line);
        k = ag_test_count(s->io) > n;
        ag_test_fail_at(-1, -1);
        s->runs++;
        if (!k) { /* it needs no more than that */
            CHECK(rc == s->j->rc && !strcmp(out.p, right.p));
            agit_free(g);
            restore(s->all, s->was);
            break;
        }
        if (!g) {
            CHECK(rc == AGIT_ERR_NOMEM && !s->io);
            continue;
        }
        if (rc == s->j->rc && !*agit_error(g)) CHECK(!strcmp(out.p, right.p)); /* it could do without */
        else {
            CHECK(rc == 1 && strstr(agit_error(g), s->io ? "" : "out of memory"));
            rc = -1;
        }
        CHECK(!cmd(g, 0, again)); /* the same context goes on */
        agit_free(g);
        CHECK(ag_test_live() == live);
        CHECK(rc != -1 || !more || !has(more));
        if (s->io || s->runs % 16 == 0) sound(s->dir, old.p, next.p);
        else if (!s->j->reads) CHECK(clean(s->all));
        if (!s->j->reads || s->runs % 16 == 0) restore(s->all, s->was);
        ag_flush(U);
    }
    done(&out), done(&right), done(&old), done(&next);
}

static void sweeps(int io) {
    static const job jobs[] = {{"status", 0, 0, 1},
                               {"--json status", 0, 0, 1},
                               {"add -A", 0, 0, 0},
                               {"commit -a -m 'the third'", 0, 0, 0},
                               {"commit --amend -m 'another second'", 0, 0, 0},
                               {"diff --stat -p", 0, 0, 1},
                               {"diff --exit-code v1 v2", 1, 0, 1},
                               {"log -p --stat --all", 0, 0, 1},
                               {"--json log -n 5 --stat", 0, 0, 1},
                               {"show v2", 0, 0, 1},
                               {"checkout -f side", 0, 0, 0},
                               {"switch -c new v1 --discard-changes", 0, 0, 0},
                               {"restore a.txt", 0, 0, 0},
                               {"reset --hard v1", 0, 0, 0},
                               {"rm -f src/main.c", 0, 0, 0},
                               {"mv src/main.c other.c", 0, 0, 0},
                               {"branch -m side other", 0, 0, 0},
                               {"branch -m main/below", 0, 0, 0},
                               {"branch -v -a", 0, 0, 1},
                               {"tag -f -a v1 -m again", 0, 0, 0},
                               {"config set.some.key 'a value'", 0, 0, 0},
                               {"ls-files -s", 0, 0, 1},
                               {"cat-file -p HEAD^{tree}", 0, 0, 1},
                               {"cat-file -p HEAD:many.txt", 0, 0, 1},
                               {"hash-object -w new.txt", 0, 0, 0},
                               {"rev-parse 'HEAD^{/first}'", 0, 0, 1},
                               {"archive --format=tar.gz -o ../out.tgz HEAD", 0, "out.tgz", 0},
                               {"fsck --strict", 0, 0, 1},
                               {"gc --prune=now", 0, 0, 0},
                               {"init ../fresh", 0, 0, 0},
#ifndef AGIT_NO_NET
                               {"remote add new ../peer", 0, 0, 0},
                               {"remote remove origin", 0, 0, 0},
                               {"ls-remote origin", 0, 0, 1},
                               {"fetch", 0, 0, 0},
                               {"push origin side v2", 0, 0, 0},
                               {"clone ../peer ../copy", 0, "copy", 0},
                               {"clone --bare . ../bare.git", 0, "bare.git", 0},
                               {"clone --depth 1 file://%s/peer ../copy", 0, "copy", 0},
                               {"pull origin main", 0, 0, 0},
#endif
                               {0, 0, 0, 0}};
    const char *all = P("%s/sweep-%s", W, io ? "io" : "memory"), *dir = P("%s/repo", all);
    tree was = {0};
    sweep_arg s;
    const job *j;
    memset(&s, 0, sizeof s);
    fixture(dir);
    fixture(P("%s/peer", all));
    puts_to(P("%s/peer/src/main.c", all), "int main(void) { return 1; }\n");
    CHECK(!in(P("%s/peer", all), 0, "commit -a -m 'only there'") && !in(P("%s/peer", all), 0, "gc") && !in(P("%s/peer", all), 0, "branch -D side"));
#ifndef AGIT_NO_NET
    CHECK(!in(dir, 0, "remote add origin ../peer"));
#endif
    puts_to(P("%s/a.txt", dir), "one\n2\nthree\nfour\n"); /* not committed */
    puts_to(P("%s/new.txt", dir), "new\n");
    walk(&was, all, 1);
    s.dir = dir, s.all = all, s.was = &was, s.io = io;
    for (j = jobs; j->line; j++) {
        const int64_t before = s.runs;
        s.j = j;
        if (ag_try(U, sweep_in, &s, 1)) printf("%s\n", agit_error(U)), exit(3);
        if (getenv("TEST_GIT_VERBOSE")) printf("  %-48s %ld\n", j->line, (long)(s.runs - before)), fflush(stdout);
        CHECK((s.runs - before) * shares > (io ? 0 : 20));
    }
    printf("  %s: %ld runs, each with another %s failing\n", io ? "writes" : "memory", (long)s.runs, io ? "write" : "allocation");
}
static void sweep_memory(void) { sweeps(0); }
static void sweep_writes(void) { sweeps(1); }

/* the functions that a program calls, with every allocation failing */
static void sweep_api(void) {
    const char *dir = P("%s/sweep-api", W);
    agit_oid head, id;
    pack k;
    int64_t n, live;
    int step, bad;
    now_at = "api";
    fixture(dir);
    pack_begin(&k, 1), object(&k, AGIT_BLOB, "in a pack\n", 10), pack_end(&k);
    for (step = 0; step < 9; step++)
        for (n = 0, bad = 1; bad; n++) {
            agit *g;
            uint8_t *p = 0;
            char *s = 0;
            size_t len = 0;
            int type = 0, rc = 0;
            seen names;
            memset(&names, 0, sizeof names), memset(&id, 0, sizeof id);
            const char *one = P("%l", n);
            now_at = P("api step %d, allocation %l fails", step, n);
            live = ag_test_live();
            if (agit_new(&g) || agit_open(g, dir) || agit_rev_parse(g, "HEAD", &head)) exit(3);
            if (step == 5) CHECK(!agit_ref_update(g, "refs/x/gone", &head, 0, 0));
            ag_test_fail_at(n, -1);
            switch (step) {
                case 0: rc = agit_open(g, dir); break;
                case 1: rc = agit_read(g, &head, &type, &p, &len); break;
                case 2: rc = agit_write(g, AGIT_BLOB, one, strlen(one), &id); break;
                case 3: rc = agit_add_pack(g, k.t.p, k.t.n, &id); break;
                case 4: rc = agit_ref_update(g, "refs/x/new", &head, 0, "why"); break;
                case 5: rc = agit_ref_delete(g, "refs/x/gone", &head); break;
                case 6: rc = agit_ref_each(g, 0, each, &names); break;
                case 7: rc = agit_config_get(g, "core.bare", &s); break;
                default: rc = agit_diff("a\nb\n", 4, "a\nc\nb\n", 6, 3, &s, &len);
            }
            bad = ag_test_count(0) > n;
            ag_test_fail_at(-1, -1);
            CHECK(bad ? rc == AGIT_ERR_NOMEM || !rc : !rc);
            CHECK(rc ? !p && !s : 1);
            agit_release(p), agit_release(s), done(&names.t);
            if (step) CHECK(!agit_rev_parse(g, "HEAD", &id) && ag_oid_eq(&id, &head));
            agit_free(g);
            CHECK(ag_test_live() == live);
            CHECK(clean(P("%s/.git", dir)));
        }
    done(&k.t);
    CHECK(!in(dir, 0, "fsck --strict"));
}

/* ------------------------------------------------------------------ what two audits of 1.0.0 have found: a part for each */

static agit *opened(const char *dir) {
    agit *g;
    if (agit_new(&g)) exit(3);
    CODE(0, agit_open(g, dir));
    return g;
}
static agit_oid object_id(int type, const void *p, size_t n) {
    agit_oid id;
    agit_hash_object(type, p, n, &id);
    return id;
}
static const char *newest_pack(const char *dir) { /* without its ending; when there is one */
    size_t n = 0, i;
    ag_name *a = ag_list(U, P("%s/.git/objects/pack", dir), &n);
    for (i = 0; i < n; i++)
        if (ag_ends(a[i].name, ".idx")) return P("%s/.git/objects/pack/%S", dir, a[i].name, strlen(a[i].name) - 4);
    return "";
}

static void gc_without_an_index(agit *g, void *arg) { /* another program has taken a pack away since the packs were counted */
    const char *path = (const char *)arg;
    ag_args none;
    memset(&none, 0, sizeof none);
    ag_odb_scan(g);
    ag_unlink(U, P("%s.idx", path));
    ag_cmd_gc(g, &none);
}
static void unread_packs(void) { /* gc took a pack for empty that nobody had read, and removed it */
    static const char only[] = "an object that nothing leads to, in the older pack\n";
    const char *dir = P("%s/a-p0-1", W), *name;
    pack k;
    agit_oid id, blob, tree;
    text t = {0};
    const char *s;
    int i;
    fixture(dir);
    CHECK(!in(dir, 0, "gc"));
    for (i = 0; i < 2; i++) { /* everything is found in the first pack; then also something that is in none */
        now_at = i ? "a loose file" : "all in one pack";
        id = object_id(AGIT_BLOB, only, sizeof only - 1);
        pack_begin(&k, 1), object(&k, AGIT_BLOB, only, sizeof only - 1), pack_end(&k);
        agit_sha1(k.t.p, k.t.n - 20, &tree);
        CODE(0, add_pack(dir, k.t.p, k.t.n));
        ag_utime(U, P("%s/.git/objects/pack/pack-%H.pack", dir, &tree), ag_now(0) - 100);
        done(&k.t);
        if (i) {
            blob = put_raw(dir, AGIT_BLOB, "loose, and never read\n", 22);
            t.n = 0, tree_entry(&t, "100644", "f", &blob), tree = object_id(AGIT_TREE, t.p, t.n);
            s = P("tree %H\nauthor E <e@example.com> 1 +0000\ncommitter E <e@example.com> 1 +0000\n\nin a pack\n", &tree);
            pack_begin(&k, 2), object(&k, AGIT_TREE, t.p, t.n), object(&k, AGIT_COMMIT, s, strlen(s)), pack_end(&k);
            CODE(0, add_pack(dir, k.t.p, k.t.n));
            done(&k.t);
            tree = object_id(AGIT_COMMIT, s, strlen(s));
            CHECK(!in(dir, 0, P("branch packed %H", &tree)));
        }
        CHECK(!in(dir, 0, "gc --no-prune"));
        CODE(0, read_one(dir, &id));
        CHECK(!in(dir, 0, "fsck --strict") && !in(dir, 0, "log --all --stat"));
    }
    now_at = "a pack that cannot be read";
    CHECK(!in(dir, 0, "gc"));
    name = newest_pack(dir);
    pack_begin(&k, 1), object(&k, AGIT_BLOB, only, sizeof only - 1), pack_end(&k);
    make_idx(&t, &k, 0), t.p[t.n - 1] ^= 1;
    install(dir, &k, &t);
    CHECK(in(dir, 0, "gc --no-prune") == 1 && has(P("%s/.git/objects/pack/pack-1111111111111111111111111111111111111111.pack", dir)) && has(P("%s.pack", name)));
    t.p[t.n - 1] ^= 1, install(dir, &k, &t);
    CODE(AGIT_ERR_CONFLICT, run_in(dir, gc_without_an_index, (void *)(uintptr_t)P("%s/.git/objects/pack/pack-1111111111111111111111111111111111111111", dir)));
    CHECK(has(P("%s/.git/objects/pack/pack-1111111111111111111111111111111111111111.pack", dir)) && has(P("%s.pack", name)) && has(P("%s.idx", name)) && clean(P("%s/.git", dir)));
    done(&k.t), done(&t);
}

static void cache_of_a_bad_pack(void) { /* an empty base stayed in the cache, with the address of a pack that was gone */
    const char *dir = P("%s/a-p0-3", W);
    pack k;
    agit_oid none, id, hello = object_id(AGIT_BLOB, "hello", 5);
    agit *g;
    uint8_t *p;
    size_t i, n;
    int type, left = 0, bad;
    CHECK(!in(W, 0, P("init %s", dir)));
    g = opened(dir);
    memset(&none, 0xFF, sizeof none);
    for (bad = 1; bad >= 0; bad--) {
        pack_begin(&k, 2 + (uint32_t)bad);
        object(&k, AGIT_BLOB, "", 0);
        ofs(&k, k.t.n - k.at[0], "\0\5\5hello", 8);
        if (bad) ref(&k, &none, "\0\1\1X", 4);
        pack_end(&k);
        CODE(bad ? AGIT_ERR_CORRUPT : 0, agit_add_pack(g, k.t.p, k.t.n, &id));
        for (i = 0; bad && i < AG_COUNT(g->odb->cache); i++) left += g->odb->cache[i].p != 0;
        CHECK(!left && (!bad || !g->odb->cached));
        done(&k.t);
    }
    CODE(0, agit_read(g, &hello, &type, &p, &n));
    CHECK(type == AGIT_BLOB && n == 5 && !memcmp(p, "hello", 6));
    agit_release(p), agit_free(g);
}

static void persons(void) { /* one byte behind the text was read, and NULL had an address added to it */
    static const struct {
        const char *text, *name, *mail;
        size_t who;
        int whole, day;
    } a[] = {{"A B <a@b> 86400 +0100", "A B", "a@b", 9, 2, 1}, {"Alice <a@b", "", "", 10, 0, 0}, {"Alice", "", "", 5, 0, 0}, {"Alice 86400 +0000", "", "", 17, 0, 0}, {"<", "", "", 1, 0, 0}, {">", "", "", 1, 0, 0}, {"", "", "", 0, 0, 0},
             {"<>", "", "", 2, 1, 0}, {"a> <b", "", "", 2, 0, 0}, {"A <a>b> 86400 +0000", "A", "a", 7, 2, 1}, {"A <a@b>", "A", "a@b", 7, 1, 0}, {"A <a@b> ", "A", "a@b", 7, 1, 0}, {"A <<b>> 86400 +0", "A", "<b", 7, 2, 1}, {"A <a@b> 86400", "A", "a@b", 7, 1, 1},
             {"A <a@b> 86400 +", "A", "a@b", 7, 1, 1}, {"A <a@b> -86400 +0000", "A", "a@b", 7, 1, 0}, {"A <a@b>86400 -0100", "A", "a@b", 7, 2, 1}, {"A <a@b> 99999999999999999999 +0000", "A", "a@b", 7, 1, 0}};
    ag_person p;
    size_t i, n;
    const char *s;
    for (i = 0; i < AG_COUNT(a); i++) {
        char *exact = (char *)malloc(strlen(a[i].text) + !*a[i].text); /* nothing behind it: AddressSanitizer looks */
        if (!exact) exit(3);
        now_at = a[i].text, n = strlen(a[i].text);
        memcpy(exact, a[i].text, n);
        ag_person_parse(exact, n, &p);
        CHECK(p.name_n == strlen(a[i].name) && !memcmp(p.name, a[i].name, p.name_n) && p.mail_n == strlen(a[i].mail) && !memcmp(p.mail, a[i].mail, p.mail_n));
        CHECK(p.who_n == a[i].who && p.whole == a[i].whole && p.when.t / 86400 == a[i].day);
        free(exact);
    }
    now_at = "nothing at all";
    ag_person_parse(0, 0, &p);
    CHECK(!p.name_n && !p.mail_n && !p.who_n && !p.whole);
    n = 1, s = ag_subject(0, 0, &n);
    CHECK(s && !n);
}

static const char *const no_mail = "tree " T40 "\nauthor Alice Without 1700000000 +0000\ncommitter Bob 1700000000 +0000\n\nby nobody\n";

static void strangers(void) { /* the distance between two texts that have nothing to do with each other */
    const char *dir = P("%s/b-p0-01", W);
    agit_oid c;
    CHECK(!in(W, 0, P("init -b main %s", dir)));
    put_raw(dir, AGIT_TREE, "", 0), c = put_raw(dir, AGIT_COMMIT, no_mail, strlen(no_mail));
    CHECK(!in(dir, 0, P("branch -f main %H", &c)) && is(dir, "log --format=%s", "by nobody\n"));
    CHECK(is(dir, "log --format=%s --author=Alice", "by nobody\n") && is(dir, "log --format=%s --author=Without", "by nobody\n") && is(dir, "log --format=%s --committer=Bob", "by nobody\n"));
    CHECK(is(dir, "log --format=%s --author=Bob", "") && is(dir, "log --format=%s --committer=Alice", "") && is(dir, "log --format=%s -i --author=ALICE --committer=BOB", "by nobody\n"));
    CHECK(!in(dir, 0, "--json log --author=Alice") && !in(dir, 0, "log --author=no-such-person-in-here") && !in(dir, 0, "show main"));
}

static void half_open(void) { /* a command that failed left the caller with a repository that was half there */
    const char *dir = P("%s/b-p0-02", W), *config = P("%s/.git/config", dir), *other = P("%s/b-p0-02-other", W);
    const char *v[] = {"status"}, *fetch, *again;
    char *was;
    agit *g;
    agit_oid head, id;
    int64_t live, n;
    text t = {0};
    int i;
    fixture(dir), fixture(other);
    CHECK(!in(other, 0, "commit --allow-empty -m more"));
    was = ag_slurp(U, config, 1 << 20, 0);
    g = opened(dir);
    CODE(0, agit_rev_parse(g, "HEAD", &head));
    now_at = "a configuration that is not understood any more";
    for (i = 0; i < 3; i++) {
        static const char *const more[] = {"[core]\n\trepositoryformatversion = 1\n[extensions]\n\tfuture = true\n", "[core\n", "[include]\n\tpath = config\n"};
        puts_to(config, P("%s%s", was, more[i]));
        CHECK(cmd(g, 0, "status") == 1 && cmd(g, 0, "log") == 1);
        CHECK(agit_exists(g, &head) == 1 && !agit_rev_parse(g, "HEAD", &id) && ag_oid_eq(&id, &head) && ag_ends(agit_git_dir(g), "/b-p0-02/.git"));
        CHECK(agit_open(g, dir) < 0 && agit_exists(g, &head) == 0 && agit_ref_read(g, "HEAD", &id) < 0 && agit_ref_each(g, "", 0, 0) < 0);
        puts_to(config, was);
        CODE(0, agit_open(g, dir));
    }
    now_at = "other repositories";
    CHECK(cmd(g, 0, P("-C %s log", other)) == 0 && cmd(g, 0, P("-C %s/nothing status", W)) == 1 && cmd(g, 0, P("init %s/b-p0-02-new", W)) == 0);
    CHECK(cmd(g, 0, P("clone %s %s/b-p0-02-clone", other, W)) == 0 && cmd(g, 0, P("clone %s/nothing %s/b-p0-02-none", W, W)) == 1);
    CHECK(ag_ends(agit_git_dir(g), "/b-p0-02/.git") && !agit_rev_parse(g, "HEAD", &id) && ag_oid_eq(&id, &head) && cmd(g, &t, "rev-parse HEAD") == 0 && !strcmp(t.p, P("%H\n", &head)));
    agit_free(g);
    now_at = "every allocation";
    for (n = 0, i = 1; i; n++) {
        live = ag_test_live();
        g = opened(dir);
        ag_test_fail_at(n, -1);
        i = agit_run(g, 1, v);
        ag_test_fail_at(-1, -1);
        CHECK(agit_exists(g, &head) == 1 && !agit_rev_parse(g, "HEAD", &id) && ag_oid_eq(&id, &head));
        agit_free(g);
        CHECK(ag_test_live() == live);
    }
    CHECK(n > 50);
    now_at = "what a failure leaves in memory"; /* a submodule and a remote that cannot be opened */
    CHECK(!in(dir, 0, P("clone %s %s/sub", other, dir)) && !in(dir, 0, "add sub"));
    puts_to(P("%s/sub/.git/config", dir), "[core\n");
    puts_to(P("%s/.git/config", other), "[core\n");
    fetch = P("fetch %s", other), again = P("-C %s status", dir);
    g = opened(dir);
    for (i = 0, live = 0; i < 5; i++) {
        CHECK(cmd(g, 0, "status") == 1 && cmd(g, 0, fetch) == 1 && cmd(g, 0, again) == 1);
        if (i > 1) CHECK(ag_test_live() == live);
        live = ag_test_live();
    }
    agit_free(g), done(&t);
}

static void warm_and_cancelled(agit *g, void *arg) {
    agit_oid id;
    CHECK(ag_rev(g, "HEAD~1", &id));
    g->rt->cancel = 1;
    ag_rev(g, (const char *)arg, &id);
}
static void tag_of(text *t, const agit_oid *id, const char *type) { t->n = 0, add_s(t, P("object %H\ntype %s\ntag x\ntagger E <e@example.com> 1 +0000\n\nx\n", id, type)); }
static void rings_of_tags(void) { /* a pack is believed: it can have a tag that is a tag of itself */
    const char *dir = P("%s/b-p0-03", W);
    agit_oid self, id, at;
    pack k;
    text t = {0}, idx = {0};
    agit *g;
    int i;
    fixture(dir);
    now_at = "a tag of itself";
    memset(&self, 0x11, sizeof self);
    tag_of(&t, &self, "tag");
    pack_begin(&k, 1), object(&k, AGIT_TAG, t.p, t.n), pack_end(&k), k.id[0] = self;
    make_idx(&idx, &k, 0), install(dir, &k, &idx);
    g = opened(dir);
    CODE(AGIT_ERR_LIMIT, agit_rev_parse(g, P("%H^{}", &self), &id));
    CODE(AGIT_ERR_LIMIT, agit_rev_parse(g, P("%H^{commit}", &self), &id));
    CODE(AGIT_ERR_LIMIT, agit_rev_parse(g, P("%H~1", &self), &id));
    CHECK(cmd(g, 0, P("show %H", &self)) == 1 && cmd(g, 0, P("log %H", &self)) == 1 && cmd(g, 0, P("--json show %H", &self)) == 1);
    puts_to(P("%s/.git/refs/tags/ring", dir), P("%H\n", &self));
    CHECK(cmd(g, 0, "gc") == 1 && cmd(g, 0, "fsck") == 1 && cmd(g, 0, "log --all") == 1);
    ag_unlink(U, P("%s/.git/refs/tags/ring", dir));
    agit_free(g);
    ag_unlink(U, P("%s/.git/objects/pack/pack-1111111111111111111111111111111111111111.idx", dir)), ag_unlink(U, P("%s/.git/objects/pack/pack-1111111111111111111111111111111111111111.pack", dir));
    now_at = "tags of tags";
    g = opened(dir);
    CODE(0, agit_rev_parse(g, "main", &id));
    at = id;
    for (i = 1; i <= AGIT_MAX_TAG_DEPTH + 1; i++) {
        agit_oid got;
        tag_of(&t, &at, i > 1 ? "tag" : "commit");
        CODE(0, agit_write(g, AGIT_TAG, t.p, t.n, &at));
        if (i > 2 && i < AGIT_MAX_TAG_DEPTH - 1) continue;
        CODE(i > AGIT_MAX_TAG_DEPTH ? AGIT_ERR_LIMIT : 0, agit_rev_parse(g, P("%H^{}", &at), &got));
        if (i <= AGIT_MAX_TAG_DEPTH) CHECK(ag_oid_eq(&got, &id) && !cmd(g, 0, P("show %H", &at)) && !cmd(g, 0, P("tag -f deep %H", &at)) && !cmd(g, 0, "gc") && is(dir, "rev-parse deep^{commit}", P("%H\n", &id)));
    }
    agit_free(g);
    now_at = "a step that is known already";
    CODE(AGIT_ERR_CANCELLED, run_in(dir, warm_and_cancelled, (void *)(uintptr_t) "HEAD~1"));
    done(&k.t), done(&t), done(&idx);
}

static void strict_paths(void) { /* without a repository the rules of Windows were left out */
    static const char *const evil[] = {".. /.. /escaped.txt", "sub/evil.", "a ", "a /b", "a.", "...", "a?", "a*b", "a<b", "a>b", "a|b", "a\"b", "a\001b", "a\nb", "git~2", "GIT~9/x", "git~1.", "git~1 .", "git~1::$INDEX_ALLOCATION", ".g\342\200\214it ", ".git\342\200\214.",
                                       ".g\342\200\214it::$DATA", "g\342\200\214it~1", ".git\342\200\214/config", "\357\273\277.git", 0};
    static const char *const good[] = {"a", "a b", "a.b", ".a", "git~", "git~x", "git~10", "git~1x", ".git1", ".gitx", ".gi", "x.git", ".g\342\200\214", "a\342\200\214b", 0};
    const char *dir = P("%s/a-p1-1", W);
    agit_oid blob, tree, c;
    text t = {0};
    size_t i;
    for (i = 0; evil[i]; i++) now_at = evil[i], CODE(AGIT_ERR_SECURITY, agit_check_path(evil[i]));
    for (i = 0; good[i]; i++) now_at = good[i], CODE(0, agit_check_path(good[i]));
    fixture(dir);
    blob = put_raw(dir, AGIT_BLOB, "evil\n", 5);
    for (i = 0; evil[i]; i++) { /* the same names from a repository: .git never, the others not where they are another file */
        const int git = strstr(evil[i], "it") != 0 && !strstr(evil[i], "~2") && !strstr(evil[i], "~9");
        if (strchr(evil[i], '/')) continue;
        now_at = evil[i];
        t.n = 0, tree_entry(&t, "100644", evil[i], &blob);
        tree = put_raw(dir, AGIT_TREE, t.p, t.n), c = commit_of(dir, &tree);
        CHECK(in(dir, 0, P("checkout %H", &c)) == (git || (AG_WIN && !strstr(evil[i], "git~"))) && !in(dir, 0, "checkout -f main"));
    }
    done(&t);
}

static void prefixes(void) { /* names in an archive that lead out of where it is unpacked, on Windows */
    static const char *const evil[] = {"..\\..\\", "C:/outside/", "C:", "/abs/", "/", "..", "../", "a/../b/", "a/..", "a\\b/", "a//b/", ".git/", "a/.GIT/", ".. /x/", "a./", "con/", "a:b/", 0};
    static const char *const good[] = {"", "p", "p/", "p-1.0/", "a/b/", "a/b", ".x/", 0};
    const char *dir = P("%s/a-p1-2", W), *out = P("%s/a-p1-2.tar", W);
    size_t i;
    fixture(dir);
    for (i = 0; evil[i]; i++) now_at = evil[i], CHECK(in(dir, 0, P("archive '--prefix=%s' -o %s HEAD", evil[i], out)) == 1 && !has(out));
    for (i = 0; good[i]; i++) now_at = good[i], CHECK(in(dir, 0, P("archive --prefix=%s -o %s HEAD", good[i], out)) == 0 && has(out)), ag_unlink(U, out);
}

static void damaged_authors(void) { /* the end of a mail address that has none */
    const char *dir = P("%s/a-p1-3", W);
    agit_oid c;
    text t = {0};
    agit *g;
    int i;
    CHECK(!in(W, 0, P("init -b main %s", dir)));
    puts_to(P("%s/.git/config", dir), REPO_CONFIG);
    put_raw(dir, AGIT_TREE, "", 0), c = put_raw(dir, AGIT_COMMIT, no_mail, strlen(no_mail));
    g = opened(dir);
    CODE(0, agit_ref_update(g, "HEAD", &c, 0, 0));
    for (i = 0; i < 2; i++) {
        CHECK(in(dir, &t, P("commit --amend --allow-empty -m again%s", i ? " '--date=1700000100 +0000'" : "")) == 1 && strstr(t.p, "damaged author") && is(dir, "rev-parse HEAD", P("%H\n", &c)));
    }
    CHECK(in(dir, 0, "commit --amend --allow-empty -m again '--author=New <new@example.com>'") == 1 && !in(dir, 0, "commit --amend --allow-empty -m again --reset-author"));
    CHECK(!in(dir, 0, "commit --amend --allow-empty -m again '--author=New <new@example.com>' '--date=1700000100 +0200'") && is(dir, "log '--format=%an %ae %ad' --date=raw", "New new@example.com 1700000100 +0200\n"));
    CHECK(!in(dir, 0, "commit --amend --allow-empty -m again '--date=1700000200 -0330'") && is(dir, "log '--format=%an %ae %ad' --date=raw", "New new@example.com 1700000200 -0330\n"));
    CODE(0, agit_ref_update(g, "HEAD", &c, 0, 0));
    agit_free(g);
    CHECK(!in(dir, 0, "commit --amend --allow-empty -s -m again --reset-author") && is(dir, "log --format=%an%n%b", "A U Thor\nSigned-off-by: A U Thor <author@example.com>\n\n"));
    done(&t);
}

static void file_and_directory(void) { /* "a", "a-", "a/": in order, and yet the same name twice */
    static const char *const bad[] = {"a a- a/", "a a- a. a/", "a a! a!! a!!- a!/ b", "x a a- a-- a-/", "a a! a/", 0}, *const good[] = {"a a- a.", "a- a/ a0", "a a- a-b/ ab/", "a a!/ a- a./ a0", "a/ aa ab/", 0};
    const char *dir = P("%s/a-p1-4", W), *s;
    agit_oid blob, sub, id;
    text t = {0}, said = {0};
    agit *g;
    int i, k;
    fixture(dir);
    g = opened(dir);
    CODE(0, agit_write(g, AGIT_BLOB, "v\n", 2, &blob));
    tree_entry(&t, "100644", "x", &blob);
    CODE(0, agit_write(g, AGIT_TREE, t.p, t.n, &sub));
    for (k = 0; k < 2; k++)
        for (i = 0; (s = (k ? good : bad)[i]) != 0; i++) {
            now_at = s;
            if (*s == 'x') s += 2; /* what comes before it does not matter */
            for (t.n = 0; *s; s += *s == ' ') {
                const size_t n = strcspn(s, " "), dirs = s[n - 1] == '/';
                tree_entry(&t, dirs ? "40000" : "100644", P("%S", s, n - dirs), dirs ? &sub : &blob);
                s += n;
            }
            CODE(k ? 0 : AGIT_ERR_CORRUPT, agit_write(g, AGIT_TREE, t.p, t.n, &id));
            if (k) continue;
            id = put_raw(dir, AGIT_TREE, t.p, t.n);
            CHECK(in(dir, &said, "fsck --strict") == 1 && strstr(said.p, "is a file and a directory") && in(dir, 0, "fsck") == 1);
            ag_unlink(U, P("%s/.git/objects/%02x/%s", dir, (unsigned)id.b[0], P("%H", &id) + 2));
        }
    CHECK(!in(dir, 0, "fsck --strict"));
    agit_free(g), done(&t), done(&said);
}

static void json_strings(void) { /* \ and the character 127 is no JSON; a patch ended at the first NUL */
    const char *dir = P("%s/b-p1-02", W);
    text t = {0};
    fixture(dir);
    CHECK(!in(dir, 0, "config a.b 'x\177y'") && !in(dir, &t, "--json config --get a.b") && strstr(t.p, "\"x\\u007fy\"") && !strchr(t.p, 127));
    puts_to(P("%s/.gitattributes", dir), "*.z diff\n");
    put(P("%s/f.z", dir), "one\0two\n", 8);
    CHECK(!in(dir, 0, "add -A") && !in(dir, 0, "commit -m z"));
    put(P("%s/f.z", dir), "one\0three\n", 10);
    CHECK(!in(dir, &t, "--json diff -p") && strstr(t.p, "-one\\u0000two\\n+one\\u0000three\\n\"") && strlen(t.p) == t.n);
    CHECK(!in(dir, &t, "--json show -p HEAD") && strstr(t.p, "+one\\u0000two\\n") && strlen(t.p) == t.n);
    done(&t);
}

static void no_refs(void) { /* where capitals do not count, CONFIG is .git/config */
    static const char *const wrong[] = {"CONFIG", "INDEX", "PACKED-REFS", "DESCRIPTION", "HOOKS", "MY-HEAD", "HEADS", "_HEAD/x", "OBJECTS/x", "head", "Orig_HEAD", "logs/HEAD", 0}, *const right[] = {"ORIG_HEAD", "FETCH_HEAD", "MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD", 0};
    const char *dir = P("%s/b-p1-03", W), *bad = P("%s/.git/refs/heads/bad", dir);
    char *config, *index;
    agit_oid id, got;
    agit *g;
    size_t i, n = 0, m = 0;
    fixture(dir);
    puts_to(P("%s/.git/description", dir), T40 "\n");
    config = ag_slurp(U, P("%s/.git/config", dir), 1 << 20, 0), index = ag_slurp(U, P("%s/.git/index", dir), 1 << 20, &n);
    g = opened(dir);
    CODE(0, agit_rev_parse(g, "HEAD", &id));
    for (i = 0; wrong[i]; i++) {
        now_at = wrong[i];
        CODE(AGIT_ERR_ARG, agit_ref_update(g, wrong[i], &id, 0, "no"));
        CODE(AGIT_ERR_ARG, agit_ref_delete(g, wrong[i], 0));
        CHECK(agit_ref_read(g, wrong[i], &got) < 0 && agit_rev_parse(g, wrong[i], &got) < 0);
    }
    CHECK(holds(P("%s/.git/config", dir), config) && holds(P("%s/.git/description", dir), T40 "\n"));
    CHECK(!memcmp(ag_slurp(U, P("%s/.git/index", dir), 1 << 20, &m), index, n) && m == n);
    for (i = 0; right[i]; i++) {
        now_at = right[i];
        CODE(0, agit_ref_update(g, right[i], &id, 0, 0));
        CHECK(!agit_ref_read(g, right[i], &got) && ag_oid_eq(&got, &id));
        CODE(0, agit_ref_delete(g, right[i], &id));
        CHECK(!has(P("%s/.git/%s", dir, right[i])));
    }
    now_at = "HEAD";
    CODE(0, agit_ref_delete(g, "HEAD", &id)); /* the branch */
    CHECK(holds(P("%s/.git/HEAD", dir), "ref: refs/heads/main\n") && agit_ref_read(g, "refs/heads/main", &got) == AGIT_ERR_NOTFOUND && agit_ref_delete(g, "HEAD", 0) == AGIT_ERR_NOTFOUND);
    CODE(0, agit_ref_update(g, "HEAD", &id, 0, 0));
    CHECK(!in(dir, 0, "checkout --detach"));
    CODE(AGIT_ERR_ARG, agit_ref_delete(g, "HEAD", 0));
    CHECK(has(P("%s/.git/HEAD", dir)) && !in(dir, 0, "status") && !in(dir, 0, "switch main"));
    now_at = "a file that is no ref";
    puts_to(bad, "something else that somebody has put there\n");
    CODE(AGIT_ERR_CORRUPT, agit_ref_delete(g, "refs/heads/bad", 0));
    CHECK(holds(bad, "something else that somebody has put there\n") && in(dir, 0, "branch -D bad") == 1 && has(bad));
    agit_free(g);
}

static void versions(void) { /* 1 << 32 was 0, and what a version 0 cannot say was not looked at */
    static const char *const bad[] = {"4294967296", "4g", "8m", "2", "-1", "-4294967296", 0};
    const char *dir = P("%s/b-p1-04", W), *config = P("%s/.git/config", dir);
    agit *g;
    size_t i;
    CHECK(!in(W, 0, P("init %s", dir)) && !agit_new(&g));
    for (i = 0; bad[i]; i++) {
        now_at = bad[i];
        puts_to(config, P("[core]\n\trepositoryformatversion = %s\n\tbare = false\n[extensions]\n\tobjectformat = sha256\n", bad[i]));
        CODE(AGIT_ERR_UNSUPPORTED, agit_open(g, dir));
        puts_to(config, P("[core]\n\trepositoryformatversion = %s\n", bad[i]));
        CODE(AGIT_ERR_UNSUPPORTED, agit_open(g, dir));
        CHECK(!*agit_git_dir(g));
    }
    puts_to(config, "[core]\n\trepositoryformatversion = 9223372036854775808\n");
    CODE(AGIT_ERR_ARG, agit_open(g, dir));
    puts_to(config, "[core]\n\trepositoryformatversion = 1\n[extensions]\n\tobjectformat = sha256\n");
    CODE(AGIT_ERR_UNSUPPORTED, agit_open(g, dir));
    puts_to(config, "[core]\n\trepositoryformatversion = 1\n[extensions]\n\tobjectformat = sha1\n");
    CODE(0, agit_open(g, dir));
    agit_free(g);
}

static void stages(void) { /* a sort that does not keep what is equal in order, with the three stages of a conflict */
    const char *dir = P("%s/a-p2-1", W);
    text t = {0}, want = {0};
    int i, s;
    CHECK(!in(W, 0, P("init %s", dir)));
    index_begin(&t, 2, 60);
    for (i = 0; i < 20; i++)
        for (s = 1; s <= 3; s++) index_entry(&t, P("n%02d", i), 0100644, (uint32_t)s << 12 | 3, 0);
    add_sum(&t), put(P("%s/.git/index", dir), t.p, t.n);
    CHECK(!in(dir, &want, "ls-files -u") && want.n > 2000);
    for (i = 0; i < 40; i++) puts_to(P("%s/%c/%d", dir, i % 2 ? 'a' : 'z', i), "x\n"); /* enough to be sorted all at once */
    CHECK(!in(dir, 0, "add a z") && is(dir, "ls-files -u", want.p) && !in(dir, &t, "ls-files") && strstr(t.p, "a/1\n") == t.p);
    done(&t), done(&want);
}

static void header_of(agit *g, void *arg) {
    uint64_t size = 0;
    ag_header(g, (const agit_oid *)arg, &size);
    ag_fail(g, 1000 + (int)size, "that long");
}
static void delta_heads(void) { /* the size of what a delta makes: any size, and only from the first 256 bytes */
    static const char base[] = "the quick brown fox jumps over the lazy dog\n", delta[] = "\54\55\220\54\1!", huge[] = "\54\201\200\200\200\1\1X";
    const char *dir = P("%s/a-p2-2", W);
    static const int empty[] = {0, 1, 60, 30000};
    pack k;
    text z = {0}, idx = {0};
    size_t i, n;
    int j;
    CHECK(!in(W, 0, P("init %s", dir)));
    for (i = 0; i < AG_COUNT(empty) + 1; i++) {
        const int big = i == AG_COUNT(empty);
        const char *d = big ? huge : delta;
        uint32_t a = 1, b = 0;
        uint8_t back_[12];
        now_at = big ? "too much" : P("%d blocks with nothing in them", empty[i]);
        n = big ? 8 : 6, z.n = 0;
        add(&z, "\170\1", 2);
        for (j = 0; !big && j < empty[i]; j++) add(&z, "\0\0\0\377\377", 5);
        add(&z, "\1", 1), add(&z, big ? "\10\0\367\377" : "\6\0\371\377", 4), add(&z, d, n);
        for (j = 0; j < (int)n; j++) a += (uint8_t)d[j], b += a;
        add_32(&z, b % 65521 << 16 | a % 65521);
        pack_begin(&k, 2);
        object(&k, AGIT_BLOB, base, 44);
        entry(&k, 6, n, back_, back(back_, k.t.n - k.at[0])), add(&k.t, z.p, z.n);
        pack_end(&k);
        k.id[1] = object_id(AGIT_BLOB, "the quick brown fox jumps over the lazy dog\n!", 45);
        if (big) memset(&k.id[1], 0x55, sizeof k.id[1]);
        make_idx(&idx, &k, 0), install(dir, &k, &idx);
        CODE(big ? AGIT_ERR_LIMIT : 1045, run_in(dir, header_of, &k.id[1]));
        CHECK(big ? in(dir, 0, P("cat-file -s %H", &k.id[1])) == 1 : is(dir, P("cat-file -s %H", &k.id[1]), "45\n") && !read_one(dir, &k.id[1]));
        done(&k.t);
    }
    done(&z), done(&idx);
}

static void say_nothing(agit *g, void *arg) { ag_fail(g, *(const int *)arg, "%s", ""); }
static void nothing_given(void) { /* NULL and "" where something was expected */
    int code = AGIT_ERR_LIMIT;
    agit *g;
    agit_cancel(0), agit_abandon(0), agit_set_output(0, 0, 0), agit_set_input(0, 0, 0), agit_free(0);
    CHECK(!agit_new(&g));
    CODE(AGIT_ERR_LIMIT, ag_try(g, say_nothing, &code, 1));
    CHECK(!*agit_error(g) && !*agit_error(0) && !*agit_git_dir(0) && !*agit_work_tree(0) && agit_run(0, 0, 0) == 2);
    agit_free(g);
}

#ifndef AGIT_NO_NET
static void cut_answers(void) { /* an answer that ends inside a packet, and a name with a NUL in it */
    static const char whole[] = "000eunpack ok\n0014ok refs/heads/a\n0014ok refs/heads/b\n0000";
    static const answer names[] = {{"0050" ID " HEAD symref-target:refs/heads/main\n0000", 84, 9, 0, 0, 0}, {"0052" ID " HEAD symref-target:refs/heads/main\0x\n0000", 86, 9, 0, AGIT_ERR_SECURITY, 0}, {"0050" ID " HEAD symref-target:refs/heads/m\0in\n0000", 84, 9, 0, AGIT_ERR_SECURITY, 0}};
    answer a;
    text t = {0};
    size_t i, n;
    int band;
    memset(&a, 0, sizeof a);
    for (band = 0; band < 2; band++)
        for (n = 0; n < sizeof whole; n++) {
            const int packets = n == 14 || n == 34 || n == 54; /* nothing is cut: only the end is not said, which old servers do */
            now_at = P("%d bytes, %s", (int)n, band ? "in a side band" : "as they are");
            t.n = 0;
            if (band) pkt(&t, P("\1%S", whole, n), n + 1), add_s(&t, "0000");
            else add(&t, whole, n);
            a.p = t.p, a.n = t.n, a.v2 = band;
            CODE(n == 0 ? AGIT_ERR_REMOTE : n == 14 || n == 34 ? 2 : n == sizeof whole - 1 || packets ? 0 : AGIT_ERR_CORRUPT, run_in(0, report, &a));
        }
    t.n = 0, pkt(&t, P("\1%s", whole), sizeof whole);
    for (n = 1; n < t.n; n++) now_at = P("a side band cut at %d", (int)n), a.p = t.p, a.n = n, a.v2 = 1, CODE(AGIT_ERR_CORRUPT, run_in(0, report, &a));
    for (i = 0; i < AG_COUNT(names); i++) now_at = P("name %d", (int)i), CODE(names[i].code, run_in(0, advert, (void *)(uintptr_t)&names[i]));
    done(&t);
}
#endif

static void used_again(void) { /* what was wrong with one repository was still said of the next one */
    const char *dir = P("%s/b-p2-02", W), *bad = P("%s/.git/refs/heads/bad", dir), *next = P("%s/b-p2-02-next", W);
    agit *g;
    seen names;
    memset(&names, 0, sizeof names);
    fixture(dir), fixture(next);
    puts_to(P("%s/.git/config", dir), P("%s[core]\n\trepositoryformatversion = 1\n[extensions]\n\tpreciousObjects = true\n", REPO_CONFIG));
    puts_to(bad, "nonsense\n");
    g = opened(dir);
    agit_ref_each(g, "", each, &names);
    CHECK(g->bad_refs && g->precious && cmd(g, 0, "fsck") == 1);
    CODE(0, agit_open(g, next));
    CHECK(!g->bad_refs && !g->precious && cmd(g, 0, "fsck") == 0);
    CODE(0, agit_open(g, dir));
    CHECK(agit_open(g, P("%s/none", W)) < 0 && !g->bad_refs && !g->precious && !g->dir && !g->odb && !g->icase && !g->protect_ntfs);
    agit_free(g), done(&names.t);
}

static void odd_values(void) { /* values that end in characters that some take for spaces; many values of a name, side by side */
    static const char *const values[] = {"x\v", "x\f", "\v", "\f", "x \v\f", "\vx", " x\v ", "x\ty", "x\r", 0};
    const char *dir = P("%s/b-p2-03", W), *config = P("%s/.git/config", dir);
    agit *g;
    char *s;
    size_t i;
    CHECK(!in(W, 0, P("init %s", dir)));
    for (i = 0; values[i]; i++) {
        const char *v[3];
        now_at = P("value %d", (int)i);
        g = opened(dir), v[0] = "config", v[1] = "a.b", v[2] = values[i];
        CHECK(!agit_run(g, 3, v) && !agit_open(g, dir) && !agit_config_get(g, "a.b", &s) && !strcmp(s, values[i]));
        agit_release(s), agit_free(g);
    }
    now_at = "a value that git has written"; /* without quotes */
    puts_to(config, "[a]\n\tb = x\v\n\tc = x \f ; y\n");
    g = opened(dir);
    CHECK(!agit_config_get(g, "a.b", &s) && !strcmp(s, "x\v")), agit_release(s);
    CHECK(!agit_config_get(g, "a.c", &s) && !strcmp(s, "x \f")), agit_release(s);
    agit_free(g);
    now_at = "all of them";
    puts_to(config, "[k]\n\tz = 1\n[m]\n\tv = 1\n\tv = 2\n\tv = 3\n[n]\n\tz = 1\n");
    CHECK(!in(dir, 0, "config --unset-all m.v") && holds(config, "[k]\n\tz = 1\n[n]\n\tz = 1\n"));
    puts_to(config, "[m]\n\tv = 1\n\tw = 0\n\tv = 2\n\tv = 3\n");
    CHECK(!in(dir, 0, "config --unset-all m.v") && holds(config, "[m]\n\tw = 0\n"));
}

static void tree_when_cancelled(agit *g, void *arg) {
    agit_oid id;
    g->rt->cancel = 1;
    ag_peel(g, (const agit_oid *)arg, AGIT_TREE, &id);
}
static text index_of(const char *dir) {
    text t = {0};
    size_t n = 0;
    const char *p = ag_slurp(U, P("%s/.git/index", dir), 1 << 24, &n);
    if (p) add(&t, p, n);
    return t;
}
static int unchanged(const char *dir, const char *head, const text *index) { /* HEAD, index, a file; no branch 'new', no lock */
    text t = index_of(dir);
    const int ok = holds(P("%s/.git/HEAD", dir), head) && t.n == index->n && !memcmp(t.p, index->p, t.n) && holds(P("%s/a.txt", dir), "one\n2\nthree\n") && !has(P("%s/.git/refs/heads/new", dir)) && clean(P("%s/.git", dir));
    done(&t);
    return ok;
}
static void own_trees(void) { /* a pack is believed: a commit can be its own tree, and two can be the tree of each other */
    static const char *const visits[] = {"status", "diff --cached", "diff HEAD", "show", "log -p", "archive HEAD", "commit --allow-empty -m x", "commit --amend --allow-empty -m x", "reset", "reset --hard", "restore --source HEAD a.txt", "checkout HEAD -- a.txt",
                                         "checkout -f HEAD", "switch -c new", "rm -f a.txt", "rev-parse HEAD^{tree}", 0};
    const char *dir = P("%s/a-r1-p0-1", W), *s;
    agit_oid ids[3], id;
    pack k;
    text idx = {0}, index;
    agit *g;
    int i, v;
    fixture(dir);
    index = index_of(dir);
    pack_begin(&k, 3);
    for (i = 0; i < 3; i++) memset(&ids[i], 0x22 + i, sizeof ids[i]);
    for (i = 0; i < 3; i++) s = P("tree %H\nauthor E <e@example.com> 1 +0000\ncommitter E <e@example.com> 1 +0000\n\nring %d\n", &ids[i ? 3 - i : 0], i), object(&k, AGIT_COMMIT, s, strlen(s));
    pack_end(&k), memcpy(k.id, ids, sizeof ids);
    make_idx(&idx, &k, 0), install(dir, &k, &idx);
    for (i = 0; i < 2; i++) {
        const char *head = P("%H\n", &ids[i]);
        now_at = i ? "two commits, each the tree of the other" : "a commit that is its own tree";
        CODE(AGIT_ERR_CANCELLED, run_in(dir, tree_when_cancelled, &ids[i]));
        g = opened(dir);
        CODE(AGIT_ERR_CORRUPT, agit_rev_parse(g, P("%H^{tree}", &ids[i]), &id));
        CODE(AGIT_ERR_CORRUPT, agit_rev_parse(g, P("%H:a.txt", &ids[i]), &id));
        CHECK(cmd(g, 0, P("checkout %H", &ids[i])) == 1 && cmd(g, 0, "fsck") == 1);
        puts_to(P("%s/.git/HEAD", dir), head);
        for (v = 0; visits[v]; v++) now_at = visits[v], CHECK(cmd(g, 0, visits[v]) == 1 && unchanged(dir, head, &index));
        puts_to(P("%s/.git/HEAD", dir), "ref: refs/heads/main\n");
        CHECK(!cmd(g, 0, "status") && !cmd(g, 0, "rev-parse HEAD^{tree}"));
        agit_free(g);
    }
    done(&k.t), done(&idx), done(&index);
}

static agit_oid child_of(const char *dir, const agit_oid *tree, const agit_oid *parent) {
    const char *s = P("tree %H\nparent %H\nauthor E <e@example.com> 1 +0000\ncommitter E <e@example.com> 1 +0000\n\nx\n", tree, parent);
    return put_raw(dir, AGIT_COMMIT, s, strlen(s));
}
static void false_trees(void) { /* the tree of a commit is something else: bytes of the stack were taken for it, or the tree of another commit */
    static const char *const visits[] = {"checkout %H", "checkout -f %H", "checkout -b new %H", "checkout -B new %H", "switch --detach %H", "switch -c new %H", "reset %H", "reset --hard %H", "reset --soft %H", "restore --source %H a.txt", "checkout %H -- a.txt", "checkout wrong", "switch wrong",
                                         "archive %H", "diff %H", "diff HEAD %H", "show %H", "rev-parse %H^{tree}", 0},
                             *const lost[] = {"status", "commit --allow-empty -m x", "commit -a --allow-empty -m x", "commit --allow-empty -m x a.txt", "commit --amend --allow-empty -m x", "checkout main", "checkout -f main", "checkout --detach main", "checkout -b new", "checkout -B new main",
                                              "switch main", "switch --detach main", "switch -c new main", "reset", "reset --soft main", "reset --hard", "reset --hard main", "reset main", "reset -- a.txt", "reset main -- a.txt", "rm -f a.txt", "restore --staged a.txt", 0};
    const char *dir = P("%s/a-r1-p0-2", W), *to = P("%s/a-r1-p0-2.clone", W), *head = "ref: refs/heads/main\n", *was;
    agit_oid no[4], main_id, tree, bad, id;
    text t = {0}, index;
    agit *g;
    int i, v;
    fixture(dir);
    CHECK(!in(W, 0, P("clone %s %s", dir, to)));
    index = index_of(dir);
    g = opened(dir);
    CODE(0, agit_rev_parse(g, "HEAD", &main_id));
    CODE(0, agit_rev_parse(g, "HEAD^{tree}", &tree));
    no[0] = put_raw(dir, AGIT_BLOB, "no tree\n", 8), no[1] = commit_of(dir, &tree);
    tag_of(&t, &tree, "tree"), no[2] = put_raw(dir, AGIT_TAG, t.p, t.n);
    memset(&no[3], 0x77, sizeof no[3]);
    for (i = 0; i < 4; i++) {
        const int code = i < 3 ? AGIT_ERR_CORRUPT : AGIT_ERR_NOTFOUND;
        bad = child_of(dir, &no[i], &main_id);
        puts_to(P("%s/.git/refs/heads/wrong", dir), P("%H\n", &bad));
        CODE(code, agit_rev_parse(g, P("%H^{tree}", &bad), &id));
        for (v = 0; visits[v]; v++) {
            now_at = P("%d: %s", i, visits[v]);
            CHECK(cmd(g, 0, P(visits[v], &bad)) == 1 && strstr(agit_error(g), P("%H", &no[i])) && unchanged(dir, head, &index));
        }
        now_at = P("%d: amend", i); /* the parent is the bad one, and HEAD is good */
        id = child_of(dir, &tree, &bad);
        was = P("%H\n", &id), puts_to(P("%s/.git/HEAD", dir), was);
        CHECK(cmd(g, 0, "commit --amend --allow-empty -m x") == 1 && strstr(agit_error(g), P("%H", &no[i])) && unchanged(dir, was, &index));
        CHECK(cmd(g, 0, "commit --amend -m x") == 1 && strstr(agit_error(g), P("%H", &no[i])) && unchanged(dir, was, &index));
        puts_to(P("%s/.git/HEAD", dir), head);
        now_at = P("%d: from another repository", i);
        CHECK(in(W, 0, P("clone -b wrong %s %s.new", dir, to)) == 1 && !has(P("%s.new", to)));
        CHECK(in(to, 0, "pull origin wrong") == 1 && holds(P("%s/a.txt", to), "one\n2\nthree\n") && is(to, "rev-parse HEAD", P("%H\n", &main_id)) && is(to, "status -s", "") && clean(P("%s/.git", to)));
    }
    no[1] = tree, tag_of(&t, &main_id, "commit"), no[3] = put_raw(dir, AGIT_TAG, t.p, t.n);
    for (i = 0; i < 4; i++) { /* a blob, a tree, a tag of a tree, a tag of a commit */
        was = P("%H\n", &no[i]), puts_to(P("%s/.git/HEAD", dir), was);
        for (v = 0; lost[v]; v++) {
            now_at = P("HEAD is no commit, %d: %s", i, lost[v]);
            CHECK(cmd(g, 0, lost[v]) == 1 && strstr(agit_error(g), P("%H", &no[i])) && unchanged(dir, was, &index));
        }
        puts_to(P("%s/.git/HEAD", dir), head);
        now_at = P("a branch is no commit, %d", i);
        puts_to(P("%s/.git/refs/heads/wrong", dir), was);
        CHECK(cmd(g, 0, "checkout wrong") == 1 && cmd(g, 0, "checkout -f wrong") == 1 && cmd(g, 0, "switch wrong") == 1 && unchanged(dir, head, &index));
        puts_to(P("%s/.git/HEAD", dir), "ref: refs/heads/wrong\n");
        CHECK(cmd(g, 0, "commit --allow-empty -m x") == 1 && cmd(g, 0, "checkout main") == 1 && cmd(g, 0, "reset --hard main") == 1 && unchanged(dir, "ref: refs/heads/wrong\n", &index));
        puts_to(P("%s/.git/HEAD", dir), head);
    }
    CHECK(!cmd(g, 0, "commit --allow-empty -m more") && is(dir, "rev-parse HEAD^", P("%H\n", &main_id)));
    now_at = "HEAD is a tag, and there is something to pull"; /* from a tag one gets to a commit, which is not to be merged into */
    id = put_raw(to, AGIT_TAG, t.p, t.n), was = P("%H\n", &id), puts_to(P("%s/.git/HEAD", to), was);
    done(&index), index = index_of(to);
    CHECK(in(to, 0, "pull origin main") == 1 && holds(P("%s/.git/HEAD", to), was) && holds(P("%s/a.txt", to), "one\n2\nthree\n") && clean(P("%s/.git", to)));
    done(&t), t = index_of(to);
    CHECK(t.n == index.n && !memcmp(t.p, index.p, t.n));
    agit_free(g), done(&t), done(&index);
}

static int faults(const char *dir, const char *line, const char *want) { /* how many errors fsck finds; -1: what it says of itself does not fit, or `want` is not among them */
    text t = {0};
    const int rc = in(dir, &t, line);
    int n = 0;
    const char *p;
    for (p = t.p; (p = strstr(p, "\"message\":")) != 0; p++) n++;
    if (rc != (n > 0) || !strstr(t.p, n ? "\"clean\":false" : "\"clean\":true") || (want && !strstr(t.p, want))) printf("     %s: status %d\n%s\n", line, rc, t.p), n = -1;
    done(&t);
    return n;
}
static const char *loose_path(const char *dir, const agit_oid *id) {
    const char *hex = P("%H", id);
    return P("%s/.git/objects/%S/%s", dir, hex, (size_t)2, hex + 2);
}
static agit_oid blob_from(const char *dir, int n) { /* a blob whose name begins with a byte from n to n + 15 */
    agit_oid id;
    const char *s;
    int i = 0;
    do s = P("blob %d\n", i++), id = object_id(AGIT_BLOB, s, strlen(s));
    while (id.b[0] / 16 != n / 16);
    return put_raw(dir, AGIT_BLOB, s, strlen(s));
}
static void false_types(void) { /* fsck knew the types of all objects, and did not compare them with what names them */
    static const struct {
        int type, in;
        const char *how;
    } ways[] = {{AGIT_TREE, AGIT_TREE, "40000"}, {AGIT_BLOB, AGIT_TREE, "100644"}, {AGIT_BLOB, AGIT_TREE, "100755"}, {AGIT_BLOB, AGIT_TREE, "120000"}, {AGIT_TREE, AGIT_COMMIT, "tree"}, {AGIT_COMMIT, AGIT_COMMIT, "parent"},
                {AGIT_COMMIT, AGIT_TAG, 0}, {AGIT_TREE, AGIT_TAG, 0}, {AGIT_BLOB, AGIT_TAG, 0}, {AGIT_TAG, AGIT_TAG, 0}};
    const char *dir = P("%s/a-r1-p1-1", W), *far = P("%s/a-r1-p1-1.far", W), *ref = P("%s/.git/refs/tags/lie", dir), *path, *want;
    agit_oid ids[5], empty, id, lost, first;
    text t = {0}, idx = {0};
    pack k;
    size_t i;
    int type, wrong;
    fixture(dir);
    CHECK(!in(W, 0, P("init -b main %s", far)));
    puts_to(P("%s/.git/objects/info/alternates", far), P("%s/.git/objects\n", dir));
    ids[AGIT_BLOB] = put_raw(dir, AGIT_BLOB, "a blob\n", 7);
    t.n = 0, tree_entry(&t, "100644", "f", &ids[AGIT_BLOB]), ids[AGIT_TREE] = put_raw(dir, AGIT_TREE, t.p, t.n);
    ids[AGIT_COMMIT] = commit_of(dir, &ids[AGIT_TREE]);
    tag_of(&t, &ids[AGIT_COMMIT], "commit"), add_s(&t, "another than those below\n"), ids[AGIT_TAG] = put_raw(dir, AGIT_TAG, t.p, t.n);
    CHECK(!faults(dir, "--json fsck --strict", 0) && !faults(far, "--json fsck --strict", 0));
    for (i = 0; i < AG_COUNT(ways); i++)
        for (type = AGIT_COMMIT; type <= AGIT_TAG; type++) {
            t.n = 0, wrong = type != ways[i].type;
            now_at = P("%s, a %s in a %s", ways[i].how ? ways[i].how : ag_type_name(ways[i].type), ag_type_name(type), ag_type_name(ways[i].in));
            if (ways[i].in == AGIT_TREE) tree_entry(&t, ways[i].how, "x", &ids[type]);
            else if (ways[i].in == AGIT_TAG) tag_of(&t, &ids[type], ag_type_name(ways[i].type));
            else add_s(&t, P("tree %H\n%sauthor E <e@example.com> 1 +0000\ncommitter E <e@example.com> 1 +0000\n\nx\n", *ways[i].how == 't' ? &ids[type] : &ids[AGIT_TREE], *ways[i].how == 't' ? "" : P("parent %H\n", &ids[type])));
            want = wrong ? P("{\"id\":\"%H\",\"message\":\"this %s is named as a %s\"}", &ids[type], ag_type_name(type), ag_type_name(ways[i].type)) : 0;
            id = put_raw(dir, ways[i].in, t.p, t.n), path = loose_path(dir, &id);
            CHECK(faults(dir, "--json fsck", want) == wrong && faults(dir, "--json fsck --strict", want) == wrong); /* nothing leads there */
            puts_to(ref, P("%H\n", &id));
            CHECK(faults(dir, "--json fsck --strict", want) == wrong && in(dir, 0, "fsck") == wrong);
            CHECK(ag_unlink(U, path));
            pack_begin(&k, 1), object(&k, ways[i].in, t.p, t.n), pack_end(&k), make_idx(&idx, &k, 0), install(dir, &k, &idx);
            CHECK(faults(dir, "--json fsck", want) == wrong);
            ag_unlink(U, ref), ag_unlink(U, P("%s/.git/objects/pack/pack-1111111111111111111111111111111111111111.idx", dir)), ag_unlink(U, P("%s/.git/objects/pack/pack-1111111111111111111111111111111111111111.pack", dir));
            put_raw(far, ways[i].in, t.p, t.n), path = loose_path(far, &id); /* what it names is in an alternate */
            CHECK(faults(far, "--json fsck", want) == wrong && ag_unlink(U, path));
            done(&k.t);
        }
    now_at = "named rightly and wrongly";
    id = commit_of(dir, &ids[AGIT_BLOB]);
    CHECK(faults(dir, "--json fsck", P("{\"id\":\"%H\",\"message\":\"this blob is named as a tree\"}", &ids[AGIT_BLOB])) == 1);
    child_of(dir, &ids[AGIT_BLOB], &ids[AGIT_BLOB]), tag_of(&t, &ids[AGIT_BLOB], "tag"), put_raw(dir, AGIT_TAG, t.p, t.n);
    CHECK(faults(dir, "--json fsck", P("{\"id\":\"%H\",\"message\":\"this blob is named as a tag\"}", &ids[AGIT_BLOB])) == 3); /* and as a commit */
    now_at = "an alternate with a damaged object, and more and more objects"; /* the table of them grows when the damage is found; the blob was behind it, and then it is in front of it */
    first = blob_from(dir, 0), id = blob_from(dir, 32);
    lost = id, lost.b[0] += 64; /* one place for both in a table of 64, the first and the second half of one of 128 */
    puts_to(loose_path(dir, &lost), "this is no object");
    child_of(far, &lost, &id), child_of(far, &first, &ids[AGIT_COMMIT]); /* and one that is looked at before: it is not to be said twice */
    for (i = 0; i < 64; i++) {
        want = P("%d\n", (int)i), put_raw(far, AGIT_BLOB, want, strlen(want));
        CHECK(faults(far, "--json fsck", P("{\"id\":\"%H\",\"message\":\"this blob is named as a commit\"}", &id)) == 3);
    }
    now_at = "good ones";
    dir = P("%s/a-r1-p1-1.good", W);
    CHECK(!in(W, 0, P("init -b main %s", dir)));
    puts_to(P("%s/f", dir), "x\n");
    CHECK(!in(dir, 0, "add f") && !in(dir, 0, "commit -m first") && !in(dir, 0, "commit --allow-empty -m second"));
    CHECK(!in(dir, 0, "rm f") && !in(dir, 0, "commit -m 'an empty tree'"));
    ids[0] = object_id(AGIT_BLOB, "x\n", 2), t.n = 0;
    tree_entry(&t, "160000", "sub", &ids[0]), id = put_raw(dir, AGIT_TREE, t.p, t.n), commit_of(dir, &id); /* the commit of a submodule is in another repository */
    CHECK(!in(dir, 0, "tag -a one -m 1") && !in(dir, 0, "tag -a two -m 2 one") && !in(dir, 0, "tag -a three -m 3 two") && !in(dir, 0, "tag -a tree -m t HEAD^{tree}") && !in(dir, 0, P("tag -a blob -m b %H", &ids[0])));
    CHECK(!faults(dir, "--json fsck --strict", 0) && !in(dir, 0, "gc") && !faults(dir, "--json fsck --strict", 0));
    dir = P("%s/a-r1-p1-1.empty", W), empty = object_id(AGIT_TREE, "", 0);
    CHECK(!in(W, 0, P("init -b main %s", dir)));
    id = commit_of(dir, &empty); /* a tree that nobody has written */
    CHECK(!has(loose_path(dir, &empty)) && !faults(dir, "--json fsck --strict", 0) && !in(dir, 0, P("branch main %H", &id)) && !faults(dir, "--json fsck --strict", 0));
    t.n = 0, tree_entry(&t, "100644", "f", &empty), put_raw(dir, AGIT_TREE, t.p, t.n);
    CHECK(faults(dir, "--json fsck", P("{\"id\":\"%H\",\"message\":\"this tree is named as a blob\"}", &empty)) == 1);
    done(&t), done(&idx);
}

/* ------------------------------------------------------------------ all of them */

static agit_oid merge_of(const char *dir, const agit_oid *tree, const agit_oid *a, const agit_oid *b) {
    const char *s = P("tree %H\nparent %H\nparent %H\nauthor E <e@example.com> 1 +0000\ncommitter E <e@example.com> 1 +0000\n\nx\n", tree, a, b);
    return put_raw(dir, AGIT_COMMIT, s, strlen(s));
}
static void only_commits(void) { /* HEAD and branches name commits, by the public interface too; --amend looks at all parents */
    static const char *const heads[] = {"%H\n", "ref: refs/heads/main\n", "ref: refs/heads/unborn\n", "ref: refs/tags/other\n", 0};
    const char *dir = P("%s/r2-p1-01", W), *file = P("%s/.git/HEAD", dir), *was;
    agit_oid no[5], main_id, main_tree, side, id;
    text t = {0}, index;
    agit *g;
    int i, k, n;
    fixture(dir);
    index = index_of(dir), g = opened(dir);
    CODE(0, agit_rev_parse(g, "HEAD", &main_id));
    CODE(0, agit_rev_parse(g, "HEAD^{tree}", &main_tree));
    CODE(0, agit_rev_parse(g, "HEAD^", &side));
    no[0] = put_raw(dir, AGIT_BLOB, "no tree\n", 8), no[1] = main_tree;
    tag_of(&t, &main_id, "commit"), no[2] = put_raw(dir, AGIT_TAG, t.p, t.n);
    tag_of(&t, &main_tree, "tree"), no[3] = put_raw(dir, AGIT_TAG, t.p, t.n);
    memset(&no[4], 0x77, sizeof no[4]);
    CODE(0, agit_ref_update(g, "refs/tags/other", &main_id, 0, 0));
    for (k = 0; heads[k]; k++) {
        was = P(heads[k], &main_id), puts_to(file, was);
        for (i = 0; i < 5; i++) {
            const int code = i < 4 ? AGIT_ERR_ARG : AGIT_ERR_NOTFOUND;
            now_at = P("HEAD is '%S', and is to be %d", was, strcspn(was, "\n"), i);
            CODE(code, agit_ref_update(g, "HEAD", &no[i], 0, "no commit"));
            CHECK(strstr(agit_error(g), P("%H", &no[i])));
            if (k != 2) CODE(code, agit_ref_update(g, "HEAD", &no[i], &main_id, 0));
            CODE(code, agit_ref_update(g, "refs/heads/main", &no[i], 0, 0));
            CODE(code, agit_ref_update(g, "refs/heads/new", &no[i], 0, 0));
            CHECK(unchanged(dir, was, &index) && holds(P("%s/.git/refs/tags/other", dir), P("%H\n", &main_id)) && is(dir, "rev-parse main", P("%H\n", &main_id)) && !has(P("%s/.git/refs/heads/unborn", dir)));
        }
    }
    now_at = "what stays possible";
    for (i = 0; i < 4; i++) CODE(0, agit_ref_update(g, "refs/tags/some", &no[i], 0, 0));
    puts_to(file, P("%H\n", &main_id));
    CODE(0, agit_ref_update(g, "HEAD", &side, &main_id, "back"));
    CHECK(holds(file, P("%H\n", &side)) && is(dir, "rev-parse main", P("%H\n", &main_id)));
    puts_to(file, "ref: refs/heads/unborn\n");
    CODE(0, agit_ref_update(g, "HEAD", &main_id, 0, "born"));
    CHECK(holds(file, "ref: refs/heads/unborn\n") && holds(P("%s/.git/refs/heads/unborn", dir), P("%H\n", &main_id)));
    for (k = 0; k < 2; k++) /* the first parent, the second */
        for (i = 0; i < 5; i++) {
            now_at = P("amend: parent %d is %d", k + 1, i);
            id = k ? merge_of(dir, &main_tree, &main_id, &no[i]) : merge_of(dir, &main_tree, &no[i], &main_id);
            was = P("%H\n", &id), puts_to(file, was);
            for (n = 0; n < 2; n++) CHECK(cmd(g, 0, n ? "commit --amend -m x" : "--json commit --amend --allow-empty -m x") == 1 && strstr(agit_error(g), P("%H", &no[i])) && unchanged(dir, was, &index));
        }
    now_at = "amend: good parents";
    id = merge_of(dir, &main_tree, &main_id, &side), puts_to(file, P("%H\n", &id));
    CHECK(!cmd(g, 0, "commit --amend -m x"));
    CHECK(is(dir, "rev-parse HEAD^1 HEAD^2", P("%H\n%H\n", &main_id, &side)) && is(dir, "log -1 --format=%s", "x\n"));
    agit_free(g);
    done(&index), index = index_of(dir), puts_to(file, P("%H\n", &main_id));
    for (i = 0; i < 5; i++) {
        now_at = P("a merge with %d", i);
        puts_to(P("%s/.git/MERGE_HEAD", dir), P("%H\n", &no[i]));
        CHECK(in(dir, 0, "commit -m x") == 1 && unchanged(dir, P("%H\n", &main_id), &index) && has(P("%s/.git/MERGE_HEAD", dir)));
    }
    puts_to(P("%s/.git/MERGE_HEAD", dir), P("%H\n", &side));
    CHECK(!in(dir, 0, "commit -m x") && is(dir, "rev-parse HEAD^2", P("%H\n", &side)));
    done(&t), done(&index);
}

static void fsck_of_head(void) { /* where HEAD leads to must be a commit; what is wrong is said once */
    const char *dir = P("%s/r2-p1-02", W), *file = P("%s/.git/HEAD", dir), *path;
    static const char *const names[] = {"a", "b", "c", "d", "e"};
    agit_oid no[5], id;
    text t = {0};
    agit *g;
    int i, k;
    fixture(dir);
    g = opened(dir);
    CODE(0, agit_rev_parse(g, "HEAD", &id));
    CODE(0, agit_rev_parse(g, "HEAD^{tree}", &no[1]));
    no[0] = put_raw(dir, AGIT_BLOB, "no tree\n", 8), no[4] = id;
    tag_of(&t, &id, "commit"), no[2] = put_raw(dir, AGIT_TAG, t.p, t.n);
    tag_of(&t, &no[1], "tree"), no[3] = put_raw(dir, AGIT_TAG, t.p, t.n);
    for (i = 0; i < 5; i++) CODE(0, agit_ref_update(g, P("refs/tags/%s", names[i]), &no[i], 0, 0));
    agit_free(g);
    for (i = 0; i < 5; i++)
        for (k = 0; k < 2; k++) {
            const char *want = i < 4 ? P("{\"id\":\"%H\",\"message\":\"HEAD is no commit\"}", &no[i]) : 0;
            now_at = P("HEAD is %d, by %s", i, k ? "a tag" : "itself");
            puts_to(file, k ? P("ref: refs/tags/%s\n", names[i]) : P("%H\n", &no[i]));
            CHECK(faults(dir, "--json fsck --strict", want) == (i < 4) && faults(dir, "--json fsck", want) == (i < 4) && in(dir, 0, "fsck --strict") == (i < 4));
        }
    now_at = "HEAD names nothing";
    memset(&id, 0x77, sizeof id), puts_to(file, P("%H\n", &id));
    CHECK(faults(dir, "--json fsck --strict", P("{\"id\":\"%H\",\"message\":\"this object is missing\"}", &id)) == 1);
    puts_to(file, "ref: refs/tags/none\n");
    CHECK(faults(dir, "--json fsck --strict", "HEAD is damaged") == 1);
    now_at = "a branch";
    puts_to(file, "ref: refs/heads/none\n");
    CHECK(!faults(dir, "--json fsck --strict", 0));
    puts_to(file, "ref: refs/heads/wrong\n"), puts_to(P("%s/.git/refs/heads/wrong", dir), P("%H\n", &no[1]));
    CHECK(faults(dir, "--json fsck --strict", "the branch 'refs/heads/wrong' is no commit") == 1);
    ag_unlink(U, P("%s/.git/refs/heads/wrong", dir));
    id = put_raw(dir, AGIT_BLOB, "another\n", 8), path = loose_path(dir, &id), puts_to(file, P("%H\n", &id));
    for (i = 0; i < 2; i++) { /* that is what is wrong with it, and not of what type it seems to be */
        size_t n = 0;
        char *s = ag_slurp(U, loose_path(dir, &no[0]), 1 << 20, &n);
        now_at = i ? "an object with the bytes of another" : "a damaged object";
        ag_unlink(U, path);
        if (i) put(path, s, n);
        else puts_to(path, "nothing that zlib reads");
        CHECK(faults(dir, "--json fsck --strict", P("%H", &id)) == 1);
        puts_to(P("%s/.git/refs/tags/bad", dir), P("%H\n", &id));
        CHECK(faults(dir, "--json fsck --strict", P("%H", &id)) == 1);
        ag_unlink(U, P("%s/.git/refs/tags/bad", dir));
    }
    done(&t);
}

typedef struct reaching {
    const agit_oid *want, *have;
    ag_wants out;
    int found; /* the empty file is among them */
} reaching;
static void reach_in(agit *g, void *arg) {
    reaching *r = (reaching *)arg;
    const agit_oid empty = object_id(AGIT_BLOB, "", 0);
    size_t i;
    memset(&r->out, 0, sizeof r->out);
    ag_reach(g, r->want, 1, r->have, 1, 0, &r->out, 0, 0);
    for (r->found = 0, i = 0; i < r->out.n; i++) r->found += ag_oid_eq(&r->out.a[i].id, &empty);
}
static void false_skips(void) { /* what a damaged commit of the other side calls its tree was left out, though the other side does not have it */
    const char *dir = P("%s/r2-p2-01", W);
    agit_oid empty, tree, want, have, id;
    text t = {0};
    reaching r;
    int i;
    fixture(dir);
    empty = put_raw(dir, AGIT_BLOB, "", 0);
    tree_entry(&t, "100644", "empty", &empty), tree = put_raw(dir, AGIT_TREE, t.p, t.n), want = commit_of(dir, &tree);
    r.want = &want, r.have = &have;
    for (i = 0; i < 4; i++) {
        now_at = P("the tree of the other side is %d", i);
        if (!i) id = empty; /* it was taken for a tree without files */
        else if (i == 1) id = put_raw(dir, AGIT_BLOB, t.p, t.n); /* the same bytes as the tree */
        else if (i == 2) id = commit_of(dir, &tree);
        else memset(&id, 0x77, sizeof id);
        have = commit_of(dir, &id);
        CODE(0, run_in(dir, reach_in, &r));
        CHECK(r.found == 1);
    }
    now_at = "the other side has it";
    have = want, want = child_of(dir, &tree, &have);
    CODE(0, run_in(dir, reach_in, &r));
    CHECK(!r.found);
    done(&t);
}

static int is_root(const char *dir) { /* HEAD has no parents, everything is whole, and the message is the new one */
    return is(dir, "log -1 --format=%P.%s", ".new\n") && in(dir, 0, "rev-parse HEAD^") == 1 && !in(dir, 0, "log") && !faults(dir, "--json fsck --strict", 0);
}
static void amend_where_cut(void) { /* a commit in .git/shallow has no parents here, whatever it names; the one that takes its place has none at all */
    const char *dir = P("%s/r3-p1-01", W), *to = P("%s/r3-p1-01.clone", W), *file = P("%s/.git/HEAD", dir), *shallow = P("%s/.git/shallow", dir), *was;
    agit_oid no[6], main_id, main_tree, id, first;
    text t = {0}, index;
    agit *g;
    int i, k;
    fixture(dir);
    g = opened(dir);
    CODE(0, agit_rev_parse(g, "HEAD", &main_id));
    CODE(0, agit_rev_parse(g, "HEAD^{tree}", &main_tree));
    CODE(0, agit_rev_parse(g, "HEAD^", &first));
    agit_free(g);
    now_at = "clone --depth 1";
    CHECK(!in(W, 0, P("clone --depth 1 %s %s", dir, to)) && !in(to, 0, "config user.name A") && !in(to, 0, "config user.email a@example.com") && holds(P("%s/.git/shallow", to), P("%H\n", &main_id)));
    CHECK(!in(to, 0, "commit --amend -m new") && is_root(to) && is(to, "rev-parse HEAD^{tree}", P("%H\n", &main_tree)));
    puts_to(P("%s/a.txt", to), "again\n");
    CHECK(!in(to, 0, "commit -a -m more") && !in(to, 0, "commit --amend -m most") && in(to, 0, "rev-parse HEAD^^") == 1 && !faults(to, "--json fsck --strict", 0));
    now_at = "a merge"; /* without logs, they lead to the commits of the rounds before; and those go, as they are at the cut no longer */
    CHECK(!in(dir, 0, "config core.logallrefupdates false")), ag_rmtree(U, P("%s/.git/logs", dir));
    no[0] = put_raw(dir, AGIT_BLOB, "no tree\n", 8), no[1] = main_tree, no[5] = main_id;
    tag_of(&t, &main_id, "commit"), no[2] = put_raw(dir, AGIT_TAG, t.p, t.n);
    tag_of(&t, &main_tree, "tree"), no[3] = put_raw(dir, AGIT_TAG, t.p, t.n);
    memset(&no[4], 0x77, sizeof no[4]);
    for (k = 0; k < 2; k++)
        for (i = 0; i < 6; i++) {
            now_at = P("a merge at the cut: parent %d is %d", k + 1, i);
            id = k ? merge_of(dir, &main_tree, &main_id, &no[i]) : merge_of(dir, &main_tree, &no[i], &main_id);
            puts_to(file, P("%H\n", &id)), puts_to(shallow, P("%H\n", &id));
            CHECK(!in(dir, 0, "commit --amend -m new") && is_root(dir));
            ag_unlink(U, loose_path(dir, &id));
        }
    now_at = "another commit is at the cut"; /* these parents count */
    id = child_of(dir, &main_tree, &main_id), puts_to(file, P("%H\n", &id)), puts_to(shallow, P("%H\n", &first));
    CHECK(!in(dir, 0, "commit --amend --allow-empty -m new") && is(dir, "rev-parse HEAD^", P("%H\n", &main_id)) && !faults(dir, "--json fsck --strict", 0));
    now_at = "another process has fetched the rest"; /* what a handle remembers is not what counts: the history would be lost */
    puts_to(file, P("%H\n", &main_id)), puts_to(shallow, P("%H\n", &main_id)), g = opened(dir);
    CHECK(!cmd(g, 0, "log") && cmd(g, 0, "rev-parse HEAD^") == 1 && ag_unlink(U, shallow));
    CHECK(!cmd(g, 0, "commit --amend -m new") && is(dir, "rev-parse HEAD^", P("%H\n", &first)));
    puts_to(file, P("%H\n", &main_id)), puts_to(shallow, P("%H\n", &main_id));
    CHECK(!cmd(g, 0, "commit --amend -m new") && is_root(dir));
    agit_free(g);
    for (i = 0; i < 2; i++) { /* at the cut, and the first commit of all: nothing in it is as empty as nothing new */
        now_at = P("without files, %d", i);
        id = i ? commit_of(dir, &main_tree) : main_id;
        was = P("%H\n", &id), puts_to(file, was), puts_to(shallow, P("%H\n", i ? &first : &id));
        CHECK(!in(dir, 0, "reset --hard") && !in(dir, 0, "commit --amend -m new") && is_root(dir));
        puts_to(file, was);
        CHECK(!in(dir, 0, "rm -r -q --cached ."));
        index = index_of(dir);
        CHECK(in(dir, 0, "commit --amend -m new") == 1 && unchanged(dir, was, &index));
        CHECK(!in(dir, 0, "commit --amend --allow-empty -m new") && is_root(dir) && is(dir, "ls-files", "") && is(dir, "rev-parse HEAD^{tree}", "4b825dc642cb6eb9a060e54bf8d69288fbee4904\n"));
        done(&index);
    }
    done(&t);
}

static void merge_heads(void) { /* .git/MERGE_HEAD is read as a whole or not at all: what a commit does not name is lost when the merge ends */
    static const char *const good[] = {"%H\n%H\n", "%H\n%H", "%H\r\n%H\r\n", "%H\r\n%H", "%H\n%H\r", 0},
                             *const bad[] = {"", "\n", "\r\n", "corrupt\n", " %H\n", "%H \n", "%H x\n", "%H\n\n", "%H\r\n\r\n", "%H\r\r\n", "%H%H\n", "%H\n%S\n", "%H\r\ncorrupt\r\n", "\n%H\n", 0},
                             *const lines[] = {"commit -m x", "commit --allow-empty -m x", "--json commit -a --allow-empty -m x", 0};
    const char *dir = P("%s/r3-p1-02", W), *file = P("%s/.git/MERGE_HEAD", dir), *head = "ref: refs/heads/main\n", *s;
    agit_oid no[5], main_id, main_tree, side, first;
    text t = {0}, index;
    agit *g;
    int i, k, v;
    fixture(dir);
    index = index_of(dir), g = opened(dir);
    CODE(0, agit_rev_parse(g, "HEAD", &main_id));
    CODE(0, agit_rev_parse(g, "HEAD^{tree}", &main_tree));
    CODE(0, agit_rev_parse(g, "side", &side));
    first = commit_of(dir, &main_tree);
    for (i = 0; bad[i]; i++) {
        s = strstr(bad[i], "%S") ? P(bad[i], &side, "1234567890", (size_t)10) : P(bad[i], &side, &first), puts_to(file, s);
        for (v = 0; lines[v]; v++) {
            now_at = P("wrong %d: %s", i, lines[v]);
            CHECK(cmd(g, 0, lines[v]) == 1 && strstr(agit_error(g), "MERGE_HEAD is corrupt") && unchanged(dir, head, &index) && holds(file, s) && is(dir, "rev-parse HEAD", P("%H\n", &main_id)));
        }
    }
    now_at = "more behind the end of the text";
    add_s(&t, P("%H\n", &side)), t.p[40] = 0, add_s(&t, "corrupt\n"), put(file, t.p, t.n);
    CHECK(cmd(g, 0, "commit --allow-empty -m x") == 1 && has(file) && unchanged(dir, head, &index));
    now_at = "a directory";
    ag_unlink(U, file), ag_mkdirs(U, file);
    CHECK(cmd(g, 0, "commit --allow-empty -m x") == 1 && has(file) && is(dir, "rev-parse HEAD", P("%H\n", &main_id)));
    ag_rmtree(U, file);
    no[0] = put_raw(dir, AGIT_BLOB, "no tree\n", 8), no[1] = main_tree;
    tag_of(&t, &main_id, "commit"), no[2] = put_raw(dir, AGIT_TAG, t.p, t.n);
    tag_of(&t, &main_tree, "tree"), no[3] = put_raw(dir, AGIT_TAG, t.p, t.n);
    memset(&no[4], 0x77, sizeof no[4]);
    for (k = 0; k < 6; k++) /* in the first line, the second, the third; both ends of lines */
        for (i = 0; i < 5; i++) {
            const char *end = k < 3 ? "\n" : "\r\n";
            now_at = P("line %d is %d", k, i);
            s = P("%H%s%H%s%H%s", k % 3 ? &side : &no[i], end, k % 3 == 1 ? &no[i] : &first, end, k % 3 == 2 ? &no[i] : &side, end), puts_to(file, s);
            CHECK(cmd(g, 0, "commit --allow-empty -m x") == 1 && strstr(agit_error(g), P("%H", &no[i])) && unchanged(dir, head, &index) && holds(file, s) && is(dir, "rev-parse HEAD", P("%H\n", &main_id)));
        }
    for (i = 0; good[i]; i++) {
        now_at = P("right %d", i);
        CHECK(!cmd(g, 0, P("reset -q --hard %H", &main_id)));
        puts_to(file, P(good[i], &side, &first));
        CHECK(!cmd(g, 0, "commit -m x") && !has(file) && is(dir, "log -1 --format=%P", P("%H %H %H\n", &main_id, &side, &first)) && !faults(dir, "--json fsck --strict", 0));
    }
    agit_free(g), done(&t), done(&index);
}

static void damaged_heads(void) { /* fsck says all that is wrong: a ref that cannot be read neither hides the rest nor is hidden */
    static const struct {
        const char *file, *text, *says;
    } ways[] = {{"HEAD", "corrupt\n", "the ref 'HEAD' is damaged"}, {"HEAD", "ref: ../config\n", "the symbolic ref 'HEAD' leads to '../config'"}, {"HEAD", "ref: HEAD\n", "the symbolic ref 'HEAD' leads nowhere"}, {"HEAD", "ref: refs/tags/none\n", "HEAD is damaged"},
                {"HEAD", "0000000000000000000000000000000000000000\n", "HEAD is all zeros"}, {"refs/heads/main", "corrupt\n", "the ref 'refs/heads/main' is damaged"}, {"refs/heads/main", "0000000000000000000000000000000000000000\n", "the ref 'refs/heads/main' names it"},
                {"refs/heads/side", "0000000000000000000000000000000000000000\n", "the ref 'refs/heads/side' names it"}, {"refs/heads/side", "corrupt\n", "the ref 'refs/heads/side' is damaged"}, {"refs/heads/side", "ref: refs/heads/side\n", "the symbolic ref 'refs/heads/side' leads nowhere"},
                {"refs/tags/v1", "0000000000000000000000000000000000000000\n", "the ref 'refs/tags/v1' names it"}, {"packed-refs", "corrupt\n", "packed-refs' is damaged"}, {"packed-refs", "0000000000000000000000000000000000000000 refs/heads/x\n", "the ref 'refs/heads/x' names it"}, {0, 0, 0}};
    const char *dir = P("%s/r3-p1-03", W), *zeros = "0000000000000000000000000000000000000000", *ref = P("%s/.git/refs/tags/x", dir), *path;
    agit_oid bad, lonely, tree, main_id, zero, id;
    text t = {0};
    agit *g;
    char *was;
    size_t n;
    int i, k;
    fixture(dir);
    g = opened(dir);
    CODE(0, agit_rev_parse(g, "HEAD", &main_id));
    CODE(0, agit_rev_parse(g, "HEAD^{tree}", &tree));
    agit_free(g);
    memset(&zero, 0, sizeof zero);
    lonely = put_raw(dir, AGIT_BLOB, "nobody names it\n", 16);
    bad = put_raw(dir, AGIT_BLOB, "to be damaged\n", 14), path = loose_path(dir, &bad);
    CHECK(!faults(dir, "--json fsck --strict", 0));
    for (k = 0; k < 2; k++) {
        if (k) ag_unlink(U, path), puts_to(path, "nothing that zlib reads");
        for (i = 0; ways[i].file; i++) {
            const char *file = P("%s/.git/%s", dir, ways[i].file);
            now_at = P("%s is '%S'%s", ways[i].file, ways[i].text, strcspn(ways[i].text, "\n"), k ? ", and an object is damaged" : "");
            was = ag_slurp(U, file, 1 << 20, &n), puts_to(file, ways[i].text);
            CHECK(faults(dir, "--json fsck --strict", ways[i].says) >= 1 + k && in(dir, 0, "fsck --strict") == 1);
            t.n = 0;
            CHECK(in(dir, &t, "--json fsck --strict") == 1 && strstr(t.p, "\"ok\":true,\"errors\":[{") && !strstr(t.p, P("{\"id\":\"%H\",\"message\":", &bad)) == !k);
            if (!strcmp(ways[i].file, "HEAD")) CHECK(strstr(t.p, P("{\"type\":\"blob\",\"id\":\"%H\"}", &lonely))); /* the rest is looked at, too */
            if (was) put(file, was, n);
            else ag_unlink(U, file);
        }
    }
    ag_unlink(U, path);
    now_at = "HEAD, by a tag of zeros";
    puts_to(ref, P("%s\n", zeros)), was = ag_slurp(U, P("%s/.git/HEAD", dir), 1 << 20, &n), puts_to(P("%s/.git/HEAD", dir), "ref: refs/tags/x\n");
    CHECK(faults(dir, "--json fsck --strict", "HEAD is all zeros") == 2);
    put(P("%s/.git/HEAD", dir), was, n), ag_unlink(U, ref);
    for (i = 0; i < 4; i++) { /* as with what is missing: only what is in use must name something */
        now_at = P("an object names zeros, %d", i);
        if (i == 3) tag_of(&t, &zero, "commit"), id = put_raw(dir, AGIT_TAG, t.p, t.n);
        else id = i == 2 ? merge_of(dir, &tree, &main_id, &zero) : i ? child_of(dir, &tree, &zero) : commit_of(dir, &zero);
        CHECK(!faults(dir, "--json fsck --strict", 0));
        puts_to(ref, P("%H\n", &id));
        CHECK(faults(dir, "--json fsck --strict", P("{\"id\":\"%H\",\"message\":\"it names an object that is all zeros\"}", &id)) == 1);
        ag_unlink(U, ref);
    }
    done(&t);
}

/* nothing below dir has changed */
static int as_it_was(const char *dir, const tree *was) {
    tree t = {0};
    size_t i;
    walk(&t, dir, 1);
    for (i = 0; i < t.n && i < was->n; i++)
        if (strcmp(t.a[i].path, was->a[i].path) || t.a[i].n != was->a[i].n || (t.a[i].n && memcmp(t.a[i].p, was->a[i].p, t.a[i].n))) break;
    if (i == t.n && i == was->n) return 1;
    printf("     changed: %s\n", i < t.n ? t.a[i].path : was->a[i].path);
    return 0;
}
#define ZEROS "0000000000000000000000000000000000000000"
#define NOWHERE "7777777777777777777777777777777777777777"
static void add_side(const char *dir, agit_oid *side) { /* a commit that only refs/heads/side names, no logs, and another working tree */
    const char *wt = P("%s/.git/worktrees/w", dir);
    agit_oid tree_id, main_id;
    agit *g;
    fixture(dir);
    CHECK(!in(dir, 0, "config core.logallrefupdates false"));
    ag_rmtree(U, P("%s/.git/logs", dir)), ag_unlink(U, P("%s/.git/ORIG_HEAD", dir));
    g = opened(dir);
    CODE(0, agit_rev_parse(g, "side", side));
    CODE(0, agit_rev_parse(g, "HEAD", &main_id));
    CODE(0, agit_rev_parse(g, "HEAD^{tree}", &tree_id));
    agit_free(g);
    puts_to(P("%s/HEAD", wt), P("%H\n", &main_id)), puts_to(P("%s/commondir", wt), "../..\n"), puts_to(P("%s/gitdir", wt), P("%s.w/.git\n", dir));
}

static void gc_must_know(void) { /* gc removes what nobody names: one name that cannot be read, and nothing at all may change */
    static const struct {
        const char *file, *text; /* %H is the commit of side, which nothing else names then */
    } bad[] = {{"refs/heads/side", "corrupt\n"}, {"refs/heads/side", "%H_corrupt\n"}, {"refs/heads/side", " %H\n"}, {"refs/heads/side", ""}, {"refs/heads/side", ZEROS "\n"}, {"refs/heads/side", NOWHERE "\n"}, {"refs/heads/side", "ref: ../config\n"}, {"refs/heads/side", "ref: refs/heads/side\n"},
               {"refs/tags/t", "%H.\n"}, {"refs/tags/t", ZEROS "\n"}, {"refs/remotes/origin/x", "%S\n"}, {"refs/remotes/origin/x", NOWHERE "\n"}, {"refs/odd/x", "%H%H\n"}, {"refs/x", "corrupt"}, {"refs/bisect/bad", "%H,\n"}, {"refs/heads/a..b", "%H\n"}, {"refs/heads/a b", "%H\n"}, {"refs/heads/d~/x", "%H\n"},
               {"HEAD", " %H\n"}, {"HEAD", "%H_\n"}, {"HEAD", "corrupt\n"}, {"HEAD", ""}, {"HEAD", ZEROS "\n"}, {"HEAD", NOWHERE "\n"}, {"HEAD", "ref: ../config\n"}, {"HEAD", "ref:\n"}, {"HEAD", "ref: HEAD\n"}, {"HEAD", "ref: refs/tags/none\n"}, {"HEAD", "ref: refs/heads/a..b\n"}, {"HEAD", "ref: refs/remotes/origin/none\n"},
               {"worktrees/w/HEAD", " %H\n"}, {"worktrees/w/HEAD", "corrupt\n"}, {"worktrees/w/HEAD", ""}, {"worktrees/w/HEAD", ZEROS "\n"}, {"worktrees/w/HEAD", NOWHERE "\n"}, {"worktrees/w/HEAD", "ref: ../config\n"}, {"worktrees/w/HEAD", "ref: HEAD\n"}, {"worktrees/w/HEAD", "ref: refs/tags/none\n"}, {"worktrees/w/HEAD", 0},
               {"packed-refs", ZEROS " refs/heads/broken\n"}, {"packed-refs", NOWHERE " refs/heads/broken\n"}, {"packed-refs", "corrupt\n"}, {"packed-refs", "%H refs/heads/a..b\n"},
               {"refs/heads/b", "ref:\n"}, {"refs/heads/b", "ref: config\n"}, {"refs/heads/b", "ref: foo/bar\n"}, {"refs/heads/b", "ref: refs/heads/b..c\n"}, {"refs/tags/b", "ref: refs/tags/b\n"}, {"refs/remotes/origin/HEAD", "ref: ../config\n"}, {"refs/remotes/origin/HEAD", "ref: refs/remotes/origin/HEAD\n"}, {0, 0}},
      good[] = {{"refs/remotes/origin/HEAD", "ref: refs/remotes/origin/gone\n"}, {"refs/heads/b", "ref: refs/heads/gone\n"}, {"refs/heads/b", "ref: HEAD\n"}, {"HEAD", "ref: refs/heads/none\n"}, {"worktrees/w/HEAD", "ref: refs/heads/none\n"}, {"worktrees/w/HEAD", "ref: refs/heads/side\n"}, {"refs/heads/x.lock", ""},
                {"refs/heads/.x", "corrupt\n"}, {"MERGE_HEAD", NOWHERE "\n"}, {"FETCH_HEAD", NOWHERE "\t\tbranch 'x' of y\n"}, {"logs/HEAD", NOWHERE " " ZEROS " A <a@b> 1 +0000\tx\n"}, {"worktrees/file", "x"}, {0, 0}};
    static const char *const lines[] = {"gc --prune=now", "--json gc --prune=now", "gc", "gc --no-prune", 0};
    const char *dir = P("%s/r4-p1-01", W), *own = P("%s/.git", dir), *side_file = P("%s/refs/heads/side", own), *packed = P("%s/packed-refs", own), *file, *s;
    agit_oid side, lonely;
    tree fresh = {0}, before = {0};
    text t = {0};
    agit *g;
    int64_t live, n;
    int i, k, v, more;
    add_side(dir, &side);
    walk(&fresh, dir, 1);
    for (k = 0; k < 2; k++) { /* and then with all of them in packed-refs */
        if (k) {
            CHECK(!in(dir, 0, "gc --prune=now") && !has(side_file) && strstr(ag_slurp(U, packed, 1 << 20, 0), P("%H refs/heads/side\n", &side)));
            fresh.n = 0, walk(&fresh, dir, 1);
        }
        g = opened(dir);
        for (i = 0; bad[i].file; i++) {
            file = P("%s/%s", own, bad[i].file);
            now_at = P("%s is '%S'%s", bad[i].file, bad[i].text ? bad[i].text : "not there", bad[i].text ? strcspn(bad[i].text, "\n") : (size_t)9, k ? ", others are packed" : "");
            if (!k && !ag_starts(bad[i].file, "packed")) ag_unlink(U, side_file);
            s = !bad[i].text ? 0 : strstr(bad[i].text, "%S") ? P(bad[i].text, P("%H", &side), (size_t)39) : P(bad[i].text, &side, &side);
            if (k && !strcmp(bad[i].file, "packed-refs")) s = P("%s%s", ag_slurp(U, packed, 1 << 20, 0), s);
            if (s) puts_to(file, s);
            else ag_unlink(U, file);
            before.n = 0, walk(&before, dir, 1);
            for (v = 0; lines[v]; v++) {
                CHECK(cmd(g, &t, lines[v]) == 1 && *agit_error(g) && (v != 1 || strstr(t.p, "\"ok\":false")) && as_it_was(dir, &before));
            }
            CHECK(clean(dir) && agit_exists(g, &side) == 1);
            restore(dir, &fresh);
            CHECK(!cmd(g, 0, "fsck --strict") && as_it_was(dir, &fresh)); /* the same handle goes on */
        }
        agit_free(g);
    }
    now_at = "every allocation, HEAD is damaged"; /* whatever fails, nothing goes */
    puts_to(P("%s/HEAD", own), P(" %H\n", &side)), before.n = 0, walk(&before, dir, 1);
    for (n = 0, more = 1; more; n++) {
        live = ag_test_live(), g = opened(dir), ag_test_fail_at(n, -1);
        i = cmd(g, 0, "gc --prune=now"), more = ag_test_count(0) > n;
        ag_test_fail_at(-1, -1), agit_free(g);
        CHECK(i == 1 && ag_test_live() == live);
    }
    CHECK(n > 50 && as_it_was(dir, &before));
    restore(dir, &fresh);
    for (i = 0; good[i].file; i++) {
        now_at = P("%s is '%S', and that is all right", good[i].file, good[i].text, strcspn(good[i].text, "\n"));
        file = P("%s/%s", own, good[i].file), puts_to(file, good[i].text);
        lonely = put_raw(dir, AGIT_BLOB, "nobody names it\n", 16);
        g = opened(dir);
        CHECK(!cmd(g, 0, "gc --prune=now") && agit_exists(g, &side) == 1 && !agit_exists(g, &lonely) && holds(file, good[i].text));
        agit_free(g);
        restore(dir, &fresh);
    }
    done(&t);
}

static void every_ref(void) { /* fsck: each ref is read on its own, and whatever is wrong with some, what the others lead to is followed */
    static const char *const places[] = {"refs/heads/a", "refs/tags/a", "refs/remotes/origin/HEAD", "refs/odd/a", 0};
    static const struct {
        const char *text, *says;
    } ways[] = {{"ref: ../config\n", "leads to '../config', no name of a ref"}, {"ref:\n", "leads to '', no name of a ref"}, {"ref: refs/heads/b..c\n", "leads to 'refs/heads/b..c', no name of a ref"}, {"ref: config\n", "leads to 'config', no name of a ref"}, {"ref: foo/bar\n", "leads to 'foo/bar', no name of a ref"},
                {"ref: \033[2J\n", "leads to ' [2J', no name of a ref"}, {"ref: refs/heads/none\n", "is damaged: it leads to 'refs/heads/none', and that is not there"}, {"ref: ORIG_HEAD\n", "is damaged: it leads to 'ORIG_HEAD', and that is not there"}, {"corrupt\n", "' is damaged"}, {0, 0}};
    static const struct {
        const char *file, *text, *says;
        int list; /* what nobody names is still known */
    } first[] = {{"refs/heads/a", "ref: refs/heads/a\n", "the symbolic ref 'refs/heads/a' leads nowhere", 1}, {"refs/heads/a", "ref: config\n", "leads to 'config', no name of a ref", 1}, {"refs/heads/a", "corrupt\n", "the ref 'refs/heads/a' is damaged", 1},
                 {"refs/heads/a..b", "x\n", "'refs/heads/a..b' is no name of a ref", 1}, {"refs/heads/.a", "x\n", "'refs/heads/.a' is no name of a ref", 1}, {"worktrees/w/HEAD", "corrupt\n", "/.git/worktrees/w/HEAD' is damaged", 1}, {"worktrees/w/HEAD", "ref: HEAD\n", "/.git/worktrees/w/HEAD' leads nowhere", 1},
                 {"worktrees/w/HEAD", "ref: refs/tags/none\n", "/.git/worktrees/w/HEAD is damaged: it leads to 'refs/tags/none'", 1}, {"worktrees/w/HEAD", ZEROS "\n", "/.git/worktrees/w/HEAD is all zeros", 1},
                 {"packed-refs", "corrupt\n", "packed-refs' is damaged", 0}, {"index", "corrupt", "the index is damaged", 0}, {"worktrees/w/index", "corrupt", "the index is damaged", 0}, {0, 0, 0, 0}};
    const char *dir = P("%s/r4-p1-02", W), *own = P("%s/.git", dir), *file, *want[6];
    agit_oid side, tree_id, zero, none, lonely, id, by_log, by_head, staged;
    tree fresh = {0};
    text t = {0};
    seen names;
    char *large;
    agit *g;
    int64_t live, n;
    int i, k, more;
    add_side(dir, &side);
    lonely = put_raw(dir, AGIT_BLOB, "nobody names it\n", 16);
    walk(&fresh, dir, 1), g = opened(dir);
    for (k = 0; places[k]; k++) {
        file = P("%s/%s", own, places[k]);
        for (i = 0; ways[i].text; i++) {
            now_at = P("%s is '%S'", places[k], ways[i].text, strcspn(ways[i].text, "\n"));
            puts_to(file, ways[i].text);
            CHECK(faults(dir, "--json fsck --strict", ways[i].says) == 1 && faults(dir, "--json fsck --no-dangling", places[k]) == 1 && cmd(g, 0, "fsck") == 1);
            CHECK(!cmd(g, &t, "branch -a") && strstr(t.p, "* main\n") && !cmd(g, 0, "log --all") && !cmd(g, 0, "tag")); /* these leave it out */
            ag_unlink(U, file);
            CHECK(!cmd(g, 0, "fsck --strict"));
        }
        now_at = P("%s leads to a branch", places[k]);
        puts_to(file, "ref: refs/heads/side\n");
        CHECK(!faults(dir, "--json fsck --strict", 0) && !cmd(g, 0, "gc --no-prune"));
        restore(dir, &fresh);
    }
    now_at = "what a handle remembers";
    memset(&names, 0, sizeof names);
    puts_to(P("%s/refs/heads/a", own), "corrupt\n"), CODE(0, agit_ref_each(g, 0, each, &names)), CHECK(g->bad_refs);
    ag_unlink(U, P("%s/refs/heads/a", own)), CODE(0, agit_ref_each(g, 0, each, &names)), CHECK(!g->bad_refs);
    done(&names.t);
    now_at = "what is no ref";
    puts_to(P("%s/refs/heads/x.lock", own), ""), puts_to(P("%s/MERGE_HEAD", own), NOWHERE "\n"), puts_to(P("%s/FETCH_HEAD", own), NOWHERE "\t\tbranch 'x' of y\n");
    CHECK(!faults(dir, "--json fsck --strict", 0));
    agit_free(g), restore(dir, &fresh);
    /* five things are wrong, in the commit of HEAD, in another branch, in the log, in the other working tree, in the index; the first one hid them all */
    memset(&zero, 0, sizeof zero), memset(&none, 0x66, sizeof none);
    g = opened(dir);
    CODE(0, agit_rev_parse(g, "HEAD^{tree}", &tree_id));
    agit_free(g);
    id = child_of(dir, &tree_id, &zero), by_head = commit_of(dir, &none);
    none.b[0] = 0x67, by_log = commit_of(dir, &none);
    puts_to(P("%s/staged", dir), "staged\n"), CHECK(!in(dir, 0, "add staged")), staged = object_id(AGIT_BLOB, "staged\n", 7), ag_unlink(U, loose_path(dir, &staged));
    puts_to(P("%s/refs/heads/main", own), P("%H\n", &id)), puts_to(P("%s/refs/heads/z", own), ZEROS "\n"), puts_to(P("%s/logs/HEAD", own), P(ZEROS " %H A <a@b> 1 +0000\tx\n", &by_log)), puts_to(P("%s/worktrees/w/HEAD", own), P("%H\n", &by_head));
    want[0] = P("{\"id\":\"%H\",\"message\":\"it names an object that is all zeros\"}", &id), want[1] = "the ref 'refs/heads/z' names it", want[2] = P("{\"id\":\"%H\",\"message\":\"this object is missing\"}", &none);
    none.b[0] = 0x66, want[3] = P("{\"id\":\"%H\",\"message\":\"this object is missing\"}", &none), want[4] = P("{\"id\":\"%H\",\"message\":\"this object is missing\"}", &staged);
    fresh.n = 0, walk(&fresh, dir, 1);
    CHECK(faults(dir, "--json fsck --strict", 0) == 5);
    for (i = 0; first[i].file; i++) {
        now_at = P("%s is '%S', and more is wrong", first[i].file, first[i].text, strcspn(first[i].text, "\n"));
        puts_to(P("%s/%s", own, first[i].file), first[i].text);
        for (k = 0; k < 2; k++) {
            g = opened(dir);
            CHECK(cmd(g, &t, k ? "--json fsck --no-dangling" : "--json fsck --strict") == 1 && strstr(t.p, "\"ok\":true") && strstr(t.p, "\"clean\":false") && strstr(t.p, first[i].says));
            CHECK(strstr(t.p, want[0]) && strstr(t.p, want[1]) && strstr(t.p, want[2]));
            CHECK((!strcmp(first[i].file, "worktrees/w/HEAD") || strstr(t.p, want[3])) && (!strcmp(first[i].file, "index") || strstr(t.p, want[4])));
            CHECK(!strstr(t.p, P("{\"type\":\"blob\",\"id\":\"%H\"}", &lonely)) == (k || !first[i].list)); /* unless something that names objects cannot be read */
            agit_free(g);
        }
        if (i == 0 || !strcmp(first[i].file, "packed-refs"))
            for (n = 0, more = 1; more; n += 1 + n / 40) {
                now_at = P("%s, allocation %l fails", first[i].file, n);
                live = ag_test_live(), g = opened(dir), ag_test_fail_at(n, -1);
                k = cmd(g, 0, "--json fsck --strict"), more = ag_test_count(0) > n;
                ag_test_fail_at(-1, -1);
                CHECK(k == 1 && cmd(g, &t, "--json fsck --strict") == 1 && strstr(t.p, want[0]) && strstr(t.p, want[1]));
                agit_free(g);
                CHECK(ag_test_live() == live);
            }
        restore(dir, &fresh);
    }
    now_at = "FETCH_HEAD is too large, and more is wrong"; /* the log and the index are read all the same */
    large = (char *)ag_alloc(U, ((size_t)1 << 26) + 1), memset(large, '\n', ((size_t)1 << 26) + 1);
    put(P("%s/FETCH_HEAD", own), large, ((size_t)1 << 26) + 1), ag_free(large);
    CHECK(in(dir, &t, "--json fsck --strict") == 1 && strstr(t.p, "/.git/FETCH_HEAD") && strstr(t.p, want[0]) && strstr(t.p, want[1]) && strstr(t.p, want[2]) && strstr(t.p, want[3]) && strstr(t.p, want[4]) && strstr(t.p, "\"dangling\":[]"));
    ag_unlink(U, P("%s/FETCH_HEAD", own)), done(&t);
}

/* gc in each way fails, and nothing below dir changes */
static int gc_refuses(const char *at, const char *dir) {
    static const char *const lines[] = {"gc --prune=now", "--json gc --prune=now", "gc", "gc --no-prune", 0};
    tree before = {0};
    int i, ok = 1;
    walk(&before, dir, 1);
    for (i = 0; lines[i]; i++) ok &= in(at, 0, lines[i]) == 1 && as_it_was(dir, &before);
    return ok && clean(dir);
}
static void refs_when_cancelled(agit *g, void *arg) {
    size_t n;
    (void)arg, g->rt->cancel = 1, ag_refs(g, "refs/", &n);
}

static void refs_behind_links(void) { /* a link below refs/ can lead anywhere: it is an error of its own; nothing behind it is read, shown, written or removed */
    static const struct {
        const char *at, *to; /* "/x": x in the directory outside */
    } ways[] = {{"refs/heads/ext", "/"}, {"refs/heads/ext", "/victim"}, {"refs/heads/ext", "/notes"}, {"refs/heads/ext", "."}, {"refs/heads/ext", ".."}, {"refs/heads/ext", "main"}, {"refs/heads/ext", "nowhere"}, {"refs/heads/ext", "../../info/more"}, {"refs/tags", "/"},
                {"refs/ext", "/"}, {"refs/bisect", "/"}, {"worktrees/w/refs/bisect", "/"}, {"worktrees/w/refs/worktree", "/victim"}, {"worktrees/w/refs/rewritten", "."}, {"worktrees/w/refs", "/"}, {0, 0}};
    const char *dir = P("%s/r5-p0-01", W), *own = P("%s/.git", dir), *out = P("%s/r5-p0-01.out", W), *file;
    agit_oid side, id, lonely;
    tree fresh = {0}, theirs = {0};
    text t = {0};
    seen names;
    agit *g;
    int64_t live, n;
    int i, k, more, main_tree;
    add_side(dir, &side), memset(&names, 0, sizeof names);
    now_at = "cancelled", CODE(AGIT_ERR_CANCELLED, run_in(dir, refs_when_cancelled, 0));
    puts_to(P("%s/victim", out), P("%H\n", &side)), puts_to(P("%s/notes", out), "ref: SECRET\n"), puts_to(P("%s/.hidden", out), "SECRET\n"), puts_to(P("%s/bisect/victim", out), "ref: SECRET\n"), puts_to(P("%s/info/more/victim", own), P("%H\n", &side));
    lonely = put_raw(dir, AGIT_BLOB, "nobody names it\n", 16), walk(&fresh, dir, 1), walk(&theirs, out, 1);
    if (!ag_symlink(U, "nowhere", P("%s/link", W))) return; /* Windows, when this user may not make links: interop_parity.py has junctions */
    for (i = 0; ways[i].at; i++) {
        file = P("%s/%s", own, ways[i].at), main_tree = !ag_starts(ways[i].at, "worktrees");
        now_at = P("%s -> %s", ways[i].at, ways[i].to);
        ag_mkparents(U, file), ag_rmtree(U, file);
        CHECK(!!ag_symlink(U, *ways[i].to == '/' ? P("%s%s", out, ways[i].to) : ways[i].to, file));
        CHECK(gc_refuses(dir, dir));
        CHECK(faults(dir, "--json fsck --strict", P(ag_ends(ways[i].at, "w/refs") ? "/%s' is a symbolic link, and not followed" : "%s/' is a symbolic link, and not followed", ways[i].at)) == 1);
        puts_to(P("%s/refs/heads/z", own), ZEROS "\n");
        CHECK(in(dir, &t, "--json fsck --strict") == 1 && strstr(t.p, "the ref 'refs/heads/z' names it") && !strstr(t.p, "SECRET") && !strstr(t.p, "hidden") && !strstr(t.p, "victim") && !strstr(t.p, "notes") && !strstr(t.p, "ext/ext"));
        CHECK((!strstr(t.p, P("{\"type\":\"blob\",\"id\":\"%H\"}", &lonely))) == ag_ends(ways[i].at, "w/refs")); /* nobody knows what all of its refs name */
        ag_unlink(U, P("%s/refs/heads/z", own));
        g = opened(dir), names.t.n = 0;
        puts_to(P("%s/refs/remotes/origin/HEAD", own), P("ref: %s\n", ways[i].at)), puts_to(P("%s/packed-refs", own), P("%H %s\n%H %s/victim\n", &side, main_tree ? ways[i].at : "refs/heads/ext", &side, main_tree ? ways[i].at : "refs/heads/ext"));
        CODE(0, agit_ref_each(g, 0, each, &names)), CHECK(strstr(names.t.p, "refs/heads/main ") && (!strstr(names.t.p, "victim")) == main_tree && (!main_tree || !strstr(names.t.p, P("%s ", ways[i].at))));
        CHECK(g->bad_refs);
        if (main_tree) {
            CODE(AGIT_ERR_CORRUPT, agit_ref_read(g, P("%s/victim", ways[i].at), &id));
            CHECK((cmd(g, 0, "branch ext/new") || !ag_starts(ways[i].at, "refs/heads/")) && cmd(g, 0, "branch -D ext/victim"));
            puts_to(P("%s/HEAD", own), P("ref: %s/notes\n", ways[i].at));
            CHECK(in(dir, &t, "--json fsck") == 1 && !strstr(t.p, "SECRET"));
        }
        agit_free(g), restore(dir, &fresh);
        CHECK(as_it_was(out, &theirs) && !in(dir, 0, "fsck --strict"));
    }
    now_at = "every allocation, with a link";
    CHECK(!!ag_symlink(U, out, P("%s/refs/heads/ext", own))), fresh.n = 0, walk(&fresh, dir, 1);
    for (n = 0, more = 1; more; n++) {
        live = ag_test_live(), g = opened(dir), ag_test_fail_at(n, -1);
        i = cmd(g, 0, n & 1 ? "fsck" : "gc --prune=now"), more = ag_test_count(0) > n;
        ag_test_fail_at(-1, -1), agit_free(g);
        CHECK(i == 1 && ag_test_live() == live);
    }
    CHECK(n > 50 && as_it_was(dir, &fresh) && as_it_was(out, &theirs)), ag_unlink(U, P("%s/refs/heads/ext", own));
    now_at = "directories with two links each to the next one";
    for (i = 0; i < 20; i++)
        for (k = 0; k < 2; k++) file = P("%s/refs/heads/dag/%d/%d", own, i, k), ag_mkparents(U, file), CHECK(!!ag_symlink(U, P("../%d", i + 1), file));
    n = ag_test_count(0), CHECK(faults(dir, "--json fsck --strict", "refs/heads/dag/19/1/' is a symbolic link") == 40 && gc_refuses(dir, dir) && ag_test_count(0) - n < 100000);
    ag_rmtree(U, P("%s/refs/heads/dag", own));
    now_at = "refs/ itself is a link"; /* as git-new-workdir makes it: the files are those of another repository */
    ag_rename(U, P("%s/refs", own), P("%s/refs", out)), CHECK(!!ag_symlink(U, P("%s/refs", out), P("%s/refs", own)));
    theirs.n = 0, walk(&theirs, out, 1);
    CHECK(gc_refuses(dir, dir) && in(dir, 0, "rev-parse side") == 1 && in(dir, 0, "branch -D side") == 1 && in(dir, 0, "commit --allow-empty -m x") == 1 && faults(dir, "--json fsck --strict", "/refs' is a symbolic link, and not followed") > 0 && as_it_was(out, &theirs));
    done(&t), done(&names.t);
}

static void refs_of_each_tree(void) { /* refs/bisect, refs/worktree and refs/rewritten of every working tree count, wherever gc and fsck are started */
    static const char *const names[] = {"refs/bisect/bad", "refs/worktree/a/b", "refs/rewritten/x", 0}, *const homes[] = {"", "worktrees/w/", 0};
    static const char *const bad[] = {"corrupt\n", "", ZEROS "\n", NOWHERE "\n", "ref: ../config\n", "ref: HEAD~\n", 0};
    const char *dir = P("%s/r5-p1-01", W), *own = P("%s/.git", dir), *packed = P("%s/packed-refs", own), *view[2], *file, *shown;
    agit_oid side, main_id;
    tree fresh = {0};
    text t = {0};
    agit *g;
    int64_t live, n;
    int h, i, k, v, more;
    add_side(dir, &side);
    view[0] = dir, view[1] = P("%s.w", dir), puts_to(P("%s/.git", view[1]), P("gitdir: %s/worktrees/w\n", own));
    CHECK(!in(dir, 0, "branch -D side") && is(view[1], "rev-parse --git-dir", P("%s/worktrees/w\n", own)));
    walk(&fresh, dir, 1);
    for (h = 0; homes[h]; h++)
        for (i = 0; names[i]; i++)
            for (v = 0; v < 2; v++) {
                now_at = P("%s%s, from the %s tree", homes[h], names[i], v ? "other" : "main");
                file = P("%s/%s%s", own, homes[h], names[i]), shown = P("%s%s", h == v ? "" : P("%s/%s", own, homes[h]), names[i]);
                puts_to(file, P("%H\n", &side));
                for (k = 0; k < 4; k++) CHECK(!in(view[(v + k) & 1], 0, k < 2 ? "gc --prune=now" : "fsck --strict") && holds(file, P("%H\n", &side)) && !in(dir, 0, P("cat-file -e %H", &side)) && !strstr(ag_slurp(U, packed, 1 << 20, 0), names[i]));
                for (k = 0; bad[k]; k++) {
                    now_at = P("%s%s is '%S', from the %s tree", homes[h], names[i], bad[k], strcspn(bad[k], "\n"), v ? "other" : "main");
                    puts_to(file, bad[k]);
                    CHECK(gc_refuses(view[v], dir) && faults(view[v], "--json fsck --strict", P("'%s'", shown)) == 1 + (k == 3) && in(view[v], 0, "fsck --no-dangling") == 1 && !in(dir, 0, P("cat-file -e %H", &side)));
                }
                now_at = P("%s%s leads to a branch that has gone", homes[h], names[i]);
                puts_to(file, "ref: refs/heads/gone\n");
                CHECK(!in(view[v], 0, "gc --prune=now") && faults(view[v], "--json fsck --strict", P("%s is damaged: it leads to 'refs/heads/gone'", shown)) == 1 && in(dir, 0, P("cat-file -e %H", &side)) == 1);
                restore(dir, &fresh);
            }
    now_at = "one that is in packed-refs already"; /* nobody puts them there now; a file of the same name in another tree is another ref */
    g = opened(dir), CODE(0, agit_rev_parse(g, "HEAD", &main_id)), agit_free(g);
    puts_to(P("%s/worktrees/w/refs/worktree/a", own), P("%H\n", &main_id)), puts_to(packed, P("%H refs/worktree/a\n%H refs/worktree/b\n", &side, &side)), puts_to(P("%s/worktrees/w/refs/worktree/b", own), P("%H\n", &side));
    for (v = 0; v < 2; v++) CHECK(!in(view[!v], 0, "gc --prune=now") && strstr(ag_slurp(U, packed, 1 << 20, 0), P("%H refs/worktree/a\n%H refs/worktree/b\n", &side, &side)) && has(P("%s/worktrees/w/refs/worktree/b", own)) && holds(P("%s/worktrees/w/refs/worktree/a", own), P("%H\n", &main_id)) && is(dir, "rev-parse refs/worktree/a", P("%H\n", &side)));
    restore(dir, &fresh);
    now_at = "every allocation, from the other tree";
    file = P("%s/refs/worktree/a", own), puts_to(file, P("%H\n", &side));
    for (n = 0, more = 1; more; n += 1 + n / 30) {
        live = ag_test_live(), g = opened(view[1]), ag_test_fail_at(n, -1);
        i = cmd(g, 0, "gc --prune=now"), more = ag_test_count(0) > n;
        ag_test_fail_at(-1, -1);
        CHECK((i == 0 || more) && agit_exists(g, &side) == 1);
        agit_free(g), CHECK(ag_test_live() == live && holds(file, P("%H\n", &side)));
    }
    CHECK(n > 50 && clean(dir)), done(&t);
}

static void what_files_hide(void) { /* the file of a ref counts and not packed-refs, also when nothing can be done with the file */
    static const char *const places[] = {"refs/heads/old", "refs/remotes/origin/HEAD", "refs/tags/old", "refs/odd/x/y", 0};
    static const struct {
        const char *text;
        int code;
    } ways[] = {{"ref: refs/heads/gone\n", AGIT_ERR_NOTFOUND}, {"corrupt\n", AGIT_ERR_CORRUPT}, {"", AGIT_ERR_CORRUPT}, {"ref: ../config\n", AGIT_ERR_SECURITY}, {"ref: refs/heads/ring\n", AGIT_ERR_LIMIT}, {0, 0}};
    static const char *const bad[] = {"%H config\n", "%H foo/bar\n", "%H HEAD\n", "%H refs\n", "%H refs/\n", "%H refs/heads/a..b\n", "%H refs/heads/z\n^%H\n^%H\n", "%H refs/heads/z\n^" ZEROS "\n^" NOWHERE "\n", "^%H\n", "# x\n^%H\n", ZEROS " config\n", 0};
    const char *dir = P("%s/r5-p1-02", W), *own = P("%s/.git", dir), *packed = P("%s/packed-refs", own), *file, *all = "# pack-refs with: peeled fully-peeled sorted \n";
    agit_oid side, main_id, tag, blob, id;
    tree fresh = {0};
    text t = {0};
    seen names;
    agit *g;
    int i, k;
    add_side(dir, &side), memset(&names, 0, sizeof names);
    CHECK(!in(dir, 0, "branch -D side"));
    g = opened(dir), CODE(0, agit_rev_parse(g, "HEAD", &main_id)), CODE(0, agit_ref_read(g, "refs/tags/v2", &tag)), agit_free(g);
    for (k = 0; k < 4; k++) all = P("%s%H %s\n", all, &side, places[k == 0 ? 0 : k == 1 ? 3 : k == 2 ? 1 : 2]);
    puts_to(packed, all), walk(&fresh, dir, 1);
    g = opened(dir);
    for (k = 0; places[k]; k++)
        for (i = 0; ways[i].text; i++) {
            now_at = P("%s is '%S'", places[k], ways[i].text, strcspn(ways[i].text, "\n"));
            file = P("%s/%s", own, places[k]);
            CODE(0, agit_ref_read(g, places[k], &id)), CHECK(ag_oid_eq(&id, &side));
            if (i == 4) puts_to(P("%s/refs/heads/ring", own), "ref: refs/heads/ring\n");
            puts_to(file, ways[i].text), names.t.n = 0;
            CODE(ways[i].code, agit_ref_read(g, places[k], &id));
            CODE(0, agit_ref_each(g, 0, each, &names)), CHECK(!strstr(names.t.p, P("%s ", places[k])) && strstr(names.t.p, places[(k + 1) % 4]) && strstr(names.t.p, "refs/heads/main ") && g->bad_refs == (i > 0));
            CHECK(!cmd(g, &t, "branch -a") && strstr(t.p, "* main\n") && (!strstr(t.p, "  old\n")) == !k && !cmd(g, 0, "log --all") && cmd(g, 0, "gc --prune=now") == (i > 0));
            CHECK((i == 0) != !strcmp(ag_slurp(U, packed, 1 << 20, 0), all) && agit_exists(g, &side) == 1);
            restore(dir, &fresh), names.t.n = 0;
            CODE(0, agit_ref_each(g, 0, each, &names)), CHECK(strstr(names.t.p, P("%s ", places[k]))); /* when the file has gone, the other one is seen again */
        }
    for (k = 0; k < 2; k++)
        for (i = 0; bad[i]; i++) {
            now_at = P("packed-refs has '%s'%s", bad[i], k ? " behind others" : "");
            puts_to(packed, P("%s%s", k ? all : "", P(bad[i], &side, &side, &side)));
            if (k && strchr("^#", *bad[i])) puts_to(packed, P("%H refs/heads/y\n^%H\n%s", &side, &side, P(bad[i], &side)));
            CHECK(gc_refuses(dir, dir) && faults(dir, "--json fsck --strict", "/packed-refs' is damaged") >= 1);
            CODE(AGIT_ERR_CORRUPT, agit_ref_each(g, 0, each, &names)), CODE(AGIT_ERR_CORRUPT, agit_ref_read(g, "refs/heads/old", &id)), CODE(0, agit_ref_read(g, "HEAD", &id));
            restore(dir, &fresh), CODE(0, agit_ref_each(g, 0, each, &names));
        }
    agit_free(g);
    for (k = 0; k < 2; k++) {
        now_at = P("what packed-refs says of a tag, %s", k ? "branch -D" : "gc"); /* it is not believed, only what the tag says itself */
        ag_unlink(U, P("%s/refs/tags/v2", own));
        puts_to(packed, P("%H refs/heads/old\n^" NOWHERE "\n%H refs/heads/z\n%H refs/tags/v2\n^" ZEROS "\n", &side, &side, &tag));
        CHECK(!in(dir, 0, k ? "branch -D z" : "gc --prune=now") && strstr(ag_slurp(U, packed, 1 << 20, 0), P("%H refs/tags/v2\n^%H\n", &tag, &main_id)) && !strstr(ag_slurp(U, packed, 1 << 20, 0), "^" NOWHERE) && !strstr(ag_slurp(U, packed, 1 << 20, 0), "^" ZEROS));
        restore(dir, &fresh);
    }
    now_at = "refs that cannot be listed, and HEAD is no commit"; /* it is not left to the branch that nobody looks at */
    blob = put_raw(dir, AGIT_BLOB, "no commit\n", 10), puts_to(P("%s/refs/heads/main", own), P("%H\n", &blob));
    for (file = P("%s/refs/heads/a", own), i = 0; i < 66; i++) file = P("%s/a", file);
    ag_mkdirs(U, file), CHECK(faults(dir, "--json fsck --strict", "HEAD is no commit") >= 2 && faults(dir, "--json fsck --strict", "is too deep") >= 2);
    done(&t), done(&names.t);
}

typedef struct odd_write { /* what no command does: each looks at the ref before */
    const char *name;
    int how;
} odd_write;
static void write_oddly(agit *g, void *arg) {
    const odd_write *w = (const odd_write *)arg;
    agit_oid id;
    if (w->how == 0) ag_ref_del(g, w->name, 0);
    if (w->how == 1) ag_symref_set(g, w->name, "refs/heads/main", "x");
    if (w->how == 2) ag_ref_set(g, w->name, (ag_rev(g, "side", &id), &id), 0, "x");
    if (w->how == 3) ag_head_detach(g, (ag_rev(g, "side", &id), &id), "x");
}

static void files_behind_links(void) { /* a link in place of a log, above it, or of what gc removes: what is behind it stays as it is, and so do the refs */
    static const struct {
        const char *at, *to; /* to: in the directory outside */
        const char *lines[6]; /* each of them fails and changes nothing */
    } ways[] = {{"logs/HEAD", "", {"commit --allow-empty -m x", "reset --soft side", "checkout side", "checkout --detach", 0, 0}},
                {"logs/HEAD", "/victim", {"commit --allow-empty -m x", "reset --soft side", 0, 0, 0, 0}},
                {"logs/HEAD", "/nowhere", {"commit --allow-empty -m x", "checkout --detach", 0, 0, 0, 0}},
                {"logs", "", {"commit --allow-empty -m x", "branch new", "branch -D side", "branch -m side new", "branch -f side main", 0}},
                {"logs/refs", "", {"commit --allow-empty -m x", "branch new", "branch -D side", "branch -m side new", 0, 0}},
                {"logs/refs/heads/main", "", {"commit --allow-empty -m x", "reset --soft side", "branch -m main new", 0, 0, 0}},
                {"logs/refs/heads/ext", "", {"branch ext/new", "branch -D ext/victim", "branch -m side ext/new", "branch -m ext/victim new", "branch -M side ext/victim", "branch -f ext/victim side"}},
                {"logs/refs/heads/ext/victim", "/victim", {"branch -D ext/victim", "branch -M side ext/victim", "branch -f ext/victim side", 0, 0, 0}},
                {"logs/refs/heads/new", "", {"branch new", "branch -m side new", "checkout -b new", 0, 0, 0}},
                {"refs/heads/out", "", {"branch out/new/a", "branch -D out/new/a", "branch -D out/victim", "branch -m side out/new/a", "checkout -b out/new/a", 0}},
                {0, 0, {0, 0, 0, 0, 0, 0}}};
    const char *dir = P("%s/r6-p0-01", W), *own = P("%s/.git", dir), *out = P("%s/r6-p0-01.out", W), *graphs = P("%s/objects/info/commit-graphs", own), *file, *line;
    agit_oid side, id;
    tree fresh = {0}, theirs = {0}, refs = {0}, logs = {0};
    agit *g;
    int64_t live, n;
    int i, k, more;
    add_side(dir, &side);
    CHECK(!in(dir, 0, "config core.logallrefupdates true") && !in(dir, 0, "branch ext/victim side") && !in(dir, 0, "commit --allow-empty -m second"));
    puts_to(P("%s/victim", out), "precious\n"), puts_to(P("%s/refs/heads/side", out), "precious\n"), puts_to(P("%s/commit-graphs/db", out), "precious\n"), puts_to(P("%s/commit-graph", out), "precious\n"), puts_to(P("%s/packs", out), "precious\n");
    walk(&theirs, out, 1), walk(&fresh, dir, 1);
    now_at = "what gc removes besides objects";
    for (i = 0; i < 3; i++) { /* a file, nothing at all, a directory */
        if (i != 1) puts_to(i ? P("%s/a/b", graphs) : graphs, "x\n");
        put_raw(dir, AGIT_BLOB, "nobody names it\n", 16), CHECK(!in(dir, 0, "gc --prune=now") && !has(graphs) && !in(dir, 0, "fsck --strict"));
    }
    restore(dir, &fresh);
    now_at = "directories that are in the way of a file"; /* real ones make room, as before */
    file = P("%s/logs/refs/heads/new", own);
    for (i = 0; i < 2; i++) {
        puts_to(P("%s/gone", file), "x\n"), ag_mkdirs(U, P("%s/refs/heads/new/a/b", own));
        CHECK(!in(dir, 0, i ? "branch -m ext/victim new" : "branch new side") && holds(P("%s/refs/heads/new", own), P("%H\n", &side)) && has(file) && !ag_isdir(U, file) && !in(dir, 0, "rev-parse new@{0}")), restore(dir, &fresh);
    }
    CHECK(!in(dir, 0, "branch -m ext/victim ext/victim/below") && has(P("%s/logs/refs/heads/ext/victim/below", own)) && is(dir, "rev-parse ext/victim/below", P("%H\n", &side))), restore(dir, &fresh);
    if (!ag_symlink(U, "nowhere", P("%s/link3", W))) return; /* Windows, when this user may not make links: interop_parity.py has junctions */
    for (i = 0; ways[i].at; i++)
        for (k = 0; k < 6 && (line = ways[i].lines[k]) != 0; k++) {
            now_at = P("%s -> %s, %s", ways[i].at, ways[i].to, line);
            file = P("%s/%s", own, ways[i].at), ag_mkparents(U, file), ag_rmtree(U, file);
            CHECK(!!ag_symlink(U, P("%s%s", out, ways[i].to), file));
            refs.n = logs.n = 0, walk(&refs, P("%s/refs", own), 1), walk(&logs, P("%s/logs", own), 1);
            g = opened(dir), CHECK(cmd(g, 0, line) == 1 && strstr(agit_error(g), *ways[i].at == 'l' ? "is a symbolic link, and not followed" : "is damaged")), agit_free(g);
            CHECK(as_it_was(out, &theirs) && as_it_was(P("%s/refs", own), &refs) && holds(P("%s/HEAD", own), "ref: refs/heads/main\n") && clean(dir));
            CHECK(as_it_was(P("%s/logs", own), &logs));
            CHECK(gc_refuses(dir, dir) && as_it_was(out, &theirs));
            restore(dir, &fresh);
        }
    for (i = 0; i < 2; i++)
        for (k = 0; k < 4; k++) {
            odd_write w;
            w.name = i ? "HEAD" : "refs/heads/out/new/a", w.how = k;
            if (!i && k == 3) continue;
            now_at = P("%s is behind a link, and written in the way %d", w.name, k);
            file = P("%s/%s", own, i ? "HEAD" : "refs/heads/out"), ag_unlink(U, file), CHECK(!!ag_symlink(U, i ? P("%s/victim", out) : out, file));
            CODE(AGIT_ERR_CORRUPT, run_in(dir, write_oddly, &w)), CHECK(has(file) && as_it_was(out, &theirs) && clean(dir)), restore(dir, &fresh);
        }
    now_at = "a log that is not read";
    CHECK(!in(dir, 0, "rev-parse HEAD@{1}")), file = P("%s/logs/HEAD", own), ag_unlink(U, file), CHECK(!!ag_symlink(U, P("%s/victim", out), file));
    CHECK(in(dir, 0, "rev-parse HEAD@{1}") == 1 && !in(dir, 0, "log -1") && !in(dir, 0, "status")), restore(dir, &fresh);
    now_at = "the log of another working tree";
    file = P("%s/worktrees/w/logs/HEAD", own), puts_to(P("%s.w/.git", dir), P("gitdir: %s/worktrees/w\n", own)), ag_mkparents(U, file), CHECK(!!ag_symlink(U, out, file));
    CHECK(in(P("%s.w", dir), 0, "checkout --detach side") == 1 && as_it_was(out, &theirs)), restore(dir, &fresh);
    for (i = 0; i < 2; i++) {
        now_at = i ? "objects/info is a link" : "objects/info/commit-graphs is a link";
        put_raw(dir, AGIT_BLOB, "nobody names it\n", 16), file = i ? P("%s/objects/info", own) : graphs, ag_rmtree(U, file), ag_mkparents(U, file), CHECK(!!ag_symlink(U, i ? out : P("%s/commit-graphs", out), file));
        CHECK(i ? gc_refuses(dir, dir) : !in(dir, 0, "gc --prune=now") && !has(file) && !in(dir, 0, "fsck --strict")), CHECK(as_it_was(out, &theirs));
        restore(dir, &fresh);
    }
    now_at = "every allocation";
    file = P("%s/logs/refs/heads/ext", own), ag_rmtree(U, file), CHECK(!!ag_symlink(U, out, file));
    refs.n = 0, walk(&refs, P("%s/refs", own), 1);
    for (k = 0; k < 3; k++) {
        for (n = 0, more = 1; more; n++) {
            live = ag_test_live(), g = opened(dir), ag_test_fail_at(n, -1);
            i = cmd(g, 0, k == 0 ? "branch -D ext/victim" : k == 1 ? "branch -m side ext/new" : "branch ext/new"), more = ag_test_count(0) > n;
            ag_test_fail_at(-1, -1), agit_free(g);
            CHECK(i == 1 && ag_test_live() == live);
        }
        CHECK(n > 20 && as_it_was(out, &theirs) && as_it_was(P("%s/refs", own), &refs));
    }
    g = opened(dir);
    CODE(0, agit_ref_read(g, "refs/heads/ext/victim", &id)), CHECK(ag_oid_eq(&id, &side)), agit_free(g);
}

static void refs_into_a_tree(void) { /* a branch that leads to BISECT_HEAD, say, leads to another one in each working tree: all of them count, wherever gc is started */
    static const char *const names[] = {"BISECT_HEAD", "NOTES_MERGE_HEAD", "ORIG_HEAD", "X_HEAD", "refs/worktree/x", "refs/bisect/a/b", 0}, *const homes[] = {"", "worktrees/w/", 0}, *const from[] = {"refs/heads/sym", "refs/remotes/origin/HEAD", "refs/tags/sym", 0};
    static const char *const bad[] = {"corrupt\n", "", ZEROS "\n", NOWHERE "\n", "ref: ../config\n", "ref: refs/heads/sym\n", 0};
    const char *dir = P("%s/r6-p1-01", W), *own = P("%s/.git", dir), *view[2], *file, *sym;
    agit_oid side;
    tree fresh = {0};
    agit *g;
    int h, i, k, v;
    add_side(dir, &side);
    view[0] = dir, view[1] = P("%s.w", dir), puts_to(P("%s/.git", view[1]), P("gitdir: %s/worktrees/w\n", own));
    CHECK(!in(dir, 0, "branch -D side")), walk(&fresh, dir, 1);
    for (h = 0; homes[h]; h++)
        for (i = 0; names[i]; i++)
            for (v = 0; v < 2; v++) {
                file = P("%s/%s%s", own, homes[h], names[i]);
                for (k = 0; k < 4; k++) { /* 3: nothing leads to it */
                    now_at = P("%s leads to %s%s, from the %s tree", k < 3 ? from[k] : "nothing", homes[h], names[i], v ? "other" : "main");
                    sym = k < 3 ? P("%s/%s", own, from[k]) : 0, puts_to(file, P("%H\n", &side));
                    if (sym) puts_to(sym, P("ref: %s\n", names[i]));
                    CHECK(!in(view[v], 0, "gc --prune=now") && !in(view[!v], 0, "gc --prune=now") && !in(view[v], 0, "gc --prune=now"));
                    CHECK(!in(dir, 0, P("cat-file -e %H", &side)) && holds(file, P("%H\n", &side)) && (!sym || holds(sym, P("ref: %s\n", names[i]))) && !faults(view[h], "--json fsck --strict", 0));
                    CHECK(!sym || is(view[h], P("rev-parse %s", from[k]), P("%H\n", &side)));
                    restore(dir, &fresh);
                }
                for (k = 0; bad[k]; k++) {
                    now_at = P("refs/heads/sym leads to %s%s, and that is '%S', from the %s tree", homes[h], names[i], bad[k], strcspn(bad[k], "\n"), v ? "other" : "main");
                    puts_to(P("%s/refs/heads/sym", own), P("ref: %s\n", names[i])), puts_to(file, bad[k]);
                    CHECK(gc_refuses(view[v], dir) && faults(view[h], "--json fsck --strict", 0) > 0 && !in(dir, 0, P("cat-file -e %H", &side)));
                    g = opened(view[v]), CHECK(cmd(g, 0, "gc") == 1 && (k > 0 || i > 3 || strstr(agit_error(g), h == v ? P("'%s'", names[i]) : P("'%s/%s%s'", own, homes[h], names[i])))), agit_free(g); /* it says which */
                    restore(dir, &fresh);
                }
            }
    now_at = "in no working tree"; /* also as origin/HEAD when that branch has gone */
    puts_to(P("%s/refs/heads/sym", own), "ref: BISECT_HEAD\n"), CHECK(!in(dir, 0, "gc --prune=now") && holds(P("%s/refs/heads/sym", own), "ref: BISECT_HEAD\n") && in(dir, 0, P("cat-file -e %H", &side)) == 1);
}

static void heads_behind_links(void) { /* HEAD and its like, and the directories of other working trees: a link is an error and is not followed */
    static const struct {
        const char *at, *to; /* "/x": x in the directory outside */
    } ways[] = {{"HEAD", "/notes"}, {"HEAD", "/victim"}, {"HEAD", "/nowhere"}, {"HEAD", "refs/heads/main"}, {"ORIG_HEAD", "/notes"}, {"BISECT_HEAD", "/victim"}, {"AUTO_MERGE", "/victim"}, {"worktrees/w/HEAD", "/notes"}, {"worktrees/w/HEAD", "../../HEAD"}, {"worktrees/w/ORIG_HEAD", "/victim"},
                {"worktrees/evil", "/tree"}, {"worktrees/evil", "w"}, {"worktrees/evil", "/nowhere"}, {"worktrees/w", "/tree"}, {"worktrees", "/"}, {"worktrees/w/refs", "/"}, {0, 0}};
    const char *dir = P("%s/r6-p1-02", W), *own = P("%s/.git", dir), *out = P("%s/r6-p1-02.out", W), *view[2], *file;
    agit_oid side, id;
    tree fresh = {0}, theirs = {0};
    text t = {0};
    seen names;
    agit *g;
    int64_t live, n;
    int i, k, v, more, mine;
    add_side(dir, &side), memset(&names, 0, sizeof names);
    view[0] = dir, view[1] = P("%s.w", dir), puts_to(P("%s/.git", view[1]), P("gitdir: %s/worktrees/w\n", own));
    CHECK(!in(dir, 0, "branch -D side"));
    puts_to(P("%s/victim", out), P("%H\n", &side)), puts_to(P("%s/notes", out), "ref: SECRET\n"), puts_to(P("%s/worktree/.hidden", out), "SECRET\n"), puts_to(P("%s/worktree/victim", out), P("%H\n", &side)), puts_to(P("%s/tree/HEAD", out), "ref: SECRET\n"), puts_to(P("%s/tree/refs/worktree/.hidden", out), "SECRET\n"), puts_to(P("%s/tree/commondir", out), P("%s\n", own)), puts_to(P("%s/tree/ORIG_HEAD", out), P("%H\n", &side));
    walk(&fresh, dir, 1), walk(&theirs, out, 1);
    now_at = "files where working trees should be", puts_to(P("%s/worktrees/x", own), "ref: SECRET\n");
    for (v = 0; v < 2; v++) CHECK(!faults(view[v], "--json fsck --strict", 0) && !in(view[v], 0, "gc --no-prune"));
    restore(dir, &fresh);
    if (!ag_symlink(U, "nowhere", P("%s/link2", W))) return; /* Windows, when this user may not make links: interop_parity.py has junctions */
    for (i = 0; ways[i].at; i++) {
        file = P("%s/%s", own, ways[i].at), ag_mkparents(U, file), ag_rmtree(U, file);
        CHECK(!!ag_symlink(U, *ways[i].to == '/' ? P("%s%s", out, ways[i].to) : ways[i].to, file));
        puts_to(P("%s/refs/heads/z", own), ZEROS "\n");
        for (v = 0; v < 2; v++) {
            now_at = P("%s -> %s, from the %s tree", ways[i].at, ways[i].to, v ? "other" : "main");
            if (v && !strcmp(ways[i].at, "worktrees")) continue; /* there is none */
            if (v && !strcmp(ways[i].at, "worktrees/w")) { /* it asks from behind the link */
                CHECK(in(view[v], &t, "--json fsck --strict") == 1 && strstr(t.p, "/worktrees/w' is a symbolic link, and not followed") && !strstr(t.p, "SECRET") && gc_refuses(view[v], dir));
                continue;
            }
            mine = v == ag_starts(ways[i].at, "worktrees/w/"); /* what is wrong is in the working tree that asks */
            CHECK(in(view[v], &t, "--json fsck --strict") == 1 && strstr(t.p, "' is a symbolic link, and not followed") && strstr(t.p, "the ref 'refs/heads/z' names it"));
            CHECK(!strstr(t.p, "SECRET") && !strstr(t.p, "hidden") && (!strstr(t.p, "\"type\":\"commit\"") || ag_ends(ways[i].at, "w/refs")));
            ag_unlink(U, P("%s/refs/heads/z", own));
            CHECK(gc_refuses(view[v], dir) && !in(dir, 0, P("cat-file -e %H", &side)));
            puts_to(P("%s/refs/heads/z", own), ZEROS "\n");
            for (k = 0; k < 5 && mine && ag_ends(ways[i].at, "/HEAD") + !strcmp(ways[i].at, "HEAD"); k++) {
                g = opened(view[v]), CHECK(cmd(g, &t, k == 0 ? "status" : k == 1 ? "commit --allow-empty -m x" : k == 2 ? "log" : k == 3 ? "checkout --detach main" : "checkout main") == 1 && strstr(agit_error(g), "the ref 'HEAD' is damaged") && !strstr(t.p, "SECRET")), agit_free(g);
            }
        }
        if (ag_ends(ways[i].at, "w/refs")) {
            ag_unlink(U, P("%s/refs/heads/z", own)), g = opened(view[1]), names.t.n = 0;
            CODE(0, agit_ref_each(g, 0, each, &names)), CHECK(g->bad_refs && strstr(names.t.p, "refs/heads/main ") && !strstr(names.t.p, "refs/ "));
            CODE(0, agit_ref_each(g, "refs/heads/", each, &names)), CHECK(!g->bad_refs && !cmd(g, 0, "log --all") && !cmd(g, 0, "branch new"));
            CODE(AGIT_ERR_CORRUPT, agit_ref_read(g, "refs/worktree/victim", &id)), agit_free(g), ag_unlink(U, P("%s/refs/heads/new", own));
        }
        CHECK(as_it_was(out, &theirs)), restore(dir, &fresh);
    }
    now_at = "every allocation, with a link";
    CHECK(!!ag_symlink(U, P("%s/tree", out), P("%s/worktrees/evil", own))), fresh.n = 0, walk(&fresh, dir, 1);
    for (n = 0, more = 1; more; n++) {
        live = ag_test_live(), g = opened(dir), ag_test_fail_at(n, -1);
        i = cmd(g, 0, n & 1 ? "fsck" : "gc --prune=now"), more = ag_test_count(0) > n;
        ag_test_fail_at(-1, -1), agit_free(g);
        CHECK(i == 1 && ag_test_live() == live);
    }
    CHECK(n > 50 && as_it_was(dir, &fresh) && as_it_was(out, &theirs));
    done(&t), done(&names.t);
}

/* What stands behind a link here is good, or a failure would not tell: it fails because of the link, says which one, and changes nothing */
static int refused(const char *dir, const char *line, const char *file) {
    tree was = {0};
    agit *g;
    int ok;
    walk(&was, dir, 1);
    if (agit_new(&g)) exit(3);
    ok = cmd(g, 0, P("-C %s %s", dir, line)) == 1 && strstr(agit_error(g), P("'%s' is a symbolic link, and not followed", file));
    if (!ok) printf("     %s: %s\n", line, agit_error(g));
    agit_free(g);
    return ok && as_it_was(dir, &was) && clean(dir);
}

static void lead_away(const char *file, const char *to) { /* what is there is moved to `to`, and a link leads to it */
    ag_rmtree(U, to), ag_mkparents(U, to), ag_mkparents(U, file);
    if (has(file)) ag_rename(U, file, to);
    CHECK(!!ag_symlink(U, to, file));
}

static void put_pack(agit *g, void *arg) {
    ag_ipack ip;
    (void)arg, ag_ipack_begin(g, &ip);
}

static void objects_behind_links(void) { /* objects/ or a directory in it: nothing is written or removed behind the link. Other stores are only read: they may be anywhere */
    static const char *const litter[] = {"multi-pack-index", "tmp_obj_x", "tmp_pack_x", "commit-graph", "packs", "00000000000000000000000000000000000000", "pack/multi-pack-index", "pack/tmp_pack_x", 0};
    static const char *const lines[] = {"gc --prune=now", "--json gc --prune=now", "gc", "gc --auto", "gc --no-prune", 0};
    const char *dir = P("%s/r7-p0-01", W), *own = P("%s/.git", dir), *out = P("%s/r7-p0-01.out", W), *to = P("%s/x", out), *other = P("%s/r7-p0-01.b", W), *at[5], *file;
    agit_oid side, id, head;
    tree fresh = {0}, theirs = {0};
    agit *g;
    int64_t live, n;
    int i, k, more;
    add_side(dir, &side), id = put_raw(dir, AGIT_BLOB, "brand new\n", 10);
    g = opened(dir), CODE(0, agit_rev_parse(g, "HEAD", &head)), agit_free(g);
    at[0] = "objects", at[1] = "objects/info", at[2] = "objects/pack", at[3] = P("objects/%S", P("%H", &id), (size_t)2), at[4] = P("objects/%S", P("%H", &head), (size_t)2);
    ag_rmtree(U, P("%s/%s", own, at[3])), puts_to(P("%s/new", dir), "brand new\n"), walk(&fresh, dir, 1);
    if (!ag_symlink(U, "nowhere", P("%s/link4", W))) return; /* Windows, when this user may not make links: interop_parity.py has junctions */
    for (i = 0; i < 5; i++) {
        now_at = P("%s is a link", at[i]), file = P("%s/%s", own, at[i]), lead_away(file, to);
        for (k = 0; litter[k]; k++)
            if (k < 6 || !i) puts_to(P("%s/%s", to, litter[k]), "precious\n");
        theirs.n = 0, walk(&theirs, out, 1);
        for (k = 0; lines[k]; k++) CHECK(refused(dir, lines[k], file) && as_it_was(out, &theirs));
        CHECK(refused(dir, i < 4 ? "add new" : "log -1", file) && refused(dir, i < 3 ? "commit --allow-empty -m x" : i < 4 ? "hash-object -w new" : "status", file) && as_it_was(out, &theirs));
        if (i == 2) CODE(AGIT_ERR_SECURITY, run_in(dir, put_pack, 0));
        CHECK(in(dir, 0, "fsck --strict") == 1 && in(P("%s.w", dir), 0, "gc") == 1 && as_it_was(out, &theirs));
        if (i == 2)
            for (k = 0; k < 2; k++)
                for (n = 0, more = 1; more; n++) {
                    now_at = P("allocation %d, with a link", (int)n);
                    live = ag_test_live(), g = opened(dir), ag_test_fail_at(n, -1);
                    more = (cmd(g, 0, k ? "add new" : "gc --prune=now"), ag_test_count(0) > n);
                    ag_test_fail_at(-1, -1), CHECK(agit_error(g)[0]), agit_free(g);
                    CHECK(ag_test_live() == live && as_it_was(out, &theirs));
                }
        ag_unlink(U, file), restore(dir, &fresh), CHECK(!in(dir, 0, "gc --no-prune") && !in(dir, 0, "fsck --strict")), restore(dir, &fresh);
    }
    now_at = "a link to a directory with nothing in it", file = P("%s/%s", own, at[3]), ag_rmtree(U, out), ag_mkdirs(U, out), CHECK(!!ag_symlink(U, out, file));
    CHECK(refused(dir, "fsck --strict", file) && !in(dir, 0, "log -1")), restore(dir, &fresh);
    now_at = "the index of a pack is a link";
    CHECK(!in(dir, 0, "gc --prune=now")), theirs.n = 0, walk(&theirs, P("%s/objects/pack", own), 0);
    for (k = 0; k < (int)theirs.n && !ag_ends(theirs.a[k].path, ".idx"); k++) {}
    file = theirs.a[k].path, lead_away(file, to), CHECK(in(dir, 0, "gc") == 1 && has(file) && has(to) && in(dir, 0, "log -1") == 1), restore(dir, &fresh);
    now_at = "a store that is shared"; /* named in objects/info/alternates, by a link, and with links in it */
    CHECK(!in(W, 0, P("init -b main %s", other))), ag_rmtree(U, out), lead_away(P("%s/objects", own), to), lead_away(P("%s/%s", to, at[4] + 8), P("%s/y", out));
    puts_to(P("%s/.git/objects/info/alternates", other), P("%s/objects\n", own)), puts_to(P("%s/.git/refs/heads/main", other), P("%H\n", &head));
    theirs.n = 0, walk(&theirs, out, 1);
    CHECK(!in(other, 0, "reset --hard") && !in(other, 0, "fsck --strict") && !in(other, 0, "commit --allow-empty -m x") && !in(other, 0, "gc --prune=now") && !in(other, 0, "fsck --strict") && as_it_was(out, &theirs));
}

static void logs_behind_links(void) { /* what gc and fsck read of every working tree: a link is not taken for "there is none" */
    static const char *const ways[] = {"logs", "logs/refs", "logs/refs/heads/main", "logs/HEAD", "logs/x", "index", "worktrees/w/logs", "worktrees/w/logs/HEAD", "worktrees/w/index", 0};
    const char *dir = P("%s/r7-p1-01", W), *own = P("%s/.git", dir), *out = P("%s/r7-p1-01.out", W), *view[2], *file, *at, *line = P(ZEROS " " NOWHERE " x <x> 1 +0000\tSECRET\n");
    agit_oid side;
    tree fresh = {0}, theirs = {0};
    text t = {0};
    int i, k, v, mine;
    add_side(dir, &side);
    view[0] = dir, view[1] = P("%s.w", dir), puts_to(P("%s/.git", view[1]), P("gitdir: %s/worktrees/w\n", own));
    CHECK(!in(dir, 0, "branch -D side") && !in(view[1], 0, "reset --hard")), ag_unlink(U, P("%s/worktrees/w/ORIG_HEAD", own)), walk(&fresh, dir, 1);
    for (v = 0; v < 2; v++) {
        now_at = P("logs that are nested without end, of the %s tree", v ? "other" : "main");
        for (file = P("%s/%slogs", own, v ? "worktrees/w/" : ""), i = 0; i < 66; i++) file = P("%s/a", file);
        for (ag_mkdirs(U, file), k = 0; k < 2; k++) CHECK(faults(view[k], "--json fsck --strict", "is too deep") == 1 && gc_refuses(view[k], dir));
        restore(dir, &fresh);
    }
    now_at = "logs, 60 deep";
    for (file = P("%s/logs", own), i = 0; i < 60; i++) file = P("%s/a", file);
    puts_to(P("%s/b", file), P(ZEROS " %H x <x> 1 +0000\tx\n", &side)), CHECK(!in(view[1], 0, "gc --prune=now") && !in(dir, 0, P("cat-file -e %H", &side))), restore(dir, &fresh);
    if (!ag_symlink(U, "nowhere", P("%s/link5", W))) return; /* Windows, when this user may not make links: interop_parity.py has junctions */
    for (i = 0; ways[i]; i++)
        for (k = 0; k < 3; k++) { /* to what git would read, to a directory with nothing in it, to nothing */
            at = P("%s/x", out), file = P("%s/%s", own, ways[i]), ag_rmtree(U, out), ag_mkdirs(U, out);
            if (k < 2 && !strstr(ways[i], "index")) puts_to(ag_ends(ways[i], "HEAD") || ag_ends(ways[i], "main") ? file : P("%s/HEAD", file), line);
            if (k) ag_rmtree(U, file);
            lead_away(file, at);
            if (k == 1) ag_mkdirs(U, at);
            theirs.n = 0, walk(&theirs, out, 1);
            for (v = 0; v < 2; v++) {
                now_at = P("%s -> %s, from the %s tree", ways[i], k == 0 ? "a good one" : k == 1 ? "an empty directory" : "nothing", v ? "other" : "main");
                CHECK(faults(view[v], "--json fsck --strict", P("'%s' is a symbolic link, and not followed", file)) > 0 && gc_refuses(view[v], dir) && !in(dir, 0, P("cat-file -e %H", &side)));
                CHECK(in(view[v], &t, "--json fsck") == 1 && !strstr(t.p, "SECRET") && !strstr(t.p, NOWHERE));
                mine = strstr(ways[i], "index") && v == ag_starts(ways[i], "worktrees");
                if (mine) CHECK(refused(view[v], "status", file) && refused(view[v], "add -A", file) && refused(view[v], "commit --allow-empty -m x", file) && refused(view[v], "reset --hard", file) && refused(view[v], "ls-files", file));
                if (mine && !k) env("GIT_INDEX_FILE", file), CHECK(!in(view[v], 0, "status") && !in(view[v], 0, "ls-files")), env("GIT_INDEX_FILE", 0); /* this one can be anywhere */
            }
            CHECK(as_it_was(out, &theirs)), restore(dir, &fresh);
        }
    done(&t);
}

static void all_behind_links(void) { /* every other file in .git: when it is a link it is an error, or not looked at */
    static const char *const commit = "commit --allow-empty -m x";
    static const struct {
        const char *at, *text; /* NULL: a directory */
        const char *lines[4];
    } ways[] = {{"MERGE_HEAD", "%H\n", {"commit --allow-empty -m x", "commit", "status", 0}}, {"MERGE_MSG", "SECRET\n", {"commit --allow-empty -m x", 0, 0, 0}}, {"MERGE_MODE", "", {"commit --allow-empty -m x", 0, 0, 0}},
                {"AUTO_MERGE", "%H\n", {"commit --allow-empty -m x", 0, 0, 0}}, {"SQUASH_MSG", "SECRET\n", {"commit --allow-empty -m x", 0, 0, 0}}, {"CHERRY_PICK_HEAD", "%H\n", {"commit --allow-empty -m x", 0, 0, 0}},
                {"REVERT_HEAD", "%H\n", {"commit --allow-empty -m x", 0, 0, 0}}, {"rebase-merge", 0, {"commit --allow-empty -m x", 0, 0, 0}}, {"rebase-apply", 0, {"commit --allow-empty -m x", 0, 0, 0}},
                {"config", "[user]\n\tname = SECRET\n", {"status", "config a.b c", "commit --allow-empty -m x", "gc"}}, {"config.worktree", "[user]\n\tname = SECRET\n", {"status", "commit --allow-empty -m x", "gc", 0}},
                {"shallow", "%H\n", {"log", "gc", 0, 0}}, {"info/exclude", "*.txt\n", {"status", "add -A", 0, 0}}, {"info/attributes", "* text\n", {"status", "add -A", 0, 0}}, {"info", 0, {"status", "add -A", 0, 0}},
                {"objects/info/alternates", "SECRET\n", {"status", "log", "gc", 0}}, {0, 0, {0, 0, 0, 0}}};
    static const char *const trees[] = {"worktrees", "worktrees/evil", "worktrees/evil/HEAD", 0}, *const dirs[] = {"objects", "objects/info", "objects/pack", "refs", "refs/heads", "refs/tags", "info", "hooks", 0};
    static const char *const lines[] = {"status", "log --all", "add -A", "commit --allow-empty -m x", "branch new", "branch -D side", "branch -m new newer", "tag -a t -m t", "checkout --detach side", "config a.b c", "fsck --strict", "gc --prune=now", "reset --hard", "checkout -f main", 0};
    const char *dir = P("%s/r7-p1-02", W), *own = P("%s/.git", dir), *out = P("%s/r7-p1-02.out", W), *to = P("%s/x", out), *file;
    agit_oid side;
    tree fresh = {0}, theirs = {0};
    text t = {0};
    agit *g;
    size_t m;
    int i, k, v, bad, objects = 0;
    add_side(dir, &side);
    CHECK(!in(dir, 0, "config extensions.worktreeconfig true")), walk(&fresh, dir, 1);
    now_at = "packed-refs is a directory", ag_mkdirs(U, P("%s/packed-refs", own));
    CHECK(faults(dir, "--json fsck --strict", "/packed-refs' is damaged") > 0 && gc_refuses(dir, dir) && in(dir, 0, "branch") == 1 && in(dir, 0, "branch -D side") == 1), restore(dir, &fresh);
    now_at = "a branch of another working tree", puts_to(P("%s/worktrees/w/HEAD", own), "ref: refs/heads/side\n");
    g = opened(dir), CHECK(cmd(g, 0, "branch -D side") == 1 && strstr(agit_error(g), "checked out")), agit_free(g), restore(dir, &fresh);
    if (!ag_symlink(U, "nowhere", P("%s/link6", W))) return; /* Windows, when this user may not make links: interop_parity.py has junctions */
    for (i = 0; ways[i].at; i++)
        for (k = 0; k < 3; k++) {
            now_at = P("%s -> %s", ways[i].at, k == 0 ? "a good one" : k == 1 ? "a directory" : "nothing");
            file = P("%s/%s", own, ways[i].at), ag_rmtree(U, out), ag_rmtree(U, file), lead_away(file, to);
            if (!k && ways[i].text) puts_to(to, P(ways[i].text, &side));
            if (k == 1 || !(k || ways[i].text)) puts_to(P("%s/exclude", to), "*.txt\n");
            theirs.n = 0, walk(&theirs, out, 1);
            for (v = 0; v < 4 && ways[i].lines[v]; v++) CHECK(refused(dir, ways[i].lines[v], file) && as_it_was(out, &theirs));
            if (ag_starts(ways[i].at, "MERGE_")) CHECK(!in(dir, 0, k ? "reset --hard" : "checkout -f main") && !has(file) && as_it_was(out, &theirs)); /* the link goes, and only that */
            restore(dir, &fresh);
        }
    for (i = 0; trees[i]; i++) {
        now_at = P("%s is a link, and what is there has the branch side", trees[i]);
        file = P("%s/%s", own, trees[i]), ag_rmtree(U, file), puts_to(P("%s/evil/HEAD", out), "ref: refs/heads/side\n");
        ag_mkparents(U, file), CHECK(!!ag_symlink(U, P("%s%s", out, trees[i] + 9), file) && !in(dir, 0, "branch -D side") && holds(P("%s/evil/HEAD", out), "ref: refs/heads/side\n")), restore(dir, &fresh);
    }
    now_at = "the commondir of a working tree is a link", puts_to(P("%s.w/.git", dir), P("gitdir: %s/worktrees/w\n", own));
    CHECK(!in(P("%s.w", dir), 0, "log -1")), file = P("%s/worktrees/w/commondir", own), lead_away(file, to), CHECK(refused(P("%s.w", dir), "log -1", file) && refused(P("%s.w", dir), commit, file)), restore(dir, &fresh);
    for (i = 0; i < 2; i++) { /* the names lead to another repository, which is a good one */
        now_at = i ? "worktrees/ is a link" : "worktrees/w is a link", file = P(i ? "%s/worktrees" : "%s/worktrees/w", own), lead_away(file, to), puts_to(P(i ? "%s/w/commondir" : "%s/commondir", to), P("%s/y\n", out));
        ag_rmtree(U, P("%s/y", out)), CHECK(!in(W, 0, P("init --bare %s/y", out))), theirs.n = 0, walk(&theirs, out, 1);
        CHECK(refused(P("%s.w", dir), "gc", file) && refused(P("%s.w", dir), "branch", file) && refused(P("%s.w", dir), "config a.b c", file) && refused(P("%s.w", dir), "tag x " NOWHERE, file) && as_it_was(out, &theirs)), restore(dir, &fresh);
    }
    for (i = 0; i < 2; i++) {
        now_at = i ? "refs/ is a link" : "packed-refs is a link", file = i ? P("%s/refs", own) : P("%s/packed-refs", own);
        if (!i) puts_to(file, P("%H refs/heads/old\n", &side));
        g = opened(dir), CHECK(!cmd(g, 0, "branch -a")), lead_away(file, to), theirs.n = 0, walk(&theirs, out, 1);
        CHECK(cmd(g, &t, "branch -a") == 1 && !strstr(t.p, "old") && cmd(g, 0, commit) == 1 && cmd(g, 0, "branch new") == 1 && cmd(g, 0, "branch -D side") == 1 && cmd(g, 0, "log --all") == 1 && gc_refuses(dir, dir) && faults(dir, "--json fsck --strict", 0) > 0 && as_it_was(out, &theirs));
        ag_unlink(U, file), ag_rename(U, to, file), CHECK(!cmd(g, 0, "branch -a") && !cmd(g, 0, "branch -D side")), agit_free(g), restore(dir, &fresh);
    }
    for (i = 0; dirs[i]; i++) {
        now_at = P("init, where %s is a link already", dirs[i]), file = P("%s/r7-p1-02.new/.git/%s", W, dirs[i]);
        ag_rmtree(U, P("%s/r7-p1-02.new", W)), ag_rmtree(U, out), ag_mkdirs(U, to), ag_mkparents(U, file), CHECK(!!ag_symlink(U, to, file));
        theirs.n = 0, walk(&theirs, out, 1), CHECK(in(W, 0, P("init %s/r7-p1-02.new", W)) == 1 && as_it_was(out, &theirs) && !has(P("%s/r7-p1-02.new/.git/HEAD", W)));
    }
    puts_to(P("%s/info/attributes", own), "*.c text\n"), puts_to(P("%s/config.worktree", own), "[a]\n\tb = 1\n"), puts_to(P("%s/objects/info/alternates", own), "nowhere\n"), puts_to(P("%s/objects/info/commit-graph", own), "x\n"), puts_to(P("%s/objects/info/packs", own), "x\n");
    puts_to(P("%s/objects/pack/multi-pack-index", own), "x\n"), puts_to(P("%s/packed-refs", own), P("%H refs/heads/old\n", &side)), puts_to(P("%s/ORIG_HEAD", own), P("%H\n", &side)), puts_to(P("%s/logs/HEAD", own), P(ZEROS " %H x <x> 1 +0000\tx\n", &side)), puts_to(P("%s/logs/refs/heads/side", own), P(ZEROS " %H x <x> 1 +0000\tx\n", &side));
    puts_to(P("%s/MERGE_MSG", own), "x\n"), puts_to(P("%s/FETCH_HEAD", own), P("%H\t\tx\n", &side)), CHECK(!in(dir, 0, "fsck --strict")), fresh.n = 0, walk(&fresh, dir, 1);
    for (m = 0; m < fresh.n; m++) {
        file = fresh.a[m].path;
        if (!ag_starts(file, P("%s/", own)) || (fresh.a[m].kind == AG_FILE && strlen(strrchr(file, '/')) == 39 && objects++ > 2)) continue;
        now_at = P("%s is a link to a good one", file), ag_rmtree(U, out), lead_away(file, to), theirs.n = 0, walk(&theirs, out, 1);
        for (bad = i = 0; lines[i]; i++) bad += in(dir, 0, lines[i]) == 1, CHECK(as_it_was(out, &theirs));
        CHECK(bad || ag_ends(file, "/hooks") || ag_ends(file, "/description") || ag_ends(file, "/info/packs") || ag_ends(file, "/multi-pack-index") || ag_ends(file, "/commit-graph") || ag_ends(file, "/gitdir") || ag_ends(file, "w/commondir") || strstr(file, "/objects/")); /* nobody reads these, or not in this tree, or it is in no commit of these */
        ag_unlink(U, file), restore(dir, &fresh);
    }
    done(&t);
}

static void copy(const char *from, const char *to) {
    tree t = {0};
    size_t i;
    walk(&t, from, 1);
    for (i = 0; i < t.n; i++)
        if (t.a[i].kind == AG_DIR) ag_mkdirs(U, P("%s%s", to, t.a[i].path + strlen(from)));
        else put(P("%s%s", to, t.a[i].path + strlen(from)), t.a[i].p, t.a[i].n);
}

static void common_behind_links(void) { /* what is in a .git directory is not reached through a link: not by commondir, and not on the way to it */
    static const struct {
        const char *git, *common, *copy, *link; /* where .git and commondir lead to (%s: the directory of all of these), what is made a repository, and what is a link then */
    } ways[] = {{"r/.git", "sub_common", "r/.git/sub_common", "r/.git/sub_common"},
                {"r/.git", "%s/r/.git/sub_common", "r/.git/sub_common", "r/.git/sub_common"},
                {"r/.git", "a/../sub/./b/c", "r/.git/sub/b/c", "r/.git/sub"},
                {"r/.git", "sub/b/c", "r/.git/sub/b/c", "r/.git/sub/b"},
                {"r/.git/worktrees/w", "../../sub_common", "r/.git/sub_common", "r/.git/sub_common"},
                {"r/.git/worktrees/w", "sub", "r/.git/worktrees/w/sub", "r/.git/worktrees/w/sub"},
                {"r/.git/worktrees/w", "%s/other/.git", 0, "r/.git/worktrees"},
                {"r/.git/worktrees/sub/w", "%s/other/.git", 0, "r/.git/worktrees"},
                {"r/.git/worktrees/sub/w", "%s/other/.git", 0, "r/.git/worktrees/sub"},
                {"r/.git/worktrees/sub/w", "../../..", 0, "r/.git/worktrees"},
                {"r/.git/worktrees/a/b/c/w", "../../../../..", 0, "r/.git/worktrees/a/b"},
                {"r/.git/worktrees/w", "%s/other/.git/sub_common", "other/.git/sub_common", "other/.git/sub_common"},
                {"r/.git/modules/a/b", 0, "r/.git/modules/a/b", "r/.git/modules"},
                {"x.git/worktrees/sub/w", "%s/other/.git", "x.git", "x.git/worktrees"},
                {"x.git/worktrees/w", "../..", "x.git", "x.git/worktrees"},
                {"bare/worktrees/sub/w", "../../..", "bare", "bare/worktrees"},
                {"bare", "sub_common", "bare/sub_common", "bare/sub_common"}};
    static const char *const lines[] = {"log -1", "status", "fsck --strict", "--json fsck --strict", "gc --prune=now", "config a.b c", "branch new", "add -A", "commit --allow-empty -m x", 0};
    const char *all = P("%s/r8-p0-01", W), *v = P("%s/v", all), *to = P("%s/out/t", all), *git, *file;
    const int links = ag_symlink(U, "nowhere", P("%s/link7", W)); /* not on Windows, when this user may not make them: interop_parity.py has junctions */
    tree fresh = {0}, was = {0};
    agit *g;
    size_t i;
    int k;
    CHECK(!in(W, 0, P("init -b main %s/other", all))), puts_to(P("%s/other/a", all), "a\n"), CHECK(!in(P("%s/other", all), 0, "add -A") && !in(P("%s/other", all), 0, "commit -m x"));
    copy(P("%s/other", all), P("%s/r", all)), walk(&fresh, all, 1);
    for (i = 0; i < AG_COUNT(ways); i++) {
        git = P("%s/%s", all, ways[i].git), file = P("%s/%s", all, ways[i].link), now_at = P("%s, commondir %s, %s is a link", ways[i].git, ways[i].common ? ways[i].common : "none", ways[i].link);
        if (ways[i].copy) copy(P("%s/other/.git", all), P("%s/%s", all, ways[i].copy));
        if (ways[i].common) puts_to(P("%s/HEAD", git), "ref: refs/heads/main\n"), puts_to(P("%s/commondir", git), P(P("%s\n", ways[i].common), all));
        puts_to(P("%s/.git", v), P("gitdir: %s\n", git)), CHECK(!in(v, 0, "log -1"));
        if (links) {
            lead_away(file, to), was.n = 0, walk(&was, all, 1);
            for (k = 0; lines[k]; k++) CHECK(refused(v, lines[k], file) && as_it_was(all, &was));
            if (agit_new(&g)) exit(3);
            CODE(AGIT_ERR_SECURITY, agit_open(g, v)), CHECK(!g->dir && !g->common), agit_free(g);
        }
        restore(all, &fresh);
    }
    now_at = "a commondir with nothing in it", puts_to(P("%s/r/.git/commondir", all), ""), CHECK(!in(P("%s/r", all), 0, "log -1")), restore(all, &fresh);
    if (!links) return;
    now_at = "links that are not in a .git directory";
    git = P("%s/r/.git/worktrees/w", all), puts_to(P("%s/HEAD", git), "ref: refs/heads/main\n"), puts_to(P("%s/commondir", git), "../..\n");
    CHECK(ag_symlink(U, P("%s/r", all), P("%s/l", all)) && (ag_mkdirs(U, P("%s/foo.git", all)), ag_symlink(U, P("%s/r", all), P("%s/foo.git/l", all))));
    CHECK(!in(P("%s/l", all), 0, "status") && !in(P("%s/foo.git/l", all), 0, "status")), puts_to(P("%s/.git", v), P("gitdir: %s/l/.git/worktrees/w\n", all)), CHECK(!in(v, 0, "log -1"));
    puts_to(P("%s/commondir", git), P("%s/l/.git\n", all)), CHECK(!in(v, 0, "log -1")), puts_to(P("%s/commondir", git), "../..\n");
    lead_away(P("%s/r/.git", all), to), CHECK(!in(P("%s/r", all), 0, "gc") && !in(v, 0, "log -1") && !in(v, 0, "gc"));
}

static const char *new_pack(const char *dir, const tree *was, const char *ends) {
    tree t = {0};
    size_t i, k;
    walk(&t, P("%s/.git/objects/pack", dir), 0);
    for (i = 0; i < t.n; i++) {
        for (k = 0; k < was->n && strcmp(was->a[k].path, t.a[i].path); k++) {}
        if (k == was->n && ag_ends(t.a[i].path, ends)) return t.a[i].path;
    }
    return 0;
}

static void after_a_failed_gc(void) { /* the same handle goes on, whatever has failed */
    const char *dir = P("%s/r8-p1-01", W);
    agit_oid head, side, id;
    tree fresh = {0};
    int64_t n, total;
    int io, packed, rc, type;
    size_t len;
    uint8_t *p;
    agit *g;
    add_side(dir, &side);
    CHECK(!in(dir, 0, "gc") && !in(dir, 0, "commit --allow-empty -m y")), g = opened(dir), CODE(0, agit_rev_parse(g, "HEAD", &head)), CODE(0, agit_write(g, AGIT_BLOB, "nobody has this", 15, &id)), agit_free(g);
    walk(&fresh, dir, 1);
    for (io = 0; io < 2; io++) { /* one file of a pack without the other is not the pack */
        const char *file;
        now_at = io ? "an index is left" : "a pack without an index is left", CHECK(!in(dir, 0, "gc --prune=now")), file = new_pack(dir, &fresh, io ? ".idx" : ".pack");
        if (!CHECK(file != 0)) return;
        p = (uint8_t *)ag_slurp(U, file, 1 << 28, &len), restore(dir, &fresh), put(file, p, len), CHECK(!in(dir, 0, "gc --prune=now") && !in(dir, 0, "fsck --strict") && new_pack(dir, &fresh, ".idx") && new_pack(dir, &fresh, ".pack")), restore(dir, &fresh);
    }
    for (io = 0; io < 2; io++) {
        g = opened(dir), ag_test_fail_at(-1, -1), CHECK(!cmd(g, 0, "gc --prune=now")), total = ag_test_count(io), agit_free(g), restore(dir, &fresh);
        for (n = total - 1, packed = 1; n >= 0; n -= !packed ? 1 + total / 24 : AG_WIN && !io ? 11 : 1) { /* from the end: each one until the new pack is not there yet, then some */
            now_at = P("gc, %s %l of %l fails", io ? "write" : "allocation", n, total), g = opened(dir);
            ag_test_fail_at(io ? -1 : n, io ? n : -1), rc = cmd(g, 0, "gc --prune=now"), ag_test_fail_at(-1, -1), p = 0, packed = new_pack(dir, &fresh, ".pack") != 0;
            CHECK((rc == 1) == (*agit_error(g) != 0) && g->odb && g->odb->n_dirs == 1 && g->odb->dirs[0]);
            CHECK(agit_exists(g, &head) && agit_exists(g, &side) && !agit_read(g, &head, &type, &p, &len) && type == AGIT_COMMIT), agit_release(p);
            CHECK(!agit_write(g, AGIT_BLOB, "written behind it", 17, &id) && agit_exists(g, &id));
            CHECK(!cmd(g, 0, "gc") && !cmd(g, 0, "fsck --strict")), agit_free(g), restore(dir, &fresh);
        }
    }
}

static void load_again(agit *g, void *arg) {
    (void)arg;
    ag_cfg_load(g);
}

static void after_a_failed_read(void) { /* what was read in part is not kept, and what is read is all of a line */
    static const struct {
        const char *text; /* %H: HEAD */
        size_t n;         /* of what is behind it, when there is a zero in that */
        int bad;
    } ways[] = {{"%H\n", 0, 0}, {"%H", 0, 0}, {"%H\r\n", 0, 0}, {"%H\n%H\n", 0, 0}, {"%H\nBAD_SHALLOW\n", 0, 1}, {"%H garbage\n", 0, 1}, {"%Hgarbage\n", 0, 1}, {"%Ha\n", 0, 1}, {"%H \n", 0, 1}, {"%H\r\r\n", 0, 1}, {"%H\n\n", 0, 1},
                {"\n%H\n", 0, 1}, {"%H\n\r\n", 0, 1}, {"\r\n", 0, 1}, {"%H\n%H garbage", 0, 1}, {"7777777\n", 0, 1}, {"%H\n777777777777777777777777777777777777777\n", 0, 1}, {"%H\n777777777777777777777777777777777777777\r\n", 0, 1}, {"%H", 9, 1}, {"%H\n", 9, 1}};
    const char *dir = P("%s/r8-p1-02", W), *file = P("%s/.git/shallow", dir), *config = P("%s/.git/config", dir), *user = P("%s/.gitconfig", W);
    agit_oid head, side, parent, id;
    tree fresh = {0};
    agit *g;
    size_t i;
    char *s;
    int64_t n;
    int k, more, rc;
    add_side(dir, &side), g = opened(dir), CODE(0, agit_rev_parse(g, "HEAD", &head)), CODE(0, agit_rev_parse(g, "HEAD~1", &parent)), agit_free(g), walk(&fresh, dir, 1);
    for (i = 0; i < AG_COUNT(ways); i++) {
        const char *text = P(ways[i].text, &head, &head);
        char *raw = (char *)ag_zalloc(U, strlen(text) + ways[i].n + 1);
        memcpy(raw, text, strlen(text));
        if (ways[i].n) memcpy(raw + strlen(text), "\0garbage\n", ways[i].n);
        now_at = P("shallow, case %d: %s", (int)i, text), g = opened(dir), put(file, raw, strlen(text) + ways[i].n);
        CODE(ways[i].bad ? AGIT_ERR_CORRUPT : AGIT_ERR_NOTFOUND, agit_rev_parse(g, "HEAD~1", &id)), CHECK(ways[i].bad == (g->shallow == 0));
        if (ways[i].bad) {
            CODE(AGIT_ERR_CORRUPT, agit_rev_parse(g, "HEAD~1", &id)), CHECK(strstr(agit_error(g), "/shallow' is damaged") && in(dir, 0, "fsck --strict") == 1 && in(dir, 0, "log") == 1 && gc_refuses(dir, dir));
            ag_unlink(U, file), CODE(0, agit_rev_parse(g, "HEAD~1", &id)), CHECK(ag_oid_eq(&id, &parent) && !cmd(g, 0, "commit --amend --allow-empty -m z")), CODE(0, agit_rev_parse(g, "HEAD~1", &id)), CHECK(ag_oid_eq(&id, &parent));
        } else CHECK(!in(dir, 0, "fsck --strict") && !in(dir, 0, "log"));
        agit_free(g), restore(dir, &fresh);
    }
    for (k = 0; k < 2; k++)
        for (n = 0, more = 1; more; n++) {
            now_at = P("%s, allocation %l fails", k ? "shallow" : "not shallow", n), g = opened(dir);
            if (k) puts_to(file, P("%H\n%H\n", &side, &head));
            ag_test_fail_at(n, -1), rc = agit_rev_parse(g, "HEAD~1", &id), more = ag_test_count(0) > n, ag_test_fail_at(-1, -1);
            CHECK(rc == AGIT_ERR_NOMEM || rc == (k ? AGIT_ERR_NOTFOUND : 0)), CODE(k ? AGIT_ERR_NOTFOUND : 0, agit_rev_parse(g, "HEAD~1", &id)), CHECK(g->shallow && g->shallow->n == (k ? 2u : 0u)), agit_free(g);
        }
    restore(dir, &fresh), now_at = "a configuration that is damaged behind what is right", puts_to(user, "[a]\n\tb = half\n[c\n");
    if (agit_new(&g)) exit(3);
    CHECK(agit_config_get(g, "a.b", &s) < 0 && !g->cfg && agit_init(g, P("%s.new", dir), 0, 0) < 0 && !g->cfg), puts_to(user, P("%s[a]\n\tb = whole\n", REPO_CONFIG));
    CODE(0, agit_config_get(g, "a.b", &s)), CHECK(!strcmp(s, "whole")), agit_release(s), agit_free(g), puts_to(user, REPO_CONFIG);
    for (n = 0, more = 1; more; n++) { /* what was read before is there again */
        const ag_cfg *was;
        now_at = P("config a.b c, allocation %l fails", n), puts_to(config, "[a]\n\tb = old\n"), g = opened(dir), was = g->cfg;
        ag_test_fail_at(n, -1), rc = ag_try(g, load_again, 0, 1), more = ag_test_count(0) > n, ag_test_fail_at(-1, -1);
        CHECK(rc ? rc == AGIT_ERR_NOMEM && g->cfg == was : g->cfg != was), CODE(0, agit_config_get(g, "a.b", &s)), CHECK(!strcmp(s, "old")), agit_release(s), agit_free(g);
    }
    restore(dir, &fresh);
#ifndef AGIT_NO_NET
    {
        const char *from = P("%s.from", dir), *line = P("fetch --depth 1 %s main", from); /* HEAD would have no parent then */
        int64_t total;
        add_side(from, &side), CHECK(!in(W, 0, P("clone %s %s.to", from, dir))), dir = P("%s.to", dir), file = P("%s/.git/shallow", dir), fresh.n = 0, walk(&fresh, dir, 1);
        for (k = 0; k < 2; k++) {
            g = opened(dir), ag_test_fail_at(-1, -1), CHECK(!cmd(g, 0, line) && has(file)), total = ag_test_count(k), CODE(AGIT_ERR_NOTFOUND, agit_rev_parse(g, "HEAD~1", &id)), agit_free(g), restore(dir, &fresh);
            for (n = total - 1; n > total / 2; n -= k ? 1 : 1 + total / 70) {
                now_at = P("fetch --depth, %s %l of %l fails", k ? "write" : "allocation", n, total), g = opened(dir);
                ag_test_fail_at(k ? -1 : n, k ? n : -1), rc = cmd(g, 0, line), ag_test_fail_at(-1, -1);
                CHECK((rc == 1) == (*agit_error(g) != 0)), CODE(has(file) ? AGIT_ERR_NOTFOUND : 0, agit_rev_parse(g, "HEAD~1", &id)), agit_free(g), restore(dir, &fresh);
            }
        }
    }
#endif
}

static void hooks_behind_links(void) { /* nobody is told what is behind a link, unless core.hookspath says so */
    static const char *const commit = "commit --allow-empty -m x";
    const char *dir = P("%s/r8-p2-01", W), *own = P("%s/.git/hooks", dir), *out = P("%s/r8-p2-01.out", W), *to = P("%s/x", out);
    agit_oid side;
    tree fresh = {0}, theirs = {0};
    text t = {0};
    add_side(dir, &side), ag_mkdirs(U, own), walk(&fresh, dir, 1);
    now_at = "a hook", ag_close(ag_open(U, P("%s/pre-commit", own), AG_CREATE, 1)), CHECK(!in(dir, &t, commit) && strstr(t.p, "the hook 'pre-commit' is not run")), CHECK(!in(dir, &t, "commit --no-verify --allow-empty -m x") && !strstr(t.p, "hook"));
    if (!ag_symlink(U, "nowhere", P("%s/link8", W))) return; /* Windows, when this user may not make links: interop_parity.py has junctions */
    now_at = "a hook is a link", lead_away(P("%s/pre-commit", own), to), CHECK(!in(dir, &t, commit) && !strstr(t.p, "hook"));
    now_at = "hooks/ is a link", ag_rmtree(U, own), ag_mkdirs(U, own), ag_close(ag_open(U, P("%s/pre-commit", own), AG_CREATE, 1)), lead_away(own, to), walk(&theirs, out, 1);
    CHECK(refused(dir, commit, own) && in(dir, &t, commit) == 1 && !strstr(t.p, "pre-commit") && as_it_was(out, &theirs) && !in(dir, &t, "commit --no-verify --allow-empty -m x") && !strstr(t.p, "hook"));
    now_at = "core.hookspath names it", CHECK(!in(dir, 0, P("config core.hookspath %s", own)) && !in(dir, &t, commit) && strstr(t.p, "the hook 'pre-commit' is not run") && as_it_was(out, &theirs));
    ag_unlink(U, own), ag_mkdirs(U, own), CHECK(!!ag_symlink(U, P("%s/pre-commit", to), P("%s/commit-msg", own)) && !in(dir, &t, commit) && strstr(t.p, "the hook 'commit-msg' is not run"));
    restore(dir, &fresh), done(&t);
}

static const struct part {
    const char *name;
    void (*fn)(void);
} parts[] = {{"basics", basics}, {"diffs", diffs}, {"deltas", deltas}, {"api", api}, {"packs", packs}, {"loose", loose}, {"trees", trees}, {"commits", commits}, {"indexes", indexes}, {"files", files},
#ifndef AGIT_NO_NET
             {"servers", servers},
#endif
             /* the numbers of the audits; some are looked at from outside: cli_test.py, interop_parity.py */
             {"a-p0-1", unread_packs}, {"a-p0-3", cache_of_a_bad_pack}, {"a-p0-4", persons}, {"b-p0-01", strangers}, {"b-p0-02", half_open}, {"b-p0-03", rings_of_tags}, {"a-p1-1", strict_paths}, {"a-p1-2", prefixes}, {"a-p1-3", damaged_authors},
             {"a-p1-4", file_and_directory}, {"b-p1-02", json_strings}, {"b-p1-03", no_refs}, {"b-p1-04", versions}, {"a-p2-1", stages}, {"a-p2-2", delta_heads}, {"a-p2-3", nothing_given},
#ifndef AGIT_NO_NET
             {"b-p2-01", cut_answers},
#endif
             {"b-p2-02", used_again}, {"b-p2-03", odd_values},
             {"a-r1-p0-1", own_trees}, {"a-r1-p0-2", false_trees}, {"a-r1-p1-1", false_types}, {"r2-p1-01", only_commits}, {"r2-p1-02", fsck_of_head}, {"r2-p2-01", false_skips}, {"r3-p1-01", amend_where_cut}, {"r3-p1-02", merge_heads}, {"r3-p1-03", damaged_heads}, {"r4-p1-01", gc_must_know}, {"r4-p1-02", every_ref}, {"r5-p0-01", refs_behind_links}, {"r5-p1-01", refs_of_each_tree}, {"r5-p1-02", what_files_hide}, {"r6-p0-01", files_behind_links}, {"r6-p1-01", refs_into_a_tree}, {"r6-p1-02", heads_behind_links}, {"r7-p0-01", objects_behind_links}, {"r7-p1-01", logs_behind_links}, {"r7-p1-02", all_behind_links}, {"r8-p0-01", common_behind_links}, {"r8-p1-01", after_a_failed_gc}, {"r8-p1-02", after_a_failed_read}, {"r8-p2-01", hooks_behind_links},
             {"sweep-api", sweep_api}, {"sweep-writes", sweep_writes}, {"sweep-memory", sweep_memory}};

typedef struct wish {
    int argc;
    char **argv;
} wish;
static void all(agit *g, void *arg) {
    const wish *w = (const wish *)arg;
    size_t i;
    int k;
    (void)g;
    if (has(W)) ag_rmtree(U, W);
    ag_mkdirs(U, W);
    W = ag_abs(U, W);
    env("HOME", W), env("USERPROFILE", W), env("XDG_CONFIG_HOME", 0), env("GIT_CONFIG_GLOBAL", 0), env("GIT_CONFIG_NOSYSTEM", "1"), env("GIT_CONFIG_COUNT", 0);
    env("GIT_DIR", 0), env("GIT_WORK_TREE", 0), env("GIT_INDEX_FILE", 0), env("GIT_AUTHOR_DATE", "1700000000 +0100"), env("GIT_COMMITTER_DATE", "1700000000 +0100");
    env("GIT_AUTHOR_NAME", 0), env("GIT_AUTHOR_EMAIL", 0), env("GIT_COMMITTER_NAME", 0), env("GIT_COMMITTER_EMAIL", 0), env("GIT_CEILING_DIRECTORIES", W), env("TZ", "UTC");
    puts_to(P("%s/.gitconfig", W), REPO_CONFIG);
    for (i = 0; i < AG_COUNT(parts); i++) {
        const int c = checks, f = fails;
        for (k = 0; k < w->argc && strcmp(w->argv[k], parts[i].name); k++) {}
        if (w->argc && k == w->argc) continue;
        if (!ag_starts(parts[i].name, "sweep-w") && !ag_starts(parts[i].name, "sweep-m") && units++ % shares != share) continue;
        parts[i].fn();
        printf("%s %-13s %d checks\n", fails == f ? "ok  " : "FAIL", parts[i].name, checks - c);
        fflush(stdout);
    }
}

int main(int argc, char **argv) {
    wish w;
    int code;
    if (argc < 3 || strcmp(argv[1], "--work")) return printf("usage: test_git --work DIR [--share K/N] [PART...]\n"), 2;
    W = argv[2], w.argc = argc - 3, w.argv = argv + 3;
    if (w.argc > 1 && !strcmp(w.argv[0], "--share")) {
        const char *of = strchr(w.argv[1], '/');
        share = atoi(w.argv[1]), shares = of ? atoi(of + 1) : 0;
        if (shares < 1 || share < 0 || share >= shares) return printf("test_git: --share %s\n", w.argv[1]), 2;
        w.argc -= 2, w.argv += 2;
    }
    if (agit_new(&U)) return 3;
    code = ag_try(U, all, &w, 1);
    if (code) fails++, printf("FAIL the test itself, at %s: %s\n", now_at, agit_error(U));
    agit_free(U);
    if (ag_test_live()) fails++, printf("FAIL %ld blocks of memory are left\n", (long)ag_test_live());
    printf("test_git: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
