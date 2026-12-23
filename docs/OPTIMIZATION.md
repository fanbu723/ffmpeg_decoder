# 优化建议

本文件基于当前仓库状态登记可追溯、可验收的优化项；不在此文件内执行重构。
已完成项保留在「已完成 / 已否决」中，便于回归对照。

## 现状快照

- 最后更新：2026-12-23
- 分析范围：`ascend-ffmpeg` 分支全量（`src/`、`include/`、`test/`、`skills/`、`docs/`、`scripts/`、`build.sh`、`CMakeLists.txt`）
- 结构说明：`docs/ARCHITECTURE.md`「项目结构」（README 只保留概览、快速开始与文档导航）
- 基线命令与结果：
  - `bash build.sh cli`：通过（exit 0；产物 `build/ascend_decoder`、`build/libvideodec-c++.so`）
  - `bash build.sh py`：通过（exit 0；产物 `build/py_videodec.so`）
  - `SAMPLE_MP4=/tmp/sample_smoke.mp4 python3 -m pytest test/test_decoder_smoke.py -q`：2 passed；未设 `SAMPLE_MP4` 时 2 skipped
  - `python3 -m pytest skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py -q`：2 passed
  - `source scripts/env.sh && ldd build/py_videodec.so | grep -c "not found"`：0
  - `python3 -m py_compile test/probe_ascend_capacity.py test/probe_hw_concurrency.py test/decoder_utils.py test/capacity_modes.py test/test_decoder_smoke.py`：通过
  - `git diff --check`：通过
- 已知约束与风险：
  - 无 CI；`test/test_decoder_smoke.py` 为可选本地样本（`SAMPLE_MP4`）冒烟用例，其余 `test/` 为手动 CLI 脚本。
  - 运行需 `LD_LIBRARY_PATH` 同时包含 ffmpeg-ascend 与昇腾运行库（可用 `source scripts/env.sh` 初始化），否则会误退系统 FFmpeg 软解。
  - 容量上限受源端 RTSP 会话数影响（见 `docs/TEST_REPORT.md`）。
  - `build/`、`temp/`、`logs/`、`.cache/`、`.zed/` 已忽略；`temp/rtsp_url` 含凭据，不入库。

## 优化项

### OPT-001 为解码核心补可自动化的本地样本冒烟测试

- 状态：`done`
- 优先级：P1
- 类别：测试与验证
- 证据：`test/` 下 5 个脚本均为手动 CLI（`grep -ln "pytest\|unittest" test/*.py` 无命中）；
  唯一自动化测试是 `skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py`；
  出帧完整性（EOF 尾帧 / EAGAIN / mp4 包序）目前靠手工命令与本地样本验证
  （见 `docs/TROUBLESHOOTING.md` 3.1）。
- 问题与影响：解码核心回归需要人工执行且依赖本地样本，缺陷不易在提交前发现。
- 建议：新增 `test/test_decoder_smoke.py`，用 `build/ascend_decoder` 对给定 mp4
  （环境变量 `SAMPLE_MP4`）跑全解/软解，断言输出帧数与 `ffprobe -count_frames` 一致；
  未提供样本时 `pytest.skip()` 并说明原因。
- 验收标准与验证命令：`SAMPLE_MP4=/path/sample.mp4 python3 -m pytest test/test_decoder_smoke.py -q`
  通过；未设 `SAMPLE_MP4` 时输出 skip 且退出码 0。
- 完成结果：新增 `test/test_decoder_smoke.py`（`--sw` / 默认 auto 两组；缺 `SAMPLE_MP4`、未构建 CLI 或找不到 `ffprobe` 时 skip）；50 帧 h264 mp4 全解两组均通过，未设 `SAMPLE_MP4` 时 2 skipped。
- 风险与回滚：仅新增测试文件，不改产物；删除文件即可回滚。
- 涉及路径：`test/`
- 发现日期：2026-12-22

### OPT-002 修正 `probe_ascend_capacity.py` 的文档与默认路径漂移

- 状态：`done`
- 优先级：P2
- 类别：文档同步
- 证据：文件头 docstring 列有 `4) all — info + latency + capacity`，但 `main()` 仅注册
  `info` / `latency` / `capacity` / `latency-frames`（`test/probe_ascend_capacity.py:5-13`、`611-665`）；
  默认 `--urls` 为 `temp/rtsp_urls`（`test/probe_ascend_capacity.py:262`、`617`），
  本地实际文件为 `temp/rtsp_url`（单数）；文件头还称 `decode_mode=2` 是“本项目生产用法”
  （`test/probe_ascend_capacity.py:14-16`），与现场 `decode_mode=0` 参数（`docs/TEST_REPORT.md` §5.2）不一致。
- 问题与影响：使用者按文档找不到 `all` 子命令、默认路径指向不存在的文件，并可能误判生产参数口径。
- 建议：移除或实现 `all` 子命令；统一默认 URL 清单名（或改为必填并在缺失时给出明确报错）；
  同步 docstring 中的生产 `decode_mode` 描述。
- 验收标准与验证命令：`python3 test/probe_ascend_capacity.py --help` 与文件头示例一致；
  `python3 test/probe_ascend_capacity.py capacity --help` 可运行；
  `grep -rn "temp/rtsp_urls" test/probe_ascend_capacity.py docs/USAGE.md` 无命中；
  `grep -n "生产用法" test/probe_ascend_capacity.py` 无与现场口径冲突的表述。
- 完成结果：移除未实现的 `all` 描述；默认清单统一为 `temp/rtsp_url`，缺失时报错提示 `--urls`/`--url`；docstring 明确“现场生产参数为 `decode_mode=0`，脚本默认 `decode_mode=2` 用于降载测量”。
- 风险与回滚：仅文档/默认值调整，改动行级可回滚。
- 涉及路径：`test/probe_ascend_capacity.py`、`docs/USAGE.md`
- 发现日期：2026-12-22

### OPT-003 统一测试/探针脚本的 `build/` 导入路径

- 状态：`done`
- 优先级：P2
- 类别：入口与脚本
- 证据：`test/capacity_modes.py:32-36`、`test/probe_hw_concurrency.py:55-61`、
  `test/repro_py_videodec_ascend.py:61-62`、`test/stress_decode.py:41-42` 都把 `build/`
  加入 `sys.path`；`test/probe_ascend_capacity.py` 只加入自身目录（`:56`），
  在 `import_decoder()` 直接 `import py_videodec`（`:289`）。
- 问题与影响：仓库根目录直接运行 `probe_ascend_capacity.py` 会因为找不到 `py_videodec`
  失败，必须额外设置 `PYTHONPATH=$PWD/build`，与其他脚本不一致。
- 建议：在 `probe_ascend_capacity.py` 的导入处按其他脚本同样的方式加入
  `build/` 与仓库根目录。
- 验收标准与验证命令：`cd <repo> && env -u PYTHONPATH python3 -c "import sys; sys.path.insert(0,'test'); import probe_ascend_capacity as p; p.import_decoder()"` 能成功导入；
  四个脚本的 `--help` 均可运行。
- 完成结果：`probe_ascend_capacity.py` 启动时按其他脚本同样方式加入 `build/`、仓库根与自身目录；`source scripts/env.sh` 后以 `env -u PYTHONPATH` 导入 `p.import_decoder()` 通过。
- 风险与回滚：仅导入路径，低风险；单文件可回滚。
- 涉及路径：`test/probe_ascend_capacity.py`
- 发现日期：2026-12-22

### OPT-004 统一运行环境设置，减少重复的 `LD_LIBRARY_PATH` 说明

- 状态：`done`
- 优先级：P2
- 类别：入口与脚本
- 证据：同一组环境变量在 `docs/USAGE.md`（运行环境）、`docs/TROUBLESHOOTING.md` 1.1、
  `docs/TEST_REPORT.md` §5 多处重复；漏配时表现为全软解
  （`docs/TROUBLESHOOTING.md` 1.1）。
- 问题与影响：环境配置重复且易漂移，是现场 “硬解数为 0” 的主要诱因。
- 建议：新增 `scripts/env.sh`，按 `FFMPEG_ASCEND` / `ASCEND_TOOLKIT_HOME` 检测并导出
  `LD_LIBRARY_PATH`、`PYTHONPATH`；文档引用该脚本，保留一处完整命令。
- 验收标准与验证命令：`source scripts/env.sh && ldd build/py_videodec.so | grep -c "not found"` 输出 0；
  `docs/` 与 README 中完整命令只保留一处（其余为链接）。
- 完成结果：新增 `scripts/env.sh`（检测 `FFMPEG_ASCEND`/`ASCEND_FFMPEG_PREFIX` → `/app/ffmpeg-ascend` → `temp/ffmpeg/build/ffmpeg-ascend`，结合 `ASCEND_TOOLKIT_HOME` 导出 `LD_LIBRARY_PATH`/`PYTHONPATH`）；`source scripts/env.sh && ldd build/py_videodec.so | grep -c "not found"` 输出 0；USAGE 保留一处完整手工命令，TROUBLESHOOTING 与脚本 docstring 改为引用该脚本。
- 风险与回滚：纯新增脚本，不影响构建/运行；可删除。
- 涉及路径：`scripts/env.sh`（新增）、`docs/USAGE.md`、`docs/TROUBLESHOOTING.md`
- 发现日期：2026-12-22

### OPT-005 处理 `Decode sem_timewait = -1` 同 channel 释放超时

- 状态：`proposed`
- 优先级：P2
- 类别：性能（可靠性）
- 证据：`docs/TROUBLESHOOTING.md` 5.3：同进程多实例都用默认 `channel_id=0` 时，
  `release()` 偶发等 `eos_sema` 超时并打印 `Decode sem_timewait = -1`；
  `src/decoder.cpp` 中无对应 drain/超时处理。
- 问题与影响：多路默认 channel 场景下释放可能卡顿；目前仅靠“每路唯一 `channel_id`”规避。
- 建议：`release()` 前先 drain/flush（或在关闭前等待 inflight 归零）并设置释放超时上限；
  或在 py 绑定默认拒绝/告警重复 channel。
- 验收标准与验证命令：同一 device 连续创建/释放 20 次（默认 channel）无 `Decode sem_timewait` 日志
  且释放耗时可控；`bash build.sh cli`、`bash build.sh py` 通过。
- 风险与回滚：涉及关闭路径，需实机回归；按需回退该提交。
- 涉及路径：`src/decoder.cpp`、`include/decoder.h`、`src/py_ascend_decoder_bind.cpp`
- 发现日期：2026-12-22

### OPT-006 明确两个容量探针的定位并消除说明重叠

- 状态：`done`
- 优先级：P2
- 类别：文档同步
- 证据：`test/probe_hw_concurrency.py`（`--ladder`/`--watch-all`/`--url` 文件）与
  `test/probe_ascend_capacity.py`（`capacity`/`latency`/`latency-frames`）都提供并发阶梯能力，
  `docs/USAGE.md`「测试 / 压测脚本」两节分别描述，未说明各自适用场景。
- 问题与影响：使用者难以判断该用哪个探针，参数口径不同易混用。
- 建议：在 `docs/USAGE.md` 与两个脚本 docstring 各加一句定位说明：
  `probe_hw_concurrency.py` 用于硬解通道/channel_id 并发验证；
  `probe_ascend_capacity.py` 用于容量/延迟/内存/设备利用率综合测量。
- 验收标准与验证命令：两脚本 `--help` 与 `docs/USAGE.md` 描述一致；无互相矛盾的参数说明。
- 完成结果：`docs/USAGE.md` 与两脚本 docstring 各补充定位句：`probe_hw_concurrency.py` 用于硬解通道 / `channel_id` 并发验证；`probe_ascend_capacity.py` 用于容量 / 延迟 / 内存 / 设备利用率综合测量。
- 风险与回滚：文档改动，低风险。
- 涉及路径：`docs/USAGE.md`、`test/probe_hw_concurrency.py`、`test/probe_ascend_capacity.py`
- 发现日期：2026-12-22

## 已完成 / 已否决

| 编号 | 结果 | 证据或原因 | 日期 |
|---|---|---|---|
| OPT-001 解码核心样本冒烟测试 | done | 新增 `test/test_decoder_smoke.py`，50 帧样本全解 2 passed，未设 `SAMPLE_MP4` 时 2 skipped | 2026-12-23 |
| OPT-002 探针文档与默认路径对齐 | done | 移除 `all` 描述；默认清单 `temp/rtsp_url` 缺失报错；生产 `decode_mode=0` 口径已写明 | 2026-12-23 |
| OPT-003 探针导入路径统一 | done | `probe_ascend_capacity.py` 加入 `build/` 与仓库根；`env -u PYTHONPATH` 导入通过 | 2026-12-23 |
| OPT-004 运行环境脚本 | done | 新增 `scripts/env.sh`；`ldd` 无 `not found`；文档仅保留一处完整手工命令 | 2026-12-23 |
| OPT-006 两个容量探针定位 | done | `docs/USAGE.md` 与两脚本 docstring 补充适用场景说明 | 2026-12-23 |
| OPT-007 结构说明从 README 迁至 `docs/ARCHITECTURE.md` | done | README 精简为概览/快速开始/文档导航；项目结构见 `docs/ARCHITECTURE.md`，相关引用已同步 | 2026-12-22 |
| OPT-101 出帧完整性（EOF flush / EAGAIN 不丢包 / 本地文件不设 NOBUFFER / 关键帧标记） | done | 50 帧样本 50/50；250 帧快速全解 250/250；见 `docs/TROUBLESHOOTING.md` 3.1 | 2026-12-15 |
| OPT-102 解复用层稀疏解码（`decode_mode=2`） | done | 250 帧样本 tail0=5、tail5=30；单路负载约 1/8 | 2026-12-15 |
| OPT-103 稀疏模式关闭 worker 限速 | done | 稀疏出帧 ~1 → 2.7–3.2fps（≥ target） | 2026-12-15 |
| OPT-104 后台最新帧槽 + worker 限速（低频取帧不滞后） | done | 延迟有界（≤1/worker_max_fps_），socket 不积压 | 2026-12-15 |
| OPT-105 GIL 释放 / 断流重连 / 内存加固 | done | 60 路软解 150s：0 错误、RSS 350~385MB；见 `docs/TROUBLESHOOTING.md` 5.1 | 2026-12-15 |
| OPT-106 诊断日志 `ASCEND_DEC_LOG` + 分析 skill | done | 本地 mp4 `summary` 输出 JSONL；skill 测试 2 passed | 2026-12-22 |
| OPT-107 容量/延迟探针与批量开流工具 | done | `probe_ascend_capacity.py`、`decoder_utils.py`、`--url` 文件模式可用 | 2026-12-22 |
| OPT-108 worker deadline pacing | done | 真实 RTSP 1080p25、`target_fps=2` 稳态均值 522.5 → 500.7ms（>600ms=0） | 2026-12-22 |
| OPT-109 `optimization-roadmap.md` 合并入本文件并删除 | done | 历史对比、已完成项与有证据的后续项已收敛到本文件与 `docs/TROUBLESHOOTING.md`；无证据的未来设想不保留（避免空泛建议）；同时避免维护两份优化文档 | 2026-12-22 |
| OPT-110 包级丢 B 帧降载方案 | rejected | 盒子插件对 `skip_frame` 的行为与宿主源码不同，且解复用层稀疏已覆盖降载需求（见 `docs/TROUBLESHOOTING.md` 3.2） | 2026-12-15 |
| OPT-111 测试报告与证据合并为 `docs/TEST_REPORT.md` | done | 原 `test-report-fps2-capacity.md` 与 `test-evidence/capacity-fps2-results.txt` 内容已并入；原文件删除 | 2026-12-22 |

## 待确认问题

- `Decode sem_timewait = -1`（OPT-005）是否安排实机验证与修复排期。

## 变更记录

| 日期 | 变更 | 验证 |
|---|---|---|
| 2026-12-22 | 初始分析；合并原 `optimization-roadmap.md` 内容并删除该文件 | `bash build.sh cli/py`、skill pytest 2 passed、`py_compile`、`git diff --check` 均通过 |
| 2026-12-22 | 测试报告与证据合并为 `docs/TEST_REPORT.md`，删除旧报告与 `test-evidence/` | `docs/` 文档合并完成 |
| 2026-12-22 | README 精简；详细内容拆到 `docs/USAGE.md`、`docs/ARCHITECTURE.md`、`docs/DIAGNOSTICS.md` | `git diff --check`、文档链接检查、skill pytest、py_compile、`bash build.sh cli/py` 通过 |
| 2026-12-23 | 完成 OPT-001/002/003/004/006；新增冒烟测试与 `scripts/env.sh`，同步探针文档与定位 | `bash build.sh cli/py`、`test_decoder_smoke` 2 passed（未设样本 2 skipped）、skill pytest 2 passed、`source scripts/env.sh` 后 `ldd` 无 `not found`、`py_compile`、`git diff --check` 均通过 |

## 附：开发与提交约定

- 采用 Conventional Commits（中文描述），一次提交一个意图，精确 `git add`；
  类型：`feat` / `fix` / `perf` / `refactor` / `docs` / `chore` / `build` / `test`。
- 不提交构建产物与本地日志（`build/`、`temp/`、`logs/` 已在 `.gitignore`）。
- 提交前自检：`bash build.sh cli`、`bash build.sh py` 与相关测试通过；
  文档改动跑 `git diff --check`。
