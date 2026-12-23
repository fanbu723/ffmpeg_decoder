#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
并发硬解通道上限探针：同时开 N 路，统计每路是否昇腾硬解（used_hw），
用于找到 310P3 等型号单 device 的 VDEC 硬解通道拐点。

定位：用于硬解通道 / channel_id 并发验证（并发开流、阶梯保持、watch 延迟目测）；
容量 / 延迟 / 内存 / 设备利用率的综合测量用 probe_ascend_capacity.py。

用法（盒子上，在业务目录运行以 import modules/现申请 indexCode）：
  # 方式 A：同一个 URL 并发开 N 路（最快，每路占 1 个 vdec channel）
  python3 test/probe_hw_concurrency.py --url "rtsp://10.201.1.53:554/openUrl/xxxx" \
      --streams 8 --device-id 0

  # 方式 B：现申请不同摄像头 indexCode（更接近真实，需业务 modules）
  python3 test/probe_hw_concurrency.py --indexes 0001,0002,... --streams 16 --device-id 1

  # 方式 C（最贴近生产 24h 常驻）：阶梯保持测试 -- 开一条保一条（不释放）逐路加到上限。
  # 同一 device 各路自动分配递增 channel_id（0,1,2,...），避开插件默认共用 channel 0 冲突。
  python3 test/probe_hw_concurrency.py --index-file url.txt --devices 0,1 \
      --ladder --batch 1 --rounds 24 --batch-gap 3

  # 方式 D（目测实际延迟）：拉 1 路连续解码并定时存帧，图内左上角叠加本机接收时刻，
  # 与画面里可见的时钟/相机OSD 对比即端到端延迟（Ctrl-C 结束）
  python3 test/probe_hw_concurrency.py --url "rtsp://..." --watch \
      --device-id 0 --save-dir /tmp/lat --save-interval 1
  #   --watch 也可用 --index-file/--indexes 取一路（--watch-idx 选第几路，默认第 0 路）
  python3 test/probe_hw_concurrency.py --index-file url.txt --watch \
      --watch-idx 0 --device-id 0 --save-dir /tmp/lat --duration 30
  # 方式 E（全部路同时看延迟）：打开 index-file/indexes 的全部路，每路按 device 分配递增
  # channel_id 并保持，各自每 --save-interval 存一帧到 --save-dir，共 --duration 秒
  python3 test/probe_hw_concurrency.py --index-file url.txt --watch-all \
      --devices 0,1 --save-dir /tmp/lat --save-interval 1 --duration 30

说明：
  - 方式 A/B：每路并发：申请 URL -> 构造 RtspDecoder -> 等 1 帧 -> 记录 used_hw/decoder_name -> 释放
    （测的是"创建吞吐"，会受瞬时竞争/建拆抖动影响）
  - Auto 下硬解失败会回退软解（used_hw=False 且 decoder_name=hevc/h264）
  - 方式 C：硬解实例全程保持打开、持续解码（不释放），打印每路分辨率，结束时对保持中的
    硬解实例采 2s 实际解码帧率（fps≈源帧率=能实时）-> 区分"VDEC 吞吐不够"vs"常驻通道数上限"
  - ★关键实测结论（310P3，双 device 0/1，1920x1080 H.264/H.265）：
    * 若【不指定 channel_id】：ffmpeg-ascend 插件所有实例默认共用同一 channel_id（=0）
      -> 同一 device 上第 2 路硬解 create 失败(-1610252284)，表现为"每 device 仅 1 路活跃"。
      之前"创建即释放"测出的 11/device 是串行复用 channel 0 的假象，非稳态容量。
    * 显式给同一 device 每路分配【递增 channel_id（0,1,2,...）】：阶梯保持逐路加到 24/device
      全硬解、0 回退、全程保持、每路仍 ~21-27fps 实时（48 路同时常驻，未探到上限）。
    * 结论：310P3 多路硬解本身没问题，只要同一 device 各路 channel_id 不同即可
      （RtspDecoder(url,...,device_id, channel_id=N)，不同 device 各自从 0 起）。
"""
import argparse
import os
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime

try:
    import py_videodec as pyv
except ImportError:
    # 本地构建产物在 build/；盒子通常已配 PYTHONPATH
    _base = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    for _p in (os.path.join(_base, "build"), _base):
        if _p not in sys.path:
            sys.path.insert(0, _p)
    import py_videodec as pyv


def open_one(url, device_id, idx, stagger_ms=0):
    """并发单路：构造解码器并取 1 帧，返回 (idx, device, hw/sw/err, decoder_name, frames, errmsg)。
    stagger_ms>0 时按 idx 错峰启动（避免同一瞬间全部冲击 DVPP 通道创建）。"""
    if stagger_ms > 0:
        time.sleep(idx * stagger_ms / 1000.0)
    t0 = time.time()
    try:
        dec = pyv.RtspDecoder(url, 0, 50, 0, 0, device_id)
        frames = 0
        deadline = time.time() + 8.0
        while time.time() < deadline:
            f = dec.decode_frame()
            if f is not None and getattr(f, "size", 0):
                frames += 1
                break
        hw = dec.used_hw()
        name = dec.decoder_name()
        dec.release()
        return idx, device_id, ("hw" if hw else "sw"), name, frames, round(time.time() - t0, 2), None
    except Exception as exc:  # 构造/解码失败（含硬解彻底失败等）
        return idx, device_id, "err", "", 0, round(time.time() - t0, 2), str(exc)[:120]


def load_indexes(path):
    with open(path, "r", encoding="utf-8") as f:
        return [ln.strip() for ln in f if ln.strip()]


def load_url_file(path):
    """每行一个 URL（忽略空行与 # 注释）。"""
    urls = []
    with open(path, "r", encoding="utf-8") as f:
        for ln in f:
            ln = ln.strip()
            if ln and not ln.startswith("#"):
                urls.append(ln)
    return urls


def _maybe_url_list(value):
    """--url 既可传单个 RTSP URL，也可传每行一个 URL 的文件路径（如 temp/rtsp_url）。"""
    if not value:
        return []
    if not value.startswith(("rtsp://", "rtsps://", "http://", "https://")) \
            and os.path.isfile(value):
        urls = load_url_file(value)
        if not urls:
            sys.exit("URL 文件为空: %s" % value)
        return urls
    return [value]


def resolve_urls(args, needed=None):
    """取扁平 url 列表：--url 时循环；indexCode 模式逐个现申请（可截断到 needed 条）。"""
    urls = []
    if args.url:
        urls = _maybe_url_list(args.url)
        if needed:
            urls = urls[:needed]
    else:
        try:
            from modules.utils.hik_rtsp import hik_api_init
        except ImportError:
            sys.exit("需在业务目录运行以 import modules.utils.hik_rtsp，或用 --url")
        api = hik_api_init()
        if args.indexes:
            codes = [x.strip() for x in args.indexes.split(",") if x.strip()]
        else:
            codes = load_indexes(args.index_file)
        if needed:
            codes = codes[:needed]
        for c in codes:
            u = api.get_cameras_preview_url(c)
            if u:
                urls.append(u)
    if not urls:
        sys.exit("未取到任何可用 url")
    return urls


def measure_fps(dec, seconds=2.0):
    """对保持中的解码器做短时全速取帧，估算其后台实际解码帧率（fps）。
    decode_frame 每次返回一个新帧（等待新 seq），计数≈后台 worker 产出帧率。"""
    n = 0
    t_end = time.time() + seconds
    while time.time() < t_end:
        f = dec.decode_frame()
        if f is not None and getattr(f, "size", 0):
            n += 1
    return round(n / seconds, 1)


def _make_dec(url, device_id, chn, target_fps=0.0, decode_mode=0):
    """构造 RtspDecoder。
    chn>=0 → 显式 vdec channel_id；decode_mode: 0=全解 1=仅I/P(丢B) 2=仅关键帧I。
    旧 .so 不支持相应参数时自动降级（仅保留支持的那部分）并提示。"""
    base = (url, 0, 50, target_fps, 0, device_id)

    def _try(kw):
        return pyv.RtspDecoder(*base, **kw)

    kw = {}
    if chn >= 0:
        kw["channel_id"] = chn
    if decode_mode is not None and decode_mode >= 0:
        kw["decode_mode"] = decode_mode
    if kw:
        try:
            return _try(kw)
        except TypeError:
            kw.pop("decode_mode", None)   # 旧 .so 可能只支持 channel_id
            if kw:
                try:
                    return _try(kw)
                except TypeError:
                    pass
            print("  [提示] 当前 py_videodec.so 不支持 channel_id/decode_mode 参数，"
                  "请部署新版 .so 后重测", file=sys.stderr)
    return pyv.RtspDecoder(*base)


def ladder_open_one(url, device_id, chn, decode_mode=0, target_fps=0.0):
    """开一路并保持：等能出一帧即返回 (device, kind, name, w, h, cost, dec|None, err)。
    硬解实例由调用方持有（不 release），模拟生产常驻解码；w/h 为输出帧尺寸≈源分辨率。
    chn>=0 时给该实例指定 vdec channel_id（同一 device 各路需不同，避开默认 channel 0 冲突）。
    decode_mode/target_fps 透传，便于测稀疏/限速模式下的容量（默认全解不限速）。"""
    t0 = time.time()
    dec = None
    w = h = 0
    try:
        dec = _make_dec(url, device_id, chn, target_fps=target_fps,
                        decode_mode=decode_mode)
        deadline = time.time() + 8.0
        while time.time() < deadline:
            f = dec.decode_frame()
            if f is not None and getattr(f, "size", 0):
                try:
                    w, h = int(f.shape[1]), int(f.shape[0])
                except Exception:
                    pass
                break
        kind = "hw" if dec.used_hw() else "sw"
        name = dec.decoder_name()
        return device_id, kind, name, w, h, round(time.time() - t0, 2), dec, None
    except Exception as exc:
        if dec is not None:
            try:
                dec.release()
            except Exception:
                pass
        return device_id, "err", "", 0, 0, round(time.time() - t0, 2), None, str(exc)[:120]


def main_ladder(args, devices):
    """阶梯保持测试：逐轮每 device 新增 --batch 路并全程 HOLD（不释放），
    直到某 device 连续 2 轮无新增硬解 -> 其稳态常驻 VDEC 上限（生产 24h 常驻撞的墙）。
    打印每路源分辨率(wxh)；结束时对保持中的硬解实例测实际解码帧率，判断是
    "VDEC 吞吐不够"还是"每 device 只允许极少数常驻通道"。建议 --batch 1 逐路加。"""
    batch, rounds, gap = args.batch, args.rounds, args.batch_gap
    need_total = rounds * batch * len(devices)
    pool = resolve_urls(args, needed=need_total)
    if len(pool) < need_total:
        print(f"注意：url 池仅 {len(pool)} 条 < 需 {need_total} 条，将循环复用"
              f"（同 URL 并发 N 路也能各占一个 vdec channel）")
    queues = {d: [] for d in devices}
    src = 0
    for i in range(need_total):
        queues[devices[i % len(devices)]].append(pool[src % len(pool)])
        src += 1

    counts = {d: {"hw": 0, "sw": 0, "err": 0} for d in devices}
    held = []  # 保持打开的硬解实例: (dev, name, w, h, dec)
    chn_next = {d: 0 for d in devices}  # 每 device 下一个要用的 vdec channel_id（从 0 递增）
    print(f"阶梯保持测试：每 device 每轮新增 {batch} 路，批次间隔 {gap}s，最多 {rounds} 轮。\n"
          f"硬解实例将全程保持打开并持续解码（不释放），用于测稳态常驻上限。\n"
          f"每 device 各路显式分配递增 vdec channel_id（0,1,2,...），规避插件默认共用 channel 0 的冲突。")
    t0 = time.time()
    zero_rounds = {d: 0 for d in devices}  # 连续无新增硬解的轮数
    for rnd in range(1, rounds + 1):
        new_hw = {d: [] for d in devices}
        batch_res = []
        with ThreadPoolExecutor(max_workers=max(batch * len(devices), 1)) as ex:
            futs = []
            for d in devices:
                for _ in range(batch):
                    if queues[d]:
                        futs.append(ex.submit(ladder_open_one, queues[d].pop(0), d,
                                              chn_next[d], args.decode_mode, 0.0))
                        chn_next[d] += 1
            for f in as_completed(futs):
                batch_res.append(f.result())
        for dev, kind, name, w, h, cost, dec, err in batch_res:
            if kind == "hw":
                counts[dev]["hw"] += 1
                held.append((dev, name, w, h, dec))
                new_hw[dev].append(f"{w}x{h}" if w else name)
            elif kind == "sw":
                counts[dev]["sw"] += 1
                if dec is not None:       # 软解不占 vdec 通道，释放省 CPU
                    try:
                        dec.release()
                    except Exception:
                        pass
            else:
                counts[dev]["err"] += 1
                if err:
                    print(f"  [dev{dev}] 异常: {err}")
        parts = "  ".join(
            f"dev{d}: 硬解 {counts[d]['hw']} (本轮+{len(new_hw[d])} {new_hw[d]}) | "
            f"软解 {counts[d]['sw']} | 失败 {counts[d]['err']}"
            for d in devices)
        print(f"[第 {rnd:>2} 轮 保持中 hw 实例={len(held)}] {parts}")
        for d in devices:
            zero_rounds[d] = zero_rounds[d] + 1 if not new_hw[d] else 0
        # 提前结束：所有 device 累计已有硬解 且 连续 2 轮无新增
        if all(zero_rounds[d] >= 2 and counts[d]["hw"] > 0 for d in devices):
            print("所有 device 已连续 2 轮无新增硬解，视为达常驻上限，提前结束。")
            break
        if rnd < rounds:
            time.sleep(gap)
    print("-" * 72)
    for d in devices:
        print(f"device {d}: 稳态常驻硬解 = {counts[d]['hw']} 路 | "
              f"软解 {counts[d]['sw']} | 失败 {counts[d]['err']}")
    nhw = sum(counts[d]["hw"] for d in devices)
    print(f"合计常驻硬解 {nhw} 路 | 用时 {time.time() - t0:.1f}s")
    if held:
        print("保持中的硬解实例实际解码帧率(2s 采样)与分辨率：")
        for dev, name, w, h, dec in held:
            try:
                fps = measure_fps(dec, 2.0)
                print(f"  dev{dev}  {name}  {w}x{h}  ~{fps} fps")
            except Exception as exc:
                print(f"  dev{dev}  {name}  {w}x{h}  fps 采样失败: {str(exc)[:80]}")
        print("判读：若 fps 稳定≈源帧率(如 25)且从第 2 路起就建不了硬解，瓶颈在每 device 常驻通道/"
              "解码实例数或分辨率吞吐，需按常驻上限分配；若多路能同时保持且 fps 均正常，则之前"
              "4 路同开仅 1 路硬解是瞬时创建竞争，逐路加/加大间隔可提升常驻硬解。")
    print("释放保持中的硬解实例 ...")
    for dev, name, w, h, dec in held:
        try:
            dec.release()
        except Exception:
            pass
    print("完成。")


def _overlay_text(img, lines, scale=1.0):
    """在 BGR 帧左上角叠加多行文本（黑底白字，就地绘制）。"""
    import cv2
    x, y = 12, 26
    thickness = 2
    font = cv2.FONT_HERSHEY_SIMPLEX
    for text in lines:
        cv2.putText(img, text, (x + 1, y + 1), font, scale, (0, 0, 0),
                    thickness + 1, cv2.LINE_AA)
        cv2.putText(img, text, (x, y), font, scale, (255, 255, 255),
                    thickness, cv2.LINE_AA)
        y += int(30 * scale)
    return img


def _save_latency_frame(dec, frame, dev, chn, idx, save_dir):
    """把当前帧存为 JPEG，左上角叠加本机接收时刻：
    画面里可见的时钟/相机 OSD 与之相减即端到端实际延迟。"""
    try:
        import cv2
    except Exception:
        print("  [提示] 本机无 cv2，无法保存图片", file=sys.stderr)
        return None
    tm = datetime.now()
    ts = tm.strftime("%Y%m%d_%H%M%S_%f")[:-3]
    hhmmss = tm.strftime("%H:%M:%S.") + f"{tm.microsecond // 1000:03d}"
    name = f"lat_dev{dev}_ch{chn}_{ts}.jpg"
    path = os.path.join(save_dir, name)
    try:
        img = frame.copy()
        kind = "硬解" if dec.used_hw() else "软解"
        _overlay_text(img, [
            f"recv(本机) {hhmmss}  dev{dev} ch{chn} {kind}",
            f"frame#{idx}",
        ])
        cv2.imwrite(path, img)
    except Exception as exc:
        print(f"  [保存失败] {path}: {exc}", file=sys.stderr)
        return None
    return path


def main_watch(args):
    """拉 1 路连续解码，按 --save-interval 定时把最新帧存为 JPEG（叠加本机接收时刻），
    与画面可见时钟/OSD 对比即可目测端到端实际延迟。Ctrl-C 结束。
    源取 --url；或用 --index-file/--indexes + --watch-idx 指定第几路（默认第 0 路）。"""
    if args.url:
        us = _maybe_url_list(args.url)
        watch_url = us[args.watch_idx % len(us)]
    else:
        urls = resolve_urls(args, needed=args.watch_idx + 1)
        if not urls:
            sys.exit("--watch 未取到可用 url")
        watch_url = urls[args.watch_idx % len(urls)]
    save_dir = args.save_dir
    if save_dir:
        os.makedirs(save_dir, exist_ok=True)
    dev, chn = args.device_id, args.channel_id
    t0 = time.time()
    print(f"[watch] 拉取: {watch_url}")
    dec = _make_dec(watch_url, dev, chn, args.worker_fps, args.decode_mode)
    hw = dec.used_hw()
    print(f"[watch] dev{dev} ch{chn} 解码器={dec.decoder_name()}"
          f"({'硬解' if hw else '软解'})"
          f"  存帧目录={save_dir or '(未保存)'} 间隔={args.save_interval}s"
          f"  时长={args.duration if args.duration > 0 else '不限'}(Ctrl-C 结束)")
    nframes = 0
    win_frames = 0
    win_t0 = time.time()
    last_save = 0.0
    saved = 0
    try:
        while True:
            if args.duration > 0 and time.time() - t0 >= args.duration:
                break
            f = dec.decode_frame()
            if f is None or getattr(f, "size", 0) == 0:
                time.sleep(0.01)
                continue
            nframes += 1
            win_frames += 1
            now = time.time()
            if save_dir and now - last_save >= args.save_interval:
                last_save = now
                path = _save_latency_frame(dec, f, dev, chn, nframes, save_dir)
                if path:
                    saved += 1
                    print(f"[watch] 已存 {os.path.basename(path)}  接收时刻已叠在图内，"
                          f"对比画面时钟即延迟")
            if now - win_t0 >= 5.0:
                print(f"[watch] dev{dev} 已解 {nframes} 帧，"
                      f"近5s ~{win_frames / (now - win_t0):.1f} fps")
                win_frames = 0
                win_t0 = now
    except KeyboardInterrupt:
        print("\n[watch] 收到 Ctrl-C")
    finally:
        try:
            dec.release()
        except Exception:
            pass
    print(f"[watch] 结束：共解 {nframes} 帧，保存 {saved} 张，"
          f"用时 {time.time() - t0:.1f}s")


def main_watch_all(args, devices):
    """打开 index-file/indexes 的全部路（--url 则开 --streams 路同 url），每路一个线程
    持续解码（同 device 各路分配递增 channel_id 以解锁多路硬解），各自按 --save-interval
    把最新帧存到 --save-dir 共 --duration 秒，用于同时目测各路端到端延迟。"""
    if args.url:
        pool = _maybe_url_list(args.url)
        count = max(1, args.streams)
    else:
        try:
            from modules.utils.hik_rtsp import hik_api_init
        except ImportError:
            sys.exit("需在业务目录运行以 import modules.utils.hik_rtsp，或用 --url")
        api = hik_api_init()
        if args.indexes:
            codes = [x.strip() for x in args.indexes.split(",") if x.strip()]
        else:
            codes = load_indexes(args.index_file)
        pool = []
        for c in codes:   # --watch-all：全部路都开
            u = api.get_cameras_preview_url(c)
            if u:
                pool.append(u)
        count = len(pool)
    if not pool:
        sys.exit("未取到任何可用 url")
    save_dir = args.save_dir
    if save_dir:
        os.makedirs(save_dir, exist_ok=True)

    tasks = []
    chn_next = {d: 0 for d in devices}
    for i in range(count):
        dev = devices[i % len(devices)]
        tasks.append((dev, chn_next[dev], pool[i % len(pool)]))
        chn_next[dev] += 1
    print(f"[watch-all] 共 {count} 路 -> device={devices}(轮询)，"
          f"每路 channel_id 按 device 递增；存帧目录={save_dir or '(未保存)'} "
          f"间隔={args.save_interval}s 时长={args.duration if args.duration > 0 else '不限'}")

    def worker(dev, chn, url):
        label = f"dev{dev}_ch{chn}"
        t0 = time.time()
        try:
            dec = _make_dec(url, dev, chn, args.worker_fps, args.decode_mode)
            hw = dec.used_hw()
            name = dec.decoder_name()
            print(f"[watch-all] {label} 解码器={name} ({'硬解' if hw else '软解'}) {url}")
            nframes = 0
            saved = 0
            last_save = 0.0
            while True:
                if args.duration > 0 and time.time() - t0 >= args.duration:
                    break
                f = dec.decode_frame()
                if f is None or getattr(f, "size", 0) == 0:
                    time.sleep(0.01)
                    continue
                nframes += 1
                now = time.time()
                if save_dir and now - last_save >= args.save_interval:
                    last_save = now
                    path = _save_latency_frame(dec, f, dev, chn, nframes, save_dir)
                    if path:
                        saved += 1
            try:
                dec.release()
            except Exception:
                pass
            return label, hw, name, nframes, saved, None
        except Exception as exc:
            return label, False, "", 0, 0, str(exc)[:120]

    started = time.time()
    results = []
    with ThreadPoolExecutor(max_workers=len(tasks) or 1) as ex:
        futs = [ex.submit(worker, *t) for t in tasks]
        for fut in as_completed(futs):
            results.append(fut.result())
    results.sort()
    print("-" * 72)
    nhw = 0
    for label, hw, name, nframes, saved, err in results:
        if hw:
            nhw += 1
        print(f"  {label}: {'硬解' if hw else '软解'} {name:<10} 帧={nframes} 存图={saved}"
              + (f"  异常:{err}" if err else ""))
    print(f"[watch-all] 完成：共 {len(results)} 路，硬解 {nhw} 路，"
          f"全程 {time.time() - started:.1f}s，图片在 {save_dir or '(未保存)'}")


def main():
    ap = argparse.ArgumentParser(description="并发硬解通道上限探针")
    ap.add_argument("--url", default=None,
                    help="单个 RTSP URL，或每行一个 URL 的文件路径（如 temp/rtsp_url）；"
                         "--streams 并发开 N 路（无需海康 API）")
    ap.add_argument("--index-file", default=None,
                    help="每行一个 indexCode 的文件（需业务 modules.utils.hik_rtsp）")
    ap.add_argument("--indexes", default=None,
                    help="逗号分隔 indexCode（需业务 modules.utils.hik_rtsp）")
    ap.add_argument("--streams", type=int, default=8, help="并发路数（默认 8，均分到各 device）")
    ap.add_argument("--device-id", type=int, default=0, help="昇腾设备号（默认 0）")
    ap.add_argument("--devices", default=None,
                    help="逗号分隔的昇腾设备号，多核心时把路数均分，如 0,1（默认用 --device-id）")
    ap.add_argument("--stagger-ms", type=int, default=0,
                    help="错峰启动间隔(毫秒/路，默认 0=同时全开)。瞬时并发竞争时加大到 80~150 可显著提升硬解命中")
    ap.add_argument("--ladder", action="store_true",
                    help="阶梯保持模式：开一条保一条（不释放）逐批加到上限，测稳态常驻硬解容量（最贴近生产 24h 常驻）")
    ap.add_argument("--batch", type=int, default=4, help="阶梯模式每轮每 device 新增路数（默认 4）")
    ap.add_argument("--rounds", type=int, default=10, help="阶梯模式最多轮数（默认 10，单 device 最大容量≈rounds*batch）")
    ap.add_argument("--batch-gap", type=float, default=4.0,
                    help="阶梯模式轮间间隔秒（默认 4，留足建链/硬解回退重试时间）")
    ap.add_argument("--watch", action="store_true",
                    help="连续解码单路(需 --url)并定时存帧，用于目测实际延迟")
    ap.add_argument("--channel-id", type=int, default=0,
                    help="--watch 单路的 vdec channel_id（默认 0）")
    ap.add_argument("--watch-idx", type=int, default=0,
                    help="--index-file/--indexes 用于 --watch 时取第几路（0基，默认 0）")
    ap.add_argument("--watch-all", action="store_true",
                    help="打开全部路(需 --index-file/--indexes)并各自定时存帧，用于同时目测各路延迟")
    ap.add_argument("--worker-fps", type=float, default=0.0,
                    help="后台转 BGR/送槽限速 fps（watch/watch-all；0=不限速全速）。"
                         "设如 5 可验证延迟不再爬升（需新版 .so）")
    ap.add_argument("--decode-mode", choices=["all", "ip", "i"], default="all",
                    help="解码帧型：all=全解(I/P/B)；ip=仅I/P(丢B，降 VDEC 负载)；"
                         "i=仅关键帧I（需新版 .so；也可用 env PY_VIDEODEC_DECODE_MODE）")
    ap.add_argument("--save-dir", default=None,
                    help="--watch 时 JPEG 保存目录（默认不保存）")
    ap.add_argument("--save-interval", type=float, default=1.0,
                    help="--watch 时每隔多少秒存一帧（默认 1）")
    ap.add_argument("--duration", type=float, default=0.0,
                    help="--watch 运行秒数（0=直到 Ctrl-C）")
    args = ap.parse_args()
    args.decode_mode = {"all": 0, "ip": 1, "i": 2}[args.decode_mode]  # 转 0/1/2

    if not args.url and not args.indexes and not args.index_file:
        ap.error("请用 --url 或 --indexes/--index-file 提供流")

    # 要用的 device 列表（路数均分到各核心，轮询分配）
    devices = ([int(x) for x in args.devices.split(",") if x.strip()]
               if args.devices else [args.device_id])
    if not devices:
        ap.error("--devices 为空")

    if args.watch_all:
        main_watch_all(args, devices)
        return

    if args.watch:
        main_watch(args)
        return

    if args.ladder:
        main_ladder(args, devices)
        return

    # 取待测流并均分：providers = (label, url_or_None, device_id)
    # url_or_None 为 None 表示 indexCode，线程内现申请
    providers = []
    if args.url:
        urls = _maybe_url_list(args.url)
        for i in range(args.streams):
            providers.append((f"url{i % len(urls)}", urls[i % len(urls)],
                              devices[i % len(devices)]))
    else:
        try:
            from modules.utils.hik_rtsp import hik_api_init
        except ImportError:
            sys.exit("需在业务目录运行以 import modules.utils.hik_rtsp，或用 --url")
        api = hik_api_init()
        if args.indexes:
            codes = [x.strip() for x in args.indexes.split(",") if x.strip()]
        else:
            codes = load_indexes(args.index_file)
        if args.streams > 0:
            codes = codes[: args.streams]
        for i, c in enumerate(codes):
            providers.append((c, None, devices[i % len(devices)]))

    def _get_url(item):
        label, u, dev = item
        if u is None:  # indexCode
            u = api.get_cameras_preview_url(label)
        return label, u, dev

    print(f"并发 {len(providers)} 路，device 列表={devices}，"
          f"错峰={args.stagger_ms}ms/路，模块: {pyv.__file__}")

    started = time.time()
    results = []
    with ThreadPoolExecutor(max_workers=len(providers) or 1) as ex:
        futs = []
        for idx, item in enumerate(providers):
            _, u, dev = _get_url(item)
            futs.append(ex.submit(open_one, u, dev, idx, args.stagger_ms))
        for f in as_completed(futs):
            results.append(f.result())
    results.sort(key=lambda r: r[0])
    total = time.time() - started

    print("-" * 72)
    for idx, dev, kind, name, frames, cost, err in results:
        tag = "硬解" if kind == "hw" else ("软解" if kind == "sw" else "失败")
        print(f"[{idx + 1:>2}/{len(providers)}] dev{dev}  {tag:>3}  {name:<14} "
              f"帧={frames} 耗时={cost}s" + (f"  异常:{err}" if err else ""))
    print("-" * 72)
    per = {}
    for _, dev, kind, *_ in results:
        c = per.setdefault(dev, [0, 0, 0])
        if kind == "hw": c[0] += 1
        elif kind == "sw": c[1] += 1
        else: c[2] += 1
    for dev in sorted(per):
        h, s, e = per[dev]
        print(f"device {dev}: 硬解 {h} 路 | 软解 {s} 路 | 失败 {e} 路")
    nhw = sum(v[0] for v in per.values())
    print(f"合计硬解 {nhw}/{len(providers)} 路 | 全程 {total:.1f}s")
    print(f"提示：若某 device 硬解数 < 其分到的路数，即达该核心通道上限；"
          f"加大 --streams（均分到 {devices}）看各自硬解数是否增长可确认拐点。")


if __name__ == "__main__":
    main()
