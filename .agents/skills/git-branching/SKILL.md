---
name: git-branching
description: 'Use when designing or reviewing a Git branch model and branch policy: choosing trunk-based, GitHub Flow, GitLab Flow, Git Flow or release branches; defining branch types, lifetimes, protection, release/tag/hotfix/backport flows; migrating from long-lived dev/test branches. Project-specific names, environments and approval counts belong in the project adapter.'
---

# git-branching

> 上位总纲：`dev-mode`。本 skill 与总纲冲突时，以总纲为准。

## 适用范围

- 新项目选择分支模型，或老项目评审 `test`/`dev`/`main` 等长期分支；
- 编写或评审分支管理规定、保护规则、发布与 hotfix 流程；
- 从环境分支迁移到 `main + 短命分支 + tag`；
- 多版本维护、发布冻结、回滚与回填设计；
- 判断某条长期分支是否真的需要存在。

## 不适用场景

- Git 命令入门、冲突解决的具体命令；
- 某托管平台的分支保护/CI 配置语法；
- 具体项目的分支名、环境名、审批人数、版本号（放项目适配）；
- 提交信息格式与单次提交颗粒度（见 `pragmatic-dev-discipline`）；
- 需要平台 API 自动化的脚本实现。

## 核心模型 / 流程

### 1. 先定角色，再定分支

分支数量由“需要同时存在的代码状态”决定，不由环境数量决定。

| 角色 | 是否长期 | 典型命名 | 职责 | 关键规则 |
|---|---|---|---|---|
| trunk | 是 | `main` | 唯一事实来源，始终可发布 | 保护；CI；禁止直推 |
| work | 否 | `feat/*`、`fix/*`、`chore/*` | 一个意图的短命开发 | 建议 ≤3 天；squash；合并后删除 |
| release candidate | 否 | `release/x.y` | 冻结、验收、打 tag | 只收修复；发布后删除 |
| environment | 不是分支 | `dev`/`test`/`prod` | 部署目标 | 按 tag/commit 部署 |
| maintenance | 是（按版本） | `release/1.x` | 维护已发布版本 | 只收 hotfix；回填 trunk |

**常见错误**：把 environment 命名成长期分支（如永久 `test`），再让它同时承担 release candidate 的职责。

### 2. 三个判据

| 判据 | 要回答的问题 | 影响 |
|---|---|---|
| 发布节奏 | 每天多次、每周、每月，还是固定版本？ | 越连续，越靠近 trunk |
| 并行版本 | 是否同时维护多个生产版本？ | 是 → `release/x.y` 维护分支 |
| 部署约束 | 环境能否按 tag/commit 部署？ | 否 → 短命 `release/*` 适配 |

补充判据：合并冲突频率、CI 成熟度、是否有 feature flag。团队人数只是代理指标，不是根因。

### 3. 模型选择

| 条件 | 模型 | 长期分支 |
|---|---|---|
| 持续部署、单版本、CI 成熟 | trunk-based / GitHub Flow | `main` |
| 需要 QA 冻结、环境按分支部署 | GitHub Flow + 短命 `release/*` | `main` |
| 多版本并行维护 | Release Flow / maintenance branches | `main` + `release/x.y` |
| 固定版本、长周期、强审计 | Git Flow | `main` + `develop` |
| 多特性按发布单组合 | AoneFlow | `master` |

模型细节与代价见 `references/model-comparison.md`。

### 4. 默认方案：main + 短分支 + tag

```text
main（唯一长期分支，保护，始终可发布）
├── feat/<id>-<slug>   ──PR/squash──▶ main ──自动──▶ dev 环境
├── fix/<id>-<slug>    ──PR/squash──▶ main
├── hotfix/<id>-<slug> ──PR─────────▶ main ──tag vX.Y.Z+1──▶ prod
└── chore/<slug>       ──PR/squash──▶ main

test 环境：部署 vX.Y.Z-rc.N；QA 验完，同一个 commit 打 vX.Y.Z
release/x.y：只在冻结或多版本维护时短期存在
```

| 环境 | 部署源 | 触发 | 审批 | 回滚 |
|---|---|---|---|---|
| dev | `main` HEAD | 合并后自动 | CI | 上一个 main 构建 |
| test | `vX.Y.Z-rc.N` | 发布负责人 | QA 签收 | 上一个 rc |
| prod | `vX.Y.Z` | 发布负责人 | 人工批准 | 上一个稳定 tag |

- `main` 可以继续前进；生产部署 tag，不部署 `main` HEAD；未发布提交下个版本再发。
- 平台只能按分支部署时，用短命 `release/x.y` 指向 tag 的 commit，发布后删除；它是适配层，不是事实来源。
- `dev` 环境需要验证多个 feature 组合时，用短命 integration 分支或 per-PR preview，不要永久 `dev`。

### 5. 三分支（test/dev/main）最小修正

先定 `test` 的角色：

| 角色 | 起点 | 更新 | 结束 | 合并方向 |
|---|---|---|---|---|
| 环境分支 | `dev`/`main` | 每次发布 reset/重建 | 可丢弃 | 单向：上游 → test |
| 发布候选 | 冻结点 | 只收修复 | 发布后删除 | 发布前回合并 main |

**不要把两者混为一个永久 `test`。**

如果必须保留三条长期分支：

1. `main` 是唯一事实来源；`dev`/`test` 都是下游。
2. 发布晋升单向：`dev` → `test` → `main`；禁止把下游整体反向合并；hotfix 只 cherry-pick 回填。
3. `test` 每次发布从 `dev`（或 `main`）重建，不跨版本累积。
4. `main` 只接受 fast-forward 或“被验过的 commit”的合并；不能 fast-forward 时，对合并后的 commit 重跑验收再打 tag。
5. hotfix 从生产 tag 拉出，打 patch tag，再回填 `dev`；`test` 重置。
6. 三条分支都保护：禁止直推、CI 必须过、禁止 force push。
7. `test` 生命周期 = QA 窗口；发布后删除或重置。
8. 任何一条做不到，删掉 `test`，改用 rc tag / 短命 release。

### 6. 分支类型与生命周期

| 类型 | 命名 | 起点 | 合入 | 生命周期 | 保护 |
|---|---|---|---|---|---|
| trunk | `main` | — | — | 永久 | 禁直推；CI；1 人审批 |
| feature | `feat/<id>-<slug>` | `main` | `main`（squash） | 建议 ≤3 天 | PR CI；作者可 force push |
| fix | `fix/<id>-<slug>` | `main` | `main`（squash） | 建议 ≤3 天 | 同上 |
| hotfix | `hotfix/<id>-<slug>` | 生产 tag | `main` + 回填 | 建议 ≤1 天 | CI；发布负责人 |
| release | `release/<major.minor>` | `main`/tag | `main`（回合并）+ tag | 冻结期或维护期 | 禁直推；发布负责人 |
| chore/docs | `chore/<slug>`、`docs/<slug>` | `main` | `main` | 建议 ≤3 天 | PR CI |
| experiment | `exp/<slug>` | `main` | 不合入，直接删除 | 建议 ≤1 周 | 不保护；禁止合并 |

命名规则：小写 kebab-case；`/` 后写主题；不带空格、中文、用户名；长度控制在 50 字符内。

### 7. 发布、hotfix、回填、回滚

发布：

1. 从 `main` 切 `release/x.y`，或直接在 `main` 上打 `vX.Y.Z-rc.N`。
2. 部署 rc 到 test；QA 验收。
3. 有 bug：在 `main` 修 → 重打 rc；或修 release → 回合并 `main` → 重打 rc。
4. 最后一个 rc 验完，在同一个 commit 打 `vX.Y.Z`；该 commit 应在 `main` 历史中。
5. 部署 prod；记录 tag、commit、变更摘要。
6. 删除 release 分支（保留 tag）。

hotfix：

1. 从**生产 tag** 拉 `hotfix/<id>`，不从 `main` HEAD 拉。
2. 最小修复 + 回归测试；PR 到 `main`；CI 通过。
3. 打 patch tag（如 `vX.Y.Z+1`）；部署 prod；验证。
4. 回填受支持的 `release/x.y`；`main` 已在 PR 中包含该修复。用 cherry-pick，避免把整条 `main` 合进维护分支；冲突时手动解决并跑测试。
5. 若先修维护分支（旧版本），再把修复 cherry-pick 回 `main`，并在 `main` 上补 PR/记录。
6. 记录事件、根因、回归用例。

回滚：

- 重新部署上一个稳定 tag；不改分支历史。
- 需要修复时走 hotfix；不要移动已发布的 tag。
- 数据/配置迁移另写 runbook；代码回滚不等于数据回滚。

### 8. 保护规则

| 对象 | 直推 | PR 审批 | CI | force push | 删除 |
|---|---|---|---|---|---|
| `main` | 禁止 | 1（单人可自审） | 必须 | 禁止 | 禁止 |
| `release/*` | 禁止 | 1 | 必须 | 禁止 | 临时发布后；维护分支 EOL 后 |
| work 分支 | 允许 | 合并前 1 | 必须 | 允许（自己的分支） | 合并后 |
| tag `v*` | 仅发布负责人 | — | — | 禁止移动 | 禁止 |

- 单人项目：允许自审，但必须留 PR 记录与 CI 证据；有第二人时至少 1 人审批。
- 合规场景：签名 tag、双人审批、审计留档作为项目适配项，不写死。
- 没有 CI/保护能力时：写清降级方案（本地检查 + 发布前人工验证 + 记录），不要假装有门禁。

### 9. 反模式

- 永久 `test` 分支，既当环境又当发布候选。
- `dev`/`test`/`main` 双向合并，或 hotfix 只修 `main` 不回填。
- QA 验分支 HEAD，发布时再合并，导致测试物≠发布物。
- 长期 feature 分支（数周），合并冲突越滚越大。
- 用环境名命名长期分支；用分支代替 tag。
- 只保护 `main`，`test`/`dev` 可直推。
- 发布后移动 tag，或先部署再补 tag。
- 持续交付项目照搬 Git Flow 的 `develop + release` 全套。
- 单人/极小团队维护三条长期分支。

更多对照见 `references/model-comparison.md`；项目规范模板见 `references/policy-template.md`；日常命令与迁移见 `references/operations.md`。

## 项目适配

| 项 | 本项目填写 |
|---|---|
| 主分支名 | （项目填写：`main` / `master`） |
| 托管平台 | （项目填写） |
| 部署触发 | （项目填写：tag / commit / branch） |
| 环境名 | （项目填写：dev / test / prod） |
| 发布节奏 | （项目填写） |
| 并行版本 | （项目填写：单版本 / 多版本 + 支持周期） |
| 审批人数 | （项目填写） |
| 发布负责人 | （项目填写） |
| hotfix 负责人 | （项目填写） |
| 保护机制 | （项目填写：平台保护 / 手工门禁） |
| 合规要求 | （项目填写：签名 tag / 双人审批 / 审计） |

项目值写进项目规则或 `AGENTS.md`，不要写回本 skill。

## 验证方式

静态审计（在目标仓库执行）：

```bash
git for-each-ref --sort=-committerdate \
  --format='%(refname:short) %(committerdate:short)' refs/heads
git branch --merged main
git tag --sort=-creatordate
git merge-base --is-ancestor <tag> main
```

场景走查（逐条确认规则无矛盾）：

| 场景 | 期望 |
|---|---|
| 日常 feature | 从 `main` 切；PR；squash；删除；`main` 可发布 |
| 测试验收 | 部署 rc tag；验的是最终 tag；有 bug 回 `main` 重打 |
| 发布 | 同一 commit 打正式 tag；tag 不移动 |
| hotfix | 从生产 tag 拉；合 `main`；打 patch tag；回填 |
| 回滚 | 重新部署上一个稳定 tag；不改历史 |
| 多版本 | 维护分支只收 hotfix；新功能不回灌 |
| 三分支过渡 | 单向流；`test` 重置；无反向合并 |

无法自动验证的部分：分支保护是否真的生效、审批是否真实发生。用平台审计记录或发布记录人工抽查。

## 检查表

- [ ] 每个长期分支都有不可替代的代码状态和 owner。
- [ ] `main` 始终可发布，保护规则已生效。
- [ ] 环境按 tag/commit 部署，而不是长期分支。
- [ ] 测试的 commit 就是发布的 commit；tag 未移动。
- [ ] hotfix 从生产 tag 拉出，并有回填路径。
- [ ] 没有双向合并；下游只读上游。
- [ ] 分支命名、生命周期、清理规则已写进项目文档。
- [ ] 迁移/回滚步骤已演练。
- [ ] 例外有审批人、期限和记录。
- [ ] 没有写死项目名、用户名、绝对路径、版本号。

---

## 参考

- 模型对比与三分支评估：`references/model-comparison.md`
- 项目分支管理规定模板：`references/policy-template.md`
- 日常命令、发布/热修/回滚/迁移/审计：`references/operations.md`
