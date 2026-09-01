# ascend_decoder — 昇腾硬解码取帧工具

基于 FFmpeg 的取帧工具：使用**昇腾硬件解码器**（`h264_ascend` / `h265_ascend`）解码本地视频或 RTSP 流，把画面保存为 JPEG 图片，并**按保存时刻命名**。

## 功能特性

- 优先使用昇腾硬件解码（H.264 → `h264_ascend`，H.265 → `h265_ascend`），无硬解时自动回退软解
- 支持本地视频文件与 RTSP 流（`rtsp://`），RTSP 断线自动重连
- 图片按保存时刻命名：`YYYYMMDD_HHMMSS_mmm_seq.jpg`
- JPEG 输出用 FFmpeg 内置 `mjpeg` 编码器，无第三方依赖
- 实时显示解码耗时统计：累计解码耗时、平均每帧耗时（ms）、解码速率（fps）
- 可选保存间隔、张数上限、JPEG 质量、RTSP 传输协议

## 依赖

- FFmpeg 开发库：`libavcodec` / `libavformat` / `libavutil` / `libswscale`
- CMake >= 3.10，GCC（C++11）
- 昇腾硬解需 FFmpeg 已编译昇腾支持（含 `h264_ascend` / `h265_ascend` 解码器）

Ubuntu 安装 FFmpeg 开发库：

```bash
apt install -y libavcodec-dev libavformat-dev libavutil-dev libswscale-dev
```

## 构建

```bash
bash build.sh
```

生成可执行文件 `./ascend_decoder`。

## pybind11 模块：py_videodec.so（替代旧 py_videodec）

`src/py_videodec_bind.cpp` 用 pybind11 把同一套昇腾硬解逻辑封装成 `py_videodec` 模块，
**API 与旧 `py_videodec` 兼容**，可直接替换（如 `/app/ascend/cpp-libs/py_videodec.so`）：

```python
import py_videodec
decoder = py_videodec.RtspDecoder(
    url, decoder_type=0, timeout_reconnect=50, target_fps=1.0,
    only_key_frame=0, device_id=0, output_width=0, output_height=0)
frame = decoder.decode_frame()   # numpy uint8 BGR (H,W,3)，空帧返回 None
decoder.release()
```

**关键修复**：打开 RTSP 时**不设置 `allowed_media_types`**（FFmpeg 默认建全部轨）。
旧 py_videodec 被限制为 `allowed_media_types=video`，只 SETUP 视频轨，导致海康
openUrl 网关在 PLAY 阶段返回 500（网关要求 SDP 里所有轨都 SETUP 完才放行）。
本实现建双轨，PLAY 即放行（详见 `docs/rtsp_play500/README.md`）。

### 构建（容器内）

```bash
bash build_py.sh
```

产物：`./py_videodec.cpython-38-aarch64-linux-gnu.so`（/data 挂载进容器，可在容器内编译）。

### 运行依赖

- `LD_LIBRARY_PATH` 需含：`/app/ffmpeg-ascend/lib`、昇腾运行库
  （`source /home/supervisor/Ascend/nnrt/set_env.sh` 并补
  `/home/supervisor/Ascend/nnrt/latest/aarch64-linux/devlib`）。
- `PYTHONPATH` 需含模块所在目录。
- 解码器选择环境变量 `PY_VIDEODEC_DECODER`：`auto`（默认，硬解优先、失败回退软解）/
  `hw`（强制硬解）/ `sw`（强制软解）。

### 部署

把 `py_videodec.cpython-38-aarch64-linux-gnu.so` 拷贝到目标机 PYTHONPATH 目录
（如 `/app/ascend/cpp-libs/`）替换旧 `py_videodec.so`，确认 `LD_LIBRARY_PATH`
包含 ffmpeg-ascend 与昇腾运行库后重启业务即可。`decoder.py` 无需改动。

### 压测：60 路并发 + 断流注入（test/stress_decode.py）

```bash
# 盒子真实多路（每行一个 openUrl）
python3 test/stress_decode.py --urls-file url.txt --streams 60 \
    --runtime 600 --inject-every 30 --decoder auto --device-id 0

# 本地（同一路 RTSP，多路并发），配合 mediamtx + rtsp_pusher
python3 test/stress_decode.py --url rtsp://127.0.0.1:8554/live3 \
    --streams 60 --target-fps 2 --runtime 150 --inject-every 20 --decoder sw
```

- `--inject-every N`：每 N 秒强制重建一部分解码器（`--inject-ratio` 比例）模拟断流；
  网络级断流可配合重启 mediamtx / 掐摄像头触发内部带退避重连。
- 输出：每路出帧数、错误数、重建数、全程 RSS（含峰值/增长）。
- 容器内实测（60 路软解，150s）：**60/60 出帧、0 错误、126 次重建**，RSS 稳定在
  350~385MB（60 路软解 + 60 线程稳态占用），重建循环不产生额外增长；单路反复
  构造/释放 50~60 次 RSS 仅 +0.5~2MB。盒子硬解场景占用通常更低。
- 注意：长时间观察 RSS 有 ~0.2MB/s 级轻微上漂，属 glibc malloc arena 缓存，非逐帧
  泄漏；建议盒子上跑 2h soak 观察是否收敛。

### 多路（~60 路）与断流重连

- `decode_frame()` 内部自动重连：断流后带退避（1s 起、封顶 5s）重连，重连预算由
  `timeout_reconnect` 推导（如 50 → 5 次）；预算耗尽后抛 `RuntimeError`，交由上层
  `decoder.py` 指数退避整体重建解码器。
- 已修复的健壮性问题：
  - `avcodec_receive_frame` 得到的帧 `av_frame_unref` 释放引用（否则长跑内存泄漏）；
  - 重连耗尽后 `ifmt_` 为空的空指针崩溃（改为走重连/抛异常）；
  - 无退避的重连风暴；`decode_frame`/`release` 加互斥锁（防并发释放崩溃）；
  - `avformat_network_init/deinit` 多实例引用计数；
  - **构造函数释放 GIL**：RTSP 打开/解码器初始化耗时数秒，若持 GIL，60 路同时构造会
    在 GIL 上串行排队，导致启动极慢甚至主线程饿死。
- 容器内验证（软解路径）：2000 帧解码 RSS 平稳；50~60 次构造/释放 RSS 仅 +0.5~2MB
  （无泄漏）；EOF 优雅返回 `None`；多实例并发无异常。
- 日志：`PY_VIDEODEC_VERBOSE=1` 打印解码器信息；默认 FFmpeg 日志只保留 ERROR，
  避免 60 路重连时刷屏。`PY_VIDEODEC_DECODER=auto|hw|sw` 选择软硬解。

## 使用

```bash
# 解码本地文件，每秒保存 1 张到默认目录 captures/
./ascend_decoder -i video.mp4

# 解码 RTSP 流，保存到 shots/，间隔 2 秒
./ascend_decoder -i rtsp://127.0.0.1:8554/live3 -o shots -f 2

# 保存前 10 帧（每帧都存）
./ascend_decoder -i video.mp4 -f 0 -n 10

# 强制昇腾硬解（找不到硬解则报错退出）
./ascend_decoder -i video.mp4 --hw -v

# 手动指定 JPEG 质量（1-31，越小越清晰）与 UDP 传输
./ascend_decoder -i rtsp://127.0.0.1:8554/live -q 3 -t udp
```

### 命令行参数

| 参数 | 说明 | 默认值 |
|------|------|--------|
| `-i, --input` | 输入：本地视频文件 或 `rtsp://` 地址 | 必填 |
| `-o, --output` | 图片保存目录（自动创建） | `captures` |
| `-f, --interval` | 保存间隔（秒），`0` = 每帧保存 | `1` |
| `-n, --max` | 最多保存张数，`0` = 不限 | `0` |
| `-q, --quality` | JPEG 质量 1-31，越小越清晰 | `2` |
| `-t, --transport` | RTSP 传输协议（`tcp` / `udp`） | `tcp` |
| `--hw` | 强制昇腾硬解 | 关闭 |
| `-v, --verbose` | 显示解码器等详细信息 | 关闭 |
| `-h, --help` | 显示帮助 | — |

## 图片命名

按保存时刻生成文件名（含毫秒与序号，避免重名）：

```text
captures/20260901_143523_012_0000.jpg
         └─ 年 月 日 时 分 秒 毫秒 序号
```

## 工作原理

1. 打开输入并探测流信息，找到视频流
2. 按编码类型选择解码器：优先 `h264_ascend` / `h265_ascend`，否则回退软解（`--hw` 可强制）
3. 创建 FFmpeg 内置 MJPEG 编码器，配置 `swscale` 完成 解码格式 → JPEG 格式 转换
4. 主循环：读包 → 硬解 → 按保存间隔截帧 → 转码 JPEG → 按保存时间命名写文件
5. RTSP 断线自动重连（默认最多 3 次）
6. `Ctrl+C` 安全退出并打印统计

## 项目结构

```text
ascend_decoder/
├── src/
│   └── ascend_decoder.cpp   # 主程序源码
├── CMakeLists.txt           # CMake 构建配置
├── build.sh                 # 一键构建脚本
├── build/                   # 构建产物（不纳入版本管理）
└── README.md
```
