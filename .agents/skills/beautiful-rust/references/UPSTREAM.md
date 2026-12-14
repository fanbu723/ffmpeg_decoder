# 上游来源与本地改写记录

本文件是 `beautiful-rust` 的审计入口：说明内容来自哪里、哪些字节被改过、为什么，
以及下次同步时怎么做。

## 1. 来源

- 项目：BeautifulRust
- 站点：`https://www.beautifulrust.dev/`
- 仓库：`https://github.com/morganlinton/BeautifulRust`
- 固定版本：tag `v1.6.0`，commit `0166ad7cb50b22883b37aa0f62446f4af64526f8`
- 许可：MIT，`Copyright (c) 2026 Morgan Linton`；原文见 `../LICENSE`
- 同步日期：2026-11-24
- 获取方式：`https://raw.githubusercontent.com/morganlinton/BeautifulRust/v1.6.0/...`

## 2. 文件映射与哈希

哈希均为上游文件的 SHA-256。标为“改写”的文件，本地副本与上游不一致，差异见第 3 节。

| 上游路径 | 本地路径 | 上游 SHA-256 | 状态 |
|---|---|---|---|
| `LICENSE` | `LICENSE` | `fe7214bea08bfb3d6b8c34841b54f7bc8ee84b080c83888aed9b0df321705d7c` | 原样 |
| `lints/clippy.toml` | `assets/lints/clippy.toml` | `012446990fbaa1b4705319c7cf95ed59ffbd14ac7ca9ec4b907f27a0ead82c42` | 原样 |
| `lints/lints.toml` | `assets/lints/lints.toml` | `ec06c539416d1f807e64d93048f18ae3646ee1c20a03dd7dd232183dd11be41e` | 原样 |
| `skills/rust-best-practices/SKILL.md` | `references/rust-best-practices.md` | `f9446430549a64d9fb2d480c875c4920b1d98c2540b937bd41448200b2639f6a` | 改写 |
| `skills/rust-review/SKILL.md` | `references/rust-review.md` | `3a2ee9874896d2f8f980b617e2b32ce3daff8275ec6ee12c2fb2710e2ae91a9f` | 改写 |
| `skills/rust-port/SKILL.md` | `references/rust-port.md` | `f7c8ee4f328ae52086245b4ef628a9ed5d8f306c4dbee7f41551871cac93d073` | 改写 |
| `skills/rust-best-practices/references/bevy.md` | `references/bevy.md` | `f8a96bccecd2e3faa2d79d206c24061ac9c5eb2dab3269573717b910ba5e8899` | 原样 |
| `skills/rust-best-practices/references/effective-rust.md` | `references/effective-rust.md` | `c0fe4ea29d2601224ac68b307d8c6137dd932b2565c141c1527c88ba1c5d5415` | 原样 |
| `skills/rust-best-practices/references/google-rust-style-guide.md` | `references/google-rust-style-guide.md` | `cfe61cd554c9dc32b412bb22dec7bd58e9eb4b3931db79124a61b8c2f573542c` | 原样 |
| `skills/rust-best-practices/references/microsoft-rust-guidelines.md` | `references/microsoft-rust-guidelines.md` | `648cfee06cea304e3d9c525e6de9047c296ce353e156a8117111094418ccc4b8` | 原样 |
| `skills/rust-best-practices/references/rust-api-guidelines.md` | `references/rust-api-guidelines.md` | `392a94ed5151a7eeaf6f0d0f0cbd29904fa41ae4c4ae5ae98d79e7da3ba2a8af` | 原样 |
| `skills/rust-best-practices/references/rust-design-patterns.md` | `references/rust-design-patterns.md` | `3102f45153ac7c75179ee43b12d143b33e4aaba9b2209c454dd4f0542cae7ae7` | 原样 |

## 3. 本地改写

只做了以下改动；没有改写规则含义。

1. 三份指南去掉顶部 YAML frontmatter（`name`、`description`）。它们在本 skill 中是
   reference，不是独立注册的 skill。
2. 把跨 skill 引用改为本 skill 内的相对路径：
   - “the `rust-best-practices` skill” → `references/rust-best-practices.md`；
   - review 中的 Bevy digest 引用 → `references/bevy.md`。
3. 把 lint 配置路径从 `lints/lints.toml`、`lints/clippy.toml` 改为
   `assets/lints/lints.toml`、`assets/lints/clippy.toml`，并保留上游 GitHub URL。
4. 未改：六份 digest、两份 TOML、所有规则内容、示例代码、来源链接。

## 4. 省略项

以下上游内容未纳入，因为它们不参与运行时 skill 的阅读与安装：

- `skills/*/evals/`：上游评测夹具与 grader；
- `lints/check/`：上游 lint 自检 crate；
- `.claude-plugin/`、`plugin.json`、`mcp.json`、`mcp/`：插件/MCP 分发；
- `benchmarks/`、`assets/`、`docs/`、`scripts/`、`tests/`、`CHANGELOG.md`、`README.md`。

如果需要上游的 plugin/MCP 能力，应作为独立模块引入，不要混进本 skill。

## 5. 来源许可说明

上游把五份指南压缩为 digest，并保留各自来源与许可：

| 来源 | 许可 |
|---|---|
| Google Rust Style Guide | CC BY 3.0 |
| Rust API Guidelines | MIT or Apache-2.0 |
| Effective Rust（David Drysdale / O'Reilly，在线版） | CC BY-NC-ND 4.0 |
| Rust Design Patterns（rust-unofficial） | MPL-2.0 |
| Microsoft Pragmatic Rust Guidelines | MIT |

本 skill 分发的是上游仓库中已整理的 digest，并保留上游 MIT 许可与版权声明；不额外
声称对上述来源拥有版权。

## 6. 同步步骤

1. 选新的上游 tag，记录 commit。
2. 从该 tag 下载第 2 节列出的文件，计算 SHA-256。
3. 对三份指南重新执行第 3 节的改写；其他文件应逐字节一致。
4. 更新第 1、2 节（版本、日期、哈希、状态）。
5. 运行：

   ```bash
   ./skills/verify.sh
   ./check.sh
   ```

6. 如果上游改动涉及职责边界、新增/删除 skill 能力、许可变化，按仓库规则重新走
   `temp → dev → test → 批准`；单纯同步措辞或版本可按小改动处理，但仍需验证并更新本文件。

不要在安装/验证脚本里自动拉取上游；本仓库以固定快照为唯一事实来源。
