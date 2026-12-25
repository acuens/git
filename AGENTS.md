# AGENTS.md: working on acuens/git

acuens/git is a Git client in pure C99: `libacuens_git.a`, `include/acuens_git.h`, the program `acuens-git`. Using it
rather than changing it? Read `skills/acuens-git/SKILL.md`. How it is made: `docs/ARCHITECTURE.md`.

## Hard rules

- **git is the reference.** Files, protocol and output are git's; a difference is a bug, or it stands in SKILL.md. New
  behavior gets a comparison in `test/interop_parity.py`; what one side writes must pass `git fsck --full --strict`.
- **Nothing added**: no third-party code, no libm. The public header needs `<stddef.h>` and `<stdint.h>`. Includes are
  listed in `ALLOWED` in `test/audit.py`. acuens/pack, acuens/tls and acuens/net are pinned in `deps.lock` and never
  copied in.
- **System calls live in `src/agit_os.c`**, HTTP in `src/agit_http.c`. `-DAGIT_NO_NET` must always build.
- **Memory** comes from `ag_alloc` and belongs to the running call; a failure is `ag_fail`, which never returns and
  frees everything newer than the `ag_try` above it. Something that must survive a failure needs `ag_keep`; anything
  else than memory a drop function.
- **No number from a file or a server is used unchecked**: `AGIT_ERR_CORRUPT`, `AGIT_ERR_LIMIT`, `AGIT_ERR_SECURITY`.
  Limits stand in the header and `test/invariants.json`. Nothing that a repository configures is executed.
- **Files are replaced, not changed**: `NAME.lock` or a temporary file, then a rename. A failure and `^C` leave
  nothing behind.
- **Secrets** go to the server that asked and nowhere else: no file, no message, no JSON. Text from a server is shown
  through `ag_safe`.
- **Names**: public `agit_`/`AGIT_`, internal `ag_`/`AG_`, short enumerators too; no state outside an `agit`.
- **Zero warnings**: `-std=c99 -O2 -Wall -Wextra -Wpedantic -Wc++-compat -Werror`, GCC and Clang, also for
  `aarch64-w64-mingw32`.
- **Size gates** in bytes, for the program: 460000 (Windows GCC), 485000 (Windows Clang), 450000 (Linux GCC), 470000
  (Linux Clang), 490000 (macOS); without the network 240000 (Linux GCC), 270000 (others). `test/audit.py` and
  `build.sh` have the same numbers.
- **Contract**: exit 0, 1, 2; with `--json` one line on standard output. Its members are listed in `test/cli_test.py`
  (`SHAPES`) and SKILL.md.
- ASCII sources, LF, no spaces at line ends, `build.sh` runs in Bash 3.2. No private data in files, commits or
  remotes.

## Commands

```sh
./build.sh                 # deps, build, test, audit: before every commit
./build.sh test unit       # also: sanitize, cli, interop
./build.sh audit source    # also: binaries, workflows, privacy, deps, arm64
./build.sh fuzz DRIVER.c 60
```
