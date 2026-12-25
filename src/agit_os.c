/*
 * agit_os.c - every system call of the library: files, directories, links, the environment, clocks,
 * a program started by the shell, the terminal. Paths are UTF-8 with "/" everywhere; on Windows they
 * become \\?\ paths, so long names work and device names are only names.
 */
#if !defined(_WIN32)
#define _FILE_OFFSET_BITS 64
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE 1
#endif
#endif

#include "agit_internal.h"

#include <stdlib.h>

#if AG_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h> /* rename */
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
extern char **environ;
#endif

#define PATH_MAX_W 4096
#define NOFILE ((int64_t)-1)

/* ------------------------------------------------------------------ memory, and failures for the tests */

#ifdef AGIT_TEST
static int64_t left[2] = {-1, -1}, count[2], live;
void ag_test_fail_at(int64_t alloc, int64_t io) { left[0] = alloc, left[1] = io, count[0] = count[1] = 0; }
int64_t ag_test_count(int io) { return count[io]; }
int64_t ag_test_live(void) { return live; }
static int refuse(int io) {
    count[io]++;
    return left[io] >= 0 && left[io]-- == 0;
}
#define IO_FAILS() refuse(1)
void *ag_sys_malloc(size_t n) {
    void *p = refuse(0) ? 0 : malloc(n);
    live += p != 0;
    return p;
}
void *ag_sys_calloc(size_t n, size_t m) {
    void *p = refuse(0) ? 0 : calloc(n, m);
    live += p != 0;
    return p;
}
void *ag_sys_realloc(void *p, size_t n) {
    void *q = refuse(0) ? 0 : realloc(p, n);
    live += !p && q;
    return q;
}
void ag_sys_free(void *p) {
    live -= p != 0;
    free(p);
}
#else
#define IO_FAILS() 0
void *ag_sys_malloc(size_t n) { return malloc(n); }
void *ag_sys_calloc(size_t n, size_t m) { return calloc(n, m); }
void *ag_sys_realloc(void *p, size_t n) { return realloc(p, n); }
void ag_sys_free(void *p) { free(p); }
#endif

AG_NORETURN static void io_fail(agit *g, const char *what, const char *path) {
#if AG_WIN
    const DWORD e = GetLastError();
    const char *why = e == ERROR_ACCESS_DENIED                              ? "access denied"
                      : e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION ? "in use by another program"
                      : e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL ? "the disk is full"
                      : e == ERROR_DIRECTORY || e == ERROR_PATH_NOT_FOUND   ? "no such directory"
                      : e == ERROR_FILE_NOT_FOUND                           ? "no such file"
                                                                            : 0;
    if (why) ag_fail(g, AGIT_ERR_IO, "cannot %s '%s': %s", what, path, why);
    ag_fail(g, AGIT_ERR_IO, "cannot %s '%s': Windows error %u", what, path, (unsigned)e);
#else
    const int e = errno;
    ag_fail(g, AGIT_ERR_IO, "cannot %s '%s': %s", what, path, strerror(e));
#endif
}

/* ------------------------------------------------------------------ Windows: names */

#if AG_WIN
static AG_NOINLINE const wchar_t *wide_path(agit *g, const char *path, wchar_t *w) {
    int n, at = 0, i;
    if (path[0] && path[1] == ':' && (path[2] == '/' || path[2] == '\\')) {
        memcpy(w, L"\\\\?\\", 8), at = 4;
    } else if (path[0] == '/' && path[1] == '/' && path[2] != '?' && path[2] != '.') {
        memcpy(w, L"\\\\?\\UNC", 14), at = 7, path++;
    }
    n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, w + at, PATH_MAX_W - at);
    if (!n) ag_fail(g, AGIT_ERR_UNSUPPORTED, "'%s' is too long or not UTF-8", path);
    for (i = at; w[i]; i++)
        if (w[i] == '/') w[i] = '\\';
    return w;
}
#define WIDE(name, path) \
    wchar_t name[PATH_MAX_W]; \
    wide_path(g, path, name)

static char *from_wide(agit *g, const wchar_t *w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, 0, 0, 0, 0);
    char *s = (char *)ag_alloc(g, (size_t)n + 1), *p;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, 0, 0);
    s[n] = 0;
    for (p = s; *p; p++)
        if (*p == '\\') *p = '/';
    return s;
}

static int missing(void) {
    const DWORD e = GetLastError();
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME || e == ERROR_DIRECTORY || e == ERROR_BAD_NETPATH ||
           e == ERROR_BAD_NET_NAME || e == ERROR_NOT_READY || e == ERROR_BAD_PATHNAME;
}

static int64_t unix_time(FILETIME f, uint32_t *ns) {
    const uint64_t t = (uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime;
    const int64_t s = (int64_t)(t / 10000000u) - 11644473600;
    *ns = (uint32_t)(t % 10000000u) * 100u;
    return s;
}

static int kind_of(DWORD attr, DWORD tag) {
    if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) && (tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT)) return AG_LINK;
    return attr & FILE_ATTRIBUTE_DIRECTORY ? AG_DIR : AG_FILE;
}
#else
static int missing(void) { return errno == ENOENT || errno == ENOTDIR; }
#endif

/* ------------------------------------------------------------------ what is there */

int ag_lstat(agit *g, const char *path, ag_stat *st) {
#if AG_WIN
    WIN32_FILE_ATTRIBUTE_DATA d;
    DWORD tag = 0;
    WIDE(w, path);
    memset(st, 0, sizeof *st);
    if (!GetFileAttributesExW(w, GetFileExInfoStandard, &d)) {
        if (missing()) return AG_NONE;
        io_fail(g, "look at", path);
    }
    if (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        WIN32_FIND_DATAW f;
        HANDLE h = FindFirstFileW(w, &f);
        if (h != INVALID_HANDLE_VALUE) tag = f.dwReserved0, FindClose(h);
    }
    st->kind = kind_of(d.dwFileAttributes, tag);
    st->size = (uint64_t)d.nFileSizeHigh << 32 | d.nFileSizeLow;
    st->mtime = unix_time(d.ftLastWriteTime, &st->mtime_ns);
    st->ctime = unix_time(d.ftCreationTime, &st->ctime_ns);
#else
    struct stat s;
    memset(st, 0, sizeof *st);
    if (lstat(path, &s)) {
        if (missing()) return AG_NONE;
        io_fail(g, "look at", path);
    }
    st->kind = S_ISREG(s.st_mode) ? AG_FILE : S_ISDIR(s.st_mode) ? AG_DIR : S_ISLNK(s.st_mode) ? AG_LINK : AG_OTHER;
    st->exec = (s.st_mode & 0100) != 0;
    st->size = (uint64_t)s.st_size;
    st->mtime = (int64_t)s.st_mtime, st->ctime = (int64_t)s.st_ctime;
#if defined(__APPLE__)
    st->mtime_ns = (uint32_t)s.st_mtimespec.tv_nsec, st->ctime_ns = (uint32_t)s.st_ctimespec.tv_nsec;
#else
    st->mtime_ns = (uint32_t)s.st_mtim.tv_nsec, st->ctime_ns = (uint32_t)s.st_ctim.tv_nsec;
#endif
    st->dev = (uint32_t)s.st_dev, st->ino = (uint32_t)s.st_ino, st->uid = (uint32_t)s.st_uid, st->gid = (uint32_t)s.st_gid;
#endif
    return st->kind;
}

int ag_stat_follow(agit *g, const char *path, ag_stat *st) {
    if (ag_lstat(g, path, st) != AG_LINK) return st->kind;
#if AG_WIN
    {
        BY_HANDLE_FILE_INFORMATION i;
        WIDE(w, path);
        HANDLE h = CreateFileW(w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, 0);
        st->kind = AG_NONE;
        if (h == INVALID_HANDLE_VALUE) return AG_NONE;
        if (GetFileInformationByHandle(h, &i)) {
            st->kind = i.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? AG_DIR : AG_FILE;
            st->size = (uint64_t)i.nFileSizeHigh << 32 | i.nFileSizeLow;
            st->mtime = unix_time(i.ftLastWriteTime, &st->mtime_ns);
        }
        CloseHandle(h);
    }
#else
    {
        struct stat s;
        st->kind = AG_NONE;
        if (stat(path, &s)) return AG_NONE;
        st->kind = S_ISREG(s.st_mode) ? AG_FILE : S_ISDIR(s.st_mode) ? AG_DIR : AG_OTHER;
        st->size = (uint64_t)s.st_size, st->mtime = (int64_t)s.st_mtime;
    }
#endif
    return st->kind;
}

int ag_isdir(agit *g, const char *path) {
    ag_stat st;
    return ag_stat_follow(g, path, &st) == AG_DIR;
}

size_t ag_linked(agit *g, char *path, size_t n) {
    const size_t k = g->common ? strlen(g->common) : n;
    ag_stat st;
    char c = '/';
    int kind = AG_DIR;
    if (k < n && !strncmp(path, g->common, k) && path[k] == '/') n = k; /* .git/worktrees/x is in .git, too */
    while (kind == AG_DIR && c) {
        n += 1 + strcspn(path + n + 1, "/"), c = path[n], path[n] = 0;
        kind = ag_lstat(g, path, &st), path[n] = c;
    }
    return kind == AG_LINK ? n : 0;
}

char *ag_own(agit *g, const char *dir, const char *name) {
    char *path = ag_in(g, dir, name);
    const size_t n = ag_linked(g, path, strlen(dir));
    if (n) path[n] = 0, ag_fail(g, AGIT_ERR_SECURITY, "'%s' is a symbolic link, and not followed", path);
    return path;
}

/* ------------------------------------------------------------------ files */

static void shut(int64_t h) {
#if AG_WIN
    if (h != NOFILE) CloseHandle((HANDLE)(intptr_t)h);
#else
    if (h != NOFILE) close((int)h);
#endif
}

static void unlist(ag_file *f) {
    ag_file **p = &f->rt->files;
    while (*p && *p != f) p = &(*p)->next;
    if (*p) *p = f->next;
}

static void remove_quietly(const char *path) { /* a file or an empty directory */
#if AG_WIN
    agit t = {0}; /* the name has been good before: no failure */
    agit *g = &t;
    WIDE(w, path);
    if (!DeleteFileW(w)) RemoveDirectoryW(w);
#else
    if (unlink(path)) rmdir(path);
#endif
}

static void file_drop(ag_rt *rt, void *p) {
    ag_file *f = (ag_file *)p;
    (void)rt;
    shut(f->h);
    unlist(f);
    if (f->remove) remove_quietly(f->path);
}

void ag_os_abandon(ag_rt *rt) { /* perhaps in a signal handler: no memory is touched */
    const ag_file *f;
    for (f = rt->files; f; f = f->next)
        if (f->remove) {
#if AG_WIN
            shut(f->h);
#endif
            remove_quietly(f->path);
        }
#ifndef AGIT_NO_NET
    if (rt->junk) { /* what ag_init_repo() makes; while a server is awaited there is nothing else */
        static const char made[] = "HEAD\0config\0description\0info/exclude\0info\0hooks\0objects/info\0objects/pack\0objects\0refs/heads\0refs/tags\0refs\0";
        static char path[4096];
        const size_t n = strlen(rt->junk);
        const char *s;
        AG_EACH(s, made) {
            if (n + 20 > sizeof path) break;
            memcpy(path, rt->junk, n), path[n] = '/', memcpy(path + n + 1, s, strlen(s) + 1);
            remove_quietly(path);
        }
        if (rt->junk_root) remove_quietly(rt->junk), remove_quietly(rt->junk_root);
        else if (n > 5 && !memcmp(rt->junk + n - 5, "/.git", 5)) remove_quietly(rt->junk);
    }
#endif
}

ag_file *ag_open(agit *g, const char *path, int how, int exec) {
    char *name = ag_strdup(g, path);
    ag_file *f = (ag_file *)ag_zalloc_drop(g, sizeof *f, file_drop);
    f->h = NOFILE, f->path = name, f->rt = g->rt;
    {
#if AG_WIN
        static const DWORD disp[] = {OPEN_EXISTING, CREATE_NEW, CREATE_ALWAYS, OPEN_ALWAYS};
        DWORD access = how == AG_READ ? GENERIC_READ : how == AG_APPEND ? FILE_APPEND_DATA | SYNCHRONIZE : GENERIC_READ | GENERIC_WRITE;
        HANDLE h;
        int tries = 0;
        WIDE(w, path);
        (void)exec;
        if (how != AG_READ && IO_FAILS()) {
            SetLastError(ERROR_DISK_FULL);
            io_fail(g, "make", path);
        }
        while ((h = CreateFileW(w, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, disp[how], FILE_ATTRIBUTE_NORMAL, 0)) ==
               INVALID_HANDLE_VALUE) {
            const DWORD e = GetLastError();
            if ((e == ERROR_SHARING_VIOLATION || (e == ERROR_ACCESS_DENIED && how == AG_CREATE)) && ++tries < 10) { /* a scanner, or a deletion under way */
                Sleep(10);
                continue;
            }
            SetLastError(e);
            if (how == AG_READ && (missing() || e == ERROR_ACCESS_DENIED)) {
                const DWORD a = GetFileAttributesW(w);
                if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY)) break;
                SetLastError(e);
            }
            if (how == AG_CREATE && (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS)) break;
            io_fail(g, how == AG_READ ? "open" : "make", path);
        }
        f->h = h == INVALID_HANDLE_VALUE ? NOFILE : (int64_t)(intptr_t)h;
#else
        static const int flags[] = {O_RDONLY, O_RDWR | O_CREAT | O_EXCL, O_RDWR | O_CREAT | O_TRUNC, O_WRONLY | O_CREAT | O_APPEND};
        int fd;
        if (how != AG_READ && IO_FAILS()) {
            errno = ENOSPC;
            io_fail(g, "make", path);
        }
        do fd = open(path, flags[how] | O_CLOEXEC, exec == 2 ? 0444 : exec ? 0777 : 0666);
        while (fd < 0 && errno == EINTR);
        if (fd < 0 && !((how == AG_READ && missing()) || (how == AG_CREATE && errno == EEXIST))) io_fail(g, how == AG_READ ? "open" : "make", path);
        if (fd >= 0 && how == AG_READ) {
            struct stat s;
            if (!fstat(fd, &s) && S_ISDIR(s.st_mode)) close(fd), fd = -1;
        }
        f->h = fd;
#endif
    }
    if (f->h == NOFILE) {
        ((ag_blk *)f - 1)->drop = 0;
        ag_free(f), ag_free(name);
        return 0;
    }
    if (how == AG_CREATE) f->remove = 1;
    if (how != AG_READ) f->next = g->rt->files, g->rt->files = f;
    return f;
}

void ag_close(ag_file *f) {
    if (!f) return;
    ((ag_blk *)f - 1)->drop = 0;
    f->remove = 0;
    file_drop(f->rt, f);
    ag_free(f->path), ag_free(f->final);
    ag_free(f);
}

static size_t read_some(agit *g, ag_file *f, int at, uint64_t off, void *buf, size_t n) {
    if (n > 1u << 30) n = 1u << 30;
    {
#if AG_WIN
        OVERLAPPED o;
        DWORD k = 0;
        memset(&o, 0, sizeof o);
        o.Offset = (DWORD)off, o.OffsetHigh = (DWORD)(off >> 32);
        if (!ReadFile((HANDLE)(intptr_t)f->h, buf, (DWORD)n, &k, at ? &o : 0) && GetLastError() != ERROR_HANDLE_EOF) io_fail(g, "read", f->path);
#else
        ssize_t k;
        do k = at ? pread((int)f->h, buf, n, (off_t)off) : read((int)f->h, buf, n);
        while (k < 0 && errno == EINTR);
        if (k < 0) io_fail(g, "read", f->path);
#endif
        return (size_t)k;
    }
}

size_t ag_read(agit *g, ag_file *f, void *buf, size_t n) { return read_some(g, f, 0, 0, buf, n); }

size_t ag_read_at(agit *g, ag_file *f, uint64_t off, void *buf, size_t n) {
    size_t got = 0, k;
    while (got < n && (k = read_some(g, f, 1, off + got, (char *)buf + got, n - got)) != 0) got += k;
    return got;
}

static void write_all(agit *g, ag_file *f, int at, uint64_t off, const void *data, size_t n) {
    const char *p = (const char *)data;
    while (n) {
        const size_t want = AG_MIN(n, (size_t)1 << 30);
#if AG_WIN
        OVERLAPPED o;
        DWORD k = 0;
        BOOL ok;
        memset(&o, 0, sizeof o);
        o.Offset = (DWORD)off, o.OffsetHigh = (DWORD)(off >> 32);
        if (IO_FAILS()) SetLastError(ERROR_DISK_FULL), ok = FALSE;
        else ok = WriteFile((HANDLE)(intptr_t)f->h, p, (DWORD)want, &k, at ? &o : 0);
        if (!ok || !k) io_fail(g, "write", f->path);
#else
        ssize_t k;
        if (IO_FAILS()) errno = ENOSPC, k = -1;
        else k = at ? pwrite((int)f->h, p, want, (off_t)off) : write((int)f->h, p, want);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) io_fail(g, "write", f->path);
#endif
        p += k, n -= (size_t)k, off += (uint64_t)k;
    }
}
void ag_write(agit *g, ag_file *f, const void *p, size_t n) { write_all(g, f, 0, 0, p, n); }
void ag_write_at(agit *g, ag_file *f, uint64_t off, const void *p, size_t n) { write_all(g, f, 1, off, p, n); }

uint64_t ag_size(agit *g, ag_file *f) {
#if AG_WIN
    LARGE_INTEGER n;
    if (!GetFileSizeEx((HANDLE)(intptr_t)f->h, &n)) io_fail(g, "look at", f->path);
    return (uint64_t)n.QuadPart;
#else
    struct stat s;
    if (fstat((int)f->h, &s)) io_fail(g, "look at", f->path);
    return (uint64_t)s.st_size;
#endif
}

void ag_sync(agit *g, ag_file *f) {
#ifdef AGIT_TEST /* the tests make it fail, but do not wait for the disk thousands of times */
    if (IO_FAILS()) io_fail(g, "write", f->path);
#elif AG_WIN
    if (!FlushFileBuffers((HANDLE)(intptr_t)f->h)) io_fail(g, "write", f->path);
#else
    if (fsync((int)f->h) && errno != EINVAL && errno != ENOTSUP) io_fail(g, "write", f->path);
#endif
}

ag_file *ag_lock(agit *g, const char *path) {
    char *final = ag_strdup(g, path), *name = ag_str(g, "%s.lock", path);
    ag_file *f = 0;
    int i;
    for (i = 0; i < 10 && !(f = ag_open(g, name, AG_CREATE, 0)); i++) ag_sleep(20);
    if (!f) ag_fail(g, AGIT_ERR_CONFLICT, "'%s' exists: another process is at work here, or one has crashed; then remove the file", name);
    ag_free(name);
    f->final = final;
    return f;
}

ag_file *ag_temp(agit *g, const char *dir, const char *base) {
    ag_file *f = 0;
    int i;
    for (i = 0; i < 100 && !f; i++) {
        uint32_t ns = 0;
        const int64_t t = ag_now(&ns);
        char *name = ag_str(g, "%s/%s%x%x%x", dir, base, ag_pid(), (unsigned)(ns ^ (uint32_t)t), g->rt->serial++);
        f = ag_open(g, name, AG_CREATE, 2);
        ag_free(name);
    }
    if (!f) ag_fail(g, AGIT_ERR_IO, "cannot make a temporary file in '%s'", dir);
    return f;
}

static int move(agit *g, const char *from, const char *to) {
#if AG_WIN
    int i;
    wchar_t *a = (wchar_t *)ag_alloc(g, sizeof(wchar_t) * PATH_MAX_W), *b = (wchar_t *)ag_alloc(g, sizeof(wchar_t) * PATH_MAX_W);
    BOOL ok = FALSE;
    wide_path(g, from, a), wide_path(g, to, b);
    if (IO_FAILS()) SetLastError(ERROR_DISK_FULL);
    else
        for (i = 0; !(ok = MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING)) && i < 50; i++) { /* a scanner or a reader may hold it for a moment */
            const DWORD e = GetLastError(), attr = GetFileAttributesW(b);
            if (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION && e != ERROR_USER_MAPPED_FILE) break;
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) break;
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY)) SetFileAttributesW(b, attr & ~(DWORD)FILE_ATTRIBUTE_READONLY);
            Sleep(20);
            SetLastError(e);
        }
    ag_free(b), ag_free(a);
    return ok;
#else
    (void)g;
    if (IO_FAILS()) {
        errno = ENOSPC;
        return 0;
    }
    return !rename(from, to);
#endif
}

void ag_finish(agit *g, ag_file *f, const char *to) {
    const char *name = to ? to : f->final;
    shut(f->h);
    f->h = NOFILE;
    if (!move(g, f->path, name)) io_fail(g, "write", name);
    ag_close(f);
}

void ag_rename(agit *g, const char *from, const char *to) {
    if (!move(g, from, to)) io_fail(g, "rename", from);
}

char *ag_slurp(agit *g, const char *path, size_t max, size_t *n) {
    ag_file *f = ag_open(g, path, AG_READ, 0);
    ag_buf b = {0};
    uint64_t size;
    size_t k;
    if (!f) return 0;
    size = ag_size(g, f);
    if (size > max) ag_fail(g, AGIT_ERR_LIMIT, "'%s' has %L bytes, more than the limit of %L", path, size, (uint64_t)max);
    ag_room(g, &b, (size_t)size + 1);
    while ((k = ag_read(g, f, b.p + b.n, b.cap - b.n - 1)) != 0) {
        b.n += k;
        if (b.n > max) ag_fail(g, AGIT_ERR_LIMIT, "'%s' is larger than the limit of %L bytes", path, (uint64_t)max);
        if (b.cap - b.n < 2) ag_room(g, &b, 65536);
    }
    ag_close(f);
    if (n) *n = b.n;
    return ag_cstr(g, &b);
}

char *ag_slurp_own(agit *g, const char *dir, const char *name, size_t max, size_t *n) {
    char *path = ag_own(g, dir, name), *text;
    ag_stat st;
    text = ag_lstat(g, path, &st) == AG_FILE ? ag_slurp(g, path, max, n) : 0;
    ag_free(path);
    return text;
}

void ag_spit(agit *g, const char *path, const void *p, size_t n) {
    ag_file *f = ag_lock(g, path);
    ag_write(g, f, p, n);
    ag_finish(g, f, 0);
}

/* ------------------------------------------------------------------ directories, links */

int ag_mkdir(agit *g, const char *path) {
#if AG_WIN
    WIDE(w, path);
    if (IO_FAILS()) SetLastError(ERROR_DISK_FULL);
    else if (CreateDirectoryW(w, 0)) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS && ag_isdir(g, path)) return 0;
#else
    if (IO_FAILS()) errno = ENOSPC;
    else if (!mkdir(path, 0777)) return 1;
    if (errno == EEXIST && ag_isdir(g, path)) return 0;
#endif
    io_fail(g, "make the directory", path);
}

void ag_mkparents(agit *g, const char *path) {
    char *p = ag_strdup(g, path), *s = strrchr(p, '/');
    if (s && s > p) {
        *s = 0;
        if (s[-1] != ':' && !ag_isdir(g, p)) ag_mkdirs(g, p);
    }
    ag_free(p);
}

void ag_mkdirs(agit *g, const char *path) {
    ag_mkparents(g, path);
    ag_mkdir(g, path);
}

int ag_unlink(agit *g, const char *path) {
#if AG_WIN
    int i;
    WIDE(w, path);
    for (i = 0; i < 20; i++) {
        DWORD e, a;
        if (DeleteFileW(w)) return 1;
        e = GetLastError();
        if (missing()) return 0;
        a = GetFileAttributesW(w);
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY)) SetFileAttributesW(w, a & ~(DWORD)FILE_ATTRIBUTE_READONLY);
        else if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) {
            if ((a & FILE_ATTRIBUTE_REPARSE_POINT) && RemoveDirectoryW(w)) return 1;
            break;
        } else Sleep(10);
        SetLastError(e);
    }
#else
    if (!unlink(path)) return 1;
    if (missing()) return 0;
#endif
    io_fail(g, "remove", path);
}

void ag_drop(agit *g, ag_file *f) {
    char *name = ag_strdup(g, f->path);
    ag_close(f);
    ag_unlink(g, name);
    ag_free(name);
}

int ag_rmdir(agit *g, const char *path) {
#if AG_WIN
    WIDE(w, path);
    return RemoveDirectoryW(w) != 0;
#else
    (void)g;
    return !rmdir(path);
#endif
}

void ag_rmtree(agit *g, const char *path) {
    size_t n = 0, i;
    ag_stat st;
    ag_name *a;
    if (ag_lstat(g, path, &st) != AG_DIR) { /* a link goes, but nothing of what is behind it */
        ag_unlink(g, path);
        return;
    }
    a = ag_list(g, path, &n);
    for (i = 0; i < n; i++) {
        char *p = ag_in(g, path, a[i].name);
        if (a[i].kind == AG_DIR) ag_rmtree(g, p);
        else ag_unlink(g, p);
        ag_free(p), ag_free(a[i].name);
    }
    ag_free(a);
    ag_rmdir(g, path);
}

static int by_name(const void *a, const void *b) { return strcmp(((const ag_name *)a)->name, ((const ag_name *)b)->name); }

#if !AG_WIN
static void dir_drop(ag_rt *rt, void *p) {
    (void)rt;
    if (*(DIR **)p) closedir(*(DIR **)p);
}
#else
static void find_drop(ag_rt *rt, void *p) {
    (void)rt;
    if (*(HANDLE *)p && *(HANDLE *)p != INVALID_HANDLE_VALUE) FindClose(*(HANDLE *)p);
}
#endif

ag_name *ag_list(agit *g, const char *path, size_t *count_out) {
    ag_name *a = 0;
    size_t n = 0, cap = 0;
#if AG_WIN
    WIN32_FIND_DATAW *d = AG_NEW(g, WIN32_FIND_DATAW);
    HANDLE *h = (HANDLE *)ag_zalloc_drop(g, sizeof *h, find_drop);
    char *pat = ag_str(g, "%s/*", path);
    {
        WIDE(w, pat);
        *h = FindFirstFileExW(w, FindExInfoBasic, d, FindExSearchNameMatch, 0, FIND_FIRST_EX_LARGE_FETCH);
    }
    *count_out = 0;
    if (*h == INVALID_HANDLE_VALUE) {
        if (missing()) return 0;
        io_fail(g, "read the directory", path);
    }
    do {
        if (d->cFileName[0] == '.' && (!d->cFileName[1] || (d->cFileName[1] == '.' && !d->cFileName[2]))) continue;
        AG_ROOM(g, a, n, cap, ag_name);
        a[n].name = from_wide(g, d->cFileName);
        a[n++].kind = kind_of(d->dwFileAttributes, d->dwReserved0);
    } while (FindNextFileW(*h, d));
    FindClose(*h);
    ((ag_blk *)(void *)h - 1)->drop = 0;
    ag_free(pat), ag_free(h), ag_free(d);
#else
    DIR **h = (DIR **)ag_zalloc_drop(g, sizeof *h, dir_drop);
    struct dirent *e;
    *count_out = 0;
    if (!(*h = opendir(path))) {
        if (missing()) return 0;
        io_fail(g, "read the directory", path);
    }
    while (errno = 0, (e = readdir(*h)) != 0) {
        const char *s = e->d_name;
        if (s[0] == '.' && (!s[1] || (s[1] == '.' && !s[2]))) continue;
        AG_ROOM(g, a, n, cap, ag_name);
        a[n].name = ag_strdup(g, s);
        a[n].kind = e->d_type == DT_REG ? AG_FILE : e->d_type == DT_DIR ? AG_DIR : e->d_type == DT_LNK ? AG_LINK : AG_OTHER;
        if (e->d_type == DT_UNKNOWN) {
            char *p = ag_in(g, path, s);
            ag_stat st;
            a[n].kind = ag_lstat(g, p, &st);
            ag_free(p);
        }
        n++;
    }
    if (errno) io_fail(g, "read the directory", path);
    closedir(*h);
    ((ag_blk *)(void *)h - 1)->drop = 0;
    ag_free(h);
#endif
    if (!a) a = AG_NEW(g, ag_name);
    else qsort(a, n, sizeof *a, by_name);
    *count_out = n;
    return a;
}

char *ag_readlink(agit *g, const char *path) {
#if AG_WIN
    struct link_data { /* REPARSE_DATA_BUFFER, which is only in the driver kit */
        ULONG tag;
        USHORT len, reserved, sub_at, sub_n, print_at, print_n;
        union {
            struct {
                ULONG flags;
                WCHAR text[1];
            } link;
            WCHAR mount[1];
        } u;
    } *d = (struct link_data *)ag_alloc(g, 16384 + 2);
    HANDLE h;
    DWORD n = 0;
    BOOL ok = FALSE;
    char *s;
    WIDE(w, path);
    h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, 0);
    if (h != INVALID_HANDLE_VALUE) {
        ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, 0, 0, d, 16384, &n, 0);
        CloseHandle(h);
    }
    if (!ok) io_fail(g, "read the link", path);
    {
        WCHAR *t = d->tag == IO_REPARSE_TAG_SYMLINK ? d->u.link.text : d->u.mount;
        size_t at = (d->print_n ? d->print_at : d->sub_at) / 2u, k = (d->print_n ? d->print_n : d->sub_n) / 2u;
        const size_t head = (size_t)((char *)t - (char *)d);
        if (head + (at + k) * 2 > n) ag_fail(g, AGIT_ERR_CORRUPT, "'%s' is a damaged link", path);
        t[at + k] = 0;
        s = from_wide(g, t + at);
    }
    ag_free(d);
    return s;
#else
    size_t cap = 256;
    for (;;) {
        char *s = (char *)ag_alloc(g, cap + 1);
        const ssize_t n = readlink(path, s, cap);
        if (n < 0) io_fail(g, "read the link", path);
        if ((size_t)n < cap) {
            s[n] = 0;
            return s;
        }
        ag_free(s);
        cap *= 4;
    }
#endif
}

int ag_symlink(agit *g, const char *target, const char *path) {
#if AG_WIN
    char *dir = ag_dir_of(g, path), *full = ag_join(g, dir, target);
    wchar_t *t = (wchar_t *)ag_alloc(g, sizeof(wchar_t) * PATH_MAX_W), *p;
    DWORD flags = 2; /* SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE */
    int ok;
    if (ag_isdir(g, full)) flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, target, -1, t, PATH_MAX_W)) return 0;
    for (p = t; *p; p++)
        if (*p == '/') *p = '\\';
    {
        WIDE(w, path);
        ok = !IO_FAILS() && CreateSymbolicLinkW(w, t, flags);
    }
    ag_free(full), ag_free(t), ag_free(dir);
    return ok;
#else
    if (IO_FAILS()) errno = ENOSPC;
    else if (!symlink(target, path)) return 1;
    io_fail(g, "make the link", path);
#endif
}

void ag_utime(agit *g, const char *path, int64_t t) {
#if AG_WIN
    HANDLE h;
    const uint64_t v = (uint64_t)(t + 11644473600) * 10000000u;
    FILETIME ft;
    WIDE(w, path);
    ft.dwLowDateTime = (DWORD)v, ft.dwHighDateTime = (DWORD)(v >> 32);
    h = CreateFileW(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
    if (h == INVALID_HANDLE_VALUE) return;
    SetFileTime(h, 0, 0, &ft);
    CloseHandle(h);
#else
    struct timespec ts[2];
    (void)g;
    memset(ts, 0, sizeof ts);
    ts[0].tv_sec = ts[1].tv_sec = (time_t)t;
    if (utimensat(AT_FDCWD, path, ts, 0)) return; /* only the age of a pack: not worth a failure */
#endif
}

/* ------------------------------------------------------------------ the environment, names, clocks */

char *ag_getenv(agit *g, const char *name) {
#if AG_WIN
    wchar_t key[64], *w;
    DWORD n;
    char *s;
    if (!MultiByteToWideChar(CP_UTF8, 0, name, -1, key, 64)) return 0;
    SetLastError(0);
    if (!(n = GetEnvironmentVariableW(key, 0, 0))) return 0;
    w = (wchar_t *)ag_alloc(g, sizeof(wchar_t) * n);
    n = GetEnvironmentVariableW(key, w, n);
    w[n] = 0;
    n = (DWORD)WideCharToMultiByte(CP_UTF8, 0, w, -1, 0, 0, 0, 0);
    s = (char *)ag_alloc(g, (size_t)n + 1);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, (int)n, 0, 0);
    s[n] = 0;
    ag_free(w);
    return s;
#else
    const char *v = getenv(name);
    return v ? ag_strdup(g, v) : 0;
#endif
}

char *ag_home(agit *g) {
    char *h = ag_getenv(g, "HOME");
    if (AG_WIN && (!h || !*h)) h = ag_getenv(g, "USERPROFILE");
    return h && *h ? ag_abs(g, h) : 0;
}

char *ag_cwd(agit *g) {
    if (g->rt->start) return ag_strdup(g, g->rt->start);
    {
#if AG_WIN
    wchar_t *w = (wchar_t *)ag_alloc(g, sizeof(wchar_t) * PATH_MAX_W);
    const DWORD n = GetCurrentDirectoryW(PATH_MAX_W, w);
    char *s;
    if (!n || n >= PATH_MAX_W) io_fail(g, "find", "the current directory");
    s = from_wide(g, w);
    ag_free(w);
    if (ag_starts(s, "//?/")) memmove(s, s + 4, strlen(s + 4) + 1);
    return s;
#else
    char *s = (char *)ag_alloc(g, PATH_MAX_W);
    if (!getcwd(s, PATH_MAX_W)) io_fail(g, "find", "the current directory");
    return s;
#endif
    }
}

int ag_is_abs(const char *p) {
    if (AG_WIN && ((p[0] | 32) >= 'a' && (p[0] | 32) <= 'z') && p[1] == ':') return 1;
    return p[0] == '/' || (AG_WIN && p[0] == '\\');
}

char *ag_dir_of(agit *g, const char *path) { return ag_strndup(g, path, (size_t)(strrchr(path, '/') - path)); }

char *ag_in(agit *g, const char *dir, const char *name) { return ag_str(g, "%s/%s", dir, name); }

char *ag_join(agit *g, const char *a, const char *b) {
    if (ag_is_abs(b) || !*a) return ag_strdup(g, b);
    return ag_str(g, ag_ends(a, "/") ? "%s%s" : "%s/%s", a, b);
}

char *ag_abs(agit *g, const char *path) {
    char *in, *out, *s;
    size_t root, n;
    if (ag_is_abs(path)) in = ag_strdup(g, path);
    else {
        char *cwd = ag_cwd(g);
        in = ag_in(g, cwd, path);
        ag_free(cwd);
    }
    if (AG_WIN) {
        for (s = in; *s; s++)
            if (*s == '\\') *s = '/';
        if (in[0] == '/' && in[1] && in[1] != '/' && (in[2] == '/' || !in[2])) in[0] = (char)(in[1] >= 'a' && in[1] <= 'z' ? in[1] - 32 : in[1]), in[1] = ':'; /* /d/x as MSYS2 writes it */
    }
    out = (char *)ag_alloc(g, strlen(in) + 3);
    n = 0;
    s = in;
    if (AG_WIN && in[0] && in[1] == ':') {
        out[n++] = in[0], out[n++] = ':';
        s += 2;
    } else if (AG_WIN && in[0] == '/' && in[1] == '/') {
        out[n++] = '/';
    }
    root = n;
    while (*s) {
        size_t k;
        while (*s == '/') s++;
        k = strcspn(s, "/");
        if (!k) break;
        if (k == 2 && s[0] == '.' && s[1] == '.') {
            while (n > root && out[n - 1] != '/') n--;
            if (n > root) n--;
        } else if (k != 1 || s[0] != '.') {
            out[n++] = '/';
            memcpy(out + n, s, k);
            n += k;
        }
        s += k;
    }
    if (n == root) out[n++] = '/';
    out[n] = 0;
    ag_free(in);
    return out;
}

int64_t ag_now(uint32_t *ns) {
#if AG_WIN
    FILETIME f;
    uint32_t x;
    GetSystemTimeAsFileTime(&f);
    return unix_time(f, ns ? ns : &x);
#else
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    if (ns) *ns = (uint32_t)t.tv_nsec;
    return (int64_t)t.tv_sec;
#endif
}

int ag_tz(int64_t t) {
    int64_t d, a;
#if AG_WIN
    /* not localtime(): the TZ of an MSYS2 shell means something else to the C library */
    SYSTEMTIME u, l;
    int64_t c[7], m[6];
    wchar_t tz[4];
    const DWORD k = GetEnvironmentVariableW(L"TZ", tz, 4);
    if (k == 3 && (tz[0] | 32) == 'u' && (tz[1] | 32) == 't') return 0; /* TZ=UTC */
    ag_civil(t, c);
    memset(&u, 0, sizeof u);
    u.wYear = (WORD)c[0], u.wMonth = (WORD)c[1], u.wDay = (WORD)c[2], u.wHour = (WORD)c[3], u.wMinute = (WORD)c[4], u.wSecond = (WORD)c[5];
    if (!SystemTimeToTzSpecificLocalTime(0, &u, &l)) return 0;
    m[0] = l.wYear, m[1] = l.wMonth, m[2] = l.wDay, m[3] = l.wHour, m[4] = l.wMinute, m[5] = l.wSecond;
#else
    int64_t m[6];
    struct tm l;
    const time_t x = (time_t)t;
    if (!localtime_r(&x, &l)) return 0;
    m[0] = l.tm_year + 1900, m[1] = l.tm_mon + 1, m[2] = l.tm_mday, m[3] = l.tm_hour, m[4] = l.tm_min, m[5] = l.tm_sec;
#endif
    d = (ag_seconds(m) - t) / 60;
    a = d < 0 ? -d : d;
    a = a / 60 * 100 + a % 60;
    return (int)(d < 0 ? -a : a);
}

uint32_t ag_pid(void) {
#if AG_WIN
    return (uint32_t)GetCurrentProcessId();
#else
    return (uint32_t)getpid();
#endif
}

void ag_sleep(int ms) {
#if AG_WIN
    Sleep((DWORD)ms);
#else
    struct timespec t;
    t.tv_sec = ms / 1000, t.tv_nsec = ms % 1000 * 1000000L;
    nanosleep(&t, 0);
#endif
}

/* ------------------------------------------------------------------ a program */

#if AG_WIN
typedef struct child {
    HANDLE in, out, proc;
} child;
static void child_drop(ag_rt *rt, void *p) {
    child *c = (child *)p;
    (void)rt;
    if (c->in) CloseHandle(c->in);
    if (c->out) CloseHandle(c->out);
    if (c->proc) TerminateProcess(c->proc, 1), CloseHandle(c->proc);
}

static wchar_t *widen(agit *g, const char *s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, 0, 0);
    wchar_t *w = (wchar_t *)ag_zalloc(g, sizeof(wchar_t) * ((size_t)n + 1));
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

/* in the directories of PATH, and only there: SearchPath and CreateProcess also look in the current directory, where a
 * repository from somebody else may have put a sh.exe */
static wchar_t *find_shell(agit *g) {
    const char *p = ag_getenv(g, "PATH");
    ag_stat st;
    for (; p && *p; p += *p == ';') {
        const size_t n = strcspn(p, ";"), q = n > 1 && *p == '"' && p[n - 1] == '"';
        char *dir = ag_strndup(g, p + q, n - 2 * q), *f;
        p += n;
        if (!((dir[0] == '\\' && dir[1] == '\\') || (dir[0] && dir[1] == ':' && (dir[2] == '\\' || dir[2] == '/')))) continue;
        f = ag_str(g, "%s\\sh.exe", dir); /* no bash.exe: that of System32 is another system's */
        if (ag_stat_follow(g, f, &st) == AG_FILE) return widen(g, f);
    }
    ag_fail(g, AGIT_ERR_UNSUPPORTED, "a credential helper needs sh.exe on the PATH");
}

int ag_shell(agit *g, const char *cmd, const char *in, ag_buf *out) {
    child *c = (child *)ag_zalloc_drop(g, sizeof *c, child_drop);
    ag_buf line = {0};
    wchar_t *sh = find_shell(g), *w;
    SECURITY_ATTRIBUTES sa;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE a = 0, b = 0;
    DWORD k, status = 1;
    size_t i;
    BOOL ok;
    ag_puts(g, &line, "sh -c \"");
    for (i = 0; cmd[i]; i++) { /* what CommandLineToArgvW takes apart */
        size_t s = 0;
        while (cmd[i + s] == '\\') s++;
        if (cmd[i + s] == '"' || !cmd[i + s]) {
            size_t j;
            for (j = 0; j < 2 * s; j++) ag_putc(g, &line, '\\');
            if (cmd[i + s]) ag_puts(g, &line, "\\\"");
            else break;
        } else ag_put(g, &line, cmd + i, s + 1);
        i += s;
    }
    ag_putc(g, &line, '"');
    w = widen(g, ag_cstr(g, &line));
    memset(&sa, 0, sizeof sa), memset(&si, 0, sizeof si), memset(&pi, 0, sizeof pi);
    sa.nLength = sizeof sa, sa.bInheritHandle = TRUE;
    if (!CreatePipe(&a, &c->in, &sa, 0)) io_fail(g, "start", "sh");
    if (!CreatePipe(&c->out, &b, &sa, 0)) {
        CloseHandle(a);
        io_fail(g, "start", "sh");
    }
    SetHandleInformation(c->in, HANDLE_FLAG_INHERIT, 0), SetHandleInformation(c->out, HANDLE_FLAG_INHERIT, 0);
    si.cb = sizeof si, si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = a, si.hStdOutput = b, si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    ok = CreateProcessW(sh, w, 0, 0, TRUE, 0, 0, 0, &si, &pi);
    CloseHandle(a), CloseHandle(b);
    if (!ok) io_fail(g, "start", "sh");
    CloseHandle(pi.hThread);
    c->proc = pi.hProcess;
    WriteFile(c->in, in, (DWORD)strlen(in), &k, 0);
    CloseHandle(c->in), c->in = 0;
    for (;;) {
        ag_room(g, out, 4096);
        if (!ReadFile(c->out, out->p + out->n, 4096, &k, 0) || !k) break;
        if ((out->n += k) > 65536) ag_fail(g, AGIT_ERR_LIMIT, "the credential helper says too much");
    }
    WaitForSingleObject(c->proc, INFINITE);
    GetExitCodeProcess(c->proc, &status);
    CloseHandle(c->proc), c->proc = 0;
    return (int)status;
}
#else
typedef struct child {
    int fd[4]; /* its input, to it; from it, its output */
    pid_t pid;
} child;
static void child_drop(ag_rt *rt, void *p) {
    child *c = (child *)p;
    int i;
    (void)rt;
    for (i = 0; i < 4; i++)
        if (c->fd[i] >= 0) close(c->fd[i]);
    if (c->pid > 0) kill(c->pid, SIGTERM), waitpid(c->pid, 0, 0);
}

int ag_shell(agit *g, const char *cmd, const char *in, ag_buf *out) {
    child *c = (child *)ag_zalloc_drop(g, sizeof *c, child_drop);
    char *argv[4], sh[] = "sh", dash_c[] = "-c";
    posix_spawn_file_actions_t fa;
    struct sigaction ign, old;
    ssize_t k;
    int i, e, status = 1;
    c->fd[0] = c->fd[1] = c->fd[2] = c->fd[3] = -1;
    if (pipe(c->fd) || pipe(c->fd + 2)) io_fail(g, "start", "sh");
    for (i = 0; i < 4; i++) fcntl(c->fd[i], F_SETFD, FD_CLOEXEC);
    argv[0] = sh, argv[1] = dash_c, argv[2] = ag_strdup(g, cmd), argv[3] = 0;
    if ((e = posix_spawn_file_actions_init(&fa)) == 0) {
        e = posix_spawn_file_actions_adddup2(&fa, c->fd[0], 0);
        if (!e) e = posix_spawn_file_actions_adddup2(&fa, c->fd[3], 1);
        if (!e) e = posix_spawn(&c->pid, "/bin/sh", &fa, 0, argv, environ);
        posix_spawn_file_actions_destroy(&fa);
    }
    if (e) {
        c->pid = 0, errno = e;
        io_fail(g, "start", "sh");
    }
    close(c->fd[0]), close(c->fd[3]), c->fd[0] = c->fd[3] = -1;
    memset(&ign, 0, sizeof ign);
    ign.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &ign, &old); /* one that does not read its input */
    k = write(c->fd[1], in, strlen(in));
    sigaction(SIGPIPE, &old, 0);
    close(c->fd[1]), c->fd[1] = -1;
    for (;;) {
        ag_room(g, out, 4096);
        k = read(c->fd[2], out->p + out->n, 4096);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        if ((out->n += (size_t)k) > 65536) ag_fail(g, AGIT_ERR_LIMIT, "the credential helper says too much");
    }
    while (waitpid(c->pid, &status, 0) < 0 && errno == EINTR) {}
    c->pid = 0;
    close(c->fd[2]), c->fd[2] = -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
#endif

/* ------------------------------------------------------------------ entropy for TLS: see agit_dep.h */

#if AG_WIN && !defined(AGIT_NO_NET)
LONG WINAPI ag_sys_random(void *alg, UCHAR *p, ULONG n, ULONG flags);
LONG WINAPI ag_sys_random(void *alg, UCHAR *p, ULONG n, ULONG flags) {
    const HMODULE m = LoadLibraryExW(L"advapi32.dll", 0, LOAD_LIBRARY_SEARCH_SYSTEM32);
    BOOLEAN(WINAPI * fn)(void *, ULONG) = 0;
    const FARPROC f = m ? GetProcAddress(m, "SystemFunction036") : 0; /* RtlGenRandom */
    LONG rc = -1;
    (void)alg, (void)flags;
    memcpy(&fn, &f, sizeof fn);
    if (fn && fn(p, n)) rc = 0;
    if (m) FreeLibrary(m);
    return rc;
}
#endif

/* ------------------------------------------------------------------ the terminal */

char *ag_prompt(agit *g, const char *text, int secret) {
    ag_buf b = {0};
    int stopped = 0;
#if AG_WIN
    HANDLE in = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    HANDLE out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
    wchar_t w[512];
    char s[1536];
    DWORD mode = 0, n = 0;
    if (in != INVALID_HANDLE_VALUE && out != INVALID_HANDLE_VALUE && GetConsoleMode(in, &mode)) {
        const int k = MultiByteToWideChar(CP_UTF8, 0, text, -1, w, 512);
        if (k > 1) WriteConsoleW(out, w, (DWORD)k - 1, &n, 0);
        SetConsoleMode(in, ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT | (secret ? 0 : ENABLE_ECHO_INPUT));
        n = 0;
        stopped = !ReadConsoleW(in, w, 511, &n, 0) || !n;
        SetConsoleMode(in, mode);
        if (secret) WriteConsoleW(out, L"\r\n", 2, &mode, 0);
        while (n && (w[n - 1] == '\r' || w[n - 1] == '\n')) n--;
        n = (DWORD)(n ? WideCharToMultiByte(CP_UTF8, 0, w, (int)n, s, sizeof s, 0, 0) : 0);
    } else stopped = 1;
    if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (stopped) return 0;
    ag_put(g, &b, s, n);
#else
    const int fd = open("/dev/tty", O_RDWR | O_CLOEXEC | O_NOCTTY);
    struct termios old, raw;
    char s[1024];
    size_t n = 0;
    if (fd < 0) return 0;
    if (tcgetattr(fd, &old) || write(fd, text, strlen(text)) < 0) {
        close(fd);
        return 0;
    }
    raw = old;
    if (secret) raw.c_lflag &= ~(tcflag_t)(ECHO | ICANON | ISIG), raw.c_cc[VMIN] = 1, raw.c_cc[VTIME] = 0;
    tcsetattr(fd, TCSAFLUSH, &raw);
    for (;;) {
        char c = 0;
        const ssize_t k = read(fd, &c, 1);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0 || c == 3 || c == 4) stopped = 1;
        if (stopped || c == '\n' || c == '\r') break;
        if (c == 127 || c == 8) n -= n > 0;
        else if (n < sizeof s) s[n++] = c;
    }
    tcsetattr(fd, TCSAFLUSH, &old);
    if (secret && write(fd, "\n", 1) < 0) stopped = 1;
    close(fd);
    if (stopped) return 0;
    ag_put(g, &b, s, n);
#endif
    memset(s, 0, sizeof s);
    return ag_cstr(g, &b);
}

void ag_term_open(ag_term *t, int fd) {
    memset(t, 0, sizeof *t);
    t->fd = fd;
#if AG_WIN
    {
        HANDLE h = GetStdHandle(fd == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
        DWORD mode;
        if (GetConsoleMode(h, &mode)) t->tty = SetConsoleMode(h, mode | 4 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */) ? 2 : 1;
    }
#else
    t->tty = isatty(fd) ? 2 : 0;
#endif
}

int ag_term_write(ag_term *t, const void *data, size_t n) {
    const char *p = (const char *)data;
#if AG_WIN
    HANDLE h = GetStdHandle(t->fd == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
    DWORD k;
    while (n) {
        if (!t->tty) {
            if (!WriteFile(h, p, (DWORD)AG_MIN(n, 1u << 20), &k, 0) || !k) return 1;
            p += k, n -= k;
        } else { /* whole characters as UTF-16 */
            char s[1024 + 4];
            wchar_t w[1024 + 4];
            size_t m = t->n, take = AG_MIN(n, 1024), cut;
            int c;
            memcpy(s, t->part, m);
            memcpy(s + m, p, take);
            m += take, p += take, n -= take;
            for (cut = 0; cut < 3 && cut < m && ((uint8_t)s[m - 1 - cut] & 0xC0) == 0x80; cut++) {}
            if (cut < m && (uint8_t)s[m - 1 - cut] >= 0xC0) {
                const uint8_t lead = (uint8_t)s[m - 1 - cut];
                cut = cut + 1 < (lead >= 0xF0 ? 4u : lead >= 0xE0 ? 3u : 2u) ? cut + 1 : 0;
            } else cut = 0;
            m -= cut;
            memcpy(t->part, s + m, cut), t->n = cut;
            c = m ? MultiByteToWideChar(CP_UTF8, 0, s, (int)m, w, 1028) : 0;
            if (c && !WriteConsoleW(h, w, (DWORD)c, &k, 0)) return 1;
        }
    }
#else
    while (n) {
        const ssize_t k = write(t->fd, p, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 1;
        p += k, n -= (size_t)k;
    }
#endif
    return 0;
}

int ag_std_read(void *p, size_t cap, size_t *n) {
#if AG_WIN
    DWORD k = 0;
    if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), p, (DWORD)AG_MIN(cap, 1u << 20), &k, 0) && GetLastError() != ERROR_BROKEN_PIPE && GetLastError() != ERROR_HANDLE_EOF)
        return 1;
    *n = k;
#else
    ssize_t k;
    do k = read(0, p, cap);
    while (k < 0 && errno == EINTR);
    if (k < 0) return 1;
    *n = (size_t)k;
#endif
    return 0;
}

static void (*interrupted)(int status); /* the program's, set once at its start */
#if AG_WIN
static BOOL WINAPI on_ctrl(DWORD kind) {
    (void)kind;
    interrupted(130);
    return TRUE;
}
#else
static void on_signal(int s) { interrupted(128 + s); }
#endif
void ag_on_interrupt(void (*fn)(int status)) {
    interrupted = fn;
#if AG_WIN
    SetConsoleCtrlHandler(on_ctrl, TRUE);
#else
    {
        static const int sigs[] = {SIGINT, SIGTERM, SIGHUP, SIGPIPE};
        struct sigaction sa;
        size_t i;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_signal;
        for (i = 0; i < AG_COUNT(sigs); i++) sigaction(sigs[i], &sa, 0);
    }
#endif
}

void ag_exit_now(int status) {
#if AG_WIN
    ExitProcess((UINT)status);
#else
    _exit(status);
#endif
}
