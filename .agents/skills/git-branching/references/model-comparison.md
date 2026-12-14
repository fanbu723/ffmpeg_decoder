# 分支模型对比与三分支评估

> 上位 skill：`../SKILL.md`（`git-branching`）。本文件展开模型细节，不重复正文的硬规则。
> 模型按公开通行定义归纳；不绑定某个托管平台或具体项目。

## 1. 怎么读这份对比

选模型先回答三个问题：

1. **发布节奏**：每天多次、每周、每月，还是按固定版本发货？
2. **并行版本**：是否同时维护多个生产版本？各支持多久？
3. **部署约束**：环境能否直接部署 tag 或 commit？还是只能按分支部署？

团队人数、历史习惯、合规要求是次要因素；它们影响审批和记录，不直接决定分支数量。

---

## 2. Git Flow

**长期分支**：`main`（生产）、`develop`（集成）。

**短命分支**：

- `feature/*`：从 `develop` 切，合回 `develop`；
- `release/*`：从 `develop` 切，冻结验收，合入 `main` 并回合并 `develop`；
- `hotfix/*`：从 `main` 切，修完合入 `main` 并回合并 `develop`。

**优点**：

- 角色清晰，适合有明确版本周期、需要同时维护多个版本的软件；
- release 分支提供稳定的验收窗口；
- hotfix 有明确路径。

**代价**：

- 两条长期分支，合并方向多；
- release 分支要同时合 `main` 和 `develop`，容易漏；
- 对持续交付团队过重；Git Flow 作者在 2020 年补记中也建议持续交付的 Web 应用考虑更简单的模型。

**适用**：

- 固定版本发布（如客户端、SDK、嵌入式）；
- 多版本并行维护；
- 有专职发布负责人和较长的验收周期。

**不适用**：

- 每天多次部署的 SaaS；
- 单人/极小团队；
- 没有 CI、靠人工合并的团队。

---

## 3. GitHub Flow

**长期分支**：`main`。

**短命分支**：`feature/*`、`fix/*`，从 `main` 切，PR 合回 `main`，合并后删除。

**规则**：

- `main` 始终可发布；
- 所有变更走 PR；
- CI 通过后合并；
- 从 `main` 部署，或用 tag 标记发布点。

**优点**：

- 分支模型最简单，认知成本低；
- 适合持续部署和小步提交；
- 与 PR review、CI 天然配合。

**代价**：

- 没有独立的验收冻结分支；需要 tag 或发布开关来固定候选；
- 对 CI 和测试覆盖要求高；
- 多版本维护需要额外加 `release/x.y`，否则 `main` 会被不同版本的需求拉扯。

**适用**：

- 单版本、持续部署的 Web 服务；
- 小团队；
- CI 能在合并结果上运行。

---

## 4. GitLab Flow

GitLab Flow 有两种常用形态，不要混为一谈。

### 4.1 环境分支形态

**长期分支**：`main` + `pre-production` + `production`（名称可换）。

**规则**：

- 提交只向下游流：`main` → `pre-production` → `production`；
- 环境分支是部署目标，不是开发分支；
- hotfix 从 `main` 修，cherry-pick 到下游；
- 不回合并下游到上游。

**优点**：

- 环境与分支一一对应，运维/QA 容易理解；
- 适合部署平台只能按分支部署的场景；
- 下游分支可以按环境做不同配置。

**代价**：

- 环境分支容易变成“第二事实来源”；
- 如果下游也接受直接提交，就会出现双向合并；
- 需要严格的 cherry-pick 纪律，否则漏修。

**适用**：

- 需要按环境隔离部署；
- 平台只支持分支部署；
- 团队能执行单向流。

### 4.2 发布分支形态

**长期分支**：`main`。

**短命分支**：`release/x.y`，从 `main` 切，只收 bug fix；发布后保留 tag，分支按支持周期保留或删除。

**规则**：

- 新功能只进 `main`；
- 修复从 `main` cherry-pick 到 release；
- release 分支不接收新功能；
- 发布打 tag，tag 不可移动。

**优点**：

- 兼顾持续开发和稳定发布；
- 适合需要维护多个版本的场景；
- 比 Git Flow 少一条 `develop`。

**代价**：

- cherry-pick 可能冲突；
- 多版本支持周期需要明确；
- 仍然需要发布负责人。

---

## 5. Trunk-based Development

**长期分支**：`trunk`（通常叫 `main`）。

**短命分支**：生命周期以小时/天计；也可以直接提交到 trunk。

**关键实践**：

- 小步提交，频繁集成；
- 未完成功能用 feature flag 隐藏，而不是长期分支；
- 从 trunk 发布；
- 需要稳定版本时，从 trunk 切短命 release 分支，只做 stabilization；
- 强 CI、自动化测试、快速回滚。

**优点**：

- 合并冲突最少，集成最快；
- 与持续交付/DORA 高效能实践一致；
- 没有长期分支漂移。

**代价**：

- 对 CI、测试、feature flag、监控要求高；
- 没有 feature flag 时，未完成代码会进生产；
- 不适合无法快速回滚的发布方式。

**适用**：

- 高频部署的 Web 服务；
- 有成熟 CI/CD 和 feature flag；
- 团队能接受小步提交和快速修复。

---

## 6. Microsoft Release Flow

**长期分支**：`main`。

**短命分支**：`release/x.y`，从 `main` 切；hotfix 在 release 分支修，再回合并 `main`。

**与 Git Flow 的区别**：

- 没有 `develop`；
- `main` 就是集成分支；
- release 分支是发布稳定化分支，不是长期环境分支。

**优点**：

- 比 Git Flow 少一条长期分支；
- 适合定期发布（如每两周/每月）；
- 发布分支可以独立稳定化，`main` 继续开发。

**代价**：

- release 分支需要回合并 `main`，仍有合并方向；
- 多版本并行时，需要多个 release 分支；
- 需要明确“哪些修复必须回填”。

**适用**：

- 定期发布、单版本或多版本；
- 团队规模中等；
- 需要稳定分支但不想引入 `develop`。

---

## 7. AoneFlow

**长期分支**：`master`。

**短命分支**：

- `feature/*`：从 `master` 切；
- `release/*`：从 `master` 切，按发布单把若干 feature 合入，测试通过后合回 `master` 并打 tag，release 分支删除。

**规则**：

- feature 不直接合 `master`，先合 release；
- release 是临时发布候选，不是环境分支；
- 发布后 release 删除，只保留 tag；
- 适合“多个 feature 组合成一个发布单”的场景。

**优点**：

- 支持多特性并行、按发布单组合；
- 不需要长期 `develop`；
- 发布候选明确。

**代价**：

- release 分支上可能有很多 feature 合并，冲突集中；
- feature 生命周期长时，合并成本高；
- 需要发布负责人维护发布单。

**适用**：

- 多特性、按版本/发布单交付；
- 有明确的发布协调角色；
- 不适合每天多次部署、每次只发一个提交的团队。

---

## 8. 对比表

| 模型 | 长期分支 | 发布单位 | 合并方向 | 主要成本 | 适合 |
|---|---|---|---|---|---|
| Git Flow | `main` + `develop` | release 分支 | feature→develop；release→main+develop；hotfix→main+develop | 两条长期分支；回合并多 | 固定版本、多版本、长周期 |
| GitHub Flow | `main` | main / tag | feature→main | 无冻结分支；依赖 CI | 持续部署、单版本 |
| GitLab Flow（环境） | `main` + 环境分支 | 环境分支 / tag | 只向下游 | 下游易变第二事实来源 | 环境隔离、按分支部署 |
| GitLab Flow（发布） | `main` | release 分支 + tag | main→release（cherry-pick） | cherry-pick 冲突 | 多版本维护 |
| Trunk-based | `trunk` | trunk / tag | 短分支→trunk | 依赖 CI/feature flag | 高频部署 |
| Release Flow | `main` | release 分支 + tag | main→release；release→main 回合并 | 回合并 | 定期发布 |
| AoneFlow | `master` | release 分支 + tag | feature→release→master | 发布单协调 | 多特性组合发布 |

---

## 9. `test` / `dev` / `main` 三分支评估

### 9.1 它像什么

- `dev` 像 Git Flow 的 `develop`：长期集成分支；
- `test` 像 GitLab Flow 的 environment branch，又像 Git Flow 的 release branch；
- `main` 像 trunk。

它不是任何一个模型的完整实现，而是把“环境分支”和“发布候选”两个角色压在同一条 `test` 上。

### 9.2 角色冲突

| 角色 | 生命周期 | 合并方向 | 谁写入 | 结束后 |
|---|---|---|---|---|
| 环境分支 | 长期/可丢弃 | 单向，上游→环境 | 只读上游 | 可重置 |
| 发布候选 | 短命 | 发布前可回合并 main | 只收修复 | 删除，保留 tag |

一个永久 `test` 同时要求“长期存在”和“发布后删除”，“单向只读”和“回合并 main”，规则必然互相打架。

### 9.3 失败模式

1. **测试物≠发布物**：QA 验 `test` HEAD；合到 `main` 产生新 commit；生产部署的不是被验 commit。
2. **两个事实来源**：feature 进 `dev`，hotfix 进 `main`；两条线分叉。
3. **回填漏项**：hotfix 要回填 `test`、`dev`；漏一个，下个版本回归。
4. **发布批量化**：`dev` 攒一批 → `test` 测一批 → `main` 发一批；单次变更大。
5. **分支堆积**：`test` 长期接收多个 feature，成为无法清理的暂存区。
6. **保护成本**：三条长期分支三套规则、三套 CI、三套合并方向说明。

### 9.4 什么条件下可以保留

- 单产品、单版本；
- 有独立 QA 阶段；
- 部署平台只能按分支部署；
- 发布频率低；
- 有发布负责人；
- 能执行单向流 + 每次重置 `test`；
- 能接受额外合并/回填成本。

即使满足，`test` 也应该是短命发布候选；长期 `test` 只作为环境分支时，必须单向、可丢弃、不合回 `main`。

### 9.5 最小修正

1. 先声明 `test` 是环境分支还是发布候选；不要兼做两者。
2. 环境分支：只读上游；每次发布 reset/重建；不合回 `main`。
3. 发布候选：从冻结点切；只收修复；发布前回合并 `main`；发布后删除。
4. `dev` 只作为下游集成队列：feature PR 合 `main`，不整体合 `dev`→`main`。
5. `main` 只接受 fast-forward 或被验 commit 的合并；不能 fast-forward 就重跑验收。
6. hotfix 从生产 tag 拉；打 patch tag；cherry-pick 回填。
7. 任一条件做不到，删除 `test`，改用 rc tag / 短命 release。

---

## 10. 决策树

```text
发布节奏？
├── 每天多次 / 持续部署
│   ├── 单版本 → GitHub Flow / trunk-based：main + 短分支 + tag
│   └── 多版本 → main + release/x.y 维护分支
├── 每周 / 每月
│   ├── 需要冻结验收 → Release Flow：main + 短命 release/x.y + tag
│   └── 不需要冻结 → GitHub Flow + rc tag
└── 固定版本 / 长周期
    ├── 单版本 → Release Flow
    └── 多版本 → Git Flow 或 Release Flow + 维护分支

环境能否按 tag/commit 部署？
├── 能 → 环境按 tag/commit；不要环境分支
└── 不能 → 短命 release/x.y 作为部署适配层；发布后删除

是否多特性按发布单组合？
├── 是 → AoneFlow 风格的临时 release
└── 否 → 上面的模型
```

---

## 11. 常见误读

- **“Git Flow 最规范”**：它规范，但代价是两条长期分支和多次回合并；持续交付团队往往不需要。
- **“环境分支就是环境”**：环境是部署目标；分支只是代码状态。环境分支只有在平台只能按分支部署时才是必要的适配层。
- **“tag 只是标记，不能部署”**：多数平台可以按 tag/commit 部署；若不能，用短命 release 分支指向 tag。
- **“多一条分支多一层保险”**：多一条长期分支多一个事实来源和回填路径；保险来自 CI、保护和可回滚，不来自分支数量。
- **“测试分支测过就等于 main 没问题”**：合并会改变 commit；必须保证测试物就是发布物。
