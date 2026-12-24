/*
 * agit_self.c - agit_selftest(): known answers and round trips, all in memory. It touches no file.
 */
#include "agit_internal.h"

typedef struct self {
    char *p;
    size_t n, cap;
    int failed;
    agit *g;
} self;

static void say(self *s, const char *what, int ok) {
    const char *head = ok ? "ok   " : "FAIL ";
    const size_t n = strlen(what);
    if (!ok) s->failed++;
    if (!s->p || s->cap - s->n < n + 7) return;
    memcpy(s->p + s->n, head, 5), memcpy(s->p + s->n + 5, what, n);
    s->n += n + 5;
    s->p[s->n++] = '\n', s->p[s->n] = 0;
}

static int is_hex(const agit_oid *id, const char *hex) {
    char t[41];
    agit_oid_text(id, t);
    return !strcmp(t, hex);
}

static void hashes(self *s) {
    agit_oid id;
    agit_sha1_state st;
    char a[1000];
    int i;
    agit_sha1("abc", 3, &id);
    say(s, "SHA-1 of abc", is_hex(&id, "a9993e364706816aba3e25717850c26c9cd0d89d"));
    memset(a, 'a', sizeof a);
    agit_sha1_init(&st);
    for (i = 0; i < 1000; i++) agit_sha1_update(&st, a, sizeof a);
    agit_sha1_final(&st, &id);
    say(s, "SHA-1 of a million a", is_hex(&id, "34aa973cd4c4daa4f61eeb2bdbad27316534016f"));
    agit_hash_object(AGIT_BLOB, "hello world\n", 12, &id);
    say(s, "the name of a blob", is_hex(&id, "3b18e512dba79e4c8300dd08aeb37f8e728b8dad"));
    agit_hash_object(AGIT_TREE, "", 0, &id);
    say(s, "the name of the empty tree", is_hex(&id, "4b825dc642cb6eb9a060e54bf8d69288fbee4904"));
    say(s, "a name read and written", agit_oid_parse("3b18e512dba79e4c8300dd08aeb37f8e728b8dad", &id) == AGIT_OK && agit_oid_parse("3b18e5", &id) != AGIT_OK);
}

static void names(self *s) {
    static const char bad_refs[] = "refs/heads/a..b\0refs/heads/.a\0refs/heads/a.lock\0refs/heads/a b\0refs/heads/\0/a/b\0refs//a\0refs/heads/@{\0a/b~1\0";
    static const char bad_paths[] = "../a\0a/../b\0/a\0.git/config\0a/.GIT/b\0.git \0.git::$INDEX_ALLOCATION\0GIT~1/x\0a\\b\0con\0a//b\0";
    const char *p;
    int ok = agit_check_ref("refs/heads/main", 0) == AGIT_OK && agit_check_ref("HEAD", 1) == AGIT_OK && agit_check_ref("HEAD", 0) != AGIT_OK;
    AG_EACH(p, bad_refs) ok &= agit_check_ref(p, 0) != AGIT_OK;
    say(s, "names of refs", ok);
    ok = agit_check_path("src/main.c") == AGIT_OK && agit_check_path(".gitignore") == AGIT_OK && agit_check_path("") != AGIT_OK;
    AG_EACH(p, bad_paths) ok &= agit_check_path(p) != AGIT_OK;
    say(s, "names of files", ok);
    say(s, "patterns", ag_glob("*.c", "main.c", 1, 0) && !ag_glob("*.c", "a/main.c", 1, 0) && ag_glob("**/x/*.[ch]", "a/b/x/y.h", 1, 0) && !ag_glob("a?c", "a/c", 1, 0));
}

static void objects(agit *g, void *arg) {
    self *s = (self *)arg;
    static const char text[] = "the same words again, the same words again, and the same words again\n";
    static const char commit[] = "tree 4b825dc642cb6eb9a060e54bf8d69288fbee4904\nauthor A U Thor <a@example.com> 1112911993 -0700\n"
                                 "committer C <c@example.com> 1112911993 -0700\n\nfirst\n\nbody\n";
    size_t n = 0, m = 0;
    uint8_t *d = ag_delta_make(g, (const uint8_t *)text, sizeof text - 1, (const uint8_t *)text + 5, sizeof text - 6, 1000, &n), *back = 0;
    ag_obj o;
    ag_commit c;
    ag_buf b = {0};
    ag_time t;
    if (d) back = ag_delta_apply(g, (const uint8_t *)text, sizeof text - 1, d, n, &m);
    say(s, "a delta made and applied", back && m == sizeof text - 6 && !memcmp(back, text + 5, m));
    o.type = AGIT_COMMIT, o.p = (uint8_t *)ag_strdup(g, commit), o.n = sizeof commit - 1;
    ag_commit_parse(g, &o, &c);
    ag_put_subject(g, &b, c.msg, c.msg_n);
    ag_date_put(g, &b, c.author.when, "default");
    say(s, "a commit read", !strcmp(ag_cstr(g, &b), "firstThu Apr 7 15:13:13 2005 -0700") && !c.n_parents);
    say(s, "a date read", ag_date_parse(g, "2005-04-07T22:13:13Z", &t) && t.t == 1112911993);
#ifndef AGIT_NO_NET
    b.n = 0;
    ag_pkt_put(g, &b, "want %s\n", "x");
    {
        const char *line;
        size_t len, used;
        say(s, "a packet line", !strcmp(ag_cstr(g, &b), "000bwant x\n") && ag_pkt(g, b.p, b.n, &line, &len, &used) == AG_PKT_DATA && used == 11 && len >= 6 && !memcmp(line, "want x", 6));
    }
#endif
}

static void bad_tree(agit *g, void *arg) {
    static const char tree[] = "100644 b\0aaaaaaaaaaaaaaaaaaaa100644 a\0bbbbbbbbbbbbbbbbbbbb";
    ag_obj o;
    ag_tree t;
    (void)arg;
    o.type = AGIT_TREE, o.p = (uint8_t *)ag_strndup(g, tree, sizeof tree - 1), o.n = sizeof tree - 1;
    ag_tree_init(&t, &o);
    while (ag_tree_next(g, &t)) {}
}
static void bad_delta(agit *g, void *arg) {
    static const uint8_t d[] = {4, 4, 0x91, 200, 4}; /* copies from behind the end */
    size_t n;
    (void)arg;
    ag_delta_apply(g, (const uint8_t *)"abcd", 4, d, sizeof d, &n);
}

int agit_selftest(char *report, size_t cap) {
    self s;
    char *diff = 0;
    size_t n = 0;
    memset(&s, 0, sizeof s);
    if (report && cap) s.p = report, s.cap = cap, *report = 0;
    hashes(&s);
    names(&s);
    say(&s, "a difference", agit_diff("a\nb\nc\n", 6, "a\nx\nc\n", 6, 3, &diff, &n) == AGIT_OK && diff && !strcmp(diff, "@@ -1,3 +1,3 @@\n a\n-b\n+x\n c\n"));
    agit_release(diff);
    if (agit_new(&s.g) != AGIT_OK) {
        say(&s, "memory", 0);
        return s.failed;
    }
    say(&s, "objects without a failure", ag_try(s.g, objects, &s, 1) == AGIT_OK);
    say(&s, "a tree out of order is refused", ag_try(s.g, bad_tree, 0, 1) == AGIT_ERR_CORRUPT);
    say(&s, "a delta out of bounds is refused", ag_try(s.g, bad_delta, 0, 1) == AGIT_ERR_CORRUPT);
    agit_free(s.g);
    return s.failed;
}
