#!/usr/bin/env bash
# Builds, tests and audits acuens/git. Linux, macOS, Windows (MSYS2 or Git Bash with MinGW-w64).
# Runs under Bash 3.2 (macOS /bin/bash) to 5.x.
#
#   ./build.sh                  deps, build, test, audit
#   ./build.sh deps             acuens/pack, acuens/tls and acuens/net into build/_deps/acuens-NAME-vVERSION/, every file
#                               checked against deps.lock: from ACUENS_NAME_DIR, ../acuens-NAME, ../extra/NAME, the
#                               checked cache, else the locked release URL
#   ./build.sh update-deps NAME TAG  lock a published release of one of them (its tarball and acuens-release.json)
#   ./build.sh build            build/acuens-git (the CLI, one stripped file), build/acuens-git-nonet (the same with
#                               -DAGIT_NO_NET: no HTTP, only acuens/pack), build/libacuens_git.a (agit_*.o only) and, from
#                               their checked sources, libacuens_pack.a, libacuens_tls.a, libacuens_net.a
#   ./build.sh test [PART]      PART: unit      test_git (objects, packs, index, refs, hostile data, every allocation and
#                                               every write failing), embed_test (the public header and the archives alone),
#                                               the program without the network
#                                     sanitize  test_git under Clang's trapping UBSan; on Linux under ASan + UBSan + LSan,
#                                               and such a program through test/cli_test.py and parts of the parity test
#                                     cli       --selftest and test/cli_test.py (the CLI contract, the JSON of every command,
#                                               GCC against Clang output where both exist)
#                                     interop   test/interop_parity.py (against the git on PATH, both ways, HTTP too)
#                                     all (default): these four, side by side
#   ./build.sh fuzz DRIVER.c [SECONDS] [OPTION ...]  test/fuzz_entry.c under Clang's ASan + UBSan with edge coverage, driven
#                               by DRIVER.c (its main calls ac_fuzz_target). Default: 60 seconds
#   ./build.sh audit [PART]     hard gates; PART: binaries, source, workflows, privacy, deps, arm64 or all (default)
#
# Environment (all optional):
#   ACUENS_PACK_DIR, ACUENS_TLS_DIR, ACUENS_NET_DIR  checkouts or unpacked releases (offline); must match deps.lock
#   CC          C compiler. Default: cc (gcc on Windows)
#   AR          archiver. Default: ar (llvm-ar where there is no ar)
#   PYTHON      Python 3.8+. Default: .venv's python, then python3, then python
#   CURL        the curl for deps. Default: curl on PATH
#   JOBS        compilers at once. Default: half the processors, 2 to 8
#   SANITIZE=0  skip the sanitizer builds
#   GIT         the git of the parity test. Default: git on PATH
#   AUDIT_IDENTITY=0  audit privacy without checking commit authors
set -euo pipefail
cd "$(dirname "$0")"

# the CLI's size in bytes, at most: Windows GCC / Clang, Linux GCC / Clang, macOS; without the network
MAX_WIN_GCC=460000
MAX_WIN_CLANG=485000
MAX_LINUX_GCC=450000
MAX_LINUX_CLANG=470000
MAX_MACOS=490000
MAX_NONET_LINUX_GCC=240000
MAX_NONET=270000
MACOS_MIN=12.0
GLIBC_MAX=2.34
DEPS="pack tls net"
SAN=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all)
TRAP=(-O1 -g -fsanitize=undefined -fsanitize-trap=all)
LIB_SRC=(src/agit_util.c src/agit_hash.c src/agit_os.c src/agit_obj.c src/agit_odb.c src/agit_pack.c src/agit_ref.c src/agit_rev.c
    src/agit_cfg.c src/agit_ignore.c src/agit_index.c src/agit_work.c src/agit_diff.c src/agit_pkt.c src/agit_http.c src/agit_sync.c
    src/agit_repo.c src/agit_tree.c src/agit_log.c src/agit_tar.c src/agit_gc.c src/agit_cmd.c src/agit_self.c)

die() { echo "build.sh: $*" >&2; exit 1; }

case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*) OS=windows EXE=.exe ;;
    Darwin) OS=macos EXE='' ;;
    Linux) OS=linux EXE='' ;;
    *) die "unsupported system $(uname -s)" ;;
esac
CLI=build/acuens-git$EXE
NONET=build/acuens-git-nonet$EXE
LIB=build/libacuens_git.a

if [ -z "${JOBS:-}" ]; then
    JOBS=$(($(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4) / 2))
    if [ "$JOBS" -lt 2 ]; then JOBS=2; elif [ "$JOBS" -gt 8 ]; then JOBS=8; fi
fi

find_python() {
    local c
    for c in "${PYTHON:-}" .venv/bin/python .venv/Scripts/python.exe python3 python; do
        [ -n "$c" ] || continue
        # a python on PATH can be a stub that does not start: run it
        if command -v "$c" >/dev/null 2>&1 && "$c" -c 'import binascii, ssl, sys; sys.exit(sys.version_info < (3, 8))' >/dev/null 2>&1; then
            echo "$c"
            return 0
        fi
    done
    return 1
}

find_git() { # GIT may be somebody's folder instead of a program
    local c
    for c in "${GIT:-git}" git; do
        if [ ! -d "$c" ] && command -v "$c" >/dev/null 2>&1; then
            echo "$c"
            return 0
        fi
    done
    return 1
}

compiler() {
    local cc=${CC:-cc}
    if [ "$OS" = windows ]; then
        cc=${CC:-gcc}
        "$cc" -dumpmachine 2>/dev/null | grep -Eq 'mingw|windows-gnu' ||
            die "on Windows, CC must be a MinGW-w64 gcc or clang (got $("$cc" -dumpmachine 2>&1))"
    fi
    echo "$cc"
}

# a compiler for this machine's programs, as compiler() requires of CC: on Windows a MinGW-w64
# target, never the MSVC-target clang.exe a hosted runner may have on PATH (other headers and CRT)
is_host_cc() {
    command -v "$1" >/dev/null 2>&1 || return 1
    [ "$OS" != windows ] || "$1" -dumpmachine 2>/dev/null | grep -Eq 'mingw|windows-gnu'
}

is_clang() {
    local defs
    # read whole before matching: no `| grep -q` under pipefail
    defs=$("$1" -dM -E -x c - </dev/null 2>/dev/null || true)
    case $defs in *__clang__*) return 0 ;; *) return 1 ;; esac
}

# ------------------------------------------------------------------ deps.lock

# the lines of deps.lock between "dep NAME" and the next "dep"
lock_part() { sed -n "/^dep $1\$/,/^dep /p" deps.lock | grep -v '^dep '; }
lock_get() { lock_part "$1" | sed -n "s/^$2 //p"; }
lock_files() { lock_part "$1" | sed -n 's/^file [0-9a-f]\{64\} //p'; }
dep_dir() { echo "build/_deps/acuens-$1-v$(lock_get "$1" version)"; }

sha256() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$@"; else shasum -a 256 "$@"; fi; }
sha256_of() { sha256 "$1" | cut -d' ' -f1 | tr -d '\\*'; }

# every file deps.lock lists for NAME is in DIR with its SHA-256; the differences on stderr
verify_tree() {
    local name=$1 dir=$2 list
    [ -d "$dir" ] || { echo "deps: no $dir" >&2; return 1; }
    mkdir -p build/_deps
    list=$PWD/build/_deps/$name.sha256
    lock_part "$name" | sed -n 's/^file \([0-9a-f]\{64\}\) /\1  /p' >"$list.$$"
    [ -s "$list.$$" ] || { rm -f "$list.$$"; echo "deps: deps.lock lists no file of $name" >&2; return 1; }
    if (cd "$dir" && sha256 -c "$list.$$") >"$list.$$.log" 2>&1; then
        rm -f "$list.$$" "$list.$$.log"
        return 0
    fi
    grep -v ': OK$' "$list.$$.log" >&2 || true
    rm -f "$list.$$" "$list.$$.log"
    return 1
}

copy_tree() {
    local name=$1 from=$2 to path
    to=$(dep_dir "$name")
    rm -rf "$to"
    for path in $(lock_files "$name"); do
        mkdir -p "$to/$(dirname "$path")"
        cp "$from/$path" "$to/$path"
    done
}

download() { # url file
    local curl=${CURL:-curl}
    command -v "$curl" >/dev/null 2>&1 || die "deps: no curl to fetch $1 (set ACUENS_PACK_DIR, ACUENS_TLS_DIR, ACUENS_NET_DIR to local checkouts)"
    "$curl" --proto '=https' -fsSL --retry 3 --limit-rate 2M -o "$2" "$1"
}

dep() {
    local name=$1 var given ver to d url want got tmp
    ver=$(lock_get "$name" version)
    [ -n "$ver" ] && [ "$(lock_get "$name" repo)" = "acuens/$name" ] || die "deps.lock: no version of acuens/$name"
    var=$(echo "acuens_${name}_dir" | tr '[:lower:]' '[:upper:]')
    given=${!var:-}
    to=$(dep_dir "$name")
    mkdir -p build/_deps # the redirection below comes before verify_tree makes it
    for d in ${given:+"$given"} "../acuens-$name" "../extra/$name"; do
        [ -d "$d/src" ] || continue
        if ! verify_tree "$name" "$d" 2>build/_deps/differs; then
            [ "$d" != "$given" ] || { cat build/_deps/differs >&2; die "deps: $var is not acuens/$name $ver as deps.lock pins it"; }
            continue # a checkout of another version
        fi
        # what is in the cache and right stays: another build may be reading it
        verify_tree "$name" "$to" 2>/dev/null || copy_tree "$name" "$d"
        verify_tree "$name" "$to" || die "deps: the copy in $to does not verify"
        echo "deps: acuens/$name $ver from $([ "$d" = "$given" ] && echo "$var" || echo "$d"), $(lock_files "$name" | wc -l | tr -d ' ') files verified against deps.lock"
        return 0
    done
    if verify_tree "$name" "$to" 2>/dev/null; then
        echo "deps: acuens/$name $ver from the cache $to, verified against deps.lock"
        return 0
    fi
    url=$(lock_get "$name" url)
    want=$(lock_get "$name" tarball_sha256)
    [ "${#want}" = 64 ] || die "deps: deps.lock has no tarball_sha256 of acuens/$name yet: ./build.sh update-deps $name v$ver once that release is published, or set $var to a local checkout"
    tmp=build/_deps/fetch-$name
    rm -rf "$tmp"
    mkdir -p "$tmp"
    download "$url" "$tmp/src.tar.gz" || die "deps: cannot fetch $url (set $var to a local checkout)"
    got=$(sha256_of "$tmp/src.tar.gz")
    [ "$got" = "$want" ] || die "deps: the tarball of acuens/$name has SHA-256 $got, deps.lock says $want"
    tar -xzf "$tmp/src.tar.gz" -C "$tmp"
    verify_tree "$name" "$tmp/acuens-$name-v$ver" || die "deps: the tarball's files do not match deps.lock"
    copy_tree "$name" "$tmp/acuens-$name-v$ver"
    rm -rf "$tmp"
    verify_tree "$name" "$to" || die "deps: the copy in $to does not verify"
    echo "deps: acuens/$name $ver fetched from $url (tarball SHA-256 checked), verified against deps.lock"
}

deps() {
    local name
    mkdir -p build/_deps
    for name in $DEPS; do dep "$name"; done
}
need_deps() {
    local name
    for name in $DEPS; do verify_tree "$name" "$(dep_dir "$name")" >/dev/null 2>&1 || dep "$name"; done
}

update_deps() {
    local name=${1:-} tag=${2:-} py base tmp sha commit path
    case " $DEPS " in *" ${name:-?} "*) ;; *) die "update-deps: NAME is one of $DEPS" ;; esac
    [[ $tag =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "update-deps: give a tag, vMAJOR.MINOR.PATCH"
    py=$(find_python) || die "update-deps: needs Python 3.8+"
    base="https://github.com/acuens/$name/releases/download/$tag"
    tmp=build/_deps/update
    rm -rf "$tmp"
    mkdir -p "$tmp"
    download "$base/acuens-$name-$tag-source.tar.gz" "$tmp/src.tar.gz" || die "update-deps: cannot fetch the $tag tarball"
    download "$base/acuens-release.json" "$tmp/release.json" || die "update-deps: cannot fetch acuens-release.json of $tag"
    sha=$(sha256_of "$tmp/src.tar.gz")
    commit=$("$py" -I -c 'import json,sys; m=json.load(open(sys.argv[1])); a=[x for x in m["artifacts"] if x["kind"]=="source"]
assert m["tag"]==sys.argv[2] and a and a[0]["sha256"]==sys.argv[3], "the release does not list this tarball"
print(m["commit"])' "$tmp/release.json" "$tag" "$sha") || die "update-deps: acuens-release.json does not vouch for the tarball"
    tar -xzf "$tmp/src.tar.gz" -C "$tmp"
    if [ "$tag" = "$(lock_get "$name" tag)" ]; then # the same version: its files are locked already and may not change
        verify_tree "$name" "$tmp/acuens-$name-$tag" || die "update-deps: the published $tag is not the one deps.lock pins"
    fi
    {
        sed "/^dep $name\$/,\$d" deps.lock
        echo "dep $name"
        echo "repo acuens/$name"
        echo "version ${tag#v}"
        echo "tag $tag"
        echo "commit $commit"
        echo "url $base/acuens-$name-$tag-source.tar.gz"
        echo "tarball_sha256 $sha"
        for path in $(lock_files "$name"); do
            [ -f "$tmp/acuens-$name-$tag/$path" ] || die "update-deps: $tag has no $path"
            echo "file $(sha256_of "$tmp/acuens-$name-$tag/$path") $path"
        done
        sed -n "/^dep $name\$/,\$p" deps.lock | sed 1d | sed -n '/^dep /,$p' | sed '1s/^/\n/'
    } >"$tmp/deps.lock"
    cat "$tmp/deps.lock" >deps.lock
    rm -rf "$tmp"
    echo "update-deps: deps.lock now pins acuens/$name $tag ($commit); run ./build.sh deps"
}

# ------------------------------------------------------------------ flags

set_flags() {
    local name src
    PACK=$(dep_dir pack) TLS=$(dep_dir tls) NET=$(dep_dir net)
    WARN=(-std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -ffp-contract=off -Iinclude -Isrc "-I$PACK/include" "-I$TLS/include" "-I$NET/include")
    DEP_SRC=()
    for name in $DEPS; do
        for src in $(lock_files "$name" | grep '^src/.*\.c$'); do DEP_SRC+=("$(dep_dir "$name")/$src"); done
    done
}

# what a dependency's source is compiled with: a header in front that ties its loose ends
dep_flags() {
    case $1 in
        */apk_hash.c) echo "-DAGIT_DEP_PACK -DAGIT_DEP_SMALL -include src/agit_dep.h -I$PACK/src" ;;
        "$PACK"/*) echo "-DAGIT_DEP_PACK -include src/agit_dep.h -I$PACK/src" ;;
        "$TLS"/*) echo "-DAGIT_DEP_TLS -include src/agit_dep.h -I$TLS/src" ;;
        *) echo "-DAGIT_DEP_NET -include src/agit_dep.h -I$NET/src" ;;
    esac
}

# code generation for size. Each of these was measured on this code: what moves values out of loops, copies tails or
# inlines makes it larger. Speed is made by the algorithms
CALLED_ONCE=inline-threshold=-13500 # LLVM: what is called in one place only goes there when it is small, nothing else does
size_flags() {
    if is_clang "$1"; then
        echo -Oz -fno-jump-tables -mllvm -$CALLED_ONCE -Wno-unused-command-line-argument -fno-vectorize -fno-slp-vectorize
    else
        echo -Oz -fno-jump-tables -fno-caller-saves -fno-tree-dominator-opts -fno-tree-loop-im -fno-optimize-sibling-calls \
            -fno-move-loop-invariants -fno-shrink-wrap -fno-gcse -fno-tree-tail-merge -fno-ipa-modref -fno-tree-forwprop \
            -fno-tree-scev-cprop -fno-tree-loop-optimize -fno-ssa-phiopt
    fi
}
# the same for LLVM's back end, which runs in the linker
llvm_flags() {
    local f
    for f in enable-machine-outliner=always disable-machine-licm disable-lsr enable-gvn-memdep=false tail-merge-size=1 \
        enable-pre=false two-entry-phi-node-folding-threshold=2 disable-block-placement split-spill-mode=size \
        disable-machine-cse enable-merge-functions addr-sink-using-gep=false greedy-reverse-local-assignment \
        outliner-benefit-threshold=2 $CALLED_ONCE; do
        printf ' -Wl,-mllvm,-%s' "$f"
    done
}

# objects of the library and the tests: position-independent and hardened where it matters
target_flags() {
    case $OS in
        # No _GNU_SOURCE anywhere: glibc 2.38+ would redirect symbols past GLIBC_2.34. -U first:
        # some distributions' gcc already define _FORTIFY_SOURCE=3.
        linux) echo -fPIE -fstack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 ;;
        macos) echo "-mmacosx-version-min=$MACOS_MIN" -fstack-protector ;;
        # No -fstack-protector on Windows: MinGW's libssp imports ADVAPI32.
        windows) ;;
    esac
}

# compiling the program: link-time optimization, no unwind tables (C without exceptions; longjmp is used without them)
cli_flags() {
    echo -flto -fno-asynchronous-unwind-tables -fno-unwind-tables
    if [ "$OS" != macos ] && ! is_clang "$1"; then echo -flto-partition=one; fi
    if [ "$OS" = linux ]; then echo -fno-plt; fi # everything is bound at the start anyway (-z now)
}

# linking anything: on Windows the static runtime pieces and the UTF-16 command line
base_link() {
    case $OS in
        linux) echo -pie ;;
        macos) ;;
        windows) echo "-static -Wl,--stack,4194304" ;;
    esac
}
# sockets and the certificates that Windows trusts; the program without the network needs neither
sys_libs() { if [ "$OS" = windows ] && [ "${1:-}" != nonet ]; then echo -lws2_32 -lcrypt32; fi; }

# CC FLAGS MORE...: the flags, and as many of the others as this linker takes. Linkers differ; the audit has the size gate
fitting() {
    local cc=$1 out=$2 flag probe=build/link_probe$$
    shift 2
    mkdir -p build
    echo 'int main(void) { return 0; }' >"$probe.c"
    # shellcheck disable=SC2046,SC2086
    if "$cc" $(target_flags) -flto $out "$@" -o "$probe$EXE" "$probe.c" >/dev/null 2>&1; then
        out="$out $*"
    else
        for flag in "$@"; do
            # shellcheck disable=SC2046,SC2086
            if "$cc" $(target_flags) -flto $out "$flag" -o "$probe$EXE" "$probe.c" >/dev/null 2>&1; then out="$out $flag"; fi
        done
    fi
    rm -f "$probe$EXE" "$probe.c"
    echo "$out"
}

# linking the program: KERNEL32, WS2_32, CRYPT32 and the UCRT only on Windows; PIE, RELRO, BIND_NOW and no
# executable stack on Linux
cli_link() {
    local cc=$1 out
    case $OS in
        linux)
            out="$(base_link) -s -Wl,--gc-sections -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack -Wl,-z,noseparate-code -Wl,--hash-style=gnu -Wl,--build-id=none"
            # shellcheck disable=SC2046
            if is_clang "$cc"; then fitting "$cc" "$out -fuse-ld=lld" $(llvm_flags); else echo "$out"; fi ;;
        # it maps a program in pages of 16 KiB, so a segment with a few bytes too many costs a whole one: the constants go
        # where there is room, into the segment that is read-only once the program has started
        # shellcheck disable=SC2046
        macos) fitting "$cc" -Wl,-dead_strip -Wl,-fixup_chains -Wl,-rename_section,__TEXT,__const,__DATA_CONST,__const $(llvm_flags) -Wl,-mllvm,-homogeneous-prolog-epilog ;;
        windows)
            out="$(base_link) -s -Wl,--gc-sections -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va"
            # a section takes 512 bytes at least: the three small read-only ones go where the constants are
            # shellcheck disable=SC2046
            if is_clang "$cc"; then fitting "$cc" "$out -fuse-ld=lld" $(llvm_flags) -Wl,-Xlink=-merge:.{pdata,tls,eh_frame}=.rdata; else echo "$out"; fi ;;
    esac
}

cli_max() {
    case $OS in
        windows) if is_clang "$1"; then echo $MAX_WIN_CLANG; else echo $MAX_WIN_GCC; fi ;;
        linux) if is_clang "$1"; then echo $MAX_LINUX_CLANG; else echo $MAX_LINUX_GCC; fi ;;
        macos) echo $MAX_MACOS ;;
    esac
}
nonet_max() { if [ "$OS" = linux ] && ! is_clang "$1"; then echo $MAX_NONET_LINUX_GCC; else echo $MAX_NONET; fi; }

archiver() {
    local ar=${AR:-ar}
    command -v "$ar" >/dev/null 2>&1 || ar=llvm-ar
    command -v "$ar" >/dev/null 2>&1 || die "no archiver (set AR)"
    echo "$ar"
}

# ------------------------------------------------------------------ build

# compiler dir flags... -- sources...: an object each into dir, JOBS at a time
objects() {
    local cc=$1 dir=$2 flags=() src k i pids="" pid bad=0
    shift 2
    while [ "$1" != -- ]; do flags+=("$1"); shift; done
    shift
    mkdir -p "$dir"
    for ((k = 0; k < JOBS; k++)); do
        (
            i=0
            for src in "$@"; do
                if [ $((i++ % JOBS)) = "$k" ]; then object "$cc" "$dir" "$src" ${flags[@]+"${flags[@]}"} || exit 1; fi
            done
        ) &
        pids="$pids $!"
    done
    for pid in $pids; do wait "$pid" || bad=1; done
    [ "$bad" = 0 ] || { echo "build.sh: a source does not compile ($cc, $dir)" >&2; return 1; }
}
object() { # compiler dir source flags...
    local cc=$1 dir=$2 src=$3 more=-Wc++-compat
    shift 3
    case $src in build/_deps/*) more=$(dep_flags "$src") ;; esac
    # shellcheck disable=SC2086
    "$cc" "${WARN[@]}" "$@" $more -c -o "$dir/$(basename "${src%.c}").o" "$src"
}

# a program: compiler out main.c "link flags" flags...; with NONET_ONLY=1 without acuens/tls and acuens/net
program() {
    local cc=$1 out=$2 main=$3 link=$4 dir=${2%.exe}.obj src objs=() all=()
    shift 4
    rm -rf "$dir"
    all=("${LIB_SRC[@]}" "$main")
    for src in "${DEP_SRC[@]}"; do
        case ${NONET_ONLY:-0}:$src in 1:"$TLS"/* | 1:"$NET"/*) ;; *) all+=("$src") ;; esac
    done
    if [ "${NONET_ONLY:-0}" = 1 ]; then set -- -DAGIT_NO_NET "$@"; link="$link $(sys_libs nonet)"; else link="$link $(sys_libs)"; fi
    objects "$cc" "$dir" ${1+"$@"} -- "${all[@]}" || return 1
    for src in "${all[@]}"; do objs+=("$dir/$(basename "${src%.c}").o"); done
    if [ "$OS" = windows ] && [ "$main" = src/agit_cli.c ]; then link="-municode $link"; fi
    # plain flags without spaces: split on purpose
    # shellcheck disable=SC2086
    "$cc" -std=c99 -O2 -ffp-contract=off ${1+"$@"} -o "$out" "${objs[@]}" $link
}

finish() {
    if [ "$OS" = macos ]; then
        strip "$1"
        codesign --force --sign - "$1" # strip invalidates the ad-hoc signature Apple silicon requires
    fi
}
size_of() { wc -c <"$1" | tr -d ' '; }

build_cli() {
    local cc
    cc=$(compiler)
    mkdir -p build
    # shellcheck disable=SC2046
    program "$cc" "$CLI" src/agit_cli.c "$(cli_link "$cc")" $(size_flags "$cc") $(target_flags) $(cli_flags "$cc") || die "build: no program"
    finish "$CLI"
    echo "cli: $CLI $(size_of "$CLI") bytes ($("$CLI" --version))"
}
build_nonet() {
    local cc small="" NONET_ONLY=1
    cc=$(compiler)
    mkdir -p build
    # it has no floating point: then functions with "..." need not save such registers
    if [ "$OS" = linux ] && ! is_clang "$cc"; then small=-mgeneral-regs-only; fi
    # shellcheck disable=SC2046,SC2086
    program "$cc" "$NONET" src/agit_cli.c "$(cli_link "$cc")" $(size_flags "$cc") $(target_flags) $(cli_flags "$cc") $small || die "build: no program without the network"
    finish "$NONET"
    echo "cli: $NONET $(size_of "$NONET") bytes (-DAGIT_NO_NET)"
}

build_lib() {
    local cc ar name src flags=() objs=()
    cc=$(compiler)
    ar=$(archiver)
    # shellcheck disable=SC2207
    flags=($(size_flags "$cc") $(target_flags) -ffunction-sections)
    rm -rf build/obj build/libacuens_*.a
    objects "$cc" build/obj "${flags[@]}" -- "${LIB_SRC[@]}" "${DEP_SRC[@]}" || die "build: no library"
    for src in "${LIB_SRC[@]}"; do objs+=("build/obj/$(basename "${src%.c}").o"); done
    "$ar" rcs "$LIB" "${objs[@]}"
    echo "lib: $LIB $(size_of "$LIB") bytes, ${#objs[@]} objects"
    for name in $DEPS; do
        objs=()
        for src in "${DEP_SRC[@]}"; do case $src in "$(dep_dir "$name")"/*) objs+=("build/obj/$(basename "${src%.c}").o") ;; esac; done
        "$ar" rcs "build/libacuens_$name.a" "${objs[@]}"
        echo "lib: build/libacuens_$name.a $(size_of "build/libacuens_$name.a") bytes, ${#objs[@]} objects"
    done
}

build() {
    build_cli
    build_nonet
    build_lib
}

# ------------------------------------------------------------------ tests

sanitizer_works() {
    local cc=$1 probe=build/san_probe_$2
    shift 2
    rm -f "$probe$EXE" # another compiler may have left one
    echo 'int main(void){return 0;}' >"$probe.c"
    "$cc" "$@" -o "$probe$EXE" "$probe.c" >/dev/null 2>&1 && "./$probe$EXE"
}

# the other compiler of this machine, for the GCC-against-Clang determinism check
other_compiler() {
    local cc c
    cc=$(compiler)
    if is_clang "$cc"; then
        for c in gcc cc; do if is_host_cc "$c" && ! is_clang "$c"; then echo "$c"; return 0; fi; done
    else
        if is_host_cc clang && is_clang clang; then echo clang; return 0; fi
    fi
    return 1
}

# a clang for this machine's programs: the tests under the trapping UBSan
host_clang() {
    local c
    for c in "${CC:-}" clang; do
        if [ -n "$c" ] && is_host_cc "$c" && is_clang "$c"; then echo "$c"; return 0; fi
    done
    return 1
}

# test_git with compiler cc, every allocation and every write counted, or made to fail
unit_program() {
    local cc=$1 out=$2
    shift 2
    # shellcheck disable=SC2046
    program "$cc" "$out" test/test_git.c "$(base_link)" $(target_flags) ${1+"$@"} -DAGIT_TEST
}

# test_git in shares that run at the same time: their failures, and one line that adds them up
shares() {
    local program=$1 dir=$2 n=$((JOBS > 12 ? 12 : JOBS)) k pids="" pid bad=0
    for ((k = 0; k < n; k++)); do
        "./$program" --work "$dir-$k" --share "$k/$n" >"$dir-$k.log" 2>&1 &
        pids="$pids $!"
    done
    for pid in $pids; do wait "$pid" || bad=1; done
    for ((k = 0; k < n; k++)); do
        if [ "$bad" = 1 ]; then grep -v '^ok ' "$dir-$k.log" | head -n 100; fi
        tail -n 1 "$dir-$k.log"
    done >"$dir.log"
    if [ "$bad" = 1 ] || [ "$(grep -c '^test_git: [0-9]* checks, 0 failed' "$dir.log")" != "$n" ]; then cat "$dir.log"; echo "test_git: failed"; return 1; fi
    awk '{ n += $2 } END { print "test_git: " n " checks, 0 failed" }' "$dir.log"
}

test_unit() {
    local cc
    cc=$(compiler)
    unit_program "$cc" "build/test_git$EXE" || return 1
    shares "build/test_git$EXE" build/unit
    build_lib
    # the public header alone, no include path to the dependencies
    # shellcheck disable=SC2046
    "$cc" -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Iinclude -o "build/embed_test$EXE" test/embed_test.c -Lbuild -lacuens_git -lacuens_net -lacuens_tls -lacuens_pack $(sys_libs)
    rm -rf build/embed
    # it opens /no/such/place: a repository in "/" is not looked for (MSYS2 has to leave the variable as it is)
    MSYS2_ENV_CONV_EXCL=GIT_CEILING_DIRECTORIES GIT_CEILING_DIRECTORIES=/no "./build/embed_test$EXE" build/embed
    [ -x "$NONET" ] || build_nonet
    "$NONET" --selftest | tail -n 1
}

# test_git from compiler cc with a sanitizer's flags, built and run
sanitized() {
    local cc=$1 kind=$2 out=build/test_git_$2
    shift 2
    unit_program "$cc" "$out$EXE" "$@" || return 1
    shares "$out$EXE" "build/unit-$kind" >"$out.log" 2>&1 || { cat "$out.log"; echo "test_git ($kind): failed"; return 1; }
    echo "$kind: $(tail -n 1 "$out.log")"
}
# the program itself under a sanitizer, through the tests that run it
sanitized_cli() {
    local cc=$1 kind=$2 py out=build/acuens-git-$2 rc=0
    shift 2
    py=$(find_python) || die "test: needs Python 3.8+ (set PYTHON)"
    # shellcheck disable=SC2046
    program "$cc" "$out$EXE" src/agit_cli.c "$(base_link)" $(target_flags) "$@" || return 1
    "$py" -I test/cli_test.py --cli "$out$EXE" --work "build/cli-$kind" >"$out.log" 2>&1 || rc=$?
    if [ "$rc" = 0 ]; then "$py" -I test/interop_parity.py --cli "$out$EXE" --git "$(find_git || echo git)" --work "build/parity-$kind" twin walk paths packs local http config audit >>"$out.log" 2>&1 || rc=$?; fi
    if [ "$rc" != 0 ]; then tail -n 150 "$out.log"; echo "the program ($kind): exit code $rc"; return 1; fi
    grep -E '^(cli_test|interop_parity):' "$out.log" | sed "s/^/$kind: /"
}

test_sanitize() {
    local cc clang pids="" pid bad=0
    if [ "${SANITIZE:-1}" = 0 ]; then echo "sanitizers: left out (SANITIZE=0)"; return 0; fi
    cc=$(compiler)
    mkdir -p build
    if clang=$(host_clang) && sanitizer_works "$clang" trap "${TRAP[@]}"; then
        sanitized "$clang" ubsan-trap "${TRAP[@]}" & pids="$pids $!"
    else
        echo "UBSan (trap): skipped (no clang for this host that builds -fsanitize-trap=all; on Windows a MinGW-w64 clang)"
    fi
    if [ "$OS" = linux ]; then
        sanitizer_works "$cc" asan -fsanitize=address,undefined ||
            die "test: the compiler cannot build with -fsanitize=address,undefined (SANITIZE=0 to do without)"
        export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1:quarantine_size_mb=16 UBSAN_OPTIONS=print_stacktrace=1
        sanitized "$cc" asan "${SAN[@]}" & pids="$pids $!"
        sanitized_cli "$cc" asan "${SAN[@]}" & pids="$pids $!"
    fi
    for pid in $pids; do wait "$pid" || bad=1; done
    [ "$bad" = 0 ]
}

test_cli() {
    local py occ alt=""
    py=$(find_python) || die "test: needs Python 3.8+ (set PYTHON)"
    "$CLI" --selftest | tail -n 1
    # the same program from the other compiler, not optimized for size: its output must match byte for byte
    if occ=$(other_compiler); then
        # shellcheck disable=SC2046
        program "$occ" "build/acuens-git-alt$EXE" src/agit_cli.c "$(base_link)" $(target_flags)
        alt="--cli2 build/acuens-git-alt$EXE"
    else
        echo "acuens-git-alt: skipped (no other compiler for this host; on Windows a MinGW-w64 one)"
    fi
    [ -x "$NONET" ] || build_nonet
    # shellcheck disable=SC2086
    "$py" -I test/cli_test.py --cli "$CLI" --nonet "$NONET" --work build/cli $alt
}

test_interop() {
    local py git
    py=$(find_python) || die "test: needs Python 3.8+ (set PYTHON)"
    git=$(find_git) || die "test: needs git (set GIT)"
    "$py" -I test/interop_parity.py --cli "$CLI" --git "$git" --work build/parity
}

run_tests() {
    local part pids="" bad=0 pid
    mkdir -p build
    case ${1:-all} in
        unit) test_unit; return ;;
        sanitize) test_sanitize; return ;;
        cli) build_cli; test_cli; return ;;
        interop) build_cli; test_interop; return ;;
        all) ;;
        *) die "test: unknown part $1 (unit, sanitize, cli, interop, all)" ;;
    esac
    [ -x "$NONET" ] || build_nonet
    build_cli # never test a stale program
    # they share nothing but the programs just built: side by side, each with its output in one piece
    JOBS=$(((JOBS + 1) / 2))
    for part in unit sanitize cli interop; do
        ("test_$part") >"build/test-$part.log" 2>&1 &
        pids="$pids $!:$part"
    done
    for pid in $pids; do
        part=${pid#*:}
        if wait "${pid%%:*}"; then echo "--- test $part: PASS"; else echo "--- test $part: FAIL"; bad=1; fi
        cat "build/test-$part.log"
    done
    [ "$bad" = 0 ] || die "test: failures above"
}

# test/fuzz_entry.c with a driver that steers by coverage
fuzz() {
    local driver=${1:-} seconds=${2:-60} cc src objs=()
    [ -f "$driver" ] || die "fuzz: give the C file of a driver that calls int ac_fuzz_target(const uint8_t *, size_t)"
    shift $(($# > 1 ? 2 : 1))
    cc=$(host_clang) || die "fuzz: needs clang"
    rm -rf build/fuzz-found build/fuzz-seeds build/fuzz.obj
    mkdir -p build/fuzz-found build/fuzz-seeds build/fuzz.obj
    # the driver first: it is not held to this repository's warnings
    "$cc" -std=c99 -O1 -g -c -o build/fuzz_driver.o "$driver"
    objects "$cc" build/fuzz.obj "${SAN[@]}" -fsanitize-coverage=trace-pc-guard -DAGIT_TEST -- "${LIB_SRC[@]}" test/fuzz_entry.c "${DEP_SRC[@]}" || return 1
    for src in "${LIB_SRC[@]}" test/fuzz_entry.c "${DEP_SRC[@]}"; do objs+=("build/fuzz.obj/$(basename "${src%.c}").o"); done
    # shellcheck disable=SC2046
    "$cc" "${SAN[@]}" -o "build/fuzz$EXE" build/fuzz_driver.o "${objs[@]}" $(base_link) $(sys_libs)
    # the first samples: one of every kind, made by the entry itself
    "$cc" "${SAN[@]}" -std=c99 -DAGIT_TEST -DFUZZ_SEEDS -Iinclude -Isrc -c -o build/fuzz_seeds.o test/fuzz_entry.c
    objs=(build/fuzz_seeds.o)
    for src in "${LIB_SRC[@]}" "${DEP_SRC[@]}"; do objs+=("build/fuzz.obj/$(basename "${src%.c}").o"); done
    # shellcheck disable=SC2046
    "$cc" "${SAN[@]}" -fsanitize-coverage=trace-pc-guard -o "build/fuzz_seeds$EXE" "${objs[@]}" $(base_link) $(sys_libs)
    "./build/fuzz_seeds$EXE" build/fuzz-seeds
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1 \
        "./build/fuzz$EXE" --seconds "$seconds" --seeds build/fuzz-seeds --out build/fuzz-found --max-len 16384 ${1+"$@"}
}

# ------------------------------------------------------------------ audit

# ARM64: the sources compile for Windows on ARM (Clang, -Werror), the same C as everywhere. Without
# an aarch64 sysroot the MinGW CRT headers next to clang serve: they are the same for both CPUs.
# The probe includes windows.h: a Linux clang finds some stdlib.h but no Windows header.
arm64_check() {
    local c d inc="" sys=() to src
    for c in clang "${CC:-}"; do
        [ -n "$c" ] && command -v "$c" >/dev/null 2>&1 && is_clang "$c" || continue
        if ! echo '#include <windows.h>' | "$c" --target=aarch64-w64-mingw32 -x c -fsyntax-only - >/dev/null 2>&1; then
            d=$(dirname "$(command -v "$c")")
            for inc in "$d/../aarch64-w64-mingw32/include" "$d/../include" "$d/../x86_64-w64-mingw32/include" /usr/x86_64-w64-mingw32/include; do
                [ -f "$inc/windows.h" ] && break
            done
            [ -f "$inc/windows.h" ] || { echo "audit arm64: skipped (no MinGW headers for clang)"; return 0; }
            if command -v cygpath >/dev/null 2>&1; then inc=$(cygpath -m "$inc"); fi
            sys=(-isystem "$inc")
        fi
        to=("$c" --target=aarch64-w64-mingw32 ${sys[@]+"${sys[@]}"} "${WARN[@]}" -fsyntax-only)
        "${to[@]}" "${LIB_SRC[@]}" src/agit_cli.c test/embed_test.c
        "${to[@]}" -DAGIT_NO_NET "${LIB_SRC[@]}" src/agit_cli.c
        "${to[@]}" -DAGIT_TEST src/agit_os.c test/test_git.c test/fuzz_entry.c
        # shellcheck disable=SC2046
        for src in "${DEP_SRC[@]}"; do "${to[@]}" $(dep_flags "$src") "$src"; done
        echo "audit arm64: ${#LIB_SRC[@]} library sources, ${#DEP_SRC[@]} of the dependencies, the CLI and the tests compile for aarch64-w64-mingw32 with -Werror"
        return 0
    done
    echo "audit arm64: skipped (no clang)"
}

audit() {
    local py
    py=$(find_python) || die "audit: needs Python 3.8+"
    case ${1:-all} in
        binaries)
            [ -x "$CLI" ] || build_cli
            [ -x "$NONET" ] || build_nonet
            [ -f "$LIB" ] || build_lib
            "$py" -I test/audit.py --binaries build --os "$OS" --cli-max "$(cli_max "$(compiler)")" --nonet-max "$(nonet_max "$(compiler)")" --glibc-max "$GLIBC_MAX" ;;
        source) "$py" -I test/audit.py --source . ;;
        deps) "$py" -I test/audit.py --deps . ;;
        workflows) "$py" -I test/audit.py --workflows .github/workflows ;;
        privacy)
            if [ "${AUDIT_IDENTITY:-1}" = 0 ]; then "$py" -I test/audit.py --privacy . --any-author
            else "$py" -I test/audit.py --privacy .; fi ;;
        arm64) arm64_check ;;
        all)
            audit binaries
            "$py" -I test/audit.py --source . --deps . --workflows .github/workflows
            audit privacy
            arm64_check
            echo "audit: all gates PASS" ;;
        *) die "audit: unknown part $1 (binaries, source, deps, workflows, privacy, arm64, all)" ;;
    esac
}

set_flags
case ${1:-all} in
    deps) deps ;;
    update-deps) update_deps "${2:-}" "${3:-}" ;;
    build) need_deps; build ;;
    test) need_deps; run_tests "${2:-all}" ;;
    fuzz) need_deps; shift; fuzz ${1+"$@"} ;;
    audit) need_deps; audit "${2:-all}" ;;
    all) deps; build; run_tests; audit all ;;
    *) die "unknown command $1 (deps, update-deps, build, test, fuzz, audit)" ;;
esac
