# skills 模块

> 最后更新：2026-11-29；已在 macOS arm64 验证用户级/项目级安装、安装记录、一键同步、卸载、层级校验与候选流程；Linux x86_64 使用同一套 bash/POSIX 路径逻辑
> 仓库内路径：`skills/`

## 作用与范围

本模块管理开发时使用的 agent skills，支持两种安装范围，均采用符号链接指向本仓库：

```text
用户级（默认）  ${DSH_AGENTS_HOME:-~/.agents}/skills/<skill-name>/SKILL.md
项目级          <项目根>/.agents/skills/<skill-name>/SKILL.md
```

| 范围 | 目标目录 | 生效范围 | 选用场景 |
|---|---|---|---|
| 用户级（默认） | `${DSH_AGENTS_HOME:-~/.agents}/skills` | 当前用户的所有项目 | 个人长期使用，一套 skill 跨项目共享 |
| 项目级 | `<项目根>/.agents/skills` | 仅该项目 | 只给某个项目启用，或在项目内覆盖用户级同名 skill |

两种范围可同时存在；同名 skill 以项目级为准（DSH 的扫描顺序见下文）。

每次安装成功（非 dry-run）都会把安装根写入 `.state/skills-installs.tsv`。之后只要这份记录还在
（同一份仓库，或 `SKILLS_STATE_FILE` 指向固定位置），无论是新增/删除/重命名 skill、目标目录
被清理，还是仓库搬家，运行 `./skills/sync.sh` 就能把所有已记录目标重新对齐到仓库当前内容。

当前包含以下 skill：

| Skill | 层级 | 适用范围 | 说明 |
|---|---|---|---|
| `dev-mode` | 总纲 | 所有开发任务 | 以 Unix 设计哲学九条为判断骨架：设计依据、规则层级、冲突裁决、核心循环、硬约束、项目适配、skill 编写约束 |
| `pragmatic-dev-discipline` | 从属 | 跨项目 | 总纲的通用执行手册：建模、TDD、重构、验证、提交纪律 |
| `git-branching` | 从属 | 跨项目 | Git 分支模型选型、分支生命周期、保护、发布/tag/hotfix 回填与三分支迁移；默认 `main + 短命分支 + tag` |
| `agent-trust-engineering` | 从属 | 跨项目 | 环境信任工程：信任倒金字塔、确定性检查、运行时/形式化验证、自动化前提 |
| `edge-ai-dev-mode` | 从属 | 边缘 AI 领域 | 推理链路、数据形状、规则单元、现场测试与部署 |
| `beautiful-rust` | 从属 | Rust 项目 | Rust 惯用法、评审与移植；打包 BeautifulRust v1.6.0 的指南与 clippy 配置 |
| `rust-anything` | 从属 | Rust 移植任务 | 逐单元移植到 Rust：录制原始行为、diff/gate 证明等价；打包 rust-anything v5.0.1 工作流 |

总纲是唯一的上位规则：后续新增或调整的 skill 都从属于 `dev-mode`，冲突时以总纲为准。
总纲正文见 [`dev-mode/SKILL.md`](dev-mode/SKILL.md)，新增 skill 的模板与检查表见
[`dev-mode/references/SKILL_AUTHORING.md`](dev-mode/references/SKILL_AUTHORING.md)。

总纲以 Mike Gancarz《Unix 设计哲学》九条为判断骨架，逐条转译为可检查的开发规则，
并补充原则之间的冲突裁决。九条的原文短名、工程规则、反例、常见误读与不适用场景见
[`dev-mode/references/UNIX_PHILOSOPHY.md`](dev-mode/references/UNIX_PHILOSOPHY.md)。
原则是取舍启发式，不替代正确性、安全与验证；与用户指令或项目规则冲突时，按上面的层级裁决。

### 规则优先级

以 [`dev-mode` §3](dev-mode/SKILL.md) 为准：用户当前明确指令 > 项目规则 > 本总纲 > 具体 skill。
项目规则与 skill 冲突时，以项目规则为准；从属 skill 与总纲冲突时，以总纲为准。

## 前置条件

- macOS 或 Linux；
- 一个会读取 `~/.agents/skills`（用户级）或 `<项目>/.agents/skills`（项目级）的 agent（DSH 默认支持两者）；
- 无额外命令依赖。

## 快速开始

```bash
./install.sh skills                          # 安装到用户级（默认）
./install.sh verify skills                   # 验证用户级
./install.sh sync skills                     # 同步所有已记录的安装位置

# 根调度器不透传模块参数；项目级用环境变量选择
SKILLS_SCOPE=project SKILLS_PROJECT_DIR=~/work/app ./install.sh skills
SKILLS_SCOPE=project SKILLS_PROJECT_DIR=~/work/app ./install.sh verify skills
```

等价地直接运行模块脚本（可精确控制项目路径）：

```bash
./skills/install.sh                          # 用户级：~/.agents/skills
./skills/install.sh --project ~/work/app     # 项目级：~/work/app/.agents/skills
./skills/install.sh --project                # 项目级：当前目录（$PWD）

./skills/verify.sh                           # 验证用户级
./skills/verify.sh --project ~/work/app      # 验证项目级

./skills/sync.sh                             # 同步所有已记录目标
./skills/sync.sh --list                      # 查看安装记录
./skills/sync.sh --pull                      # 先 git pull --ff-only，再同步

./skills/uninstall.sh --yes                  # 卸载用户级
./skills/uninstall.sh --project ~/work/app --yes   # 卸载项目级
```

项目级安装要求目标目录已存在（脚本不创建项目本身），且仓库路径保持稳定——链接指向本仓库。

## 配置说明

| 变量 / 参数 | 作用 | 默认 |
|---|---|---|
| `--user` | 选择用户级安装根 | 默认 |
| `--project [DIR]` | 选择项目级安装根 `DIR/.agents/skills` | `DIR=$PWD` |
| `SKILLS_SCOPE` | 等价于 `--user` / `--project`（供根调度器使用） | `user` |
| `SKILLS_PROJECT_DIR` | 项目级安装的项目根 | `$PWD` |
| `DSH_AGENTS_HOME` | agent 共享配置根（决定用户级目标） | `$HOME/.agents` |
| `SKILLS_TARGET` | 直接指定 skills 安装根 | 按范围推导 |
| `--target DIR` | 本次安装/验证/卸载的目标根（优先级最高） | 按范围推导 |
| `SKILLS_STATE_FILE` | 安装记录文件 | `<仓库>/.state/skills-installs.tsv` |
| `--force` | 目标已存在时先备份再替换 | 关闭 |

目标路径优先级：`--target` > `SKILLS_TARGET` > 范围推导（项目级用 `--project`/`SKILLS_PROJECT_DIR`，用户级用 `DSH_AGENTS_HOME`）。
`--user` 与 `--project` 同时出现时，后出现者生效。

安装采用**符号链接**，仓库是唯一事实来源；修改仓库里的 `SKILL.md` 后无需重新安装，新会话即可读到。

## 安装记录与一键同步

安装成功（非 dry-run）后，`install.sh` 会把一条记录写入
`<仓库>/.state/skills-installs.tsv`；该文件已被 `.gitignore` 忽略，只属于本机，不要提交。
记录字段：

```text
installed_at  scope  project  target  source
```

`--target` 安装也会记录；同一 `target` 只保留最新一条。卸载成功后会删除对应记录；
目标目录已经不存在时，`uninstall.sh` 也会清掉残留记录。

`sync.sh` 读取所有记录，对每个目标：

1. 补齐仓库中新增 skill 的链接；
2. 删除指向本模块、但对应 skill 已删除或改名的失效链接；
3. 保留指向其他来源的链接和真实目录；有冲突时报告失败，加 `--force` 才备份替换；
4. 运行 `verify.sh --target`，成功后刷新记录的同步时间。

```bash
./skills/sync.sh                 # 同步全部已记录目标
./skills/sync.sh --list          # 查看记录（scope / project / 时间 / target）
./skills/sync.sh --dry-run       # 只打印将做什么
./skills/sync.sh --pull          # 先 git pull --ff-only，再同步（一键更新到远端最新）
./skills/sync.sh --force         # 目标被外部链接/真实目录占用时，备份后重建

./install.sh sync skills         # 经根调度器的等价入口
```

因为安装是符号链接，**修改已有 `SKILL.md` 内容不需要 sync**；sync 用于新增/删除/重命名
skill、目标目录被清理、同一记录文件下恢复，或仓库搬家后重建链接。仓库搬家后旧链接仍指向旧路径，
直接 `sync` 会报“指向别处”，用 `./skills/sync.sh --force` 备份后重建。

记录文件默认在仓库内，换一份 clone 不会带着走；需要跨 clone 复用时可设
`SKILLS_STATE_FILE` 指向固定位置。`sync.sh` 不会自动删除记录里的目标，项目目录不存在时
只跳过并保留记录，方便项目恢复后再次同步。

## DSH 发现顺序

DSH 的本地 skill provider 按以下顺序扫描（前者优先）：

1. 项目 `.dsh/skills`
2. 项目 `.agents/skills`
3. `$DSH_HOME/skills`（默认 `~/.dsh/skills`）
4. `$DSH_AGENTS_HOME/skills`（默认 `~/.agents/skills`，用户级安装的目标）
5. bundled skills

同名 skill 以更高优先级为准。需要项目级覆盖时，使用项目级安装（`./skills/install.sh --project <项目>`），或把同名目录手动放到项目的 `.agents/skills/`。

项目级安装会在目标项目里创建 `.agents/skills/` 及指向本仓库的符号链接；如该项目是独立 git 仓库，按需把 `.agents/skills/` 加入其 `.gitignore`。

## 目录结构

```text
skills/
├── temp/         # 候选：立项 + 总结（gitignored）
├── dev/          # 候选：优化 + 个人习惯回顾（gitignored）
├── test/         # 候选：验证 + 确认摘要（gitignored）
├── scripts/      # 候选流程工具
├── agent-trust-engineering/
├── beautiful-rust/
├── dev-mode/
├── edge-ai-dev-mode/
├── git-branching/
├── pragmatic-dev-discipline/
├── rust-anything/
├── README.md
├── install.sh
├── lib-registry.sh
├── sync.sh
├── verify.sh
└── uninstall.sh
```

`temp`、`dev`、`test` 是三个同级目录，按需创建；正式 skill 只放 `skills/<name>/`。
定稿后候选默认归档到 `skills/test/.archive/`，只有 `--discard` 才删除。
安装记录在仓库根 `.state/skills-installs.tsv`（gitignored，按机器本地保存）。

## 日常使用

### 新增 skill

先做必要性判断，再走三阶段候选流程，不得直接创建 `skills/<name>/`：

1. 现有 skill 是否已覆盖？能更新现有 skill 解决的，不新增；
2. 是否跨项目复用、稳定、成体系？一次性的项目细节、排障记录、单条命令写进项目文档；
3. 是否只是把项目路径、命令、类别表或版本号搬进通用 skill？这些属于项目适配；
4. 不新增的替代方案是什么（更新现有 skill、并入项目文档/项目规则、放弃）？

把判断与理由写进 `00-intent.md` 的「必要性判断」，结论只选一项：**新增 skill** /
更新现有 skill / 并入项目文档 / 放弃。只有「新增 skill」才创建或推进候选；
`check-candidate.sh` 会在每个阶段校验该结论。

判断结果先交用户确认：用户明确批准后，把 `STATE.md` 的 `necessity_approval` 改为 `approved`；
确认前只写 `00-intent.md`，不填写 `10-summary.md`（创建候选时生成的只是占位模板）。
`check-candidate.sh` 在 summary 及之后
会要求该字段为 `approved`。

```text
skills/temp/<name>   必要性判断（00-intent.md）
        ↓ 用户确认；necessity_approval: approved
skills/temp/<name>   立项 + 总结
        ↓
skills/dev/<name>    优化 + 个人习惯回顾
        ↓
skills/test/<name>   验证 + 确认摘要
        ↓
用户明确批准
        ↓
skills/<name>/       定稿
```

命令：

```bash
./skills/scripts/new-skill.sh my-skill --dry-run   # 先看判断清单与计划
./skills/scripts/new-skill.sh my-skill
./skills/scripts/check-candidate.sh my-skill --stage intent
# 把 00-intent.md 的「必要性判断」交给用户；批准后把 STATE.md 的
# necessity_approval 改为 approved
./skills/scripts/check-candidate.sh my-skill --stage summary
./skills/scripts/advance-skill.sh my-skill dev

./skills/scripts/check-candidate.sh my-skill --stage habit-review
./skills/scripts/advance-skill.sh my-skill test

./skills/scripts/check-candidate.sh my-skill --stage awaiting-confirmation
# 把 50-confirmation.md 交给用户确认；未批准不得继续
```

用户明确批准后：

```bash
# 先把 STATE.md 改为 status: approved / approval: approved
./skills/scripts/promote-skill.sh my-skill --yes

# 默认归档到 skills/test/.archive/；需要显式删除时用 --discard
./skills/scripts/promote-skill.sh my-skill --yes --discard
# --keep-candidate 保留为归档兼容别名
```

`promote-skill.sh` 默认定稿后归档 `skills/test/<name>/` 到
`skills/test/.archive/<name>-<timestamp>/`；`--discard` 才删除候选，`--keep-candidate`
是归档的兼容别名。

各阶段产物与检查点见
[`dev-mode/references/SKILL_AUTHORING.md`](dev-mode/references/SKILL_AUTHORING.md)。核心规则：

- `temp`：`00-intent.md`（含必要性判断，需用户确认）、`10-summary.md`；
- `dev`：`draft/SKILL.md`、`20-optimize-notes.md`、`30-habit-review.md`；
- `test`：`40-test-report.md`、`50-confirmation.md`；
- `50-confirmation.md` 生成后**硬停**，等用户明确批准；
- 定稿默认归档候选；`--discard` 才删除；
- 未批准前不 promote、不安装、不提交。

### 调整 skill

- 候选流程只服务新增 skill；调整已有 skill 不创建候选；
- 小改（错别字/链接/措辞/章节补齐）：直接更新正式 skill，跑 `verify/check`；
- 结构改（职责、重命名、拆分、合并、重写）或改总纲：先写变更计划并获用户批准，再直接修改正式 skill，跑 `verify/check`；
- 被新 skill 取代：先写清替代关系，再删除旧 skill；
- 调整总纲或新增 skill 后，必须重跑层级校验。

## 更新、卸载与回滚

```bash
./skills/install.sh --force                          # 目标被占用时备份后重装
./skills/install.sh --project ~/work/app             # 项目级安装
./skills/verify.sh                                   # 验证链接、frontmatter 与总纲声明
./skills/verify.sh --project ~/work/app              # 验证项目级
./skills/sync.sh --pull                              # 拉取最新后同步所有已记录目标
./skills/sync.sh --list                              # 查看安装记录
./skills/uninstall.sh --dry-run                      # 预览将删除的链接
./skills/uninstall.sh --yes                          # 只删除指向本仓库的链接
./skills/uninstall.sh --project ~/work/app --yes     # 卸载项目级

# 经根调度器时只能用环境变量选项目级；它只处理用户级或指定的项目级
SKILLS_SCOPE=project SKILLS_PROJECT_DIR=~/work/app ./install.sh uninstall skills -y
```

卸载不会删除：

- 真实的 skill 目录或指向别处的符号链接；
- `~/.agents` 本身，或项目里的 `.agents` 目录（可能被其他工具共用）；
- 仓库中的 skill 源文件；
- 安装记录只删除当前 `target` 的一条，其他安装位置不受影响。

回滚：重新运行 `./skills/install.sh` 即可恢复链接；被 `--force` 替换的目标会保留为
`<name>.bak.<YYYYmmddTHHMMSS>`。

## 故障排查

| 现象 | 原因 | 处理 |
|---|---|---|
| agent 里看不到 skill | 目标不是 `~/.agents/skills` 或未重启会话 | `./skills/verify.sh`；确认 `DSH_AGENTS_HOME`；重启会话 |
| 项目级安装后看不到 skill | 未在项目内启动会话，或装到了别的项目 | `./skills/verify.sh --project <项目根>`；确认项目根下有 `.agents/skills` |
| 安装报“目标目录非空” | 已有同名真实目录 | 备份后删除，或用 `--force` 自动备份替换 |
| 安装报“目标已存在且指向别处” | 已有其他来源的链接 | 确认来源后用 `--force`，或先手工移除 |
| `sync.sh` 报“没有安装记录” | 还没装过，或 `.state/` 被清理/换了 clone | 重新 `./skills/install.sh`；跨 clone 用 `SKILLS_STATE_FILE` 指向固定记录 |
| `sync.sh` 报“指向别处” | 仓库搬家后旧链接仍指向旧路径，或目标被外部链接占用 | 确认后用 `./skills/sync.sh --force` 备份重建 |
| `sync.sh --pull` 失败 | 本地有未提交改动或分支已分叉 | 先提交/暂存改动，按提示合并或 rebase；也可先手动 `git pull` 再 `sync.sh` |
| `verify.sh` 报“未声明上位总纲” | 新 skill 没写 `dev-mode` | 在标题下补“上位总纲：`dev-mode`” |
| `verify.sh` 报 frontmatter | 缺 `name`/`description` 或名称不合法 | 按报错修 `SKILL.md` 顶部 |
| 候选无法推进，报必要性判断 | `00-intent.md` 未填或结论不是“新增 skill” | 补写判断；结论为更新/并入/放弃时删除候选，改走对应路径 |
| summary 起报 necessity_approval | 必要性判断还没交用户确认 | 把结果给用户看；批准后改 `STATE.md` 的 `necessity_approval: approved` |
| 项目内规则不生效 | 用户级 skill 被项目级同名 skill 覆盖 | 检查项目 `.agents/skills` / `.dsh/skills` |

## 安全注意事项

- 本模块只安装 Markdown/TOML 等静态资源与符号链接，不执行 skill 内的命令；
- 不要在 `SKILL.md` 或 reference 中写入 API key、token、私钥；
- skill 内容会进入模型上下文，敏感信息应放在本地未跟踪文件；
- `--force` 只备份目标本身，不备份目标指向的内容；
- `.state/skills-installs.tsv` 记录本机绝对路径，已在 `.gitignore` 中，不要提交；
- 第三方 skill 保留上游许可与来源记录（如 `beautiful-rust/LICENSE`、`rust-anything/LICENSE-*` 与各自的 `references/UPSTREAM.md`）。

## 变更记录

| 日期 | 变更 |
|---|---|
| 2026-11-29 | 新增安装位置记录与一键同步：`install.sh` 写入 `.state/skills-installs.tsv`，`uninstall.sh` 删除对应记录；新增 `sync.sh`（补齐/清理链接、冲突保护、同步后验证、`--list`/`--pull`/`--force`）与根调度器 `./install.sh sync skills` |
| 2026-11-29 | 新增 `git-branching`：分支模型选型（trunk-based / GitHub Flow / GitLab Flow / Git Flow / Release Flow / AoneFlow）、`test`/`dev`/`main` 评估、分支生命周期/保护、发布/tag/hotfix/回填、项目规范模板与迁移手册 |
| 2026-11-27 | 新增两种安装范围：`--user`（用户级 `~/.agents/skills`，默认）与 `--project [DIR]`（项目级 `DIR/.agents/skills`），并提供 `SKILLS_SCOPE`/`SKILLS_PROJECT_DIR` 供根调度器使用；`install/verify/uninstall` 行为一致 |
| 2026-11-27 | 明确候选流程只服务新增 skill，调整已有 skill 走“计划批准 + 直接修改”；`verify/check` 增加最终结构、行数与引用检查；补齐 edge-ai / pragmatic / rust-anything 章节，pragmatic 四节下沉 references；`promote` 默认改为归档并新增 `--discard` |
| 2026-11-27 | 总纲改为以 Mike Gancarz《Unix 设计哲学》九条为判断骨架：新增九条→工程规则映射、反例与冲突裁决，补充“原则偏离”适配项；新增 `references/UNIX_PHILOSOPHY.md`，子 skill、层级声明与安装路径不变 |
| 2026-11-26 | 新增 `rust-anything`：把上游 v5.0.1 的「录制原始行为 → 逐单元移植 → diff/gate 证明等价」流程固化为本地 skill；保留双许可、来源哈希与英文步骤原文 |
| 2026-11-24 | 新增 skill 前必须先做必要性判断并交用户确认：`00-intent.md` 增加判断段，`check-candidate.sh` 校验结论为“新增 skill”，`necessity_approval: approved` 后才能进入 summary；`new-skill.sh` 提示先行判断 |
| 2026-11-24 | `promote-skill.sh` 默认定稿后清理 `skills/test/<name>/`，不再保留中间文件；`--keep-candidate` 可显式归档 |
| 2026-11-24 | 新增 `beautiful-rust`：打包 BeautifulRust v1.6.0 的写/审/移植指南、6 份 digest 与 clippy 配置；保留 MIT 许可与来源哈希 |
| 2026-11-23 | 新增 `agent-trust-engineering`：信任倒金字塔、确定性检查、运行时/形式化验证与自动化前提；候选经 temp→dev→test 批准后定稿 |
| 2026-11-23 | 新增 `temp → dev → test` 三阶段候选流程、模板与 `new/check/advance/promote` 脚本；确认摘要后硬停，批准前不得定稿 |
| 2026-11-23 | 新增 `dev-mode` 总纲与 `SKILL_AUTHORING.md`；原项目专用 skill 抽象为通用 `edge-ai-dev-mode`；从属 skill 增加总纲声明与层级校验 |
| 2026-11-23 | 建立 `skills` 模块：统一 `<name>/SKILL.md` 布局，安装到 `~/.agents/skills`；新增 frontmatter/链接校验与写死路径检查 |
