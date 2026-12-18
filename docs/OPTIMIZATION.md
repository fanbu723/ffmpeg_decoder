# 优化建议

> 本文件只登记基于现有日志、代码与测试证据的优化建议、验收标准与状态；不在此文档里执行重构。
> 新增测试结论后同步更新「现状快照」与对应项状态。

## 现状快照

- 最后更新：2026-12-18
- 分析范围：
  - 68 分钟多路测试 ch12~ch18（每通道约 67.8m，`SOPHON_DEC_LOG=frames`，`hevc_bm` 硬解、2 FPS 目标）；
  - 逐路与跨路报告：`reports_68min_ch12_ch18/`；
  - 相关实现：`src/python/py_sophon_decoder_bind.cpp`、`src/core/decoder.cpp`、`src/core/log.cpp`、`include/decoder.h`、`include/log.hpp`。
- 结构说明：`README.md`（项目当前未建立 `docs/STRUCTURE.md`；本文只记录优化建议）
- 基线命令与结果：
  - `python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py`：通过（2 tests，0.063s）
  - `python3 skills/decoder-log-analysis/scripts/analyze_decoder_log.py <JSONL> --app-log <应用日志> --stall-ms 200 --cpu-spike-pct 400 --top 15 -o <draft>`：7 通道均完成；坏行 0，每通道 summary 47,597~71,464 条、frame 122,061~190,061 条；结论见 `reports_68min_ch12_ch18/`
- 已知测量基线（68m，ch12~ch18）：
  - `>0.6s` 占比：0.325% / 0.227% / 0.345% / 0.420% / 0.663% / 1.738% / 3.557%；
  - `>=1.0s` 次数：3 / 1 / 0 / 0 / 2 / 3 / 2；其中 9/11 次来自本地 RTSP 源（相机5/16），2/11 次来自远端 NVR（仅 ch12）；
  - CPU 中位 / p95：240.2%/267.1%、270.0%/294.6%、302.9%/325.7%、337.2%/361.8%、381.7%/410.9%、444.6%/509.9%、501.9%/560.3%；
  - VPU `inst` 峰值：57/59%、63/60%、66/66%、71/72%、74/75%、79/74%、87/80%（core0/core1）；
  - 单张推理中位：0.1228s、0.1146s、0.1198s、0.1451s、0.1374s、0.1494s、0.1734s；
  - 稳态推理健康检查异常数：全部为 0；`reconnect=0`、`send_eagain=0`、`consumer_missed_frames=0`；
  - 当前推荐：14 路稳态（`>=1.0s=0`、异常窗口 0、最大 0.915s），15 路为上限边界，13 路为保守回退，16+ 不建议。
- 已知约束与风险：
  - 7 个通道为同一源集合按相机编号递增，源端随机停顿与本端负载变化混在同一时间窗，不能直接外推“修远端即可加路”；
  - 当前 `cpu_pct` 为进程级（`getrusage(RUSAGE_SELF)`），缺少线程级 CPU/调度延迟归因；
  - `frame` 记录为每 10 帧采样 + 慢帧约 200ms 强制追加，不能按 frame 行数推算 fps；
  - `local_e2e_ms` 不含摄像头/编码器到应用前延迟；
  - 后续测试若继续使用外部源，源端事件会污染容量结论；需按 OPT-001 使用稳定本地推流并先验流。

## 优化项

### OPT-001 后续容量测试统一使用稳定本地推流源并建立流状态准入门槛

- 状态：`accepted`
- 优先级：P0
- 类别：测试与验证
- 证据：
  - 68m 全通道 11 次 `>=1.0s` 中，9 次来自本地 RTSP 源相机5/16，2 次来自远端 NVR（ch12）；ch14/ch15 远端 `demux_wait_ms.max>=200ms` 为 0 行，但本地源仍分别有 11/22 行；
  - 远端 NVR 仅在 ch12/ch13 早期形成多路 `demux` 聚类，ch14~ch18 基本干净，而 `>0.6s` 仍随路数从 0.345% 升到 3.557%；
  - 需求约束：后续测试统一使用本地推流视频，先保证流状态稳定，再进行容量/优化对照。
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
  - ch14/ch15 远端 `demux>=200ms` 为 0，但 `>0.6s` 仍随路数上升；`local_e2e` p95 中位从 13 路 90.5ms 升至 16 路 120.1ms；`cpu_pct` 仅进程级，无法区分 worker/转换/推理/应用线程。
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
  - 68m 中 `pacing_late_reset` 仅 0~4 次（ch12=4、ch13=1、ch14=1、ch15=0、ch16=4、ch17=3、ch18=2），说明不是 deadline 重置导致，但现有日志没有逐路 publish 时间戳，无法排除多路转换/送槽同相位尖峰。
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
  - CPU 中位已从 12 路 240.2% 升到 18 路 501.9%，转换/拷贝对基线 CPU 有贡献，但不是 `>=1.0s` 严重事件主因。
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

## 已完成 / 已否决

- 暂无已完成或已否决的优化项。已完成事项：68m 全通道日志分析、逐路 gt06 报告与容量推荐报告（见 `reports_68min_ch12_ch18/`）。

## 待确认问题

- 本地推流测试源的容量与形态：是否由一台受控推流机同时提供全部 N 路（固定编码参数），以及是否模拟原有远端/本地多源分组，需在测试前确定。
- 业务验收门槛：`>=1.0s=0`、`>0.6s` 占比上限、异常窗口数、CPU/VPU/e2e/单张推理上限需由产品确认，作为 OPT-002~OPT-006 的统一验收线。
- 是否允许在生产环境调整 worker 线程优先级/CPU 亲和性，以及是否有可用的隔离核/NUMA 拓扑信息。
- 是否建立 `docs/STRUCTURE.md` 补充当前仓库结构与文档约定（本次仅按需求建立优化建议文档）。

## 变更记录

| 日期 | 变更 | 验证 |
|---|---|---|
| 2026-12-18 | 初始建立；登记 68m 测试证据与 OPT-001~OPT-006（含稳定本地推流测试准入、worker 调度/亲和性、发布相位错峰、inflight 排查、bmcv 转换拷贝、推理并发） | `python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py`：2 tests OK（0.063s）；7 通道 `analyze_decoder_log.py` 复跑完成并产出 `reports_68min_ch12_ch18/` 报告 |
| 2026-12-18 | 实施 OPT-002/OPT-003 可开关实现（默认关闭）：worker 线程名/nice/CPU 分组亲和性、按 channel_id 黄金比例错开初始发布相位；README 同步环境变量，状态更新为 `in-progress` | `bash build.sh py` 通过；`PYTHONPATH=build python3 -c 'import py_videodec; print(py_videodec.__version__)'` 输出 `2.1.0-sophon`；本机 VPU 初始化报 VDI 分配失败，68m 同源 A/B 待 OPT-001 |
