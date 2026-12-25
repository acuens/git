/*
 * agit_cli.c - the program: arguments, the terminal, signals. Everything else is agit_run().
 */
#include "agit_internal.h"

#include <stdlib.h>

static agit *running;
static ag_term term[2];

static int to_term(void *ctx, int fd, const void *p, size_t n) {
    (void)ctx;
    return ag_term_write(&term[fd == 2], p, n);
}

static int from_std(void *ctx, void *p, size_t cap, size_t *n) {
    (void)ctx;
    return ag_std_read(p, cap, n);
}

static void stop(int status) { /* a signal: no lock and no half file stays behind */
    if (running) {
        ag_rt *rt = running->rt;
        if (rt->junk && !rt->waiting && !rt->cancel) { /* half a clone is many files: the command itself removes them */
            rt->cancel = 1;
            return;
        }
        agit_abandon(running);
    }
    ag_exit_now(status);
}

static int run_main(int argc, const char *const *argv) {
    int status;
    ag_term_open(&term[0], 1), ag_term_open(&term[1], 2);
    if (agit_new(&running) != AGIT_OK) {
        to_term(0, 2, "error: out of memory\n", 21);
        return 1;
    }
    running->rt->out_tty = term[0].tty, running->rt->err_tty = term[1].tty, running->rt->may_ask = 1;
    agit_set_output(running, to_term, 0), agit_set_input(running, from_std, 0);
    ag_on_interrupt(stop);
    status = agit_run(running, argc - 1, argv + 1);
    if (running->rt->code == AGIT_ERR_CANCELLED) status = 130;
    ag_on_interrupt(0);
    agit_free(running);
    running = 0;
    return status;
}

#if AG_WIN
extern int _dowildcard;
int _dowildcard = 0; /* "*.c" is for the program to match, not for the start-up code */

typedef unsigned short WCHAR; /* as in <windows.h>, which only agit_os.c needs */

static char *utf8(const WCHAR *w) { /* half a surrogate pair is '?' */
    size_t n = 0, i, k = 0;
    char *s;
    while (w[n]) n++;
    if (!(s = (char *)malloc(3 * n + 1))) return 0;
    for (i = 0; i < n; i++) {
        uint32_t c = (uint16_t)w[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && (uint16_t)w[i + 1] >= 0xDC00 && (uint16_t)w[i + 1] < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + ((uint16_t)w[++i] - 0xDC00u);
        else if (c >= 0xD800 && c < 0xE000) c = '?';
        if (c < 0x80) s[k++] = (char)c;
        else {
            const int more = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
            int j;
            s[k++] = (char)((0xF00 >> (more + 1) & 0xFF) | c >> 6 * more);
            for (j = more; j--;) s[k++] = (char)(0x80 | (c >> 6 * j & 63));
        }
    }
    s[k] = 0;
    return s;
}

int wmain(int argc, WCHAR **wargv);
int wmain(int argc, WCHAR **wargv) {
    char **argv = (char **)calloc((size_t)argc + 1, sizeof *argv);
    int i, status = 1;
    for (i = 0; argv && i < argc && (argv[i] = utf8(wargv[i])) != 0; i++) {}
    if (argv && i == argc) status = run_main(argc, (const char *const *)argv);
    for (i = 0; argv && i < argc; i++) free(argv[i]);
    free(argv);
    return status;
}
#else
int main(int argc, char **argv) { return run_main(argc, (const char *const *)argv); }
#endif
