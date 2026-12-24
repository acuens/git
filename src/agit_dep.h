/*
 * agit_dep.h - put in front (-include) of the sources of acuens/pack, acuens/tls and acuens/net that
 * build.sh compiles from build/_deps. They are used as they are; their loose ends are tied here:
 *
 *   memory    from ag_sys_malloc and its like, so that tests can make every allocation fail
 *   entropy   acuens/tls would link bcrypt.dll for it; ag_sys_random asks advapi32.dll, loaded from System32
 *   Zstandard no Git object or stream is packed with it
 *   size      small tables for CRC-32, and nothing is inlined at any price
 *   SSE       the HTTP client can parse event streams; no Git server sends any, so that part stays out
 */
#ifndef AGIT_DEP_H
#define AGIT_DEP_H

#if defined(__APPLE__) /* what their atls_os.c and anet_os.c ask for themselves, too late after the header below */
#define _DARWIN_C_SOURCE 1
#elif !defined(_WIN32) && defined(AGIT_DEP_NET)
#define _XOPEN_SOURCE 700
#elif !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdlib.h>

void *ag_sys_malloc(size_t n);
void *ag_sys_realloc(void *p, size_t n);
void ag_sys_free(void *p);
#define malloc ag_sys_malloc
#define free ag_sys_free
#define apk_sys_malloc ag_sys_malloc
#define apk_sys_realloc ag_sys_realloc
#define apk_sys_free ag_sys_free

#if defined(AGIT_DEP_SMALL) /* the tables for CRC-32 that the library has where size counts */
#define __wasm__ 1
#if defined(AGIT_NO_NET) /* and none at all in the smallest program: agit_hash.c has one of 64 bytes */
#define apack_crc32 apk_crc32_large
#endif
#endif
#define always_inline /* left to the compiler */

#if defined(AGIT_DEP_PACK)
#include "acuens_pack.h"
#define apack_zstd_enc_run(e, in, n, used, out, cap, made, last) ((void)(e), (void)(last), APACK_ERR_UNSUPPORTED)
#define apack_zstd_dec_run(d, in, n, used, out, cap, made, last) ((void)(d), (void)(last), APACK_ERR_UNSUPPORTED)
#define apack_zstd_enc_free(e) ((void)(e))
#define apack_zstd_dec_free(d) ((void)(d))
#endif

#if defined(_WIN32) && defined(AGIT_DEP_TLS)
#define BCryptGenRandom ag_sys_random /* bcrypt.h then declares it by this name */
#endif

#if defined(AGIT_DEP_NET)
#include "acuens_net.h"
#define anet_sse_new(out, max, fn, ctx) ((void)(out), (void)(fn), ANET_ERR_UNSUPPORTED)
#define anet_sse_feed(p, d, n) ((void)(p), (void)(d), ANET_ERR_UNSUPPORTED)
#define anet_sse_free(p) ((void)(p))
#endif

#endif
