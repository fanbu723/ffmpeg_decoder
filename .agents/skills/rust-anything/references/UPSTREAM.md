# 上游来源与本地改写记录

本文件是 `rust-anything` 的审计入口：说明内容来自哪里、哪些字节被改过、为什么，以及下次同步时怎么做。

## 1. 来源

- 项目：rust-anything
- 仓库：`https://github.com/erkamyaman/rust-anything`
- 站点：`https://rust-anything.com/`
- 固定版本：tag `v5.0.1`，commit `1e97c5884ae490a12941554fda8249d0f783c0a9`
- 许可：MIT OR Apache-2.0，`Copyright (c) 2026 Erkam Yaman (erkamyaman)`；两份原文见 `../LICENSE-MIT`、`../LICENSE-APACHE`
- 同步日期：2026-11-26
- 获取方式：`https://raw.githubusercontent.com/erkamyaman/rust-anything/v5.0.1/...`

## 2. 文件映射与哈希

哈希均为上游文件的 SHA-256。标为「改写」的文件，本地副本与上游不一致，差异见第 3 节。

| 上游路径 | 本地路径 | 上游 SHA-256 | 状态 |
|---|---|---|---|
| `skills/rust-anything/SKILL.md` | `references/workflow.md` | `3d9d1e6225c30dd53241eeda5d61435f97b85a9a956f2636d653f53388cfeda7` | 改写（去 frontmatter、改名） |
| `skills/rust-anything/whole-app.md` | `references/whole-app.md` | `9fd8fbc41ae26618f0e00268b6d06703676e61aa9bf12bc8f013c42853a4a258` | 改写（3 处引用） |
| `LICENSE-MIT` | `LICENSE-MIT` | `f7c6d76768cf5bdcd8fbc9f4df6b040789ed9802707e49987dd8357a6bd92759` | 原样 |
| `LICENSE-APACHE` | `LICENSE-APACHE` | `62c7a1e35f56406896d7aa7ca52d0cc0d272ac022b5d2796e7d6905db8a3636a` | 原样 |

本地改写后的 SHA-256（供同步后自查）：

| 本地路径 | SHA-256 |
|---|---|
| `references/workflow.md` | `695deef21f8b8021e29fc7b469f1d804daa1b786248c769f58b4c997a62cbf50` |
| `references/whole-app.md` | `7a513ac680c1a8fd25009aba0d36991d3cbfa126f5d0da2cdafdaabcbbd15b69` |

## 3. 本地改写

只做了以下改动；没有改写任何步骤、命令或规则含义。

1. `SKILL.md` 去掉顶部 YAML frontmatter（`name`、`description`）。注册用的 frontmatter 由本 skill 的 `SKILL.md` 提供；正文作为 reference，不再独立注册为 skill。
2. `SKILL.md` 改名为 `references/workflow.md`，避免与注册 skill 的 `SKILL.md` 混淆；正文逐字节保留，仅去掉第 1 项所说的 frontmatter。
3. `whole-app.md` 中指向本文件的引用统一改成 `workflow.md`：1 处链接与 2 处正文「steps 1 to 5 of SKILL.md」全部改为指向 `workflow.md`；其余正文与外部链接不变。

## 4. 省略项

以下上游内容未纳入，因为它们不参与运行时 skill 的阅读与安装：

- `plugin/`、`.claude-plugin/`、`.agents/plugins/`、`.mcp.json`：插件与 MCP 分发；
- `demo/`、`website/`、`docs/`、`scripts/`、`tests/`：示例、站点、评测与仓库脚本。

如果用户需要 MCP 或插件安装，应运行上游 `rust-anything setup` 或按上游文档引入，不要混进本 skill。

## 5. 许可证说明

上游以 MIT OR Apache-2.0 双许可发布，本 skill 原样保留两份许可文本与版权行，不改变许可，也不额外声称对上游内容拥有版权。分发时按上游双许可择一遵守即可。

## 6. 版本对应

本 skill 的步骤、命令与 gate 语义对应 CLI `v5.0.1`。使用前先 `rust-anything --version`；版本不同时以上游 `CHANGELOG` 与 `references/workflow.md` 的差异为准，必要时重新同步本快照。

## 7. 同步步骤

1. 选新的上游 tag，记录 commit。
2. 从该 tag 下载第 2 节列出的 4 个文件，计算 SHA-256。
3. 对 `SKILL.md` 去 frontmatter 并改名为 `workflow.md`；对 `whole-app.md` 重做第 3 节的链接改写；两份许可逐字节保留。
4. 更新第 1、2 节的版本、日期、哈希与状态。
5. 运行：

   ```bash
   ./skills/verify.sh
   ./check.sh
   ```

6. 如果上游改动涉及步骤、支持语言或 gate 语义，按仓库规则重新走 `temp → dev → test → 批准`；单纯措辞或版本同步可按小改动处理，但仍需验证并更新本文件。

不要在安装/验证脚本里自动拉取上游；本仓库以固定快照为唯一事实来源。
