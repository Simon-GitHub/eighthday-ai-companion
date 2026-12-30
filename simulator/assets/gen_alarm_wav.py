"""生成模拟器本地提示音 timer_alarm.wav（三声 2.1kHz 闹钟“滴滴滴”，48kHz/16bit/单声道）。

音色与真机 AudioService::StartAlarmBeep 一致：基频 + 3/5 次谐波，每声 110ms、间隔 75ms。

用法：
    python simulator/assets/gen_alarm_wav.py
"""
import math
import os
import struct
import wave

RATE = 48000
FREQ = 2093.0
ON_MS = 110
OFF_MS = 75
FADE_MS = 5
AMP = 13000 / 32768.0
TWO_PI = 2.0 * math.pi


def beep():
    count = int(RATE * ON_MS / 1000)
    fade = int(RATE * FADE_MS / 1000)
    samples = []
    for i in range(count):
        env = 1.0
        if i < fade:
            env = i / fade
        elif i > count - fade:
            env = (count - i) / fade
        w = TWO_PI * FREQ * i / RATE
        sample = (math.sin(w) + math.sin(3.0 * w) * 0.33 + math.sin(5.0 * w) * 0.2) / 1.35
        samples.append(AMP * env * sample)
    return samples


def silence(dur_ms):
    return [0.0] * int(RATE * dur_ms / 1000)


def main():
    gap = silence(OFF_MS)
    signal = beep() + gap + beep() + gap + beep()
    frames = b"".join(
        struct.pack("<h", int(max(-1.0, min(1.0, value)) * 32767)) for value in signal
    )
    out_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "timer_alarm.wav")
    with wave.open(out_path, "wb") as handle:
        handle.setnchannels(1)
        handle.setsampwidth(2)
        handle.setframerate(RATE)
        handle.writeframes(frames)
    print("wrote", out_path, len(frames), "bytes")


if __name__ == "__main__":
    main()
