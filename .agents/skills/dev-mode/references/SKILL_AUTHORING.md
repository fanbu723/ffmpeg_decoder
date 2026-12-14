# Skill 编写与新增流程

> 上位总纲：`../SKILL.md`（`dev-mode`）。本文件是**新增** skill 的完整流程与写作规范；
> 已有 skill 的调整走直接修改路径，见 §1.1。与总纲冲突时，以总纲为准。

---

## 1. 适用范围

必须先走完整候选流程：

- 新增一个 skill（含新增领域 skill）。

直接修改正式 skill（不创建候选）：

- 已有 skill 的错别字、链接、格式；
- 已有 skill 的章节补齐、措辞修订、职责补充；
- 已有 skill 的重命名、拆分、合并、结构性重写；
- 修改 skill 的适用范围、总纲声明；
- 修改总纲 `dev-mode` 自身。

结构性调整或总纲修改必须先写变更计划并交用户批准，再直接修改正式目录；改完仍要运行
`./skills/verify.sh` 与 `./check.sh`。

### 1.1 新增 vs 调整

| 情形 | 路径 | 产物 |
|---|---|---|
| 新增 skill | `temp → dev → test → promote` | 候选、确认摘要、审核包 |
| 调整已有 skill（小改） | 直接改 + `verify/check` | diff、审核包 |
| 调整已有 skill（结构） | 变更计划获批准 → 直接改 + `verify/check` | 计划、diff、审核包 |
| 修改总纲 `dev-mode` | 变更计划获批准 → 直接改 + `verify/check` | 计划、diff、审核包 |

候选流程只服务新增。`check-candidate.sh` 会拒绝“更新现有 skill”等结论；这不是缺陷，
而是要求你删除候选，直接修改正式 skill。

---

## 2. 三阶段目录

```text
skills/
├── temp/<name>/        # 立项 + 总结
├── dev/<name>/         # 优化 + 个人习惯回顾
├── test/<name>/        # 验证 + 确认摘要
└── <name>/             # 用户批准后定稿
```

- `temp`、`dev`、`test` 是三个同级目录，不是一条长路径；
- 三个目录默认被 `.gitignore` 忽略，候选不进入版本库；
- 候选目录整体移动，不拆散产物；
- 正式 skill 才进入 `skills/<name>/`；
- 未批准前不得安装、不得 promote、不得提交。

候选内容：

```text
<name>/
├── STATE.md
├── 00-intent.md
├── 10-summary.md
├── 20-optimize-notes.md
├── 30-habit-review.md
├── 40-test-report.md
├── 50-confirmation.md
├── draft/
│   ├── SKILL.md
│   └── references/
└── evidence/            # 可选
```

`STATE.md` 是阶段唯一事实来源：

```text
name: example-skill
location: temp | dev | test | archive
status: intent | summary | optimize | habit-review | test | awaiting-confirmation | approved | rejected | promoted
approval: pending | approved | rejected
created: YYYY-MM-DD
updated: YYYY-MM-DD
next: <下一步动作>
```

---

## 3. 状态机

本状态机只服务新增 skill；已有 skill 的调整不进入候选，按 §1.1 直接修改。

```text
temp: intent
        |
        | 用户确认必要性判断
        | STATE necessity_approval: approved
        v
      summary
        |
        | advance-skill.sh <name> dev
        v
dev:  optimize -> habit-review
        |
        | advance-skill.sh <name> test
        v
test: test -> awaiting-confirmation
        |
        | 用户明确批准
        v
      approved
        |
        | promote-skill.sh <name> --yes
        v
skills/<name>/  (promoted)
```

结论不是「新增 skill」时，不创建或推进候选：更新现有 skill、并入项目文档/项目规则，或放弃。

未经用户确认必要性判断（`necessity_approval: approved`）前，不填写 `10-summary.md`，也不进入后续阶段。

任何一步检查失败，停在当前阶段；不允许手工跳过。

---

## 4. 阶段 0：必要性判断与立项（temp）

### 4.1 先判断是否真的需要新 skill

| 情况 | 做法 |
|---|---|
| 现有 skill 稍加补充就能覆盖 | 更新现有 skill，不新增 |
| 知识跨项目复用、稳定、成体系 | 新增 skill |
| 单个项目的路径、命令、类别表、版本号 | 写进项目规则或适配文件 |
| 一次性的排障记录、临时脚本 | 写进任务记录或项目文档 |
| 两个 skill 职责重叠 | 合并，或明确“谁主谁辅” |

把判断与理由写进 `00-intent.md` 的「必要性判断」，结论只选一项：**新增 skill** /
更新现有 skill / 并入项目文档 / 放弃。选项文字固定，脚本按前缀识别，不要改写。

只有「新增 skill」才进入候选流程（创建或推进）。其他结论不进入 `skills/temp/<name>`：
「更新现有 skill」直接修改正式目录；「并入项目文档/项目规则」写文档；「放弃」结束。
如果已经创建了候选，删除该目录，不要继续推进。`check-candidate.sh` 会在每个阶段校验该结论，
非「新增 skill」直接失败。

### 4.2 创建候选并填写立项

```sh
./skills/scripts/new-skill.sh <name>
./skills/scripts/new-skill.sh <name> --dry-run   # 只看计划
```

填写 `00-intent.md`：

- 必要性判断（四个问题 + 唯一结论）；
- 问题与触发场景；
- 证据（重复踩坑、反复纠正、已有先例）；
- 目标读者；
- 与现有 skill 的关系；
- 明确不做什么。

检查：

```sh
./skills/scripts/check-candidate.sh <name> --stage intent
```

检查通过后**停下**：把 `00-intent.md` 的「必要性判断」原文交给用户看，等用户明确批准。
批准后把 `STATE.md` 的 `necessity_approval` 改为 `approved`；否决则改为 `rejected`。
确认前只写 `00-intent.md`，不要填写 `10-summary.md`（占位模板已生成），也不要推进候选。

---

## 5. 阶段 1：总结（temp）

填写 `10-summary.md`：

- 素材来源（对话、代码、文档、现场案例）；
- 观察到的重复模式；
- 事实 / 假设 / 未决问题；
- 建议范围与非目标；
- 是否继续。

要求：

- 事实与假设分开；
- 未决问题不能阻塞主线；
- 不把一次项目的特殊做法写成通用规则。

检查并推进：

```sh
./skills/scripts/check-candidate.sh <name> --stage summary
./skills/scripts/advance-skill.sh <name> dev
```

`summary` 阶段检查要求 `STATE.md` 的 `necessity_approval: approved`；仍为 `pending` 时先回到用户确认，不要继续。

---

## 6. 阶段 2：优化（dev）

在 `draft/SKILL.md` 中写最小可用版本，细节放 `draft/references/`。

必须：

- 通用化，不写项目名、用户名、绝对路径、版本号、测试基线；
- 声明“上位总纲：`dev-mode`”；
- 有“适用范围 / 不适用场景 / 项目适配 / 验证方式”；
- 一个决定只写一处；
- 能删就删，不复制其他 skill 的大段内容。

填写 `20-optimize-notes.md`：

- 初稿改了什么；
- 删掉了什么；
- 如何通用化；
- 取舍；
- 仍存疑的点。

检查：

```sh
./skills/scripts/check-candidate.sh <name> --stage optimize
```

---

## 7. 阶段 3：个人习惯回顾（dev）

填写 `30-habit-review.md`，逐项标记“符合 / 偏离 / 待确认”。

### 语言与语气

- 中文说明、英文标识符；
- 先结论后理由；
- 不写空话、不堆形容词；
- 术语首次出现有解释。

### 形式

- 短段落；
- 表格/清单优先；
- 示例必要且可执行；
- 篇幅没有明显超出需要。

### 工程习惯

- 最小 diff；
- 先定数据形状/失败语义；
- 根因优先，不拿 guard 盖问题；
- 能 dry-run 的先 dry-run；
- 实际跑过再声明通过。

### 安全习惯

- 不写死项目名、用户名、绝对路径；
- 不写密钥、token、私钥；
- 不自动提交；
- 破坏性操作有说明。

### 决策与审批习惯

- 用户拥有的选择先问；
- 代码事实自己查，不反复打断；
- 大改前给摘要；
- 批准后才定稿。

### 工具习惯

- macOS / Linux；
- bash 3.2 兼容：不用关联数组、`mapfile`、`sed -i`；
- 脚本支持 `--help` 与 `--dry-run`；
- 路径含空格时全部加引号。

无法从现有材料判断的偏好，最多集中问 3 个问题；记录“符合 / 偏离 / 待确认”，偏离必须写理由。

检查并推进：

```sh
./skills/scripts/check-candidate.sh <name> --stage habit-review
./skills/scripts/advance-skill.sh <name> test
```

---

## 8. 阶段 4：验证（test）

执行并记录：

```sh
./skills/scripts/check-candidate.sh <name> --stage test
./skills/verify.sh
./check.sh
```

临时目标安装：

```sh
tmp="$(mktemp -d)"
DSH_AGENTS_HOME="$tmp/agents" ./skills/install.sh
DSH_AGENTS_HOME="$tmp/agents" ./skills/verify.sh
DSH_AGENTS_HOME="$tmp/agents" ./skills/uninstall.sh --yes
```

确认：

- 候选没有被安装；
- 正式 skill 没有被污染；
- 临时目标中的链接与源目录一致。

填写 `40-test-report.md`：环境、命令、结果、FAIL/WARN、未覆盖项、剩余风险。

没有实际运行，不得写“通过”。

---

## 9. 阶段 5：生成确认摘要（test）

填写 `50-confirmation.md`，控制在一页内，必须包含：

- 提案名称、目标路径、一句话目的；
- 适用范围 / 不适用场景；
- 与现有 skill 的关系（新增、补充、替代）；
- 实际改动（文件清单 + 关键设计）；
- 个人习惯回顾结果（符合项、偏离项、待确认项）；
- 验证证据（命令与结果）；
- 风险、未决问题、明确不做的内容；
- 定稿后会移动哪些文件、更新哪些文档、是否安装；
- 决策选项：**批准 / 修改后重审 / 否决**。

将 `STATE.md` 置为：

```text
status: awaiting-confirmation
approval: pending
next: 等待用户确认 50-confirmation.md
```

检查：

```sh
./skills/scripts/check-candidate.sh <name> --stage awaiting-confirmation
```

### 硬停

- 用户没有明确说“批准 / 可以 / 定稿”之前，不执行 promote；
- 用户沉默、只回复“继续”但未针对摘要确认，视为未批准；
- 用户要求修改，回到优化/验证阶段，重新生成摘要，不沿用旧批准；
- 确认摘要仍有未决问题时，不得进入 `approved`。

---

## 10. 阶段 6：定稿（promote）

用户明确批准后，把 `STATE.md` 改为：

```text
status: approved
approval: approved
next: 定稿
```

执行：

```sh
./skills/scripts/promote-skill.sh <name> --yes                  # 默认归档候选
./skills/scripts/promote-skill.sh <name> --yes --discard        # 显式删除候选
./skills/scripts/promote-skill.sh <name> --yes --keep-candidate # 归档（兼容别名）
./skills/scripts/promote-skill.sh <name> --dry-run              # 只看计划
```

脚本会：

- 要求候选位于 `skills/test/<name>`；
- 要求 `status: approved` 且 `approval: approved`；
- 再跑一次最终检查；
- 拒绝覆盖已存在的 `skills/<name>`；
- 把 `draft/` 移到 `skills/<name>/`；
- 默认定稿后归档到 `skills/test/.archive/<name>-<timestamp>/`；
- 加 `--discard` 时才删除 `skills/test/<name>/`；
- 打印仍需手工完成的文档清单。

定稿后手工完成：

1. 更新 `skills/README.md` 的 skill 表；
2. 更新根 `README.md` 变更记录；
3. 运行 `./skills/verify.sh` 与 `./check.sh`；
4. 按需运行 `./install.sh skills`；
5. 确认 `skills/test/.archive/` 有本次候选（或使用 `--discard` 后无残留）；
6. 不自动 commit。

---

## 11. 观察、迭代、废弃

- 使用 2–3 次后回看：是否被触发、是否太长、是否有歧义；
- 小修直接改正式 skill，但仍跑 `verify/check`；
- 结构性调整先写变更计划并获用户批准，再直接修改正式 skill；不建候选；
- 被替代时，先在新 skill 写明替代关系，再删除旧 skill；
- 不允许两个 skill 同时自称权威来源；
- 迭代记录写进模块 README 变更记录，不写进 skill 正文。

---

## 12. 脚本

| 脚本 | 作用 |
|---|---|
| `skills/scripts/new-skill.sh <name> [--dry-run]` | 创建 `skills/temp/<name>` 与模板 |
| `skills/scripts/check-candidate.sh <name> [--stage STAGE]` | 检查候选阶段产物、frontmatter、总纲声明、引用 |
| `skills/scripts/advance-skill.sh <name> <dev\|test> [--dry-run]` | 校验并移动候选到下一阶段 |
| `skills/scripts/promote-skill.sh <name> --yes [--discard\|--keep-candidate] [--dry-run]` | 批准后定稿；默认归档候选，`--discard` 删除，`--keep-candidate` 为归档兼容别名 |

阶段：

```text
intent | summary | optimize | habit-review | test | awaiting-confirmation | approved
```

失败语义：

- 用法/参数错误：64；
- 找不到候选：2；
- 校验失败：3；
- 目标冲突/拒绝覆盖：4。

---

## 13. 静态写作规范

### 目录与命名

```text
skills/<skill-name>/
├── SKILL.md
└── references/          # 可选
```

- 目录名与 frontmatter 的 `name` 必须一致；
- 只允许小写字母、数字、连字符：`^[a-z0-9]+(-[a-z0-9]+)*$`；
- 不能使用流程保留名 `temp`、`dev`、`test`；
- 名字表达职责，不带项目名、团队名或年份。

### SKILL.md 必备结构

```markdown
---
name: example-skill
description: '一句话说明何时使用；包含触发场景与边界。'
---

# example-skill

> 上位总纲：`dev-mode`。本 skill 与总纲冲突时，以总纲为准。

## 适用范围
## 不适用场景
## 核心模型 / 流程
## 项目适配
## 验证方式
## 检查表
```

新增候选使用上面的固定标题；已有 skill 的最终校验按标题语义匹配，允许
`## 1. 适用范围` 这类编号前缀。`dev-mode` 作为总纲豁免通用章节检查。

### 内容约束

必须：

- 先给结论，再给理由；
- 一个决定只写一处；
- 用具体、可检查的动词；
- 领域术语首次出现时解释；
- 涉及安全、权限、不可逆操作时写清影响面。

禁止：

- 写死项目名、用户名、绝对路径、域名、IP、密钥；
- 写死测试数量、版本号、提交 hash（明确的历史示例除外，并标注易变）；
- 大段复制其他 skill 的内容；
- 注释掉的代码、过期命令、无法执行的伪代码；
- 把“临时方案”写成默认做法。

### 篇幅与拆分

- 单个 `SKILL.md` 建议 ≤ 300 行；
- 细节放 `references/`，正文用相对路径引用；
- 一个 skill 超过 3 个互不相关的主题，拆成多个；
- 拆分后由主 skill 说明关系。

### 项目适配

通用 skill 不替项目做决定。需要项目值时，用表格留空：

```markdown
## 项目适配

| 项 | 本项目填写 |
|---|---|
| 入口/分层 | <填写> |
| 数据形状 | <填写> |
| 配置来源 | <填写> |
| 验证命令 | <填写> |
| 文档位置 | <填写> |
| 部署环境 | <填写> |
```

项目适配信息放在项目规则、`AGENTS.md` 或任务记录中，不写回通用 skill。

---

## 14. 验证清单

```sh
./skills/scripts/check-candidate.sh <name> --stage <当前阶段>
./skills/verify.sh
./check.sh
```

人工确认：

- [ ] `00-intent.md` 的「必要性判断」已填写，结论为「新增 skill」
- [ ] 必要性判断结果已经用户确认（`STATE.md` 的 `necessity_approval: approved`）
- [ ] 结论非新增时没有创建或推进候选
- [ ] 调整已有 skill 时没有误建候选，且已跑 `verify/check`
- [ ] frontmatter 的 `name` 与目录名一致
- [ ] 声明 `dev-mode` 为上位总纲
- [ ] 有“适用范围”和“不适用场景”
- [ ] 有“项目适配”和“验证方式”
- [ ] 没有项目名、用户名、绝对路径、密钥
- [ ] 引用的 `references/` 文件都存在
- [ ] 验证命令真实可执行，或已说明无法执行的原因
- [ ] 与现有 skill 没有无法解释的重叠
- [ ] 总纲、模块 README、根 README 已同步
- [ ] 未经用户明确批准，没有 promote/install/commit
