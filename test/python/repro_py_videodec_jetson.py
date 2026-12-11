#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
用 py_videodec（Jetson nvmpi FFmpeg）直接复现线上 PLAY 500
=====================================================

目的
----
线上 36 路失败报错是 `method PLAY failed: 500`，而标准 RTSP 客户端（TCP）
48 路全成功。要确认是不是 py_videodec（Jetson nvmpi 定制 FFmpeg）与海康 openUrl
网关的兼容问题，就必须用 py_videodec 本身来打开流 —— 外部 ffmpeg 二进制
行为不同，测不了。

本脚本：
1. 读取摄像头 indexCode（默认 url.txt）
2. 逐个现申请动态 URL（与线上 decoder.py 完全一致）
3. 用 py_videodec.RtspDecoder 打开，并尝试读帧
4. 输出：成功出帧 / 打开失败（是否 PLAY 500）

用法
----
# 停掉线上程序后，串行测 url.txt 前 10 个摄像头：
python3 test/python/repro_py_videodec_jetson.py --count 10 --device-id 0

# 指定要测的摄像头 indexCode：
python3 test/python/repro_py_videodec_jetson.py --indexes 000384,000385 --device-id 0

# 单路持续解码 5 分钟（默认时长），并每隔 2 秒保存一帧 JPEG 核对真实出图：
python3 test/python/repro_py_videodec_jetson.py --count 1 --duration 300 --save-dir /tmp/shots

# 只存图、缩短时长快速验证：
python3 test/python/repro_py_videodec_jetson.py --count 1 --duration 30 \
    --save-dir /tmp/shots --save-interval 5

# 直接指定一个 RTSP URL（跳过 indexCode 现申请）：
python3 test/python/repro_py_videodec_jetson.py \
    --url rtsp://10.201.1.53:554/openUrl/xxxx --duration 60 --save-dir /tmp/shots

注意
----
* 必须在 Jetson 盒子上运行（能 import py_jetson_decoder、有 nvmpi 环境）。
* 测试会真实占用 nvmpi 硬解资源，请先停掉线上程序，避免争抢。
* 串行执行（一路开完释放再开下一路），避免并发干扰。
"""

import argparse
import os
import sys
import time
from datetime import datetime
from urllib.parse import urlsplit, urlunsplit

try:
    import cv2
except ImportError:  # 不保存图片时无需 cv2
    cv2 = None

BASE = os.path.dirname(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
if BASE not in sys.path:
    sys.path.insert(0, BASE)

import py_jetson_decoder as py_videodec  # noqa: E402  Jetson nvmpi 封装，与线上 decoder.py 相同


def rewrite_url_to_proxy(url, proxy_port):
    """把 openUrl 的 host:port 替换为 127.0.0.1:proxy_port（走记录代理）。"""
    p = urlsplit(url)
    return urlunsplit((p.scheme, f"127.0.0.1:{proxy_port}", p.path, p.query, ""))


def load_indexes(path):
    with open(path, "r", encoding="utf-8") as f:
        return [line.strip() for line in f if line.strip()]


def test_one(index_code, api, device_id, first_frame_timeout=10.0, proxy_port=None,
             duration=300.0, save_dir=None, save_interval=2.0, url=None,
             target_fps=2.0):
    """现申请 URL（或 --url 直接传入）并用 py_videodec 连续解码 duration 秒，
    可每隔 save_interval 秒把一帧保存为 JPEG，用于核对画面真实出图。
    target_fps=0 表示不节流、全速消费（socket 不积压，画面更接近实时）。"""
    if url is None:
        url = api.get_cameras_preview_url(index_code)
        if not url:
            return index_code, "-", "申请URL失败", ""
    if proxy_port:
        url = rewrite_url_to_proxy(url, proxy_port)
    if save_dir:
        os.makedirs(save_dir, exist_ok=True)
    decoder = None
    try:
        # 与 decoder.py 相同的构造参数：
        # RtspDecoder(url, decoder_type=0(rtsp), timeout_reconnect=50,
        #             decoderFps, only_key_frame=0, decoder_device_id)
        decoder = py_videodec.RtspDecoder(
            url, 0, 50, target_fps, 0, device_id
        )
        # 先等首帧，确认真的出图（不是只建会话）
        deadline = time.time() + first_frame_timeout
        first = False
        while time.time() < deadline:
            frame = decoder.decode_frame()
            if frame is None or getattr(frame, "size", 0) == 0:
                time.sleep(0.01)
                continue
            first = True
            break
        if not first:
            return index_code, url, "打开成功但未出帧", ""

        # 持续解码 duration 秒（可定期保存图片）
        frames = 1
        saved = 0
        last_save = time.time()
        end = time.time() + max(0.0, float(duration))
        while time.time() < end:
            try:
                frame = decoder.decode_frame()
            except Exception as exc:  # noqa: BLE001  断流重连失败等
                return index_code, url, f"出帧x{frames}后异常", str(exc)
            if frame is None or getattr(frame, "size", 0) == 0:
                time.sleep(0.01)
                continue
            frames += 1
            if save_dir and cv2 is not None and (time.time() - last_save >= save_interval):
                last_save = time.time()
                ts = datetime.now().strftime("%Y%m%d_%H%M%S_%f")[:-3]
                path = os.path.join(save_dir, f"{index_code}_{ts}.jpg")
                try:
                    cv2.imwrite(path, frame)
                    saved += 1
                except Exception:
                    pass
        return index_code, url, f"成功出帧 x{frames} 保存{saved}张", ""
    except Exception as exc:  # noqa: BLE001
        msg = str(exc)
        if "500" in msg or "5XX" in msg or "PLAY failed" in msg:
            kind = "PLAY500(与线上一致)"
        elif "InitRtspClientInstance failed" in msg:
            kind = "Init失败"
        else:
            kind = "其他"
        return index_code, url, f"失败[{kind}]", msg
    finally:
        if decoder is not None:
            try:
                decoder.release()
            except Exception:
                pass


def main():
    parser = argparse.ArgumentParser(
        description="用 py_videodec 复现线上 PLAY 500"
    )
    parser.add_argument(
        "--index-file", default=os.path.join(BASE, "url.txt"),
        help="每行一个 indexCode 的文件（默认 url.txt）",
    )
    parser.add_argument(
        "--indexes", default=None,
        help="逗号分隔的 indexCode（优先于 --index-file）",
    )
    parser.add_argument(
        "--count", type=int, default=10, help="只测前 N 个（默认 10）"
    )
    parser.add_argument(
        "--device-id", type=int, default=0,
        help="硬解设备号 decoder_device_id（nvmpi 单设备，忽略；默认 0）",
    )
    parser.add_argument(
        "--timeout", type=float, default=10.0,
        help="每路首帧等待超时秒数（默认 10）",
    )
    parser.add_argument(
        "--duration", type=float, default=300.0,
        help="每路持续解码秒数（默认 300=5 分钟）",
    )
    parser.add_argument(
        "--save-dir", default=None,
        help="保存解码帧为 JPEG 的目录（不填则不保存）",
    )
    parser.add_argument(
        "--save-interval", type=float, default=2.0,
        help="保存图片间隔秒数（默认 2）",
    )
    parser.add_argument(
        "--proxy-port", type=int, default=None,
        help="把 openUrl 改走本地 RTSP 记录代理端口（配合 tests/rtsp_proxy_log.py），"
        "用于查看 py_videodec 发出的完整报文",
    )
    parser.add_argument(
        "--url", default=None,
        help="直接指定一个 RTSP URL 测试（跳过 indexCode 现申请，优先于 --indexes）",
    )
    parser.add_argument(
        "--fps", type=float, default=2.0,
        help="取帧节流帧率 decoderFps；0 = 不节流全速消费（更实时，默认 2）",
    )
    args = parser.parse_args()

    if args.save_dir and cv2 is None:
        print("!! 未安装 cv2，无法保存图片，已关闭保存（--save-dir 忽略）", file=sys.stderr)
        args.save_dir = None

    # 待测项列表：(index_code, url)。url 为 None 时在 test_one 内现申请。
    if args.url:
        items = [("direct", args.url)]
    else:
        from modules.utils.hik_rtsp import hik_api_init
        if args.indexes:
            codes = [x.strip() for x in args.indexes.split(",") if x.strip()]
        else:
            codes = load_indexes(args.index_file)
        items = [(c, None) for c in codes]
    if args.count and len(items) > args.count:
        items = items[: args.count]

    print(f"py_videodec: {py_videodec.__file__}")
    print(
        f"共 {len(items)} 路" + ("（--url 直连）" if args.url else "")
        + f"，device_id={args.device_id}，首帧超时 {args.timeout}s，"
        f"每路持续 {args.duration:.0f}s，保存图片: "
        + (f"{args.save_dir}(每{args.save_interval:.0f}s/张)" if args.save_dir else "关")
    )
    print()

    api = None if args.url else hik_api_init()
    ok = fail = 0
    fail_details = []
    for i, (idx, fixed_url) in enumerate(items, 1):
        code, url, status, detail = test_one(
            idx, api, args.device_id, args.timeout, args.proxy_port,
            args.duration, args.save_dir, args.save_interval, url=fixed_url,
            target_fps=args.fps,
        )
        if "成功" in status or "打开成功" in status:
            ok += 1
        else:
            fail += 1
            fail_details.append((code, url, status, detail))
        print(f"[{i:>2}/{len(items)}] {code}  {status}")
        if detail:
            print(f"          -> {detail}")

    print("\n" + "=" * 64)
    print(f"成功: {ok} | 失败: {fail}")
    if fail:
        play500 = sum(1 for _, _, s, _ in fail_details if "PLAY500" in s)
        print(f"其中 PLAY500(与线上一致): {play500}")
        print("-" * 64)
        for code, url, status, detail in fail_details:
            print(f"{code}  {status}  {url}")
    if ok > 0 and fail == 0:
        print("结论: py_videodec 全部能打开出帧，未复现线上 500 —— 需再排查。")
    elif fail > 0:
        print("结论: py_videodec 打开失败，已复现线上现象 → 是 py_videodec(Jetson nvmpi FFmpeg) 与网关兼容问题。")
    print("=" * 64)


if __name__ == "__main__":
    main()
