# Acuens / git

[中文](README_CN.md)

A Git client in one file of about 430 KB, for Windows and Linux. Pure C99 from scratch: no OpenSSL, no libcurl, no
zlib, no MSYS2 or Cygwin DLL, nothing to install. It reads and writes the same repositories as git, so both can work
on one in turn, and talks to GitHub and other servers over HTTPS with its own TLS 1.3. The same thing is a static
library (`libacuens_git.a`) with one header.

* **The commands of a working day**, 29 of them, with the options and the output of git: `init`, `clone`, `status`,
  `add`, `rm`, `mv`, `commit`, `log`, `show`, `diff`, `branch`, `checkout`, `switch`, `restore`, `reset`, `tag`,
  `remote`, `ls-remote`, `fetch`, `pull`, `push`, `archive`, `rev-parse`, `ls-files`, `cat-file`, `hash-object`,
  `config`, `fsck` and `gc`.
* **For agents and programs**: `--json` on every command, one line, also for failures.
* **Secrets leave no trace**: a token from the environment, the URL or a helper goes to the server that asked for it
  and nowhere else: not into a file, a message, a log or the store of the system.
* **Repositories from strangers**: names such as `.git`, `GIT~1` or `../x` in any spelling, links that lead out of the
  working tree, packs that inflate to gigabytes or refer to themselves are refused; hooks, filters and commands that a
  repository configures are never run.
* **Windows as it is**: long paths, UTF-8 names, `C:\x`, `C:/x` and `/c/x` alike; line ends and the executable bit
  stay what the repository says.

It is checked against git itself, both ways: what one writes the other reads, compares and passes through `git fsck
--full --strict` without a word, with git 2.43, 2.47 and 2.56.

## Install

Take the file for your system from the [releases](https://github.com/acuens/git/releases), check it against
`SHA256SUMS.txt`, and run it. Windows 10 or newer on x86-64 needs KERNEL32, WS2_32 and the UCRT, Linux glibc 2.34 or
newer. macOS builds from source.

## Use

```sh
acuens-git clone https://github.com/acuens/git.git
acuens-git switch -c topic
acuens-git add -A && acuens-git commit -m "words"
acuens-git push -u origin topic
acuens-git log --oneline -n 10
acuens-git status --json            # {"schema":"acuens-git/1","command":"status","ok":true,"branch":"topic",...}
acuens-git --help                   # every command and its options
acuens-git --selftest
```

The exit status is 0, 1 for a failure (and for a difference with `diff --exit-code`) and 2 for bad arguments. git
itself often says 128.

**Signing in.** Nothing is sent before the server asks. Then it is tried in this order: user and password in the URL;
a header given with `-c http.extraHeader="Authorization: ..."`; `GIT_USERNAME` and `GIT_PASSWORD`; `GH_TOKEN`, for
github.com only; `credential.helper`, from your own configuration but not from that of the repository; a question on
the terminal (not with `--json` or `GIT_TERMINAL_PROMPT=0`). This program stores none of them. User and password in
the URL of `clone`, `push -u`, `remote add` or `remote set-url` are left out of `.git/config`, and a server that
redirects to another place gives away none of what was meant for it.

```sh
GH_TOKEN=... acuens-git push origin main
```

**TLS** is 1.3, with X25519MLKEM768 first, and always checked: the roots are those of the system, `SSL_CERT_FILE`,
`GIT_SSL_CAINFO` or `http.sslCAInfo` add some, and nothing turns the check off, `http.sslVerify=false` included.
Proxies come from `http.proxy`, `HTTPS_PROXY`, `HTTP_PROXY`, `ALL_PROXY` and `NO_PROXY`.

## What it does not do

| | |
| --- | --- |
| Merging | `pull` only moves forward. There is no `merge`, `rebase`, `cherry-pick` or `stash`. An unfinished merge of git's is shown and can be committed |
| Transports | HTTP, HTTPS and paths (`file://` too). No SSH, no `git://` |
| Repositories | SHA-1 names. No submodules (they are shown, not fetched), LFS, partial clones, reftable |
| Programs that git would start | no hooks (`commit` says so when there are some), filters, pager, editor (`commit` needs `-m` or `-F`), signatures |
| TLS 1.2 | servers must speak 1.3 |

`log` has no `--graph` or `--follow`; `--grep`, `--author` and `:/text` look for the text itself, not a pattern. The
details are in [`skills/acuens-git/SKILL.md`](skills/acuens-git/SKILL.md), the inside in
[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md).

## In C

```c
#include "acuens_git.h"

static int show(void *ctx, int fd, const void *p, size_t n) {
    (void)ctx;
    return fwrite(p, 1, n, fd == 1 ? stdout : stderr) != n;
}

agit *g;
agit_oid head;
const char *const args[] = {"log", "-n", "5", "--json"};
if (!agit_new(&g)) {
    agit_set_output(g, show, NULL);
    if (agit_open(g, "path/to/work")) fprintf(stderr, "%s\n", agit_error(g));
    else if (!agit_rev_parse(g, "HEAD", &head)) agit_run(g, 4, args); /* any command, to a function of yours */
    agit_free(g);
}
```

There are functions for objects, refs, revisions, packs, the configuration and differences as well. No global state,
no `exit()`; one `agit` for each thread, `agit_cancel` from any. Link `libacuens_git.a libacuens_net.a libacuens_tls.a
libacuens_pack.a`, and `-lws2_32 -lcrypt32` on Windows.

With `-DAGIT_NO_NET` everything works but `clone`, `remote`, `ls-remote`, `fetch`, `pull` and `push`: about 240 KB, no
socket, no TLS, only `libacuens_pack.a`. The program built so is `acuens-git-nonet`.

## Build and check

`./build.sh` builds, tests and audits; it needs GCC or Clang (MinGW-w64 on Windows), Python 3.8 and git. The three
dependencies, [acuens/pack](https://github.com/acuens/pack) (Deflate), [acuens/tls](https://github.com/acuens/tls) and
[acuens/net](https://github.com/acuens/net) (HTTP), are pinned file by file in `deps.lock` and fetched and checked by
`./build.sh deps`, or taken from `ACUENS_PACK_DIR`, `ACUENS_TLS_DIR` and `ACUENS_NET_DIR`.

The tests: known answers, damaged and hostile objects, packs, indexes and servers, every allocation and every write
failing in turn, ASan, UBSan and LSan, the contract of the command line, GCC against Clang byte for byte,
coverage-guided fuzzing, and thousands of comparisons with git, over HTTP too. The audit: size, imports, symbols,
sources, dependencies, workflows, privacy, ARM64. MIT License.
