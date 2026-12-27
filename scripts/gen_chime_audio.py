#!/usr/bin/env python3
"""生成 24 段小时播报语音 + 3 段人体感应问候语，供固件在本地播放。

为什么在 CI 里生成：
  固件本身没有 TTS 能力，机器上没有 ffmpeg 时也无法在本地转码。构建容器里
  pip + ffmpeg 都是现成的，所以在编译前把 24 段中文语音合成、转成 opus/ogg，
  写进 main/assets/locales/zh-CN/。构建时 gen_lang.py 会把每个 ogg 以汇编符号
  的形式编入 app，运行期用 Lang::Sounds::OGG_CHIME_<hour> 取到，零网络依赖。

依赖：edge-tts（微软在线语音合成）、ffmpeg（含 libopus）。
用法：python scripts/gen_chime_audio.py [--voice zh-CN-XiaoxiaoNeural]
"""

import argparse
import asyncio
import os
import shutil
import subprocess
import sys
import tempfile

CN_DIGITS = ["零", "一", "二", "三", "四", "五", "六", "七", "八", "九"]

# 人体感应问候语：文件名 greet_*.ogg 会让 gen_lang.py 生成 OGG_GREET_* 符号，
# 由 presence_greeting.cc 按时间段选用。改文案只需动这里。
GREETINGS = {
    "greet_morning": "早上好呀，我在呢",
    "greet_afternoon": "下午好呀，我在呢",
    "greet_evening": "晚上好呀，我在呢",
}

# WorkBuddy 人工介入提醒音：文件名 alert_*.ogg 会让 gen_lang.py 生成 OGG_ALERT_* 符号，
# 由 attention_alert.cc 在收到提醒请求时循环播放。改文案只需动这里。
ALERTS = {
    "alert_attention": "主人，有任务需要你确认一下",
}

# WorkBuddy 任务完成庆祝语音：文件名 complete_*.ogg -> OGG_COMPLETE_* 符号，
# 由 attention_alert.cc 的 celebrate 流程播放一次。改文案只需动这里。
CELEBRATIONS = {
    "complete_done": "主人，任务已经完成啦",
}

# 电脑端微信新消息提醒音：文件名 wechat_*.ogg -> OGG_WECHAT_* 符号，
# 由 attention_alert.cc 的 wechat 流程在首次提醒时播放一次。改文案只需动这里。
WECHAT = {
    "wechat_msg": "来微信了",
}

OUT_DIR = os.path.join("main", "assets", "locales", "zh-CN")
# 采样率 16k、单声道、60ms 帧：与固件 opus 解码器的期望参数一致，
# 参数不对会在解码阶段丢帧，表现为"播了但没声"。
BASE_ARGS = ["-ac", "1", "-ar", "16000", "-frame_duration", "60"]
# 首选 libopus；静态构建里没有时退回 ffmpeg 实验性 opus 编码器（音质差但能解码）。
OPUS_ARGS = ["-c:a", "libopus", "-b:a", "16k", *BASE_ARGS]
OPUS_NATIVE_ARGS = ["-c:a", "opus", "-strict", "-2", "-b:a", "16k", *BASE_ARGS]


def cn_hour(hour: int) -> str:
    """0-23 的中文读法。播报用"十七点"而不是"一十七点"。"""
    if hour == 0:
        return "零"
    if hour < 10:
        return CN_DIGITS[hour]
    if hour == 10:
        return "十"
    if hour < 20:
        return "十" + CN_DIGITS[hour - 10]
    tens, ones = divmod(hour, 10)
    return CN_DIGITS[tens] + "十" + (CN_DIGITS[ones] if ones else "")


def find_ffmpeg() -> str:
    exe = shutil.which("ffmpeg")
    if exe:
        return exe
    try:
        import imageio_ffmpeg  # type: ignore

        return imageio_ffmpeg.get_ffmpeg_exe()
    except Exception:
        pass
    sys.exit("找不到 ffmpeg。请在 CI 里 apt-get install ffmpeg，或 pip install imageio-ffmpeg。")


def pick_args(ffmpeg: str) -> list:
    """探测是否有 libopus 编码器，决定用哪组参数。"""
    try:
        out = subprocess.run(
            [ffmpeg, "-hide_banner", "-encoders"],
            capture_output=True,
            text=True,
            timeout=60,
        ).stdout
    except Exception as exc:  # noqa: BLE001
        sys.exit(f"ffmpeg 无法执行：{exc}")

    if "libopus" in out:
        print("encoder: libopus", flush=True)
        return OPUS_ARGS
    print("encoder: 缺少 libopus，退回实验性 opus 编码器", flush=True)
    print("  opus 相关行：", [l.strip() for l in out.splitlines() if "opus" in l.lower()][:5], flush=True)
    return OPUS_NATIVE_ARGS


def encode(ffmpeg: str, args: list, mp3: str, ogg: str) -> None:
    proc = subprocess.run(
        [ffmpeg, "-y", "-loglevel", "error", "-i", mp3, *args, ogg],
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        sys.exit(f"ffmpeg 编码失败：\n{proc.stderr[-800:]}")


async def synth(text: str, mp3_path: str, voice: str) -> None:
    import edge_tts

    for attempt in range(1, 4):
        try:
            communicate = edge_tts.Communicate(text, voice)
            await communicate.save(mp3_path)
            if os.path.getsize(mp3_path) > 1000:
                return
            raise RuntimeError("输出过小，可能合成失败")
        except Exception as exc:  # noqa: BLE001
            if attempt == 3:
                raise
            print(f"  重试 {attempt}/3: {text} -> {exc}", flush=True)
            await asyncio.sleep(1.5 * attempt)


async def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--voice", default="zh-CN-XiaoxiaoNeural")
    parser.add_argument("--template", default="现在是{hour}点整")
    args = parser.parse_args()

    os.makedirs(OUT_DIR, exist_ok=True)
    ffmpeg = find_ffmpeg()
    print(f"ffmpeg: {ffmpeg}", flush=True)
    encode_args = pick_args(ffmpeg)
    print(f"voice : {args.voice}", flush=True)

    with tempfile.TemporaryDirectory() as tmp:
        for hour in range(24):
            text = args.template.format(hour=cn_hour(hour))
            mp3 = os.path.join(tmp, f"{hour}.mp3")
            ogg = os.path.join(OUT_DIR, f"chime_{hour}.ogg")
            await synth(text, mp3, args.voice)
            encode(ffmpeg, encode_args, mp3, ogg)
            size = os.path.getsize(ogg)
            if size < 800:
                sys.exit(f"chime_{hour}.ogg 只有 {size} 字节，转码可疑")
            print(f"  {hour:02d}  {text:<8} {size:>6} bytes", flush=True)

        # 人体感应问候语
        for name, text in GREETINGS.items():
            mp3 = os.path.join(tmp, f"{name}.mp3")
            ogg = os.path.join(OUT_DIR, f"{name}.ogg")
            await synth(text, mp3, args.voice)
            encode(ffmpeg, encode_args, mp3, ogg)
            size = os.path.getsize(ogg)
            if size < 800:
                sys.exit(f"{name}.ogg 只有 {size} 字节，转码可疑")
            print(f"  {name:<16} {text:<10} {size:>6} bytes", flush=True)

        # WorkBuddy 人工介入提醒音
        for name, text in ALERTS.items():
            mp3 = os.path.join(tmp, f"{name}.mp3")
            ogg = os.path.join(OUT_DIR, f"{name}.ogg")
            await synth(text, mp3, args.voice)
            encode(ffmpeg, encode_args, mp3, ogg)
            size = os.path.getsize(ogg)
            if size < 800:
                sys.exit(f"{name}.ogg 只有 {size} 字节，转码可疑")
            print(f"  {name:<16} {text:<10} {size:>6} bytes", flush=True)

        # WorkBuddy 任务完成庆祝语音
        for name, text in CELEBRATIONS.items():
            mp3 = os.path.join(tmp, f"{name}.mp3")
            ogg = os.path.join(OUT_DIR, f"{name}.ogg")
            await synth(text, mp3, args.voice)
            encode(ffmpeg, encode_args, mp3, ogg)
            size = os.path.getsize(ogg)
            if size < 800:
                sys.exit(f"{name}.ogg 只有 {size} 字节，转码可疑")
            print(f"  {name:<16} {text:<10} {size:>6} bytes", flush=True)

        # 电脑端微信新消息提醒音
        for name, text in WECHAT.items():
            mp3 = os.path.join(tmp, f"{name}.mp3")
            ogg = os.path.join(OUT_DIR, f"{name}.ogg")
            await synth(text, mp3, args.voice)
            encode(ffmpeg, encode_args, mp3, ogg)
            size = os.path.getsize(ogg)
            if size < 800:
                sys.exit(f"{name}.ogg 只有 {size} 字节，转码可疑")
            print(f"  {name:<16} {text:<10} {size:>6} bytes", flush=True)

    total = sum(
        os.path.getsize(os.path.join(OUT_DIR, f"chime_{h}.ogg")) for h in range(24)
    )
    greet_total = sum(
        os.path.getsize(os.path.join(OUT_DIR, f"{name}.ogg")) for name in GREETINGS
    )
    alert_total = sum(
        os.path.getsize(os.path.join(OUT_DIR, f"{name}.ogg")) for name in ALERTS
    )
    celebrate_total = sum(
        os.path.getsize(os.path.join(OUT_DIR, f"{name}.ogg")) for name in CELEBRATIONS
    )
    wechat_total = sum(
        os.path.getsize(os.path.join(OUT_DIR, f"{name}.ogg")) for name in WECHAT
    )
    print(
        f"完成：24 段整点 + {len(GREETINGS)} 段问候 + {len(ALERTS)} 段提醒 + "
        f"{len(CELEBRATIONS)} 段完成庆祝 + {len(WECHAT)} 段微信提醒，"
        f"共 {(total + greet_total + alert_total + celebrate_total + wechat_total) / 1024:.1f} KB",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
