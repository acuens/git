#!/usr/bin/env python3
"""cli_test.py - the program from outside; no other git is needed.

    cli_test.py --cli PROGRAM [--cli2 PROGRAM] [--nonet PROGRAM] [--work DIR] [PART]...

    options   --version, --help, --selftest, global options, exit status 0, 1 and 2, words for every mistake
    words     words that mean nothing, for every command: a message, never a crash
    mixed     options and values at random (the seed is shown when something fails)
    json      --json of every command: one line, exactly the documented members, nothing on standard error
    locks     a lock of somebody else, a full disk, a reader that goes away
    evil      servers that lie: names of refs, trees that point out of the directory, packs that are bombs,
              cut or incomplete, redirects, terminal escapes, a server that never answers and ^C
    audit     what two audits of 1.0.0 have found, with their numbers: mv through a link, passwords that went to another
              server or into .git/config; the rest of them is in test_git.c
    tls       certificates made here: unknown, expired, for another name, TLS 1.2, and one that is right
    nonet     with --nonet: the program without network support
    twins     with --cli2 (another compiler): the same commands, the same bytes

Python standard library only; the only network is 127.0.0.1.
"""
import argparse
import base64
import concurrent.futures
import hashlib
import http.server
import json
import os
import random
import re
import secrets
import shutil
import signal
import ssl
import stat
import subprocess
import sys
import threading
import time
import zlib

WIN = os.name == "nt"
CLI, CLI2, NONET, WORK = "", None, None, ""
FAILS, COUNT, LOCK = [], [0], threading.Lock()


def check(ok, msg):
    with LOCK:
        COUNT[0] += 1
        if not ok:
            FAILS.append(msg)
            print("FAIL " + msg, flush=True)
    return ok


def environment(extra=None):
    e = {k: v for k, v in os.environ.items() if not k.startswith("GIT_") and k.upper() not in ("GH_TOKEN", "NO_COLOR", "XDG_CONFIG_HOME", "EMAIL", "SSL_CERT_FILE", "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY")}
    home = os.path.join(WORK, "home")
    e.update(HOME=home, USERPROFILE=home, GIT_CONFIG_NOSYSTEM="1", TZ="UTC", GIT_TERMINAL_PROMPT="0", GIT_CEILING_DIRECTORIES=WORK, GIT_AUTHOR_NAME="A U Thor", GIT_AUTHOR_EMAIL="author@example.com",
             GIT_COMMITTER_NAME="C O Mitter", GIT_COMMITTER_EMAIL="committer@example.com", GIT_AUTHOR_DATE="1700000000 +0100", GIT_COMMITTER_DATE="1700000000 +0100")
    e.update(extra or {})
    return e


class Done(object):
    def __init__(self, rc, out, err):
        self.rc, self.out, self.err = rc, out, err

    def __repr__(self):
        return "exit %d, %r, %r" % (self.rc, self.out[-300:], self.err[-500:])


def run(cwd, *args, **kw):
    p = subprocess.run([kw.get("exe") or CLI] + list(args), cwd=cwd, input=kw.get("data", b""), stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=environment(kw.get("env")), timeout=kw.get("timeout", 120))
    return Done(p.returncode, p.stdout, p.stderr)


def want(done, rc, out=None, err=None, what=""):
    ok = done.rc == rc and (out is None or re.search(out, done.out)) and (err is None or (re.search(err, done.err) if err else not done.err))
    return check(ok, "%s: %r; wanted: exit %r, %r, %r" % (what, done, rc, out, err))


def write(root, path, data):
    path = os.path.join(root, *path.split("/"))
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())


def read(root, path):
    with open(os.path.join(root, *path.split("/")), "rb") as f:
        return f.read()


def rmtree(path):
    def force(fn, p, _):
        os.chmod(p, stat.S_IWRITE | stat.S_IREAD)
        fn(p)
    if os.path.isdir(path):
        shutil.rmtree(path, **({"onexc": force} if sys.version_info >= (3, 12) else {"onerror": force}))


def area(name):
    path = os.path.join(WORK, name)
    rmtree(path), os.makedirs(path)
    return path


def everything(root):
    """every file below root and what is in it"""
    r = {}
    for d, _, files in os.walk(root):
        for f in files:
            with open(os.path.join(d, f), "rb") as h:
                r[os.path.relpath(os.path.join(d, f), root).replace(os.sep, "/")] = h.read()
    return r


def left_over(root):
    return [f for f in everything(root) if f.endswith(".lock") or "/tmp_" in "/" + f]


def small(top, name="r"):
    """two commits and something changed"""
    r = os.path.join(top, name)
    run(top, "init", "-b", "main", name), write(r, "a.txt", "one\ntwo\n"), write(r, "d/b", "b\n"), run(r, "add", "-A"), run(r, "commit", "-m", "first")
    write(r, "a.txt", "one\n2\n"), want(run(r, "commit", "-am", "second\n\nwith a body"), 0, rb"second", b"", "a repository")
    return r


# ------------------------------------------------------------------ options

COMMANDS = "init status add rm mv commit log show diff branch checkout switch restore reset tag archive rev-parse ls-files cat-file hash-object config fsck gc clone remote ls-remote fetch pull push".split()


def part_options():
    top = area("options")
    x = run(top, "--version")
    want(x, 0, rb"^acuens-git version \d+\.\d+\.\d+\n$", b"", "--version")
    version = x.out.split()[2].decode()
    check(json.loads(run(top, "--json", "--version").out)["version"] == version, "--json --version")
    for args in (["--help"], ["-h"], ["help"]):
        want(run(top, *args), 0, rb"usage: acuens-git", b"", " ".join(args))
    want(run(top), 2, rb"usage: ", rb"no command", "no command")
    x = run(top, "--selftest")
    want(x, 0, None, b"", "--selftest"), check(b"ok" in x.out.splitlines()[-1], "--selftest: %r" % x)
    j = json.loads(run(top, "--json", "--selftest").out)
    check(j["ok"] is True and j["failed"] == 0 and j["report"], "--json --selftest: %r" % j)
    usage = run(top, "--help").out.decode()
    r = small(top)
    for c in COMMANDS:
        check(re.search(r"^  %s " % c, usage, re.M), "--help: %s" % c)
        want(run(r, c, "--no-such-option"), 2, rb"^$", rb"^error: .*--no-such-option", "%s with an unknown option" % c)
        want(run(r, c, "-?"), 2, rb"^$", rb"^error: ", "%s -?" % c)
        x = run(top, c, "--help")
        want(x, 0, c.encode(), b"", "%s --help" % c)
    want(run(top, "no-such-command"), 2, rb"^$", rb"no-such-command", "an unknown command")
    want(run(top, "--no-such-option", "status"), 2, rb"^$", rb"no-such-option", "an unknown global option")
    for args in (["-C"], ["-c"], ["--git-dir"], ["-c", "nonsense", "status"], ["commit", "-m"], ["log", "-n", "x"], ["log", "-n"], ["mv", "a.txt"], ["mv"], ["rm"], ["restore"], ["branch", "-m"], ["branch", "-d"], ["tag", "-d"], ["cat-file"], ["cat-file", "-t"], ["cat-file", "-t", "-s", "HEAD"], ["clone"],
                 ["clone", "a", "b", "c"], ["remote", "add", "x"], ["remote", "nonsense"], ["config"], ["archive"], ["archive", "--format=zip", "HEAD"], ["branch", "a b"], ["tag", "a..b"], ["clone", "--depth", "0", "."], ["clone", "--depth", "-3", "."], ["diff", "--color=maybe"], ["switch"], ["init", "a", "b"], ["reset", "--soft", "HEAD", "--", "a.txt"], ["hash-object", "-t", "nonsense", "a.txt"], ["log", "--format"], ["push", "--all", ".", "x"], ["ls-remote", "--symref=1", "."]):
        want(run(r, *args), 2, rb"^$", rb"^(error|usage): ", "bad arguments %r" % args)
    for args in (["log", "nope"], ["show", "nope"], ["checkout", "nope"], ["switch", "nope"], ["rm", "nope"], ["add", "nope"], ["mv", "nope", "x"], ["cat-file", "-t", "nope"], ["rev-parse", "--verify", "nope"], ["branch", "-d", "nope"], ["branch", "main"], ["fetch", "nope"], ["pull"], ["push"], ["clone", "nope"], ["remote", "get-url", "nope"],
                 ["config", "--unset", "no.such"], ["commit", "-m", "nothing changed"], ["restore", "nope"], ["archive", "nope"], ["reset", "nope"], ["ls-files", "--error-unmatch", "nope"], ["hash-object", "nope"], ["log", "--", ":(nonsense)x"]):
        x = run(r, *args)
        check(x.rc == 1 and (x.err or args[0] in ("config", "commit")), "%r fails with words: %r" % (args, x))
    want(run(r, "diff", "--exit-code"), 0, rb"^$", b"", "no difference")
    write(r, "a.txt", "one\n3\n")
    want(run(r, "diff", "--exit-code"), 1, rb"\+3", b"", "a difference"), want(run(r, "diff"), 0, rb"\+3", b"", "diff alone")
    want(run(r, "config", "--get", "no.such"), 1, rb"^$", b"", "config --get")
    want(run(r, "cat-file", "-e", "1" * 40), 1, rb"^$", b"", "cat-file -e")
    want(run(top, "status"), 1, rb"^$", rb"not in a Git repository", "outside")
    want(run(top, "-C", "r", "status", "-s"), 0, rb"^ M a.txt\n$", b"", "-C"), want(run(top, "-C", "r", "-C", "d", "ls-files"), 0, rb"^b\n$", b"", "-C -C")
    want(run(top, "--git-dir=r/.git", "--work-tree=r", "status", "-s"), 0, rb"^ M a.txt\n$", b"", "--git-dir --work-tree")
    want(run(top, "--git-dir", "r/.git", "rev-parse", "HEAD^{tree}"), 0, rb"^[0-9a-f]{40}\n$", b"", "--git-dir DIR")
    want(run(r, "-c", "user.name=Somebody Else", "config", "user.name"), 0, rb"^Somebody Else\n$", b"", "-c")
    want(run(r, "--no-pager", "log", "--oneline"), 0, rb"^[0-9a-f]{7} second\n[0-9a-f]{7} first\n$", b"", "--no-pager")
    want(run(r, "log", env={"GIT_PAGER": "no-such-pager", "PAGER": "no-such-pager"}), 0, rb"with a body", b"", "no pager without a terminal")
    # who commits
    x = run(r, "commit", "-am", "x", env={"GIT_AUTHOR_NAME": "", "GIT_COMMITTER_NAME": ""})
    check(x.rc == 1 and x.err, "a commit by nobody: %r" % x)
    want(run(r, "commit", "-F", "-", "-a", data=b"from the input\n"), 0, rb"from the input", b"", "commit -F -")
    want(run(r, "hash-object", "--stdin", data=b"x\n"), 0, rb"^587be6b4c3f93f93c489c0111bba5596147a26cb\n$", b"", "hash-object --stdin")
    # what no program may do because a repository says so
    write(r, ".git/hooks/pre-commit", "#!/bin/sh\necho ran > hook-ran\nexit 1\n"), os.chmod(os.path.join(r, ".git", "hooks", "pre-commit"), 0o755)
    for k, v in (("core.fsmonitor", "echo ran > hook-ran"), ("core.sshCommand", "echo ran > hook-ran"), ("core.pager", "sh -c 'echo ran > hook-ran'"), ("diff.external", "sh -c 'echo ran > hook-ran'"), ("credential.helper", "!echo ran > hook-ran"), ("core.editor", "sh -c 'echo ran > hook-ran'")):
        run(r, "config", k, v)
    write(r, "a.txt", "one\n4\n")
    want(run(r, "status"), 0), want(run(r, "diff"), 0), want(run(r, "commit", "-am", "hooks"), 0, None, None, "commit with a hook"), want(run(r, "log", "-p"), 0)
    check(not os.path.exists(os.path.join(r, "hook-ran")), "a program that the repository names has run")
    # an ssh address is refused with words, not tried
    for url in ("git@example.com:a/b.git", "ssh://git@example.com/a/b.git", "git://example.com/a.git", "ftp://example.com/a.git", "ext::sh -c x", "-u", "--upload-pack=x"):
        x = run(top, "clone", "--", url)
        check(x.rc in (1, 2) and b"error: " in x.err, "clone %s: %r" % (url, x))


# ------------------------------------------------------------------ --json

ID, MAYBE = r"^[0-9a-f]{40}$", (r"^[0-9a-f]{40}$", None)
TEXT, OPT = (str, None), (bool, int)
PERSON = {"name": str, "email": str, "date": r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d([+-]\d\d:\d\d|Z)$"}
FILE = {"status": "^[AMDTU]$", "path": str, "old_mode?": "^[0-7]{6}$", "mode?": "^[0-7]{6}$", "added?": int, "deleted?": int, "binary?": True, "old_size?": int, "size?": int}
CHANGE = {"status": "^[AMDTU]$", "path": str}
COMMIT = {"commit": ID, "tree": ID, "parents": [ID], "author": PERSON, "committer": PERSON, "refs": [str], "subject": str, "body": str, "files?": [FILE], "patch?": str}
UPDATE = {"ref": TEXT, "remote_ref": TEXT, "old": MAYBE, "new": MAYBE, "result": str}
SHAPES = {
    "version": [{"version": str}],
    "init": [{"git_dir": str, "bare": bool, "reinitialized": bool, "branch": str}],
    "status": [{"branch": TEXT, "commit": MAYBE, "upstream": TEXT, "ahead?": int, "behind?": int, "merging": bool, "clean": bool, "staged": [CHANGE], "unstaged": [CHANGE], "unmerged": [{"status": str, "path": str}], "untracked": [str], "ignored": [str]}],
    "add": [{"added": [str], "removed": [str], "ignored": [str]}],
    "rm": [{"removed": [str]}],
    "mv": [{"moved": [{"from": str, "to": str}]}],
    "commit": [{"commit": ID, "tree": ID, "branch": TEXT, "parents": [ID], "subject": str, "files": int, "insertions": int, "deletions": int}],
    "log": [{"commits": [COMMIT]}],
    "show": [{"objects": [COMMIT, {"type": "^(blob|tree)$", "id": ID, "size": int}, {"tag": str, "id": ID, "object": ID, "tagger?": PERSON, "message": str}]}],
    "diff": [{"files": [FILE], "patch?": str}],
    "branch": [{"current": TEXT, "branches": [{"name": str, "ref": str, "commit": ID, "current": bool, "remote": bool, "upstream?": TEXT, "ahead?": int, "behind?": int, "symref?": str, "subject": str}]}, {"current": TEXT}, {"name": str}, {"deleted": [{"name": str, "was": ID}]}],
    "checkout": [{"branch": TEXT, "commit": MAYBE}, {"updated": int}],
    "switch": [{"branch": TEXT, "commit": MAYBE}],
    "restore": [{"updated": int}],
    "reset": [{"mode": "^(soft|mixed|hard|paths)$", "commit": MAYBE, "unstaged": [CHANGE]}],
    "tag": [{"tags": [{"name": str, "id": ID, "type": str, "commit": MAYBE, "subject": str, "date": (PERSON["date"], None)}]}, {"name": str, "id": ID, "type": str, "was?": MAYBE}, {"deleted": [{"name": str, "was": ID}]}],
    "archive": [{"output": str, "format": r"^tar(\.gz)?$", "files": int, "size": int}],
    "rev-parse": [{"results": [{"arg": str, "value": (str, bool)}]}],
    "ls-files": [{"files": [{"path": str, "mode?": "^[0-7]{6}$", "id?": ID, "stage?": int, "state": str}]}],
    "cat-file": [{"exists": bool}, {"id": ID, "type": str, "size": int}, {"id": ID, "type": str, "size": int, "binary": bool, "content": TEXT}, {"id": ID, "type": str, "size": int, "entries": [{"mode": "^[0-7]{6}$", "type": str, "id": ID, "name": str}]}],
    "hash-object": [{"objects": [{"path": TEXT, "id": ID}]}],
    "config": [{"entries": [{"key": str, "value": TEXT}]}, {"key": str, "value": TEXT}, {"key": str, "changed": bool}, {"key": str, "values": [str]}],
    "fsck": [{"errors": [{"id": MAYBE, "message": str}], "dangling": [{"id": ID, "type": str}], "objects": int, "clean": bool}],
    "gc": [{"needed": bool}, {"needed": bool, "packed": int, "pruned": int, "unreachable_kept": int, "loose_removed": int, "packs_removed": int}],
    "clone": [{"path": str, "branch": TEXT, "commit": MAYBE}],
    "remote": [{"remotes": [{"name": str, "fetch": str, "push": str}]}, {"name": str}, {"name": str, "url": str}],
    "ls-remote": [{"url": str, "refs": [{"ref": str, "id": ID, "symref?": str, "peeled?": ID}]}],
    "fetch": [{"remotes": [{"remote": str, "updates": [UPDATE]}]}],
    "pull": [{"result": "^up-to-date$", "commit": ID}, {"result": "^(fast-forward|new)$", "old": MAYBE, "commit": ID}],
    "push": [{"remote": str, "refs": [{"ref": str, "old": MAYBE, "new": MAYBE, "result": str, "error?": str}]}],
}
SHAPE_SEEN = {}


def fits(v, shape, at="."):
    """what is wrong with v, or None"""
    if isinstance(shape, tuple):
        return None if any(fits(v, s) is None for s in shape) else "%s: %r" % (at, v)
    if shape is None or shape is True:
        return None if v is shape else "%s: %r" % (at, v)
    if isinstance(shape, str):
        return None if isinstance(v, str) and re.search(shape, v) else "%s: %r does not look like %s" % (at, v, shape)
    if isinstance(shape, type):
        return None if type(v) is shape else "%s: %r is not of type %s" % (at, v, shape.__name__)
    if isinstance(shape, list):
        if not isinstance(v, list):
            return "%s: %r is not a list" % (at, v)
        for i, x in enumerate(v):
            bad = [fits(x, s, "%s[%d]" % (at, i)) for s in shape]
            if None not in bad:
                return bad[0] if len(bad) == 1 else " / ".join(bad)
        return None
    if not isinstance(v, dict):
        return "%s: %r is not an object" % (at, v)
    names = {k.rstrip("?"): s for k, s in shape.items()}
    missing = [k for k in shape if not k.endswith("?") and k not in v]
    if missing or set(v) - set(names):
        return "%s: missing %r, not expected %r" % (at, missing, sorted(set(v) - set(names)))
    for k, x in v.items():
        bad = fits(x, names[k], at + k + ".")
        if bad:
            return bad
    return None


def js(cwd, *args, **kw):
    rc = kw.pop("rc", 0)
    x = run(cwd, "--json", *args, **kw)
    text = x.out.decode("utf-8", "strict")
    what = "--json %s" % " ".join(args)
    check(x.rc == rc and not x.err and text.endswith("}\n") and text.count("\n") == 1, "%s: %r" % (what, x))
    try:
        v = json.loads(text)
    except ValueError as e:
        check(False, "%s: %s: %r" % (what, e, x))
        return {}
    head = {k: v.pop(k, None) for k in ("schema", "command", "ok")}
    name = [a for a in args if a in COMMANDS]
    check(head["schema"] == "acuens-git/1" and (not name or head["command"] == name[0]), "%s: %r" % (what, head))
    if head["ok"]:
        bad = [fits(v, s) for s in SHAPES.get(head["command"], [])]
        if check(None in bad, "%s: %s" % (what, " / ".join(str(b) for b in bad))):
            SHAPE_SEEN.setdefault(head["command"], set()).add(bad.index(None))
    else:
        check(set(v) == {"error"} and fits(v["error"], {"code": int, "name": str, "message": str}) is None and v["error"]["code"] < 0 and (v["error"]["code"] == -2) == (rc == 2), "%s: %r" % (what, v))
    return v


def part_json():
    top = area("json")
    r = os.path.join(top, "r")
    js(top, "--version"), js(top, "init", "-b", "main", "r"), js(top, "init", "r"), js(top, "init", "--bare", "bare")
    write(r, "a.txt", "one\ntwo\n"), write(r, "d/b \u4e2d.txt", "b\n"), write(r, "x.o", "x"), write(r, ".gitignore", "*.o\n"), write(r, "bin", b"\0\1\2")
    s = js(r, "status", "--ignored")
    check(s["untracked"] == [".gitignore", "a.txt", "bin", "d/"] and s["ignored"] == ["x.o"] and s["commit"] is None and s["branch"] == "main" and not s["clean"], "status: %r" % s)
    check(js(r, "add", "-A")["added"] == [".gitignore", "a.txt", "bin", "d/b \u4e2d.txt"], "add")
    first = js(r, "commit", "-m", "first \"quoted\" \u4e2d\n\nbody\twith a tab\n")
    check(first["files"] == 4 and first["parents"] == [] and first["subject"] == "first \"quoted\" \u4e2d", "commit: %r" % first)
    check(js(r, "status")["clean"] is True, "clean")
    write(r, "a.txt", "one\n2\n"), write(r, "bin", b"\0\1\3"), os.remove(os.path.join(r, "d", "b \u4e2d.txt")), write(r, "new", "n\n"), js(r, "add", "new")
    s = js(r, "status")
    check(s["staged"] == [{"status": "A", "path": "new"}] and [x["status"] for x in s["unstaged"]] == ["M", "M", "D"], "status: %r" % s)
    d = js(r, "diff")
    check([(f["status"], f["path"], f.get("binary")) for f in d["files"]] == [("M", "a.txt", None), ("M", "bin", True), ("D", "d/b \u4e2d.txt", None)], "diff: %r" % d)
    js(r, "diff", "-p"), js(r, "diff", "--cached", "--stat"), js(r, "diff", "HEAD", "--", "a.txt"), js(r, "diff", "--exit-code", rc=1)
    second = js(r, "commit", "-a", "-m", "second")
    check(second["parents"] == [first["commit"]] and second["deletions"] == 2, "commit: %r" % second)
    log = js(r, "log", "--stat")["commits"]
    check([c["commit"] for c in log] == [second["commit"], first["commit"]] and log[1]["body"].strip() == "body\twith a tab" and log[0]["refs"] == ["HEAD", "refs/heads/main"] and log[0]["author"]["name"] == "A U Thor", "log: %r" % log)
    js(r, "log", "-p", "-n", "1"), js(r, "log", "main..main"), js(r, "show"), js(r, "show", "HEAD:a.txt", "HEAD^{tree}")
    js(r, "tag", "v1", "HEAD^"), js(r, "tag", "-a", "-m", "words", "v2"), js(r, "tag", "-f", "v1"), js(r, "show", "v2")
    check([t["name"] for t in js(r, "tag", "-l", "v*")["tags"]] == ["v1", "v2"], "tag -l"), js(r, "tag", "-d", "v1"), js(r, "tag", "-d", "v1", rc=1)
    js(r, "branch", "side", "HEAD^"), js(r, "branch"), js(r, "branch", "--show-current"), js(r, "branch", "-m", "side", "aside"), js(r, "branch", "-D", "aside"), js(r, "branch", "-d", "aside", rc=1)
    check(js(r, "switch", "-c", "x")["branch"] == "x", "switch"), check(js(r, "checkout", "--detach", "HEAD^")["branch"] is None, "detached"), check(js(r, "status")["branch"] is None, "status, detached"), js(r, "checkout", "main")
    check(js(r, "checkout", "HEAD^", "--", "a.txt")["updated"] == 1, "checkout of a file"), js(r, "restore", "--staged", "a.txt"), check(js(r, "restore", "a.txt")["updated"] == 1, "restore")
    js(r, "reset", "--soft", "HEAD^"), js(r, "reset", "--", "a.txt"), js(r, "reset"), js(r, "reset", "--hard", second["commit"])
    js(r, "mv", "new", "newer"), js(r, "rm", "--cached", "newer"), os.remove(os.path.join(r, "newer")), js(r, "rm", "nope", rc=1), js(r, "reset", "--hard")
    a = js(r, "archive", "-o", "../t.tar", "HEAD")
    check(a["size"] == os.path.getsize(os.path.join(top, "t.tar")) and a["files"] == 4, "archive: %r" % a), js(r, "archive", "--format=tar.gz", "-o", "../t.tgz", "HEAD"), js(r, "archive", "HEAD", rc=2)
    v = js(r, "rev-parse", "HEAD", "--show-toplevel", "--is-inside-work-tree", "--git-dir")["results"]
    check(v[0] == {"arg": "HEAD", "value": second["commit"]} and os.path.samefile(v[1]["value"], r), "rev-parse: %r" % v), js(r, "rev-parse", "--verify", "nope", rc=1)
    js(r, "ls-files"), js(r, "ls-files", "-s"), write(r, "other", "o"), check([(f["path"], f["state"]) for f in js(r, "ls-files", "-o", "--exclude-standard")["files"]] == [("other", "untracked")], "ls-files -o")
    js(r, "cat-file", "-t", "HEAD"), js(r, "cat-file", "-e", "HEAD"), check(js(r, "cat-file", "-e", "1" * 40, rc=1)["exists"] is False, "cat-file -e")
    check(js(r, "cat-file", "-p", "HEAD:a.txt")["content"] == "one\n2\n", "cat-file -p"), check(js(r, "cat-file", "-p", "HEAD:bin")["binary"] is True, "cat-file -p, binary"), js(r, "cat-file", "-p", "HEAD^{tree}")
    js(r, "hash-object", "a.txt", "bin"), js(r, "hash-object", "--stdin", data=b"x")
    js(r, "config", "a.b", "c d"), check(js(r, "config", "a.b")["value"] == "c d", "config"), check(js(r, "config", "--get", "no.x", rc=1)["value"] is None, "config --get"), js(r, "config", "--list"), js(r, "config", "--unset", "a.b"), js(r, "config", "a", "b", rc=2)
    check(js(r, "fsck")["clean"] is True, "fsck"), js(r, "gc", "--auto"), js(r, "gc")
    # between repositories
    js(r, "remote", "add", "origin", "../bare"), js(r, "remote", "-v"), js(r, "remote", "get-url", "origin"), js(r, "remote", "set-url", "origin", "../bare"), js(r, "remote", "add", "origin", "x", rc=1)
    p = js(r, "push", "-u", "origin", "main", "x")["refs"]
    check([(q["ref"], q["old"], q["result"]) for q in p] == [("refs/heads/main", None, "new"), ("refs/heads/x", None, "new")], "push: %r" % p)
    js(r, "push", "origin", "v2"), js(r, "ls-remote", "origin"), js(r, "ls-remote", "--tags", "../bare"), js(r, "ls-remote", "../nope", rc=1)
    c = js(top, "clone", "bare", "c")
    check(c["branch"] == "main" and c["commit"] == second["commit"], "clone: %r" % c)
    c = os.path.join(top, "c")
    js(c, "pull"), write(r, "a.txt", "one\n5\n"), js(r, "commit", "-am", "third"), js(r, "push"), js(r, "push")
    f = js(c, "fetch")["remotes"]
    check(f[0]["remote"] == "origin" and [u["result"] for u in f[0]["updates"] if u["ref"] == "refs/remotes/origin/main"] == ["fast-forward"], "fetch: %r" % f)
    s = js(c, "status")
    check((s["upstream"], s["ahead"], s["behind"]) == ("origin/main", 0, 1), "behind: %r" % s), js(c, "branch", "-v", "-a")
    check(js(c, "pull")["result"] == "fast-forward", "pull"), js(c, "remote", "remove", "origin")
    write(r, "a.txt", "one\n6\n"), js(r, "commit", "-am", "fourth"), js(r, "push"), js(r, "reset", "--hard", "HEAD^"), write(r, "a.txt", "one\n7\n"), js(r, "commit", "-am", "other")
    p = js(r, "push", rc=1)
    check("error" in p or p["refs"][0]["result"] == "rejected", "a push that is refused: %r" % p)
    js(r, "pull", rc=1), js(r, "push", "--force")
    # objects that are damaged: each is named, whatever it is, and the rest is looked at all the same
    small(top, "s"), js(os.path.join(top, "s"), "tag", "-a", "-m", "words", "v1")
    objects = os.path.join(top, "s", ".git", "objects")
    for f, data in sorted(everything(objects).items()):
        path = os.path.join(objects, *f.split("/"))
        os.chmod(path, 0o644)
        for bad in (b"garbage", b"", data[:-6]):
            write(objects, f, bad)
            v = js(os.path.join(top, "s"), "fsck", rc=1)
            check(v.get("clean") is False and f.replace("/", "") in [e["id"] for e in v["errors"]] and v["objects"] > 5, "fsck of the damaged object %s: %r" % (f, v))
        write(objects, f, data)
    check(js(os.path.join(top, "s"), "fsck")["clean"] is True, "fsck of what is whole again")
    write(top, "s/.git/index", b"DIRC garbage"), check(js(os.path.join(top, "s"), "fsck", rc=1)["dangling"] == [], "fsck with a damaged index")
    js(r, "nonsense", rc=2), js(top, "status", rc=1), js(r, "status", "--nope", rc=2)
    for name, shapes in SHAPES.items():
        check(SHAPE_SEEN.get(name) == set(range(len(shapes))) or name == "config", "--json %s: answers seen %r of %d" % (name, SHAPE_SEEN.get(name), len(shapes)))


# ------------------------------------------------------------------ locks and disks

def part_locks():
    top = area("locks")
    r = small(top)
    write(r, "a.txt", "one\nchanged\n")
    run(r, "branch", "other")
    for lock, args in ((".git/index.lock", ["add", "a.txt"]), (".git/index.lock", ["commit", "-am", "x"]), (".git/index.lock", ["reset", "--hard"]), (".git/HEAD.lock", ["switch", "other"]), (".git/refs/heads/z.lock", ["branch", "z"]), (".git/config.lock", ["config", "a.b", "c"]), (".git/packed-refs.lock", ["gc"]), (".git/refs/heads/main.lock", ["commit", "-am", "x"])):
        write(r, lock, "")
        before = everything(r)
        x = run(r, *args)
        after = everything(r)
        check(x.rc == 1 and lock.split("/")[-1].encode() in x.err, "%s and %r: %r" % (lock, args, x))
        changed = [f for f in set(before) | set(after) if before.get(f) != after.get(f) and not f.startswith(".git/objects/")]
        check(not changed, "%s and %r changed %r" % (lock, args, changed))
        want(run(r, "status", "-s"), 0, rb"a.txt", b"", "status beside a lock"), os.remove(os.path.join(r, *lock.split("/")))
    want(run(r, "commit", "-am", "x"), 0, None, b"", "after that")
    write(r, "big.txt", "".join("line %d\n" % i for i in range(200000))), run(r, "add", "-A"), run(r, "commit", "-m", "big")
    p = subprocess.Popen([CLI, "show"], cwd=r, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=environment())
    check(len(p.stdout.read(100)) == 100, "the start of the output"), p.stdout.close()
    err = p.stderr.read()
    p.stderr.close(), p.wait(60)
    check(p.returncode in (0, 1, 141, -13), "a reader that goes away: exit %r, %r" % (p.returncode, err))
    if os.path.exists("/dev/full"):
        for args in (["show"], ["--json", "log"], ["archive", "HEAD"], ["cat-file", "-p", "HEAD:big.txt"], ["--version"]):
            with open("/dev/full", "wb") as full:
                p = subprocess.run([CLI] + args, cwd=r, stdout=full, stderr=subprocess.PIPE, env=environment(), timeout=60)
            check(p.returncode == 1, "%r to a full disk: exit %d, %r" % (args, p.returncode, p.stderr))
        want(run(r, "archive", "-o", "/dev/full", "HEAD"), 1, rb"^$", rb"error: ", "archive -o to a full disk")


# ------------------------------------------------------------------ servers that lie

def oid(kind, data):
    return hashlib.sha1(kind + b" %d\0" % len(data) + data).digest()


KINDS = {b"commit": 1, b"tree": 2, b"blob": 3, b"tag": 4}


def entry(kind, data, size=None, deflated=None):
    size, first = len(data) if size is None else size, 0
    out = bytearray()
    first, size = KINDS.get(kind, kind) << 4 | size & 15, size >> 4
    while size:
        out.append(first | 128)
        first, size = size & 127, size >> 7
    out.append(first)
    return bytes(out) + (zlib.compress(data) if deflated is None else deflated)


def pack(entries, count=None):
    p = b"PACK\0\0\0\2" + (len(entries) if count is None else count).to_bytes(4, "big") + b"".join(entries)
    return p + hashlib.sha1(p).digest()


def line(s):
    s = s if isinstance(s, bytes) else s.encode()
    return b"%04x" % (len(s) + 4) + s


def tree(*entries):
    return b"".join(m.encode() + b" " + (n if isinstance(n, bytes) else n.encode()) + b"\0" + i for m, n, i in entries)


def commit(t, parents=()):
    who = b"A <a@example.com> 1700000000 +0000\n"
    return b"tree " + t.hex().encode() + b"\n" + b"".join(b"parent " + p.hex().encode() + b"\n" for p in parents) + b"author " + who + b"committer " + who + b"\nwords\n"


BLOB = b"#!/bin/sh\necho something evil\n"


def history(top):
    """the objects of one commit with this top tree (and the trees in it)"""
    objects = [(b"blob", BLOB)]

    def make(spec):
        out = []
        for mode, name, what in spec:
            if isinstance(what, list):
                what = make(what)
            elif not (isinstance(what, bytes) and len(what) == 20):
                objects.append((b"blob", what)), out.append((mode, name, oid(b"blob", what)))
                continue
            out.append((mode, name, what))
        data = tree(*out)
        objects.append((b"tree", data))
        return oid(b"tree", data)
    data = commit(make(top))
    objects.append((b"commit", data))
    return objects, oid(b"commit", data)


class Evil(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    pack, refs, seen, how, head = b"", [], [], {}, b""

    def log_message(self, *a):
        pass

    def reply(self, body, kind="application/x-git-upload-pack-result", status=200, headers=(), length=0):
        self.send_response(status), self.send_header("Content-Type", kind), self.send_header("Content-Length", str(length or len(body)))
        for k, v in headers:
            self.send_header(k, v)
        self.end_headers(), self.wfile.write(body)

    def do_GET(self):
        self.seen.append((self.path, dict(self.headers)))
        if "user" in self.how and self.headers.get("Authorization") != "Basic " + base64.b64encode(self.how["user"]).decode():
            return self.reply(b"", "text/plain", 401, [("WWW-Authenticate", 'Basic realm="x"')])
        if "moved" in self.how and self.path.startswith(self.how["moved"][0]):
            return self.reply(b"", "text/plain", 302, [("Location", self.how["moved"][1] + self.path[len(self.how["moved"][0]):])])
        if "service=git-receive-pack" in self.path:
            return self.reply(line("# service=git-receive-pack\n") + b"0000" + line(b"0" * 40 + b" capabilities^{}\0report-status agent=evil\n") + b"0000", "application/x-git-receive-pack-advertisement")
        if "redirect" in self.how:
            return self.reply(b"", "text/plain", 302, [("Location", self.how["redirect"].replace("PATH", self.path))])
        self.reply(line("# service=git-upload-pack\n") + b"0000" + (line(self.how["error"]) if "error" in self.how else line("version 2\n") + line("agent=evil\n") + line("ls-refs=unborn\n") + line("fetch=shallow\n") + b"0000"), "application/x-git-upload-pack-advertisement")

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length") or 0))
        self.seen.append((self.path, dict(self.headers)))
        if self.path.endswith("/git-receive-pack"):
            return self.reply(line("unpack ok\n") + b"".join(line(b"ok " + x + b"\n") for x in re.findall(rb"[0-9a-f]{40} [0-9a-f]{40} (refs/[^\0\n]+)", body)) + b"0000", "application/x-git-receive-pack-result")
        if b"command=ls-refs" in body:
            return self.reply(b"".join(line(i.hex().encode() + b" " + n + b"\n") for n, i in self.refs) + self.how.get("more", b"") + b"0000")
        out = line("packfile\n") + b"".join(line(b"\2" + x) for x in self.how.get("progress", []))
        body = b"".join(line(b"\1" + self.pack[i:i + 60000]) for i in range(0, len(self.pack), 60000))
        if "hang" in self.how:
            self.send_response(200), self.send_header("Content-Type", "application/x-git-upload-pack-result"), self.send_header("Content-Length", "10000000"), self.end_headers()
            self.wfile.write(out + body[:len(body) // 2]), self.wfile.flush(), self.how["hang"].set(), self.how["go"].wait(60)
            self.close_connection = True
            return None
        if "length" in self.how:
            self.close_connection = True
        return self.reply(out + body + (line(b"\3" + self.how["fatal"]) if "fatal" in self.how else b"") + b"0000", length=self.how.get("length"))


class Quiet(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def handle_error(self, request, client_address):
        pass


def server(objects=(), head=b"", context=None, **how):
    refs = how.pop("refs", [(b"HEAD symref-target:refs/heads/main", head), (b"refs/heads/main", head)])
    cls = type("Handler", (Evil,), {"pack": how.pop("pack", None) or pack([entry(k, d) for k, d in objects]), "refs": refs, "seen": [], "how": how})
    s = Quiet(("127.0.0.1", 0), cls)
    if context:
        s.socket = context.wrap_socket(s.socket, server_side=True, do_handshake_on_connect=False)
    threading.Thread(target=s.serve_forever, kwargs={"poll_interval": .05}, daemon=True).start()
    return s, cls, "%s://127.0.0.1:%d/r.git" % ("https" if context else "http", s.server_address[1])


def refused(top, what, made, args=(), words=rb"error: ", code=None, **how):
    """a clone from such a server fails, says why, and leaves nothing"""
    objects, head = made
    s, cls, url = server(objects, head, **how)
    before, start = everything(top), time.time()
    x = run(top, "clone", *(list(args) + [url, "got"]), timeout=100)
    s.shutdown(), s.server_close()
    after = everything(top)
    check(x.rc == 1 and re.search(words, x.err) and b"\x1b" not in x.err + x.out, "%s: %r" % (what, x))
    check(after == before and not os.path.exists(os.path.join(top, "got")), "%s: left behind or changed: %r" % (what, [f for f in set(before) | set(after) if before.get(f) != after.get(f)][:9]))
    check(time.time() - start < 60, "%s took %.0f s" % (what, time.time() - start))
    return x


def part_evil():
    top = area("evil")
    write(top, "outside", "as it was\n"), write(top, "home/.gitconfig", "[user]\n\tname = x\n")
    good = history([("100644", "a.txt", b"a\n"), ("40000", "d", [("100755", "run.sh", BLOB)])])
    s, cls, url = server(*good, progress=[b"\x1b[2J\x1b]0;title\x07half a line\rcounting\n", b"\xff\xfe raw \x9b31m\n"])
    x = run(top, "clone", url, "good")
    want(x, 0, None, rb"remote: ", "a server that does not lie"), check(b"\x1b" not in x.err and b"\x9b" not in x.err and b"\x07" not in x.err and read(top, "good/d/run.sh") == BLOB, "what it says is shown without escapes: %r" % x)
    x = run(top, "--json", "clone", url.replace("//", "//name:a-secret@"), "good2")
    check(x.rc == 0 and b"a-secret" not in x.out + x.err and not any(b"a-secret" in v for v in everything(os.path.join(top, "good2")).values()), "a password in the URL: %r" % x)
    check(not any("Authorization" in h for _, h in cls.seen), "it was sent without being asked for"), s.shutdown()

    # a credential helper: only from the user's own configuration, only with the shell of the system
    s, cls, url = server(*good, user=b"me:a-secret")
    helper = "!echo asked-$1 >> \"$HOME/asked\"; echo username=me; echo password=a-secret; :"
    asked = os.path.join(WORK, "home", "asked")
    small(top, "h"), run(os.path.join(top, "h"), "remote", "add", "origin", url), run(os.path.join(top, "h"), "config", "credential.helper", "!echo ran > ran; :")
    x = run(top, "--json", "ls-remote", url, env={"GIT_TERMINAL_PROMPT": "1"}, timeout=30)  # a program that reads JSON is never kept waiting by a question
    check(x.rc == 1 and json.loads(x.out)["error"]["code"] == -13, "no credentials with --json: %r" % x)
    want(run(os.path.join(top, "h"), "fetch"), 1, None, rb"error: ", "a helper that the repository names"), check(not os.path.exists(os.path.join(top, "h", "ran")), "a helper that the repository names was run")
    for name in ("sh", "bash", "git", "sh.exe", "bash.exe", "git.exe"):  # what a stranger may have put into the working tree
        shutil.copy(CLI, os.path.join(top, "h", name))
    paths = [os.environ["PATH"]] + ([os.path.join(top, "home") + tail for tail in ("", ";", ";;", ";.", ";.\\", ';"."', ";C:")] if WIN else ["", "."])
    for k, path in enumerate(paths):
        x = run(os.path.join(top, "h"), "-c", "credential.helper=" + helper, "fetch", env={"PATH": path})
        if WIN and k:
            want(x, 1, None, rb"needs sh\.exe on the PATH", "a sh.exe in the current directory, PATH=" + path)
        else:
            want(x, 0, None, None, "a helper, PATH=" + path[-20:]), check(b"a-secret" not in x.out + x.err, "the secret is shown")
    if os.path.exists(asked):
        os.unlink(asked)
    want(run(os.path.join(top, "h"), "-c", "credential.helper=" + helper, "fetch", env={"GIT_USERNAME": "me", "GIT_PASSWORD": "a-secret"}), 0, None, None, "GIT_USERNAME and GIT_PASSWORD")
    check(not os.path.exists(asked), "what the environment says was given to a helper")
    check(not any(b"a-secret" in v for v in everything(top).values()), "a secret in a file"), s.shutdown()

    # trees that would write where they must not
    sub = [("100755", "pre-commit", BLOB)]
    hooks = [("40000", "hooks", sub)]
    for name in (".git", ".GIT", ".Git", "git~1", "GIT~1", ".git ", ".git.", ".git::$INDEX_ALLOCATION", ".g\u200cit", ".git\\hooks", "..", ".", "", "a/b", "../outside", "/abs"):
        refused(top, "a directory named %r" % name, history([("40000", name, hooks)]))
        refused(top, "a file named %r" % name, history([("100644", name, BLOB)]))
        refused(top, "the same one level down: %r" % name, history([("40000", "d", [("40000", name, hooks)])]))
    refused(top, "a symbolic link and a directory of one name", history([("120000", "d", b".."), ("40000", "d", [("100644", "outside", BLOB)])]))
    refused(top, "the same with .git", history([("120000", "d", b".git"), ("40000", "d", [("100644", "config", b"[core]\n\tfsmonitor = x\n")])]))
    refused(top, "a file and a directory of one name", history([("100644", "d", BLOB), ("40000", "d", [("100644", "x", BLOB)])]))
    refused(top, "one name twice", history([("100644", "x", BLOB), ("100644", "x", BLOB)]))
    refused(top, "a link named .gitmodules or an odd mode", history([("100666", "x", b"x" * 20)]))
    if WIN:
        for name in ("...", "x.", "y ", "nul", "d/con.txt", "aux/d"):  # Windows could make them, but not remove them
            for args in (["init", name], ["init", "--bare", name], ["clone", "nowhere", name]):
                want(run(top, *args), 2, None, rb"is no name for a file on Windows", " ".join(args))
            check(not os.path.exists("\\\\?\\" + os.path.join(top, name.split("/")[0])), "%r was made" % name)
        for name in ("C:x", "a\\b", "..\\outside", "con", "aux.txt", "nul", "x:y", "a.", "a ", "a?b"):
            refused(top, "a name that Windows takes for another: %r" % name, history([("100644", name, BLOB)]))
    # two names that are one for a file system without case: whatever comes, nothing outside
    s, cls, url = server(*history([("120000", "D", b".."), ("40000", "d", [("100644", "outside", BLOB)])]))
    run(top, "clone", url, "case"), s.shutdown(), check(read(top, "outside") == b"as it was\n", "a link in other case leads out"), rmtree(os.path.join(top, "case"))

    # refs
    objects, head = good
    for name in ("refs/heads/../../../outside", "refs/heads/a.lock", "refs/heads/.a", "refs/heads/a b", "refs/heads/a\x1b[2J", "refs/heads//x", "refs/heads/x/", "refs/heads/a..b", "refs/heads/@{", "refs/heads/x~1", "../outside", "/abs"):
        s, cls, url = server(objects, head, refs=[(b"HEAD symref-target:refs/heads/main", head), (name.encode(), head), (b"refs/heads/main", head)])
        x = run(top, "clone", url, "refs")
        got = everything(top)
        check(got["outside"] == b"as it was\n" and x.rc in (0, 1) and b"\x1b" not in x.err + x.out, "a ref named %r: %r" % (name, x))
        check(not [f for f in got if f.startswith("refs/.git/refs/") and f not in ("refs/.git/refs/heads/main", "refs/.git/refs/remotes/origin/HEAD", "refs/.git/refs/remotes/origin/main")], "a ref named %r is written: %r" % (name, sorted(got)))
        s.shutdown(), rmtree(os.path.join(top, "refs"))
    s, cls, url = server(objects, head, refs=[(b"HEAD symref-target:refs/../../outside", head), (b"refs/heads/main", head)])
    x = run(top, "clone", url, "refs"), s.shutdown()
    check(read(top, "outside") == b"as it was\n" and (x[0].rc or b"outside" not in read(top, "refs/.git/HEAD")), "HEAD that points out: %r" % x[0]), rmtree(os.path.join(top, "refs"))
    refused(top, "an id of another length", good, refs=[(b"refs/heads/main", b"abc")])

    # packs
    blobs = [entry(k, d) for k, d in objects]
    zeros = zlib.compress(bytes(200 << 20), 9)
    refused(top, "a bomb: 200 MB in an object of 5 bytes", good, pack=pack(blobs + [entry(b"blob", b"", 5, zeros)]))
    refused(top, "an object that says it has 2^60 bytes", good, pack=pack(blobs + [entry(b"blob", b"x", 1 << 60)]))
    refused(top, "more objects than there are", good, pack=pack(blobs, 1000000000)), refused(top, "fewer objects than there are", good, pack=pack(blobs, 1)), refused(top, "no objects", good, pack=pack([]))
    refused(top, "a pack that is cut", good, pack=pack(blobs)[:-30]), refused(top, "a pack with a wrong checksum", good, pack=pack(blobs)[:-1] + b"\0"), refused(top, "version 9", good, pack=b"PACK\0\0\0\x09" + pack(blobs)[8:])
    refused(top, "not a pack", good, pack=b"<html>nothing here</html>" * 9), refused(top, "a type that does not exist", good, pack=pack(blobs + [entry(5, b"x")]))
    refused(top, "without the commit", good, pack=pack(blobs[:-1])), refused(top, "without a tree", good, pack=pack(blobs[:1] + blobs[-1:]))
    refused(top, "a commit that is a blob", ([(b"blob", b"x")], oid(b"blob", b"x"))), refused(top, "a commit of garbage", ([(b"commit", b"garbage\n")], oid(b"commit", b"garbage\n")))
    copy = b"\xff\0\0\0\0\xff\xff\xff"  # 16 MB from the base, again and again

    def size(n):
        out = bytearray()
        while n > 127:
            out.append(n & 127 | 128)
            n >>= 7
        return bytes(out + bytes([n]))
    deltas, base = [], BLOB * 60000
    deltas.append(entry(b"blob", base))
    grown = size(len(base)) + size(200 << 30) + (b"\xb0" + len(base).to_bytes(3, "little")[:2]) * 9
    refused(top, "a delta that says 200 GB", good, pack=pack(blobs + deltas + [entry(7, b"", len(grown), oid(b"blob", base) + zlib.compress(grown))]))
    refused(top, "a delta that copies from beyond its base", good, pack=pack(blobs + [entry(7, b"", 10, oid(b"blob", BLOB) + zlib.compress(size(len(BLOB)) + size(255) + copy))]))
    refused(top, "a delta without its base", good, pack=pack(blobs + [entry(7, b"", 3, b"\1" * 20 + zlib.compress(b"\1\1\x90"))])), refused(top, "a delta from before the start", good, pack=pack([entry(6, b"", 3, b"\x7f" + zlib.compress(b"\1\1\x90"))] + blobs))
    refused(top, "a delta from itself", good, pack=pack(blobs + [entry(6, b"", 3, b"\0" + zlib.compress(b"\1\1\x90"))]))
    refused(top, "an error at the end", good, fatal=b"\x1b[31mdisk full"), refused(top, "ERR", good, words=rb"no such thing", error="ERR no such thing\x1b[2J")
    refused(top, "less than it says", good, length=1 << 30), refused(top, "garbage after the refs", good, more=b"zzzzzzzz")

    # redirects
    s2, cls2, url2 = server(*good)
    for to, what in ((url2[:5] + "://", "a redirect to nowhere"), ("PATH", "a redirect to itself"), ("file:///etc/passwd", "a redirect to a file"), ("ssh://x/y", "a redirect to ssh"), ("//", "a redirect without a host"), ("http://127.0.0.1:1/info/refs?service=git-upload-pack", "a redirect to a closed port"), ("http://a\r\nb/", "a redirect with a line end")):
        refused(top, what, good, redirect=to)
    s2.shutdown()

    # ^C while the server is silent: status 130 and nothing left
    for args, where in ((["clone"], None), (["fetch"], "good")):
        hang, go = threading.Event(), threading.Event()
        more = history([("100644", "a.txt", secrets.token_bytes(300000)), ("100644", "b.txt", BLOB)])
        s, cls, url = server(*more, hang=hang, go=go)
        before = everything(top)
        x = interrupted(top if where is None else os.path.join(top, where), args + ([url, "stopped"] if where is None else [url, "main:refs/heads/new"]), hang)
        go.set(), s.shutdown()
        after = everything(top)
        check(x == 130, "^C: exit %r" % x)
        check({f: v for f, v in after.items() if not f.endswith("FETCH_HEAD")} == {f: v for f, v in before.items() if not f.endswith("FETCH_HEAD")} and not os.path.exists(os.path.join(top, "stopped")), "^C during %s left %r" % (args[0], sorted(f for f in set(after) | set(before) if after.get(f) != before.get(f))))
    # ^C while files are written: the same
    big = os.path.join(top, "big")
    run(top, "init", "-b", "main", "big")
    for i in range(3000):
        write(big, "d%d/f%d" % (i % 60, i), "file %d\n" % i)
    want(run(big, "add", "-A"), 0), want(run(big, "commit", "-q", "-m", "many"), 0)

    class Files(object):
        def wait(self, _):
            for _ in range(3000):
                if os.path.isdir(os.path.join(top, "stopped", "d1")):
                    return True
                time.sleep(.01)
            return False
    x = interrupted(top, ["clone", "big", "stopped"], Files(), 0)
    check(x == 130 and not os.path.exists(os.path.join(top, "stopped")), "^C during the checkout of a clone: exit %r" % x)


STOPPER = """
import ctypes, os, signal, subprocess, sys
p = subprocess.Popen(sys.argv[1:], creationflags=subprocess.CREATE_NEW_PROCESS_GROUP, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
print("started", flush=True)
sys.stdin.readline()
os.kill(p.pid, signal.CTRL_BREAK_EVENT)
print(p.wait(30), flush=True)
"""


def interrupted(cwd, args, ready, pause=.3):
    """the exit status after ^C, sent when ready is set"""
    if not WIN:
        p = subprocess.Popen([CLI] + args, cwd=cwd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=environment())
        check(ready.wait(60), "the server was asked"), time.sleep(pause), p.send_signal(signal.SIGINT)
        return p.wait(30)
    # the event goes to a console: one of its own, that nobody sees
    p = subprocess.Popen([sys.executable, "-I", "-c", STOPPER, CLI] + args, cwd=cwd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=environment(), creationflags=0x08000000)
    p.stdout.readline(), check(ready.wait(60), "the server was asked"), time.sleep(pause)
    out = p.communicate(b"\n", timeout=60)[0]
    return int(out or b"-1")


# ------------------------------------------------------------------ certificates: P-256 and X.509, enough for a test

P = 2 ** 256 - 2 ** 224 + 2 ** 192 + 2 ** 96 - 1
N = 0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551
G = (0x6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296, 0x4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5)


def plus(a, b):
    if a is None or b is None:
        return a or b
    if a[0] == b[0] and (a[1] + b[1]) % P == 0:
        return None
    m = (3 * a[0] * a[0] - 3) * pow(2 * a[1], P - 2, P) if a == b else (b[1] - a[1]) * pow(b[0] - a[0], P - 2, P)
    x = (m * m - a[0] - b[0]) % P
    return x, (m * (a[0] - x) - a[1]) % P


def times(k, a=G):
    r = None
    while k:
        r, a, k = plus(r, a) if k & 1 else r, plus(a, a), k >> 1
    return r


def der(tag, *parts):
    body = b"".join(parts)
    n = len(body)
    return bytes([tag]) + (bytes([n]) if n < 128 else bytes([129, n]) if n < 256 else bytes([130, n >> 8, n & 255])) + body


def number(v):
    return der(2, v.to_bytes(v.bit_length() // 8 + 1, "big"))


def dotted(s):
    v = [int(x) for x in s.split(".")]
    out = bytes([v[0] * 40 + v[1]])
    for x in v[2:]:
        part = [x & 127]
        while x > 127:
            x >>= 7
            part.append(x & 127 | 128)
        out += bytes(reversed(part))
    return der(6, out)


def pem(kind, data):
    import base64
    s = base64.b64encode(data).decode()
    return "-----BEGIN %s-----\n%s\n-----END %s-----\n" % (kind, "\n".join(s[i:i + 64] for i in range(0, len(s), 64)), kind)


class Cert(object):
    def __init__(self, name, issuer=None, ca=False, names=(), start=-1, end=3650):
        self.key, self.name = secrets.randbelow(N - 1) + 1, der(0x30, der(0x31, der(0x30, dotted("2.5.4.3"), der(12, name.encode()))))
        issuer = issuer or self
        x, y = times(self.key)
        point = b"\4" + x.to_bytes(32, "big") + y.to_bytes(32, "big")
        algorithm = der(0x30, dotted("1.2.840.10045.4.3.2"))
        day = lambda d: der(24, time.strftime("%Y%m%d%H%M%SZ", time.gmtime(time.time() + d * 86400)).encode()) if time.gmtime(time.time() + d * 86400)[0] >= 2050 else der(23, time.strftime("%y%m%d%H%M%SZ", time.gmtime(time.time() + d * 86400)).encode())
        ext = lambda which, critical, v: der(0x30, dotted(which), der(1, b"\xff") if critical else b"", der(4, v))
        exts = [ext("2.5.29.19", True, der(0x30, der(1, b"\xff") if ca else b"")), ext("2.5.29.15", True, der(3, b"\2\4" if ca else b"\7\x80"))]
        if not ca:
            exts += [ext("2.5.29.37", False, der(0x30, dotted("1.3.6.1.5.5.7.3.1"))), ext("2.5.29.17", False, der(0x30, *[der(0x87, bytes(int(b) for b in n.split("."))) if n[0].isdigit() else der(0x82, n.encode()) for n in names]))]
        body = der(0x30, der(0xa0, number(2)), number(secrets.randbits(60) + 1), algorithm, issuer.name, der(0x30, day(start), day(end)), self.name, der(0x30, der(0x30, dotted("1.2.840.10045.2.1"), dotted("1.2.840.10045.3.1.7")), der(3, b"\0" + point)), der(0xa3, der(0x30, *exts)))
        k = secrets.randbelow(N - 1) + 1
        r = times(k)[0] % N
        s = pow(k, N - 2, N) * (int.from_bytes(hashlib.sha256(body).digest(), "big") + r * issuer.key) % N
        self.pem = pem("CERTIFICATE", der(0x30, body, algorithm, der(3, b"\0" + der(0x30, number(r), number(s)))))
        self.key_pem = pem("EC PRIVATE" + " KEY", der(0x30, number(1), der(4, self.key.to_bytes(32, "big")), der(0xa0, dotted("1.2.840.10045.3.1.7")), der(0xa1, der(3, b"\0" + point))))


def part_tls():
    top = area("tls")
    root, other = Cert("Test Root", ca=True), Cert("Other Root", ca=True)
    names = ("localhost", "127.0.0.1")
    write(top, "root.pem", root.pem), write(top, "other.pem", other.pem)
    good = history([("100644", "a.txt", b"a\n")])

    def serve(cert, **how):
        write(top, "leaf.pem", cert.pem), write(top, "leaf.key", cert.key_pem)
        c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        c.load_cert_chain(os.path.join(top, "leaf.pem"), os.path.join(top, "leaf.key"))
        if how.pop("old", None):
            c.maximum_version = ssl.TLSVersion.TLSv1_2
        return server(*good, context=c, **how)
    ca = ["-c", "http.sslCAInfo=" + os.path.join(top, "root.pem").replace("\\", "/")]
    s, cls, url = serve(Cert("localhost", root, names=names))
    want(run(top, *(ca + ["clone", url, "c1"])), 0, None, None, "a certificate that is right"), check(read(top, "c1/a.txt") == b"a\n" and cls.seen, "what came over TLS")
    want(run(top, "clone", url.replace("127.0.0.1", "localhost"), "c2", env={"GIT_SSL_CAINFO": os.path.join(top, "root.pem")}), 0, None, None, "GIT_SSL_CAINFO")
    del cls.seen[:]
    for args, env, what in (([], {}, "an unknown root"), (["-c", "http.sslVerify=false"], {}, "http.sslVerify=false"), ([], {"GIT_SSL_NO_VERIFY": "1"}, "GIT_SSL_NO_VERIFY"), (["-c", "http.sslCAInfo=" + os.path.join(top, "other.pem").replace("\\", "/")], {}, "another root"), (["-c", "http.sslCAInfo=nope.pem"], {}, "no such file")):
        x = run(top, *(args + ["clone", url.replace("//", "//me:a-secret@"), "no"]), env=env)
        check(x.rc == 1 and b"error: " in x.err and b"a-secret" not in x.err and not os.path.exists(os.path.join(top, "no")), "%s is refused: %r" % (what, x))
    check(not cls.seen, "a request was sent to a server that is not trusted: %r" % cls.seen), s.shutdown()
    for cert, how, what in ((Cert("localhost", root, names=names, start=-30, end=-1), {}, "an expired certificate"), (Cert("localhost", root, names=names, start=2, end=30), {}, "one that is not valid yet"), (Cert("127.0.0.1", root, names=("example.com", "10.0.0.1")), {}, "one for another name"),
                            (Cert("localhost", names=names), {}, "one that is signed by itself"), (Cert("localhost", root, names=names), {"old": 1}, "TLS 1.2"), (Cert("localhost", Cert("Middle", other, ca=True), names=names), {}, "a chain that ends elsewhere")):
        s, cls, url = serve(cert, **how)
        x = run(top, *(ca + ["clone", url, "no"]))
        check(x.rc == 1 and b"error: " in x.err and not cls.seen and not os.path.exists(os.path.join(top, "no")), "%s is refused: %r" % (what, x)), s.shutdown()
    s2, cls2, url2 = server(*good)
    s, cls, url = serve(Cert("localhost", root, names=names), redirect=url2[:-6] + "PATH")
    x = run(top, *(ca + ["clone", url, "no"]))
    check(x.rc == 1 and cls.seen and not cls2.seen, "a redirect from https to http is refused: %r" % x), s.shutdown(), s2.shutdown()


# ------------------------------------------------------------------ other programs

def part_words():
    """words that mean nothing, as many as a command takes and more: a message and a status of the contract, never a crash"""
    odd = [("",), ("", ""), ("", "", ""), ("--", ""), ("origin", ""), ("origin", "+"), ("origin", ":"), ("origin", "^"), ("origin", "*"), ("origin", "tag"), ("+", "+"), (":", ":"), ("..", "..."), ("@{", "^{"), (":/", ":0:"), ("-", "-"), ("/", "\\"), ("a" * 5000, "b")]

    def one(command):
        top = area("words-" + command)
        r = small(top)
        run(top, "init", "-q", "--bare", "b.git"), run(r, "remote", "add", "origin", "../b.git"), run(r, "push", "-q", "origin", "main")
        for words in odd if command not in ("init", "clone", "push") else odd[:-2] + odd[-1:]:  # nothing is written to "/", not even by mistake
            v = run(r, command, *words, timeout=60)
            check(v.rc in (0, 1, 2) and (v.rc == 0 or v.err or v.out or command in ("config", "ls-remote", "diff", "cat-file", "rev-parse")), "%s %r: %r" % (command, [w[:20] for w in words], v))
        want(run(r, "fsck", "--strict"), 0, what="fsck after odd words for " + command)
    top = area("words-paths")
    r = small(top)  # an empty word, as from a variable that is not set, does not mean every file
    before = everything(r)
    for args in (["add", ""], ["add", "-A", ""], ["rm", "-r", ""], ["rm", "-r", "--cached", "--", ""], ["commit", "-m", "x", ""], ["checkout", "--", ""], ["restore", ""], ["reset", "--", ""], ["mv", "", "z"], ["status", ""], ["diff", "--", ""], ["log", "--", ""], ["ls-files", ""], ["archive", "HEAD", ""]):
        want(run(r, *args), 2, b"^$", b"an empty word is no path", " ".join(args))
    check(everything(r) == before, "an empty path has changed something")
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        list(pool.map(one, COMMANDS))


SOME = {  # options of git that a command here takes, or half of them, or none
    "": "--json -q -v -n -f -a -d -s -z -p --all --nope --quiet= --",
    "add": "-A -u -N --chmod=+x --chmod=-", "branch": "-r -m -M -D -u --merged --contains --sort=-refname --show-current", "commit": "-m -F --amend --allow-empty --author= --date=now --no-edit", "config": "--list --get --get-all --unset --add --global --type=bool --default",
    "diff": "--cached --stat --stat=9,1 --name-status --color=always --color=x -U -U0 -M90% -w -R --abbrev=99 --diff-filter=q --exit-code", "log": "--oneline --graph --stat -p -5 -n --format=%C( --format=%H%x00%q%% --format= --date=format:%Y%% --since=never --skip=99999999999999 --grep=x --reverse",
    "ls-files": "-o -s -m -t --exclude-standard --error-unmatch", "reset": "--hard --soft --mixed=x", "restore": "--staged --source= --source=HEAD~1", "rev-parse": "--short=0 --short=99 --abbrev-ref --verify --show-toplevel --git-path", "status": "--porcelain=v2 --ignored -b -uall -ux",
    "switch": "-c -C --detach --orphan", "checkout": "-b -B --detach --orphan --ours", "tag": "-m -l --sort=x -d --points-at", "archive": "--format=tar --format= --prefix=../ -o", "cat-file": "-t -e", "clone": "--depth=0 --bare -b", "fetch": "--depth=1 --prune --unshallow -t", "push": "--force-with-lease= --tags --delete -u"}
SOME["show"], SOME["pull"] = SOME["log"], SOME["fetch"]
# options that take the next word as their value, here or there: "--json" is only a word then
TAKES = "-m -F -o -b -B -c -C -n -s -t -u -U --contains --default --git-path --merged --orphan --points-at".split()
# a value may be taken for the place of a new repository: none is absolute, "\\" alone neither, and "../" leads to the area of the part at most
VALUES = ["", "HEAD", "HEAD~1", "main", "topic", "HEAD:a.txt", ":a.txt", "@{-1}", "@{99}", "HEAD^2", "HEAD^{/x", ":/first", "main..topic", "...", "^main", "a.txt", "d/", "../x", "*", "[a", "x\\", ":(glob)**", ":!a.txt", ":(", "-1", "99999999999999999999", "refs/heads/", "a.lock", "=", "user.name", "a.b.c", "tar",
          "A <", "\u4e2d", "a b\tc\nd", "%s%n", "https://", "ssh://x/y", "../b.git", "origin", "+main:main", "*:*", "refs/*:refs/*", "4b825dc642cb6eb9a060e54bf8d69288fbee4904", "0" * 40, "f" * 40]


def part_mixed():
    """options and values at random, together with others: whatever comes of it, the status is 0, 1 or 2 and the repository stays whole"""
    seed = secrets.randbelow(1 << 30)

    def one(k):
        rnd, top, done = random.Random(seed + k), area("mixed-%d" % k), []
        for n in range(150):
            if n % 30 == 0:
                rmtree(top), os.makedirs(top), done.clear()
                r = small(top)
                run(top, "init", "-q", "--bare", "b.git"), run(r, "remote", "add", "origin", "../b.git"), run(r, "push", "-q", "origin", "main"), run(r, "branch", "topic")
                write(r, "a.txt", "changed\n"), write(r, "new", "n\n")
            command = rnd.choice(COMMANDS)
            args = [command]
            for _ in range(rnd.randrange(4)):
                args.append(rnd.choice((SOME[""] + " " + SOME.get(command, "")).split()))
                args += [rnd.choice(VALUES)] if rnd.random() < .4 else []
            args += [rnd.choice(VALUES) for _ in range(rnd.randrange(3))]
            done.append(args)
            v = run(r, *args, timeout=60)
            if not check(v.rc in (0, 1, 2), "seed %d: %r: %r" % (seed + k, done, v)):
                return
            before = args[:args.index("--") if "--" in args else None]
            if any(b == "--json" and a not in TAKES for a, b in zip(before, before[1:])) and "--help" not in args:
                check(v.out.startswith(b'{"schema":"acuens-git/1"') and v.out.count(b"\n") == 1, "seed %d: %r: %r" % (seed + k, args, v))
            if n % 30 == 29:
                want(run(r, "fsck", "--strict"), 0, what="seed %d: fsck after %r" % (seed + k, done))
    roots = [p for p in (os.path.abspath(os.sep), os.path.dirname(WORK)) if not os.path.exists(os.path.join(p, ".git"))]
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        list(pool.map(one, range(6)))
    check(not [p for p in roots if os.path.exists(os.path.join(p, ".git"))], "seed %d: a repository was made outside of the test's directory" % seed)


def part_nonet():
    top = area("nonet")
    if not NONET:
        return
    r = os.path.join(top, "r")
    want(run(top, "--selftest", exe=NONET), 0, rb"ok", b"", "--selftest without network support")
    want(run(top, "init", "-b", "main", "r", exe=NONET), 0), write(r, "a", "a\n"), want(run(r, "add", "a", exe=NONET), 0), want(run(r, "commit", "-m", "x", exe=NONET), 0, rb"x")
    check(run(r, "log", exe=NONET).out == run(r, "log").out, "log"), want(run(r, "fsck", exe=NONET), 0, rb"^$", b"", "fsck"), want(run(r, "gc", exe=NONET), 0), want(run(r, "status", "-s"), 0, rb"^$", b"", "the other program after gc")
    usage = run(top, "--help", exe=NONET).out
    for c in ("clone", "fetch", "pull", "push", "ls-remote", "remote"):
        want(run(r, c, "x", exe=NONET), 2, rb"^$", rb"without network support", "%s without network support" % c), check(b"\n  %s " % c.encode() not in usage, "--help without network support: %s" % c)


def part_twins():
    top = area("twins")
    if not CLI2:
        return
    text = "".join("line %d of %d\n" % (i * 7919 % 997, i) for i in range(3000))
    steps = [["init", "-b", "main", "."], ("a.txt", text), ("d/b.bin", bytes(range(256)) * 90), ["add", "-A"], ["status"], ["commit", "-m", "first"], ("a.txt", text.replace("line 5", "row 5")), ("n", "n\n"), ["diff"], ["diff", "--stat"], ["status", "-s"], ["add", "-A"], ["commit", "-m", "second"], ["log", "-p"], ["log", "--stat", "--format=fuller"], ["--json", "log"], ["branch", "side", "HEAD^"], ["branch", "-v"], ["tag", "-a", "v1", "-m", "words"], ["show", "v1"], ["checkout", "side"], ["ls-files", "-s"], ["archive", "--format=tar.gz", "main"], ["cat-file", "-p", "main^{tree}"], ["gc"], ["fsck"], ["clone", "--bare", ".", "copy.git"], ["--git-dir=copy.git", "log", "--all", "--oneline"], ["ls-remote", "copy.git"], ["--help"], ["nonsense"], ["--selftest"], ["diff", "nope"]]
    for step in steps:
        got = []
        for name, exe in (("twin-1", CLI), ("twin-2", CLI2)):
            r = os.path.join(top, name)
            if isinstance(step, tuple):
                write(r, *step)
                continue
            os.makedirs(r, exist_ok=True)
            x = run(r, *step, exe=exe)
            got.append((x.rc, x.out.replace(name.encode(), b"twin"), x.err.replace(name.encode(), b"twin")))
        check(not got or got[0] == got[1], "%r: the two programs differ" % (step,))
    a, b = everything(os.path.join(top, "twin-1")), everything(os.path.join(top, "twin-2"))
    differ = sorted(f for f in set(a) | set(b) if a.get(f, b"").replace(b"twin-1", b"twin") != b.get(f, b"").replace(b"twin-2", b"twin") and not f.endswith("/index") and "/logs/" not in f)
    check(not differ, "the two programs wrote other files: %r" % differ[:9])


def link(target, path):
    """a link to a directory; on Windows a junction, which every user may make"""
    if WIN:
        import _winapi
        _winapi.CreateJunction(target, path)
    else:
        os.symlink(target, path)


def part_audit():
    top = area("audit")
    # A-P0-2: a file that is moved "into" a link to a directory lands outside, on top of what is there
    r, out = small(top, "mv"), os.path.join(top, "outside")
    write(out, "target", "theirs\n"), write(out, "d/x", "theirs\n")
    link(out, os.path.join(r, "way")), link(os.path.join(r, ".git"), os.path.join(r, "inside")), link(os.path.join(r, "d"), os.path.join(r, "near"))
    listed, before = run(r, "ls-files", "-s").out, everything(top)
    for args in (["a.txt", "way/target"], ["a.txt", "way/new"], ["a.txt", "way/d/x"], ["a.txt", "way"], ["a.txt", "way/"], ["d", "way/d2"], ["a.txt", "inside/config"], ["a.txt", "inside/new"], ["a.txt", "near/b"], ["near/b", "b"], ["way/target", "stolen"], ["a.txt", "d/b", "way"], ["way/target", "way/other"]):
        for more in ([], ["-f"], ["-n"], ["--json"]):
            if more == ["-f"] and args == ["a.txt", "way"] and not WIN:
                continue  # below: it takes the place of the link
            x = run(r, "mv", *(more + args))
            check(x.rc == 1 and everything(top) == before and run(r, "ls-files", "-s").out == listed, "A-P0-2: mv %s: %r" % (" ".join(more + args), x))
    want(run(r, "mv", "a.txt", "d/a.txt"), 0, None, None, "A-P0-2: a real directory"), check(read(r, "d/a.txt") == b"one\n2\n" and read(out, "target") == b"theirs\n", "A-P0-2: mv does what it should")
    if not WIN:
        link(out, os.path.join(r, "spot")), want(run(r, "mv", "-f", "d/a.txt", "spot"), 0, None, None, "A-P0-2: in place of a link")
        check(not os.path.islink(os.path.join(r, "spot")) and read(r, "spot") == b"one\n2\n" and sorted(os.listdir(out)) == ["d", "target"] and read(out, "target") == b"theirs\n", "A-P0-2: mv -f replaces the link, not what it leads to")
    for name in ("way", "inside", "near"):  # not what they lead to
        (os.rmdir if WIN else os.unlink)(os.path.join(r, name))

    # B-P0-04: a redirect to another place, which then asks for a password
    good = history([("100644", "a.txt", b"a\n")])
    secret, other = b"Top-Secret", b"Not-For-You"
    there, seen, far = server(*good, user=b"nobody:knows")
    here, _, url = server(*good, moved=("/old/", far[:-5]))
    asked = os.path.join(top, "asked")
    helper = "!echo asked-$1 >> '%s'; cat >> '%s'; echo username=me; echo password=%s; :" % (asked.replace(os.sep, "/"), asked.replace(os.sep, "/"), other.decode())
    site, old = url[:-6], url[:-5] + "old/r.git"
    basic = "Authorization: Basic " + base64.b64encode(b"me:" + secret).decode()
    for what, args, env, u in (("GIT_PASSWORD", [], {"GIT_USERNAME": "me", "GIT_PASSWORD": secret.decode()}, old), ("the password of the URL", [], {}, old.replace("//", "//me:%s@" % secret.decode())), ("GIT_PASSWORD, a user in the URL", [], {"GIT_PASSWORD": secret.decode()}, old.replace("//", "//me@")),
                               ("a helper for the first place", ["-c", "credential.%s.helper=%s" % (site, helper)], {}, old), ("a helper for the first URL", ["-c", "credential.%s.helper=%s" % (old, helper)], {}, old),
                               ("a header for the first place", ["-c", "http.%s.extraHeader=%s" % (site, basic)], {}, old), ("GH_TOKEN", [], {"GH_TOKEN": secret.decode()}, old)):
        for args2 in (["ls-remote", u], ["clone", u, "got"]):
            del seen.seen[:]
            x = run(top, *(args + args2), env=env, timeout=60)
            sent = " ".join(str(h) for _, h in seen.seen)
            check(x.rc == 1 and seen.seen and "Authorization" not in sent and "Basic" not in sent, "B-P0-04: %s was sent to another place: %r, %s" % (what, x, sent))
            check(not os.path.exists(asked) and not os.path.exists(os.path.join(top, "got")) and secret not in x.out + x.err, "B-P0-04: %s: %r" % (what, x))
    # ... but one that the user has named for the second place is asked, and about that place
    seen.how["user"] = b"me:" + other
    want(run(top, "-c", "credential.%s.helper=%s" % (far[:-6], helper), "ls-remote", old, env={"GIT_USERNAME": "me", "GIT_PASSWORD": secret.decode()}), 0, rb"refs/heads/main", rb"^warning: redirected to [^\n]*\n$", "B-P0-04: a helper for the second place")
    check(b"host=" + far[7:-6].encode() + b"\n" in read(top, "asked") and b"path" not in read(top, "asked") and base64.b64encode(b"me:" + secret).decode() not in str(seen.seen), "B-P0-04: what the helper is asked: %r" % read(top, "asked"))
    here.shutdown(), there.shutdown()
    # ... and at the same place the password goes on being good
    here, cls, url = server(*good, user=b"me:" + secret, moved=("/old/", "/"))
    want(run(top, "ls-remote", url[:-5] + "old/r.git", env={"GIT_USERNAME": "me", "GIT_PASSWORD": secret.decode()}), 0, rb"refs/heads/main", rb"^warning: redirected to [^\n]*\n$", "B-P0-04: a redirect within one place"), here.shutdown()

    # B-P1-01: no password in .git/config, whatever has put the URL there
    r = small(top, "disk")
    s, cls, url = server(*good)
    full, token = url.replace("//", "//me:%s@" % secret.decode()), url.replace("//", "//%s@" % secret.decode())
    for args in (["push", "-u", full, "main"], ["--json", "push", "-u", full, "main"], ["push", "-u", token, "main"], ["-c", "url.%s.pushInsteadOf=short:" % full[:-5], "push", "-u", "short:r.git", "main"], ["-c", "url.%s.insteadOf=short:" % full[:-5], "push", "-u", "short:r.git", "main"],
                 ["remote", "add", "one", full], ["--json", "remote", "add", "two", token], ["remote", "set-url", "one", full], ["--json", "remote", "set-url", "one", token], ["remote", "set-url", "--push", "two", full], ["fetch", full], ["fetch", "one"], ["push", "two", "main"]):
        x = run(r, *args)
        check(x.rc == 0 and secret not in x.out + x.err and (args[0] != "--json" or not x.err), "B-P1-01: %s: %r" % (args, x))
        check(not [f for f, data in everything(r).items() if secret in data], "B-P1-01: %s: the password is in %r" % (args, [f for f, data in everything(r).items() if secret in data]))
        x = js(r, "config", "--list")
        check(secret.decode() not in json.dumps(x), "B-P1-01: %s: config --list --json: %r" % (args, x))
        if "push" in args[:4] and "-u" in args:
            want(run(r, "config", "branch.main.remote"), 0, b"^" + re.escape("short:r.git" if "short:r.git" in args else url).encode() + b"\n$", b"", "B-P1-01: the upstream")
    want(run(r, "remote", "-v"), 0, re.escape(url).encode(), b"", "B-P1-01: the URL without it"), check(run(r, "remote", "get-url", "--push", "two").out == url.encode() + b"\n", "B-P1-01: --push")
    s.shutdown()


PARTS = ["options", "words", "mixed", "json", "locks", "evil", "audit", "tls", "nonet", "twins"]


def main():
    global CLI, CLI2, NONET, WORK
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cli", required=True), ap.add_argument("--cli2"), ap.add_argument("--nonet"), ap.add_argument("--work", default="build/cli"), ap.add_argument("parts", nargs="*", metavar="PART")
    a = ap.parse_args()
    parts = a.parts or PARTS
    if [p for p in parts if p not in PARTS]:
        ap.error("the parts are " + ", ".join(PARTS))
    CLI, CLI2, NONET, WORK = os.path.abspath(a.cli), a.cli2 and os.path.abspath(a.cli2), a.nonet and os.path.abspath(a.nonet), os.path.realpath(a.work)
    os.makedirs(os.path.join(WORK, "home"), exist_ok=True)
    start, times_ = time.time(), []

    def one(name):
        t = time.time()
        try:
            globals()["part_" + name]()
        except Exception:
            import traceback
            check(False, "%s: %s" % (name, traceback.format_exc()))
        times_.append("%s %.0f s" % (name, time.time() - t))
    threads = [threading.Thread(target=one, args=(p,)) for p in parts]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    print("cli_test: %d checks, %d failed (%s; %.0f s)" % (COUNT[0], len(FAILS), ", ".join(times_), time.time() - start))
    return 1 if FAILS else 0


if __name__ == "__main__":
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
    sys.exit(main())
