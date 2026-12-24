/*
 * agit_http.c - the smart HTTP protocol over acuens/net and acuens/tls: refs, fetch (version 2, or 1
 * when the server knows no better) and push; and who is asked for a user name and a password. Those
 * are only sent after the server has asked for them, only to the host they are for, and are neither
 * written to a file nor shown by this program.
 */
#include "agit_internal.h"

#ifndef AGIT_NO_NET

#include "acuens_net.h"

#define AGENT "agent=acuens-git/" AGIT_VERSION
#define ANSWER_MAX ((size_t)256 << 20)
#define URL_MAX ((size_t)8192)

typedef struct ag_http {
    anet_client *c;
    anet_resp resp;
    char *base;                /* the repository, without user and password */
    char *scheme, *host, *path;
    char *user, *pass, *basic; /* basic: "Basic ..." that is sent; NULL before the server has asked */
    int source;                /* where the credentials have been looked for */
    char **helpers;            /* what git calls credential.helper, in this order */
    size_t n_helpers;
    int from_helper, asked;
    char *extra;               /* "Name: value" with their NULs */
    size_t extra_n;
    int extra_auth;
    char *caps;
    int version;
} ag_http;

/* no libc function that a compiler may not leave out */
static void wipe(char *s) {
    volatile char *p = s;
    while (p && *p) *p++ = 0;
}

static void http_drop(ag_rt *rt, void *p) {
    ag_http *h = (ag_http *)p;
    (void)rt;
    anet_resp_free(&h->resp);
    anet_client_free(h->c);
}

/* ------------------------------------------------------------------ URLs */

static int parse_url(agit *g, const char *s, anet_url *u) {
    (void)g;
    return anet_url_parse(u, s) == ANET_OK && *u->host && (!strcmp(u->scheme, "https") || !strcmp(u->scheme, "http"));
}

/* does the subsection of [http "https://example.com/x"] stand for this URL; the host may be a pattern */
static int covers(agit *g, const char *pattern, const ag_http *h, const anet_url *u) {
    anet_url *p = AG_NEW(g, anet_url);
    size_t n;
    int ok = 0;
    if (parse_url(g, pattern, p) && !strcmp(p->scheme, u->scheme) && p->port == u->port) {
        n = strlen(p->path);
        while (n && p->path[n - 1] == '/') n--;
        ok = ag_glob(p->host, u->host, 0, 1) && !strncmp(p->path, h->path, n) && (!h->path[n] || h->path[n] == '/');
    }
    ag_free(p);
    return ok;
}

typedef struct setting {
    const ag_http *h;
    const anet_url *u;
    const char *section, *name; /* "http.", ".extraheader" */
    int n;
    const char *v[64];
} setting;

static int collect(agit *g, void *ctx, const char *key, const char *value) {
    setting *s = (setting *)ctx;
    const size_t a = strlen(s->section), b = strlen(s->name), n = strlen(key);
    if (!value) value = "";
    if (n < a + b || !ag_starts(key, s->section) || strcmp(key + n - b, s->name)) {
        if (strncmp(key, s->section, a) || strcmp(key + a, s->name + 1)) return 0; /* http.extraheader */
    } else if (!covers(g, ag_strndup(g, key + a, n - a - b), s->h, s->u)) return 0;
    if (!*value) s->n = 0; /* an empty one takes back those before */
    else if (s->n < 64) s->v[s->n++] = value;
    return 0;
}

/* every value of http.NAME and http.<url>.NAME */
static setting *settings(agit *g, const ag_http *h, const anet_url *u, const char *section, const char *name, int from) {
    setting *s = AG_NEW(g, setting);
    s->h = h, s->u = u, s->section = section, s->name = name;
    ag_get_each(g, section, from, collect, s);
    return s;
}

static char *decoded(agit *g, const char *s, size_t n) {
    char *out = (char *)ag_alloc(g, n + 1);
    size_t k = 0;
    if (anet_url_decode(out, n + 1, &k, s, n, 0) != ANET_OK || strlen(out) != k || strpbrk(out, "\r\n"))
        ag_fail(g, AGIT_ERR_ARG, "the user name or password in the URL is not usable");
    return out;
}

/* where the requests go, and who may be asked for a password: only what the user has set for this very place */
static void settle(agit *g, ag_http *h, const anet_url *u) {
    const setting *s;
    int i;
    h->scheme = ag_strdup(g, u->scheme), h->path = ag_strdup(g, u->path);
    h->host = u->has_port ? ag_str(g, u->host_ipv6 ? "[%s]:%u" : "%s:%u", u->host, (unsigned)u->port) : ag_strdup(g, u->host);
    s = settings(g, h, u, "credential.", ".helper", AG_SAFE); /* a program: never one that the repository itself names */
    h->helpers = AG_ARR(g, char *, (size_t)s->n + 1), h->n_helpers = 0;
    for (i = 0; i < s->n; i++) h->helpers[h->n_helpers++] = ag_strdup(g, s->v[i]);
    if (!h->user) {
        s = settings(g, h, u, "credential.", ".username", AG_ANY);
        if (s->n) h->user = ag_strdup(g, s->v[s->n - 1]);
    }
}

ag_http *ag_http_open(agit *g, const char *url) {
    ag_http *h = (ag_http *)ag_zalloc_drop(g, sizeof *h, http_drop);
    anet_url *u = AG_NEW(g, anet_url);
    anet_client_opts *o = AG_NEW(g, anet_client_opts);
    anet_proxy *px = AG_NEW(g, anet_proxy);
    setting *s;
    const char *ca, *agent;
    char *file, *colon;
    ag_buf extra = {0};
    int i, rc;
    if (!parse_url(g, url, u)) ag_fail(g, AGIT_ERR_ARG, "'%s' is not a URL that can be used", ag_url_clean(g, url));
    h->base = ag_url_clean(g, url);
    while (ag_ends(h->base, "/")) h->base[strlen(h->base) - 1] = 0;
    if (*u->userinfo) {
        colon = strchr(u->userinfo, ':');
        h->user = decoded(g, u->userinfo, colon ? (size_t)(colon - u->userinfo) : strlen(u->userinfo));
        if (colon) h->pass = decoded(g, colon + 1, strlen(colon + 1));
        wipe(u->userinfo);
    }
    settle(g, h, u);
    s = settings(g, h, u, "http.", ".extraheader", AG_ANY);
    for (i = 0; i < s->n; i++) {
        if (!strchr(s->v[i], ':') || strpbrk(s->v[i], "\r\n")) ag_fail(g, AGIT_ERR_ARG, "http.extraHeader is not of the form 'Name: value'");
        if (!ag_icmpn(s->v[i], "authorization:", 14)) h->extra_auth = 1;
        ag_put(g, &extra, s->v[i], strlen(s->v[i]) + 1);
    }
    h->extra = extra.p, h->extra_n = extra.n;
    if (!ag_get_bool(g, "http.sslverify", 1)) ag_note(g, "warning: http.sslVerify=false is ignored: certificates are always checked; http.sslCAInfo adds one");
    file = ag_getenv(g, "GIT_SSL_CAINFO");
    if (!file && (ca = ag_get(g, "http.sslcainfo")) != 0) file = ag_expand(g, ca);
    if (!file) file = ag_getenv(g, "SSL_CERT_FILE");
    if (file && *file && !strcmp(u->scheme, "https")) {
        size_t n = 0;
        o->tls.ca_pem = ag_slurp(g, ag_abs(g, file), (size_t)16 << 20, &n), o->tls.ca_len = n;
        if (!o->tls.ca_pem) ag_fail(g, AGIT_ERR_NOTFOUND, "the file with certificates, '%s', does not exist", file);
    }
    s = settings(g, h, u, "http.", ".proxy", AG_ANY);
    if (s->n) {
        if (anet_proxy_parse(px, strstr(s->v[s->n - 1], "://") ? s->v[s->n - 1] : ag_str(g, "http://%s", s->v[s->n - 1])) != ANET_OK)
            ag_fail(g, AGIT_ERR_ARG, "http.proxy is not a proxy that can be used");
        o->proxy = px;
    } else o->env_proxy = 1;
    agent = ag_get(g, "http.useragent");
    o->user_agent = agent ? agent : "git/acuens-git-" AGIT_VERSION;
    o->max_body = (uint64_t)1 << 42;
    rc = anet_client_new(&h->c, o);
    if (rc == ANET_ERR_NOMEM) ag_nomem(g->rt);
    if (rc) ag_fail(g, AGIT_ERR_NET, "the HTTP client cannot start: %s", anet_strerror(rc));
    ag_free(u);
    return h;
}

/* ------------------------------------------------------------------ credentials */

static char *basic(agit *g, const char *user, const char *pass) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *s = ag_str(g, "%s:%s", user, pass), *out;
    const size_t n = strlen(s);
    size_t i, k = 6;
    out = (char *)ag_alloc(g, 6 + (n + 2) / 3 * 4 + 1);
    memcpy(out, "Basic ", 6);
    for (i = 0; i < n; i += 3) {
        const uint32_t v = (uint32_t)(uint8_t)s[i] << 16 | (i + 1 < n ? (uint32_t)(uint8_t)s[i + 1] << 8 : 0) | (i + 2 < n ? (uint8_t)s[i + 2] : 0);
        out[k++] = digits[v >> 18], out[k++] = digits[v >> 12 & 63];
        out[k++] = i + 1 < n ? digits[v >> 6 & 63] : '=', out[k++] = i + 2 < n ? digits[v & 63] : '=';
    }
    out[k] = 0;
    wipe(s);
    ag_free(s);
    return out;
}

/* action: "get", "store" or "erase" */
static void ask_helper(agit *g, ag_http *h, const char *helper, const char *action, char **user, char **pass) {
    ag_buf in = {0}, out = {0};
    char *cmd, *s;
    if (*helper == '!') cmd = ag_str(g, "%s %s", helper + 1, action);
    else if (ag_is_abs(helper)) cmd = ag_str(g, "%s %s", helper, action);
    else cmd = ag_str(g, "git credential-%s %s", helper, action);
    if (h->user && strpbrk(h->user, "\r\n")) return;
    ag_fmt(g, &in, "protocol=%s\nhost=%s\n", h->scheme, h->host);
    if (ag_get_bool(g, "credential.usehttppath", 0)) ag_fmt(g, &in, "path=%s\n", *h->path ? h->path + 1 : "");
    if (h->user) ag_fmt(g, &in, "username=%s\n", h->user);
    if (*action != 'g') ag_fmt(g, &in, "password=%s\n", h->pass);
    ag_putc(g, &in, '\n');
    ag_shell(g, cmd, ag_cstr(g, &in), &out);
    wipe(in.p);
    ag_cstr(g, &out);
    for (s = out.p; user && *s;) {
        char *e = s + strcspn(s, "\n"), *next = *e ? e + 1 : e;
        if (e > s && e[-1] == '\r') e[-1] = 0;
        *e = 0;
        if (ag_starts(s, "username=")) *user = ag_strdup(g, s + 9);
        else if (ag_starts(s, "password=")) *pass = ag_strdup(g, s + 9);
        else if (ag_starts(s, "quit=") && ag_bool(s + 5) == 1) h->source = 99;
        s = next;
    }
    memset(out.p, 0, out.n);
    ag_free(out.p), ag_free(in.p);
}

/* the next user name and password there are; 0 when nobody has any more */
static int next_credentials(agit *g, ag_http *h) {
    char *user = 0, *pass = 0;
    if (h->extra_auth) return 0; /* the user has sent their own header, and it was not good */
    if (h->basic) {
        if (h->from_helper && h->pass) {
            size_t i;
            for (i = 0; i < h->n_helpers; i++) ask_helper(g, h, h->helpers[i], "erase", 0, 0);
        }
        wipe(h->basic), wipe(h->pass);
        h->basic = h->pass = 0, h->from_helper = 0;
    }
    while (!pass) {
        char *t;
        size_t i;
        switch (h->source++) {
        case 0: user = h->user, pass = h->pass; break;
        case 1: {
            char *u = ag_getenv(g, "GIT_USERNAME"), *p = ag_getenv(g, "GIT_PASSWORD");
            if (p && *p) user = u && *u ? u : h->user ? h->user : ag_strdup(g, "git"), pass = p;
            break;
        }
        case 2:
            t = ag_getenv(g, "GH_TOKEN");
            if (t && *t && !strcmp(h->scheme, "https") && !strcmp(h->host, "github.com")) user = ag_strdup(g, "x-access-token"), pass = t;
            break;
        case 3:
            for (i = 0; i < h->n_helpers && !(user && pass) && h->source < 99; i++) {
                user = h->user;
                ask_helper(g, h, h->helpers[i], "get", &user, &pass);
            }
            if (user && pass) h->from_helper = 1;
            else pass = 0;
            break;
        case 4:
        case 5:
        case 6: { /* a person may mistype */
            char *off = ag_getenv(g, "GIT_TERMINAL_PROMPT");
            if (!g->rt->may_ask || g->rt->json || (off && ag_bool(off) == 0) || h->n_helpers > 64) break;
            user = h->user ? h->user : ag_prompt(g, ag_str(g, "Username for '%s://%s': ", h->scheme, h->host), 0);
            if (user && *user) pass = ag_prompt(g, ag_str(g, "Password for '%s://%s@%s': ", h->scheme, user, h->host), 1);
            if (!pass) h->source = 99;
            else h->from_helper = h->asked = 1;
            break;
        }
        default: return 0;
        }
    }
    if (strpbrk(user, ":\r\n") || strpbrk(pass, "\r\n")) ag_fail(g, AGIT_ERR_ARG, "the user name or password has a character that cannot be sent");
    h->user = user, h->pass = pass;
    h->basic = basic(g, user, pass);
    return 1;
}

static void approve(agit *g, ag_http *h) { /* they were good: the helper may remember what it has not told itself */
    size_t i;
    if (!h->asked || !h->basic || !h->pass) return;
    h->asked = 0;
    for (i = 0; i < h->n_helpers; i++) ask_helper(g, h, h->helpers[i], "store", 0, 0);
}

/* ------------------------------------------------------------------ a request */

typedef struct call {
    agit *g;
    ag_http *h;
    void (*feed)(agit *g, void *ctx, const char *p, size_t n);
    void *ctx;
    ag_file *file; /* the body, or b */
    uint64_t at, size;
    const char *p;
    size_t n;
    int status, code;
    ag_buf text; /* what comes with an error */
} call;

static void do_feed(agit *g, void *arg) {
    call *c = (call *)arg;
    ag_tick(g);
    if (c->status == 200) c->feed(g, c->ctx, c->p, c->n);
    else if (c->text.n < 2000) ag_put(g, &c->text, c->p, AG_MIN(c->n, 2000));
}

/* these are called from C code that must not be jumped over: a failure is kept and thrown again afterwards */
static int on_body(void *ctx, const void *p, size_t n) {
    call *c = (call *)ctx;
    c->p = (const char *)p, c->n = n;
    c->g->rt->waiting = 0;
    c->code = ag_try(c->g, do_feed, c, 0);
    c->g->rt->waiting = 1;
    return c->code != 0;
}
static int on_head(void *ctx, const anet_resp *r) {
    ((call *)ctx)->status = r->status;
    return 0;
}
static void do_read(agit *g, void *arg) {
    call *c = (call *)arg;
    ag_tick(g);
    c->n = ag_read_at(g, c->file, c->at, (void *)(uintptr_t)c->p, c->n);
    c->at += c->n;
}
static int body_read(void *ctx, void *buf, size_t cap, size_t *n) {
    call *c = (call *)ctx;
    c->p = (const char *)buf, c->n = cap;
    c->code = ag_try(c->g, do_read, c, 0);
    *n = c->n;
    return c->code != 0;
}

AG_NORETURN static void no_answer(agit *g, ag_http *h, int rc) {
    const char *why = anet_client_error(h->c);
    if (rc == ANET_ERR_NOMEM) ag_nomem(g->rt);
    ag_fail(g, AGIT_ERR_NET, "no answer from %s://%s: %s", h->scheme, h->host, why && *why ? why : anet_strerror(rc));
}

/* The repository lives somewhere else: the URL there. Every step is looked at before anything is sent to it */
static const char *moved(agit *g, ag_http *h, const char *url) {
    const char *to = anet_resp_header(&h->resp, "location"), *end, *host = h->host, *scheme = h->scheme;
    char *full = (char *)ag_alloc(g, URL_MAX), *user = h->user;
    anet_url *u = AG_NEW(g, anet_url);
    if (!to || anet_url_resolve(full, URL_MAX, url, to) != ANET_OK) full = ag_strdup(g, to ? to : "");
    end = strstr(full, "/info/refs?service=");
    if (!end || !parse_url(g, full, u) || (!strcmp(h->scheme, "https") && strcmp(u->scheme, "https")))
        ag_fail(g, AGIT_ERR_SECURITY, "%s sends us to '%s', which is not followed", h->base, ag_url_clean(g, full));
    h->base = ag_url_clean(g, ag_strndup(g, full, (size_t)(end - full)));
    if (!parse_url(g, h->base, u)) ag_fail(g, AGIT_ERR_SECURITY, "'%s' is not a URL that can be used", h->base);
    h->user = 0;
    settle(g, h, u);
    if (strcmp(host, h->host) || strcmp(scheme, h->scheme)) { /* another place gets nothing that was meant for the first one */
        wipe(h->basic), wipe(h->pass);
        h->basic = h->pass = 0, h->from_helper = h->asked = 0;
        h->extra = 0, h->extra_n = 0, h->extra_auth = 0;
        h->source = 2; /* not the password of the URL, and not GIT_PASSWORD, which names no host */
    } else if (user) h->user = user;
    ag_note(g, "warning: redirected to %s", h->base);
    to = ag_str(g, "%s%s", h->base, end);
    ag_free(u), ag_free(full);
    return to;
}

/* GET, or POST when type is set; asks for credentials when the server wants some. The body is from a file or from memory */
static void request(agit *g, ag_http *h, const char *url, const char *service, const char *type, ag_file *file, const void *body, size_t body_n, int version,
                    void (*feed)(agit *g, void *ctx, const char *p, size_t n), void *ctx) {
    int hops = 0;
    for (;;) {
        call c;
        anet_req q;
        anet_header hs[80];
        const char *s, *got;
        size_t n = 0;
        int rc;
        memset(&c, 0, sizeof c), memset(&q, 0, sizeof q);
        c.g = g, c.h = h, c.feed = feed, c.ctx = ctx, c.file = file;
        if (type) hs[n].name = "Content-Type", hs[n++].value = type;
        hs[n].name = "Accept", hs[n++].value = type ? ag_str(g, "application/x-%s-result", service) : "*/*";
        if (version == 2) hs[n].name = "Git-Protocol", hs[n++].value = "version=2";
        if (h->basic) hs[n].name = "Authorization", hs[n++].value = h->basic;
        for (s = h->extra; s && s < h->extra + h->extra_n && n < AG_COUNT(hs); s += strlen(s) + 1) {
            const char *colon = strchr(s, ':');
            hs[n].name = ag_strndup(g, s, (size_t)(colon - s));
            hs[n++].value = colon + 1 + strspn(colon + 1, " ");
        }
        q.url = url, q.headers = hs, q.n_headers = n, q.ctx = &c;
        q.on_head = on_head, q.on_body = on_body;
        q.timeout_ms = type ? 86400 * 1000 : 120 * 1000;
        if (file) q.method = "POST", q.body_read = body_read, q.body_size = (int64_t)ag_size(g, file);
        else if (type) q.method = "POST", q.body = body, q.body_len = body_n;
        ag_flush(g);
        g->rt->waiting = 1;
        rc = anet_client_do(h->c, &q, &h->resp);
        g->rt->waiting = 0;
        if (c.code) ag_rethrow(g, c.code);
        if (rc) no_answer(g, h, rc);
        if (c.status == 401) {
            anet_resp_free(&h->resp);
            if (next_credentials(g, h)) continue;
            ag_fail(g, AGIT_ERR_AUTH, h->user || h->extra_auth ? "%s://%s does not accept these credentials" : "%s://%s wants a user name and a password", h->scheme, h->host);
        }
        if (!type && (c.status == 301 || c.status == 302 || c.status == 303 || c.status == 307 || c.status == 308)) { /* only the first request may be sent elsewhere */
            if (++hops > 5) ag_fail(g, AGIT_ERR_REMOTE, "%s: too many redirects", h->base);
            url = moved(g, h, url);
            anet_resp_free(&h->resp);
            continue;
        }
        if (c.status != 200) {
            const char *text = ag_safe(g, c.text.n ? c.text.p : "", c.text.n);
            if (strchr(text, '<')) text = ""; /* a web page */
            ag_fail(g, c.status == 403 ? AGIT_ERR_AUTH : c.status == 404 ? AGIT_ERR_NOTFOUND : AGIT_ERR_REMOTE, "%s: %s (HTTP status %d)%s%s", h->base,
                    c.status == 403   ? "access is not allowed"
                    : c.status == 404 ? "there is no such repository, or it is not visible to you"
                                      : "the server refused",
                    c.status, *text ? ": " : "", text);
        }
        approve(g, h);
        got = anet_resp_header(&h->resp, "content-type");
        s = ag_str(g, "application/x-%s-%s", service, type ? "result" : "advertisement");
        if (!got || ag_icmpn(got, s, strlen(s))) ag_fail(g, AGIT_ERR_REMOTE, "%s: there is no Git repository that speaks the smart protocol", h->base);
        anet_resp_free(&h->resp);
        return;
    }
}

static void to_buf(agit *g, void *ctx, const char *p, size_t n) {
    ag_buf *b = (ag_buf *)ctx;
    if (b->n + n > ANSWER_MAX) ag_fail(g, AGIT_ERR_LIMIT, "the server's answer is too long");
    ag_put(g, b, p, n);
}
static void to_fetch(agit *g, void *ctx, const char *p, size_t n) { ag_fetch_data(g, (ag_fetch_in *)ctx, p, n); }

/* ------------------------------------------------------------------ refs */

void ag_http_refs(agit *g, ag_remote *r) {
    ag_http *h = r->http;
    const char *service = r->push ? "git-receive-pack" : "git-upload-pack", *format;
    ag_buf b = {0}, q = {0};
    request(g, h, ag_str(g, "%s/info/refs?service=%s", h->base, service), service, 0, 0, 0, 0, r->push ? 0 : 2, to_buf, &b);
    h->version = ag_advert(g, r, ag_cstr(g, &b), b.n, service, &h->caps);
    format = ag_cap(h->caps, "object-format");
    if (format && strncmp(format, "=sha1 ", 6)) ag_fail(g, AGIT_ERR_UNSUPPORTED, "%s: a repository with other hashes than SHA-1", h->base);
    if (h->version != 2) return;
    if (!ag_cap(h->caps, "ls-refs") || !ag_cap(h->caps, "fetch")) ag_fail(g, AGIT_ERR_REMOTE, "%s: the server cannot list its refs", h->base);
    ag_pkt_put(g, &q, "command=ls-refs\n"), ag_pkt_put(g, &q, AGENT);
    if (format) ag_pkt_put(g, &q, "object-format=sha1");
    ag_puts(g, &q, "0001");
    ag_pkt_put(g, &q, "peel\n"), ag_pkt_put(g, &q, "symrefs\n");
    if (strstr(h->caps, "unborn")) ag_pkt_put(g, &q, "unborn\n");
    if (!r->all) ag_pkt_put(g, &q, "ref-prefix HEAD\n"), ag_pkt_put(g, &q, "ref-prefix refs/heads/\n"), ag_pkt_put(g, &q, "ref-prefix refs/tags/\n");
    ag_puts(g, &q, "0000");
    b.n = 0;
    request(g, h, ag_str(g, "%s/git-upload-pack", h->base), service, "application/x-git-upload-pack-request", 0, q.p, q.n, 2, to_buf, &b);
    ag_ls_refs(g, r, ag_cstr(g, &b), b.n);
    ag_free(b.p), ag_free(q.p);
}

/* ------------------------------------------------------------------ fetch */

/* commits that we have, the likely common ones first, then the newest */
typedef struct haves {
    ag_queue q;
    agit_oid *a;
    size_t n, cap;
} haves;

static void add_have(agit *g, haves *h, ag_map *seen, const agit_oid *id) {
    uint32_t *v = ag_map_at(g, seen, id, 1);
    if (*v) return;
    *v = 1;
    AG_ROOM(g, h->a, h->n, h->cap, agit_oid);
    h->a[h->n++] = *id;
}

static void find_haves(agit *g, const ag_remote *r, haves *h, size_t most) {
    ag_map seen, in;
    size_t n = 0, i;
    ag_ref_ent *a = ag_refs(g, "refs/", &n);
    agit_oid id;
    ag_cm *c;
    memset(&seen, 0, sizeof seen), memset(&in, 0, sizeof in);
    for (i = 0; i < r->n_refs && h->n < most; i++) {
        uint64_t size;
        if (ag_header(g, &r->refs[i].id, &size) == AGIT_COMMIT && ag_cm_parse(g, ag_cm_get(g, &r->refs[i].id))) add_have(g, h, &seen, &r->refs[i].id);
    }
    for (i = 0; i <= n; i++) {
        if (i < n ? !ag_peel(g, &a[i].id, AGIT_COMMIT, &id) : !ag_ref(g, "HEAD", &id, 0)) continue;
        c = ag_cm_get(g, &id);
        if (*ag_map_at(g, &in, &id, 1) || !ag_cm_parse(g, c)) continue;
        *ag_map_at(g, &in, &id, 1) = 1;
        ag_q_push(g, &h->q, c);
    }
    while (h->n < most && (c = ag_q_pop(&h->q)) != 0) {
        add_have(g, h, &seen, &c->id);
        for (i = 0; i < c->n_parents; i++) {
            uint32_t *v = ag_map_at(g, &in, &c->parents[i]->id, 1);
            if (*v || !ag_cm_parse(g, c->parents[i])) continue;
            *v = 1;
            ag_q_push(g, &h->q, c->parents[i]);
        }
    }
}

void ag_http_fetch(agit *g, ag_remote *r, const agit_oid *want, size_t n, int depth, int tags) {
    ag_http *h = r->http;
    haves have;
    size_t from = 0, i, common = 0, cap_common = 0, batch = 32;
    agit_oid *known = 0;
    int done = 0;
    const int v2 = h->version == 2;
    ag_shallow_load(g);
    memset(&have, 0, sizeof have);
    find_haves(g, r, &have, v2 ? 4096 : 1024);
    if (depth && !(v2 ? strstr(h->caps, "shallow") : ag_cap(h->caps, "shallow"))) ag_fail(g, AGIT_ERR_REMOTE, "%s: the server cannot make shallow clones", h->base);
    for (;;) {
        ag_fetch_in in;
        ag_buf q = {0};
        size_t end = v2 ? AG_MIN(from + batch, have.n) : have.n;
        memset(&in, 0, sizeof in);
        in.v2 = v2, in.want_shallow = depth > 0;
        done = !v2 || end == have.n;
        if (v2) {
            ag_pkt_put(g, &q, "command=fetch"), ag_pkt_put(g, &q, AGENT);
            if (ag_cap(h->caps, "object-format")) ag_pkt_put(g, &q, "object-format=sha1");
            ag_puts(g, &q, "0001");
            ag_pkt_put(g, &q, "thin-pack"), ag_pkt_put(g, &q, "ofs-delta");
            if (tags) ag_pkt_put(g, &q, "include-tag");
            if (g->rt->quiet || g->rt->json) ag_pkt_put(g, &q, "no-progress");
        }
        for (i = 0; i < n; i++) {
            if (v2 || i) {
                ag_pkt_put(g, &q, "want %H\n", &want[i]);
                continue;
            }
            ag_pkt_put(g, &q, "want %H%s%s%s%s%s%s " AGENT "\n", &want[i], ag_cap(h->caps, "multi_ack_detailed") ? " multi_ack_detailed" : "",
                       ag_cap(h->caps, "side-band-64k") ? " side-band-64k" : ag_cap(h->caps, "side-band") ? " side-band" : "", ag_cap(h->caps, "thin-pack") ? " thin-pack" : "",
                       ag_cap(h->caps, "ofs-delta") ? " ofs-delta" : "", tags && ag_cap(h->caps, "include-tag") ? " include-tag" : "",
                       (g->rt->quiet || g->rt->json) && ag_cap(h->caps, "no-progress") ? " no-progress" : "");
        }
        for (i = 0; i < g->shallow->n; i++) ag_pkt_put(g, &q, "shallow %H\n", &g->shallow->a[i]);
        if (depth) ag_pkt_put(g, &q, "deepen %d\n", depth);
        if (!v2) ag_puts(g, &q, "0000");
        for (i = 0; i < common; i++) ag_pkt_put(g, &q, "have %H\n", &known[i]);
        for (i = from; i < end; i++) ag_pkt_put(g, &q, "have %H\n", &have.a[i]);
        if (done) ag_pkt_put(g, &q, "done\n");
        if (v2) ag_puts(g, &q, "0000");
        request(g, h, ag_str(g, "%s/git-upload-pack", h->base), "git-upload-pack", "application/x-git-upload-pack-request", 0, q.p, q.n, h->version, to_fetch, &in);
        ag_free(q.p);
        if (in.began) {
            ag_fetch_done(g, &in);
            return;
        }
        if (done) ag_fail(g, AGIT_ERR_CORRUPT, "the server sent no pack");
        for (i = 0; i < in.n_common; i++) {
            AG_ROOM(g, known, common, cap_common, agit_oid);
            known[common++] = in.common[i];
        }
        from = end;
        batch = AG_MIN(batch * 2, 1024);
        if (in.ready || (!in.acks && from >= 512)) from = have.n; /* enough, or nothing in common: the next one is the last */
    }
}

/* ------------------------------------------------------------------ push */

static void to_file(agit *g, void *ctx, const void *p, size_t n) { ag_write(g, (ag_file *)ctx, p, n); }

void ag_http_push(agit *g, ag_remote *r, ag_pushed *p, size_t n, ag_wants *w) {
    ag_http *h = r->http;
    ag_file *f = ag_temp(g, g->common, "tmp_push_");
    ag_buf q = {0}, answer = {0};
    const int band = ag_cap(h->caps, "side-band-64k") != 0;
    size_t i;
    int first = 1, objects = 0;
    agit_oid sum;
    char *name;
    if (!ag_cap(h->caps, "report-status")) ag_fail(g, AGIT_ERR_REMOTE, "%s: the server does not report what becomes of a push", h->base);
    ag_shallow_load(g);
    for (i = 0; i < g->shallow->n; i++) ag_pkt_put(g, &q, "shallow %H\n", &g->shallow->a[i]);
    for (i = 0; i < n; i++) {
        if (p[i].skip || p[i].error) continue;
        if (ag_oid_zero(&p[i].id) && !ag_cap(h->caps, "delete-refs")) ag_fail(g, AGIT_ERR_REMOTE, "%s: the server does not let refs be deleted", h->base);
        objects |= !ag_oid_zero(&p[i].id);
        if (first) ag_pkt_put(g, &q, "%H %H %s%c report-status%s " AGENT "\n", &p[i].old, &p[i].id, p[i].ref, 0, band ? " side-band-64k" : "");
        else ag_pkt_put(g, &q, "%H %H %s\n", &p[i].old, &p[i].id, p[i].ref);
        first = 0;
    }
    ag_puts(g, &q, "0000");
    ag_write(g, f, q.p, q.n);
    if (objects) ag_pack_objects(g, w, 1, to_file, f, &sum);
    request(g, h, ag_str(g, "%s/git-receive-pack", h->base), "git-receive-pack", "application/x-git-receive-pack-request", f, 0, 0, 0, to_buf, &answer);
    name = ag_strdup(g, f->path);
    ag_close(f);
    ag_unlink(g, name);
    ag_push_report(g, ag_cstr(g, &answer), answer.n, band, p, n);
    ag_free(answer.p), ag_free(q.p);
}

#else
typedef int ag_no_http; /* a file must not be empty */
#endif
