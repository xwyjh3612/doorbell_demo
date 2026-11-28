"""Generate original intercom call tones and encode ADTS AAC with FFmpeg."""
import argparse
from array import array
import hashlib
import json
import math
from pathlib import Path
import shutil
import subprocess
import sys
import wave

ROOT = Path(__file__).resolve().parents[1]
RATE = 16000
DURATION = 4


def melody(rate, duration, notes, amplitude):
    samples = array('h', [0]) * round(rate * duration)
    for start, length, frequency in notes:
        offset, count = round(start * rate), round(length * rate)
        for index in range(count):
            t = index / rate
            attack = min(1.0, t / .015)
            release = min(1.0, (length - t) / .075)
            envelope = attack * release * math.exp(-3 * t)
            wave_sum = .89 * math.sin(2 * math.pi * frequency * t) + .11 * math.sin(4 * math.pi * frequency * t)
            samples[offset + index] += round(amplitude * envelope * wave_sum)
    if sys.byteorder != 'little':
        samples.byteswap()
    return samples.tobytes()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ffmpeg', default=shutil.which('ffmpeg'))
    args = parser.parse_args()
    if not args.ffmpeg:
        parser.error('Install FFmpeg or specify --ffmpeg PATH')
    preview = ROOT / 'build/call-tones'
    preview.mkdir(parents=True, exist_ok=True)
    wav = preview / 'outgoing.wav'
    with wave.open(str(wav), 'wb') as output:
        output.setparams((1, 2, RATE, 0, 'NONE', 'not compressed'))
        output.writeframes(melody(RATE, DURATION, ((.10, .34, 440), (.31, .41, 554.37),
                                                   (.55, .47, 659.25), (.85, .65, 554.37)), 11200))
    target = ROOT / 'main/outgoing.aac'
    subprocess.run([args.ffmpeg, '-hide_banner', '-loglevel', 'error', '-y', '-i', str(wav),
                    '-map_metadata', '-1', '-c:a', 'aac', '-profile:a', 'aac_low',
                    '-ar', str(RATE), '-ac', '1', '-b:a', '32k', '-f', 'adts', str(target)], check=True)
    cue = ROOT / 'main/connected_tone.pcm'
    cue.write_bytes(melody(8000, .22, ((0, .10, 740), (.075, .145, 988)), 9600))
    records = [dict(name=name, file=file.name, sample_rate=rate, channels=1, duration_seconds=duration,
                    size=file.stat().st_size, sha256=hashlib.sha256(file.read_bytes()).hexdigest())
               for name, file, rate, duration in [('outgoing', target, RATE, DURATION), ('connected', cue, 8000, .22)]]
    manifest = ROOT / 'main/call-tones.json'
    if manifest.exists():
        voices = [r for r in json.loads(manifest.read_text(encoding='utf-8-sig')) if r['name'] not in ('outgoing', 'connected')]
        records = voices + records
    manifest.write_text(json.dumps(records, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
