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
    static const char *const paths[] = {"a", "a/b", ".gitignore", ".github/x", "a/.gitmodules", "git", "a.git", "GIT~10", "\346\226\207/\345\255\227", "...", "a b", "com", "console", 0};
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
static void pack_end(pack *k) { add_sum(&k->t); }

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

/* ------------------------------------------------------------------ all of them */

static const struct part {
    const char *name;
    void (*fn)(void);
} parts[] = {{"basics", basics}, {"diffs", diffs}, {"deltas", deltas}, {"api", api}, {"packs", packs}, {"loose", loose}, {"trees", trees}, {"commits", commits}, {"indexes", indexes}, {"files", files},
#ifndef AGIT_NO_NET
             {"servers", servers},
#endif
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
