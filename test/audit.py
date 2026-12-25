#!/usr/bin/env python3
"""audit.py - the hard gates of acuens/git, Python standard library only.

    audit.py --binaries build --os windows|linux|macos --cli-max N --nonet-max N [--glibc-max 2.34]
    audit.py --source .            layout, includes, no libm or third-party code, limits as in invariants.json, LF, documents
    audit.py --deps .              deps.lock pins acuens/pack, tls and net file by file, the cache matches it
    audit.py --workflows .github/workflows
    audit.py --privacy . [--any-author]
                                   --any-author (CI, release, other clones): any commit author, and remotes
                                   allowed when their URLs carry no token, password, user path or e-mail
"""
import ast
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

FAILS = []
VERSION = "1.0.0"
# the budgets of the program, stripped; build.sh and AGENTS.md have the same numbers
BUDGET = {"MAX_LINUX_GCC": 450000, "MAX_LINUX_CLANG": 470000, "MAX_WIN_GCC": 460000, "MAX_WIN_CLANG": 485000, "MAX_MACOS": 490000, "MAX_NONET_LINUX_GCC": 240000}


def check(ok, msg):
    if not ok:
        FAILS.append(msg)
        print("FAIL " + msg)
    return ok


def read(path):
    with open(path, "rb") as f:
        return f.read()


def run(*cmd):
    p = subprocess.run(list(cmd), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return p.returncode, p.stdout.decode("utf-8", "replace").replace("\r\n", "\n"), p.stderr.decode("utf-8", "replace")


def tool(*names):
    for n in names:
        if shutil.which(n):
            return n
    return None


def tracked(root):
    rc, out, _ = run("git", "-C", root, "ls-files", "-z") if tool("git") else (1, "", "")
    if rc == 0 and out:
        return [f for f in out.split("\0") if f and os.path.exists(os.path.join(root, f))]
    files = []
    for d, dirs, fs in os.walk(root):
        dirs[:] = [x for x in dirs if x not in (".git", "build", ".venv", "__pycache__")]
        files += [os.path.relpath(os.path.join(d, f), root).replace("\\", "/") for f in fs]
    return files


def code_only(text):
    """C source without comments and string literals"""
    out, i, n = [], 0, len(text)
    while i < n:
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
            out.append(" ")
        elif text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif text[i] in "\"'":
            q, j = text[i], i + 1
            while j < n and text[j] != q:
                j += 2 if text[j] == "\\" else 1
            out.append(q + q)
            i = j + 1
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


# ---------------------------------------------------------------- binaries

UNITS = ("util", "hash", "os", "obj", "odb", "pack", "ref", "rev", "cfg", "ignore", "index", "work", "diff", "pkt", "http", "sync", "repo", "tree", "log", "tar", "gc", "cmd", "self")
UCRT = r"API-MS-WIN-CRT-[A-Z0-9-]+\.DLL|UCRTBASE\.DLL"
STATE = {"interrupted", "path", "zeros"}  # two for a signal handler, and zeros that nothing writes to: they take no room in the program


def macho_symbols(lib):
    """the global symbols that the 64-bit Mach-O objects of an archive define: GNU nm does not know them, and not
    every machine with clang has llvm-nm"""
    data, syms, at = read(lib), [], 8
    while data[:8] == b"!<arch>\n" and at + 60 <= len(data):
        name, size = data[at:at + 16], int(data[at + 48:at + 58])
        o = data[at + 60:at + 60 + size]
        at += 60 + size + (size & 1)
        if name.startswith(b"#1/"):  # BSD: the name comes before the object
            o = o[int(name[3:]):]
        if o[:4] != b"\xcf\xfa\xed\xfe":
            continue
        cmd = 32
        for _ in range(struct.unpack_from("<I", o, 16)[0]):
            kind, length = struct.unpack_from("<II", o, cmd)
            if kind == 2:  # LC_SYMTAB
                table, n, names = struct.unpack_from("<III", o, cmd + 8)
                for i in range(n):
                    strx, typ, _sect, _desc, value = struct.unpack_from("<IBBHQ", o, table + 16 * i)
                    if typ & 1 and not typ & 0xE0 and (typ & 0x0E or value):  # external, not for debuggers, defined or common
                        syms.append(o[names + strx:o.index(b"\0", names + strx)].decode())
            cmd += length
    return syms


def symbols(lib, what, least):
    syms = macho_symbols(lib)
    if not syms:
        _, out, _ = run(tool("nm", "llvm-nm"), "-f", "sysv", "--defined-only", lib)  # name|value|class|type|size|line|section
        every = [[x.strip() for x in ln.split("|")] for ln in out.splitlines() if ln.count("|") == 6]
        syms = [x[0] for x in every if x[2] in "TDRBCSVW"]
        state = sorted({re.sub(r"\.\d+$", "", x[0]).split(".")[-1] for x in every if x[2] in "bBdDcC" and not x[0].startswith((".", "$")) and not x[6].startswith(".data.rel.ro")} - STATE)
        check(not state, "%s: the library has state that is not in an agit: %s" % (what, state))
    bad = [s for s in syms if not re.match(r"^_?(?:agit|ag)_[a-z0-9_]+$", s) and not s.startswith((".refptr.", ".weak."))]
    check(len(syms) >= least and not bad, "%s: library symbols outside agit_ and ag_ (the dependencies have archives of their own): %s of %d" % (what, bad[:10], len(syms)))
    check(not any(re.match(r"^_?w?main$", s) for s in syms), "%s: the library defines main" % what)
    return len(syms)


def macho_selftest():
    """macho_symbols() on an object made here byte by byte, so that no compiler is needed: a function, a loose constant
    in __TEXT,__const (class 'S'), a common one, and a local and an undefined one that do not count"""
    names, table = b"\0", b""
    for name, kind, sect, value in ((b"_ag_f", 0x0F, 1, 0), (b"_loose", 0x0F, 2, 8), (b"_ag_common", 0x01, 0, 16), (b"_local", 0x0E, 1, 4), (b"_memcpy", 0x01, 0, 0)):
        table += struct.pack("<IBBHQ", len(names), kind, sect, 0, value)
        names += name + b"\0"
    head = struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 1, 1, 24, 0, 0)
    obj = head + struct.pack("<6I", 2, 24, 56, 5, 56 + len(table), len(names)) + table + names
    lib = b"!<arch>\n" + b"%-16s%-12d%-6d%-6d%-8s%-10d`\n" % (b"#1/8", 0, 0, 0, b"100644", len(obj) + 8) + b"ag_xx.o\0" + obj + b"\n" * (len(obj) & 1)
    os.makedirs("build", exist_ok=True)
    fd, path = tempfile.mkstemp(suffix=".a", dir=os.path.abspath("build"))
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(lib)
        got = macho_symbols(path)
        check(got == ["_ag_f", "_loose", "_ag_common"], "macho: the reader finds %s in an archive made for it" % got)
    finally:
        os.remove(path)


def program(exe, osname, glibc_max, net):
    """what the program asks of the system: a line about it"""
    what = "binaries: %s" % os.path.basename(exe)
    if osname == "windows":
        _, pe, _ = run(tool("objdump", "llvm-objdump"), "-p", exe)
        dlls = sorted({x.upper() for x in re.findall(r"DLL Name: (\S+)", pe)})
        others = [x for x in dlls if not re.match("^(?:%s)$" % UCRT, x)]
        may = {"CRYPT32.DLL", "KERNEL32.DLL", "WS2_32.DLL"} if net else {"KERNEL32.DLL"}
        check(set(others) <= may and (not net or "WS2_32.DLL" in others) and len(dlls) > len(others), "%s imports %s (allowed: %s and the UCRT)" % (what, others, sorted(may)))
        for flag in ("DYNAMIC_BASE", "HIGH_ENTROPY_VA", "NX_COMPAT"):
            check(flag in pe, "%s: %s missing" % (what, flag))
        return "imports %s and the UCRT only, DYNAMIC_BASE HIGH_ENTROPY_VA NX_COMPAT" % " + ".join(others)
    if osname == "linux":
        elf = tool("readelf", "llvm-readelf")
        dyn, hdr, seg, syms = (run(elf, *(a + [exe]))[1] for a in (["-dW"], ["-hW"], ["-lW"], ["--dyn-syms", "-W"]))
        needed = re.findall(r"\(NEEDED\).*\[(.*)\]", dyn)
        check(needed == ["libc.so.6"], "%s: NEEDED %s (allowed: libc.so.6)" % (what, needed))
        check("DYN" in hdr and "PIE" in dyn, "%s is not a PIE" % what)
        check("GNU_RELRO" in seg and "NOW" in dyn, "%s: no full RELRO" % what)
        stack = [ln for ln in seg.splitlines() if "GNU_STACK" in ln]
        check(stack and "RWE" not in stack[0], "%s: executable stack" % what)
        check(not re.search(r" (_?fork|vfork|system|popen|execv\w*|execl\w*|dlopen)(@|\s|$)", syms), "%s: fork, exec, system, popen or dlopen imported" % what)
        sockets = re.search(r" (socket|connect|bind|listen|accept|getaddrinfo|send\w*|recv\w*)(@|\s|$)", syms)
        check(net or not sockets, "%s: %s imported without network support" % (what, sockets and sockets.group(1)))
        vers = sorted({tuple(int(x) for x in v.split(".")) for v in re.findall(r"GLIBC_([0-9.]+)", syms)})
        newest = ".".join(str(x) for x in vers[-1]) if vers else "none"
        check(not vers or vers[-1] <= tuple(int(x) for x in glibc_max.split(".")), "%s needs GLIBC_%s" % (what, newest))
        return "NEEDED libc.so.6 only, PIE, full RELRO, NX stack, newest GLIBC_%s%s" % (newest, "" if net else ", no socket function")
    _, libs, _ = run("otool", "-L", exe)
    deps = [ln.strip().split()[0] for ln in libs.splitlines()[1:] if ln.strip()]
    check("/usr/lib/libSystem.B.dylib" in deps and all(x == "/usr/lib/libSystem.B.dylib" or (net and x.startswith("/System/Library/Frameworks/")) for x in deps), "%s links %s" % (what, deps))
    check(run("codesign", "--verify", exe)[0] == 0, "%s: no valid (ad-hoc) signature" % what)
    return "links %s only, signed ad hoc" % ", ".join(deps)


def audit_binaries(d, osname, cli_max, nonet_max, glibc_max):
    macho_selftest()
    check(cli_max in BUDGET.values(), "binaries: the limit %d is not one of the budgets" % cli_max)
    notes = []
    for name, limit, net in (("acuens-git", cli_max, True), ("acuens-git-nonet", nonet_max, False)):
        exe = os.path.abspath(os.path.join(d, name + (".exe" if osname == "windows" else "")))
        if not check(os.path.isfile(exe), "binaries: %s missing" % exe):
            return
        size = os.path.getsize(exe)
        check(size <= limit, "binaries: %s is %d bytes, limit %d" % (name, size, limit))
        note = program(exe, osname, glibc_max, net)
        _, out, _ = run(exe, "--version")
        check(out == "acuens-git version %s\n" % VERSION, "binaries: %s --version: %r" % (exe, out))
        rc, out, _ = run(exe, "--selftest")
        check(rc == 0 and "FAIL" not in out and len(re.findall(r"^ok   ", out, re.M)) >= 8, "binaries: %s --selftest: exit %d:\n%s" % (exe, rc, out))
        data = read(exe)
        for text in (b"git-upload-pack", b"tls13 ", b"HTTP/1.1"):
            check(net or text not in data, "binaries: %s contains %r" % (exe, text))
        check(not re.search(rb"(?i)[a-z]:[\\/]+(?:users|home)[\\/]|/(?:home|Users)/[a-z]", data), "binaries: %s contains the path of a home directory" % exe)
        notes.append("%s %d B (limit %d, %d to spare), %s" % (name, size, limit, limit - size, note))
    lib = os.path.join(d, "libacuens_git.a")
    if check(os.path.isfile(lib), "binaries: %s missing" % lib):
        n = symbols(lib, "binaries", 200)
        _, out, _ = run(tool("ar", "llvm-ar"), "t", lib)
        objs = sorted(x.strip() for x in out.splitlines() if x.strip() and not x.startswith("__.SYMDEF"))  # Darwin's table of contents
        check(objs == sorted("agit_%s.o" % x for x in UNITS), "binaries: objects %s in the library" % objs)
        notes.append("libacuens_git.a: %d objects, %d global symbols, all agit_ or ag_, no main, no state outside an agit" % (len(objs), n))
    if not FAILS:
        print("audit binaries (%s): %s; --selftest PASS" % (osname, "; ".join(notes)))


# ---------------------------------------------------------------- source

LAYOUT = ["LICENSE", "README.md", "README_CN.md", "CHANGELOG.md", "AGENTS.md", "build.sh", "deps.lock", ".gitattributes", ".gitignore", ".github/workflows/ci.yml", ".github/workflows/release.yml",
          "docs/ARCHITECTURE.md", "skills/acuens-git/SKILL.md", "include/acuens_git.h", "src/agit_internal.h", "src/agit_dep.h", "src/agit_cli.c", "test/test_git.c", "test/embed_test.c", "test/fuzz_entry.c",
          "test/cli_test.py", "test/interop_parity.py", "test/audit.py", "test/invariants.json"] + ["src/agit_%s.c" % x for x in UNITS]
ALLOWED = {
    "include/acuens_git.h": {"stddef.h", "stdint.h"},
    "src/agit_internal.h": {"acuens_git.h", "setjmp.h", "stdarg.h", "string.h"},
    "src/agit_dep.h": {"acuens_net.h", "acuens_pack.h", "stdlib.h"},
    "src/agit_http.c": {"agit_internal.h", "acuens_net.h"},
    "src/agit_os.c": {"agit_internal.h", "stdio.h", "stdlib.h", "windows.h", "winioctl.h", "dirent.h", "errno.h", "fcntl.h", "signal.h", "spawn.h", "sys/stat.h", "sys/types.h", "sys/wait.h", "termios.h", "time.h", "unistd.h"},
    "test/embed_test.c": {"acuens_git.h", "stdio.h", "stdlib.h", "string.h"},
    "test/fuzz_entry.c": {"agit_internal.h", "stdio.h", "stdlib.h"},
    "test/test_git.c": {"agit_internal.h", "stdio.h", "stdlib.h"},
}
for unit in ("hash", "odb", "pack", "tar"):
    ALLOWED["src/agit_%s.c" % unit] = {"agit_internal.h", "acuens_pack.h", "stdlib.h"}
CALLS = re.compile(r"(?<![\w.>])(?:sqrtf?|sinf?|cosf?|tanf?|expf?|exp2f?|logf?|log2f?|log10f?|powf?|floorf?|ceilf?|fabsf?|roundf?|lrintf?|fmodf?)\s*\(")
NEVER = re.compile(r"(?<![\w.>])(?:strcpy|strcat|sprintf|vsprintf|gets|alloca|strtok|tmpnam|mktemp|system|_?w?popen|fork|vfork|exec[lv]p?e?|dlopen|LoadLibrary\w*|ShellExecute\w*|WinExec|chdir|_w?chdir|SetCurrentDirectory\w*|exit|abort)\s*\(")
SYSTEM = re.compile(r"(?<![\w.>])(?:f?printf|fopen|malloc|calloc|realloc|free|time|getenv|CreateFile\w*|CreateProcess\w*|posix_spawnp?|rename|unlink|remove|socket|connect|getaddrinfo|WSAStartup)\s*\(")
# checksums, Deflate, HTTP and TLS are what the dependencies are there for (agit_hash.c: a small CRC-32 without the network)
OWN = re.compile(r"(?i)0x0*edb88320|\b65521\b|\b(?:static\b[^;{}()]*\b(?:deflate|huffman|x25519|aes_|sha256)\w*\s*\()")


def limits(root, h):
    """test/invariants.json says what the header says"""
    text = read(os.path.join(root, "test/invariants.json"))
    inv = json.loads(text.decode())
    names = dict(re.findall(r"^#define AGIT_(MAX_[A-Z_]+) (\d+)", h, re.M))
    check(inv.get("schema") == "acuens-invariants/1" and inv.get("library") == "acuens-git" and inv.get("version") == VERSION, "source: invariants.json: head")
    for k, v in names.items():
        check(inv.get(k.lower()) == int(v), "source: invariants.json: %s is %r, the header says %s" % (k.lower(), inv.get(k.lower()), v))
    check(len(names) == 13 and inv["max_untrusted_alloc_bytes"] == int(names["MAX_OBJECT_BYTES"]) + 1, "source: invariants.json: the limits %s" % sorted(names))
    for k in ("thread_safety", "allow_aliasing", "fail_closed_on_corrupt_header", "notes"):
        check(k in inv, "source: invariants.json lacks %s" % k)
    check(text.count(b"\n") <= 80, "source: invariants.json has more than 80 lines")
    return names


def documents(root, h):
    """what the documents say about commands, limits and budgets"""
    text = {f: read(os.path.join(root, f)).decode("utf-8") for f in ("README.md", "README_CN.md", "AGENTS.md", "CHANGELOG.md", "docs/ARCHITECTURE.md", "skills/acuens-git/SKILL.md", "build.sh")}
    tree = ast.parse(read(os.path.join(root, "test/cli_test.py")))
    commands = [n.value.func.value.value.split() for n in tree.body if isinstance(n, ast.Assign) and getattr(n.targets[0], "id", "") == "COMMANDS"][0]
    check(len(commands) == 29, "source: cli_test.py knows %d commands" % len(commands))
    for f in ("README.md", "README_CN.md", "skills/acuens-git/SKILL.md"):
        lacks = [c for c in commands if not re.search(r"(?<![\w-])%s(?![\w-])" % re.escape(c), text[f])]
        check(not lacks, "source: %s does not mention %s" % (f, lacks))
    for f in ("AGENTS.md", "build.sh"):
        for name, v in BUDGET.items():
            check(str(v) in text[f].replace(",", ""), "source: %s does not have the budget %d (%s)" % (f, v, name))
    check(text["AGENTS.md"].count("\n") <= 45, "source: AGENTS.md has more than 45 lines")
    check(text["skills/acuens-git/SKILL.md"].startswith("---\nname: acuens-git\ndescription: "), "source: SKILL.md: its head")
    check(re.search(r"^## v%s\b" % re.escape(VERSION), text["CHANGELOG.md"], re.M), "source: CHANGELOG.md lacks ## v%s" % VERSION)
    for f in ("README.md", "README_CN.md", "skills/acuens-git/SKILL.md", "docs/ARCHITECTURE.md"):
        check("AGIT_NO_NET" in text[f] and "GH_TOKEN" in text[f] or f == "docs/ARCHITECTURE.md", "source: %s says nothing of AGIT_NO_NET or GH_TOKEN" % f)
    for f in ("README.md", "README_CN.md", "docs/ARCHITECTURE.md"):  # links into the repository
        for to in re.findall(r"\]\((?!https?://|#)([^)#]+)", text[f]):
            check(os.path.exists(os.path.join(root, os.path.dirname(f), to)), "source: %s links to %s" % (f, to))
    functions = re.findall(r"^(?:[a-z_0-9]+ )+\*?(agit_[a-z0-9_]+)\(", h, re.M)
    embed = read(os.path.join(root, "test/embed_test.c")).decode()
    unused = [f for f in functions if f + "(" not in embed]
    check(len(functions) >= 35 and not unused, "source: embed_test.c does not call %s (of %d public functions)" % (unused, len(functions)))
    return len(functions)


def audit_source(root):
    files = tracked(root)
    for f in LAYOUT:
        if not check(os.path.isfile(os.path.join(root, f)), "source: %s missing" % f):
            return
    for f in files:
        b = read(os.path.join(root, f))
        check(b"\r" not in b, "source: %s has carriage returns" % f)
        check(b.endswith(b"\n") and not re.search(rb"[ \t]\n", b), "source: %s has spaces at the end of a line, or no line end at its end" % f)
        if re.search(r"\.(c|h|py|sh|json|lock|yml)$", f):
            check(all(c < 128 for c in b), "source: %s has non-ASCII bytes" % f)
        else:
            b.decode("utf-8")
    for f in [x for x in files if x.endswith((".c", ".h"))]:
        text = read(os.path.join(root, f)).decode("utf-8")
        code = code_only(text)
        inc = re.findall(r"^\s*#\s*include\s*[<\"]([^>\"]+)[>\"]", text, re.M)
        other = [i for i in inc if i not in ALLOWED.get(f, {"agit_internal.h", "stdlib.h"})]
        check(not other, "source: %s includes %s" % (f, other))
        check(not CALLS.search(code), "source: %s uses libm" % f)
        check("_GNU_SOURCE" not in code and "__int128" not in code and "__attribute__((constructor" not in code, "source: %s defines _GNU_SOURCE, or uses __int128 or a constructor" % f)
        if f.startswith("src/"):
            bad = NEVER.search(code if f != "src/agit_os.c" else re.sub(r'LoadLibraryExW\([^,()]*, 0, LOAD_LIBRARY_SEARCH_SYSTEM32\)', "0", code))
            check(not bad, "source: %s calls %s" % (f, bad and bad.group(0)))
            check(f == "src/agit_hash.c" or not OWN.search(code), "source: %s does what a dependency is there for" % f)
            bad = SYSTEM.search(code)
            check(f in ("src/agit_os.c", "src/agit_dep.h") or not bad or (f == "src/agit_cli.c" and bad.group(0) in ("calloc(", "malloc(")), "source: %s calls the system directly: %s (only agit_os.c may)" % (f, bad and bad.group(0)))
    h = read(os.path.join(root, "include/acuens_git.h")).decode()
    check('#define AGIT_VERSION "%s"' % VERSION in h and '#define AGIT_SCHEMA "acuens-git/1"' in h and 'extern "C"' in h, "source: version, schema, extern C")
    names, functions = limits(root, h), documents(root, h)
    sh = read(os.path.join(root, "build.sh")).decode()
    for pat, what in ((r"declare -A", "associative arrays"), (r"\$\{\w+,,\}|\$\{\w+\^\^\}", "case conversion"), (r"\bmapfile\b|\breadarray\b", "mapfile"), (r"\|&|&>>", "|& or &>>"), (r"(?<![\w-])-lm\b", "-lm"),
                      (r"/home/|(?<![A-Za-z])[A-Za-z]:[\\/]", "a machine path"), (r"\bcoproc\b", "coproc")):
        check(not re.search(pat, sh), "source: build.sh uses %s (Bash 3.2 / hygiene)" % what)
    check(sh.startswith("#!/usr/bin/env bash") and "set -euo pipefail" in sh, "source: build.sh header")
    check("-std=c99 -O2 -Wall -Wextra -Wpedantic" in sh and "-Werror" in sh and "-ffp-contract=off" in sh and "-march=native" not in sh, "source: build.sh warning flags")
    check("-fsanitize-trap" in sh and "-fsanitize=address,undefined" in sh and "detect_leaks=1:abort_on_error=1" in sh and "aarch64-w64-mingw32" in sh, "source: build.sh sanitizers and ARM64")
    for name, v in BUDGET.items():
        check(re.search(r"^%s=%d$" % (name, v), sh, re.M), "source: build.sh: %s is not %d" % (name, v))
    check(re.search(r"^LIB_SRC=\(([^)]*)\)", sh, re.M).group(1).split() == ["src/agit_%s.c" % x for x in UNITS], "source: build.sh: LIB_SRC")
    check(not os.path.exists(os.path.join(root, "third_party")), "source: third_party/ exists")
    rc, out, _ = run("git", "-C", root, "ls-files", "-s", "--", "build.sh", "*.py")
    for line in out.splitlines() if rc == 0 else []:
        mode, path = line.split()[0], line.split("\t", 1)[1]
        check(mode == "100755" or read(os.path.join(root, path))[:2] != b"#!", "source: %s starts with #! but is mode %s in git (git update-index --chmod=+x)" % (path, mode))
    if not FAILS:
        print("audit source: %d files; the public header needs stddef.h and stdint.h only; files, programs and memory through agit_os.c alone, HTTP through agit_http.c and acuens/net alone; no libm, "
              "system(), fork, exit() or third-party code; %d limits as in invariants.json, all %d public functions used by embed_test.c, budgets in build.sh and AGENTS.md, every command in the documents; LF, scripts executable" % (len(files), len(names), functions))


# ---------------------------------------------------------------- deps.lock

DEPS = {
    "pack": {"version": "1.0.0", "commit": "286da3530c886a8f06838ea5dcfea63d289cc6a0",
             "tarball_sha256": "f3772c4f066b89d1e1ef0f9e6a3ffbd2dbce04d54d67ea3573d857bdbedab6e7"},
    "tls": {"version": "1.0.0", "commit": "4703543c60e9045826b4ae5fce5a4a6f2448952c",
            "tarball_sha256": "b91c75587d39bf8906a73fc1c637522b3c346f37b605447c00f094498ad5c073"},
    "net": {"version": "1.0.0", "commit": "6df2c134f443291b0321beafab18f96009b432e2",
            "tarball_sha256": "e00170bf045d9b86302a08002ec494079d0d21c671daf1ce68f15acc4a186803"},
}


def audit_deps(root):
    deps, name, notes = {}, None, []
    for line in read(os.path.join(root, "deps.lock")).decode().splitlines():
        parts = line.split()
        if not parts or line.startswith("#"):
            continue
        if parts[0] == "dep":
            name = parts[1]
            check(name not in deps, "deps: %s twice" % name)
            deps[name] = {"file": {}}
        elif parts[0] == "file":
            if check(len(parts) == 3 and re.match(r"^[0-9a-f]{64}$", parts[1]) and parts[2] not in deps[name]["file"], "deps: a bad line: %s" % line):
                deps[name]["file"][parts[2]] = parts[1]
        else:
            check(len(parts) == 2 and parts[0] not in deps[name], "deps: a bad line: %s" % line)
            deps[name][parts[0]] = parts[1]
    check(sorted(deps) == sorted(DEPS), "deps: %s" % sorted(deps))
    for name, want in DEPS.items():
        d = deps.get(name, {"file": {}})
        tag = "v" + want["version"]
        want = dict(want, repo="acuens/" + name, tag=tag, url="https://github.com/acuens/%s/releases/download/%s/acuens-%s-%s-source.tar.gz" % (name, tag, name, tag))
        for k, v in want.items():
            check(d.get(k) == v, "deps: %s: %s is %r, want %r" % (name, k, d.get(k), v))
        cache, same = os.path.join(root, "build", "_deps", "acuens-%s-%s" % (name, tag)), 0
        if os.path.isdir(cache):
            for f, sha in d["file"].items():
                p = os.path.join(cache, f)
                same += check(os.path.isfile(p) and hashlib.sha256(read(p)).hexdigest() == sha, "deps: %s in the cache of %s is not what deps.lock says" % (f, name))
        notes.append("acuens/%s %s (commit %s, tarball %s, %d files%s)" % (name, tag, want["commit"][:12], want["tarball_sha256"][:12], len(d["file"]), ", the cache matches" if same and same == len(d["file"]) else ", no cache"))
    if not FAILS:
        print("audit deps: deps.lock pins %s" % "; ".join(notes))


# ---------------------------------------------------------------- workflows

PINS = {"actions/checkout": "3d3c42e5aac5ba805825da76410c181273ba90b1", "actions/upload-artifact": "cf430e030ddbb5b0abf93d22962f4752f3646cd9",
        "actions/download-artifact": "9000827ccba6bdab643e8b6fd33ac0654aef8333", "actions/attest-build-provenance": "4d101475d8b20a2381f78447822ac1eab6504dd8"}


def yaml_lines(text, name):
    block = None
    for i, line in enumerate(text.split("\n"), 1):
        check("\t" not in line, "workflows: %s:%d has a tab" % (name, i))
        s, ind = line.strip(), len(line) - len(line.lstrip(" "))
        if block is not None:
            if not s or ind > block:
                continue
            block = None
        if not s or s.startswith("#"):
            continue
        check(ind % 2 == 0, "workflows: %s:%d odd indentation" % (name, i))
        m = re.match(r"^(?:- )?([A-Za-z0-9_.-]+|'[^']*'|\"[^\"]*\"):(?:\s+(.*))?$", s)
        if m and m.group(2):
            v = re.sub(r"\s+#.*$", "", m.group(2))
            if v in ("|", ">", "|-", ">-"):
                block = ind
            else:
                check(v[0] in "'\"[{" or re.match(r"^\$\{\{.*\}\}$", v) or ": " not in v, "workflows: %s:%d an unquoted value with ': '" % (name, i))


def audit_workflows(d):
    ci, rel = read(os.path.join(d, "ci.yml")).decode(), read(os.path.join(d, "release.yml")).decode()
    for name, t in (("ci.yml", ci), ("release.yml", rel)):
        yaml_lines(t, name)
        check(re.search(r"^on:\n  workflow_dispatch:", t, re.M) and not re.search(r"^\s+(push|pull_request|schedule):", t, re.M), "workflows: %s must start by hand only" % name)
        for use in re.findall(r"uses: (\S+)", t):
            act, _, ref = use.partition("@")
            check(act in PINS and ref == PINS[act], "workflows: %s uses %s, not pinned to the agreed commit" % (name, use))
        check("ubuntu-24.04" in t and "windows-latest" in t and "macos-" in t, "workflows: %s: its runners" % name)
        check(re.search(r"\n      macos:\n        description: .*\n        type: boolean\n        default: false\n", t) and "if: ${{ inputs.macos }}" in t and "continue-on-error: true" in t,
              "workflows: %s: macOS only when asked for, and it blocks nothing" % name)
        check("retention-days: 1" in t and "persist-credentials: false" in t, "workflows: %s artifact retention / credentials" % name)
        check(not re.search(r"(?i)pwsh|power" + r"shell|\.ps1\b|shell: cmd", t), "workflows: %s uses another shell than bash" % name)
        check(re.search(r"^defaults:\n  run:\n    shell: bash$", t, re.M) or len(re.findall(r"^\s+(?:- )?run:", t, re.M)) == len(re.findall(r"^\s+shell: bash$", t, re.M)), "workflows: %s has a step without shell: bash" % name)
        check(re.search(r"^permissions:(?: \{\}|\n  contents: read)$", t, re.M), "workflows: %s must start with read-only permissions or none" % name)
        check("./build.sh deps" in t, "workflows: %s does not resolve deps.lock first" % name)
    check("gcc-14" in ci and "clang" in ci and "AUDIT_IDENTITY" in ci and "continue-on-error: true" in ci, "workflows: ci.yml: gcc-14, clang, a macOS job that does not block")
    guard = "if: ${{ !inputs.dry_run && !github.event.repository.private }}"
    check(re.search(re.escape(guard) + r"\n\s+uses: actions/attest-build-provenance@", rel), "workflows: the attestation step lacks its guard: " + guard)
    for needle in ("### Highlights", "**Full Changelog**", "SHA256SUMS.txt", "acuens-release.json", "attest-build-provenance", "dry_run", "AGIT_VERSION", "git archive", "gh release create"):
        check(needle in rel, "workflows: release.yml lacks %r" % needle)
    if not FAILS:
        print("audit workflows: ci.yml and release.yml start by hand only, actions pinned to the agreed commits, every step in bash, read-only by default, artifacts kept 1 day; SHA256SUMS.txt, acuens-release.json, attestation for public repositories")


# ---------------------------------------------------------------- privacy

PRIV = [("a Windows user directory", re.compile(rb"(?i)\b[a-z]:[/\\]+(?:users|home)[/\\]+[a-z0-9._-]+")),
        ("an MSYS drive path to a user directory", re.compile(rb"(?i)/[a-z]/(?:users|home)/[a-z0-9._-]+")),
        ("a Unix home directory", re.compile(rb"/(?:home|Users)/[a-z][a-z0-9._-]+/")),
        ("a GitHub token", re.compile(rb"github_pat_[A-Za-z0-9_]{20,}|\bgh[pousr]_[A-Za-z0-9]{30,}")),
        ("a private key", re.compile(rb"-----BEGIN [A-Z ]*PRIV" + rb"ATE KEY-----")),
        ("an API key", re.compile(rb"\bsk-[A-Za-z0-9]{32,}|\bAKIA[0-9A-Z]{16}\b"))]
EMAIL = re.compile(rb"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}")
EMAIL_OK = re.compile(rb"^(?:[0-9]+\+[a-z0-9-]+@users\.noreply\.github\.com|noreply@github\.com|[a-z.-]+@example\.com)$")  # example.com is nobody's (RFC 2606)
IDENTITY = "Acuens <367625276+acuens@users.noreply.github.com>"
OFFICIAL = re.compile(r"^https://github\.com/acuens/git(?:\.git)?/?$")
CLEAN_URL = re.compile(r"^(https://|ssh://git@|git@)[A-Za-z0-9.-]+(?::[0-9]+)?[:/][A-Za-z0-9._~/-]*$")


def leaks(data):
    out = [what for what, rx in PRIV if rx.search(data)]
    return out + ["an e-mail address" for m in EMAIL.finditer(data) if not EMAIL_OK.match(m.group(0))]


def remote_problem(url, any_author):
    """None for a remote that may stay, else what is wrong with it"""
    if OFFICIAL.match(url):
        return None
    if not any_author:
        return "only https://github.com/acuens/git before the first push (AUDIT_IDENTITY=0 for other clones)"
    m = CLEAN_URL.match(url)
    if not m:
        return "not a plain https:// or git@ URL (credentials, a query, a local path?)"
    found = leaks(url[len(m.group(1)):].encode("utf-8"))
    return found[0] if found else None


def audit_privacy(root, any_author):
    token, at, gh = "ghp_" + "Z" * 36, "@", "github.com/acuens/git"  # does remote_problem() see what it should
    for url, any_, want in (("https://%s.git" % gh, False, True), ("https://" + gh, True, True), ("https://github.com/someone/fork.git", True, True), ("git" + at + "github.com:acuens/git.git", True, True), ("https://github.com/someone/fork.git", False, False),
                            ("https://x-access-token:" + token + at + gh, True, False), ("https://" + token + at + gh, True, False), ("https://user:secret" + at + gh, True, False), ("https://%s.git?access_token=%s" % (gh, token), True, False),
                            ("C:/Us" + "ers/someone/git", True, False), ("/ho" + "me/someone/git.git", True, False), ("file:///srv/git/x.git", True, False), ("../git", True, False)):
        check((remote_problem(url, any_) is None) == want, "privacy self-test: a remote is judged wrongly")
    count, files, remotes = 0, tracked(root), []
    for f in files:
        for what in leaks(read(os.path.join(root, f))):
            check(False, "privacy: %s in %s" % (what, f))
    if tool("git") and run("git", "-C", root, "rev-parse", "--git-dir")[0] == 0:
        p = subprocess.run(["git", "-C", root, "cat-file", "--batch-all-objects", "--batch", "--buffer"], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        at_ = 0
        while at_ < len(p.stdout):
            end = p.stdout.index(b"\n", at_)
            sha, kind, size = p.stdout[at_:end].split()
            body, at_, count = p.stdout[end + 1:end + 1 + int(size)], end + int(size) + 2, count + 1
            for what in leaks(body) if kind != b"tree" else []:
                check(False, "privacy: %s in the %s %s" % (what, kind.decode(), sha.decode()))
        _, who, _ = run("git", "-C", root, "log", "--all", "--format=%an <%ae>%n%cn <%ce>")
        for w in set() if any_author else set(who.split("\n")) - {""}:
            check(w == IDENTITY, "privacy: a commit by somebody else than %s" % IDENTITY)
        _, rem, _ = run("git", "-C", root, "remote", "-v")
        for name, url in sorted({tuple(ln.split()[:2]) for ln in rem.splitlines() if len(ln.split()) >= 2}):
            why = remote_problem(url, any_author)
            remotes.append(name)
            check(why is None, "privacy: remote %s: %s" % (name, why))  # the URL itself is never printed
    if not FAILS:
        print("audit privacy: %d files and %d git objects without personal paths, tokens, keys, or e-mail addresses other than GitHub noreply and example.com; %s; remotes: %s" % (
            len(files), count, "any author accepted" if any_author else "every commit by " + IDENTITY, ", ".join(remotes) or "none"))


def main(a):
    if not a:
        print(__doc__)
        return 2
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="backslashreplace")

    def value(name, default=None):
        return a[a.index(name) + 1] if name in a else default
    if "--binaries" in a:
        audit_binaries(value("--binaries"), value("--os"), int(value("--cli-max")), int(value("--nonet-max")), value("--glibc-max", "2.34"))
    if "--source" in a:
        audit_source(value("--source"))
    if "--deps" in a:
        audit_deps(value("--deps"))
    if "--workflows" in a:
        audit_workflows(value("--workflows"))
    if "--privacy" in a:
        audit_privacy(value("--privacy"), "--any-author" in a)
    if FAILS:
        print("audit: %d of the gates FAILED" % len(FAILS))
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
