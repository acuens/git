/*
 * acuens_git.h - acuens/git: a Git client in pure C99, one static library and one program. It reads
 * and writes the same repositories as git: loose objects, pack files, refs, the index, the
 * configuration; it speaks Git's smart HTTP protocol (versions 2 and 1) and to repositories on disk.
 *
 *   agit_run          a command as on the command line ("status", "--json"), output to a callback
 *   agit_open ...     a repository: objects, refs, revisions
 *   agit_sha1 ...     pieces that need no repository: hashes, names, diffs, checks of paths
 *
 * Every function that can fail returns AGIT_OK (0) or a negative error; agit_strerror() names it and
 * agit_error() says what happened. Nothing calls exit(), and there is no global state: an agit object
 * is used by one thread at a time, different objects by any threads. Damaged or hostile input is
 * answered with AGIT_ERR_CORRUPT, AGIT_ERR_LIMIT or AGIT_ERR_SECURITY.
 *
 * MIT License. https://github.com/acuens/git
 */
#ifndef ACUENS_GIT_H
#define ACUENS_GIT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AGIT_VERSION "1.0.0"
#define AGIT_SCHEMA "acuens-git/1"

/* ------------------------------------------------------------------ limits (test/invariants.json has them too) */

#define AGIT_MAX_OBJECT_BYTES 268435456 /* one object, inflated: 256 MiB */
#define AGIT_MAX_PACK_OBJECTS 4194304
#define AGIT_MAX_DELTA_DEPTH 128        /* deltas on deltas */
#define AGIT_MAX_TREE_DEPTH 256         /* directories inside each other */
#define AGIT_MAX_TREE_ENTRIES 1048576   /* in one tree object */
#define AGIT_MAX_INDEX_ENTRIES 1048576
#define AGIT_MAX_REFS 262144
#define AGIT_MAX_SYMREF_DEPTH 16
#define AGIT_MAX_TAG_DEPTH 64           /* tags of tags */
#define AGIT_MAX_CONFIG_DEPTH 16        /* include.path inside each other */
#define AGIT_MAX_CONFIG_BYTES 16777216
#define AGIT_MAX_PKT_LINE 65520
#define AGIT_MAX_DIFF_LINES 262144      /* on one side; above it the diff is linear and no longer minimal */

/* ------------------------------------------------------------------ errors */

enum {
    AGIT_OK = 0,
    AGIT_ERR = -1,
    AGIT_ERR_ARG = -2,          /* a bad argument */
    AGIT_ERR_NOMEM = -3,        /* out of memory */
    AGIT_ERR_CORRUPT = -4,      /* damaged data */
    AGIT_ERR_LIMIT = -5,        /* over one of the limits above */
    AGIT_ERR_SECURITY = -6,     /* a path or name that would leave the repository, or endanger it */
    AGIT_ERR_IO = -7,           /* reading or writing failed */
    AGIT_ERR_NOTFOUND = -8,     /* no such object, ref, file or repository */
    AGIT_ERR_EXISTS = -9,
    AGIT_ERR_CONFLICT = -10,    /* a lock is held, changes would be lost, not a fast-forward */
    AGIT_ERR_UNSUPPORTED = -11, /* valid, but not in this version */
    AGIT_ERR_NET = -12,         /* the connection, TLS or HTTP failed */
    AGIT_ERR_AUTH = -13,        /* the server wants other credentials */
    AGIT_ERR_REMOTE = -14,      /* the other side refused */
    AGIT_ERR_CANCELLED = -15
};

const char *agit_version(void);
const char *agit_strerror(int code);

/* ------------------------------------------------------------------ names of objects */

typedef struct agit_oid {
    uint8_t b[20];
} agit_oid;

enum { AGIT_COMMIT = 1, AGIT_TREE = 2, AGIT_BLOB = 3, AGIT_TAG = 4 };

typedef struct agit_sha1_state {
    uint32_t h[5];
    uint64_t n;
    uint8_t buf[64];
} agit_sha1_state;

void agit_sha1_init(agit_sha1_state *s);
void agit_sha1_update(agit_sha1_state *s, const void *p, size_t n);
void agit_sha1_final(agit_sha1_state *s, agit_oid *out);
void agit_sha1(const void *p, size_t n, agit_oid *out);

int agit_oid_parse(const char *hex, agit_oid *out); /* 40 hexadecimal digits and the end */
void agit_oid_text(const agit_oid *id, char out[41]);
/* the name that the data has as an object: the hash of "type size\0data" */
int agit_hash_object(int type, const void *data, size_t n, agit_oid *out);

/* ------------------------------------------------------------------ checks */

/* git check-ref-format: AGIT_OK for "refs/heads/main"; one level ("HEAD") only when one_level != 0 */
int agit_check_ref(const char *name, int one_level);
/* AGIT_ERR_SECURITY for a path that is not safe on every system: absolute, "..", ".git" in any spelling of any system
 * (".GIT", "GIT~1", ".git ", ".git::$INDEX_ALLOCATION"), a backslash, a device name, a dot or space at the end of a
 * name, control characters and : < > " | ? * */
int agit_check_path(const char *path);

/* ------------------------------------------------------------------ a repository */

typedef struct agit agit;

int agit_new(agit **out);
void agit_free(agit *g);
const char *agit_error(const agit *g); /* what the last failure was; "" after a success */

/* n bytes of text; fd: 1 output, 2 messages. Not 0: writing failed, the command stops with AGIT_ERR_IO */
typedef int (*agit_write_fn)(void *ctx, int fd, const void *data, size_t n);
void agit_set_output(agit *g, agit_write_fn fn, void *ctx); /* without one, output is dropped */
/* up to cap bytes of standard input for --stdin and "-"; *n = 0 at the end */
typedef int (*agit_read_fn)(void *ctx, void *buf, size_t cap, size_t *n);
void agit_set_input(agit *g, agit_read_fn fn, void *ctx);

/* One command, argv[0] its first word or a global option: {"-C", "dir", "log", "-n", "5", "--json"}. The value is
 * the exit status of the program: 0, 1 for a failure (or a difference with diff --exit-code), 2 for bad arguments.
 * After agit_open or agit_init it works on that repository, and paths are relative to the root of its working tree;
 * otherwise it looks for one from the current directory (or -C) upwards, and forgets it afterwards. The repository of
 * g stays open and as it was when the command fails, has a -C of its own, or is init or clone. Like the program it
 * heeds the environment: GIT_DIR, GIT_CONFIG_GLOBAL, GIT_CEILING_DIRECTORIES, the names, GH_TOKEN and so on; unlike
 * the program it never asks for a password on the terminal */
int agit_run(agit *g, int argc, const char *const *argv);

/* the repository at path or above it, up to GIT_CEILING_DIRECTORIES; NULL: the current directory. After a failure of
 * these two g has none */
int agit_open(agit *g, const char *path);
int agit_init(agit *g, const char *path, const char *branch, int bare); /* branch NULL: init.defaultBranch, main */
const char *agit_git_dir(const agit *g);   /* "" before agit_open */
const char *agit_work_tree(const agit *g); /* "" for a bare one */

/* from any thread or a signal handler: what runs stops with AGIT_ERR_CANCELLED at the next step */
void agit_cancel(agit *g);
/* for a signal handler that ends the process: removes the lock and temporary files of g. g is not usable afterwards */
void agit_abandon(agit *g);

/* objects: *data is freed with agit_release; a NUL that does not count follows the data */
int agit_read(agit *g, const agit_oid *id, int *type, uint8_t **data, size_t *n);
int agit_write(agit *g, int type, const void *data, size_t n, agit_oid *out);
int agit_exists(agit *g, const agit_oid *id); /* 1 or 0 */
void agit_release(void *p);
/* a pack as it comes from a server or a file (thin ones too) into objects/pack */
int agit_add_pack(agit *g, const void *pack, size_t n, agit_oid *name);

/* refs: symbolic ones are followed, so that HEAD stands for its branch. Names begin with "refs/", or are HEAD or like
 * ORIG_HEAD */
int agit_ref_read(agit *g, const char *name, agit_oid *out);
/* old_id NULL: whatever it is now; all zeros: it must not exist. message goes to the reflog, may be NULL */
int agit_ref_update(agit *g, const char *name, const agit_oid *new_id, const agit_oid *old_id, const char *message);
int agit_ref_delete(agit *g, const char *name, const agit_oid *old_id);
/* every ref below prefix ("refs/tags/", "" for all) by name; fn != 0 stops and is returned */
typedef int (*agit_ref_fn)(void *ctx, const char *name, const agit_oid *id);
int agit_ref_each(agit *g, const char *prefix, agit_ref_fn fn, void *ctx);
/* "HEAD~3", "v1.0^{commit}", "main:src/a.c", an abbreviation that is unique */
int agit_rev_parse(agit *g, const char *rev, agit_oid *out);
int agit_config_get(agit *g, const char *key, char **value); /* the last value; agit_release */

/* ------------------------------------------------------------------ differences */

/* the hunks ("@@ -1,3 +1,4 @@ ...") that make b out of a; *out is freed with agit_release; "" when they are equal.
 * context: lines around a change, 3 as a rule */
int agit_diff(const void *a, size_t a_n, const void *b, size_t b_n, int context, char **out, size_t *out_n);

/* known answers and round trips in memory, a line each into report (may be NULL); 0: all passed */
int agit_selftest(char *report, size_t cap);

#ifdef __cplusplus
}
#endif
#endif /* ACUENS_GIT_H */
