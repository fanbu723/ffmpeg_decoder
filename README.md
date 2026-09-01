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
