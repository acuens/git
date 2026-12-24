/*
 * embed_test.c - acuens/git as another program uses it: the public header and the static archives alone, every
 * public function at least once. The argument is a directory that the test may fill.
 */
#include "acuens_git.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define OK(c)                                                                                                                              \
    do {                                                                                                                                   \
        checks++;                                                                                                                          \
        if (!(c)) fails++, printf("embed_test.c:%d: FAIL %s [%s]\n", __LINE__, #c, g ? agit_error(g) : "");                                \
    } while (0)

typedef struct text {
    char p[60000];
    size_t n;
} text;

static int keep(void *ctx, int fd, const void *data, size_t n) {
    text *t = (text *)ctx + (fd == 2);
    if (n >= sizeof t->p - t->n) return 1;
    memcpy(t->p + t->n, data, n);
    t->n += n, t->p[t->n] = 0;
    return 0;
}
static int refuse(void *ctx, int fd, const void *data, size_t n) { return (void)ctx, (void)data, fd == 1 && n; }
static int feed(void *ctx, void *buf, size_t cap, size_t *n) { /* a byte at a time */
    const char **s = (const char **)ctx;
    *n = 0;
    if (cap && **s) *(char *)buf = *(*s)++, *n = 1;
    return 0;
}
static int count(void *ctx, const char *name, const agit_oid *id) {
    (void)id;
    ++*(int *)ctx;
    return !strcmp(name, "refs/tags/stop") ? 77 : 0;
}

static text out[2];
static int run(agit *g, const char *a, const char *b, const char *c, const char *d) {
    const char *v[4];
    int n = 0;
    v[0] = a, v[1] = b, v[2] = c, v[3] = d;
    while (n < 4 && v[n]) n++;
    out[0].n = out[1].n = 0, out[0].p[0] = out[1].p[0] = 0;
    return agit_run(g, n, v);
}

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }

int main(int argc, char **argv) {
    static char path[4000], report[8192];
    static const char one[] = "one\ntwo\nthree\n", two[] = "one\n2\nthree\n", tree[] = "100644 a.txt";
    static uint8_t object[100];
    agit *g = 0, *h = 0;
    agit_oid blob, id, tip, zero, top;
    agit_sha1_state st;
    char hex[41], *s = 0, *value = 0;
    uint8_t *data = 0;
    size_t n = 0;
    int type = 0, refs = 0;
    const char *input = "from the caller\n";
    if (argc != 2 || strlen(argv[1]) > 3000) return printf("usage: embed_test DIR\n"), 2;
    memset(&zero, 0, sizeof zero);
    OK(!strcmp(agit_version(), AGIT_VERSION) && !strcmp(AGIT_SCHEMA, "acuens-git/1") && !strcmp(agit_strerror(AGIT_ERR_NOTFOUND), "not found") && !strcmp(agit_strerror(0), "ok"));
    OK(agit_selftest(report, sizeof report) == 0 && strstr(report, "ok   ") && !strstr(report, "FAIL") && agit_selftest(0, 0) == 0);

    /* what needs no repository */
    agit_sha1("abc", 3, &id), agit_oid_text(&id, hex);
    OK(!strcmp(hex, "a9993e364706816aba3e25717850c26c9cd0d89d"));
    agit_sha1_init(&st), agit_sha1_update(&st, "a", 1), agit_sha1_update(&st, "bc", 2), agit_sha1_final(&st, &tip);
    OK(!memcmp(&id, &tip, sizeof id) && agit_oid_parse(hex, &tip) == AGIT_OK && !memcmp(&id, &tip, sizeof id) && agit_oid_parse("xyz", &tip) == AGIT_ERR_ARG);
    OK(agit_check_ref("refs/heads/main", 0) == AGIT_OK && agit_check_ref("refs/heads/a..b", 0) < 0 && agit_check_ref("HEAD", 1) == AGIT_OK);
    OK(agit_check_path("src/a.c") == AGIT_OK && agit_check_path("../a") == AGIT_ERR_SECURITY && agit_check_path("a/.GIT/b") == AGIT_ERR_SECURITY && agit_check_path("GIT~1") == AGIT_ERR_SECURITY);
    OK(agit_diff(one, sizeof one - 1, two, sizeof two - 1, 1, &s, &n) == AGIT_OK && !strcmp(s, "@@ -1,3 +1,3 @@\n one\n-two\n+2\n three\n") && n == strlen(s));
    agit_release(s), s = 0;
    OK(agit_diff(one, 5, one, 5, 3, &s, &n) == AGIT_OK && !*s && !n);
    agit_release(s), agit_release(0);

    /* a repository, by functions */
    OK(agit_new(&g) == AGIT_OK && !*agit_error(g) && !*agit_git_dir(g) && !*agit_work_tree(g));
    OK(agit_hash_object(AGIT_BLOB, one, sizeof one - 1, &blob) == AGIT_OK && agit_read(g, &blob, &type, &data, &n) < 0 && *agit_error(g));
    snprintf(path, sizeof path, "%s/r", argv[1]);
    OK(agit_init(g, path, "main", 0) == AGIT_OK && strstr(agit_git_dir(g), "/r/.git") && strstr(agit_work_tree(g), "/r"));
    OK(!agit_exists(g, &blob) && agit_read(g, &blob, &type, &data, &n) == AGIT_ERR_NOTFOUND);
    OK(agit_write(g, AGIT_BLOB, one, sizeof one - 1, &id) == AGIT_OK && !memcmp(&id, &blob, sizeof id) && agit_exists(g, &blob) == 1);
    OK(agit_read(g, &blob, &type, &data, &n) == AGIT_OK && type == AGIT_BLOB && n == sizeof one - 1 && !strcmp((const char *)data, one));
    agit_release(data), data = 0;
    memcpy(object, tree, sizeof tree), memcpy(object + sizeof tree, &blob, 20);
    OK(agit_write(g, AGIT_TREE, object, sizeof tree + 20, &top) == AGIT_OK);
    agit_oid_text(&top, hex);
    snprintf(report, sizeof report, "tree %s\nauthor A <a@example.com> 1700000000 +0000\ncommitter C <c@example.com> 1700000000 +0000\n\nmade by hand\n", hex);
    OK(agit_write(g, AGIT_COMMIT, report, strlen(report), &tip) == AGIT_OK);
    OK(agit_ref_update(g, "refs/heads/main", &tip, &zero, "commit (initial): made by hand") == AGIT_OK && agit_ref_update(g, "refs/heads/main", &tip, &zero, 0) == AGIT_ERR_EXISTS);
    OK(agit_ref_update(g, "refs/heads/../x", &tip, 0, 0) < 0 && agit_ref_read(g, "HEAD", &id) == AGIT_OK && !memcmp(&id, &tip, sizeof id));
    OK(agit_rev_parse(g, "main:a.txt", &id) == AGIT_OK && !memcmp(&id, &blob, sizeof id) && agit_rev_parse(g, "nope", &id) == AGIT_ERR_NOTFOUND);
    OK(agit_ref_update(g, "refs/tags/stop", &tip, 0, 0) == AGIT_OK && agit_ref_update(g, "refs/tags/v1", &tip, 0, 0) == AGIT_OK);
    OK(agit_ref_each(g, "refs/heads/", count, &refs) == AGIT_OK && refs == 1 && agit_ref_each(g, "", count, &refs) == 77 && refs == 3);
    OK(agit_ref_delete(g, "refs/tags/stop", &blob) == AGIT_ERR_CONFLICT && agit_ref_delete(g, "refs/tags/stop", &tip) == AGIT_OK && agit_ref_read(g, "refs/tags/stop", &id) == AGIT_ERR_NOTFOUND);
    OK(agit_config_get(g, "core.bare", &value) == AGIT_OK && !strcmp(value, "false"));
    agit_release(value), value = 0;
    OK(agit_config_get(g, "no.such", &value) == AGIT_ERR_NOTFOUND && !value);

    /* a pack: one blob, not compressed */
    {
        static const char data3[] = "abc";
        uint8_t p[64] = {'P', 'A', 'C', 'K', 0, 0, 0, 2, 0, 0, 0, 1, 0x33, 0x78, 0x01, 1, 3, 0, 0xFC, 0xFF, 'a', 'b', 'c'};
        agit_oid sum;
        put32(p + 23, 0x024D0127); /* Adler-32 */
        agit_sha1(p, 27, &sum), memcpy(p + 27, &sum, 20);
        agit_hash_object(AGIT_BLOB, data3, 3, &blob);
        OK(agit_add_pack(g, p, 47, &id) == AGIT_OK && agit_exists(g, &blob) == 1);
        p[21] ^= 1;
        OK(agit_add_pack(g, p, 47, &id) == AGIT_ERR_CORRUPT);
    }

    /* commands; the output comes to a function */
    agit_set_output(g, keep, out);
    OK(run(g, "status", "--json", 0, 0) == 0 && strstr(out[0].p, "\"branch\":\"main\"") && strstr(out[0].p, "\"staged\":[{\"status\":\"D\",\"path\":\"a.txt\"}]"));
    OK(run(g, "reset", "--hard", 0, 0) == 0 && run(g, "status", "-s", 0, 0) == 0 && !out[0].n);
    OK(run(g, "log", "--oneline", 0, 0) == 0 && strstr(out[0].p, "made by hand"));
    agit_set_input(g, feed, &input);
    OK(run(g, "hash-object", "-w", "--stdin", 0) == 0 && out[0].n == 41);
    agit_set_input(g, 0, 0);
    OK(run(g, "nonsense", 0, 0, 0) == 2 && !out[0].n && strstr(out[1].p, "nonsense") && run(g, "show", "nope", 0, 0) == 1);
    agit_set_output(g, refuse, 0);
    OK(run(g, "log", 0, 0, 0) == 1);
    agit_set_output(g, 0, 0);
    OK(run(g, "log", 0, 0, 0) == 0);
    agit_cancel(g); /* nothing runs: nothing happens */
    OK(run(g, "fsck", "--strict", 0, 0) == 0);

    /* two at once are strangers to each other; opened below its top; bare */
    OK(agit_new(&h) == AGIT_OK && agit_open(h, path) == AGIT_OK && !strcmp(agit_work_tree(h), agit_work_tree(g)) && agit_open(h, "/no/such/place") < 0);
    snprintf(path, sizeof path, "%s/bare.git", argv[1]);
    OK(agit_init(h, path, 0, 1) == AGIT_OK && !*agit_work_tree(h) && agit_exists(h, &blob) == 0 && agit_exists(g, &blob) == 1);
    agit_abandon(h);
    agit_free(h), agit_free(g), agit_free(0), g = 0;
    printf("embed_test: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
