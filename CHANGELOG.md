# Changelog

All notable user-facing changes to this project are documented here.

## v1.0.0

- **Initial release**: a Git client in pure C99 with no third-party code: one program of about 430 KB for Windows and
  Linux on x86-64, one static library, one header. Without the network (`-DAGIT_NO_NET`, `acuens-git-nonet`) about 240
  KB.
- **29 commands** with the options and the output of git: `init`, `clone`, `status`, `add`, `rm`, `mv`, `commit`,
  `log`, `show`, `diff`, `branch`, `checkout`, `switch`, `restore`, `reset`, `tag`, `remote`, `ls-remote`, `fetch`,
  `pull`, `push`, `archive`, `rev-parse`, `ls-files`, `cat-file`, `hash-object`, `config`, `fsck`, `gc`; `--json` on
  each of them.
- **The same repositories as git**: loose objects, packs with offset and reference deltas, the index (versions 2 and
  3; 4 is read), packed refs, reflogs, linked worktrees, shallow clones, `.gitignore`, `.gitattributes` for line ends,
  the configuration with its includes. Checked both ways against git 2.43, 2.47 and 2.56, with `git fsck --full
  --strict`.
- **Smart HTTP** in versions 2 and 1 over TLS 1.3 (X25519MLKEM768 first) and HTTP/2 or 1.1, through proxies, and
  repositories on the same machine by path or `file://`. Shallow fetches, thin packs, `--force-with-lease`, deleting
  refs.
- **Credentials** only for the server that asks, never stored or shown; `GH_TOKEN`, `GIT_USERNAME` and `GIT_PASSWORD`,
  `http.extraHeader`, `credential.helper`, the terminal.
- **Hostile input**: every limit is a constant in the header; names that attack a working tree, links out of it, bombs
  and loops in packs are refused, and a failure or `^C` leaves no lock and no half file behind.
- Not in this version: merging, rebasing, stashing, SSH, submodules, LFS, partial clones.
