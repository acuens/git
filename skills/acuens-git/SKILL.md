---
name: acuens-git
description: Work with Git repositories through acuens-git, a Git client in one file without OpenSSL, libcurl or MSYS2 DLLs, from the command line, as JSON, or from C. Use it to look at a repository (status, log, diff, show, branch, tag, rev-parse, ls-files, cat-file) and get one line of JSON instead of text to parse; to add, commit, switch, restore, reset and tag; to clone, fetch, pull and push over HTTPS or to a path with a token from the environment that is never written to a file or a log; to make archives, check a repository with fsck or pack it with gc; and to embed the same in a C program.
---

# Git with acuens-git

One program, `acuens-git`; `acuens-git-nonet` (built with `-DAGIT_NO_NET`) is the same without `clone`, `remote`,
`ls-remote`, `fetch`, `pull` and `push`. Commands, options and plain output are those of git, and both can work on one
repository in turn.

```sh
acuens-git status --json
acuens-git -C path/to/work log -n 20 --json main..topic -- src
acuens-git diff --json -p HEAD~1 HEAD
acuens-git add -A && acuens-git commit --json -m "words"
acuens-git switch -c topic && acuens-git push --json -u origin topic
acuens-git clone --json --depth 1 https://github.com/acuens/git.git work
acuens-git <command> --help         # its options
```

Exit status: 0 done, 1 failed (or a difference with `diff --exit-code`), 2 bad arguments. git says 128 or 129 where
this says 1 or 2.

## Credentials without a trace

Give the token in the environment of that one command. It is sent only after the server has asked, only to that host,
and is written nowhere: not to `.git/config`, a message, the JSON, a log or the credential store of the system.

```sh
GH_TOKEN="$TOKEN" acuens-git push --json origin main                                   # github.com over https only
GIT_USERNAME=me GIT_PASSWORD="$TOKEN" acuens-git fetch --json                            # any server
acuens-git -c "http.extraHeader=Authorization: Basic $BASE64" push origin main           # as with git; seen in the list of processes
```

The order: user and password in the URL, a header with `Authorization`, `GIT_USERNAME` and `GIT_PASSWORD`, `GH_TOKEN`,
`credential.helper` (of the system's or the user's configuration, never of the repository's; on Windows it needs
`sh.exe` on the `PATH`), the terminal. With `--json` nobody is asked, the command fails with -13; elsewhere in scripts
set `GIT_TERMINAL_PROMPT=0`. `clone`, `push -u`, `remote add` and `remote set-url` leave the user name and the
password of a URL out of `.git/config`; only `config` writes what it is told. After a redirect to another host, port
or scheme nothing goes along that was meant for the first one: not the password of the URL, not `GIT_PASSWORD`, no
header and no helper that is set for the first URL (`credential.<url>.helper`); a helper that is set for the new one,
or for all, is asked about the new one. A redirect from https to http is refused.

Certificates are always checked and TLS is 1.3; `http.sslVerify=false` and `GIT_SSL_NO_VERIFY` do nothing. For a
private authority set `SSL_CERT_FILE`, `GIT_SSL_CAINFO` or `http.sslCAInfo`. Proxies: `http.proxy`, `HTTPS_PROXY`,
`HTTP_PROXY`, `ALL_PROXY`, `NO_PROXY`.

## --json

It may stand anywhere before `--`. Standard output is exactly one line, an object that begins with
`"schema":"acuens-git/1","command":"...","ok":true`; progress, warnings and what the server says are on standard
error. On a failure `ok` is false and there is `"error":{"code":-8,"name":"not found","message":"..."}`. Decide by
`code`, not by the message:

| | | | |
| --- | --- | --- | --- |
| -1 failed | -2 bad argument | -3 out of memory | -4 damaged data |
| -5 over a limit | -6 unsafe name or path | -7 reading or writing failed | -8 not found |
| -9 exists already | -10 conflict: a lock, changes that would be lost, no fast-forward | -11 not supported | -12 connection, TLS or HTTP |
| -13 credentials | -14 the server refused | -15 interrupted | |

In the lists below `?` marks a member that can be missing, `|null` one that can be null. ID is 40 hexadecimal digits,
PERSON `{name, email, date}` with a date like `2026-01-31T12:00:00+01:00`, name and email empty when the object has
none. Bytes that are not UTF-8 become U+FFFD.

| Command | Members |
| --- | --- |
| `status` | `branch` \|null (detached), `commit` \|null (none yet), `upstream` \|null, `ahead`?, `behind`?, `merging`, `clean`, `staged` and `unstaged`: `[{status, path}]` with status A, M, D or T, `unmerged`: `[{status, path}]`, `untracked` and `ignored` (with `--ignored`): `[path]` |
| `log` | `commits`: `[{commit, tree, parents, author, committer, refs, subject, body, files?, patch?}]`; `files` with `--stat` or `--name-status`, `patch` with `-p` |
| `show` | `objects`: commits as in `log`, or `{type, id, size}`, or tags `{tag, id, object, tagger?, message}` |
| `diff` | `files`: `[{status, path, old_mode?, mode?, added?, deleted?, binary?, old_size?, size?}]`, `patch`? with `-p` |
| `branch` | `current` \|null, `branches`: `[{name, ref, commit, current, remote, upstream?, ahead?, behind?, symref?, subject}]`; `--show-current`: `current`; made or renamed: `name`; `-d`: `deleted`: `[{name, was}]` |
| `tag` | `tags`: `[{name, id, type, commit, subject, date}]`; made: `name, id, type, was?`; `-d`: `deleted`: `[{name, was}]` |
| `remote` | `remotes`: `[{name, fetch, push}]`; `get-url`, `set-url`: `name, url`; others: `name` |
| `rev-parse` | `results`: `[{arg, value}]` in the order of the arguments; `value` is text, or true or false |
| `ls-remote` | `url`, `refs`: `[{ref, id, symref?, peeled?}]` |
| `fetch` | `remotes`: `[{remote, updates: [{ref, remote_ref, old, new, result}]}]`; result `new`, `fast-forward`, `forced`, `tag`, `deleted`, `rejected` |
| `pull` | `result` `up-to-date` and `commit`; or `fast-forward` or `new` with `old`, `commit` |
| `push` | `remote`, `refs`: `[{ref, old, new, result, error?}]`; result `new`, `fast-forward`, `forced`, `deleted`, `up-to-date`, `rejected` |
| `clone` | `path`, `branch` \|null, `commit` \|null |
| `init` | `git_dir`, `bare`, `reinitialized`, `branch` |
| `add` | `added`, `removed`, `ignored`: `[path]` |
| `rm`, `mv` | `removed`: `[path]`; `moved`: `[{from, to}]` |
| `commit` | `commit`, `tree`, `branch` \|null, `parents`, `subject`, `files`, `insertions`, `deletions` |
| `checkout`, `switch` | `branch` \|null, `commit` \|null; with paths `updated` (how many) |
| `restore` | `updated` |
| `reset` | `mode` (`soft`, `mixed`, `hard`, `paths`), `commit`, `unstaged`: `[{status, path}]` |
| `ls-files` | `files`: `[{path, mode?, id?, stage?, state}]` |
| `cat-file` | `-e`: `exists`; `-t`, `-s`: `id, type, size`; `-p`: also `binary` and `content` (null when it is binary), or for a tree `entries`: `[{mode, type, id, name}]` |
| `hash-object` | `objects`: `[{path, id}]`, path null for `--stdin` |
| `config` | `--list`: `entries`: `[{key, value}]`; `--get`: `key, value`; `--get-all`: `key, values`; a change: `key, changed` |
| `archive` | with `-o` only: `output, format, files, size` |
| `fsck` | `errors`: `[{id\|null, message}]`, `dangling`: `[{id, type}]`, `objects`, `clean`; exit status 1 when it is not clean |
| `gc` | `needed`; when something was done `packed, pruned, unreachable_kept, loose_removed, packs_removed` |

`push --json` with a ref that was refused has `ok` true, that ref `rejected` with an `error`, and exit status 1.

## Where it differs from git

- `pull` moves forward or fails; no `merge`, `rebase`, `cherry-pick`, `stash`, `blame`, `bisect`, `clean`, `describe`,
  `worktree`. A merge that git has begun is shown, and committed after `add`.
- `commit` needs `-m` or `-F`; with `commit.gpgsign` or `tag.gpgsign` it refuses (`-c commit.gpgsign=false`). Hooks
  are not run; it says so when there are some.
- Files with a `filter` or `working-tree-encoding` attribute (LFS among them) cannot be added, and are checked out as
  they are stored.
- `log` and `show` take formats with git's placeholders, `--grep`, `--author` (the text itself, no pattern),
  `--since`, `--until`; no `--graph`, `--follow`, `-S`, `-G`. A merge is shown without a patch.
- `status --porcelain` is version 1. Submodules are shown as entries, never fetched or updated.
- Remotes are `http://`, `https://`, `file://` and paths. No SSH: use the https URL.
- An empty word is no path: `rm -r ""` fails, as with git.
- `mv` does not go through a symbolic link or a junction, not with `-f` either. `archive --prefix` is a relative path
  that is good on every system: no `..`, backslash, drive or `.git`.
- Outside of `refs/` a ref is `HEAD` or a name like `ORIG_HEAD`. A ref whose file is damaged is not deleted. Tags of
  tags are followed 64 deep.
- A commit whose tree is missing or is no tree is refused, by `reset --soft` too, and so is a branch that names no
  commit but a tag, say. When `HEAD` is one of these, `checkout -f` and `reset --hard` do not lead away from it.
- `.git/MERGE_HEAD` is read as a whole or `commit` fails: a commit's full name on each line, which may end in CR LF.
  An empty file or another name of a commit is refused, too.
- `config` writes a value that ends in a vertical tab or a form feed in quotes.
- `gc` packs everything that is in use and removes what has been out of use for two weeks (`--prune=now`: at once,
  when nobody else is writing). It fails and changes nothing when a ref or a `HEAD` is damaged or names what is not
  there; also where git goes on: a symbolic ref that leads in a circle or to what is no name of a ref, and the `HEAD`
  of any working tree. One that leads to a branch that has gone is all right for `gc`, and an error for `fsck`.
  What only one working tree has (`refs/bisect/`, `refs/worktree/`, `refs/rewritten/`) counts from all of them.
- Nothing in `.git/` is followed when it is a symbolic link or a junction, and a command that needs it fails, where git
  goes on: neither the files (`config`, `index`, `HEAD`, `MERGE_HEAD`, `logs/`, `info/`, `worktrees/`, `modules/`...)
  nor `objects/` and what is in it, nor what `commondir` names. So a `.git` that git-new-workdir has made cannot be
  used. To share objects that are only read, name their directory in the text file `objects/info/alternates`: that one
  can be a link. `.git` itself can be one, and so can `~/.gitconfig`, `GIT_INDEX_FILE` and `core.hookspath`.
- `commit` looks into `.git/hooks/` to say which hooks it does not run. It fails when that is a link (`--no-verify`
  does not look), and says nothing of a hook that is one.
- A line of `.git/shallow` is one name of 40 characters, or the file is damaged. git ignores what follows them.
- Names that go through a link below `.git/refs/` are damaged refs, for `fsck` and `gc` too, and all short names are
  when `.git/refs/tags` is one. A `HEAD` that is a link to `refs/heads/main` is damaged, too: it must be a file with
  `ref: refs/heads/main`. `packed-refs` is damaged when it names something outside of `refs/`.

Environment as with git: `GIT_DIR`, `GIT_WORK_TREE`, `GIT_INDEX_FILE`, `GIT_CEILING_DIRECTORIES`, `GIT_AUTHOR_*`,
`GIT_COMMITTER_*`, `GIT_CONFIG_GLOBAL`, `GIT_CONFIG_SYSTEM`, `GIT_CONFIG_NOSYSTEM`, `GIT_CONFIG_COUNT`,
`GIT_OPTIONAL_LOCKS`, `NO_COLOR`.

## From C

`include/acuens_git.h` says it all: `agit_new`, `agit_set_output`, `agit_run(g, argc, argv)` for any command above,
`agit_open` and functions for objects, refs and revisions. One `agit` for each thread; it never ends the process.
