# 优化建议

> 本文件只登记基于现有日志、代码与测试证据的优化建议、验收标准与状态；不在此文档里执行重构。
> 新增测试结论后同步更新「现状快照」与对应项状态。

## 现状快照

- 最后更新：2026-12-21
- 分析范围：
  - 68 分钟多路测试 ch12~ch18（每通道约 67.8m，`SOPHON_DEC_LOG=frames`，`hevc_bm` 硬解、2 FPS 目标）；
  - 新推理库 10 分钟多路测试 ch16~ch18（每通道约 9.8m，`logs_ch/`，2026-12-18 17:14~17:44；仍为外部混合源）；
  - 180 分钟多路测试 ch14~ch20（每通道约 179.8m，2026-12-18 18:27~12-19 15:27；报告见 `reports_180min_ch14_ch20/`）；
  - 逐路与跨路报告：`reports_68min_ch12_ch18/`、`reports_10min_ch16_ch18/`、`reports_180min_ch14_ch20/`；
  - 当前 HEAD 项目测试报告：`docs/TEST_REPORT.md`（2026-12-21 复验构建/导入/单路硬解/bmcv 微基准）；
  - 相关实现：`src/python/py_sophon_decoder_bind.cpp`、`src/core/decoder.cpp`、`src/core/log.cpp`、`include/decoder.h`、`include/log.hpp`。
- 结构说明：`README.md`（项目当前未建立 `docs/STRUCTURE.md`；本文只记录优化建议）
- 基线命令与结果：
  - `python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py`：通过（2 tests，0.063s）
  - `python3 skills/decoder-log-analysis/scripts/analyze_decoder_log.py <JSONL> --app-log <应用日志> --stall-ms 200 --cpu-spike-pct 400 --top 15 -o <draft>`：7 通道均完成；坏行 0，每通道 summary 47,597~71,464 条、frame 122,061~190,061 条；结论见 `reports_68min_ch12_ch18/`
  - 新一轮 3 通道同命令完成：坏行 0，summary 9,133/9,720/10,309 条、frame 23,674/24,951/26,489 条；结论见 `reports_10min_ch16_ch18/`
- 已知测量基线（68m，ch12~ch18）：
  - `>0.6s` 占比：0.325% / 0.227% / 0.345% / 0.420% / 0.663% / 1.738% / 3.557%；
  - `>=1.0s` 次数：3 / 1 / 0 / 0 / 2 / 3 / 2；其中 9/11 次来自本地 RTSP 源（相机5/16），2/11 次来自远端 NVR（仅 ch12）；
  - CPU 中位 / p95：240.2%/267.1%、270.0%/294.6%、302.9%/325.7%、337.2%/361.8%、381.7%/410.9%、444.6%/509.9%、501.9%/560.3%；
  - VPU `inst` 峰值：57/59%、63/60%、66/66%、71/72%、74/75%、79/74%、87/80%（core0/core1）；
  - 单张推理中位：0.1228s、0.1146s、0.1198s、0.1451s、0.1374s、0.1494s、0.1734s；
  - 稳态推理健康检查异常数：全部为 0；`reconnect=0`、`send_eagain=0`、`consumer_missed_frames=0`；
  - 68m 批次推荐：14 路稳态（`>=1.0s=0`、异常窗口 0、最大 0.915s），15 路为上限边界，13 路为保守回退，16+ 不建议。
- 新推理库 10min 基线（ch16~ch18，仍为外部混合源，不可替代 68m）：
  - `>0.6s` 占比：0.676% / 0.846% / 0.769%；ch16 的 19 次 `>=1.0s` 全部来自 17:22 远端 NVR 多路同步停顿，剔除后背景 `>0.6s` 0.341%；ch17/ch18 为 0 次 `>=1.0s`、最大 0.699/0.711s、0 异常窗口；
  - CPU 中位/p95/max：226.3%/257.6%/375.7%、254.6%/318.2%/400.4%、301.2%/366.1%/476.6%；VPU `inst` 峰值：68/64%、72/72%、75/77%；单张推理中位：0.0927/0.0941/0.1226s；
  - 短时上限：18 路可跑通且无 `>=1.0s`，但每路仅 9.8m，`>0.6s` 0.769% 高于 15 路上限 0.5%，且 VPU 77%/CPU 瞬态 476.6%；68m 稳态承诺仍维持 14 路（15 路上限），需按 OPT-001 做 18 路 ≥68m 本地推流复测后才能上调；
  - 本轮未启用 `PY_VIDEODEC_*` 开关（默认关闭），性能提升来自 17:07 更新的推理动态库/环境，需在下次测试记录库版本。
- 180min 基线（ch14~ch20，外部混合源；当前推理库/环境，非受控源容量基线）：
  - `>0.6s` 占比：0.0953% / 0.1893% / 0.2828% / 0.1929% / 0.3238% / 0.7503% / 1.2848%；
  - `>=1.0s` 次数：1 / 0 / 8 / 1 / 4 / 1 / 1；全部 16 次及全部异常窗口均来自本地 `192.168.2.32:8554` 源端（相机 5/15/16），远端 11 路控制组 `>=1.0s=0`；
  - CPU 中位/p95：163.6%/181.2%、184.5%/203.0%、198.8%/222.8%、236.8%/288.7%、270.5%/328.9%、332.5%/396.6%、417.5%/517.0%；VPU `inst` 峰值 65/66%、74/62%、70/71%、77/72%、79/77%、87/82%、87/87%（core0/core1）；
  - 单张推理中位：0.0847s、0.1091s、0.0906s、0.0963s、0.1199s、0.1110s、0.1218s；
  - 180m 批次推荐：15 路（0 次 `>=1.0s`、0 异常窗口、最大 0.872s，工程观测推荐）；14 路为保守回退（1 次本地源 1.178s）；16/17 为有条件上限，18 为警戒边界，19/20 明确过载；15 vs 14 的 `>=1.0s` 置信区间重叠，不作统计显著容量结论。
- 已知约束与风险：
  - 7 个通道为同一源集合按相机编号递增，源端随机停顿与本端负载变化混在同一时间窗，不能直接外推“修远端即可加路”；
  - 当前 `cpu_pct` 为进程级（`getrusage(RUSAGE_SELF)`），缺少线程级 CPU/调度延迟归因；
  - `frame` 记录为每 10 帧采样 + 慢帧约 200ms 强制追加，不能按 frame 行数推算 fps；
  - `local_e2e_ms` 不含摄像头/编码器到应用前延迟；
  - 后续测试若继续使用外部源，源端事件会污染容量结论；需按 OPT-001 使用稳定本地推流并先验流（新 10min ch16 已再次出现远端 NVR 同步停顿 19 次 `>=1.0s`，180min 全部 16 次 `>=1.0s` 均来自本地 8554 源端，验证该风险）；
  - 当前 180min 容量结论受外部源、串行时间窗和 3h 时长限制；仍未记录精确库/模型版本、线程级 CPU、RSS/ion/fd、温度/降频与源端抓包数据。

## 优化项

> 后续路线（2026-12-21 起，按依赖与收益排序）：
> 1. **P0 测试前提**：OPT-001 稳定本地推流与预检 + OPT-011 线程/设备观测与版本元数据，先把容量/优化结论从外部源噪声和批次差异中拆出来。
> 2. **P1 降低解码开销**：OPT-007 生产评估稀疏解码 `decode_mode=2`（含 tail 调优）；OPT-002/OPT-003/OPT-004 线程调度、相位错峰与 inflight 排查。
> 3. **P1 降低数据搬运**：OPT-010 输出尺寸/子码流与 VPP 直缩；OPT-008 `decode_frame()` 缓冲池/零拷贝返回。
> 4. **P2 平台极限**：OPT-009 bmcv 设备内存零拷贝/H2D/D2H 消除；OPT-012 解码器 AVOption/核绑定与源参数基线。
> 5. **P2 应用协同**：OPT-006 推理并发与调度（应用仓库）。
> 所有性能项以同源同路数、单变量、≥68m A/B 验证；`decode_mode=2` 另需业务确认 GOP 内画面新鲜度与模型/告警精度不退化。

### OPT-001 后续容量测试统一使用稳定本地推流源并建立流状态准入门槛

- 状态：`accepted`
- 优先级：P0
- 类别：测试与验证
- 证据：
  - 68m 全通道 11 次 `>=1.0s` 中，9 次来自本地 RTSP 源相机5/16，2 次来自远端 NVR（ch12）；ch14/ch15 远端 `demux_wait_ms.max>=200ms` 为 0 行，但本地源仍分别有 11/22 行；
  - 远端 NVR 仅在 ch12/ch13 早期形成多路 `demux` 聚类，ch14~ch18 基本干净，而 `>0.6s` 仍随路数从 0.345% 升到 3.557%；
  - 需求约束：后续测试统一使用本地推流视频，先保证流状态稳定，再进行容量/优化对照；
  - 180min 批次（ch14~ch20）仍为外部混合源，全部 16 次 `>=1.0s` 与全部异常窗口均来自本地 `192.168.2.32:8554` 源端，远端 11 路控制组 `>=1.0s=0`。
- 问题与影响：外部 RTSP/NVR 源的间歇停顿会直接制造 `>=1.0s` 与 0.6~0.7s 尾部，掩盖本端容量上限和优化效果；无法判断路数结论来自本端还是源端。
- 建议：
  1. 建立本地推流测试源（同一台或受控推流机，固定编码参数：分辨率、帧率、GOP、码率、关键帧间隔、无异常大 B 帧突发），所有测试路使用同一批本地推流 URL 与相同源集合；
  2. 测试前先跑 ≥10 分钟流状态预检并记录：所有路 `pkt_fps/decoded_fps` 稳定、`reconnect=0`、`send_eagain=0`、`demux_wait_ms.max<200ms`；不满足则该轮不进入容量判定；
  3. 正式测试连续 ≥68 分钟；若中途出现源端 `demux_wait_ms.max>=200ms` 或 `>=1.0s`，单列源事件并重跑受影响时段/整轮，不把它算作本端容量回归；
  4. 优化 A/B 必须保持源集合、路数、模型、配置完全一致，只改一个变量（调度/转换/推理并发/相位等），并按 68m 同口径对比。
- 验收标准与验证命令：
  - 预检：10 分钟本地推流日志中 `demux_wait_ms.max>=200ms` 行数为 0，`reconnect=0`，各路 `decoded_fps` 稳定；
  - 正式：68m 日志中源端 `demux_wait_ms.max>=200ms` 行数为 0、`>=1.0s=0`、异常窗口 0；
  - 验证命令：
    ```bash
    python3 skills/decoder-log-analysis/scripts/analyze_decoder_log.py \
      "$LOCAL_PUSH_JSONL" \
      --app-log "$APP_LOG" \
      --stall-ms 200 --cpu-spike-pct 400 --top 15 -o /tmp/local_push_draft.md
    ```
    其中 `LOCAL_PUSH_JSONL`、`APP_LOG` 为本次本地推流 68m 日志与对应应用日志路径；核对报告 §3.1 的 `demux>=200ms` 行数、§2.3 的 `>=1.0s` 事件与 §6 的异常窗口。
- 风险与回滚：本地推流机自身编码/网络瓶颈会制造新的伪源端抖动；推流机与测试机分离、监控推流机 CPU/发送抖动，出现异常时回退为多推流实例分段承载；源端异常轮次不得作为容量基线。
- 涉及路径：`skills/decoder-log-analysis/SKILL.md`、`skills/decoder-log-analysis/scripts/analyze_decoder_log.py`、`reports_68min_ch12_ch18/`
- 发现日期：2026-12-18

### OPT-002 本端解码 worker 调度、线程优先级与亲和性优化

- 状态：`in-progress`
- 优先级：P1
- 类别：性能
- 证据：
  - `src/python/py_sophon_decoder_bind.cpp` 的 `RtspDecoder::worker_loop` 每路启动一个默认调度属性的 `std::thread`，未设置线程优先级、CPU 亲和性或线程命名；
  - 68m 同源递增测试 CPU 中位/p95 从 13 路 270.0%/294.6% 升至 16 路 381.7%/410.9%、17 路 444.6%/509.9%、18 路 501.9%/560.3%；
  - ch14/ch15 远端 `demux>=200ms` 为 0，但 `>0.6s` 仍随路数上升；`local_e2e` p95 中位从 13 路 90.5ms 升至 16 路 120.1ms；`cpu_pct` 仅进程级，无法区分 worker/转换/推理/应用线程；
  - 180min 批次 CPU 中位/p95 从 14 路 163.6%/181.2% 升至 20 路 417.5%/517.0%，仍无线程级热点/阻断归因，开关也未有真实流 A/B 数据。
- 问题与影响：高路数下 worker 与推理、转换、Python 应用线程争抢 CPU；当前无法确认是解码 read_frame、转换拷贝还是推理预处理/后处理占用；进程 CPU 升高与 0.5s deadline 尾部抖动相关，但尚未证明因果。
- 建议：
  1. 先用 `top -H`/`perf`/`py-spy` 或 `/proc/<pid>/task` 采一次 14/16 路的线程级 CPU 与阻塞分布，确认热点线程；
  2. 增加可配置的线程名与调度策略开关（默认关闭）：worker 适度提高优先级（`nice`/`SCHED_OTHER` 优先级或 `setpriority`）、将关键 worker 与推理/Python 线程做有限 CPU 分组/隔离，避免硬绑核导致反向争抢；
  3. 以“只改一个变量”的 68m 本地推流同源 A/B 验证，先在 14 路、再在 15 路（若启用上限）对比。
- 验收标准与验证命令：
  - 同一稳定本地推流源、同一路数、同一配置连续 ≥68m；相对基线：`>=1.0s=0`、异常窗口 0 保持，`>0.6s` 占比下降或持平（目标 ≥10% 改善），CPU p95 下降或持平，`local_e2e` p95 中位改善，FPS/健康检查无退化；
  - 若 A/B 无改善则标记 `rejected` 并回退默认调度；运行 `python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py` 及对应 68m 分析复跑报告核对。
- 风险与回滚：盲绑核可能与推理/业务线程争同一核、优先级反转导致 Python 线程饿死；全部策略通过环境变量/配置开关默认关闭，出现异常一键回退默认调度；仅在单变量 A/B 有收益后开启。
- 涉及路径：`src/python/py_sophon_decoder_bind.cpp`、`src/python/py_sophon_decoder_bind.hpp`、`include/decoder.h`
- 实施进展（2026-12-18）：已按“默认关闭”增加 `PY_VIDEODEC_WORKER_NAME`、`PY_VIDEODEC_WORKER_NICE`、`PY_VIDEODEC_WORKER_CPUS` 开关（线程名、nice、CPU 列表/分组亲和性，失败只告警一次）；`bash build.sh py` 构建通过、模块可导入；本机 VPU 初始化报 VDI 分配失败，真实流验证与 68m 同源 A/B 待 OPT-001 稳定本地推流源就绪后执行。
- 发现日期：2026-12-18

### OPT-003 发布与转换相位错峰实验

- 状态：`in-progress`
- 优先级：P2
- 类别：性能
- 证据：
  - `src/python/py_sophon_decoder_bind.cpp` 中 `worker_loop` 的 `next_deadline` 在启动时同步初始化，所有路以同一 0.5s 周期相位进入转换/送槽；
  - 68m 中 `pacing_late_reset` 仅 0~4 次（ch12=4、ch13=1、ch14=1、ch15=0、ch16=4、ch17=3、ch18=2），说明不是 deadline 重置导致，但现有日志没有逐路 publish 时间戳，无法排除多路转换/送槽同相位尖峰；
  - 180min 报告仍未提供逐路 publish 相位采样，当前开关默认关闭且无 A/B 结论。
- 问题与影响：若多路 1080p BGR 转换与 6MB 级拷贝在同一相位集中执行，会抬高短时 CPU/内存带宽峰值与 0.6~0.7s 尾部；属低风险可实验项，但尚无直接相位证据。
- 建议：
  1. 增加可选的初始相位偏移（按 `channel_id`/路序号在 `[0, 1/target_fps)` 内均匀错开），通过环境变量或构造参数控制、默认关闭；
  2. 同时记录每路 publish/next_deadline 相对相位（或采样相邻 publish 间隔分布），先验证相位是否确实对齐；
  3. 在稳定本地推流、同路数（14/15）下做 68m A/B：一块开相位错峰、一块关。
- 验收标准与验证命令：
  - A/B 同一源/路数/配置，≥68m：`>=1.0s=0`、异常窗口 0 保持；`>0.6s` 尾部下降或持平，`local_e2e` p95 不升高，FPS/健康检查不退化；
  - 通过 `analyze_decoder_log.py` 复跑输出中 `pacing_late_reset/pacing_skip`、`local_e2e_ms` 分布及 §2 分档对比。
- 风险与回滚：相位偏移只影响转换/送槽节奏，不改变全速 `read_frame`/解码；风险较低，但错峰可能改变应用侧发布对齐行为；保留默认关开关，无收益即回退。
- 涉及路径：`src/python/py_sophon_decoder_bind.cpp`、`src/python/py_sophon_decoder_bind.hpp`、`src/core/log.cpp`
- 实施进展（2026-12-18）：已按“默认关闭”增加 `PY_VIDEODEC_PHASE_STAGGER` 开关，按 `channel_id`/序号经黄金比例映射在 `[0, 1/target_fps)` 内均匀错开 `next_deadline` 初始相位；`bash build.sh py` 构建通过；相位对齐证据与 68m A/B 待 OPT-001 稳定本地推流源就绪后执行（可用 `SOPHON_DEC_LOG=frames`、`SOPHON_DEC_LOG_SAMPLE=1` 采样相邻 publish 的 `ts_ms`）。
- 发现日期：2026-12-18

### OPT-004 `inflight 1→2` 与流水线多缓冲排查（延迟基线抬升）

- 状态：`proposed`
- 优先级：P1
- 类别：性能
- 证据：
  - 68m 中大量实例发生 `inflight=1→2` 并持续；迁移后 `local_e2e p50` 约从 35~44ms 升至 80~89ms，`send_to_recv p95` 约 +40ms，而 `decode_call/demux/conv` 中位数基本不变（详见各逐路报告 §4/§5）；
  - 该变化不单独造成 `>=1.0s`，但抬高了所有路数的 e2e 基线，14 路 e2e p95 中位 109.5ms。
- 问题与影响：若每次会话迁移都多缓冲约一个帧周期，会系统性增加端到端延迟并放大尾部；当前日志无法区分是驱动/解码管线、worker 最新帧槽还是应用消费节奏。
- 建议：
  1. 在稳定本地推流下，用 `SOPHON_DEC_LOG_SAMPLE=1` 抓迁移前后短时逐帧（连同 `arr_wall_ms/ts_ms/published`），确认多出的一帧发生在解码前/后还是送槽/消费端；
  2. 检查 `decode_frame()` 返回时槽交换与消费锁时序，确认是否存在可消除的额外缓存帧；不要为降延迟牺牲最新帧语义；
  3. 做 `inflight=1/2` 对照 A/B，验证 e2e 改善与稳定性。
- 验收标准与验证命令：
  - 定位多出的一帧归属并给出可复现证据；若修复：同源同路数 ≥68m 下 `>=1.0s=0`、异常窗口 0 保持，`local_e2e p50/p95` 下降且 FPS/健康检查、`consumer_missed_frames` 不退化；
  - 用逐帧分析报告与 `reports_68min_ch12_ch18/` 同口径复跑对比。
- 风险与回滚：改变缓冲/槽语义可能引入丢帧或画面滞后；改动限制在可开关配置，先保留现有默认行为，验证通过后再切换。
- 涉及路径：`src/python/py_sophon_decoder_bind.cpp`、`include/log.hpp`、`src/core/log.cpp`
- 发现日期：2026-12-18

### OPT-005 bmcv 转换与 BGR 拷贝路径优化

- 状态：`proposed`
- 优先级：P2
- 类别：性能
- 证据：
  - bmcv 硬件 CSC 已默认启用且每实例独立 bm handle（`src/core/decoder.cpp`：`csc_bmcv_enabled_`、`convert_into_bmcv`、`bmcv_image_vpp_convert`）；
  - 慢帧中 `conv_ms` 通常仅 9~26ms，远小于 `decode_call/send_to_recv/demux` 的几百~数千 ms；但 14 路 ×2fps ×约 20ms ≈ 56% 单核，且 `decode_frame()` 返回 1080p BGR 时存在约 6MB 拷贝；
  - CPU 中位已从 12 路 240.2% 升到 18 路 501.9%，转换/拷贝对基线 CPU 有贡献，但不是 `>=1.0s` 严重事件主因；
  - 当前 HEAD 默认 bmcv 路径仍保留 H2D/D2H（约 6.8ms/帧中的主要部分）与 `decode_frame()` 返回 1080p BGR 的 6MB 拷贝，细分为 OPT-008/009/010。
- 问题与影响：若不做 profile，容易把“优化 bmcv 转换”当成解决卡顿的捷径；实际严重卡顿在源端 `demux/read_frame`，转换优化只能争取基线 CPU/边缘尾部余量。
- 建议：
  1. 先在线程级 profile 中拆分转换/拷贝耗时与 CPU 占比，确认是否是 14/16 路 CPU 热点；
  2. 评估减少拷贝/降低输出尺寸或下游直通格式（需模型侧确认 1080p 输入精度不被破坏），避免重复转换；保留 `SOPHON_DEC_CSC=sws` 仅作为排障对照，不改变默认 bmcv 路径；
  3. 以稳定本地推流、同路数 14/15、≥68m A/B 验证，只在基线 CPU 或尾部有可测收益时推进。
- 验收标准与验证命令：
  - 同源同路数 ≥68m：`>=1.0s=0`、异常窗口 0 保持；CPU p95 下降 ≥10% 或 `local_e2e` p95 下降，`conv_ms` 分布不恶化；模型推理/告警结果无精度回归；
  - 对比 `analyze_decoder_log.py` 输出的 `conv_ms`、CPU、`local_e2e` 与逐路报告。
- 风险与回滚：改变输出格式/尺寸可能影响模型输入与精度；必须保留原 bmcv BGR 路径开关，无收益或精度回归立即回退。
- 涉及路径：`src/core/decoder.cpp`、`include/decoder.h`、`src/python/py_sophon_decoder_bind.cpp`
- 发现日期：2026-12-18

### OPT-006 推理并发与模型调度排查

- 状态：`proposed`
- 优先级：P2
- 类别：性能
- 证据：
  - 68m 全通道稳态推理健康检查异常数均为 0；总推理/期望中位约 0.943~0.984；单张平均推理耗时中位 0.1146~0.1734s（12~18 路）；
  - 单张推理随路数总体抬升但在 ch15（0.1451s）高于 ch16（0.1374s），呈非单调；ch18 升至 0.1734s、总推理/期望降至 0.943；
  - 调用方应用当前配置存在 `max_batch_size: 36`、`model_queue_size: 1`、`result_processor_workers: 24`、`scheduler_fair_sharing: true` 等并发参数。
- 问题与影响：推理当前不是 14 路推荐配置的瓶颈（健康检查正常、推理期望满足），但高路数下推理并发/预处理线程可能与解码 worker 争 CPU；非单调单张耗时也可能混入模型版本/加载参数/热状态因素，盲目增加并发未必获益。
- 建议：
  1. 先核对 ch15 与 ch16 的模型版本/加载参数/推理设备的实际配置差异，确认 0.1451s 是否为运行环境/时钟/参数差异；
  2. 在线程级 CPU 与 NPU 利用率 profile 之后，再评估推理并发、队列长度、批大小与结果处理线程数的影响；保持 `inference_lock_enabled=false` 默认，不做无证据的并发放大；
  3. 以稳定本地推流、同路数 14/15、同模型版本做 68m A/B，优先保证 `local_e2e` 与 `>0.6s` 不退化。
- 验收标准与验证命令：
  - 同源同路数 ≥68m：健康检查异常 0、单张推理中位不高于基线、`local_e2e` p95 不升高、`>=1.0s=0`、异常窗口 0；若目标为降 CPU，CPU p95 有可测下降；
  - 用 68m 应用日志汇总 + `analyze_decoder_log.py` 核对健康检查、`local_e2e`、CPU/VPU。
- 风险与回滚：提高并发可能抬高 CPU 争抢、延迟尾部或 NPU 排队；参数化配置保留原默认值，出现 `>0.6s`/e2e/健康检查退化立即回退。
- 涉及路径：应用侧推理配置与调度实现（不在本仓库，需在应用仓库实施）；本仓库相关观测字段：`src/core/log.cpp`、`include/log.hpp`
- 发现日期：2026-12-18

### OPT-007 生产评估稀疏解码 `decode_mode=2`（含自动 tail 调优）

- 状态：`proposed`
- 优先级：P1
- 类别：性能 / 容量
- 证据：
  - 180min 生产配置全程 `decode_mode=0`、`target_fps=2`：`decoded_fps≈25`、`published_fps≈2.0`，CPU 中位由 14 路 163.6% 升至 20 路 417.5%，VPU `inst` 峰值由 65%/66% 升至 87%/87%；
  - 项目 README §8/§9 与 `docs/TEST_REPORT.md`：16/32 路稀疏 `decode_mode=2`、`target_fps=1`、bmcv 下 CPU 39%/80%，32 路 0.91fps/路；40 路为 swscale 基线拐点，受摄像头/NVR 并发会话上限影响；
  - 稀疏自动 tail 公式 `N=ceil(target_fps*GOP)+1`，在 GOP 2~3s、`target_fps=1~2` 时会比最低需求多解约 20%~33% 帧。
- 问题与影响：当前 2fps 业务长期全解 25fps，VPU/CPU/`enable_cache` 输出带宽按帧数浪费；切到稀疏可显著释放容量，但 GOP 内只解前段帧会增加画面相位延迟/抖动，需业务确认接受并保留 `decode_mode=0` 回退。
- 建议：
  1. 在 OPT-001 稳定本地推流源上，以 14/15/16/18/20 路做 `decode_mode=0` vs `decode_mode=2` 单变量 A/B（`target_fps=2`、`sparse_tail=-1` 自动），记录 `decoded_fps`、`published_fps`、`local_e2e`、`slot_age_ms`、CPU/VPU、`>=1.0s`、异常窗口、推理健康与业务告警/检测结果；
  2. 对自动 tail 的 `+1` 余量做单独 A/B（短 GOP 0.4~1.0s 与长 GOP 2~3s 源分别验证），目标在稳定源下不欠帧、不出现 GOP 尾部空窗；
  3. 若业务可接受稀疏相位延迟，优先以 `decode_mode=2` 降 CPU/扩容；若业务要求每路连续最新帧，则记录 `rejected` 并保留全解码方案。
- 验收标准与验证命令：
  - 同源同路数连续 ≥68m：`>=1.0s=0`、异常窗口 0 保持；`published_fps` 达到目标且不低于基线；CPU/VPU/总解码帧数下降或达标；`local_e2e`/`slot_age` 相位抖动在业务确认上限内；推理健康检查异常 0；检测/告警召回无退化；
  - 用 `probe_sophon_capacity.py capacity` 做容量阶梯，`analyze_decoder_log.py` 复跑 `dec_ms/conv_ms/local_e2e/CPU/VPU`，对照逐路报告核对 GOP 相位；
  - 若业务精度/实时性不通过，标记 `rejected`，不改变默认 `decode_mode=0`。
- 风险与回滚：稀疏模式在 GOP 内画面较旧，长 GOP 远端源抖动更大；模型/告警可能受影响。通过配置/构造参数切换，默认保持当前模式，业务确认前不全局开启。
- 涉及路径：`src/core/decoder.cpp`、`src/python/py_sophon_decoder_bind.cpp`、`include/decoder.h`、`docs/TEST_REPORT.md`
- 发现日期：2026-12-21

### OPT-008 `decode_frame()` 零拷贝返回与缓冲池（消除每帧 6MB 拷贝/分配）

- 状态：`in-progress`
- 优先级：P2
- 类别：性能 / 内存
- 证据：
  - `src/python/py_sophon_decoder_bind.cpp` 中 worker 将 BGR 写入 `latest_bgr_`，`decode_frame()` swap 后在锁外新建 1080p `py::array_t<uint8_t>` 并 `memcpy` 约 6MB，再归还旧缓冲；每帧存在一次 host 拷贝 + numpy 分配/page fault；
  - 当前项目全帧率 BGR（README §9）：16 路 11.34fps/路、CPU 673%、RSS 563MB；16 路满帧率约 25fps 时额外拷贝约 2.4GB/s，且有 GIL 下分配成本；
  - `OPT-005` 已指出 `decode_frame()` 返回 1080p BGR 存在约 6MB 拷贝；当前只做了 worker/调用方缓冲 swap，尚未消除最终 numpy 拷贝与分配。
- 问题与影响：全帧率/多路时拷贝、分配和锁外内存压力抬高 CPU 与尾部抖动；对低频取帧影响较小，但仍是全帧率场景明显成本。
- 建议：
  1. 优先实现带自定义 deleter/capsule 的 `py::array`：直接包装池内缓冲，Python 释放时把缓冲归还 `free_bufs_`，保持现有 `decode_frame()` 返回类型/形状/dtype 兼容；
  2. 或增加 `decode_frame_into(np.ndarray)` / 环形缓冲接口，调用方复用预分配数组；
  3. 缓冲池设上限（如每路 2~4 块），监控 RSS/HWM，避免消费者长时间持有数组导致内存增长；
  4. 用项目全帧率探针（1/8/16 路）与 `benchmark`/`perf` 做 A/B，确认收益覆盖实现复杂度；无收益则回退旧路径。
- 验收标准与验证命令：
  - 单测验证返回 shape/dtype/像素内容、访问生命周期、并发释放/归还无 double-free；
  - 同源同配置 1/8/16 路全帧率 A/B：每帧拷贝/分配次数下降，CPU/延迟或抖动改善，RSS/HWM 有界；`>=1.0s=0` 不退化；
  - 用 `test/python/probe_sophon_capacity.py` / 全帧率探针与 `analyze_decoder_log.py` 对比 `conv_ms/CPU/local_e2e`。
- 风险与回滚：Python 对象生命周期/锁/GIL 复杂，易引入悬空缓冲或内存持有不释放；通过默认关闭开关或独立接口灰度，保留原路径回退。
- 涉及路径：`src/python/py_sophon_decoder_bind.cpp`、`src/python/py_sophon_decoder_bind.hpp`、`include/log.hpp`
- 实施进展（2026-12-21）：已实现 `FrameBufferPool` 共享缓冲池 + `py::capsule` 所有权归还；`decode_frame()` 在行跨度紧凑（`ls == w*3`）时直接返回池内缓冲的 numpy view，非紧凑行跨度保持旧拷贝路径；新增 `PY_VIDEODEC_ZEROCOPY_OUT`（默认开启，`0`/`false` 回退旧拷贝路径）；`bash build.sh py` 通过，真实 HEVC 单路 smoke 验证 3 帧 shape/dtype/C 连续、持有多帧内容不被复用、decoder release 后数组仍有效、回退路径正常；全帧率 1/8/16 路 A/B 与原/新路径 CPU/RSS 收益待补测。
- 发现日期：2026-12-21

### OPT-009 bmcv 设备内存零拷贝（消除 H2D/D2H 转换拷贝）

- 状态：`proposed`
- 优先级：P2
- 类别：性能 / 平台
- 证据：
  - 当前 HEAD `test/cpp/bmcv_csc_bench.cpp` 重跑：bmcv 7.61ms/帧 = H2D 2.15 + VPP 0.75 + D2H 4.71，H2D/D2H 占约 90%；
  - README §9：bm 硬解输出的 `AVFrame` 已是设备内存（`bm_mem_vir_to_phy` 成功），但本机 libsophon 0.5.1 的 `bm_image_attach()` 对 NV12 多平面格式未填 plane1 地址，VPP 报 `device memory should between ...`，因此当前保留两次拷贝；
  - 若下游 NPU 推理可直接消费设备内存 BGR/NV12，还可同时省去 D2H、numpy 6MB 拷贝及推理侧 H2D。
- 问题与影响：当前 bmcv 转换虽比 swscale 快约 8×，但每帧仍搬运约 9.3MB（NV12 3.1MB + BGR 6.2MB）；多路全帧率时这是转换路径最大耗时和内存带宽消耗。
- 建议：
  1. 在当前及更新 libsophon 上验证显式两平面 `bm_device_mem_t`（Y/UV 分别取物理地址）、`bm_image_attach_contiguous_mem` 或其它受支持 attach 方式，加入独立可回退开关；
  2. 若 attach 可用，将解码 NV12 设备内存直接送 VPP；若下游可接设备内存，则将 VPP 输出留在设备内存直通推理，避免 D2H 再 H2D；
  3. 扩展 `bmcv_csc_bench` 输出 H2D/VPP/D2H/attach 分解，验证正确性（与现有 bmcv/swscale 逐像素对比）、ion heap 增长与多实例并发；若驱动/API 不支持则标记 `rejected` 并记录版本约束。
- 验收标准与验证命令：
  - 单帧转换耗时显著下降（目标消除 H2D/D2H 后接近 VPP 时间），输出像素与当前 bmcv 路径一致；
  - 项目 8/16 路全帧率 A/B：CPU、`local_e2e`、转换耗时下降，无设备内存泄漏/ion heap 持续增长；初始化失败自动回退 swscale；
  - 复跑 `test/cpp/bmcv_csc_bench.cpp`、`test/python/probe_sophon_capacity.py`、`analyze_decoder_log.py`。
- 风险与回滚：设备内存 attach/生命周期/跨线程释放可能随 libsophon 版本变化，错误会导致崩溃或设备内存耗尽；全部走接口探测与开关，失败回退现有 H2D/D2H 路径。
- 涉及路径：`src/core/decoder.cpp`、`include/decoder.h`、`test/cpp/bmcv_csc_bench.cpp`、`docs/TEST_REPORT.md`
- 发现日期：2026-12-21

### OPT-010 输出分辨率、VPP 直缩与子码流容量优化

- 状态：`proposed`
- 优先级：P1
- 类别：性能 / 容量
- 证据：
  - `convert_into_bmcv()` 已支持 VPP 缩放 + CSC；`output_width/output_height` 构造参数已存在，但当前容量/延迟测试均用源尺寸 1080p，`docs/TEST_REPORT.md` 无缩放后的容量表；
  - 1080p BGR 每帧 6.2MB（D2H 4.6ms 量级 + numpy 拷贝 6MB）；若输出 640×360 约 0.69MB，D2H/拷贝/内存占用可降约 9×，H2D 3.1MB 仍在；
  - 项目 README §2/§4：本地文件 720p 吞吐 ~327fps vs 1080p ~182fps；子码流 720p/D1 可同时降低网络、VPU 解码与转换成本。
- 问题与影响：若业务模型可接受较低分辨率/子码流，输出全帧 1080p BGR 会让转换、解包、推理预处理和内存带宽持续为不必要精度付费；当前缺少缩放尺寸与子码流的实测数据。
- 建议：
  1. 与业务确认模型输入要求（如 640×360/640×640/1280×720），在项目探针中增加 `output_width/output_height` 阶梯 A/B，记录 `conv_ms`、`conv_path`、D2H 大小、CPU、RSS、`local_e2e`；
  2. 若摄像头有子码流，评估用 720p/D1 子码流替代 1080p 主码流做检测的精度/召回回归，并测试 VPU/内存上限；
  3. 验证 VPP 缩放与 swscale 输出尺寸/stride/颜色正确性，奇数尺寸自动回退逻辑不回归。
- 验收标准与验证命令：
  - 同源同路数（14/15 或全帧率 8/16）A/B：目标分辨率下 CPU、RSS、D2H/拷贝下降，`local_e2e`/`>=1.0s` 不退化；
  - 模型检测/告警精度由业务确认无退化；输出 shape/dtype/像素抽查正确；
  - 复跑 `test/python/probe_sophon_capacity.py`、全帧率探针与 `analyze_decoder_log.py`，结论同步 `docs/TEST_REPORT.md`。
- 风险与回滚：降分辨率/子码流可能降低小目标/识别精度；VPP 缩放与 swscale 可能存在轻微差异；保留源尺寸默认，按业务开关/参数启用，精度回归立即回退。
- 涉及路径：`src/core/decoder.cpp`、`include/decoder.h`、`src/python/py_sophon_decoder_bind.cpp`、`test/python/probe_sophon_capacity.py`、`docs/TEST_REPORT.md`
- 发现日期：2026-12-21

### OPT-011 线程级/设备级可观测性与测试元数据基线

- 状态：`proposed`
- 优先级：P1
- 类别：测试与验证 / 可观测性
- 证据：
  - 现有 68m/10min/180min 报告仅有进程级 `cpu_pct` 与设备全局 VPU 快照，缺线程 CPU/阻塞/GIL/GC 归因；
  - 180min 报告仍缺 RSS/HWM、ion heap、fd/线程数、温度/CPU 频率、`dmesg`、精确库/模型版本；
  - 日志已有 `conv_path/conv_bmcv/conv_sws`，但容量报告未统一核对是否全部走 bmcv；OPT-002/003/004/005/006 的判定依赖这些数据；
  - 当前 `docs/TEST_REPORT.md` 是项目级报告，只做了 HEAD 构建/导入/单路冒烟/bmcv 微基准复验，容量表部分来自历史阶段。
- 问题与影响：无法区分线程争抢、转换拷贝、推理预处理/后处理与源端停顿；也无统一元数据导致批次间版本/热状态不可比，优化收益难验收。
- 建议：
  1. 提供低开销采集清单/脚本：`PY_VIDEODEC_WORKER_NAME=1` 后 `top -H`/`pidstat -t`/`perf`/`py-spy`，记录 worker/转换/推理/应用线程 CPU 与阻塞；
  2. 每个测试批次记录 commit/构建开关/`py_videodec.__version__`/libsophon/ffmpeg/推理库/模型 hash、配置、`SOPHON_DEC_*`/`PY_VIDEODEC_*`、源映射与编码参数（codec/GOP/码率/B 帧）、RSS/HWM/ion/fd/线程/温度/频率/`dmesg`；
  3. 报告区分项目级测试与业务级测试；项目级基线与 A/B 统一回填 `docs/TEST_REPORT.md`，避免把历史阶段数据混作当前版本结果。
- 验收标准与验证命令：
  - 下一轮 14/15 路测试报告含线程级 CPU/阻塞分布与完整元数据；profilers/日志开关默认关闭或开销 <2%；
  - `analyze_decoder_log.py` 复跑可核对 `conv_bmcv/sws`、`conv_ms`、CPU/VPU 与异常窗口；
  - 测试报告增加 `Batch Metadata` 与原始日志 sha256，报告间可追溯。
- 风险与回滚：`perf`/温度/内核日志可能受权限限制，采集可能增加开销；采集默认关闭或按采样窗口开启，不影响默认运行路径。
- 涉及路径：`src/core/log.cpp`、`include/log.hpp`、`src/python/py_sophon_decoder_bind.cpp`、`docs/TEST_REPORT.md`、`skills/decoder-log-analysis/`
- 发现日期：2026-12-21

### OPT-012 解码器 AVOption、`core_idx` 绑定与源参数基线

- 状态：`proposed`
- 优先级：P3
- 类别：性能 / 平台
- 证据：
  - `hevc_bm`/`h264_bm` 可用 AVOptions 包括 `secondary_axi`（默认 auto）、`extra_frame_buffer_num`（默认 2）、`frame_delay`（默认 -1）、`size_input_buffer`（默认 4MB）、`perf`；当前测试未做单变量参数扫描；
  - `decoder.cpp` 将 `channel_id` 透传为 `core_idx`（1684X 最大 1）；`test/cpp/multi_decode.cpp` 支持 `core_spec`，但本项目测试报告无核绑定对照结果；`probe_hw_concurrency.py` 的“递增 channel_id”注释来自昇腾通道语义，与 Sophon `core_idx` 不同；
  - 16 路真实流 GOP/码率差异大（远端 2.0~3.1s、本地 0.39~1.03s；0.15~4.1Mbps/路），源参数会影响稀疏 tail 与容量。
- 问题与影响：解码器硬件参数与 VPU 核调度可能有吞吐/延迟余量，但盲调可能引入兼容性或负载不均；项目尚无固定源参数基线。
- 建议：
  1. 在固定本地文件和稳定源上用 `multi_decode`/容量探针做单变量 A/B：`secondary_axi`、`extra_frame_buffer_num`、`frame_delay`、`size_input_buffer`、`enable_cache`、`core_spec=-1/0/1`；`perf` 仅作诊断；
  2. 明确 `channel_id/core_idx` 语义：生产默认 `-1` 自动或 0/1 轮询，避免把业务路号直接作为核心号；
  3. 用 `probe_sophon_capacity.py info` 与 `bframe_ratio.cpp` 记录每批源 GOP/B 帧/码率，作为 mode2 tail 与容量结论的前提。
- 验收标准与验证命令：
  - 单变量同源同路数：吞吐/CPU/延迟有明确改善或至少不退化，帧序/PTS/像素正确性不变；
  - 参数结果与源参数记录进 `docs/TEST_REPORT.md`；无收益项保持默认配置并记录结论。
- 风险与回滚：AVOption 行为依赖 libsophon/ffmpeg 版本，绑核可能与推理/应用线程争抢；仅使用可配置开关，默认保持 auto，无非预期收益或兼容风险立即回退。
- 涉及路径：`src/core/decoder.cpp`、`include/decoder.h`、`test/cpp/multi_decode.cpp`、`test/cpp/bframe_ratio.cpp`、`test/python/probe_hw_concurrency.py`、`docs/TEST_REPORT.md`
- 发现日期：2026-12-21

## 已完成 / 已否决

- **已完成（历史项目优化，证据见 `README.md` §8/§9、`docs/TEST_REPORT.md`）**：
  - 并行开流 `test/python/decoder_utils.py`：16 路开流 15.5s→1.2s，32 路 31s→1.5s；
  - 稀疏 deadline 限速：32 路稀疏 CPU 571%→287%，16 路 292%→140%，交付稳定 ~1.15fps；
  - `convert_into()` 直写调用方缓冲 + py 缓冲池：32 路稀疏 RSS 1084MB→764MB（32.9→22.9MB/路）；
  - CMake Release：1080p 全帧率 BGR 14.8→16.0fps；
  - bmcv 硬件 CSC：单路全帧率 15.6→26.0fps，32 路稀疏 CPU 206%→80%；
  - 当前 HEAD 项目复验：构建/导入/单路 HEVC 硬解/bmcv 微基准通过（详见 `docs/TEST_REPORT.md`）。
- **已否决 / 不适用**：
  - `decode_mode=1`（仅 I/P）：bm 硬解忽略 `skip_frame`，仅软解回退路径生效，不列入硬解容量优化；
  - 68m 全通道日志分析、逐路 gt06 报告和容量推荐报告已完成，见 `reports_68min_ch12_ch18/`、`reports_10min_ch16_ch18/`、`reports_180min_ch14_ch20/`。

## 待确认问题

- 本地推流测试源的容量与形态：是否由一台受控推流机同时提供全部 N 路（固定编码参数），以及是否模拟原有远端/本地多源分组，需在测试前确定。
- 业务验收门槛：`>=1.0s=0`、`>0.6s` 占比上限、异常窗口数、CPU/VPU/e2e/单张推理上限需由产品确认，作为 OPT-002~OPT-012 的统一验收线。
- 生产是否允许切换到 `decode_mode=2` 稀疏解码，以及可接受的 GOP 内画面相位延迟/抖动上限；是否依赖每路连续最新帧。
- 模型/业务是否允许降低输出分辨率、使用摄像头子码流，或让下游推理直接消费设备内存；精度/召回回归由谁验收。
- 是否允许在生产环境调整 worker 线程优先级/CPU 亲和性，以及是否有可用的隔离核/NUMA 拓扑信息；是否允许采集线程/设备/温度/版本元数据。
- 是否建立 `docs/STRUCTURE.md` 补充当前仓库结构与文档约定（本次仅按需求建立优化建议文档）。

## 变更记录

| 日期 | 变更 | 验证 |
|---|---|---|
| 2026-12-18 | 初始建立；登记 68m 测试证据与 OPT-001~OPT-006（含稳定本地推流测试准入、worker 调度/亲和性、发布相位错峰、inflight 排查、bmcv 转换拷贝、推理并发） | `python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py`：2 tests OK（0.063s）；7 通道 `analyze_decoder_log.py` 复跑完成并产出 `reports_68min_ch12_ch18/` 报告 |
| 2026-12-18 | 实施 OPT-002/OPT-003 可开关实现（默认关闭）：worker 线程名/nice/CPU 分组亲和性、按 channel_id 黄金比例错开初始发布相位；README 同步环境变量，状态更新为 `in-progress` | `bash build.sh py` 通过；`PYTHONPATH=build python3 -c 'import py_videodec; print(py_videodec.__version__)'` 输出 `2.1.0-sophon`；本机 VPU 初始化报 VDI 分配失败，68m 同源 A/B 待 OPT-001 |
| 2026-12-18 | 分析新推理库 10min ch16~ch18 `logs_ch/`（`reports_10min_ch16_ch18/`）：确认短时 18 路可跑通但仅 10min，ch16 阻塞为远端 NVR 同步停顿；稳态承诺维持 14 路/15 路上限，补记 OPT-001 复测门槛 | 3 通道 `analyze_decoder_log.py` 完成、坏行 0；报告与原应用日志最终累计对账；`>0.6s` 123/164/158，`>=1.0s` 19/0/0 |
| 2026-12-21 | 纳入 180min ch14~ch20 基线与 `docs/TEST_REPORT.md`；新增后续路线及 OPT-007~OPT-012（稀疏生产/tail、`decode_frame` 零拷贝、bmcv H2D/D2H 零拷贝、输出尺寸/子码流、线程/设备观测与元数据、解码器 AVOption/核绑定）；补充待确认问题 | 依据 `reports_180min_ch14_ch20/`、`docs/TEST_REPORT.md` 与当前 HEAD build/微基准记录整理；未新增长测或 A/B 结论 |
| 2026-12-21 | 实施 OPT-008：`decode_frame()` 缓冲池+capsule 零拷贝返回（行跨度紧凑时），新增 `PY_VIDEODEC_ZEROCOPY_OUT` 回退开关；README 同步环境变量 | `bash build.sh py` 通过；真实 HEVC 单路 smoke 通过（3 帧持有多帧不破坏、release 后数组有效、`PY_VIDEODEC_ZEROCOPY_OUT=0` 回退正常）；全帧率 A/B 待补测 |
