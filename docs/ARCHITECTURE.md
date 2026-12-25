# The inside of acuens/git

23 sources in C99, about 15,000 lines, and three libraries of the same family: acuens/pack for Deflate, acuens/net for
HTTP, acuens/tls below it.

```
agit_cli.c      main: arguments, terminal, signals
agit_cmd.c      agit_run: options, the table of commands, errors; branch, tag, config, rev-parse, ls-files, cat-file, hash-object, init
agit_tree.c     status add rm mv commit checkout switch restore reset        agit_log.c   log show diff
agit_sync.c     clone fetch pull push ls-remote remote                       agit_gc.c    fsck gc
agit_tar.c      archive                                                      agit_self.c  --selftest
agit_work.c     working tree against index against trees; checkout           agit_diff.c  Myers, patches, --stat, renames
agit_index.c    .git/index                                                   agit_ignore.c  patterns, .gitignore, .gitattributes, paths
agit_rev.c      revisions, walks, reachability                               agit_ref.c   refs, packed-refs, reflogs
agit_obj.c      trees, commits, tags, names that are safe                    agit_cfg.c   the configuration
agit_odb.c      the object database, loose objects                           agit_pack.c  packs, deltas, .idx
agit_http.c     smart HTTP, credentials, redirects                           agit_pkt.c   packets and answers of a server, no connection
agit_repo.c     finding and opening repositories, the functions of the header
agit_util.c     memory, failures, text, JSON, dates                          agit_hash.c  SHA-1
agit_os.c       every system call
```

`agit_internal.h` declares what they share. `agit_dep.h` is put in front of the dependencies' sources when they are
compiled into the program.

## Failing

Nearly every function can fail, and hardly any returns a code. `ag_fail(g, code, "...")` jumps to the nearest
`ag_try`, which gives back every block of memory that was made since, closes the files, removes the temporary ones and
the locks, and returns the code. So a function reads like its purpose, and there is no path on which something is
forgotten. The rules that come with it:

- A block belongs to the running call. `ag_keep` makes it survive (the repository's caches); a function given to
  `ag_zalloc_drop` runs when it is freed.
- What was there before `ag_try` may only be changed so that it is right at every point where a failure is possible. A
  table that grows inside takes the place of the old one in the chain of blocks (`ag_instead`), so it lives as long.
- `fsck` puts an `ag_try` around each object: what is damaged is written down, the rest is still looked at.

The tests make every allocation and every write fail in turn (`AGIT_TEST`, `ag_test_fail_at`), and look for blocks,
locks and half files afterwards.

## Files

A ref, the index and the configuration are written to `NAME.lock`, made with "must not exist", and renamed. An object
goes to a temporary file in the same directory first; when it is there already nothing happens. Packs and refs are
synchronized to the disk before the rename; loose objects and the index are not, as with git's defaults. Nothing is
named before it is there: objects come before the ref or the index that names them, so whatever is interrupted leaves
a repository that is right, at worst with objects nobody needs.

`^C` and the other signals: while a command waits for a server, the handler removes locks and temporary files itself
and ends the program; otherwise it asks the command to stop (`agit_cancel`), which then cleans up like after any
failure. A clone removes what it has made.

## Objects and packs

A loose object is believed when its length is the one it states, nothing follows it, and its SHA-1 is its name. Of a
pack nothing is believed: the table of 256 counts must rise, offsets must lie in the file, a chain of deltas has at
most 128 links and each goes to an earlier offset or a name that is not yet in the chain, both lengths of a delta and
each of its copies are checked. Inflating stops at the stated size, and that is at most 256 MiB. Reading follows a
chain in a loop, not by recursion, with a small cache of bases.

A pack that comes in is written to a temporary file while it is read; then the deltas are resolved, bases that a thin
pack leaves out are added at its end, header and checksum are made anew, and `.idx` is written. Only a pack whose
every object has a name gets its real name. For sending and `gc`, objects are sorted by type, name and size; each is
compared with ten neighbors, and deltas are offsets. `gc` reads the index of every pack before it takes one away; when
one cannot be read, nothing is removed. Deltas of an existing pack are taken over as they are.

## Names

`ag_name_ok` decides which names may come from a tree or an index into the working tree, on every system: no `.` or
`..`, no slash, no backslash unless `core.protectNTFS` is false on Linux, no `.git` in any case, with trailing dots or
spaces, as `GIT~1`, as a stream (`.git::$INDEX_ALLOCATION`) or with characters that HFS+ ignores; on Windows also no
device names, colons, control characters or trailing dots. `agit_check_path` and the prefix of `archive`, which know
no system, keep to all of these rules. Before a file is written, each directory above it must be a real one: a link is
never followed (`reachable`). Nor is one inside of `.git/`, to read, to write or to remove: `ag_own` makes the path of
what has a name of its own there, and fails when a part of it is a link. When a repository is opened, `no_link` asks the
same of the way to it, from the first `.git` on, and of what `commondir` names.

## Index and working tree

Versions 2, 3 and 4 are read, 2 and 3 written. Size and times decide whether a file is looked into; a file as young as
the index is always read ("racy git"), and before the index is written such entries are checked or marked. On Windows
the executable bit comes from the index (`core.filemode=false`).

Every command that changes the working tree first makes a plan: tree against index against files, entry by entry. If a
change of yours would be lost, nothing is done. Then files are removed, then written, then the index is replaced.

## Differences

Myers' algorithm in linear space, with a limit on the work for one step; beyond 262,144 lines, or when the texts have
little in common, it is linear and no longer the shortest. Groups of lines are then moved as git moves them, so that
patches are the same byte for byte in nearly every case.

## Servers

`agit_pkt.c` takes answers apart and knows no connection, so tests and the fuzzer feed it directly. `agit_http.c` asks
for protocol version 2 and takes version 1 when that is the answer. Requests go through acuens/net: HTTP/2 or 1.1, TLS
1.3, proxies. Redirects are followed here, at most five and only for the first request. A place is scheme, host and
port: on the way to another one user, password, `GIT_PASSWORD` and extra headers are dropped, and which helpers may be
asked is found out anew (`settle`). What a server says is cleaned of control characters before it is shown.
Repositories on this machine are opened as a second `agit` that shares the runtime of the first (`ag_repo_other`:
closed with the memory of the command, however that ends), and objects are copied by the same reachability walk. A
repository is put together aside and takes its place in the `agit` only when all of it is there (`ag_repo_open`).

Credentials live in memory for one command. A helper comes from the configuration of the system or the user only and
is started by `/bin/sh`, on Windows by the `sh.exe` of an absolute directory in `PATH`, never one of the current
directory.

## Without the network

`-DAGIT_NO_NET` leaves out `agit_http.c`, `agit_sync.c` and the parts that serve them. What remains links
`libacuens_pack.a` alone.

## Size

The program is compiled for size with link-time optimization, dependencies included; the static library with the same
flags but as ordinary objects. Each of the flags (`size_flags` in `build.sh`) was measured. The gates are in
`build.sh`, `test/audit.py` and `AGENTS.md`.

## Tests

| | |
| --- | --- |
| `test/test_git.c` | the library from inside: known answers, damaged data, limits, every allocation and write failing |
| `test/embed_test.c` | the public header and the archives, as a stranger would use them |
| `test/cli_test.py` | the program from outside: arguments, JSON, locks, hostile servers, TLS |
| `test/interop_parity.py` | the same work done by git and by acuens-git, compared; random histories; HTTP through `git http-backend` |
| `test/fuzz_entry.c` | `ac_fuzz_target` for a coverage-guided fuzzer: 15 kinds of input, failing allocations included |
| `test/audit.py` | size, imports, symbols, sources, dependencies, workflows, privacy |
