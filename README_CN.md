# Acuens / git

[English](README.md)

单文件 Git 客户端，约 430 KB，支持 Windows 与 Linux。从零写成的纯 C99：不带 OpenSSL、libcurl、zlib，不带 MSYS2 或 Cygwin 的
DLL，无需安装。它与 git 读写同一种仓库，两者可以轮流操作同一个仓库；自带 TLS 1.3，直接用 HTTPS 连接 GitHub 等服务器。
同样的功能也是一个静态库（`libacuens_git.a`），只有一个头文件。

* **日常所需的 29 个命令**，选项与输出同 git 一致：`init`、`clone`、`status`、`add`、`rm`、`mv`、`commit`、`log`、`show`、`diff`、
  `branch`、`checkout`、`switch`、`restore`、`reset`、`tag`、`remote`、`ls-remote`、`fetch`、`pull`、`push`、`archive`、
  `rev-parse`、`ls-files`、`cat-file`、`hash-object`、`config`、`fsck`、`gc`。
* **面向 Agent 与程序**：每个命令都支持 `--json`，输出一行 JSON，失败时也一样。
* **凭据零痕迹**：来自环境变量、URL 或凭据助手的令牌只发给索要它的服务器，不写入文件、消息、日志或系统凭据库。
* **不信任陌生仓库**：任何写法的 `.git`、`GIT~1`、`../x`，指向工作树之外的链接，解压后膨胀到数 GB 或自我引用的 pack，
  一律拒绝；仓库里配置的钩子、过滤器和命令从不执行。
* **原生 Windows**：长路径、UTF-8 文件名，`C:\x`、`C:/x`、`/c/x` 都认；行尾与可执行位以仓库记录为准。

它与真 git 双向对拍：一方写出的内容由另一方读取、比较，并通过 `git fsck --full --strict`，零错误零警告；对拍过的版本为
git 2.43、2.47 与 2.56。

## 安装

从 [releases](https://github.com/acuens/git/releases) 下载对应系统的文件，用 `SHA256SUMS.txt` 校验后直接运行。Windows 10 及以上
（x86-64）只需 KERNEL32、WS2_32 与 UCRT；Linux 需要 glibc 2.34 及以上。macOS 可从源码构建。

## 使用

```sh
acuens-git clone https://github.com/acuens/git.git
acuens-git switch -c topic
acuens-git add -A && acuens-git commit -m "说明"
acuens-git push -u origin topic
acuens-git log --oneline -n 10
acuens-git status --json            # {"schema":"acuens-git/1","command":"status","ok":true,"branch":"topic",...}
acuens-git --help                   # 全部命令与选项
acuens-git --selftest
```

退出码：正常 0；失败 1（`diff --exit-code` 有差异时也是 1）；参数错误 2。真 git 在很多失败情形下返回 128。

**登录。** 服务器索要之前不发送任何凭据。之后依次尝试：URL 中的用户名与密码；用 `-c http.extraHeader="Authorization: ..."` 给出的
请求头；`GIT_USERNAME` 与 `GIT_PASSWORD`；`GH_TOKEN`（只发给 github.com）；`credential.helper`（只认用户自己的配置，不认仓库里的）；
最后在终端询问（带 `--json` 或 `GIT_TERMINAL_PROMPT=0` 时不问）。本程序不保存其中任何一项。`clone`、`push -u`、`remote add`、
`remote set-url` 的 URL 中带有用户名与密码时，不写入 `.git/config`；服务器重定向到别处时，给原服务器的凭据一概不带过去。

```sh
GH_TOKEN=... acuens-git push origin main
```

**TLS** 只用 1.3，优先 X25519MLKEM768，且始终校验证书：使用系统根证书，可用 `SSL_CERT_FILE`、`GIT_SSL_CAINFO` 或 `http.sslCAInfo`
追加；没有任何办法关闭校验，`http.sslVerify=false` 也无效。代理取自 `http.proxy`、`HTTPS_PROXY`、`HTTP_PROXY`、`ALL_PROXY` 与
`NO_PROXY`。

## 不支持的部分

| | |
| --- | --- |
| 合并 | `pull` 只做快进。没有 `merge`、`rebase`、`cherry-pick`、`stash`。git 留下的未完成合并可以查看，也可以提交 |
| 传输 | HTTP、HTTPS 与本地路径（含 `file://`）。没有 SSH 与 `git://` |
| 仓库 | 只支持 SHA-1 对象名。不支持子模块（会显示，不会获取）、LFS、部分克隆、reftable |
| git 会启动的外部程序 | 不运行钩子（存在钩子时 `commit` 会提示）、过滤器、分页器、编辑器（`commit` 必须带 `-m` 或 `-F`），不做签名 |
| TLS 1.2 | 服务器必须支持 1.3 |

`log` 没有 `--graph` 与 `--follow`；`--grep`、`--author` 与 `:/文本` 按原文查找，不是正则。细节见
[`skills/acuens-git/SKILL.md`](skills/acuens-git/SKILL.md)，内部结构见 [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md)。

## 在 C 中使用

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
    else if (!agit_rev_parse(g, "HEAD", &head)) agit_run(g, 4, args); /* 任何命令，输出交给自己的函数 */
    agit_free(g);
}
```

对象、引用、版本表达式、pack、配置与差异也各有函数。没有全局状态，不调用 `exit()`；每个线程用自己的 `agit`，`agit_cancel` 可从任何
线程调用。链接 `libacuens_git.a libacuens_net.a libacuens_tls.a libacuens_pack.a`，Windows 上再加 `-lws2_32 -lcrypt32`。

定义 `-DAGIT_NO_NET` 时，除 `clone`、`remote`、`ls-remote`、`fetch`、`pull`、`push` 外一切照常：约 240 KB，没有 Socket 与 TLS，只需要
`libacuens_pack.a`。这样构建的程序是 `acuens-git-nonet`。

## 构建与检查

`./build.sh` 完成构建、测试与审计，需要 GCC 或 Clang（Windows 上为 MinGW-w64）、Python 3.8 与 git。三个依赖
[acuens/pack](https://github.com/acuens/pack)（Deflate）、[acuens/tls](https://github.com/acuens/tls) 与
[acuens/net](https://github.com/acuens/net)（HTTP）在 `deps.lock` 中逐文件锁定，由 `./build.sh deps` 下载并校验，也可取自
`ACUENS_PACK_DIR`、`ACUENS_TLS_DIR`、`ACUENS_NET_DIR`。

测试包括：已知答案；损坏与恶意的对象、pack、索引和服务器；逐一令每次内存分配与每次写盘失败；ASan、UBSan、LSan；命令行契约；GCC 与
Clang 产物逐字节比较；覆盖率引导的模糊测试；以及数千项与真 git 的比较（含 HTTP）。审计包括：体积、导入表、符号、源码、依赖、工作流、
隐私、ARM64。MIT 许可证。
