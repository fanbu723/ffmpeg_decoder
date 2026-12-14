# 分支操作手册

> 上位 skill：`../SKILL.md`（`git-branching`）。本文件给可执行命令与清单，不重复模型选型。

## 1. 日常命令

### 1.1 同步与建分支

```bash
git switch main
git pull --ff-only
git switch -c feat/123-short-topic
```

- 分支名小写 kebab-case；`/` 后写主题；带工单号时放在主题前。
- 从 `main` 切，不从别人的 work 分支切。

### 1.2 提交前整理

```bash
git fetch origin
git rebase origin/main
git status --short
git diff --stat
```

- rebase 只用于自己的 work 分支；不要 rebase 已共享的长期分支。
- 冲突在 work 分支内解决；不把冲突带进 `main`。

### 1.3 推送与 PR

```bash
git push -u origin feat/123-short-topic
```

PR 描述至少写：

- 为什么改（问题/目标）；
- 改了什么（范围/不做什么）；
- 怎么验证（命令/结果/风险）；
- 回滚方式（如适用）。

### 1.4 合并与清理

```bash
# 平台 squash merge 后
git switch main
git pull --ff-only
git branch -d feat/123-short-topic
git push origin --delete feat/123-short-topic
```

- 合并后删除 work 分支；保留 PR 记录。
- 不用 `git branch -D` 删除未合并分支，除非确认放弃。

### 1.5 打 tag

```bash
git switch main
git pull --ff-only
git tag -a vX.Y.Z -m "release vX.Y.Z: <summary>"
git push origin vX.Y.Z
```

- 用 annotated tag；tag 一旦推送不移动。
- 发布前确认 tag 指向的 commit 就是验收过的 commit。
- 预发布用 `vX.Y.Z-rc.N`；正式发布用 `vX.Y.Z`。

### 1.6 hotfix

```bash
git fetch --tags
git switch -c hotfix/456-short-topic vX.Y.Z
# 修复 + 回归测试
git commit -m "fix: <summary>"
git push -u origin hotfix/456-short-topic
# PR 到 main；合并后：
git switch main
git pull --ff-only
git tag -a vX.Y.Z+1 -m "hotfix vX.Y.Z+1: <summary>"
git push origin vX.Y.Z+1
```

回填：

```bash
git switch release/x.y
git cherry-pick <fix-commit>
git push origin release/x.y
```

- 回填用 cherry-pick；不要把整条 `main` 合进维护分支。
- cherry-pick 可能冲突：解决后跑该分支测试，确认内容与生产修复一致。
- cherry-pick 会生成新 commit；不要用 `merge-base --is-ancestor` 证明回填，改查 cherry-pick 记录与内容。
- 回填后跑该分支的测试；记录回填 commit/tag。

---

## 2. 发布 checklist

- [ ] `main` CI 绿；没有已知阻塞缺陷。
- [ ] 从 `main` 切 release 或打 `vX.Y.Z-rc.N`。
- [ ] 部署 test；QA 按验收清单测试。
- [ ] 验收的是 tag/commit，不是“最新分支”。
- [ ] 有 bug：回 `main` 修，重打 rc；或修 release 后回合并 `main`。
- [ ] 最后一个 rc 通过；在同一个 commit 打 `vX.Y.Z`。
- [ ] 部署 prod；记录 tag、commit、部署人、时间。
- [ ] 冒烟测试通过；监控无异常。
- [ ] 更新 release notes / changelog。
- [ ] 删除临时 release 分支；保留 tag。
- [ ] 通知相关方。

---

## 3. hotfix checklist

- [ ] 确认问题影响面和严重级别。
- [ ] 从**生产 tag** 拉 hotfix 分支。
- [ ] 最小修复；不夹带重构/新功能。
- [ ] 补回归测试；本地/CI 通过。
- [ ] PR 到 `main`；审批/CI 完成。
- [ ] 打 patch tag；部署 prod；验证。
- [ ] 回填受支持的 release 分支；若先修维护分支，再回填 `main`；记录 commit/tag。
- [ ] 记录根因、时间线、回归用例。
- [ ] 如绕过保护，补记录并复审。

---

## 4. 回滚 checklist

- [ ] 确认回滚点：上一个稳定 tag/commit。
- [ ] 评估数据/配置兼容性；代码回滚不等于数据回滚。
- [ ] 重新部署上一个稳定 tag。
- [ ] 冒烟测试；监控关键指标。
- [ ] 记录事件、影响面、回滚原因。
- [ ] 修复走 hotfix；不要移动已发布 tag。
- [ ] 复盘并补测试/监控。

---

## 5. 从 test/dev/main 迁移

### 5.1 准备

1. 冻结合并窗口；通知团队。
2. 给当前生产 commit 打 tag（如 `vX.Y.Z`）。
3. 确认 `main` 指向生产 commit；若没有 `main`，从生产 commit 建。
4. 导出当前 `dev`/`test` 上未合并的 work 分支清单。

### 5.2 迁移

1. 未合并 feature 逐个 rebase 到 `main`，开 PR；不再合入 `dev`。
2. 停止向 `test` 合并；`test` 环境改为部署 `vX.Y.Z-rc.N`。
3. 若平台只能按分支部署：建短命 `release/current` 指向 rc commit；每次发布重置；发布后删除。
4. 更新 CI：
   - PR 跑测试/静态检查；
   - `main` 跑集成/构建；
   - tag 触发发布；
   - 删除 `dev`/`test` 的自动部署规则。
5. 更新保护规则：
   - `main`：禁直推、必需检查、禁 force push；
   - `release/*`：禁直推、发布负责人；
   - tag：保护、禁止移动。
6. 旧 `dev`/`test` 设为只读；保留一个发布周期。
7. 观察一个周期后归档/删除旧分支；保留 tag 和历史。

### 5.3 迁移验收

- [ ] 生产部署能追溯到 tag/commit。
- [ ] QA 验的 commit 就是生产部署的 commit。
- [ ] hotfix 有回填路径，且演练过一次。
- [ ] 没有新的提交进入旧 `dev`/`test`。
- [ ] CI 不再依赖三条长期分支。
- [ ] 团队知道新流程和例外申请方式。

---

## 6. 审计命令

### 6.1 分支清单与年龄

```bash
git for-each-ref --sort=-committerdate \
  --format='%(refname:short) %(committerdate:short) %(authorname)' refs/heads
```

### 6.2 已合并分支

```bash
git branch --merged main
git branch -r --merged origin/main
```

### 6.3 未合并分支

```bash
git branch --no-merged main
```

### 6.4 tag 清单

```bash
git tag --sort=-creatordate
git for-each-ref --sort=-creatordate \
  --format='%(refname:short) %(objecttype) %(taggername) %(subject)' refs/tags
```

### 6.5 tag 是否在 main 上

```bash
git merge-base --is-ancestor vX.Y.Z main && echo "on main" || echo "not on main"
```

- 发布 tag 应在 `main` 历史中；若不在，说明发布分支未回合并，需补记录/回填。
- 维护分支的 tag 可以不在 `main` 上，但必须在维护分支上，且有回填记录。

### 6.6 两个 tag 之间的提交

```bash
git log --oneline vX.Y.Z..vX.Y.(Z+1)
```

### 6.7 检查 hotfix 是否回填

```bash
git log --oneline --grep='<hotfix-summary>' main
git log --oneline --grep='<hotfix-summary>' release/x.y
```

没有自动方法能证明“每个 hotfix 都回填”；用发布记录 + cherry-pick 记录人工核对。

---

## 7. 复盘指标

| 指标 | 怎么取 | 关注点 |
|---|---|---|
| 分支年龄 | `git for-each-ref` 的 committerdate | 是否有 >14 天的 work 分支 |
| 已合并未删分支 | `git branch --merged main` | 清理是否及时 |
| 发布频率 | tag 时间序列 | 是否批量发布 |
| 变更失败率 | 回滚/热修次数 ÷ 发布次数 | 发布质量 |
| 回滚耗时 | 事件记录 | 回滚是否可执行 |
| hotfix 回填率 | 发布记录 | 是否有漏回填 |
| PR 大小 | 平台统计 | 是否长期大 PR |

指标用于复盘，不用于排名；异常值先看流程，再看个人。

---

## 8. 平台概念映射

不同平台名称不同，规则不变：

| 概念 | 作用 | 检查点 |
|---|---|---|
| 保护分支 / protected branch | 禁止直推、强制 PR、强制 CI | `main`、`release/*` 是否开启 |
| 必需检查 / required checks | 合并前必须通过的 CI | 是否包含测试、构建、静态检查 |
| 合并队列 / merge queue | 在合并结果上跑 CI | 是否可用；不可用则手动 rebase 后重跑 |
| tag 保护 / protected tag | 限制谁能创建/删除 tag | 发布 tag 是否只允许发布负责人 |
| 环境 / environment | 部署目标与审批 | test/prod 是否有审批与记录 |
| 审计日志 / audit log | 谁改了什么 | 例外与绕过是否有记录 |

平台不支持的能力，用人工门禁 + 记录补；不要假装有保护。

---

## 9. 故障排查

| 现象 | 可能原因 | 处理 |
|---|---|---|
| 合并后 CI 红，PR 是绿的 | CI 没跑在合并结果上 | 用 merge queue；或合并后对 `main` 重跑 |
| 生产缺一个 hotfix | 只修了 release，没回填 `main` | 立即 cherry-pick 到 `main`；补记录 |
| 下个版本回归 | hotfix 没回填下游 | 补回填；加回归测试 |
| tag 指向的 commit 不是验收的 | 验收后 main 又合了东西 | 重新验收合并后的 commit；或从验收 commit 发布 |
| 分支越合越乱 | 长期分支 + 双向合并 | 改单向流；重置下游；必要时迁移到 tag 流程 |
| 发布无法回滚 | 没有稳定 tag/构建 | 先补 tag/构建；回滚演练 |
| 旧分支删不掉 | 有未合并提交 | 确认是否需要；需要则开 PR；不需要则记录后删除 |
