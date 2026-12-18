---
name: decoder-log-analysis
description: '分析视频解码链路的结构化诊断日志（JSONL，summary/frame 记录），定位延迟、卡顿、吞吐与背压根因。触发于拿到 SOPHON_DEC_LOG 等输出的日志文件做性能诊断；不适用于普通文本日志检索、日志采集实现或没有诊断字段的日志。'
---

# decoder-log-analysis

> 上位总纲：`dev-mode`。本 skill 与总纲冲突时，以总纲为准。

## 适用范围

- 输入为逐行 JSON 对象的解码/取帧诊断日志（JSONL），包含周期汇总记录 `kind=summary`，可选逐帧记录 `kind=frame`；
- 诊断目标：端到端延迟、卡顿、吞吐不足、丢帧、背压、重连、软解回退、转换/消费端瓶颈；
- 支持单文件内多进程/多实例交错写入；
- 典型触发：拿到 `SOPHON_DEC_LOG=summary|frames` 生成的文件后，需要给出有证据的根因判断与下一步。

## 不适用场景

- 普通应用 stderr 文本日志、无统计字段的业务日志；
- 配置或实现日志采集（去对应项目代码与文档）；
- 没有采样配置、流帧率、GOP、设备基线时，给出绝对性能结论；
- 仅有本日志却要求证明摄像头/编码器到应用前的延迟（只能列为假设并给补测方法）。

## 核心模型与流程

### 1. 日志模型

| 记录 | 含义 | 主要用途 |
|---|---|---|
| `kind=summary` | 固定周期窗口汇总 | 吞吐、延迟分布、漂移、背压、资源利用率 |
| `kind=frame` | 单帧明细（可能按 N 帧采样，慢帧可强制记录） | 慢帧时间线、单帧因果链 |

分析前先确认口径：

- **会话身份**：`pid`、`inst`（实例号）、`epoch`（流重置/重连递增）、`src`、`decoder`、`hw`、`decode_mode`、`target_fps`。不同 `(pid, inst)` 不混算；`epoch` 变化拆段。
- **单位与哨兵**：耗时与时间为毫秒（字段名含 `_s` 的除外）；`-1`、`null` 表示不适用或本窗口无样本，不是 0。
- **统计对象**：`{n, avg, p50, p95, p99, min, max}`；字段整体为 `null` 表示该窗口无样本。
- **采样**：`frame` 记录可能被采样，不能用其行数推算真实解码帧数或 fps；以 `summary` 的 fps/计数为准。
- **共享文件**：多实例可能交错追加，先按身份分组再按时间排序；`summary` 可能没有 `epoch` 字段，用时间断档与重连计数辅助分段。

### 2. 分析步骤

1. **校验与清点**
   - 逐行解析 JSON，统计坏行并列出；忽略空行。
   - 按 `(pid, inst)` 分组，必要时按 `epoch`/时间断档拆段；记录每段时间范围、summary/frame 条数、上下文（`src`、`decoder`、`hw`、`decode_mode`、`target_fps`、`live`）。
   - 确认日志模式、汇总周期、采样步长与慢帧阈值。

2. **硬条件检查**
   - `hw=false` → 已回退软解，先核对 `decoder` 与平台能力；
   - `reconnect`/`reconnect_total` 增长 → 源端或网络重连；
   - `epoch` 跳变、长时间断档 → 分段分析，不跨段比较趋势；
   - `decode_mode=2`（稀疏）→ 预期存在 GOP 周期延迟，不按全解口径判定。

3. **趋势与分布**
   - 至少用 2~3 个连续 summary 窗口；同时看中位数与尾部（p95/p99），不要只凭单个 avg。
   - 实时流：看 `dec_drift_ms`/`pkt_drift_ms` 是否持续增长、`decoded_media_rate` 是否持续低于 1；绝对偏移值本身无意义。
   - 吞吐：`pkt_fps`、`decoded_fps` 对比源帧率；`published_fps`/`saved_fps` 对比业务目标。
   - 挤压：`inflight`/`inflight_max` 是否高于本项目正常水平；`send_eagain`、`send_to_recv_ms` 是否增长。
   - 各阶段：`demux_wait_ms`、`pkt_iat_ms`、`pkt_gap`、`decode_call_ms`、`loop_ms`、转换/编码/落盘耗时、`local_e2e_ms`、`slot_age_ms`、`consumer_wait_ms`、`cpu_pct`、硬件利用率（如 `vpu[].inst/long`）。
   - 丢弃与限速：`pts_map_miss`、`sparse_dropped`、`pacing_skip`、`pacing_late_reset`、`key_filtered`、`consumer_seq_gap_max`、`consumer_missed_frames`。

4. **归因（同时给支持证据与反证）**
   - 从“归因速查”匹配候选原因；每个结论至少引用 2 类独立指标（时间、队列/在途、资源或尾部统计）。
   - 主动检查反证与替代解释，避免把队列症状当根因。
   - 结论分清“观测事实”与“推断”；采样或字段缺失时降低置信度并写清限制。

5. **逐帧下钻（存在 `kind=frame` 时）**
   - 找 `local_e2e_ms` 超阈值或尾部的帧，按 `arr_wall_ms`/`ts_ms` 排时间线；
   - 检查该帧的解复用等待、包间隔、帧类型（I/P/B/S）、`key`、`since_key_ms`、`inflight`、`decode_call_ms`、`conv_ms`、`loop_ms`、`slot_age_ms`、`consumer_wait_ms`；
   - 检查 `pts` 单调性、类型分布、关键帧间隔与 `pts_map=false` 比例；`pts_map=false` 表示包-帧匹配失败，相关逐帧耗时只能作近似证据；
   - 阈值优先取用户业务目标；没有阈值时报告分位数与 Top-N 慢帧，不硬造通过线。

6. **多实例/多进程**
   - 每个 `(pid, inst)` 单独出结论，再汇总全局影响；
   - VPU/CPU 等资源可能是进程/设备级共享，不能直接归因到单个实例，需结合并发实例数；
   - 同时段多实例同时异常时，提示资源竞争可能并给隔离验证方法。

## 归因速查

| 候选原因 | 支持证据 | 反证 / 注意 |
|---|---|---|
| 网络/源端 | `demux_wait_ms` 尖峰且大于正常帧间隔；`pkt_iat_ms` p95/max 大；`pkt_gap` 多；`pkt_drift_ms` 增长 | 在途稳定、`send_to_recv_ms` 稳定、VPU 空闲；单次毛刺不等于持续问题 |
| 硬件解码来不及 | `demux_wait_ms` 低；`dec_drift_ms` 持续增长；`decoded_media_rate<1`；`inflight` 升高；`send_eagain` 增长；VPU `inst/long` 接近 100% | 先排除转换/循环瓶颈导致的在途升高 |
| 本地转换/worker 瓶颈 | `conv_ms`/`loop_ms` 高；`pacing_late_reset` 增加；CPU 高；VPU 不高 | 在途随后升高是结果，不要误判为硬解慢 |
| 消费端慢 | `consumer_seq_gap_max>1` 持续；`consumer_wait_ms` 高 | `slot_age_ms` 小说明最新帧语义已吸收旧帧丢弃；`slot_age` 高先查发布频率、`target_fps`、调度/锁 |
| 稀疏/GOP 固定延迟 | `decode_mode=2`；`gop_ms`/`slot_age_ms` 呈 GOP 周期；`dec_drift_ms` 稳定 | 延迟随 GOP 周期波动属预期，不按全解延迟口径判慢 |
| 软解回退 | `hw=false`，`decoder` 为软件解码器 | 检查是否从不支持硬件路径或初始化失败回退 |
| 上游摄像头/NVR 缓冲 | 本地各指标正常但外部端到端高且稳定 | 本诊断日志的 `local_e2e_ms` 不含摄像头到应用前延迟；需源侧配合确认 |
| 多实例资源竞争 | 多会话同时段 VPU/CPU 高、各自等待上升 | 需单会话对照或减少并发复测，确认因果 |

## 自动化工具

优先使用仓库内脚本生成报告草稿，减少重复解析；随后再按本 skill 的报告格式做人工归因、排除项复核与下一步确认。

```bash
python3 skills/decoder-log-analysis/scripts/analyze_decoder_log.py \
  /path/dec_frames.jsonl [--app-log /path/app.log] \
  [--focus-camera 5 | --focus-channel 1401 | --focus-inst 3] \
  [--top 10] [--stall-ms 200] [--cpu-spike-pct 400] \
  -o /path/report.md
```

脚本只依赖 Python 3 标准库，自动完成：

- 按打开瞬间文件大小截断的一致快照（避免实时追加导致统计漂移）、坏行与时间范围清点；
- 按 `(pid, inst)` 分组、`src` 解析、`epoch`/pts 完整性检查、硬条件计数；
- 采样/强制慢帧推断、summary 基线表、自适应分钟趋势；
- 每实例 `inflight 1→2` 跳变检测与跳变前后 e2e/收帧/解复用/转换中位数对比；
- `demux_wait_ms.max` 尖峰窗口、附近同时段多路并发计数；
- CPU 尖峰事件分组/近似周期、VPU 全局统计；
- 全局慢帧 Top-N；
- 可选 `--app-log`：解析 `[Producer-N]` 相机映射与“解码2fps 出图间隔”统计，`--focus-camera/--focus-channel/--focus-inst` 关联焦点实例窗口/慢帧并给出启发式线索。

注意：
- 脚本输出是带证据的 **draft**，不替代人工结论；自动线索（如“符合源端/到达停顿”）只是启发式提示，需结合排除项与业务阈值复核。
- `frame` 记录按 N 帧采样且慢帧强制追加，frame 级分位数偏高、关键帧欠采样；自动报告已标注这些限制。
- 上游摄像头/NVR 前段延迟仍无法仅凭本日志证明；需要源侧数据或抓包确认。
- 追加写日志请记录快照时间，或复测前另指定新日志文件。

## 报告格式（固定 gt06 模板）

凡输出“解码诊断日志分析报告”且核心是 **出图间隔 >0.6s / 逐路尾部 / 长停顿归因** 时，使用 [`references/gt06-report-template.md`](references/gt06-report-template.md) 作为唯一结构来源：逐字保留章节编号、标题、顺序和表格，不得合并、删减或改写成其它模板；只替换占位符与数据。

- 文件命名：`reports/<JSONL 文件基名去掉 .jsonl>_gt06_report.md`（如 `dec_ch13_frames_yolo26_new.jsonl` → `reports/dec_ch13_frames_yolo26_new_gt06_report.md`）。
- 模板范围：头部元信息 → 1 结论摘要 → 2 分布与逐路统计（2.1/2.2/2.3）→ 3 主因证据（3.1 聚类 / 3.2 慢帧表）→ 4 基线对照与观察项 → 5 本地源与尾部 → 6 结论建议 → 附映射/口径/复跑。

### 固定写作规则

- 所有数字必须由脚本从两份原始日志计算核实；总数/占比/最大时刻必须能与应用日志最终累计行对账。
- 原因归类必须“支持证据 + 反证/排除项”成对出现，至少两类独立指标；主因必须先排除了本端 CPU/转换/硬解/消费端。
- `>=1.0s` 每个事件都要落表或列清单；被节流的事件要注明来源（窗口汇总）。
- 观察项（`inflight` 迁移、延迟抬升、配置告警）单列，不与主因/已通过项混写；端到端 FAIL 必须写清“非本端回归”还是“本端回归”。
- 表格不得空占位、不得写“同上”“略”；每个表都有数字与单位。

## 项目适配

| 项 | 本项目取值 |
|---|---|
| 日志开关与模式 | `SOPHON_DEC_LOG=off\|summary\|frames`（默认 off） |
| 输出与采样控制 | `SOPHON_DEC_LOG_FILE`（追加写，推荐指定文件）；`SOPHON_DEC_LOG_INTERVAL`、`SOPHON_DEC_LOG_SAMPLE`、`SOPHON_DEC_LOG_SLOW_MS` |
| 字段映射、单位、哨兵与基线 | 见 [`references/sophon-dec-log.md`](references/sophon-dec-log.md) |
| 报告模板与命名 | 固定结构见 [`references/gt06-report-template.md`](references/gt06-report-template.md)；输出到 `reports/<JSONL 基名去掉 .jsonl>_gt06_report.md` |
| 文档位置 | 项目 `README.md` 的「诊断日志（默认关闭）」章节 |
| 验证入口 | 本仓库 skill 校验：`./.agents/skills/verify.sh` |

## 验证方式

- 执行 `python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py`：用合成 JSONL + 合成应用日志验证快照/坏行、采样推断、`inflight` 跳变、源端停顿、CPU 尖峰、相机映射与事件关联、Markdown 输出；
- 用真实日志运行 `analyze_decoder_log.py`，核对自动线索与人工检查一致，并记录日志来源与命令；未实际运行不得声明通过；
- 对照 [`references/sophon-dec-log.md`](references/sophon-dec-log.md) 的读取片段运行解析，确认坏行统计、分组和慢帧 Top-N 输出正确；
- 对照 [`references/gt06-report-template.md`](references/gt06-report-template.md) 检查报告 1~6 章与附录齐全、表头与顺序未被改写，且 `>0.6s`/`>=1s` 计数与最终累计行对账一致；
- 执行 `./.agents/skills/verify.sh` 与候选检查脚本验证结构、引用和总纲声明。

## 检查表

- [ ] 已按 `(pid, inst)` 分组并按 `epoch`/断档拆段，未跨会话混算
- [ ] 已确认日志模式、采样、单位与 `-1`/`null` 语义
- [ ] 已检查 `hw=false`、重连、`decode_mode` 等硬条件
- [ ] 至少使用 2~3 个连续 summary 窗口，引用了 p95/p99 或趋势
- [ ] 结论有支持证据与反证，区分观测事实和推断
- [ ] 逐帧结论检查了采样与 `pts_map=false` 的可靠性限制
- [ ] 未把摄像头/编码器到应用前的延迟归因到本地
- [ ] 报告按 [`references/gt06-report-template.md`](references/gt06-report-template.md) 输出，1~6 章与附录齐全
- [ ] 文件名为 `reports/<JSONL 基名去掉 .jsonl>_gt06_report.md`，标题、表头与章节顺序未被改写
- [ ] `>=1.0s` 事件逐条列出（含被 10s 节流者由窗口汇总补全），且 >0.6s 总计 = 最终累计行之和
- [ ] 主因有支持证据、反证/排除项和本地/远端源对照；观察项单列，不与失败/PASS 混写
- [ ] 报告不含凭据/账号密码；未写死项目路径、用户名或设备绝对基线到通用流程
