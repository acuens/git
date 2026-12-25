#!/usr/bin/env python3
"""interop_parity.py - acuens-git against the git that is installed, both ways.

    interop_parity.py --cli PROGRAM [--work DIR] [--seed N] [PART]...

    twin     one list of commands run by both programs, each in its own copy: the same output, exit status,
             index, refs and objects after every step
    walk     the same with random edits and random commands
    diffs    random files and options: diff, --stat, --numstat, --name-status byte for byte
    paths    UTF-8 names, symbolic links, 0755, CRLF and .gitattributes
    ignore   random .gitignore files and trees
    packs    what git packs (OFS and REF deltas, thin, idx, alternates, packed-refs, merges) read here, and back
    revs     revisions, ranges, formats of log
    archive  tar byte for byte, tar.gz after gunzip
    local    clone, fetch, pull, push between directories and file://
    http     the same through git http-backend and this script's web server: protocol 2 and 1, passwords,
             redirects, broken answers
    config   files written by one and read by the other
    audit    what two audits of 1.0.0 have found, with their numbers, where git has something to say about it

git fsck --full --strict has to be silent about everything that acuens-git has written. Python standard
library only; the only network is 127.0.0.1.
"""
import argparse
import base64
import concurrent.futures
import gzip
import http.server
import os
import random
import re
import shutil
import stat
import subprocess
import sys
import threading
import time

WIN = os.name == "nt"
CLI, WORK, GIT, SEED = "", "", "git", 1
FAILS, COUNT = [], [0]
CLOCK = [1700000000]
FULL = os.environ.get("AGIT_PARITY_FULL") == "1"


def check(ok, msg):
    COUNT[0] += 1
    if not ok:
        FAILS.append(msg)
        print("FAIL " + msg, flush=True)
    return ok


def environment(extra=None):
    e = {k: v for k, v in os.environ.items() if not k.startswith("GIT_") and k not in ("GH_TOKEN", "NO_COLOR", "COLUMNS", "XDG_CONFIG_HOME", "EMAIL")}
    home = os.path.join(WORK, "home")
    date = "%d +0100" % CLOCK[0]
    e.update(HOME=home, USERPROFILE=home, GIT_CONFIG_NOSYSTEM="1", LC_ALL="C", LANG="C", TZ="UTC", GIT_TERMINAL_PROMPT="0", GIT_AUTHOR_NAME="A U Thor", GIT_AUTHOR_EMAIL="author@example.com",
             GIT_COMMITTER_NAME="C O Mitter", GIT_COMMITTER_EMAIL="committer@example.com", GIT_AUTHOR_DATE=date, GIT_COMMITTER_DATE=date, GIT_PAGER="cat", MSYS="winsymlinks:sys", MSYS2_ARG_CONV_EXCL="*")
    e.update(extra or {})
    return e


class Done(object):
    def __init__(self, rc, out, err):
        self.rc, self.out, self.err = rc, out, err

    def __repr__(self):
        return "status %d, out %r, err %r" % (self.rc, self.out[-1500:], self.err[-600:])


def command(args):
    """for Windows every argument in quotes: a git of MSYS2 would expand braces and stars of the others"""
    return " ".join('"' + re.sub(r'(\\*)("|$)', lambda m: m.group(1) * 2 + ("\\" if m.group(2) else "") + m.group(2), x) + '"' for x in args) if WIN else list(args)


def run(program, args, cwd, data=b"", env=None):
    p = subprocess.run(command([program] + list(args)), input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=cwd, env=environment(env), timeout=300)
    return Done(p.returncode, p.stdout, p.stderr)


def ag(cwd, *args, **kw):
    return run(CLI, args, cwd, **kw)


def gt(cwd, *args, **kw):
    return run(GIT, args, cwd, **kw)


def ok(done, what):
    check(done.rc == 0, "%s: %r" % (what, done))
    return done


def bad(done, what):
    check(done.rc == 1, "%s should fail: %r" % (what, done))
    return done


def write(root, path, data, mode=None):
    p = os.path.join(root, *path.split("/"))
    os.makedirs(os.path.dirname(p), exist_ok=True)
    if os.path.lexists(p):
        os.remove(p)
    with open(p, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())
    if mode:
        os.chmod(p, mode)


def read(root, path):
    with open(os.path.join(root, *path.split("/")), "rb") as f:
        return f.read()


def force(fn, path, _):
    os.chmod(path, stat.S_IWRITE)
    fn(path)


def rmtree(path):
    if os.path.lexists(path):
        shutil.rmtree(path, onerror=force)


def first_difference(a, b):
    x, y = a.split(b"\n"), b.split(b"\n")
    for i in range(max(len(x), len(y))):
        p, q = x[i] if i < len(x) else None, y[i] if i < len(y) else None
        if p != q:
            return "line %d\n   ours   %r\n   theirs %r" % (i + 1, p, q)
    return "none"


def plain(text):
    """without colors: where they begin and end is different in every version of git"""
    return re.sub(rb"\x1b\[[0-9;]*m", b"", text)


def same(what, ours, theirs):
    return check(ours == theirs, "%s: %s" % (what, first_difference(ours, theirs)))


def fsck(root, what):
    r = gt(root, "fsck", "--full", "--strict", "--no-dangling")
    check(r.rc == 0 and not r.out.strip() and not r.err.strip(), "%s: git fsck: %r" % (what, r))


def area(name):
    d = os.path.join(WORK, name)
    rmtree(d)
    os.makedirs(d)
    return d


CONFIG = [("core.autocrlf", "false"), ("core.eol", "lf"), ("core.filemode", "false" if WIN else "true"), ("core.symlinks", "false" if WIN else "true"), ("gc.auto", "0"), ("advice.detachedHead", "false")]


def new_repo(root, how, *args):
    os.makedirs(root, exist_ok=True)
    ok(how(root, "init", "-q", "-b", "main", *args), "init")
    for k, v in CONFIG:
        ok(gt(root, "config", k, v), "config " + k)


class Twin(object):
    """two working trees: whatever is done, is done to a by acuens-git and to b by git"""

    def __init__(self, name):
        self.name, self.log = name, []
        top = area(name)
        self.a, self.b = os.path.join(top, "ours", "r"), os.path.join(top, "git", "r")
        new_repo(self.a, ag), new_repo(self.b, gt)

    def do(self, fn):
        fn(self.a), fn(self.b)

    def put(self, path, data, mode=None):
        self.log.append("put %s (%d bytes)" % (path, len(data)))
        self.do(lambda r: write(r, path, data, mode))

    def rm(self, path):
        self.log.append("rm " + path)
        self.do(lambda r: os.remove(os.path.join(r, *path.split("/"))))

    def what(self, args):
        return "%s: %s\n   after %s" % (self.name, " ".join(args), "; ".join(self.log[-6:]))

    def __call__(self, *args, **kw):
        """the same standard output and exit status; err=True: the same messages, too"""
        err, out, sub = kw.pop("err", False), kw.pop("out", True), kw.pop("sub", "")
        CLOCK[0] += 7
        x, y = ag(os.path.join(self.a, sub), *args, **kw), gt(os.path.join(self.b, sub), *args, **kw)
        what = self.what(args)
        good = check(x.rc == y.rc or (x.rc != 0 and y.rc != 0 and "--exit-code" not in args), "%s: status\n   ours   %r\n   theirs %r" % (what, x, y))
        if good and out and x.rc == 0:
            good = same(what, plain(x.out), plain(y.out))
        if good and err:
            same(what + " (messages)", x.err, y.err)
        self.log.append(" ".join(args))
        return x, y

    def state(self, deep=False):
        for args in (["ls-files", "-s"], ["for-each-ref"], ["status", "--porcelain", "-b", "-uall"], ["rev-parse", "HEAD"], ["symbolic-ref", "-q", "HEAD"]):
            same(self.what(["state:"] + args), gt(self.a, *args).out, gt(self.b, *args).out)
        if deep:
            fsck(self.a, self.name)
            same(self.what(["reflog"]), gt(self.a, "reflog", "--format=%H %gs").out, gt(self.b, "reflog", "--format=%H %gs").out)


LONG = "".join("line %d of a longer file\n" % i for i in range(60))


def part_twin():
    t = Twin("twin")
    same("init: config", b"\n".join(sorted(gt(t.a, "config", "--local", "--list").out.split(b"\n"))), b"\n".join(sorted(gt(t.b, "config", "--local", "--list").out.split(b"\n"))))
    for args in (["status"], ["status", "-s", "-b"], ["log"], ["branch"], ["diff"], ["ls-files"], ["rev-parse", "HEAD"], ["tag"], ["show"]):
        t(*args)
    t.put("a.txt", "hello\n"), t.put("dir/sub/b.txt", LONG), t.put("dir/c.txt", "c\n"), t.put("empty", "")
    t.put("\u4e2d\u6587/\u6587\u4ef6.txt", "\u5185\u5bb9\n"), t.put("with space.txt", "s\n"), t.put("x.o", "o\n"), t.put(".gitignore", "*.o\nout/\n"), t.put("out/z", "z\n")
    t("status"), t("status", "-s"), t("status", "--ignored"), t("status", "-uall", "--porcelain", "-z"), t("status", "-uno"), t("status", "--short", "dir")
    t("add", "x.o"), t("add", "nothing-there"), t("add", "-n", "."), t("add", "-v", "a.txt"), t("add", "."), t("status"), t("status", "-s", "--ignored")
    t("add", "-f", "x.o"), t("commit", "-m", "first commit"), t.state(True)
    t("commit", "-m", "nothing"), t("commit", "--allow-empty", "-m", "empty"), t("commit", "--amend", "-m", "empty, amended", "--allow-empty"), t("log"), t("log", "--stat")
    t.put("a.txt", "hello\nworld\n"), t.put("dir/sub/b.txt", LONG.replace("line 7 ", "LINE 7 ").replace("line 40 of", "line 40 off")), t.rm("dir/c.txt"), t.put("new", "n")
    for args in (["diff"], ["diff", "--stat"], ["diff", "--name-only"], ["diff", "--name-status"], ["diff", "HEAD"], ["diff", "HEAD~1", "--", "a.txt"], ["diff", "--exit-code"], ["diff", "--quiet"], ["diff", "-U0"], ["diff", "--color=always"], ["diff", "--numstat"], ["diff", "--shortstat"], ["diff", "--raw"], ["diff", "-z", "--name-status"]):
        t(*args)
    t("add", "-u"), t("diff"), t("diff", "--cached"), t("diff", "--staged", "--stat"), t("status"), t("reset"), t("status", "-s"), t("add", "-A"), t("status", "-v") if FULL else None
    t("commit", "-m", "second\n\nwith a body\nof two lines", "--author", "Some One <some@example.com>", "--date", "2005-04-07T22:13:13+0200"), t.state(True)
    t("log", "-n", "1"), t("show"), t("show", "--stat"), t("show", "--name-only"), t("show", "HEAD:a.txt"), t("show", "HEAD^{tree}"), t("show", "HEAD:dir")
    t("mv", "a.txt", "dir/moved.txt"), t("mv", "dir/sub", "sub2"), t("status"), t("status", "-s"), t("diff", "--cached", "--stat"), t("diff", "--cached", "-M"), t("commit", "-q", "-m", "moved"), t("show", "--name-status"), t("log", "--name-status", "--oneline")
    t("mv", "nope", "x"), t("mv", "empty", "dir/moved.txt"), t("mv", "-f", "empty", "dir/moved.txt"), t("status", "-s"), t("reset", "--hard"), t("reset", "--hard", "HEAD~1"), t("status"), t.state()
    t("reset", "--soft", "HEAD~1"), t("status"), t("commit", "-m", "again"), t("reset", "--mixed", "HEAD~1"), t("status", "-s"), t("add", "."), t("commit", "-am", "and again"), t.state(True)
    t("branch", "topic"), t("branch", "topic"), t("branch", "-v"), t("branch", "other", "HEAD~1"), t("branch", "--show-current"), t("switch", "topic", err=True), t("status")
    t.put("t1", "one\n"), t("add", "t1"), t("commit", "-m", "on topic"), t("checkout", "main", err=True), t("branch", "-d", "topic"), t("branch", "-d", "other"), t("branch", "--merged"), t("branch", "--contains", "HEAD")
    t("checkout", "-b", "third", "topic", err=True), t("branch", "-m", "third", "renamed"), t("branch"), t("checkout", "HEAD~1", err=True), t("status"), t("branch"), t("branch", "-v"), t("log", "--oneline", "--decorate", "--all")
    t.put("d1", "detached\n"), t("add", "d1"), t("commit", "-m", "detached"), t("switch", "-c", "kept"), t("switch", "main"), t("switch", "nowhere"), t("switch", "-"), t("switch", "--detach", "main"), t("switch", "main"), t.state(True)
    t.put("a.txt", "changed\n"), t("switch", "topic"), t("status", "-s"), t("checkout", "a.txt"), t("checkout", "--", "a.txt"), t.put("dir/c2", "1\n"), t("add", "dir/c2"), t.put("dir/c2", "2\n"), t("status"), t("diff"), t("diff", "HEAD"), t("restore", "dir/c2"), t("status", "-s")
    t("restore", "--staged", "dir/c2"), t("status", "-s"), t("restore", "--source=HEAD~1", "."), t("status", "-s"), t("restore", "."), t("restore", "--source", "HEAD~1", "--staged", "--worktree", "."), t("status", "-s"), t("reset", "--hard"), t("reset", "--", "a.txt"), t("rm", "nope")
    t("rm", "--cached", "with space.txt"), t("status", "-s"), t("rm", "-r", "sub2"), t("rm", "-r", "dir"), t("status", "-s"), t("reset", "-q", "--hard"), t("rm", "dir"), t("rm", "-rf", "dir"), t("status"), t("commit", "-m", "removed"), t.state(True)
    t("tag", "v1.0"), t("tag", "-a", "-m", "release\n\nnotes", "v1.1"), t("tag", "v1.10", "HEAD~1"), t("tag", "v1.2", "HEAD~2"), t("tag", "v1.0"), t("tag", "-f", "v1.0", "HEAD~1"), t("tag"), t("tag", "-l", "v1.1*"), t("tag", "--sort=-v:refname"), t("tag", "--sort=version:refname"), t("tag", "-n"), t("tag", "-n2", "-l", "v1.1")
    t("show", "v1.1"), t("cat-file", "-p", "v1.1"), t("cat-file", "-t", "v1.1"), t("cat-file", "-s", "v1.1"), t("cat-file", "-p", "HEAD"), t("cat-file", "-p", "HEAD^{tree}"), t("cat-file", "-e", "HEAD"), t("cat-file", "-e", "HEAD~99"), t("tag", "-d", "v1.2"), t("tag", "-d", "v9"), t("log", "--decorate", "--oneline"), t.state(True)
    t("ls-files"), t("ls-files", "-s"), t("ls-files", "-z"), t("ls-files", "-o"), t("ls-files", "-o", "--exclude-standard"), t("ls-files", "-o", "-i", "--exclude-standard"), t("ls-files", "-m"), t("ls-files", "a.txt"), t("ls-files", "--error-unmatch", "zz")
    t("hash-object", "a.txt"), t("hash-object", "-w", "--stdin", data=b"some data\n"), t("hash-object", "--stdin", data=b""), t("hash-object", "-t", "tree", "--stdin", data=b"")
    t("rev-parse", "--is-inside-work-tree"), t("rev-parse", "--git-dir"), t("rev-parse", "--show-prefix", sub="out"), t("rev-parse", "--git-dir", "--is-bare-repository"), t("rev-parse", "--abbrev-ref", "HEAD"), t("rev-parse", "--short", "HEAD"), t("rev-parse", "--verify", "nonsense"), t("rev-parse", "--verify", "HEAD~1")
    t.put("sub/deep/f1", "1\n"), t.put("sub/f2", "2\n"), t("status", sub="sub"), t("status", "-s", sub="sub/deep"), t("add", ".", sub="sub/deep"), t("status", "-s", sub="sub"), t("diff", "--cached", "--stat", sub="sub"), t("ls-files", sub="sub"), t("add", "../f2", sub="sub/deep"), t("commit", "-m", "in a directory", sub="sub"), t("log", "--oneline", "--", ".", sub="sub"), t("show", "HEAD:./f2", sub="sub")
    # merges are made by git; everything that shows them is compared
    for r in (t.a, t.b):
        gt(r, "switch", "-q", "-c", "left"), write(r, "l", "l\n"), write(r, "sub/f2", "left\n"), gt(r, "add", "."), gt(r, "commit", "-qm", "left"), gt(r, "switch", "-q", "main")
        write(r, "r", "r\n"), write(r, "sub/f2", "right\n"), gt(r, "add", "."), gt(r, "commit", "-qm", "right"), gt(r, "merge", "left")
    t("status"), t("status", "-s"), t("ls-files", "-u"), t("diff", "--name-only"), t("diff", "--name-status"), t("commit", "-m", "too early"), t("switch", "left"), t.put("sub/f2", "both\n"), t("add", "sub/f2"), t("status"), t("commit", "-m", "merge left"), t.state(True)
    for args in (["log", "--oneline"], ["log"], ["log", "--stat"], ["log", "-p"], ["log", "--first-parent", "--oneline"], ["log", "--merges", "--oneline"], ["log", "--no-merges", "--oneline"], ["log", "--reverse", "--oneline"], ["log", "--oneline", "main..left"], ["log", "--oneline", "left..main"], ["log", "--oneline", "left...main"], ["log", "--oneline", "--", "sub/f2"],
                 ["log", "--oneline", "--", "a.txt"], ["log", "--oneline", "--skip=2", "-n", "3"], ["log", "--grep=on topic", "--all", "--oneline"], ["log", "--author=Some", "--oneline"], ["log", "--oneline", "--decorate=full"], ["diff", "HEAD^1", "HEAD"], ["diff", "HEAD^1...left"], ["diff", "left..main", "--stat"], ["log", "--format=%H %h %T %t %P %p %an %ae %at %ai %aI %cn %ce %ct %ci %s %b|%d %D", "--all"],
                 ["log", "--pretty=raw"], ["log", "--pretty=full"], ["log", "--pretty=fuller"], ["log", "--pretty=short"], ["log", "--format=format:%s"], ["log", "--format=tformat:%s%n%%"], ["log", "-3", "--date=iso"], ["log", "-3", "--date=short"], ["log", "-3", "--date=unix"], ["log", "-3", "--date=rfc"], ["log", "-3", "--date=iso-strict"], ["log", "-3", "--date=raw"]):
        t(*args)
    t.put("sub/f2", "x\n"), t("checkout", "-f", "main"), t("status", "-s"), t("checkout", "-B", "left", "main"), t("branch", "-D", "kept", "renamed"), t("checkout", "main", "--", "a.txt"), t("checkout", "HEAD~3", "--", "sub"), t("status", "-s"), t("reset", "--hard"), t.state(True)
    t.put("f/g", "directory\n"), t("add", "f/g"), t("commit", "-m", "f is a directory"), t("rm", "-q", "f/g"), t.put("f", "file\n"), t("status", "-s"), t("add", "f"), t("status", "-s"), t("commit", "-m", "f is a file"), t("checkout", "-q", "HEAD~1"), t.state(), t("checkout", "-q", "main"), t.state(True)
    t.put("meant", "m\n"), t.put("a.txt", "not staged\n"), t("add", "-N", "."), t("status", "-s"), t.rm("a.txt"), t("add", "-N", "-A"), t("status", "-s"), t("reset", "--hard"), t.put("meant", "m\n"), t("add", "-N", "meant"), t("status", "-s"), t("diff"), t("ls-files", "-s"), t.state(True), t("commit", "-m", "not yet", "--allow-empty"), t("add", "meant"), t("commit", "-m", "meant"), t.state(True)
    ok(ag(t.a, "gc"), "gc"), fsck(t.a, "after gc"), t("log", "--all", "--oneline"), t.state(True)
    ok(gt(t.a, "gc", "-q", "--prune=now"), "git gc"), gt(t.b, "gc", "-q", "--prune=now"), t("log", "--all", "-p"), t("status"), t.state(True)
    ok(ag(t.a, "fsck", "--strict"), "fsck")


def part_walk():
    for k in range(6 if FULL else 3):
        rnd = random.Random(SEED * 1000 + k)
        t = Twin("walk%d" % k)
        names = ["f%d" % i for i in range(5)] + ["d/%d.c" % i for i in range(4)] + ["d/e/%d" % i for i in range(4)] + ["d-e", "d.x", "\u00e4/\u00f6.txt", "z z", "g/h/i/j"]
        branches, live = ["main"], set()
        t.put("f0", "start\n"), live.add("f0"), t("add", "."), t("commit", "-m", "start")

        def content():
            n = rnd.choice([0, 1, 3, 30, 200])
            return "".join("%s\n" % rnd.choice(["", "a", "b", "{", "}", "    return 0;", "x = %d" % rnd.randrange(9)]) for _ in range(n)) + rnd.choice(["", "no newline"])

        for step in range(60):
            what = rnd.randrange(14)
            here = [n for n in names if os.path.isfile(os.path.join(t.a, *n.split("/")))]
            if what < 4:
                t.put(rnd.choice(names), content())
            elif what == 4 and here:
                t.rm(rnd.choice(here))
            elif what == 5:
                t("add", rnd.choice(["-A", "-u", "."]))
            elif what == 6 and here:
                t("add", rnd.choice(here))
            elif what == 7:
                t("commit", "-m", "step %d" % step, *(["-a"] if rnd.random() < .5 else []))
            elif what == 8:
                b = "b%d" % step
                branches.append(b)
                t("switch", "-c", b)
            elif what == 9:
                t(rnd.choice(["switch", "checkout"]), rnd.choice(branches))
            elif what == 10:
                t("reset", rnd.choice(["--soft", "--mixed", "--hard"]), rnd.choice(["HEAD", "HEAD~1", rnd.choice(branches)]))
            elif what == 11 and here:
                t("mv", rnd.choice(here), rnd.choice(names))
            elif what == 12 and here:
                t("rm", *(["--cached"] if rnd.random() < .5 else ["-f"]) + [rnd.choice(here)])
            elif what == 13:
                t("restore", *(["--staged"] if rnd.random() < .5 else []) + ["--source=" + rnd.choice(branches), "."])
            t("status"), t("diff", rnd.choice(["--stat", "-p", "--name-status", "--raw"]), *rnd.choice([[], ["--cached"], ["HEAD"], [rnd.choice(branches)]]))
            if step % 10 == 9:
                t.state()
                if step % 20 == 19:
                    ok(ag(t.a, "gc", "--prune=now"), "gc")
        t("log", "-p", "--all"), t("log", "--stat", "--all"), t.state(True)


def part_diffs():
    rnd = random.Random(SEED)
    t = Twin("diffs")
    n = 260 if FULL else 130
    words = ["int f(void) {", "}", "{", "", "    return x;", "\tif (a) b();", "end", "x", "y", "#define A 1", "static int g(int a)", "    ", "\u4e2d\u6587", "a b  c"]
    olds = {}

    def line():
        return rnd.choice(words) + (str(rnd.randrange(30)) if rnd.random() < .4 else "")

    for i in range(n):
        size = rnd.choice([0, 1, 2, 5, 20, 80, 400, 3000 if i % 40 == 0 else 60])
        olds[i] = [line() for _ in range(size)]
        t.put("d%d/f%d.c" % (i % 7, i), "\n".join(olds[i]) + ("\n" if olds[i] and rnd.random() < .9 else ""))
    t.put("bin", bytes(range(256)) * 20), t.put("gone", "g\n"), t.put("crlf", "a\r\nb\r\n")
    t("add", "."), t("commit", "-qm", "old")
    for i in range(n):
        x = list(olds[i])
        for _ in range(rnd.choice([0, 1, 1, 2, 5, 25])):
            at, k = rnd.randrange(len(x) + 1), rnd.choice([1, 1, 2, 6, 30])
            how = rnd.randrange(4)
            if how == 0:
                x[at:at + k] = []
            elif how == 1:
                x[at:at] = [line() for _ in range(k)]
            elif how == 2:
                x[at:at + k] = [line() for _ in range(k)]
            else:
                x[at:at] = x[max(0, at - k):at]
        t.put("d%d/f%d.c" % (i % 7, i), "\n".join(x) + ("\n" if x and rnd.random() < .9 else ""))
    t.put("bin", bytes(range(255)) * 20), t.rm("gone"), t.put("crlf", "a\nb\r\n")
    for i in range(0, n, 9):  # renames, some with changes
        p = "d%d/f%d.c" % (i % 7, i)
        t.do(lambda r: (os.makedirs(os.path.join(r, "new"), exist_ok=True), os.rename(os.path.join(r, *p.split("/")), os.path.join(r, "new", "g%d.c" % i))))
    for args in ([], ["-U0"], ["-U1"], ["-U10"], ["--stat"], ["--numstat"], ["--name-status"], ["--color=always"]):
        t("diff", *args)
    t("add", "-A")
    for args in ([], ["--stat"], ["--numstat"], ["--shortstat"], ["--summary"], ["--name-status"], ["--raw"], ["--no-renames", "--stat"], ["--stat", "-p"], ["--", "d1", "new"]):
        t("diff", "--cached", *args)
    t("status"), t("commit", "-m", "new"), t("show", "--stat"), t("diff", "HEAD", "HEAD~1"), t("log", "-p", "--stat"), t.state(True)


def part_paths():
    t = Twin("paths")
    top = os.path.dirname(os.path.dirname(t.a))
    t.put("build.sh", "#!/bin/sh\necho hi\n", 0o755), t.put("\u4e2d\u6587 \u76ee\u5f55/\u6587\u4ef6.txt", "\u4f60\u597d\n"), t.put("emoji-\U0001f600.txt", "e\n"), t.put("lf.txt", "a\nb\n"), t.put("crlf.txt", "a\r\nb\r\n")
    t("add", ".")
    link = gt(t.a, "hash-object", "-w", "--stdin", data=b"build.sh").out.decode().strip()
    gt(t.b, "hash-object", "-w", "--stdin", data=b"build.sh")
    t.do(lambda r: (gt(r, "update-index", "--add", "--cacheinfo", "120000," + link + ",link"), gt(r, "update-index", "--chmod=+x", "build.sh")))
    if WIN:
        t.put("link", "build.sh")
    else:
        t.do(lambda r: os.symlink("build.sh", os.path.join(r, "link")))
        t.do(lambda r: os.symlink("nowhere/at all", os.path.join(r, "dangling")))
        t("add", "dangling")
    t("status"), t("commit", "-m", "\u63d0\u4ea4 \u4fe1\u606f"), t("ls-files", "-s"), t("log"), t("show", "--stat"), t("-c", "core.quotepath=false", "ls-files"), t("-c", "core.quotepath=false", "show", "--stat"), t("-c", "core.quotepath=false", "status", "-s")
    check(b"100755" in gt(t.a, "ls-files", "-s", "build.sh").out, "build.sh is 100755")
    check(read(t.a, "crlf.txt") == b"a\r\nb\r\n" and read(t.a, "lf.txt") == b"a\nb\n", "line ends as they were")
    same("the CRLF blob", gt(t.a, "cat-file", "blob", ":crlf.txt").out, b"a\r\nb\r\n")
    t.put("build.sh", "#!/bin/sh\necho changed\n", 0o755), t("add", "build.sh"), t("commit", "-m", "script"), t("ls-files", "-s"), t("switch", "-c", "other"), t("rm", "-q", "build.sh", "link", "lf.txt"), t("commit", "-m", "less"), t("switch", "main"), t("status")
    check(b"100755" in gt(t.a, "ls-files", "-s", "build.sh").out, "build.sh is still 100755")
    check(read(t.a, "build.sh") == b"#!/bin/sh\necho changed\n" and read(t.a, "lf.txt") == b"a\nb\n", "LF files come back as LF")
    if not WIN:
        check(os.stat(os.path.join(t.a, "build.sh")).st_mode & 0o111 == 0o111 and os.readlink(os.path.join(t.a, "link")) == "build.sh", "0755 and the link come back")
        t.do(lambda r: os.chmod(os.path.join(r, "lf.txt"), 0o755)), t("status"), t("diff"), t("commit", "-am", "mode"), t("show")
        t.do(lambda r: (os.remove(os.path.join(r, "link")), os.symlink("lf.txt", os.path.join(r, "link")))), t("diff"), t.do(lambda r: (os.remove(os.path.join(r, "link")), write(r, "link", "a file\n"))), t("diff"), t("status", "-s"), t("commit", "-am", "type"), t("show", "--stat", "--summary")
    t.state(True)
    # clones of each other
    ok(gt(top, "clone", "-q", t.a, "by-git"), "git clone"), ok(ag(top, "clone", "-q", t.b, "by-ours"), "clone")
    same("clones: index", gt(os.path.join(top, "by-git"), "ls-files", "-s").out, gt(os.path.join(top, "by-ours"), "ls-files", "-s").out)
    same("clones: status", gt(os.path.join(top, "by-ours"), "-c", "core.fileMode=false", "status", "--porcelain").out, b"")
    # line ends
    for number, (config, attributes) in enumerate([({}, ""), ({"core.autocrlf": "true"}, ""), ({"core.autocrlf": "input"}, ""), ({}, "* text=auto\n"), ({}, "* text=auto eol=lf\n*.bat eol=crlf\n*.bin binary\n"), ({"core.eol": "crlf"}, "* text=auto\n*.txt text\n"), ({"core.autocrlf": "true"}, "*.txt -text\n*.c text eol=lf\n"),
                                                   ({}, "[attr]win text eol=crlf\n*.txt win\nd/** -text\n")]):
        t = Twin("eol%d" % number)
        for k, v in config.items():
            t.do(lambda r: gt(r, "config", k, v))
        t.put(".gitattributes", attributes)
        for ext in ("txt", "bat", "c", "bin"):
            t.put("lf." + ext, "a\nb\n"), t.put("crlf." + ext, "a\r\nb\r\n"), t.put("mixed." + ext, "a\r\nb\n"), t.put("d/lone." + ext, "a\rb\r\n"), t.put("d/zero." + ext, b"a\r\nb\0\r\n")
        t("status", "-s"), t("add", "."), t("ls-files", "-s"), t("status", "-s"), t("diff", "--stat"), t("commit", "-qm", "all"), t.state()
        t.do(lambda r: [os.remove(os.path.join(r, n)) for n in os.listdir(r) if os.path.isfile(os.path.join(r, n))]), t("restore", ".") if number % 2 else t("reset", "--hard")
        for d in (".", "d"):
            for n in sorted(os.listdir(os.path.join(t.b, d))):
                if os.path.isfile(os.path.join(t.b, d, n)):
                    same("eol%d: %s/%s" % (number, d, n), read(t.a, d + "/" + n), read(t.b, d + "/" + n))
        t.put("lf.txt", "a\r\nb\r\nc\r\n"), t("diff"), t("status", "-s"), t("commit", "-am", "more"), t.state(True)


def part_ignore():
    pieces = ["*.o", "*.c", "/a", "a/", "b", "!b", "!*.o", "a/b", "a/*", "!a/b", "**/c", "a/**", "a/**/c", "/*/b", "[ab]", "[!a]x", "?.o", "\\!x", "#no", "x ", "d/e/", "/d/*", "!/d/e", "*", "!*/", "c.*", "a b", "[a-c].o", "**", "!**/b/", "*.[oc]", "e/*/", "\\#x", "", "/", "a//b"]
    for k in range(24 if FULL else 10):
        rnd = random.Random(SEED * 100 + k)
        t = Twin("ignore%d" % k)
        for _ in range(45):
            t.put("/".join(rnd.choice(["a", "b", "c", "d", "e", "ax", "a b"]) for _ in range(rnd.randrange(4))) .strip("/") + rnd.choice(["/x.o", "/y.c", "/b.o", "/!x", "/#x", "/c.txt", "/zz"]) if rnd.random() < .85 else rnd.choice(["x.o", "q.c", "b.txt"]), "1\n") if True else None
        t.put(".gitignore", "\n".join(rnd.choice(pieces) for _ in range(rnd.randrange(1, 7))) + "\n")
        for _ in range(2):
            d = rnd.choice(["a", "b", "d"])
            if os.path.isdir(os.path.join(t.a, d)):
                t.put(d + "/.gitignore", "\r\n".join(rnd.choice(pieces) for _ in range(rnd.randrange(1, 4))) + "\n")
        t.do(lambda r: write(r, ".git/info/exclude", "zz\n"))
        t("status", "-s", "-uall"), t("status", "-s"), t("status", "-s", "--ignored"), t("status", "-s", "--ignored", "-uall"), t("ls-files", "-o", "--exclude-standard"), t("ls-files", "-o", "-i", "--exclude-standard"), t("add", "."), t("ls-files"), t("commit", "-qm", "all"), t("status", "-s"), t.state()


def history(root, rnd, commits=40):
    """a repository made by git: merges, branches, tags, files that change a little"""
    new_repo(root, gt)
    script, mark, tips = [], 0, {}
    base = ["%032x" % rnd.getrandbits(128) for _ in range(600)]
    files = {"big%d.txt" % i: list(base) for i in range(3)}
    when = 1600000000

    def commit(branch, parents, message):
        nonlocal mark, when
        when += 60
        out = ["commit refs/heads/%s" % branch, "mark :%d" % (mark + 1), "author A <a@example.com> %d +0200" % when, "committer C <c@example.com> %d +0200" % when, "data %d" % len(message.encode()), message]
        mark += 1
        if parents:
            out.append("from :%d" % parents[0])
            out += ["merge :%d" % p for p in parents[1:]]
        name = rnd.choice(sorted(files))
        at = rnd.randrange(600)
        files[name][at] = "%032x" % rnd.getrandbits(128)
        text = "\n".join(files[name]) + "\n"
        out += ["M 100644 inline " + name, "data %d" % len(text), text]
        small = "%d\n" % mark
        out += ["M 100755 inline s/%d.sh" % (mark % 9), "data %d" % len(small), small]
        script.append("\n".join(out) + "\n")
        tips[branch] = mark

    commit("main", [], "root")
    for i in range(commits):
        b = rnd.choice(["main", "main", "one", "two", "x/y"])
        if b not in tips:
            commit(b, [tips["main"]], "start of " + b)
        elif rnd.random() < .2 and len(tips) > 1:
            other = rnd.choice([x for x in tips if x != b])
            commit(b, [tips[b], tips[other]], "merge %s into %s" % (other, b))
        else:
            commit(b, [tips[b]], "change %d\n\nbody \u4e2d\u6587 %d" % (i, i))
    script.append("tag note\nfrom :%d\ntagger T <t@example.com> 1700000000 +0000\ndata 5\nnotes\n" % tips["main"])
    ok(gt(root, "fast-import", "--quiet", "--force", data="".join(script).encode()), "fast-import")
    gt(root, "reset", "-q", "--hard")
    gt(root, "tag", "light", "HEAD~2")


def objects(root):
    return [x.split()[0].decode() for x in gt(root, "cat-file", "--batch-all-objects", "--batch-check=%(objectname)").out.splitlines()]


def dump(root):
    """every object of a repository, read by git"""
    return gt(root, "cat-file", "--batch-all-objects", "--batch").out


def part_packs():
    top = area("packs")
    rnd = random.Random(SEED)
    r = os.path.join(top, "r")
    history(r, rnd)
    before = dump(r)

    def reads(what, root=None):
        root = root or r
        for args in (["log", "--all", "-p"], ["log", "--all", "--stat", "--format=%H %T"], ["branch", "-v", "-a"], ["tag", "-n"], ["status"], ["ls-files", "-s"]):
            same("%s: %s" % (what, args), ag(root, *args).out, gt(root, *args).out)
        ok(ag(root, "fsck", "--strict"), what + ": fsck")

    reads("loose and first pack")
    for number, args in enumerate((["repack", "-adfq", "--depth=50", "--window=20"], ["-c", "repack.useDeltaBaseOffset=false", "repack", "-adfq"], ["repack", "-adfq", "--depth=0"], ["-c", "pack.compression=0", "repack", "-adfFq"], ["repack", "-adfq", "--write-midx"], ["gc", "-q", "--aggressive"])):
        ok(gt(r, *args), " ".join(args))
        reads("after git " + " ".join(args))
    ok(gt(r, "pack-refs", "--all"), "pack-refs"), reads("packed refs")
    # another pack on top, with some of the same objects
    write(r, "big0.txt", b"new\n" + read(r, "big0.txt")), ok(gt(r, "commit", "-qam", "more"), "commit"), ok(gt(r, "repack", "-q"), "repack")
    reads("two packs")
    before = dump(r)
    ok(ag(r, "gc"), "gc"), fsck(r, "our gc"), same("gc keeps every object", dump(r), before)
    packs = [x for x in os.listdir(os.path.join(r, ".git", "objects", "pack")) if x.endswith(".pack")]
    check(len(packs) == 1, "one pack after gc: %r" % packs)
    v = gt(r, "verify-pack", "-v", ".git/objects/pack/" + packs[0])
    check(v.rc == 0 and b"chain length" in v.out, "our pack has deltas: %r" % v)
    theirs = os.path.join(top, "theirs")
    shutil.copytree(r, theirs), gt(theirs, "repack", "-adfq")
    size = [os.path.getsize(os.path.join(d, ".git", "objects", "pack", [x for x in os.listdir(os.path.join(d, ".git", "objects", "pack")) if x.endswith(".pack")][0])) for d in (r, theirs)]
    check(size[0] < 1.6 * size[1], "our pack is not much bigger: %r" % size)
    reads("after our gc")
    # the index of a pack: the same file as git index-pack writes
    pack = os.path.join(r, ".git", "objects", "pack", packs[0])
    ok(gt(top, "index-pack", "-o", os.path.join(top, "x.idx"), pack), "index-pack")
    with open(os.path.join(top, "x.idx"), "rb") as f, open(pack[:-4] + "idx", "rb") as g:
        check(f.read() == g.read(), "our .idx is byte for byte that of git index-pack")
    # unreachable objects: young ones stay, old ones go
    lost = gt(r, "hash-object", "-w", "--stdin", data=b"lost\n").out.decode().strip()
    ok(ag(r, "gc"), "gc"), check(gt(r, "cat-file", "-e", lost).rc == 0, "gc keeps a young object")
    ok(ag(r, "gc", "--prune=now"), "gc --prune=now"), check(gt(r, "cat-file", "-e", lost).rc != 0, "gc --prune=now removes it"), fsck(r, "gc --prune=now")
    # alternates
    ok(gt(top, "clone", "-q", "--shared", r, "shared"), "clone --shared"), write(top, "shared/.git/objects/info/alternates", r.replace(os.path.sep, "/") + "/.git/objects\n"), reads("alternates", os.path.join(top, "shared")), ok(ag(os.path.join(top, "shared"), "gc"), "gc with alternates"), fsck(os.path.join(top, "shared"), "alternates")
    # worktrees
    ok(gt(r, "worktree", "add", "-q", os.path.join(top, "wt"), "one"), "worktree add"), write(top, "wt/.git", "gitdir: " + r.replace(os.path.sep, "/") + "/.git/worktrees/wt\n"), reads("worktree", os.path.join(top, "wt"))
    ok(ag(os.path.join(top, "wt"), "commit", "--allow-empty", "-m", "in a worktree"), "commit in a worktree"), bad(ag(r, "switch", "one"), "switch to a branch of another worktree"), bad(ag(r, "branch", "-D", "one"), "delete a branch of another worktree"), bad(ag(r, "branch", "-m", "one", "two"), "rename a branch of another worktree"), bad(ag(r, "branch", "-f", "one", "main"), "move a branch of another worktree"), bad(ag(os.path.join(top, "wt"), "branch", "-D", "main"), "delete the main worktree's branch"), fsck(r, "worktree"), same("worktree", gt(r, "rev-parse", "one").out, ag(os.path.join(top, "wt"), "rev-parse", "HEAD").out)
    # index versions
    for version in ("2", "3", "4"):
        ok(gt(r, "update-index", "--index-version", version), "update-index")
        if version == "3":
            write(r, "intent", "i\n"), gt(r, "add", "-N", "intent")
        same("index version " + version, ag(r, "ls-files", "-s").out, gt(r, "ls-files", "-s").out), same("status, index version " + version, ag(r, "status").out, gt(r, "status").out)


def part_revs():
    top = area("revs")
    r = os.path.join(top, "r")
    history(r, random.Random(SEED + 5), 30)
    for i in range(3):
        write(r, "f", "%d\n" % i), gt(r, "add", "."), gt(r, "commit", "-qm", "f %d" % i)
    gt(r, "switch", "-q", "one"), gt(r, "switch", "-q", "main"), gt(r, "update-ref", "refs/remotes/origin/main", "main~2"), gt(r, "config", "branch.main.remote", "origin"), gt(r, "config", "branch.main.merge", "refs/heads/main"), gt(r, "config", "remote.origin.url", "x"), gt(r, "config", "remote.origin.fetch", "+refs/heads/*:refs/remotes/origin/*")
    head = gt(r, "rev-parse", "HEAD").out.decode().strip()
    for rev in ("HEAD", "@", "main", "heads/main", "refs/heads/main", "HEAD~", "HEAD~3", "HEAD^", "HEAD^^", "HEAD^0", "HEAD^2", "HEAD~2^1~1", "note", "note^{}", "note^{commit}", "note^{tree}", "note^{tag}", "note^{blob}", "HEAD^{tree}", "HEAD:f", "HEAD:s", "HEAD:./f", "HEAD:nope", ":f", ":0:f", ":1:f", "HEAD@{0}", "HEAD@{1}", "HEAD@{99}", "@{-1}", "@{u}", "main@{upstream}", "main@{push}", "origin/main", head[:7], head[:4], head[:3], "g" + head[:7],
                "x-3-g" + head[:9], ":/f 1", "HEAD^{/f 0}", "one..two", "one...two", "^one", "a..b", "", "HEAD~999", "HEAD^{nonsense}", "light", "tags/light", "remotes/origin/main", "main..", "..main", "HEAD^@", "HEAD^!"):
        x, y = ag(r, "rev-parse", rev), gt(r, "rev-parse", rev)
        if y.rc == 0:
            same("rev-parse %r" % rev, x.out, y.out)
        else:
            check(x.rc != 0, "rev-parse %r: %r, but git fails" % (rev, x))
        x, y = ag(r, "rev-parse", "--verify", rev), gt(r, "rev-parse", "--verify", rev)
        check(x.rc == 0 and x.out == y.out if y.rc == 0 else x.rc != 0, "rev-parse --verify %r: %r %r" % (rev, x, y))
    none = "4b825dc642cb6eb9a060e54bf8d69288fbee4904"  # the empty tree, which nobody has written
    check(not os.path.exists(os.path.join(r, ".git", "objects", none[:2], none[2:])), "the empty tree is there")
    for args in (["cat-file", "-t", none], ["cat-file", "-s", none], ["cat-file", "-e", none], ["cat-file", "-p", none], ["diff", "--stat", none, "HEAD"], ["diff", none], ["diff", "HEAD", none], ["show", none], ["rev-parse", none + "^{tree}"], ["ls-files"]):
        x, y = ag(r, *args), gt(r, *args)
        check(x.rc == y.rc == 0, "%s: status %r %r" % (args, x, y)) and same(" ".join(args), plain(x.out), plain(y.out))
    for args in (["log", "--oneline", "--all"], ["log", "--oneline", "--all", "--decorate"], ["log", "--oneline", "one", "two", "^main"], ["log", "--oneline", "one..two"], ["log", "--oneline", "one...two"], ["log", "--oneline", "--branches"], ["log", "--oneline", "--tags"], ["log", "--oneline", "--remotes"], ["log", "--oneline", "@{u}.."], ["log", "--all", "--", "s"],
                 ["log", "--all", "--oneline", "--", "big1.txt"], ["log", "--oneline", "--", "s/3.sh", "f"], ["log", "--oneline", "--reverse", "--", "big0.txt"], ["log", "--first-parent", "-p", "--", "big2.txt"], ["log", "--since=1600000600", "--oneline"], ["log", "--until=1600000900", "--oneline", "--all"], ["log", "--since=2020-09-13 12:40:00 +0000", "--oneline"], ["status"], ["status", "-sb"],
                 ["branch", "-a"], ["branch", "-r"], ["branch", "-vv"], ["branch", "-av"], ["branch", "--merged", "main"], ["branch", "--contains", "main~5"], ["show", "note"], ["show", "light", "--stat"], ["show", "-s", "HEAD"], ["show", "--format=%B", "-s", "HEAD~4"], ["log", "--format=%h%x09%an%x00%s", "-n5"], ["log", "--format=%C(yellow)%h%Creset %s", "-n3"], ["log", "--color=always", "-n3", "--decorate", "--oneline"], ["log", "--abbrev-commit", "-n2"],
                 ["diff", "one", "two", "--stat"], ["diff", "one...two", "--name-status"], ["diff", "HEAD:f", "HEAD~1:f"], ["cat-file", "commit", "HEAD"], ["cat-file", "blob", "HEAD:f"], ["cat-file", "tree", "HEAD:s"], ["ls-files", "s"], ["tag", "--points-at", "main~2"], ["tag", "--sort=-creatordate"], ["log", "-1", "--format=%cd"], ["log", "--no-decorate", "-2"], ["log", "nope"], ["log", "--oneline", "f"]):
        x, y = ag(r, *args), gt(r, *args)
        check((x.rc == 0) == (y.rc == 0), "%s: status %r %r" % (args, x, y)) and y.rc == 0 and same(" ".join(args), plain(x.out), plain(y.out))
    for n in range(0, 40, 3):
        same("shortest names", ag(r, "rev-parse", "--short=4", "main~%d" % (n // 3)).out, gt(r, "rev-parse", "--short=4", "main~%d" % (n // 3)).out)


def part_archive():
    t = Twin("archive")
    long = "long/" + "/".join("directory%02d" % i for i in range(9)) + "/file name.txt"
    longer = "longer/" + "/".join("directory number %02d" % i for i in range(20)) + "/" + "n" * 60
    t.put("a", "a\n"), t.put("x/run.sh", "#!/bin/sh\n", 0o755), t.put(long, "l\n"), t.put("n" * 120, "n\n"), t.put("\u4e2d/\u6587", "u\n"), t.put("hidden/f", "h\n"), t.put("not", "n\n"), t.put("x/not", "n\n"), t.put("big", "0123456789" * 3000), t.put("dos.bat", "a\nb\n")
    if not WIN:
        t.put(longer, "ll\n")
    t.put(".gitattributes", "hidden export-ignore\n/not export-ignore\n.gitattributes export-ignore\n*.bat text eol=crlf\n")
    t("add", "."), t.do(lambda r: gt(r, "update-index", "--chmod=+x", "x/run.sh"))
    for target in (b"a", b"t" * 130):
        link = gt(t.b, "hash-object", "-w", "--stdin", data=target).out.decode().strip()
        gt(t.a, "hash-object", "-w", "--stdin", data=target), t.do(lambda r: gt(r, "update-index", "--add", "--cacheinfo", "120000,%s,link%d" % (link, len(target))))
    t("commit", "-qm", "all"), t("tag", "-a", "-m", "one", "v1")
    for args in (["HEAD"], ["--format=tar", "v1"], ["--prefix=p-1.0/", "HEAD"], ["--prefix=p", "HEAD"], ["--prefix=" + "q" * 90 + "/", "HEAD"], ["HEAD", "x", "a"], ["HEAD", "long"]):
        t("archive", *args)
    x, y = ag(t.a, "archive", "--format=tar.gz", "--prefix=p/", "HEAD"), gt(t.b, "archive", "--format=tar", "--prefix=p/", "HEAD")
    check(x.rc == 0 and gzip.decompress(x.out) == y.out, "tar.gz: %d %r" % (x.rc, x.err))
    ok(ag(t.a, "archive", "-o", "out.tgz", "HEAD"), "archive -o"), check(gzip.decompress(read(t.a, "out.tgz")) == gt(t.b, "archive", "HEAD").out, "archive -o out.tgz")


def head_of(root, rev="HEAD"):
    return gt(root, "rev-parse", rev).out.decode().strip()


def transfers(top, url, bare, env=None, name=""):
    """clone, fetch, pull and push of acuens-git against a bare repository of git, checked by git"""
    kw = {"env": env or {}}
    a, b = os.path.join(top, name + "a"), os.path.join(top, name + "b")
    ok(ag(top, "clone", url, a, **kw), name + "clone"), fsck(a, name + "clone"), ok(gt(top, "clone", "-q", bare, b), "git clone")
    same(name + "clone: refs", gt(a, "for-each-ref", "--format=%(refname) %(objectname) %(symref)").out, gt(b, "for-each-ref", "--format=%(refname) %(objectname) %(symref)").out)
    same(name + "clone: status", gt(a, "-c", "core.fileMode=false", "status", "--porcelain", "-b").out, b"## main...origin/main\n")
    same(name + "clone: files", gt(a, "ls-files", "-s").out, gt(b, "ls-files", "-s").out)
    x, y = ok(ag(a, "ls-remote", "origin", **kw), name + "ls-remote"), gt(b, "ls-remote", "origin")
    same(name + "ls-remote", x.out, y.out), same(name + "ls-remote --heads", ag(a, "ls-remote", "--heads", url, **kw).out, gt(b, "ls-remote", "--heads", "origin").out), same(name + "ls-remote --tags", ag(a, "ls-remote", "--tags", url, **kw).out, gt(b, "ls-remote", "--tags", "origin").out)
    # git pushes, we fetch and pull
    write(b, "from-git", "1\n"), gt(b, "add", "."), gt(b, "commit", "-qm", "from git"), gt(b, "tag", "from-git"), gt(b, "push", "-q", "origin", "main", "main:refs/heads/new/branch", "from-git")
    ok(ag(a, "fetch", **kw), name + "fetch"), check(head_of(a, "origin/main") == head_of(b) and head_of(a, "origin/new/branch") == head_of(b) and head_of(a, "from-git") == head_of(b), name + "fetch: refs"), fsck(a, name + "fetch")
    same(name + "status when behind", ag(a, "status").out, gt(a, "status").out)
    ok(ag(a, "pull", **kw), name + "pull"), check(head_of(a) == head_of(b) and read(a, "from-git") == b"1\n", name + "pull: HEAD"), check(ag(a, "pull", **kw).out == b"Already up to date.\n", name + "pull again")
    # we push, git fetches
    write(a, "from-us", "2\n" * 3000), ok(ag(a, "add", "."), "add"), ok(ag(a, "commit", "-m", "from us"), "commit"), ok(ag(a, "push", **kw), name + "push"), check(head_of(bare, "main") == head_of(a) and head_of(a, "origin/main") == head_of(a), name + "push: refs"), fsck(bare, name + "push")
    ok(ag(a, "switch", "-c", "topic"), "switch"), write(a, "topic", "t\n"), ok(ag(a, "add", "."), "add"), ok(ag(a, "commit", "-m", "topic"), "commit"), ok(ag(a, "tag", "-a", "-m", "t", "t1"), "tag")
    check(ag(a, "push", **kw).rc != 0, name + "push without upstream"), ok(ag(a, "push", "-u", "origin", "topic", **kw), name + "push -u"), ok(ag(a, "push", "--tags", **kw), name + "push --tags"), check(head_of(bare, "t1") == head_of(a, "t1") and head_of(bare, "topic") == head_of(a), name + "push -u, --tags: refs")
    same(name + "status with upstream", ag(a, "status", "-sb").out, b"## topic...origin/topic\n")
    gt(b, "pull", "-q"), check(head_of(b) == head_of(a, "main"), name + "git pull")
    # not a fast-forward
    write(b, "x", "x\n"), gt(b, "add", "."), gt(b, "commit", "-qm", "x"), gt(b, "push", "-q"), ok(ag(a, "switch", "main"), "switch"), write(a, "y", "y\n"), ok(ag(a, "add", "."), "add"), ok(ag(a, "commit", "-m", "y"), "commit")
    old = head_of(bare, "main")
    x = ag(a, "push", **kw)
    check(x.rc == 1 and b"rejected" in x.err and head_of(bare, "main") == old, name + "push that is no fast-forward: %r" % x)
    x = ag(a, "push", "--force-with-lease", **kw)
    check(x.rc == 1 and b"stale" in x.err and head_of(bare, "main") == old, name + "push --force-with-lease with stale info: %r" % x)
    x = ag(a, "pull", "--ff-only", **kw)
    check(x.rc != 0 and head_of(a) != old and not os.path.exists(os.path.join(a, "x")), name + "pull of what has diverged: %r" % x)
    same(name + "status when diverged", ag(a, "status").out, gt(a, "status").out)
    ok(ag(a, "push", "--force-with-lease", **kw), name + "push --force-with-lease"), check(head_of(bare, "main") == head_of(a), name + "push --force-with-lease: refs")
    ok(ag(a, "push", "origin", ":topic", "main:refs/heads/copy", **kw), name + "push :topic"), check(gt(bare, "rev-parse", "-q", "--verify", "refs/heads/topic").rc != 0 and head_of(bare, "copy") == head_of(a), name + "push :topic: refs"), check(gt(a, "rev-parse", "-q", "--verify", "origin/topic").rc != 0, name + "push :topic: tracking")
    ok(ag(a, "push", "-d", "origin", "copy", **kw), name + "push -d"), gt(bare, "branch", "-D", "new/branch"), ok(ag(a, "fetch", "--prune", **kw), name + "fetch --prune"), check(gt(a, "rev-parse", "-q", "--verify", "origin/new/branch").rc != 0, name + "fetch --prune: refs"), fsck(a, name + "end"), fsck(bare, name + "end")
    # shallow
    if not (os.path.sep in url and "://" not in url):
        s, s2 = os.path.join(top, name + "s"), os.path.join(top, name + "s2")
        ok(ag(top, "clone", "--depth", "1", url, s, **kw), name + "clone --depth 1"), check(gt(s, "rev-list", "--count", "HEAD").out.strip() == b"1", name + "depth 1"), fsck(s, name + "clone --depth 1"), same(name + "shallow log", ag(s, "log").out, gt(s, "log").out)
        gt(top, "clone", "-q", "--depth", "1", "file://" + bare.replace(os.path.sep, "/"), s2), gt(s2, "fetch", "-q", "--depth", "3")
        ok(ag(s, "fetch", "--depth", "3", **kw), name + "fetch --depth 3"), same(name + "depth 3", gt(s, "rev-list", "HEAD").out, gt(s2, "rev-list", "HEAD").out), fsck(s, name + "fetch --depth 3")
        write(s, "shallow", "s\n"), ok(ag(s, "add", "shallow"), "add"), ok(ag(s, "commit", "-m", "from shallow"), "commit"), ok(ag(s, "push", **kw), name + "push from a shallow clone"), check(head_of(bare, "main") == head_of(s), name + "push from a shallow clone: refs")
        ok(ag(s, "fetch", "--unshallow", **kw), name + "fetch --unshallow"), check(not os.path.exists(os.path.join(s, ".git", "shallow")), name + "unshallow"), fsck(s, name + "fetch --unshallow")
    e = os.path.join(top, name + "branch")
    ok(ag(top, "clone", "--branch", "one", "--single-branch", url, e, **kw), name + "clone --branch"), check(head_of(e) == head_of(bare, "one") and gt(e, "branch", "-r").out.count(b"\n") <= 2, name + "clone --branch: refs"), ok(ag(top, "clone", "--bare", url, e + ".git", **kw), name + "clone --bare"), same(name + "clone --bare: refs", gt(e + ".git", "for-each-ref").out, gt(bare, "for-each-ref").out), check(ag(top, "clone", "--branch", "no-such", url, e + "2", **kw).rc != 0 and not os.path.exists(e + "2"), name + "clone of a branch that is not there leaves nothing")


def bare_of(top, name="srv.git", commits=40):
    src = os.path.join(top, "src-" + name)
    history(src, random.Random(SEED + 9), commits), ok(gt(top, "clone", "-q", "--bare", src, name), "git clone --bare")
    return os.path.join(top, name)


def part_local():
    top = area("local")
    bare = bare_of(top)
    transfers(top, bare, bare, name="path-")
    top = area("local-file")
    bare = bare_of(top)
    transfers(top, "file://" + ("/" if WIN else "") + bare.replace(os.path.sep, "/"), bare, name="file-")
    e, w = os.path.join(top, "empty.git"), os.path.join(top, "w")
    ok(ag(top, "init", "--bare", "-b", "main", e), "init --bare"), ok(ag(top, "clone", e, w), "clone of nothing"), write(w, "f", "f\n"), ok(ag(w, "add", "."), "add"), ok(ag(w, "commit", "-m", "first"), "commit"), ok(ag(w, "push"), "first push"), fsck(e, "first push"), check(head_of(e, "main") == head_of(w), "first push: refs"), same("log of a bare one", ag(e, "log").out, gt(e, "log").out)
    ok(ag(w, "remote", "add", "two", "../src-srv.git"), "remote add"), same("remote -v", ag(w, "remote", "-v").out.replace(b"\\", b"/"), gt(w, "remote", "-v").out.replace(b"\\", b"/")), ok(ag(w, "fetch", "two"), "fetch two"), same("branch -a", ag(w, "branch", "-a").out, gt(w, "branch", "-a").out), ok(ag(w, "fetch", "--all"), "fetch --all"), same("get-url", ag(w, "remote", "get-url", "two").out, b"../src-srv.git\n")
    ok(ag(w, "remote", "set-url", "two", "elsewhere"), "remote set-url"), same("set-url", gt(w, "remote", "get-url", "two").out, b"elsewhere\n"), ok(ag(w, "remote", "remove", "two"), "remote remove"), same("remote remove", gt(w, "for-each-ref", "refs/remotes/two").out + gt(w, "config", "--get-regexp", "two").out, b""), fsck(w, "remotes")


class Server(http.server.BaseHTTPRequestHandler):
    """smart HTTP: git http-backend as a CGI program; modes make it behave like other servers, or badly"""
    protocol_version = "HTTP/1.1"
    root, password, mode, seen, port2 = "", None, "", [], 0

    def log_message(self, *a):
        pass

    def reply(self, status, headers, body, chunked=False):
        self.send_response(status)
        for k, v in headers:
            self.send_header(k, v)
        if chunked:
            self.send_header("Transfer-Encoding", "chunked"), self.end_headers()
            step = 777 if len(body) < 100000 else 40000
            for i in range(0, len(body), step):
                part = body[i:i + step]
                self.wfile.write(b"%x\r\n" % len(part) + part + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
        else:
            self.send_header("Content-Length", str(len(body))), self.end_headers()
            self.wfile.write(body)

    def handle_one(self):
        cls = type(self)
        if self.headers.get("Expect", "").lower() == "100-continue" and self.command == "GET":
            pass
        if "chunked" in self.headers.get("Transfer-Encoding", ""):
            body = b""
            while True:
                n = int(self.rfile.readline().split(b";")[0], 16)
                part = self.rfile.read(n)
                self.rfile.readline()
                if not n:
                    break
                body += part
        else:
            body = self.rfile.read(int(self.headers.get("Content-Length") or 0))
        if self.headers.get("Content-Encoding") == "gzip":
            body = gzip.decompress(body)
        cls.seen.append((self.command, self.path, dict(self.headers), body[:4000]))
        path, _, query = self.path.partition("?")
        if cls.mode == "redirect" and path.startswith("/old/"):
            return self.reply(301, [("Location", "/" + self.path[5:])], b"")
        if cls.mode == "elsewhere" and path.startswith("/old/"):
            return self.reply(302, [("Location", "http://localhost:%d/%s" % (cls.port2, self.path[5:]))], b"")
        if cls.password is not None and path.startswith("/" if not cls.mode == "push-only" or "receive-pack" in self.path else "\0"):
            given = self.headers.get("Authorization", "")
            if given != "Basic " + base64.b64encode(cls.password.encode()).decode():
                return self.reply(401, [("WWW-Authenticate", 'Basic realm="git"'), ("Content-Type", "text/plain")], b"no\n")
        if cls.mode in ("html", "500", "garbage", "cut", "huge", "wrong-type"):
            kind = "application/x-git-upload-pack-advertisement"
            answers = {"html": (200, "text/html", b"<html>hello</html>"), "500": (500, "text/plain", b"broken"), "garbage": (200, kind, b"zzzz" * 50), "cut": (200, kind, b"001e# service=git-upload-pack\n0000000eversion 2\n00"),
                       "huge": (200, kind, b"001e# service=git-upload-pack\n0000fffeversion 2\n"), "wrong-type": (200, "text/plain", b"001e# service=git-upload-pack\n0000")}
            status, kind, data = answers[cls.mode]
            return self.reply(status, [("Content-Type", kind)], data)
        env = dict(environment(), GIT_PROJECT_ROOT=cls.root, GIT_HTTP_EXPORT_ALL="1", PATH_INFO=path, QUERY_STRING=query, REQUEST_METHOD=self.command, CONTENT_TYPE=self.headers.get("Content-Type", ""), CONTENT_LENGTH=str(len(body)), REMOTE_ADDR="127.0.0.1", REMOTE_USER="tester")
        if self.headers.get("Git-Protocol") and cls.mode != "v1":
            env["GIT_PROTOCOL"] = self.headers["Git-Protocol"]
        p = subprocess.run([GIT, "-c", "http.receivepack=true", "-c", "receive.shallowUpdate=true", "http-backend"], input=body, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, timeout=120)
        head, _, data = p.stdout.partition(b"\r\n\r\n")
        headers = [tuple(x.decode().split(": ", 1)) for x in head.split(b"\r\n") if x]
        status = [int(v.split()[0]) for k, v in headers if k.lower() == "status"] or [200]
        headers = [(k, v) for k, v in headers if k.lower() not in ("status", "content-length")]
        if cls.mode == "flip" and path.endswith("upload-pack") and len(data) > 5000:
            data = data[:len(data) // 2] + bytes([data[len(data) // 2] ^ 0x55]) + data[len(data) // 2 + 1:]
        if cls.mode == "short" and path.endswith("upload-pack") and b"PACK" in data:
            data = data[:len(data) * 2 // 3]
        if "gzip" in self.headers.get("Accept-Encoding", "") and len(data) > 200 and cls.mode != "v1":
            data, headers = gzip.compress(data), headers + [("Content-Encoding", "gzip")]
        self.reply(status[0], headers, data, len(data) > 300)

    def do_GET(self):
        try:
            self.handle_one()
        except (BrokenPipeError, ConnectionError):
            self.close_connection = True

    do_POST = do_GET


class Quiet(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def handle_error(self, request, client_address):
        pass


def serve(root, mode="", password=None):
    cls = type("Handler", (Server,), {"root": root, "mode": mode, "password": password, "seen": []})
    s = Quiet(("127.0.0.1", 0), cls)
    threading.Thread(target=s.serve_forever, kwargs={"poll_interval": .05}, daemon=True).start()
    return s, cls, "http://127.0.0.1:%d/" % s.server_address[1]


def secret_free(root, secret, what):
    for d, _, files in os.walk(root):
        for f in files:
            with open(os.path.join(d, f), "rb") as h:
                check(secret not in h.read(), "%s: the password is in %s" % (what, os.path.join(d, f)))


def part_http():
    for mode, password in (("", None), ("v1", None), ("push-only", "me:secret-word")):
        top = area("http" + mode)
        bare = bare_of(top)
        s, cls, url = serve(top, mode, password)
        env = {"GIT_USERNAME": "me", "GIT_PASSWORD": "secret-word"} if password else {}
        transfers(top, url + "srv.git", bare, env, "h%s-" % mode)
        if not mode:
            check(any("version=2" in h.get("Git-Protocol", "") for _, _, h, _ in cls.seen), "protocol 2 is asked for")
        if password:
            check(any("Authorization" not in h and "receive-pack" in p for _, p, h, _ in cls.seen), "the first request has no password")
            check(all("Authorization" not in h for _, p, h, _ in cls.seen if "receive-pack" not in p), "no password where none was asked for")
            for n in ("a", "s"):
                secret_free(os.path.join(top, "h%s-%s" % (mode, n)), b"secret-word", "http")
        s.shutdown()
    top = area("http-more")
    bare = bare_of(top, commits=12)
    # where credentials come from, and where they do not go
    s, cls, url = serve(top, "", "me:p%40ss word")
    host = url[7:]
    check(ag(top, "clone", url + "srv.git", "c0").rc == 1 and not os.path.exists(os.path.join(top, "c0")), "no credentials: refused, nothing left")
    x = ag(top, "clone", url + "srv.git", "c0", env={"GIT_USERNAME": "me", "GIT_PASSWORD": "wrong-secret"})
    check(x.rc == 1 and b"wrong-secret" not in x.err + x.out, "a wrong password: %r" % x)
    x = ag(top, "clone", url + "srv.git", "c0", env={"GH_TOKEN": "token-for-github"})
    check(x.rc == 1 and not any("dG9rZW4" in str(h) or "token-for" in str(h) or "eC1hY2Nlc3M" in str(h) for _, _, h, _ in cls.seen), "GH_TOKEN is for github.com only")
    x = ok(ag(top, "clone", "http://me:p%2540ss%20word@" + host + "srv.git", "c1"), "user and password in the URL")
    check(b"ss word" not in x.err + x.out and b"%2540" not in x.err + x.out, "the URL is shown without them: %r" % x), secret_free(os.path.join(top, "c1"), b"ss%20word", "URL"), same("the remote has no password", gt(os.path.join(top, "c1"), "remote", "get-url", "origin").out.strip(), (url + "srv.git").encode())
    x = ag(top, "ls-remote", "http://me:wrong-secret@" + host + "srv.git")
    check(x.rc == 1 and b"wrong-secret" not in x.err + x.out, "nor in an error: %r" % x)
    write(top, "home/helper.sh", '#!/bin/sh\ncat > "$HOME/asked-$1"\n[ "$1" = get ] && echo username=me && echo "password=p%40ss word"\nexit 0\n', 0o755)
    write(WORK, "home/helper.sh", '#!/bin/sh\ncat > "$HOME/asked-$1"\n[ "$1" = get ] && echo username=me && echo "password=p%40ss word"\nexit 0\n', 0o755)
    ok(ag(top, "-c", "credential.helper=!sh \"$HOME/helper.sh\"", "clone", url + "srv.git", "c2"), "credential.helper")
    check(b"protocol=http\n" in read(WORK, "home/asked-get") and ("host=" + host.strip("/")).encode() in read(WORK, "home/asked-get"), "what the helper is asked")
    secret_free(os.path.join(top, "c2"), b"ss word", "helper")
    s.shutdown()
    # redirects
    s2, cls2, url2 = serve(top)
    s, cls, url = serve(top, "redirect")
    ok(ag(top, "clone", url + "old/srv.git", "c3"), "a redirect"), fsck(os.path.join(top, "c3"), "a redirect"), s.shutdown()
    s, cls, url = serve(top, "elsewhere", None)
    cls.port2 = s2.server_address[1]
    ok(ag(top, "ls-remote", "http://me:secret-word@" + url[7:] + "old/srv.git"), "a redirect to another host"), check(cls2.seen and all("Authorization" not in h for _, _, h, _ in cls2.seen), "takes no password there")
    s.shutdown(), s2.shutdown()
    # servers that are broken
    for mode in ("html", "500", "garbage", "cut", "huge", "wrong-type", "flip", "short"):
        s, cls, url = serve(top, mode)
        x = ag(top, "clone", url + "srv.git", "bad")
        check(x.rc == 1 and x.err.count(b"error: ") >= 1 and not os.path.exists(os.path.join(top, "bad")), "a broken server (%s): %r" % (mode, x))
        c = os.path.join(top, "c3")
        gt(c, "remote", "set-url", "origin", url + "srv.git"), gt(c, "update-ref", "-d", "refs/remotes/origin/two")
        if mode not in ("flip", "short"):
            check(ag(c, "fetch").rc == 1, "fetch from a broken server (%s)" % mode)
        fsck(c, "a broken server (%s)" % mode), s.shutdown()
        left = [f for d, _, files in os.walk(os.path.join(c, ".git")) for f in files if f.endswith(".lock") or f.startswith("tmp_")]
        check(not left, "nothing is left behind (%s): %r" % (mode, left))
    check(ag(top, "ls-remote", "http://127.0.0.1:1/x.git").rc == 1, "nobody there")
    # the dumb protocol is refused with words
    s, cls, url = serve(top)
    x = ag(top, "clone", url + "nothing.git", "bad")
    check(x.rc == 1 and b"error: " in x.err, "404: %r" % x), s.shutdown()


def part_config():
    t = Twin("config")
    write(t.a, ".git/config", read(t.b, ".git/config"))
    for args in (["a.b", "c"], ["a.B.c", "x y"], ["a.B.c", " lead"], ["a.b", "with # and ; and \"quotes\" and \\"], ["user.name", "N"], ["--add", "a.many", "1"], ["--add", "a.many", "2"], ["--get", "a.b"], ["--get-all", "a.many"], ["--get", "a.many"], ["--get", "no.such"], ["a.many", "3"], ["--unset", "a.many"], ["--unset-all", "a.many"], ["--unset", "a.b"], ["--list", "--local"], ["core.x", "tab\there"], ["x.y.z.w", "1"],
                 ["bad", "1"], ["a.1b", "1"], ["a.b_c", "1"], ["n.num", "1k"], ["--int", "n.num"], ["--bool", "n.num"], ["n.yes", "on"], ["--bool", "n.yes"], ["--type=bool", "n.yes"], ["u.\u4e2d.x", "\u6587"], ["--get", "u.\u4e2d.x"], ["n.nl", "a\nb"], ["--get", "n.nl"], ["-z", "--list", "--local"], ["--global", "g.x", "1"], ["--global", "--get", "g.x"]):
        x, y = t("config", *args)
        if args[0] == "--global":
            same("config --global", read(WORK, "home/.gitconfig"), b"[g]\n\tx = 1\n")
        else:
            same("config %r: the file" % args, read(t.a, ".git/config"), read(t.b, ".git/config"))
    text = "# comment\n[A]\n\tX = 1 ; c\n\ty\n z=\"a b\" c\\\n d\n[b \"S u\\\"b\"] k = v\n[b.Low]\nk=2\n[include]\n\tpath = more\n[includeIf \"gitdir:**/git/r/\"]\n\tpath = theirs\n[includeIf \"gitdir:**/r/.git\"]\n\tpath = both\n[includeIf \"onbranch:ma*\"]\n\tpath = branch\n"
    t.do(lambda r: (write(r, ".git/config", read(r, ".git/config") + text.encode()), write(r, ".git/more", "[m]\nx = 1\n"), write(r, ".git/both", "[both]\nx=1\n"), write(r, ".git/branch", "[on]\nx=1\n")))
    for key in ("a.x", "A.X", "a.y", "a.z", "b.S u\"b.k", "b.low.k", "m.x", "both.x", "on.x"):
        t("config", "--get", key)
    t("config", "a.x", "2"), same("an edit keeps the rest", read(t.a, ".git/config"), read(t.b, ".git/config")), t("config", "--unset", "b.low.k"), same("an unset keeps the rest", read(t.a, ".git/config"), read(t.b, ".git/config"))
    t("config", "--list")
    # B-P2-03: many values side by side, and values with \v and \f at the end (written in quotes here, which git does not)
    for lines in ("\tv = 1\n\tv = 2\n\tv = 3\n", "\tv = 1\n\tw = 0\n\tv = 2\n\tv = 3\n", "\tv = 1\n\n\tv = 2\n", "\tv = 1\n\t# why\n\tv = 2\n"):
        t.do(lambda r: write(r, ".git/config", "[k]\n\tz = 1\n[m]\n" + lines + "[n]\n\tz = 1\n"))
        t("config", "--unset-all", "m.v"), same("--unset-all of %r" % lines, read(t.a, ".git/config"), read(t.b, ".git/config"))
    t.do(lambda r: write(r, ".git/config", "[m]\n\ta = x\v\n\tb = x \f ; c\n\tc = \vx\n\td = \v\n"))
    t("config", "--get", "m.a"), t("config", "--get", "m.b"), t("config", "--get", "m.c"), t("config", "--get", "m.d")
    for value in ("x\v", "x\f", "\v", "x \v\f"):
        ok(ag(t.a, "config", "m.e", value), "config"), same("a value that ends in %r" % value[-1], gt(t.a, "config", "--get", "m.e").out, value.encode() + b"\n")
    # sections without a name, or with a dot in front, are strange but good
    t.do(lambda r: write(r, ".git/config", "[.a]\n\tb = 1\n[ \"x\"]\n\tb = 2\n[.]\n\tc = 3\n[n]\n\tz = 1\n"))
    for args in (["--local", "--list"], ["--get", ".a.b"], ["--get", ".x.b"], ["--get", "..c"], ["--get", ".c"], ["--get", "."], ["--get", ".a."], [".a.b", "5"], [".new.key", "6"], ["..d", "7"], [".e", "8"], ["--unset", ".x.b"], ["--local", "--list"]):
        t("config", *args)
    same("sections with a dot in front", read(t.a, ".git/config"), read(t.b, ".git/config"))


def link(target, path):
    """a link to a directory; on Windows a junction, which every user may make"""
    if WIN:
        import _winapi
        _winapi.CreateJunction(target, path)
    else:
        os.symlink(target, path)


def part_audit():
    t = Twin("audit")
    t.put("a", "a\n"), t.put("b", "b\n"), t.put("d/x", "x\n"), t("add", "."), t("commit", "-qm", "first")

    def made(kind, data):  # an object that nobody checks, in both
        ids = [gt(r, "hash-object", "-t", kind, "-w", "--stdin", "--literally", data=data).out.decode().strip() for r in (t.a, t.b)]
        check(ids[0] == ids[1] and len(ids[0]) == 40, "hash-object --literally: %r" % ids)
        return ids[0]
    top, blob = gt(t.b, "rev-parse", "HEAD^{tree}").out.decode().strip(), gt(t.b, "rev-parse", "HEAD:a").out.decode().strip()
    first = gt(t.b, "rev-parse", "HEAD").out.decode().strip()
    # B-P0-01, A-P0-4: persons that are damaged; A-P1-3: and a commit of theirs that is amended
    for who in ("A <a@b> 86400 +0100", "Alice Without 86400 +0000", "A <a@b>", "A <a@b> ", "A <a@b> x", "A <a@b> 86400", "A <a@b 86400 +0000", "A a@b> 86400 +0000", "<a@b> 86400 +0000", "A <> 86400 +0000", "A", "A <a>b> 86400 +0000", "A <<b>> 86400 +0000", "A <a@b>86400 -0330", "a> <b 86400 +0000", "A <a@b> 86400 0100", "A <a@b> 86400 +0", ""):
        for author, committer, words in ((who, "C <c@d> 86400 +0000", ("--author=A", "--author=0000", "--author=a@b", "--author=WITHOUT")), ("C <c@d> 86400 +0000", who, ("--committer=a@b", "--committer=b> 8"))):
            c = made("commit", ("tree %s\nauthor %s\ncommitter %s\n\nof nobody\n" % (top, author, committer)).encode())
            for args in (["log", "--format=%an|%ae|%al|%ad|%aI|%at|%cn|%ce|%cd|%ct|%s"], ["log"], ["show", "-s", "--format=fuller"], ["show", "-s", "--format=full"], ["show", "-s", "--format=short"]) + tuple(["log", "--oneline", "-i", w] for w in words):
                t(*(args + [c]))
        tag = made("tag", ("object %s\ntype commit\ntag x\ntagger %s\n\nof nobody\n" % (first, who)).encode())
        t("show", "-s", tag)
        if who and not re.search(r"<.*> *86400 [+-]", who):
            c = made("commit", ("tree %s\nauthor %s\ncommitter C <c@d> 1 +0000\n\nof nobody\n" % (top, who)).encode())
            t.do(lambda r: gt(r, "update-ref", "HEAD", c))
            if "<a@b> " not in who + " ":  # git takes the time of now for a date that is missing; here it has to be said
                t("commit", "--amend", "--allow-empty", "-m", "again")
            t("commit", "--amend", "--allow-empty", "-m", "again", "--date=1700000000 +0100"), t("commit", "--amend", "--allow-empty", "-m", "again", "--author=N <n@o>", "--date=1700000000 +0100"), t.state()
        elif re.search(r"<a@b>.*\d{4}$", who):
            t.do(lambda r: gt(r, "update-ref", "HEAD", c)), t("commit", "--amend", "--allow-empty", "-m", "again", "--author=N <n@o>"), t.state()
    t.do(lambda r: gt(r, "update-ref", "HEAD", first)), t("commit", "--amend", "--allow-empty", "-m", "first", "--author=N <n@o>"), t("log", "--format=fuller"), t("commit", "--amend", "-m", "x", "--author=N <n@o>", "--reset-author"), t.state()
    t.do(lambda r: gt(r, "update-ref", "HEAD", first))
    # B-P0-03: tags of tags
    at, kind = first, "commit"
    for i in range(4):
        at, kind = made("tag", ("object %s\ntype %s\ntag x%d\ntagger C <c@d> 86400 +0000\n\ntag %d\n" % (at, kind, i, i)).encode()), "tag"
        t("rev-parse", at + "^{}"), t("rev-parse", at + "^{commit}"), t("rev-parse", at + "^{tree}"), t("show", "-s", at), t("log", "--oneline", at)
        t.do(lambda r: gt(r, "update-ref", "refs/tags/x%d" % i, at))
    t("log", "--oneline", "--decorate", "--all"), ok(ag(t.a, "gc"), "gc"), gt(t.b, "gc", "-q"), t("show", "-s", at)
    same("packed-refs with tags of tags", *(b"\n".join(x for x in read(r, ".git/packed-refs").split(b"\n") if not x.startswith(b"#")) for r in (t.a, t.b)))
    # A-P1-4: trees with a name twice, and trees that only look like it
    for names in ("a a- a/", "a a- a. a/", "a a! a!!- a!/", "a a- a--", "a- a/ a0", "a a- a-b/ ab/", "a/ aa ab/"):
        r = os.path.join(WORK, "audit", "tree")
        rmtree(r), new_repo(r, gt)
        sub = gt(r, "mktree", data=b"").out.decode().strip()
        gt(r, "hash-object", "-w", "--stdin", data=b"a\n")
        data = b"".join((b"40000 " if n.endswith("/") else b"100644 ") + n.rstrip("/").encode() + b"\0" + bytes.fromhex(sub if n.endswith("/") else blob) for n in names.split())
        gt(r, "hash-object", "-t", "tree", "-w", "--stdin", "--literally", data=data)
        x, y = ag(r, "fsck", "--strict"), gt(r, "fsck", "--strict")
        check((x.rc == 0) == (y.rc == 0), "fsck of the tree %s: %r %r" % (names, x, y))
    # A-P0-2: beyond a link, where git writes, or some versions of it
    outside = os.path.join(WORK, "audit", "outside")
    write(outside, "there", "theirs\n"), t.do(lambda r: link(outside, os.path.join(r, "way")))
    for args in (["a", "way/there"], ["-f", "a", "way/there"], ["a", "way/new"], ["d", "way/d"], ["way/there", "c"]):
        bad(ag(t.a, "mv", *args), "mv %s" % " ".join(args))
    if WIN:  # Git for Windows puts the file in the place of the junction, and "mv -f a b/" in that of the file b; git of MSYS2 does not
        bad(ag(t.a, "mv", "a", "way"), "mv a way")
    else:
        t("mv", "a", "way")
    for args in (["a", "new/"], ["-f", "a", "new/"], ["-n", "a", "new/"], ["a", "b/"], ["-f", "a", "b/"], ["a", "b", "new/"], ["d", "new/"], ["a", "new/"]):  # only a directory can become "new/"
        bad(ag(t.a, "mv", *args), "mv -f a b/") if WIN and args == ["-f", "a", "b/"] else t("mv", *args)
    t.state(), t("reset", "-q", "--hard")
    if WIN:
        t.do(lambda r: os.rmdir(os.path.join(r, "way")))
    else:  # it takes the place of the link
        t("mv", "-f", "a", "way"), t.state(), t("reset", "-q", "--hard")
    check(sorted(os.listdir(outside)) == ["there"] and read(outside, "there") == b"theirs\n", "mv has changed what is outside"), t.state()
    # A-P2-1: many files at once into an index with conflicts
    stages = b"".join(b"100644 %s %d\tn%02d\n" % (blob.encode(), s, i) for i in range(20) for s in (1, 2, 3))
    t.do(lambda r: gt(r, "update-index", "--index-info", data=stages))
    for i in range(40):
        t.put("%s/%d" % ("az"[i % 2] + "z", i), "%d\n" % i)
    t("add", "az", "zz"), t("ls-files", "-u"), t.state(), t("reset", "-q", "--hard")
    # A-P0-1: a pack that is older than the one with everything in it, and holds something that is in no other
    r = os.path.join(WORK, "audit", "gc")
    history(r, random.Random(SEED + 9), 8), ok(gt(r, "gc", "-q"), "gc")
    alone = gt(r, "hash-object", "-w", "--stdin", data=b"in the older pack only\n").out.strip()
    name = gt(r, "pack-objects", "-q", ".git/objects/pack/pack", data=alone + b"\n").out.decode().strip()
    path = os.path.join(r, ".git", "objects", alone.decode()[:2], alone.decode()[2:])
    os.chmod(path, stat.S_IWRITE | stat.S_IREAD), os.remove(path)
    for end in (".pack", ".idx"):
        path = os.path.join(r, ".git", "objects", "pack", "pack-" + name + end)
        os.chmod(path, stat.S_IWRITE | stat.S_IREAD), os.utime(path, (time.time() - 500,) * 2)
    ok(ag(r, "gc", "--no-prune"), "gc --no-prune"), same("an object that only the older pack had", gt(r, "cat-file", "-p", alone.decode()).out, b"in the older pack only\n"), fsck(r, "gc --no-prune")
    # A-R1-P0-2: commits whose tree is something else, and one whose parent is such a commit
    t.do(lambda r: gt(r, "reset", "-q", "--hard", first))
    person = "author C <c@d> 86400 +0000\ncommitter C <c@d> 86400 +0000\n\nof nobody\n"
    for it in (blob, first, made("tag", ("object %s\ntype tree\ntag t\ntagger C <c@d> 86400 +0000\n\nof a tree\n" % top).encode())):
        c = made("commit", ("tree %s\nparent %s\n%s" % (it, first, person)).encode())
        for args in (["checkout", c], ["checkout", "-f", c], ["checkout", "-b", "new", c], ["checkout", "-B", "new", c], ["switch", "--detach", c], ["switch", "-c", "new", c], ["reset", "--hard", c], ["checkout", c, "--", "a"], ["rev-parse", c + "^{tree}"], ["archive", c], ["diff", c]):
            t(*args)
        for args in (["restore", "--source", c, "a"], ["rev-parse", c + ":a"], ["reset", "--soft", c]):  # git removes the file, takes the tree of the other commit, goes there
            bad(ag(t.a, *args), " ".join(args))
        t.state()
        above = made("commit", ("tree %s\nparent %s\n%s" % (top, c, person)).encode())
        t.do(lambda r: gt(r, "update-ref", "--no-deref", "HEAD", above)), t("commit", "--amend", "--allow-empty", "-m", "x"), same("HEAD after it", *(gt(r, "rev-parse", "HEAD").out for r in (t.a, t.b)))
        t.do(lambda r: gt(r, "update-ref", "--no-deref", "HEAD", first))
    # R2-P1-01: HEAD is no commit, or one with a parent that is none
    of_first = made("tag", ("object %s\ntype commit\ntag t\ntagger C <c@d> 86400 +0000\n\nx\n" % first).encode())
    head_was = read(t.a, ".git/HEAD").decode().strip()

    def head(line):
        for r in (t.a, t.b):
            write(r, ".git/HEAD", line + "\n")
    for it in (top, blob, of_first):
        head(it)
        for args in (["commit", "--allow-empty", "-m", "x"], ["commit", "--amend", "--allow-empty", "-m", "x"]):
            t(*args)
        for args in (["checkout", first], ["switch", "--detach", first], ["reset", "--hard"], ["reset", "--hard", first]):  # git leads away from it
            bad(ag(t.a, *args), " ".join(args))
        same("HEAD stays", *(read(r, ".git/HEAD") for r in (t.a, t.b)))
        head(first)
        t.do(lambda r: write(r, ".git/MERGE_HEAD", it + "\n"))
        if it != of_first:  # git takes the commit that the tag is of; it never writes a tag there
            t("commit", "--allow-empty", "-m", "x")
        else:
            bad(ag(t.a, "commit", "--allow-empty", "-m", "x"), "a merge with a tag")
        t.do(lambda r: os.remove(os.path.join(r, ".git", "MERGE_HEAD")))
    head(head_was)
    # R3-P1-01: a commit where the history is cut has no parents, and what takes its place has none
    c = Twin("audit-cut")
    c.put("a", "1\n"), c("add", "a"), c("commit", "-q", "-m", "1"), c.put("a", "2\n"), c("commit", "-q", "-a", "-m", "2")
    one, two, files = (gt(c.a, "rev-parse", x).out.decode().strip() for x in ("HEAD^", "HEAD", "HEAD^{tree}"))
    cut = ""
    for parents in ((one,), ("7" * 40,), (one, "7" * 40), (one, files), (one, two)):
        data = ("tree %s\n%s%s" % (files, "".join("parent %s\n" % p for p in parents), person)).encode()
        it = [gt(r, "hash-object", "-t", "commit", "-w", "--stdin", "--literally", data=data).out.decode().strip() for r in (c.a, c.b)][0]
        cut += it + "\n"
        c.do(lambda r: (gt(r, "update-ref", "HEAD", it), write(r, ".git/shallow", cut)))
        c("commit", "--amend", "-m", "x"), c("log", "--format=%H.%P.%s"), c("rev-parse", "HEAD^"), c.state(deep=True), fsck(c.b, "git, at the cut")
        same("what is cut", read(c.a, ".git/shallow"), read(c.b, ".git/shallow"))
    for empty in (["rm", "-q", "--cached", "a"], ["add", "-N", "a"]):  # the first commit of all, without files
        c(*empty), c("commit", "--amend", "-m", "y"), c.state(), c("commit", "--amend", "-m", "y", "a") if empty[0] == "add" else None
    c("rm", "-q", "--cached", "a"), c("commit", "--amend", "--allow-empty", "-m", "z"), c.state(deep=True)
    # R3-P1-02: MERGE_HEAD, all of it or nothing
    c.do(lambda r: (gt(r, "update-ref", "HEAD", two), gt(r, "reset", "-q", "--hard")))
    more = [[gt(r, "commit-tree", "-p", one, "-m", m, files).out.decode().strip() for r in (c.a, c.b)][0] for m in ("m1", "m2")]
    for text in ("%s\n%s\n", "%s\n%s"):
        c.do(lambda r: (gt(r, "reset", "-q", "--hard", two), write(r, ".git/MERGE_HEAD", text % tuple(more)))), c("commit", "-m", "x"), c.state(), c("log", "-1", "--format=%P")
    c.do(lambda r: gt(r, "reset", "-q", "--hard", two))

    def merging(text):
        c.do(lambda r: write(r, ".git/MERGE_HEAD", text))
    for text in ("\n", "corrupt\n", more[0] + " x\n", more[0] + "\n\n", more[0] + more[1] + "\n", more[0] + "\ncorrupt\n", more[0] + "\n" + files + "\n"):
        merging(text), c("commit", "-m", "x"), c.state()
        same("MERGE_HEAD stays, %r" % text, *(read(r, ".git/MERGE_HEAD") for r in (c.a, c.b)))
    for text in ("", more[0][:12] + "\n", "refs/heads/main\n"):  # git takes what names a commit, and nothing for no merge
        merging(text), bad(ag(c.a, "commit", "-m", "x"), "MERGE_HEAD is %r" % text), same("it stays", read(c.a, ".git/MERGE_HEAD"), text.encode())
    merging("%s\r\n%s\r\n" % tuple(more)), ok(ag(c.a, "commit", "-m", "x"), "MERGE_HEAD of another editor")  # git does not
    same("all of its parents", gt(c.a, "log", "-1", "--format=%P").out.strip(), " ".join([two] + more).encode()), fsck(c.a, "a merge of three")
    # A-R1-P1-1: what names an object says of what type it is
    r = os.path.join(WORK, "audit", "types")
    new_repo(r, gt)

    def put(kind, data):
        return gt(r, "hash-object", "-t", kind, "-w", "--stdin", "--literally", data=data).out.decode().strip()

    def tagged(name, it, kind):
        return ("object %s\ntype %s\ntag %s\ntagger C <c@d> 86400 +0000\n\nx\n" % (it, kind, name)).encode()
    ids = {"blob": put("blob", b"a blob\n")}
    ids["tree"] = put("tree", b"100644 f\0" + bytes.fromhex(ids["blob"]))
    ids["commit"] = put("commit", ("tree %s\n%s" % (ids["tree"], person)).encode())
    ids["tag"] = put("tag", tagged("t", ids["commit"], "commit"))
    for want, how in (("tree", "40000"), ("blob", "100644"), ("blob", "100755"), ("blob", "120000"), ("tree", "tree"), ("commit", "parent"), ("commit", "tag"), ("tree", "tag"), ("blob", "tag"), ("tag", "tag")):
        for kind, it in sorted(ids.items()):
            if how == "tag":
                one = put("tag", tagged("u", it, want))
            elif how in ("tree", "parent"):
                one = put("commit", ("tree %s\n%s%s" % (it if how == "tree" else ids["tree"], "parent %s\n" % it if how == "parent" else "", person.replace("nobody", how))).encode())
            else:
                one = put("tree", how.encode() + b" x\0" + bytes.fromhex(it))
            gt(r, "update-ref", "refs/tags/x", one)
            x, y = ag(r, "fsck", "--strict"), gt(r, "fsck", "--strict")
            check((x.rc == 0) == (y.rc == 0) == (kind == want), "fsck, a %s named as a %s (%s): %r %r" % (kind, want, how, x, y))
            gt(r, "update-ref", "-d", "refs/tags/x")
            path = os.path.join(r, ".git", "objects", one[:2], one[2:])
            os.chmod(path, stat.S_IWRITE | stat.S_IREAD), os.remove(path)
    # R2-P1-02: where HEAD leads to, itself and by a tag; nothing else is wrong here
    for kind, it in sorted(ids.items()):
        gt(r, "update-ref", "refs/tags/x", it)
        for line in (it, "ref: refs/tags/x"):
            write(r, ".git/HEAD", line + "\n")
            x, y = ag(r, "fsck", "--strict"), gt(r, "fsck", "--strict")
            check(x.rc and y.rc and b"HEAD is no commit" in x.err and b"HEAD: not a commit" in y.err if kind != "commit" else not x.rc, "fsck, HEAD is %s, a %s: %r %r" % (line, kind, x, y))
    for line in ("ref: refs/heads/none", "ref: refs/tags/none", "1" * 40, "0" * 40):  # not yet born, and nothing
        write(r, ".git/HEAD", line + "\n")
        x, y = ag(r, "fsck", "--strict"), gt(r, "fsck", "--strict")
        check((x.rc == 0) == (line == "ref: refs/heads/none") and (x.rc == 0) == (y.rc == 0), "fsck, HEAD is %s: %r %r" % (line, x, y))
    # R3-P1-03: zeros name nothing, wherever they stand
    write(r, ".git/HEAD", "ref: refs/heads/none\n"), gt(r, "update-ref", "-d", "refs/tags/x")
    for name in ("refs/heads/none", "refs/heads/z", "refs/tags/z"):
        write(r, ".git/" + name, "0" * 40 + "\n")
        x, y = ag(r, "fsck", "--strict"), gt(r, "fsck", "--strict")
        check(x.rc and y.rc, "fsck, zeros in %s: %r %r" % (name, x, y)), os.remove(os.path.join(r, ".git", *name.split("/")))
    for kind, data in (("commit", "tree %s\n%s" % ("0" * 40, person)), ("commit", "tree %s\nparent %s\n%s" % (ids["tree"], "0" * 40, person)), ("tag", tagged("z", "0" * 40, "commit").decode())):
        it = put(kind, data.encode())
        for reached in (False, True):
            if reached:
                write(r, ".git/refs/tags/z", it + "\n")
            x, y = ag(r, "fsck", "--strict"), gt(r, "fsck", "--strict")
            check((x.rc != 0) == (y.rc != 0) == reached and (it.encode() in x.err) == reached, "fsck, zeros in a %s, %r: %r %r" % (kind, reached, x, y))
        path = os.path.join(r, ".git", "objects", it[:2], it[2:])
        os.remove(os.path.join(r, ".git", "refs", "tags", "z")), os.chmod(path, stat.S_IWRITE | stat.S_IREAD), os.remove(path)
    # R4-P1-01, R4-P1-02: refs that cannot be read; gc removes nothing then, and fsck says it
    base = area("audit-refs")
    r = os.path.join(base, "r")
    new_repo(r, gt), gt(r, "config", "core.logallrefupdates", "false"), write(r, "a", "1\n"), gt(r, "add", "a"), gt(r, "commit", "-q", "-m", "1"), gt(r, "checkout", "-q", "-b", "side")
    write(r, "a", "2\n"), gt(r, "commit", "-q", "-a", "-m", "2"), gt(r, "checkout", "-q", "main")
    side, here = gt(r, "rev-parse", "side").out.decode().strip(), gt(r, "rev-parse", "main").out.decode().strip()
    write(r, ".git/worktrees/w/HEAD", here + "\n"), write(r, ".git/worktrees/w/commondir", "../..\n"), write(r, ".git/worktrees/w/gitdir", base.replace(os.sep, "/") + "/w/.git\n")
    write(base, "w/.git", "gitdir: ../r/.git/worktrees/w\n"), check(gt(r, "rev-parse", "--verify", "HEAD^{tree}").rc == 0, "the repository of these")
    zero, seven, last = "0" * 40, "7" * 40, "refs/heads/side"
    refuse = [(last, "corrupt\n"), (last, side + "_\n"), (last, " " + side + "\n"), (last, side[:30]), (last, ""), (last, zero + "\n"), (last, seven + "\n"), ("refs/tags/t", side + "_\n"), ("refs/heads/a..b", side + "\n"), ("refs/bisect/bad", side + "_\n"), ("HEAD", " " + side + "\n"),
              ("HEAD", zero + "\n"), ("HEAD", seven + "\n"), ("HEAD", "ref: ../config\n"), ("worktrees/w/HEAD", zero + "\n"), ("worktrees/w/HEAD", seven + "\n"), ("packed-refs", zero + " refs/heads/z\n"), ("packed-refs", seven + " refs/heads/z\n"), ("packed-refs", "corrupt\n")]
    stricter = [("HEAD", "ref: refs/tags/none\n"), ("worktrees/w/HEAD", "corrupt\n"), ("refs/heads/b", "ref: ../config\n"), ("refs/heads/b", "ref: refs/heads/b..c\n"), ("refs/heads/b", "ref: config\n"), ("refs/heads/b", "ref: refs/heads/b\n")]
    fine = [("refs/remotes/origin/HEAD", "ref: refs/remotes/origin/gone\n"), ("refs/heads/b", "ref: refs/heads/gone\n"), ("refs/heads/b", "ref: refs/heads/side\n"), ("HEAD", "ref: refs/heads/none\n"), ("refs/heads/x.lock", ""), ("MERGE_HEAD", seven + "\n"), ("FETCH_HEAD", seven + "\t\tx\n")]

    def damaged(job):
        name, text, how = job
        both = []
        for who, tool in (("a", ag), ("b", gt)):
            d = os.path.join(base, "%s%d" % (who, jobs.index(job)))
            shutil.copytree(r, d)
            if how != "fine" and last not in name and "packed" not in name:
                os.remove(os.path.join(d, ".git", *last.split("/")))
            write(d, ".git/" + name, text)
            here_only = ("--git-dir=" + os.path.join(d, ".git"), "--work-tree=" + d) if tool is gt else ()  # with a damaged HEAD git takes the next repository above
            look, tidy = tool(d, *(here_only + ("fsck", "--strict"))), tool(d, *(here_only + ("gc", "-q", "--prune=now")))
            stays = read(d, ".git/" + name) == text.encode() if name != "packed-refs" else text.split()[0].encode() in read(d, ".git/packed-refs")
            write(d, ".git/HEAD", side + "\n"), write(d, ".git/refs/heads/side", side + "\n")
            for f in (name, "worktrees/w/HEAD") if name not in ("HEAD", last) else ("worktrees/w/HEAD",):
                os.path.lexists(os.path.join(d, ".git", *f.split("/"))) and os.remove(os.path.join(d, ".git", *f.split("/")))
            shutil.rmtree(os.path.join(d, ".git", "worktrees"), onerror=force)
            both.append((look, tidy, stays, gt(d, "cat-file", "-e", side).rc == 0))
            rmtree(d)
        return job, both
    jobs = [(n, x, "refuse") for n, x in refuse] + [(n, x, "stricter") for n, x in stricter] + [(n, x, "fine") for n, x in fine]
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        for (name, text, how), (a, b) in pool.map(damaged, jobs):
            what = "%s is %r, %s: %r %r" % (name, text, how, a, b)
            check((a[1].rc == 0) == (how == "fine") and a[2] and a[3] and (b[1].rc == 0) == (how != "refuse"), "gc, " + what)
            check(a[0].rc == 0 if how == "fine" and "gone" not in text else a[0].rc == 1, "fsck, " + what)
            check(a[0].rc != 0 or b[0].rc == 0, "fsck where git finds something, " + what)
    # R5-P0-01, R5-P1-01, R5-P1-02: links below refs/, what belongs to one working tree, and what packed-refs has of the same name
    base = area("audit-hidden")
    r, w = os.path.join(base, "r"), ".git/worktrees/w/"
    new_repo(r, gt), gt(r, "config", "core.logallrefupdates", "false"), write(r, "a", "1\n"), gt(r, "add", "a"), gt(r, "commit", "-q", "-m", "1")
    here = gt(r, "rev-parse", "main").out.decode().strip()
    lonely = gt(r, "commit-tree", "-m", "only one ref names it", gt(r, "log", "-1", "--format=%T").out.decode().strip()).out.decode().strip()
    write(r, w + "HEAD", here + "\n"), write(r, w + "commondir", "../..\n"), write(r, ".git/more/x", lonely + "\n"), check(len(lonely) == 40, "a commit that nobody names")
    own, old = ["bisect/bad", "worktree/x", "rewritten/a/b"], "%s refs/heads/old\n" % lonely
    # file, text, where gc runs, does git keep the commit, does gc succeed: with git, here. Here it is kept unless gc succeeds and says nothing
    cases = [(at + "refs/" + n, lonely + "\n", v, (at == ".git/") == (v == "r"), True, True) for at in (".git/", w) for n in own for v in ("r", "w")]
    cases += [(at + "refs/bisect/bad", text, "r", at == ".git/", at != ".git/", False) for at in (".git/", w) for text in ("corrupt\n", zero + "\n", seven + "\n")]
    cases += [("packed-refs", here + text, "r", False, True, False) for text in (" config\n", " foo/bar\n", " HEAD\n")] + [("packed-refs", text, "r", True, False, False) for text in ("^%s\n" % here, "%s refs/heads/z\n^%s\n^%s\n" % (here, here, here))]
    cases += [("hidden", "ref: refs/heads/gone\n", "r", False, True, True), ("hidden", "corrupt\n", "r", True, False, False)]
    cases += [("link", to, "r", True, True, False) for to in ("r/.git/more", "out")] + [("link", "r/.git/refs/heads", "r", False, None, False)]

    def hidden(job):
        name, text, where, kept, git_ok, ag_ok = job
        both = []
        for who, tool in (("a", ag), ("b", gt)):
            top = os.path.join(base, "%s%d" % (who, cases.index(job)))
            d, tree = os.path.join(top, "r"), os.path.join(top, "w")
            shutil.copytree(r, d), write(tree, ".git", "gitdir: %s/%s\n" % (d.replace(os.sep, "/"), w[:-1])), write(d, w + "gitdir", tree.replace(os.sep, "/") + "/.git\n"), write(top, "out/x", lonely + "\n"), write(top, "out/.hidden", "SECRET\n")
            file = ".git/refs/heads/old" if name == "hidden" else ".git/packed-refs" if name == "packed-refs" else name
            if name == "link":
                link(os.path.join(top, *text.split("/")), os.path.join(d, ".git", "refs", "heads", "there"))
            else:
                write(d, file, text), name == "hidden" and write(d, ".git/packed-refs", old)
            view = d if where == "r" else tree
            log, look, tidy = tool(d, "log", "--all", "--format=%H"), tool(view, "fsck", "--strict"), tool(view, "gc", "-q", "--prune=now")
            stays = os.path.exists(os.path.join(top, "out", "x")) if name == "link" else tidy.rc == 0 and name == "packed-refs" or read(d, file) == text.encode()
            name != "packed-refs" or os.remove(os.path.join(d, ".git", "packed-refs"))
            both.append((log, look, tidy, stays, gt(d, "cat-file", "-t", lonely).out == b"commit\n"))
            rmtree(top)
        return job, both
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        for (name, text, where, kept, git_ok, ag_ok), (a, b) in pool.map(hidden, cases):
            what = "%s is %r, from %s: %r %r" % (name, text, where, a, b)
            check((a[2].rc == 0) == ag_ok and a[3] and a[4] == (name != "hidden" or not ag_ok) and (git_ok is None or (b[2].rc == 0) == git_ok) and (b[3] or name == "link") and b[4] == kept, "gc, " + what)
            check((a[1].rc == 0) == (ag_ok and name != "hidden") and (a[1].rc != 0 or b[1].rc == 0) and b"SECRET" not in a[1].err + a[2].err + a[0].err, "fsck, " + what)
            check(name != "hidden" or sorted(a[0].out.split()) == sorted(b[0].out.split()) == [here.encode()] or b[0].rc != 0 and a[0].out.split() == [here.encode()], "what is hidden, " + what)
    # R6-P0-01, R6-P1-02: links in the place of logs, of what gc removes, and of what other working trees have
    base = area("audit-links")
    shutil.copytree(r, os.path.join(base, "r"))
    r, sub = os.path.join(base, "r"), "objects/info/"
    gt(r, "config", "core.logallrefupdates", "true"), gt(r, "branch", "side"), gt(r, "branch", "sub/x")
    theirs = {"x": "precious\n", "victim": "precious\n", "commit-graph": "x\n", "commit-graphs/db": "x\n", "packs": "x\n", "HEAD": "ref: SECRET\n", "worktree/.hidden": "SECRET\n", "wt/HEAD": "ref: SECRET\n", "wt/commondir": "../..\n"}
    commit, tidies, looks, heads = "commit -q --allow-empty -m x", "gc -q --prune=now", "fsck --strict", "logs/refs/heads/"
    # what is a link, to what outside, where, what is run there, does it succeed: with git (None: that depends on its version, or on whose git for Windows it is), here
    cases = [("logs/HEAD", "", "r", commit, False, False), ("logs", "", "r", commit, True, False), (heads + "main", "", "r", commit, False, False), ("logs", "", "r", "branch new", True, False), (heads + "ext", "", "r", "branch ext/new", True, False), (heads + "sub", "", "r", "branch -D sub/x", True, False)]
    cases += [(heads + "sub", "", "r", "branch -m sub/x new", True, False), (heads + "new", "", "r", "branch -m side new", None if WIN else True, False), ("logs/HEAD", "", "r", "branch -m main new", False, False), (sub + "commit-graphs", "commit-graphs", "r", tidies, True, True), (sub[:-1], "", "r", tidies, True, False)]
    cases += [("refs/heads/ext", "", "r", "branch ext/a/b", True, False), ("refs/heads/ext", "", "r", "branch -D ext/a/b", False, False), ("refs/heads/ext", "", "r", "branch -D ext/x", False, False), ("worktrees/w/refs", "", "w", "branch -a", True, True)]
    cases += [(at, to, v, line, None if line == looks else True, False) for at, to, views in (("worktrees/evil", "wt", "rw"), ("worktrees", "", "r"), ("worktrees/w/refs", "", "rw")) for v in views for line in (looks, tidies)]
    if not WIN:  # links to files
        cases += [("logs/HEAD", "x", "r", commit, True, False), (heads + "sub/x", "x", "r", "branch -D sub/x", True, False), ("worktrees/w/HEAD", "wt/HEAD", "r", looks, None, False), ("worktrees/w/HEAD", "wt/HEAD", "r", tidies, True, False), ("ORIG_HEAD", "wt/HEAD", "r", tidies, True, False)]

    def placed(job, who):  # a copy with the other working tree in its place
        top = os.path.join(base, "%s%s" % (who, job))
        d, tree = os.path.join(top, "r"), os.path.join(top, "w")
        shutil.copytree(r, d), write(tree, ".git", "gitdir: %s/%s\n" % (d.replace(os.sep, "/"), w[:-1])), write(d, w + "gitdir", tree.replace(os.sep, "/") + "/.git\n")
        return top, d, tree

    def linked(job):
        at, to, where, line, _, _ = cases[job]
        both = []
        for who, tool in (("a", ag), ("b", gt)):
            top, d, tree = placed(job, who)
            for name, text in theirs.items():
                write(top, "out/" + name, text)
            path = os.path.join(d, ".git", *at.split("/"))
            rmtree(path) if os.path.isdir(path) else os.path.exists(path) and os.remove(path)
            os.makedirs(os.path.dirname(path), exist_ok=True), link(os.path.normpath(os.path.join(top, "out", to)), path)
            x = tool(d if where == "r" else tree, *line.split())
            files = {os.path.relpath(os.path.join(a, f), os.path.join(top, "out")).replace(os.sep, "/"): read(a, f) for a, _, fs in os.walk(os.path.join(top, "out")) for f in fs}
            both.append((x, files == {k: v.encode() for k, v in theirs.items()} and len(os.listdir(os.path.join(top, "out"))) == 8, [read(d, ".git/" + f) for f in ("HEAD", "refs/heads/main", "refs/heads/side", "refs/heads/sub/x") if x.rc], gt(base, "--git-dir=" + d + "/.git", "cat-file", "-e", lonely).rc == 0))
            rmtree(top)
        return job, both
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        for job, (a, b) in pool.map(linked, range(len(cases))):
            what = "%r: %r %r" % (cases[job], a, b)
            check((a[0].rc == 0) == cases[job][5] and a[1] and b"SECRET" not in a[0].out + a[0].err and b".hidden" not in a[0].out + a[0].err, "behind a link, " + what)
            check(not a[0].rc or a[3] and a[2] == [b"ref: refs/heads/main\n"] + [here.encode() + b"\n"] * 3, "nothing is changed, " + what)
            check(cases[job][4] is None or (b[0].rc == 0) == cases[job][4], "git, " + what)
    # R6-P1-01: a branch that leads to what each working tree has of its own: git looks at this one's only
    cases = [(name, at, v, text) for name in ("BISECT_HEAD", "NOTES_MERGE_HEAD", "ORIG_HEAD", "refs/worktree/x") for at in (".git/", w) for v in "rw" for text in (lonely + "\n", "corrupt\n")]

    def leads(job):
        name, at, where, text = cases[job]
        both = []
        for who, tool in (("a", ag), ("b", gt)):
            top, d, tree = placed(job, who)
            write(d, ".git/refs/heads/sym", "ref: %s\n" % name), write(d, at + name, text)
            view, own_view = d if where == "r" else tree, d if at == ".git/" else tree
            look, tidy, again = tool(own_view, "fsck", "--strict"), tool(view, "gc", "-q", "--prune=now"), tool(view, "gc", "-q", "--prune=now")
            both.append((look, tidy, again, read(d, at + name) == text.encode(), gt(d, "cat-file", "-e", lonely).rc == 0, gt(own_view, "rev-parse", "-q", "--verify", "refs/heads/sym").out.decode().strip(), gt(own_view, "fsck", "--strict").rc))
            rmtree(top)
        return job, both
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        for job, (a, b) in pool.map(leads, range(len(cases))):
            name, at, where, text = cases[job]
            good, what = text != "corrupt\n", "%r: %r %r" % (cases[job], a, b)
            check((a[0].rc == 0) == (a[1].rc == 0) == (a[2].rc == 0) == good and a[3] and a[4], "gc, " + what)
            check(not good or a[5] == lonely and a[6] == 0, "git finds it here, " + what)
            mine = (at == ".git/") == (where == "r")
            check((b[1].rc == 0) == (good or not mine or name[:5] != "refs/") and (b[4] or not good or not mine), "git, " + what)
    # R7-P0-01, R7-P1-01, R7-P1-02: what .git consists of, moved away, and a link in its place: git goes there, also to write and to remove
    base = area("audit-behind")
    status, made = "status --porcelain", {"logs/HEAD": "%s %s x <x> 1 +0000\tx\n" % (zero, here), w[5:] + "logs/HEAD": "%s %s x <x> 1 +0000\tx\n" % (zero, here), "packed-refs": lonely + " refs/heads/old\n", "MERGE_HEAD": lonely + "\n", "MERGE_MSG": "x\n", "shallow": here + "\n"}
    cases = [(at, v, line) for at, views in (("objects", "r"), ("objects/info", "r"), ("objects/pack", "rw"), ("objects/" + here[:2], "r"), ("logs", "rw"), ("worktrees/w/logs", "rw"), ("refs", "rw"), ("worktrees", "rw"), ("worktrees/w", "rw")) for v in views for line in (tidies, looks)]
    cases += [("objects", "r", commit), ("objects/pack", "r", commit), ("refs", "r", commit), ("refs", "r", "branch new"), ("worktrees", "w", commit), ("worktrees/w", "w", commit), ("info", "r", status)]
    if not WIN:  # links to files
        cases += [(at, "r", tidies) for at in ("index", "worktrees/w/index", "config", "packed-refs", "shallow", "MERGE_HEAD")] + [(at, "r", commit) for at in ("index", "MERGE_HEAD", "MERGE_MSG", "config")]
        cases += [("worktrees/w/commondir", "w", status), ("info/exclude", "r", status), ("config", "r", "config a.b c"), ("packed-refs", "r", "branch -a")]

    def moved(job):
        at, where, line = cases[job]
        both = []
        for who, tool in (("a", ag), ("b", gt)):
            top, d, tree = placed(job, who)
            gt(tree, "reset", "-q", "--hard"), gt(d, "reset", "-q", "--hard"), write(d, w + "commondir", d.replace(os.sep, "/") + "/.git\n")
            for name in made:
                if name == at or at in ("logs", "worktrees/w/logs") and name == at + "/HEAD":
                    write(d, ".git/" + name, made[name])
            path, out = os.path.join(d, ".git", *at.split("/")), os.path.join(top, "out")
            shutil.move(path, out), link(out, path)
            for name in ("multi-pack-index", "tmp_obj_x", "tmp_pack_x") if at[:7] == "objects" and line == tidies else ():
                write(out, name, "precious\n")
            before = contents(top)
            x = tool(d if where == "r" else tree, *line.split())
            after = contents(top)
            if os.path.lexists(path):  # git removes a MERGE_HEAD
                os.rmdir(path) if WIN else os.remove(path)
            shutil.move(out, path)
            both.append((x, before == after, gt(d, "rev-parse", "main", "side", "sub/x").out.split() == [here.encode()] * 3, gt(d, "cat-file", "-e", lonely).rc == 0))
            rmtree(top)
        return job, both

    def contents(top):  # a link is not followed
        return {os.path.relpath(os.path.join(at, f), top): None if os.path.islink(os.path.join(at, f)) else read(at, f) for at, _, fs in os.walk(top) for f in fs}
    if not WIN:  # nobody writes to it: whoever reads it waits for ever
        d = placed("f", "a")[1]
        os.remove(os.path.join(d, ".git", "index")), os.mkfifo(os.path.join(d, ".git", "index")), check(ag(d, *looks.split()).rc == 0 and ag(d, *tidies.split()).rc == 0, "an index that is a pipe")
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        for job, (a, b) in pool.map(moved, range(len(cases))):
            what = "%r: %r %r" % (cases[job], a, b)
            check(a[0].rc == 1 and (b"is a symbolic link, and not followed" in a[0].err or cases[job][0] in ("refs", "packed-refs")) and all(a[1:]), "in place of a part of .git, " + what)
            check(b[0].rc == 0 or cases[job][0] == "refs" and cases[job][2] == looks, "git, " + what)  # its fsck does not follow this one either, since 2.48
    # R8-P0-01: commondir leads to what is a link in .git, or the way to it does: git goes there. %s is the directory of all of these
    base, show = area("audit-common"), "log -1 --format=%H"
    ways = [("r/.git", "sub_common", "r/.git/sub_common", "r/.git/sub_common"), ("r/.git", "sub/./b", "r/.git/sub/b", "r/.git/sub"), ("r/.git/worktrees/v", "../../sub_common", "r/.git/sub_common", "r/.git/sub_common"), ("r/.git/worktrees/v", "%s/other/.git", None, "r/.git/worktrees"),
            ("r/.git/worktrees/sub/w", "%s/other/.git", None, "r/.git/worktrees"), ("r/.git/worktrees/sub/w", "../../..", None, "r/.git/worktrees/sub"), ("r/.git/worktrees/v", "%s/other/.git/sub_common", "other/.git/sub_common", "other/.git/sub_common"),
            ("r/.git/modules/a/b", None, "r/.git/modules/a/b", "r/.git/modules"), ("x.git/worktrees/sub/w", "%s/other/.git", "x.git", "x.git/worktrees"), ("bare/worktrees/v", "../..", "bare", "bare/worktrees")]
    if WIN:  # other names of the same directory
        ways += [(name + "/worktrees/sub/w", "%s/other/.git", None, "r/.git/worktrees") for name in ("r/.GIT", "r/GIT~1") if name[-1] != "1" or os.path.exists(os.path.join(r, "GIT~1"))]

    def common(i):
        (leads, to, made, at), top = ways[i], os.path.join(base, str(i))
        v, path, out, front = os.path.join(top, "v"), os.path.join(top, *at.split("/")), os.path.join(top, "out"), top.replace(os.sep, "/")
        shutil.copytree(r, os.path.join(top, "r")), shutil.copytree(r, os.path.join(top, "other")), made and shutil.copytree(os.path.join(r, ".git"), os.path.join(top, *made.split("/")))
        to and (write(top, leads + "/HEAD", "ref: refs/heads/main\n"), write(top, leads + "/commondir", to.replace("%s", front) + "\n"))
        write(top, "v/.git", "gitdir: %s/%s\n" % (front, leads)), write(out, "x", "precious\n")
        good = [tool(v, *show.split()).out.decode().strip() for tool in (ag, gt)]
        shutil.move(path, os.path.join(out, "there")), link(os.path.join(out, "there"), path)
        before = contents(top)
        ours = [ag(v, *line.split()) for line in (show, status, looks, tidies, commit, "branch new", "config a.b c", "add -A")]
        kept, theirs = before == contents(top), gt(v, *show.split())
        os.rmdir(path) if WIN else os.remove(path)
        rmtree(top)
        return i, good, ours, kept, theirs
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        for i, good, ours, kept, theirs in pool.map(common, range(len(ways))):
            check(good == [here] * 2 and all(x.rc == 1 and b"is a symbolic link, and not followed" in x.err for x in ours) and kept, "through a link in .git, %r: %r %r" % (ways[i], good, ours))
            check(theirs.out.decode().strip() == ("" if ways[i][0].startswith(ways[i][3]) and ways[i][1] and ways[i][1][:2] == ".." else here), "git, through a link in .git, %r: %r" % (ways[i], theirs))  # ".." is the one of what the link leads to
    # R8-P2-01: the hooks that git runs. Here nobody asks what is behind a link
    for who, tool in (("a", ag), ("b", gt)):
        d = os.path.join(base, "hooks-" + who)
        shutil.copytree(r, d), write(d, ".git/hooks/pre-commit", "#!/bin/sh\necho ran >ran\n", 0o755)
        out, path = os.path.join(base, "hooks-out-" + who), os.path.join(d, ".git", "hooks")
        shutil.move(path, out), link(out, path)
        x, y = tool(d, *commit.split()), tool(d, *(commit + " --no-verify").split())
        check(y.rc == 0 and (x.rc == 0 and os.path.exists(os.path.join(d, "ran")) if tool is gt else x.rc == 1 and b"is a symbolic link, and not followed" in x.err and b"pre-commit" not in x.err + y.err), "hooks/ is a link, %s: %r %r" % (who, x, y))
        os.rmdir(path) if WIN else os.remove(path)
    # R8-P1-02: each line of .git/shallow is one name. git reads its first 40 characters
    d = os.path.join(base, "shallow")
    shutil.copytree(r, d), gt(d, *commit.split()), gt(d, *commit.split())
    cut = gt(d, "rev-parse", "HEAD~1").out.decode().strip()
    for text, theirs, ours in ((cut + "\n", 1, 1), (cut, 1, 1), (cut + "\r\n", 1, 1), (cut.upper() + "\n", 1, 1), ("", 1, 1), (cut + "\n\n", 0, 0), ("\n" + cut + "\n", 0, 0), (cut + "\nBAD\n", 0, 0), (cut[1:] + "\n", 0, 0), (cut + " x\n", 1, 0), (cut + "a\n", 1, 0)):
        write(d, ".git/shallow", text)
        a, b = ag(d, "log", "--format=%H"), gt(d, "log", "--format=%H")
        check((a.rc == 0) == bool(ours) == (ag(d, *looks.split()).rc == 0) and (b.rc == 0) == bool(theirs) and (not ours or a.out == b.out), "shallow is %r: %r %r" % (text, a, b))
    # R8-P1-01: what a gc has left that ended between the two files of its pack is not taken for the pack
    d = os.path.join(base, "half")
    shutil.copytree(r, d), gt(d, *tidies.split()), write(d, "new", "x\n"), gt(d, "add", "new"), gt(d, *commit.split())
    for who, tool in (("a", ag), ("b", gt)):
        done = os.path.join(base, "half-" + who)
        shutil.copytree(d, done), ok(tool(done, *tidies.split()), "gc"), rmtree(os.path.join(done, ".git", "logs"))
        store = os.path.join(done, ".git", "objects", "pack")
        for part in (".pack", ".idx"):
            it = os.path.join(base, "half" + part + who)
            shutil.copytree(d, it), [shutil.copy(os.path.join(store, n), os.path.join(it, ".git", "objects", "pack")) for n in os.listdir(store) if n.endswith(part)]
            ok(tool(it, *tidies.split()), "gc with an old %s, %s" % (part, who)), rmtree(os.path.join(it, ".git", "objects", "info")), os.makedirs(os.path.join(it, ".git", "objects", "info")), fsck(it, "gc with an old %s, %s" % (part, who))


PARTS = ["twin", "walk", "diffs", "paths", "ignore", "packs", "revs", "archive", "local", "http", "config", "audit"]


def main():
    global CLI, WORK, GIT, SEED
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cli", required=True), ap.add_argument("--work", default="build/parity"), ap.add_argument("--git", default="git"), ap.add_argument("--seed", type=int, default=1), ap.add_argument("parts", nargs="*", metavar="PART")
    a = ap.parse_args()
    parts = a.parts or PARTS
    if [p for p in parts if p not in PARTS]:
        ap.error("the parts are " + ", ".join(PARTS))
    CLI, WORK, GIT, SEED = os.path.abspath(a.cli), os.path.realpath(a.work), shutil.which(a.git) or a.git, a.seed
    os.makedirs(os.path.join(WORK, "home"), exist_ok=True)
    version = subprocess.run([GIT, "--version"], stdout=subprocess.PIPE).stdout.decode().strip()
    if len(parts) > 1:  # each in its own process, all at once
        start, bad = time.time(), 0
        ps = [(p, subprocess.Popen([sys.executable, os.path.abspath(__file__), "--cli", CLI, "--work", os.path.join(WORK, p), "--git", GIT, "--seed", str(SEED), p], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)) for p in parts]
        for _, p in ps:
            sys.stdout.write(p.communicate()[0].decode("utf-8", "replace")), sys.stdout.flush()
            bad += p.returncode != 0
        print("interop_parity: %d of %d parts agree with %s (%.0f s)" % (len(ps) - bad, len(ps), version, time.time() - start))
        return 1 if bad else 0
    start = time.time()
    globals()["part_" + parts[0]]()
    print("  %-8s %5d checks, %d failed (%.0f s)" % (parts[0], COUNT[0], len(FAILS), time.time() - start), flush=True)
    return 1 if FAILS else 0


if __name__ == "__main__":
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")
    sys.exit(main())
