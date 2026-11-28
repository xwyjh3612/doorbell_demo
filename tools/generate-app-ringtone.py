"""Generate the original Android incoming-call loop using ffmpeg on PATH."""
from math import exp, pi, sin
from pathlib import Path
import struct
import subprocess

RATE = 24000
LENGTH = 2.84
# Two groups of short, soft bell notes, with space between each loop.
NOTES = ((0.015, 587.33), (0.245, 880.00), (0.49, 659.25), (1.375, 783.99), (1.66, 587.33))
samples = [0.0] * round(RATE * LENGTH)
for start, pitch in NOTES:
    for i in range(round(RATE * 0.50)):
        t = i / RATE
        attack = min(1.0, t / 0.016)
        tail = min(1.0, (0.50 - t) / 0.045)
        base = sin(2 * pi * pitch * t) + 0.29 * sin(2 * pi * 2 * pitch * t)
        bell = 0.14 * sin(2 * pi * 2.73 * pitch * t) * exp(-t / 0.050)
        samples[round(start * RATE) + i] += 0.44 * attack * tail * (base * exp(-t / 0.14) + bell)

target = Path(__file__).resolve().parents[1] / 'android/app/src/main/res/raw/intercom_incoming.ogg'
target.parent.mkdir(parents=True, exist_ok=True)
audio = struct.pack(f'<{len(samples)}h', *(round(x * 32767) for x in samples))
subprocess.run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y', '-f', 's16le',
                '-ar', str(RATE), '-ac', '1', '-i', '-', '-c:a', 'libvorbis', '-q:a', '4', str(target)],
               input=audio, check=True)
