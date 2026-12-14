---
name: rust-anything
description: '把 TypeScript/JavaScript、Python、C、Go、Ruby、Java、Kotlin、PHP、C# 或 PowerShell 的代码或整应用移植、重写为 Rust，或用 Rust 加速慢函数、热循环时使用：rust-anything CLI/MCP 按 profile → analyze → bridge → record → diff → bench → shadow/gate 逐单元移植，并用录制行为证明等价。触发于移植到 Rust、重写为 Rust、迁移到 Rust、Rust 化热循环、port to Rust、rewrite in Rust。不适用于纯 Rust 风格/API 评审（用 beautiful-rust）或非 Rust 项目。'
---

# rust-anything（行为等价的 Rust 移植）

> 上位总纲：`dev-mode`。本 skill 与总纲冲突时，以总纲为准。
>
> 本 skill 固定上游 [rust-anything](https://github.com/erkamyaman/rust-anything) `v5.0.1`
> （commit `1e97c5884ae490a12941554fda8249d0f783c0a9`）的工作流。步骤原文在
> `references/workflow.md`，整应用重写在 `references/whole-app.md`；来源、哈希与本地改写见
> `references/UPSTREAM.md`。

## 适用范围

- 把 TypeScript/JavaScript、Python、C、Go、Ruby、Java、Kotlin、PHP、C# 或 PowerShell 的代码逐单元移植为 Rust，调用方保持原 API。
- 把整个应用（CLI、HTTP server、库）重写为纯 Rust，原实现只作对照。
- 只把慢命令、热函数或热循环移到 Rust，并要求测得提速。
- 规划、继续或验收一个已有的 Rust 移植：分析剩余单元、对比原始行为、判断能否上线。
- 要求「行为等价」「逐字节一致」「有录制证据」的迁移，而不是一次性翻译。

## 不适用场景

- 纯 Rust 的写法、所有权/错误/API 设计、代码评审或 clippy 配置：用 `beautiful-rust`。
- 不需要行为证明的普通重构、改名、依赖升级：用 `pragmatic-dev-discipline` 和项目规则。
- 非 Rust 目标语言的迁移。
- 安装/升级 `rust-anything`、注册 MCP、修编译器或运行时环境：这是环境任务，不是本 skill 的流程。
- 未经用户批准就重写整应用、运行 `enable`（会改用户源码）或批量套用。

## 与 beautiful-rust 的分工

| 关注点 | 用哪个 skill |
|---|---|
| 选哪个单元、怎么录制原始行为、diff/gate 门槛、整应用顺序 | 本 skill |
| `port.rs` 里的所有权、错误类型、API、unsafe、async、clippy | `beautiful-rust` |

两者同时命中时：先用本 skill 定流程与验收，再按 `beautiful-rust` 写 Rust；移植规则与语言规则冲突时，以项目规则和 `beautiful-rust` 的明确约束为准，并把冲突点告诉用户。

## 前置条件

- CLI 在 `PATH` 上：`command -v rust-anything`。安装方式（任一）：`cargo install rust-anything`、GitHub Releases 的预编译二进制、`npm install -g rust-anything`。
- 环境自检：`rust-anything doctor`；缺运行时、agent 配置或 MCP 时按它给出的命令修复。
- MCP 可选：`rust-anything mcp` 是同一套步骤的 MCP 工具。本库不代注册 MCP；没有 MCP 时用 CLI。
- `rust-anything setup` 只写 `~/.claude/skills`、`~/.codex/skills`、`~/.config/opencode/skills`，**不写 `~/.agents/skills`**。DSH 读的是本库，不要为了 setup 再复制一份 skill。
- 语言支持以 `references/workflow.md` 为准：例如 `profile` 不支持 C，`bridge` 目前不接收 PHP 与 C# 单元；计划跨这些边界前先告诉用户。

## 核心流程

### 不可协商的规则

1. **一次只推进一个单元**，即使用户要的是整应用重写。
2. 计划（`analyze` 输出）和第一个单元必须**等用户批准**后才开工；每个单元结束报告并等用户 go-ahead。
3. 完成的唯一标准是 `gate` 通过；`diff` 必须是 N/N。没跑过就不说「通过」。
4. 行为不一致时修 `port.rs`，**不改录制、`cases.jsonl` 或测试**让失败消失；确认是原始 bug 时先问用户，再按上游方式记 `known-diffs.jsonl`。
5. `enable` 会就地修改用户源码，执行前必须问；`shadow` 只读对照，优先用它。
6. 不要给 `go` 传 `--agent`：那会把移植交给另一个 agent 进程；你才是写 port 的 agent。

### 按任务路由

| 任务 | 起点 | 步骤权威 |
|---|---|---|
| 单个慢函数/热循环 | `rust-anything go -- <原运行命令>`；按生成的 `TASK.md` 改 `src/port.rs`，再跑一次同命令 | `references/workflow.md` 的 `go` 段 |
| 一个单元 | `profile`（可选）→ `analyze` 等批准 → `bridge` → `record` → 写 `port.rs` → `refresh` → `build`/`diff`/`bench` → `shadow`/`gate` | `references/workflow.md` §0–§5 |
| 整应用重写 | 先读 `references/whole-app.md`，按它的 grill → research → record → front door → 逐单元 → lift 顺序 | `references/whole-app.md` + `workflow.md` |
| 继续已有移植 / 上游变更 | `rust-anything map` 找 stale 单元 → `record` → `diff` → `gate` | `references/workflow.md` §3 末 |
| 交付报告 | `rust-anything report <crate>` | `references/workflow.md` 的 `go` 段末 |

### 每次开工前

1. 读 `references/workflow.md` 的相关章节，不凭记忆拼命令。
2. 读用户的计划与项目规则（`AGENTS.md`、README、CI），确认源语言、构建命令和验收口径。
3. `rust-anything rules <repo>`，遵守之前用户纠正过的规则；新纠正立刻用 `rules --add` 记录。

## 项目适配

- 项目的语言矩阵、构建/运行命令、`CFLAGS`、运行时版本、允许的 float tolerance、哪些单元保留在原语言，写进项目自己的 `AGENTS.md` 或迁移文档，不写进本 skill。
- 项目已有的 `rust/` 目录约定、crate 命名与 CI 门禁优先于本 skill 的默认值。
- 项目规则与本 skill 冲突时以项目规则为准；冲突会影响等价性判断时，先向用户说明。

## 验证方式

仓库侧（本 skill 自身）：

```bash
./skills/scripts/check-candidate.sh rust-anything --stage <stage>
./skills/verify.sh
./check.sh
```

使用侧（移植任务）：

```bash
command -v rust-anything && rust-anything doctor
rust-anything diff <crate>    # 必须 N/N
rust-anything gate <crate>    # 必须通过
```

没有 CLI 的环境只能做静态校验（文档、链接、frontmatter），不得声称移植已验证；把缺失的前置条件报告给用户。

## 检查表

- [ ] 目标单元、源语言与验收标准已确认，`analyze` 计划已获用户批准
- [ ] 原始行为已录制，`cases.jsonl` 可复现
- [ ] `diff` 为 N/N，`gate` 通过；没跑过不说“通过”
- [ ] 没有为消除失败而修改录制、`cases.jsonl` 或测试
- [ ] 未写死项目路径、版本号或测试基线
- [ ] 未自行提交

## 参考

- `references/workflow.md`：上游 SKILL.md 正文，步骤与命令的权威文本。
- `references/whole-app.md`：整应用重写流程。
- `references/UPSTREAM.md`：版本、commit、哈希、本地改写与同步步骤。
- `LICENSE-MIT`、`LICENSE-APACHE`：上游双许可原文。
