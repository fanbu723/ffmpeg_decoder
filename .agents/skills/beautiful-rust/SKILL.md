---
name: beautiful-rust
description: '写、改、审查、移植 Rust 代码时使用：Rust 惯用法、所有权与借用、类型与 API 设计、错误与 panic、并发/async、unsafe/FFI、测试与文档、Cargo/workspace、性能与 Bevy；包含可复制的 clippy 配置。触发于 Rust、cargo、crate、.rs、borrow checker、clippy、rustfmt 等任务；不适用于非 Rust 项目或工具链安装。'
---

# beautiful-rust（BeautifulRust）

> 上位总纲：`dev-mode`。本 skill 与总纲冲突时，以总纲为准。

本 skill 打包 [BeautifulRust](https://www.beautifulrust.dev/) v1.6.0 的三份指南、六份来源
digest 和一套 clippy 配置。上游是 Rust 规则的事实来源；本文件只做路由、硬约束和与
`dev-mode` 的衔接，不复制上游正文。

---

## 适用范围

- 新建、修改、重构、调试或解释 Rust 代码：crate、module、struct、trait、错误类型、async、unsafe/FFI、Cargo.toml、测试、rustdoc。
- 审查 Rust 文件、模块、crate 或 diff，输出带 `file:line`、规则来源和最小修复的评审报告。
- 把 C、C++、Python、Go、JavaScript 或 TypeScript 移植为行为一致的惯用 Rust。
- 配置或审查 Rust lint/CI，尤其是 clippy 与 `[lints]`。
- Bevy / Bevy ECS 代码。

## 不适用场景

- 非 Rust 项目；按语言选择对应 skill 或项目规则。
- 安装、升级 Rust 工具链，处理编译器/链接器环境故障；这些是环境任务，不是代码风格任务。
- 替代项目自己的 `AGENTS.md`、`README`、CI、lint 策略或发布流程；项目规则优先。
- 纯 Rust 语法教学、crates.io 发布操作、上游 MCP/plugin 的使用说明。
- 未经确认就批量改写代码、套用 lint 配置或修改 CI。

## 核心模型 / 流程

### 任务路由

| 任务 | 先读 | 再读 |
|---|---|---|
| 写 / 改 / 重构 / 调试 / 解释 Rust | `references/rust-best-practices.md` 的 §1–§2 与相关章节 | 需要论据时读对应 digest；交付前过 §13 |
| 审查 Rust 代码或 diff | `references/rust-review.md` | 规则细节查 `references/rust-best-practices.md` |
| 从其他语言移植到 Rust | `references/rust-port.md` | 目标代码风格查 `references/rust-best-practices.md` |
| Bevy / Bevy ECS | `references/bevy.md` | 再按写/审任务读 best-practices 或 review |
| clippy / Cargo lint 配置 | `references/rust-best-practices.md` §2 | `assets/lints/clippy.toml`、`assets/lints/lints.toml` |
| 需要某条规则的完整论据 | `references/` 下对应 digest | — |

规则以 `references/` 为准，不凭记忆发明。上游正文是英文；保留原文以便对照版本更新，
需要时用中文向用户解释，不改变规则含义。

### 每次先做的判断

1. **库还是应用**：有 `lib.rs`、对外 `pub` API 或要发布 crate → 按库的严格 API 规则；否则按应用的简洁优先规则。
2. **edition 与 MSRV**：从 `Cargo.toml` 读取，不推荐项目用不了的特性；suppression lints 需要较新的 MSRV 时先说明。
3. **项目规则**：先看 `AGENTS.md`、`README`、CI、现有 lint 与模块结构；沿用既有模式。
4. **任务范围**：review 只看用户指定的文件/crate/diff；port 先列可观察行为；写码只改必要范围。

### 八条不可协商的规则

1. **用类型塑形**：能表达为 enum/newtype/私有字段的约束，不要留给注释和运行时检查。
2. **库与应用分开**：库严格守 API 设计、错误类型与文档；应用优先直接、具体、可维护。
3. **错误用 `Result`**：可失败路径不 `unwrap`/`expect`；测试外必须给出理由，错误类型实现 `Display` 与 `std::error::Error`。
4. **不 clone 骗借用检查**：先缩短借用、拆表达式、`mem::take`/`Option::take`、拆分结构；参数用 `&str`/`&[T]`/`&T` 等最通用借用类型。
5. **lint 配置进 Cargo/CI**：不在源码写 `#![deny(warnings)]`；抑制用 `#[expect(..., reason = "...")]` 并限定到最小项。
6. **unsafe 必须论证**：每个 unsafe 块写 `// SAFETY:`，说明满足的前提；一个块只做一类操作，不把未验证的抽象标成安全。
7. **用工具产出证据**：能运行时执行 fmt、clippy、test、doc；不能运行时明确说“未运行”，不声称通过。
8. **守住交付边界**：不自动改项目 lint/CI，不自动提交，不覆盖非空目标；review 默认只报告，不擅自重写。

### 与 `dev-mode` 的衔接

- 流程遵守总纲：先建模、最小 diff、根因优先、可验证终态、不自行提交。
- 上游只提供 Rust 领域规则；与总纲的流程约束冲突时，总纲赢。
- 修改项目 `Cargo.toml` 的 `[lints]`、`clippy.toml` 或 CI 属于项目变更：先给提案和影响面，等用户确认。
- 跨语言或整应用移植需要行为等价证明时，流程（选单元、录制、diff/gate）用 `rust-anything`；本 skill 只负责 `port.rs` 的 Rust 质量。

## 项目适配

| 项 | 本项目要确认 |
|---|---|
| crate / workspace 布局 | 单 crate 还是 workspace；成员与共享 lint 放在哪 |
| 库 / 应用 | 是否有对外 API、是否发布；错误类型与文档要求随之不同 |
| edition / MSRV | 从 `Cargo.toml` 读取；决定可用特性和 lint |
| 工具链 / CI 命令 | fmt、clippy、test、doc 的实际命令与失败阈值 |
| Bevy | 版本、特性开关、是否遵循 Bevy 惯用法 |
| lint 策略 | 是否采用 bundled 配置；哪些 lint 需要项目级例外 |
| 文档位置 | 设计/口径文档、变更记录、发布说明 |
| 部署 / 回滚 | 目标平台、构建产物、回滚方式 |

项目适配信息写在项目规则或任务记录里，不写回本 skill。

## 验证方式

有 Rust 工具链时，从 crate 根目录运行：

```bash
cargo fmt --check
cargo clippy --all-targets --all-features -- -D warnings
cargo test
cargo doc --no-deps
```

- 工具链缺失时，在交付说明中写“未运行 cargo，原因：无工具链”，只做静态审查。
- review 的 handback 必须包含：范围、假设的库/应用类型、工具结果、按 must fix / should fix / consider 分档的发现、每条发现的 `file:line` 与规则来源、最小修复代码、代码已做得好的地方。
- port 的 handback 必须包含：行为清单、已移植的测试、`PORTING.md`、`cargo test`/clippy 结果（或未运行原因）、有意保留的差异。
- 本 skill 自身的仓库级验证：

```bash
./skills/verify.sh
./check.sh
```

## 来源与许可

- 上游：`https://github.com/morganlinton/BeautifulRust`，tag `v1.6.0`，MIT，`Copyright (c) 2026 Morgan Linton`。
- 许可原文：`LICENSE`；来源、哈希、改写记录与更新步骤：`references/UPSTREAM.md`。
- 本地改动仅限：去掉三份指南的 YAML frontmatter；把跨 skill 引用改为本 skill 内的 `references/` 路径；把 lint 路径改为 `assets/lints/`；省略 `evals/`、plugin/MCP、benchmark 与 lint 自检 crate。
- 六份 digest 与两份 TOML 与上游逐字节一致；更新上游时按 `references/UPSTREAM.md` 的步骤重新校验。

## 检查表

- [ ] 已判断库/应用、edition/MSRV、项目规则与任务范围
- [ ] 读了对应任务的指南，而不是只凭硬规则
- [ ] 可失败路径没有无理由的 `unwrap`/`expect`
- [ ] 没有为通过借用检查而 clone；参数使用合适借用类型
- [ ] unsafe 块有 `// SAFETY:` 与充分论证
- [ ] fmt/clippy/test/doc 已运行，或明确说明未运行原因
- [ ] review 发现带 `file:line`、规则来源和最小修复；未擅自重写
- [ ] port 先移植测试，并有 `PORTING.md` 与行为差异说明
- [ ] 没有自动套用 lint/CI、没有覆盖非空目标、没有自动提交
