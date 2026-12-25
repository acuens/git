/*
 * agit_internal.h - what the sources of acuens/git share. Global symbols are agit_* (public) or ag_*.
 *
 * Errors: ag_fail() jumps to the innermost ag_try() with a code and a message. Memory and everything
 * else that must be given back (files, locks, decoders) is a block in the list of the running
 * context; ag_try() frees what was made since it began, newest first, and calls the block's drop
 * function before. So a failure at any point, an allocation or a write included, leaves nothing
 * behind: no memory, no open file, no ".lock".
 */
#ifndef AGIT_INTERNAL_H
#define AGIT_INTERNAL_H

#include "acuens_git.h"

#include <setjmp.h>
#include <stdarg.h>
#include <string.h>

#if defined(_WIN32)
#define AG_WIN 1
#else
#define AG_WIN 0
#endif

#if defined(_WIN32) && defined(__x86_64__)
#define AG_CATCH(b) _setjmp(b, NULL) /* no frame: longjmp only sets the registers, no unwind tables are needed */
#else
#define AG_CATCH(b) setjmp(b)
#endif

#if defined(__GNUC__) || defined(__clang__)
#define AG_NORETURN __attribute__((noreturn))
#define AG_NOINLINE __attribute__((noinline))
#else
#define AG_NORETURN
#define AG_NOINLINE
#endif

#define AG_MIN(a, b) ((a) < (b) ? (a) : (b))
#define AG_MAX(a, b) ((a) > (b) ? (a) : (b))
#define AG_COUNT(a) (sizeof(a) / sizeof *(a))

/* ------------------------------------------------------------------ the running context (agit_util.c) */

typedef struct ag_rt ag_rt;

typedef struct ag_blk { /* in front of every block of memory */
    struct ag_blk *prev, *next;
    size_t size;
    void (*drop)(ag_rt *rt, void *p); /* called before it is freed; may be NULL */
} ag_blk;

typedef struct ag_frame {
    ag_blk mark; /* in the list: blocks newer than this one are the frame's */
    struct ag_frame *up;
    jmp_buf jb;
    int code, scope;
} ag_frame;

typedef struct ag_buf { /* zeroed is empty */
    char *p;
    size_t n, cap;
} ag_buf;

struct ag_file;

struct ag_rt { /* what is used most comes first: small offsets are small code */
    int json, quiet, no_pager;
    int status;        /* the exit status a command asks for */
    int out_tty, err_tty, may_ask; /* the program with a person before it, not the library */
    ag_blk temp, keep; /* two rings: what a failure frees, what stays until ag_free or the end */
    ag_frame *top;
    int code;
    char msg[1024];
    volatile int cancel;
    const char *volatile junk; /* a clone that is not finished: its Git directory, and the directory that was made for it or NULL */
    const char *junk_root;
    volatile int waiting; /* for a server */
    struct ag_file *files; /* open for writing, with a path to remove when they are given up */
    agit_write_fn write;
    void *write_ctx;
    agit_read_fn read;
    void *read_ctx;
    ag_buf out;        /* standard output not written yet */
    uint32_t serial;   /* names of temporary files */
    void *enc, *dec;   /* Deflate, kept from object to object (agit_pack.c) */
    ag_buf overrides;  /* -c KEY=VALUE, each with its NUL */
    char *git_dir, *work_tree, *start; /* --git-dir, --work-tree, -C; NULL */
};

typedef struct ag_cfg ag_cfg;
typedef struct ag_odb ag_odb;
typedef struct ag_ignore ag_ignore;

struct agit { /* a repository; a second one of the same run (the other side of a local fetch) shares rt */
    ag_rt *rt;
    int own_rt;
    char *dir;    /* .git, absolute, no slash at the end; NULL: none open */
    char *common; /* the same but in a linked working tree */
    char *work;   /* NULL: bare */
    char *prefix; /* the current directory below work: "" or "src/" */
    ag_cfg *cfg;
    ag_odb *odb;
    int precious; /* extensions.preciousObjects */
    int bad_refs; /* ag_refs has found damaged ones */
    int protect_ntfs; /* 1: names that are dangerous on Windows are refused everywhere */
    int icase, symlinks, filemode, quotepath;
    struct ag_shallow *shallow;
    struct ag_packed *packed;
    struct ag_commits *commits;
};

AG_NORETURN void ag_fail(agit *g, int code, const char *fmt, ...);
AG_NORETURN void ag_rethrow(agit *g, int code); /* after ag_try: the same failure again */
AG_NORETURN void ag_nomem(ag_rt *rt);
AG_NORETURN void ag_damaged(agit *g, const char *path); /* these three: what several places have to say */
AG_NORETURN void ag_lost(agit *g, const agit_oid *id);
AG_NORETURN void ag_unknown(agit *g, const char *rev);
/* fn(g, arg): 0, or the code of the failure. scope != 0: on success too, what was made is freed */
int ag_try(agit *g, void (*fn)(agit *g, void *arg), void *arg, int scope);
void ag_tick(agit *g); /* fails when it is cancelled */

void *ag_alloc(agit *g, size_t n);
void *ag_zalloc(agit *g, size_t n);
void *ag_zalloc_drop(agit *g, size_t n, void (*drop)(ag_rt *rt, void *p));
void *ag_realloc(agit *g, void *p, size_t n);
void ag_free(void *p);
void ag_keep(agit *g, void *p);   /* survives a failure from now on */
void ag_instead(void *p, void *old); /* lives as long as old, which is freed */
void *ag_detach(void *p);         /* belongs to the caller of the library: agit_release */
#define AG_NEW(g, type) ((type *)ag_zalloc(g, sizeof(type)))
#define AG_ARR(g, type, n) ((type *)ag_alloc(g, ag_mul(g, n, sizeof(type))))
size_t ag_mul(agit *g, size_t a, size_t b);
/* room for one more in an array that grows by half */
void *ag_more(agit *g, void *p, size_t *cap, size_t size); /* a larger array */
#define AG_ROOM(g, a, n, cap, type) \
    do { \
        if ((n) >= (cap)) (a) = (type *)ag_more(g, a, &(cap), sizeof(type)); \
    } while (0)

char *ag_strdup(agit *g, const char *s);
char *ag_strndup(agit *g, const char *s, size_t n);

/* text. The directives: %s; %S pointer and size_t; %c; %d int; %u unsigned; %o %x unsigned; %l int64_t; %L uint64_t;
 * %H const agit_oid * (40 digits); %a the same, abbreviated (needs a repository); a width with 0 or - in front of d u o x l L s.
 * For JSON: %j a quoted string or null; %J the same from pointer and size_t; %i const agit_oid *, null when NULL or zero; %b true or false */
void ag_room(agit *g, ag_buf *b, size_t more);
void ag_put(agit *g, ag_buf *b, const void *p, size_t n);
void ag_puts(agit *g, ag_buf *b, const char *s);
void ag_putc(agit *g, ag_buf *b, int c);
void ag_fmt(agit *g, ag_buf *b, const char *fmt, ...);
void ag_vfmt(agit *g, ag_buf *b, const char *fmt, va_list ap);
char *ag_str(agit *g, const char *fmt, ...); /* a new string */
char *ag_cstr(agit *g, ag_buf *b); /* with its NUL; "" when empty */

void ag_out(agit *g, const char *fmt, ...);
void ag_outn(agit *g, const void *p, size_t n);
void ag_flush(agit *g);
void ag_note(agit *g, const char *fmt, ...); /* a line of its own to the messages, but not when quiet or with --json */
size_t ag_input(agit *g, void *buf, size_t cap); /* standard input */
void ag_read_all(agit *g, ag_buf *b, size_t max);
void ag_json_key(agit *g, int *comma, const char *key); /* ,"key": */
void ag_json_begin(agit *g, const char *command, const char *fmt, ...); /* {"schema":...,"command":...,"ok":true and more */
void ag_json_end(agit *g, const char *more); /* closes it, behind "]" or whatever */
void ag_json_all(agit *g, const char *command, const char *fmt, ...); /* all three */
void ag_quote(agit *g, ag_buf *b, const char *path, int always); /* as git prints a path, in "" when it must be */
char *ag_quoted(agit *g, const char *path);

int ag_starts(const char *s, const char *with);
int ag_ends(const char *s, const char *with);
int ag_lower(int c);
int ag_space(int c);
int ag_icmp(const char *a, const char *b);
int ag_icmpn(const char *a, const char *b, size_t n);
int ag_hexval(int c);
int ag_number(const char *s, size_t n, unsigned base, uint64_t max, uint64_t *v); /* 1: all n characters are digits, <= max */
size_t ag_utf8(const char *s, size_t n, uint32_t *cp); /* one character: its length; 0 when it is none */
size_t ag_columns(const char *s, size_t n); /* how wide it is on a terminal */

#define ag_oid_cmp(x, y) memcmp((x)->b, (y)->b, 20)
#define ag_oid_eq(x, y) (!memcmp((x)->b, (y)->b, 20))
int ag_oid_zero(const agit_oid *a);
int ag_oid_hex(const char *hex, agit_oid *out); /* the first 40 characters: 1 when they are digits */

/* a table from names to numbers; zeroed is empty */
typedef struct ag_map {
    agit_oid *k;
    uint32_t *v; /* value + 1, 0: free */
    size_t n, cap;
} ag_map;
uint32_t *ag_map_at(agit *g, ag_map *m, const agit_oid *id, int add); /* NULL: absent (add == 0); *it is 0 when new */
void ag_map_free(ag_map *m);

/* dates */
typedef struct ag_time {
    int64_t t;  /* seconds since 1970 */
    int tz;     /* +0800 is 800 */
} ag_time;
void ag_civil(int64_t t, int64_t c[7]); /* year month day hour minute second weekday(0 Sunday) */
int64_t ag_seconds(const int64_t c[6]);
int ag_date_parse(agit *g, const char *s, ag_time *out); /* 1 when it is one */
/* mode: "default" "iso" "iso-strict" "short" "unix" "raw" "rfc" "relative" "local"; 0 when there is no such one */
int ag_date_put(agit *g, ag_buf *b, ag_time t, const char *mode);

/* ------------------------------------------------------------------ the operating system (agit_os.c) */

void *ag_sys_malloc(size_t n);
void *ag_sys_realloc(void *p, size_t n);
void ag_sys_free(void *p);
void *ag_sys_calloc(size_t n, size_t m);
#ifdef AGIT_TEST
void ag_test_fail_at(int64_t alloc, int64_t io); /* so many more succeed, then one fails; -1: never */
int64_t ag_test_count(int io);                   /* allocations or writes so far */
int64_t ag_test_live(void);                      /* blocks not freed */
#endif

enum { AG_NONE = 0, AG_FILE = 1, AG_DIR = 2, AG_LINK = 3, AG_OTHER = 4 };
typedef struct ag_stat {
    int kind; /* AG_NONE: nothing there */
    int exec, beyond_link; /* ag_wstat: nothing there, for a link is on the way */
    uint64_t size;
    int64_t mtime, ctime;
    uint32_t mtime_ns, ctime_ns, dev, ino, uid, gid;
} ag_stat;

int ag_lstat(agit *g, const char *path, ag_stat *st); /* the kind */
int ag_stat_follow(agit *g, const char *path, ag_stat *st);
int ag_isdir(agit *g, const char *path);

/* Inside of a .git directory no link is followed, on the whole way: what is behind it is not of this repository. The
 * directory itself may be one. All that is read, written or removed there by a name of its own is named by these */
size_t ag_linked(agit *g, char *path, size_t n); /* the length of the part of it that is a link, 0: none; the first n bytes are not looked at */
char *ag_own(agit *g, const char *dir, const char *name); /* dir/name; AGIT_ERR_SECURITY when a link is on the way, or it is one */

enum { AG_READ = 0, AG_CREATE = 1 /* it must not exist */, AG_TRUNC = 2, AG_APPEND = 3 };
typedef struct ag_file { /* a block with a drop function: closed when freed, and removed unless committed */
    struct ag_file *next; /* in rt->files */
    ag_rt *rt;
    int64_t h;
    int remove; /* when it is given up */
    char *path;
    char *final; /* ag_lock: the name it takes */
} ag_file;
/* NULL when there is no such file (reading) or there is one already (AG_CREATE); other errors fail */
ag_file *ag_open(agit *g, const char *path, int how, int exec);
size_t ag_read(agit *g, ag_file *f, void *buf, size_t n);                /* 0 at the end */
size_t ag_read_at(agit *g, ag_file *f, uint64_t off, void *buf, size_t n);
void ag_write(agit *g, ag_file *f, const void *p, size_t n);
void ag_write_at(agit *g, ag_file *f, uint64_t off, const void *p, size_t n);
uint64_t ag_size(agit *g, ag_file *f);
void ag_sync(agit *g, ag_file *f);
void ag_close(ag_file *f); /* what was written stays */
void ag_drop(agit *g, ag_file *f); /* it is removed */
ag_file *ag_lock(agit *g, const char *path); /* "path.lock", made here and now; AGIT_ERR_CONFLICT when it is there */
ag_file *ag_temp(agit *g, const char *dir, const char *base); /* a new file in dir */
void ag_finish(agit *g, ag_file *f, const char *to); /* closed and renamed; to NULL: f->final */

/* a whole file; NULL when there is none, or it is not a file. Over max: AGIT_ERR_LIMIT */
char *ag_slurp(agit *g, const char *path, size_t max, size_t *n);
char *ag_slurp_own(agit *g, const char *dir, const char *name, size_t max, size_t *n); /* of ag_own() */
void ag_spit(agit *g, const char *path, const void *p, size_t n); /* through a lock */
int ag_mkdir(agit *g, const char *path); /* 1 made, 0 there already */
void ag_mkdirs(agit *g, const char *path);     /* with those above it */
void ag_mkparents(agit *g, const char *path);  /* of a file */
int ag_unlink(agit *g, const char *path);      /* 0 when there was nothing */
int ag_rmdir(agit *g, const char *path);       /* 0 when it is not empty or not there */
void ag_rmtree(agit *g, const char *path);     /* links are not followed */
void ag_rename(agit *g, const char *from, const char *to); /* a file, over another one */
char *ag_readlink(agit *g, const char *path);
int ag_symlink(agit *g, const char *target, const char *path); /* 0: not possible here */
void ag_utime(agit *g, const char *path, int64_t t);

typedef struct ag_name {
    char *name;
    int kind;
} ag_name;
ag_name *ag_list(agit *g, const char *path, size_t *n); /* a directory, by name; NULL when there is none */

char *ag_getenv(agit *g, const char *name); /* NULL when unset */
char *ag_home(agit *g);
char *ag_cwd(agit *g);
char *ag_abs(agit *g, const char *path);  /* absolute, "/" only, no "." or ".." */
int ag_is_abs(const char *path);
char *ag_in(agit *g, const char *dir, const char *name); /* dir/name */
char *ag_join(agit *g, const char *a, const char *b); /* a/b, or b when that is absolute */
char *ag_dir_of(agit *g, const char *path); /* what stands before the last '/', and there must be one */
int64_t ag_now(uint32_t *ns);
int ag_tz(int64_t t); /* the local offset then, +0800 is 800 */
uint32_t ag_pid(void);
void ag_sleep(int ms);
/* cmd by the system's shell, in to its input, its output to out; the exit status */
int ag_shell(agit *g, const char *cmd, const char *in, ag_buf *out);
char *ag_prompt(agit *g, const char *text, int secret); /* from the terminal; NULL when there is none */
/* for the program */
typedef struct ag_term { /* standard output or messages */
    int fd, tty;
    uint8_t part[4]; /* the start of a character whose rest has not come */
    size_t n;
} ag_term;
void ag_term_open(ag_term *t, int fd);
int ag_term_write(ag_term *t, const void *p, size_t n);
int ag_std_read(void *p, size_t cap, size_t *n);
void ag_on_interrupt(void (*fn)(int status));
AG_NORETURN void ag_exit_now(int status);
void ag_os_abandon(ag_rt *rt);

/* ------------------------------------------------------------------ configuration (agit_cfg.c) */

void ag_cfg_load(agit *g);
void ag_cfg_free(agit *g);
const char *ag_get(agit *g, const char *key); /* the last value; NULL: not set. "" for a key alone, see ag_get_bool */
int ag_get_bool(agit *g, const char *key, int dflt);
int64_t ag_get_int(agit *g, const char *key, int64_t dflt);
/* every value of a key, or with a prefix that ends in "." every key below it ("": all); fn != 0 stops. value NULL: a key
 * alone, which is true. from: AG_ANY, or AG_SAFE to leave out what the repository itself says, or one of the levels */
enum { AG_SYSTEM = 0, AG_GLOBAL = 1, AG_LOCAL = 2, AG_COMMAND = 3, AG_ANY = -1, AG_SAFE = -2 };
int ag_get_each(agit *g, const char *key, int from, int (*fn)(agit *g, void *ctx, const char *key, const char *value), void *ctx);
char *ag_cfg_key(agit *g, const char *key); /* as keys are kept, in lower case but for the part in the middle; NULL: not a key */
char *ag_cfg_path(agit *g, int global); /* the file that is written */
/* value NULL: remove. all: every value of the key goes, else more than one is an error */
int ag_cfg_set(agit *g, const char *file, const char *key, const char *value, int all, int add); /* 0: nothing to remove */
int ag_cfg_section(agit *g, const char *file, const char *section, const char *to); /* renamed, or removed (NULL) */
int ag_bool(const char *v); /* 1, 0, -1: neither */
char *ag_expand(agit *g, const char *path); /* ~/ */

/* ------------------------------------------------------------------ objects (agit_odb.c, agit_pack.c, agit_obj.c) */

typedef struct ag_pack {
    struct ag_pack *next;
    char *path; /* without ".pack" */
    ag_file *f;
    uint64_t size;
    uint8_t *idx;
    size_t idx_n;
    uint32_t count;
    const uint8_t *fan, *names, *crcs, *off32, *off64;
    uint32_t n64;
    int keep, bad;
    int64_t mtime;
    struct { /* pieces of the file */
        uint64_t at;
        size_t n;
        uint8_t *p;
    } win[8];
    /* index-pack: no .idx yet, bases of REF_DELTA are found here */
    struct ag_raw *raw;
    uint32_t n_raw;
    uint32_t *by_off; /* entries of the .idx in the order of the file */
} ag_pack;

struct ag_odb {
    char **dirs; /* objects, then the alternates */
    size_t n_dirs;
    ag_pack *packs;
    int scanned;
    struct {
        const ag_pack *pk;
        uint64_t off;
        uint8_t *p;
        size_t n;
        int type;
    } cache[256]; /* bases of deltas */
    size_t cached;
    struct {
        agit_oid *a;
        size_t n, cap;
        int read;
    } loose[256]; /* names by their first byte, for abbreviations */
};

typedef struct ag_obj {
    int type;
    uint8_t *p; /* a NUL after it */
    size_t n;
} ag_obj;

void ag_odb_open(agit *g);
void ag_odb_free(agit *g);
void ag_odb_shut(agit *g); /* no pack is open, and what is there is read again when it is needed */
void ag_odb_rescan(agit *g);
void ag_odb_scan(agit *g);
int ag_has(agit *g, const agit_oid *id);
int ag_find(agit *g, const agit_oid *id, ag_obj *o); /* 0 when it is not there */
void ag_get_obj(agit *g, const agit_oid *id, int type, ag_obj *o); /* type 0: any. Fails when missing or of another type */
int ag_header(agit *g, const agit_oid *id, uint64_t *size); /* the type, 0 when it is not there */
void ag_hash(int type, const void *p, size_t n, agit_oid *out);
int ag_put_obj(agit *g, int type, const void *p, size_t n, agit_oid *out); /* 1: new, 0: it was there */
char *ag_loose_path(agit *g, const char *dir, const agit_oid *id);
void ag_loose_read(agit *g, const char *path, const agit_oid *id, ag_obj *o, int check);
int ag_loose_each(agit *g, int (*fn)(agit *g, void *ctx, const agit_oid *id, const char *path), void *ctx); /* of this repository */
/* the names that begin with the n digits: how many (2 stands for more), *out the first */
int ag_abbrev_find(agit *g, const char *hex, size_t n, agit_oid *out);
size_t ag_abbrev_len(agit *g, const agit_oid *id, size_t least); /* digits that are enough for it, or (NULL) as a rule; least 0: core.abbrev */
const char *ag_type_name(int type);
int ag_type_of(const char *s, size_t n);

void ag_pack_close(ag_pack *pk);
int ag_pack_find(const ag_pack *pk, const agit_oid *id, uint32_t *at);
uint64_t ag_pack_offset(agit *g, const ag_pack *pk, uint32_t i);
void ag_pack_load(agit *g, ag_pack *pk);
void ag_pack_read(agit *g, ag_pack *pk, uint64_t off, ag_obj *o);
int ag_pack_header(agit *g, ag_pack *pk, uint64_t off, uint64_t *size);
int ag_pack_verify(agit *g, ag_pack *pk, int (*fn)(agit *g, void *ctx, const agit_oid *id, const ag_obj *o), void *ctx);

typedef struct ag_ipack { /* a pack that comes in */
    ag_file *f;
    char *dir;
    agit_sha1_state sha;
    uint64_t n;
    uint8_t tail[20]; /* the last bytes, not hashed yet */
    size_t n_tail;
} ag_ipack;
void ag_ipack_begin(agit *g, ag_ipack *ip);
void ag_ipack_data(agit *g, ag_ipack *ip, const void *p, size_t n);
/* checks everything and puts pack and .idx in place. 0 objects: nothing is kept */
uint32_t ag_ipack_end(agit *g, ag_ipack *ip, agit_oid *name, int connected);

typedef struct ag_want { /* an object to pack */
    agit_oid id;
    uint32_t hint; /* of its path: like ones side by side */
} ag_want;
typedef struct ag_list_ {
    ag_want *a;
    size_t n, cap;
    ag_map seen;
} ag_wants;
/* the pack of these objects to sink; the number that names it */
typedef void (*ag_sink)(agit *g, void *ctx, const void *p, size_t n);
void ag_pack_objects(agit *g, ag_wants *w, int deltas, ag_sink sink, void *ctx, agit_oid *trailer);
uint8_t *ag_delta_make(agit *g, const uint8_t *a, size_t an, const uint8_t *b, size_t bn, size_t max, size_t *n);
uint8_t *ag_delta_apply(agit *g, const uint8_t *base, size_t bn, const uint8_t *d, size_t dn, size_t *n);
void ag_deflate(agit *g, const void *a, size_t an, const void *b, size_t bn, ag_buf *out); /* a and b in one zlib stream, appended */

typedef struct ag_tree { /* reads a tree */
    const char *p, *end;
    const char *last;
    size_t last_n;
    int last_dir;
    /* the entry */
    uint32_t mode, raw; /* one of the five; as it is written */
    const char *name;
    size_t len;
    agit_oid id;
} ag_tree;
void ag_tree_init(ag_tree *t, const ag_obj *o);
int ag_tree_next(agit *g, ag_tree *t); /* 0 at the end; AGIT_ERR_CORRUPT, AGIT_ERR_SECURITY */
void ag_tree_check(agit *g, const ag_obj *o); /* all of it, before it is written or called good */
#define AG_IS_DIR(m) (((m) & 0170000) == 0040000)
#define AG_IS_LNK(m) (((m) & 0170000) == 0120000)
#define AG_IS_SUB(m) (((m) & 0170000) == 0160000)
#define AG_IS_REG(m) (((m) & 0170000) == 0100000)
int ag_is_dotgit(const char *s, size_t n, int all);
int ag_name_ok(const agit *g, const char *name, size_t n, int strict); /* one component. strict: as a file. g NULL: every rule */
int ag_path_ok(const agit *g, const char *path, int strict);
void ag_path_must(agit *g, const char *path); /* a file is written there */
void ag_deep(agit *g, const char *what, int depth);
char *ag_abs_new(agit *g, const char *path); /* ag_abs() for what will be made: Windows could not remove "x." or "nul" again */
int ag_name_cmp(const char *a, size_t an, int adir, const char *b, size_t bn, int bdir); /* Git's order in a tree */
int ag_path_cmp(const char *a, const char *b); /* bytes: the order of the index */
/* the entry of a path in a tree: 0 when there is none */
int ag_tree_path(agit *g, const agit_oid *tree, const char *path, agit_oid *id, uint32_t *mode);

typedef struct ag_person {
    const char *name, *mail; /* only with their lengths, never one minus the other: mail is "" when there is no "<...>" */
    size_t name_n, mail_n;
    size_t who_n; /* from name to the last '>', without the date */
    int whole;    /* 0: without "<...>", so that there is no name either; 1: without a date that is one; 2: all is there */
    ag_time when;
} ag_person;
typedef struct ag_commit { /* points into the object */
    agit_oid tree;
    agit_oid *parents;
    size_t n_parents;
    ag_person author, committer;
    const char *msg; /* NUL-terminated */
    size_t msg_n;
    const char *encoding;
    size_t encoding_n;
    int signed_;
} ag_commit;
void ag_commit_parse(agit *g, const ag_obj *o, ag_commit *c);
void ag_person_parse(const char *s, size_t n, ag_person *p);
typedef struct ag_tag {
    agit_oid id;
    int type;
    const char *name;
    size_t name_n;
    ag_person tagger;
    int has_tagger;
    const char *msg;
    size_t msg_n;
} ag_tag;
void ag_tag_parse(agit *g, const ag_obj *o, ag_tag *t);
/* follows tags (and a commit to its tree) until type; 0 when it ends elsewhere */
/* a tag, or a commit for its tree, to the object of the type: 0 when it leads to none. type 0: whatever is no tag, there or not */
int ag_peel(agit *g, const agit_oid *id, int type, agit_oid *out);
void ag_untag(agit *g, agit_oid *id, int *steps); /* one step of it. A damaged pack may have a tag of itself */
/* "Name <mail> 1700000000 +0100"; who: "Name <mail>" instead of what is configured. must == 0: something even when nothing is */
char *ag_ident(agit *g, int author, const char *who, int must);
const char *ag_subject(const char *msg, size_t n, size_t *len);      /* the first paragraph: its start and length */
void ag_put_subject(agit *g, ag_buf *b, const char *msg, size_t n);  /* in one line */
char *ag_clean_message(agit *g, const char *s, int comments);

/* ------------------------------------------------------------------ refs, revisions (agit_ref.c, agit_rev.c) */

int ag_ref_ok(const char *name, int one_level);
int ag_ref_place(const char *name); /* and it is below refs/, HEAD or like ORIG_HEAD: .git/config is no ref, not in capitals either */
/* 1 and what it names, 0 when there is none. *last (may be NULL): the ref at the end of the symbolic ones, name itself
 * when it is none; also when that one does not exist, as HEAD in a new repository */
int ag_ref(agit *g, const char *name, agit_oid *id, char **last);
int ag_ref_in(agit *g, const char *dir, const char *name, agit_oid *id, char **last); /* in the working tree with this .git directory */
char *ag_symref(agit *g, const char *name); /* what a symbolic ref points to; NULL when it is none */
void ag_ref_set(agit *g, const char *name, const agit_oid *id, const agit_oid *old, const char *msg);
int ag_ref_del(agit *g, const char *name, const agit_oid *old); /* 0 when it was not there; a symbolic one itself */
void ag_head_detach(agit *g, const agit_oid *id, const char *msg);
void ag_symref_set(agit *g, const char *name, const char *target, const char *msg);
void ag_reflog(agit *g, const char *name, const agit_oid *old, const agit_oid *id, const char *msg);
void ag_reflog_move(agit *g, const char *from, const char *to); /* from NULL: the one that a failure left half way */
/* the nth entry from the end; 0 when there are not so many */
int ag_reflog_at(agit *g, const char *name, size_t nth, agit_oid *old, agit_oid *id, char **msg);
typedef struct ag_ref_ent {
    char *name;
    agit_oid id, peeled;
    int has_peeled, score, skip; /* score: for sorting */
    char *sym;
} ag_ref_ent;
ag_ref_ent *ag_refs(agit *g, const char *prefix, size_t *n); /* by name */
/* raw 1: every file, whatever is in it, with sym set and without id; 2: nothing of packed-refs. dir: only what belongs to the working
 * tree with this .git directory, "": only what belongs to none, NULL: what this one sees */
ag_ref_ent *ag_refs_raw(agit *g, const char *dir, const char *prefix, int raw, size_t *n);
void ag_packed_add(agit *g, const ag_ref_ent *a, size_t n); /* many at once, straight into packed-refs */
void ag_pack_refs(agit *g);
void ag_refs_free(agit *g);

int ag_rev(agit *g, const char *spec, agit_oid *id); /* 0 when there is no such revision */
void ag_rev_must(agit *g, const char *spec, int type, agit_oid *id); /* type 0: any */
int ag_dwim(agit *g, const char *name, agit_oid *id, char **full); /* "main" to refs/heads/main */
char *ag_earlier(agit *g, uint64_t nth); /* the branch (or commit) that HEAD was before, "@{-1}"; NULL */
char *ag_upstream(agit *g, const char *branch, char **remote, char **merge); /* refs/remotes/origin/main; NULL */
const char *ag_short_ref(const char *full); /* without refs/heads/ and the like */
char *ag_refspec_map(agit *g, const char *spec, const char *name); /* "+refs/heads/ *:refs/remotes/o/ *" (no spaces): what name becomes; NULL */

typedef struct ag_cm { /* a commit in a walk */
    agit_oid id, tree;
    int64_t date;
    struct ag_cm **parents;
    uint32_t n_parents;
    uint32_t flags;
    int parsed; /* 1 yes, 2 the object is missing */
    uint32_t order;
} ag_cm;
struct ag_commits {
    ag_map map;
    ag_cm **a;
    size_t n, cap;
};
ag_cm *ag_cm_get(agit *g, const agit_oid *id);
int ag_cm_parse(agit *g, ag_cm *c); /* 0 when the object is missing */
void ag_cm_must(agit *g, ag_cm *c); /* a failure then */
void ag_cm_reset(agit *g);          /* all flags 0 */
typedef struct ag_queue { /* the newest first */
    ag_cm **a;
    size_t n, cap;
    uint32_t count;
} ag_queue;
void ag_q_push(agit *g, ag_queue *q, ag_cm *c);
ag_cm *ag_q_pop(ag_queue *q);
ag_cm *ag_merge_base(agit *g, ag_cm *a, ag_cm *b);
int ag_is_ancestor(agit *g, const agit_oid *old, const agit_oid *id);
void ag_ahead_behind(agit *g, const agit_oid *a, const agit_oid *b, size_t *ahead, size_t *behind);
struct ag_shallow {
    agit_oid *a;
    size_t n;
};
void ag_shallow_free(agit *g);
void ag_shallow_load(agit *g);
void ag_shallow_save(agit *g, agit_oid *a, size_t n);
int ag_is_shallow(agit *g, const agit_oid *id);

/* every object that wants reach and haves do not; ids that are not commits or are missing in haves are left out */
void ag_reach(agit *g, const agit_oid *want, size_t n_want, const agit_oid *have, size_t n_have, int depth, ag_wants *out,
              agit_oid **edge, size_t *n_edge);
void ag_want_add(agit *g, ag_wants *w, const agit_oid *id, uint32_t hint);
uint32_t ag_path_hint(const char *path, size_t n);

/* ------------------------------------------------------------------ patterns (agit_ignore.c) */

int ag_glob(const char *pat, const char *s, int path, int icase); /* path: * and ? stop at "/", ** does not */
ag_ignore *ag_ignore_new(agit *g);
/* 1: ignored. Those above it are looked at too */
int ag_ignored(agit *g, ag_ignore *ig, const char *path, int is_dir);
typedef struct ag_attrs {
    signed char text;   /* 1 text, 0 no conversion, 2 auto */
    signed char crlf;   /* line ends in the working tree: 1 crlf, 0 lf; attributes and configuration together */
    signed char diff;   /* 1, 0, -1 */
    signed char export_ignore;
    const char *filter; /* a driver that is configured here, or an encoding: content that this program cannot convert; NULL */
} ag_attrs;
struct ag_index;
/* index: where .gitattributes is read when the working tree has none (index_first 1: before it, when checking out; 2: only there) */
void ag_attr(agit *g, ag_ignore *ig, const char *path, const struct ag_index *index, int index_first, ag_attrs *out);

typedef struct ag_spec {
    char *p;
    size_t n; /* without a slash at the end */
    int glob, not_, dir;
    int used;
} ag_spec;
typedef struct ag_specs { /* paths of a command line, relative to the root of the working tree */
    ag_spec *a;
    size_t n;
    int any_not, all; /* all: no positive one, everything matches */
} ag_specs;
void ag_specs_parse(agit *g, ag_specs *s, const char *const *args, size_t n);
int ag_spec_match(agit *g, ag_specs *s, const char *path, int is_dir); /* 1 */
int ag_spec_below(agit *g, const ag_specs *s, const char *dir);        /* could something in dir match */
void ag_specs_check(agit *g, const ag_specs *s); /* one that matched nothing is an error */

/* ------------------------------------------------------------------ the index (agit_index.c) */

typedef struct ag_ent {
    char *path;
    agit_oid id;
    uint32_t mode;
    uint32_t ctime, ctime_ns, mtime, mtime_ns, dev, ino, uid, gid, size;
    uint16_t flags; /* AG_VALID, the stage in bits 12 and 13 */
    uint16_t ext;   /* AG_SKIP, AG_ITA */
} ag_ent;
#define AG_VALID 0x8000
#define AG_STAGE(e) (((e)->flags >> 12) & 3)
#define AG_SKIP 0x4000 /* skip-worktree */
#define AG_ITA 0x2000  /* intent to add */
typedef struct ag_index {
    ag_ent *a;
    size_t n, cap;
    int64_t mtime; /* of the file; 0: there was none */
    uint32_t mtime_ns;
    int changed;
    ag_file *lock;
    char *real;    /* a directory of the working tree that is known to be no link, nor any above it */
    ag_ent **fold; /* the entries without regard to case, for file systems that do so */
    size_t n_fold;
} ag_index;
ag_index *ag_index_read(agit *g, int lock); /* lock: held from now on, until ag_index_write */
void ag_index_parse(agit *g, ag_index *ix, const uint8_t *p, size_t n);
void ag_index_write(agit *g, ag_index *ix);
void ag_index_refresh(agit *g, ag_index *ix); /* after a look only: written when that is possible, without a failure */
size_t ag_index_pos(const ag_index *ix, const char *path, int stage, int *found);
ag_ent *ag_index_get(const ag_index *ix, const char *path); /* stage 0 */
ag_ent *ag_index_add(agit *g, ag_index *ix, const char *path); /* stage 0, in its place; other stages and what is in the way go */
size_t ag_index_remove(ag_index *ix, const char *path); /* all stages */
ag_ent *ag_index_put(agit *g, ag_index *ix, const char *path); /* at the end: the caller keeps the order */
ag_ent *ag_index_near(agit *g, ag_index *ix, const char *path); /* the same, or on such a file system one that differs in case */
int ag_index_below(agit *g, ag_index *ix, const char *dir);     /* is something in that directory in the index */
char *ag_index_path(agit *g);
int ag_index_unmerged(const ag_index *ix);
void ag_index_from_tree(agit *g, ag_index *ix, const agit_oid *tree); /* entries without a stat */
void ag_index_tree(agit *g, ag_index *ix, agit_oid *tree);            /* writes the tree objects */
void ag_index_stat(ag_ent *e, const ag_stat *st);
int ag_index_racy(const ag_index *ix, const ag_ent *e); /* changed so shortly before the index was written that its stat proves nothing */
int ag_index_same_stat(const ag_index *ix, const ag_ent *e, const ag_stat *st); /* 1 unchanged, 0 look at the contents */
#define AG_SAME(x, y) ((x)->mode == (y)->mode && ag_oid_eq(&(x)->id, &(y)->id))

/* ------------------------------------------------------------------ the working tree (agit_work.c) */

char *ag_wpath(agit *g, const char *path); /* in the file system */
int ag_wstat(agit *g, ag_index *ix, const char *path, ag_stat *st); /* like ag_lstat; what is behind a link is not there */
/* the object that a file or link is, line ends as configured. write: into the repository */
void ag_hash_file(agit *g, ag_ignore *ig, const ag_index *ix, const char *path, const ag_stat *st, uint32_t mode, int write, agit_oid *id);
char *ag_load_file(agit *g, ag_ignore *ig, const ag_index *ix, const char *path, const ag_stat *st, uint32_t mode, size_t *n); /* the same as data */
uint32_t ag_file_mode(agit *g, const ag_ent *e, const ag_stat *st);
/* against the index: 0 the same, 'M' 'T' 'D'; the stat of an entry that turns out the same is brought up to date */
int ag_changed(agit *g, ag_ignore *ig, ag_index *ix, ag_ent *e, ag_stat *st);
int ag_sub_head(agit *g, const char *path, agit_oid *id);

typedef struct ag_change { /* one path in a difference */
    int status; /* A M D T R U */
    char *path, *old_path;
    uint32_t old_mode, mode;
    agit_oid old_id, id;
    int in_work; /* the new side is the file */
    int score;   /* of a rename, percent */
    int binary;  /* ag_diff_count: and then old and new size instead of lines */
    size_t added, deleted;
} ag_change;
typedef struct ag_changes {
    ag_change *a;
    size_t n, cap;
    int ours; /* wanted: conflicts are also compared with our side */
} ag_changes;
void ag_diff_trees(agit *g, const agit_oid *a, const agit_oid *b, ag_specs *s, ag_changes *out); /* NULL: the empty tree */
int ag_trees_differ(agit *g, const agit_oid *a, const agit_oid *b, ag_specs *s);
void ag_diff_index(agit *g, const agit_oid *tree, ag_index *ix, ag_specs *s, ag_changes *out);
void ag_diff_work(agit *g, ag_index *ix, ag_ignore *ig, ag_specs *s, ag_changes *out);
void ag_diff_tree_work(agit *g, const agit_oid *tree, ag_index *ix, ag_ignore *ig, ag_specs *s, ag_changes *out);
void ag_renames(agit *g, ag_changes *c, ag_ignore *ig, const ag_index *ix);
typedef struct ag_paths {
    char **a;
    size_t n, cap;
} ag_paths;
/* files that are not in the index: those not ignored, and the others when ignored is not NULL. all: files in new directories one by one */
void ag_untracked(agit *g, ag_index *ix, ag_ignore *ig, ag_specs *s, int all, ag_paths *out, ag_paths *ignored);

/* the working tree and the index from tree `from` (NULL: none) to tree `to`; force: local changes are overwritten */
void ag_checkout(agit *g, ag_index *ix, const agit_oid *from, const agit_oid *to, int force);
void ag_write_file(agit *g, ag_index *ix, ag_ignore *ig, ag_ent *e); /* an entry of the index into the working tree, over what is there */
void ag_remove_file(agit *g, ag_index *ix, const char *path); /* and the directories that are empty then */
char *ag_to_work(agit *g, ag_ignore *ig, const ag_index *ix, const char *path, const char *p, size_t *n, int index_first); /* line ends; NULL: as it is */

/* ------------------------------------------------------------------ differences of text (agit_diff.c) */

typedef struct ag_dopt {
    int context;
    int patch, stat, numstat, shortstat, summary, name_only, name_status, raw, raw_z;
    int color, renames;
} ag_dopt;
typedef void (*ag_line_fn)(agit *g, void *ctx, char kind, const char *p, size_t n); /* kind: '@' ' ' '-' '+' '\\' */
void ag_diff_text(agit *g, const char *a, size_t an, const char *b, size_t bn, int context, ag_line_fn fn, void *ctx, size_t *added,
                  size_t *deleted);
int ag_is_binary(const char *p, size_t n);
void ag_diff_print(agit *g, ag_changes *c, const ag_dopt *o, ag_ignore *ig, const ag_index *ix);
void ag_diff_count(agit *g, ag_changes *c, ag_ignore *ig, const ag_index *ix); /* lines of every file */
void ag_diff_json(agit *g, const ag_changes *c); /* [{"status":...},...] */
int ag_diff_option(agit *g, ag_dopt *o, const char *arg); /* 1 when it is one */
void ag_diff_default(agit *g, ag_dopt *o);
int ag_color(agit *g, const char *key, int want);

/* ------------------------------------------------------------------ remotes (agit_pkt.c, agit_http.c, agit_sync.c) */

#define AG_PKT_FLUSH 0
#define AG_PKT_DELIM 1
#define AG_PKT_END 2
#define AG_PKT_DATA 4
/* one packet at p: its kind and in *line, *len what is in it; *used bytes. -1: not whole yet; fails when it is none */
int ag_pkt(agit *g, const char *p, size_t n, const char **line, size_t *len, size_t *used);
void ag_pkt_put(agit *g, ag_buf *b, const char *fmt, ...);

typedef struct ag_rref {
    char *name, *sym;
    agit_oid id, peeled;
    int has_peeled;
} ag_rref;
typedef struct ag_update { /* what a fetch has done to our refs */
    char *ref, *src;
    agit_oid old, id;
    const char *what;
} ag_update;
typedef struct ag_remote {
    char *name; /* NULL: a URL was given */
    char *url;
    const char *as; /* what the configuration calls it: the name, or the URL as it was given, without user and password */
    agit *local; /* the repository, when it is one on this machine */
    struct ag_http *http;
    ag_rref *refs;
    size_t n_refs, cap_refs;
    int push;
    int all; /* refs/pull and what else there is too, not only HEAD, branches and tags */
    ag_update *updates;
    size_t n_updates, cap_updates;
} ag_remote;
ag_remote *ag_remote_open(agit *g, const char *name_or_url, int push);
void ag_remote_refs(agit *g, ag_remote *r);
void ag_ref_found(agit *g, ag_remote *r, const char *name, size_t n, const agit_oid *id, const char *sym, size_t sym_n);
const ag_rref *ag_rref_get(const ag_remote *r, const char *name);
char *ag_safe(agit *g, const char *p, size_t n);
char *ag_url_clean(agit *g, const char *url); /* without user and password */

typedef struct ag_pushed {
    char *ref;
    agit_oid old, id;
    int force, lease;
    char *error; /* NULL: done */
    int skip;
    char *src;
} ag_pushed;
#ifndef AGIT_NO_NET
struct ag_http *ag_http_open(agit *g, const char *url);
void ag_http_refs(agit *g, ag_remote *r);
void ag_http_fetch(agit *g, ag_remote *r, const agit_oid *want, size_t n, int depth, int tags);
void ag_http_push(agit *g, ag_remote *r, ag_pushed *p, size_t n, ag_wants *w);
#endif
/* the server's answers, without a connection (also for the tests) */
typedef struct ag_fetch_in {
    int v2, want_shallow; /* what was asked for */
    int state;            /* 0 lines, 1 the pack in packets, 2 the rest is the pack, 3 the end */
    int ready, acks;      /* the server has enough; it knew so many of our commits */
    ag_ipack ip;
    int began;
    agit_oid *common, *shallow, *unshallow;
    size_t n_common, cap_common, n_shallow, cap_shallow, n_unshallow, cap_unshallow;
    ag_buf in;    /* a packet that is not whole yet */
    ag_buf line;  /* progress of the other side */
    char section[16];
} ag_fetch_in;
void ag_fetch_data(agit *g, ag_fetch_in *in, const char *p, size_t n);
/* the list of refs before a fetch (service "git-upload-pack") or a push: the version, 2 without any refs. *caps: words
 * with a space on both sides */
int ag_advert(agit *g, ag_remote *r, const char *p, size_t n, const char *service, char **caps);
/* takes the pack of a finished answer in, and what it says about shallow commits */
void ag_fetch_done(agit *g, ag_fetch_in *in);
void ag_ls_refs(agit *g, ag_remote *r, const char *p, size_t n); /* the answer to version 2's ls-refs */
const char *ag_cap(const char *caps, const char *name);          /* what follows the name: "=value" or a space; NULL */
void ag_progress(agit *g, ag_buf *line, const char *p, size_t n);
/* the answer to a push: every ref's error, and that nothing is missing */
void ag_push_report(agit *g, const char *p, size_t n, int sideband, ag_pushed *q, size_t nq);

void ag_api(agit *g); /* the last failure is forgotten */

/* ------------------------------------------------------------------ commands (agit_cmd.c and others) */

typedef struct ag_args { /* the words of a command line */
    const char *const *v;
    int n, at;
    const char *val;   /* the value of --name=value */
    const char **rest; /* what is no option */
    size_t n_rest;
    int dashdash;      /* so many of rest came before "--"; -1: there was none */
    const char *opt;
    char small[3];     /* -abc one by one */
    const char *more;
} ag_args;
#define AG_EACH(s, words) for ((s) = (words); *(s); (s) += strlen(s) + 1) /* words: "one\0two\0". Unlike pointers they need no relocation */
/* spec has a letter to return for each word: "a=a,all b=bare"; "*" at the end is returned for all others, otherwise 0 */
int ag_pick(const char *spec, const char *word);
int ag_pick_opt(const char *spec, const char *opt); /* the same for -x and --name, which spec has without dashes */
/* the next option, in opt as "-x" or "--name": what ag_pick_opt makes of it, 0 at the end. "!" is for --quiet and "." for what changes
 * nothing: both are not returned; an option that spec does not know fails */
int ag_next(agit *g, ag_args *a, const char *spec);
const char *ag_val(agit *g, ag_args *a); /* its value: after "=", in the same word or the next */
int64_t ag_val_int(agit *g, ag_args *a);
AG_NORETURN void ag_bad_opt(agit *g, const char *opt);
int ag_diff_opt(agit *g, ag_args *a, ag_dopt *o, const char *opt); /* 1 when it is an option about differences */
void ag_message(agit *g, ag_buf *b, const char *text, int file);  /* -m, -F: one more paragraph */
char *ag_rel(agit *g, const char *path);      /* seen from the current directory */
char *ag_detached(agit *g, int *at);          /* what HEAD was detached at (*at 0: and has moved since); "" */
char *ag_head_name(agit *g);                  /* the current branch, NULL when HEAD is detached */
char *ag_branch_ref(agit *g, const char *name); /* refs/heads/name; fails when that is no name for a branch */
ag_name *ag_trees(agit *g, size_t *n); /* the .git directory of every working tree, the main one first, and links, which are not followed */
int ag_checked_out(agit *g, const char *ref); /* 1 here, 2 in another working tree of this repository */
void ag_new_branch(agit *g, const char *name, const char *start, int force, int track);
void ag_track(agit *g, const char *branch, const char *ref); /* ref is its upstream from now on, when it can be one */
void ag_need_work(agit *g);
void ag_find_repo(agit *g, const char *start);
void ag_repo_open(agit *g, const char *dir, const char *work);
int ag_repo_try(agit *g, const char *path); /* a repository on disk by its path, bare or not: 0 when it is none */
void ag_repo_close(agit *g);
agit *ag_repo_other(agit *g); /* room for a second repository, closed at the end of the command, however that comes */
char *ag_init_repo(agit *g, const char *path, const char *branch, int bare, int *again);
void ag_print_summary(agit *g, const agit_oid *old_tree, const agit_oid *new_tree, int stat);
void ag_fetch_run(agit *g, ag_remote *r, const char *const *specs, size_t n_specs, int tags, int prune, int depth, const char *msg);

void ag_cmd_init(agit *g, ag_args *a);
void ag_cmd_clone(agit *g, ag_args *a);
void ag_cmd_status(agit *g, ag_args *a);
void ag_cmd_add(agit *g, ag_args *a);
void ag_cmd_rm(agit *g, ag_args *a);
void ag_cmd_mv(agit *g, ag_args *a);
void ag_cmd_commit(agit *g, ag_args *a);
void ag_cmd_log(agit *g, ag_args *a);
void ag_cmd_show(agit *g, ag_args *a);
void ag_cmd_diff(agit *g, ag_args *a);
void ag_cmd_branch(agit *g, ag_args *a);
void ag_cmd_checkout(agit *g, ag_args *a);
void ag_cmd_switch(agit *g, ag_args *a);
void ag_cmd_restore(agit *g, ag_args *a);
void ag_cmd_reset(agit *g, ag_args *a);
void ag_cmd_tag(agit *g, ag_args *a);
void ag_cmd_remote(agit *g, ag_args *a);
void ag_cmd_ls_remote(agit *g, ag_args *a);
void ag_cmd_fetch(agit *g, ag_args *a);
void ag_cmd_pull(agit *g, ag_args *a);
void ag_cmd_push(agit *g, ag_args *a);
void ag_cmd_archive(agit *g, ag_args *a);
void ag_cmd_rev_parse(agit *g, ag_args *a);
void ag_cmd_ls_files(agit *g, ag_args *a);
void ag_cmd_cat_file(agit *g, ag_args *a);
void ag_cmd_hash_object(agit *g, ag_args *a);
void ag_cmd_config(agit *g, ag_args *a);
void ag_cmd_fsck(agit *g, ag_args *a);
void ag_cmd_gc(agit *g, ag_args *a);

#endif
