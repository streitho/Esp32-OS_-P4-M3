#!/usr/bin/env python3
"""
SD-Card STT Acoustic Model Builder (.p4stt) for JC-ESP32P4-M3 / Guition JC4880P443C

Extracts the EXACT same 512-pt Radix-2 FFT -> 26 Mel filterbank -> 13 CMVN-MFCC features
as main/stt_engine.c, packing a folder of 16 kHz mono WAV recordings into:
  /sdcard/models/stt/<lang>.p4stt

Usage:
  # Place recordings like gruezi.wav, liecht_aa.wav, kamera.wav in wavs_gsw/
  python3 tools/build_stt_models.py --lang gsw --wav-dir wavs_gsw --out sdcard_models/models/stt/gsw.p4stt
"""

import argparse
import cmath
import math
import os
import struct
import wave

MAGIC = b"P4ST"
VERSION = 1
SAMPLE_RATE = 16000
FFT_SIZE = 512
FRAME_LEN = 400
FRAME_HOP = 160
NUM_MEL = 26
MFCC_DIM = 13
MAX_FRAMES = 300


def hz_to_mel(hz: float) -> float:
    return 2595.0 * math.log10(1.0 + hz / 700.0)


def mel_to_hz(mel: float) -> float:
    return 700.0 * (10.0 ** (mel / 2595.0) - 1.0)


def fft_radix2(x: list[complex]) -> list[complex]:
    n = len(x)
    if n <= 1:
        return x
    even = fft_radix2(x[0::2])
    odd = fft_radix2(x[1::2])
    out = [0j] * n
    for k in range(n // 2):
        t = cmath.exp(-2j * math.pi * k / n) * odd[k]
        out[k] = even[k] + t
        out[k + n // 2] = even[k] - t
    return out


def build_mel_bank():
    mel_min = hz_to_mel(80.0)
    mel_max = hz_to_mel(7600.0)
    pts = []
    for m in range(NUM_MEL + 2):
        mel = mel_min + (mel_max - mel_min) * m / (NUM_MEL + 1)
        hz = mel_to_hz(mel)
        b = int(math.floor(((FFT_SIZE + 1) * hz) / SAMPLE_RATE))
        pts.append(max(0, min(FFT_SIZE // 2, b)))

    bank = [[0.0] * (FFT_SIZE // 2 + 1) for _ in range(NUM_MEL)]
    for m in range(1, NUM_MEL + 1):
        left, center, right = pts[m - 1], pts[m], pts[m + 1]
        if center <= left:
            center = left + 1
        if right <= center:
            right = center + 1
        for k in range(left, min(center, FFT_SIZE // 2 + 1)):
            bank[m - 1][k] = (k - left) / (center - left)
        for k in range(center, min(right + 1, FFT_SIZE // 2 + 1)):
            bank[m - 1][k] = (right - k) / (right - center)
    return bank


def extract_cmvn_mfcc(samples: list[int]) -> list[list[float]]:
    if len(samples) < FRAME_LEN:
        return []
    hann = [0.5 * (1.0 - math.cos(2.0 * math.pi * i / (FRAME_LEN - 1))) for i in range(FRAME_LEN)]
    mel_bank = build_mel_bank()
    dct = [
        [math.cos(math.pi * c * (m + 0.5) / NUM_MEL) for m in range(NUM_MEL)]
        for c in range(MFCC_DIM)
    ]

    n_frames = min(MAX_FRAMES, 1 + (len(samples) - FRAME_LEN) // FRAME_HOP)
    feats = []
    for f in range(n_frames):
        start = f * FRAME_HOP
        prev = (samples[start - 1] / 32768.0) if start > 0 else 0.0
        buf = [0j] * FFT_SIZE
        for i in range(FRAME_LEN):
            cur = samples[start + i] / 32768.0
            pre = cur - 0.97 * prev
            prev = cur
            buf[i] = complex(pre * hann[i], 0.0)
        spec = fft_radix2(buf)
        pow_spec = [(spec[k].real ** 2 + spec[k].imag ** 2) / FFT_SIZE for k in range(FFT_SIZE // 2 + 1)]
        log_mel = []
        for m in range(NUM_MEL):
            e = 1e-10
            row = mel_bank[m]
            for k, w in enumerate(row):
                if w > 0.0:
                    e += pow_spec[k] * w
            log_mel.append(math.log(e))
        frame_c = [sum(log_mel[m] * dct[c][m] for m in range(NUM_MEL)) for c in range(MFCC_DIM)]
        feats.append(frame_c)

    # Cepstral Mean & Variance Normalization (CMVN)
    for c in range(MFCC_DIM):
        mean = sum(fr[c] for fr in feats) / len(feats)
        var = sum((fr[c] - mean) ** 2 for fr in feats) / len(feats)
        inv_std = 1.0 / math.sqrt(var + 1e-5)
        for fr in feats:
            fr[c] = (fr[c] - mean) * inv_std
    return feats


def load_wav_16k_mono(path: str) -> list[int]:
    with wave.open(path, "rb") as wf:
        assert wf.getsampwidth() == 2, f"{path}: expected 16-bit PCM"
        ch = wf.getnchannels()
        sr = wf.getframerate()
        raw = wf.readframes(wf.getnframes())
    pcm = list(struct.unpack(f"<{len(raw)//2}h", raw))
    if ch == 2:
        pcm = [(pcm[i] + pcm[i + 1]) // 2 for i in range(0, len(pcm), 2)]
    if sr != SAMPLE_RATE and len(pcm) > 1:
        ratio = sr / SAMPLE_RATE
        out_len = int(len(pcm) / ratio)
        resampled = []
        for i in range(out_len):
            pos = i * ratio
            i0 = int(pos)
            i1 = min(i0 + 1, len(pcm) - 1)
            frac = pos - i0
            resampled.append(int(pcm[i0] * (1.0 - frac) + pcm[i1] * frac))
        pcm = resampled
    return pcm


def pack_padded_str(s: str, length: int) -> bytes:
    b = s.encode("utf-8")[: length - 1]
    return b + b"\x00" * (length - len(b))


def main():
    ap = argparse.ArgumentParser(description="Build .p4stt offline MFCC acoustic model for JC4880P443C")
    ap.add_argument("--lang", choices=["gsw", "de", "en"], required=True)
    ap.add_argument("--wav-dir", required=True, help="Directory of phrase .wav files")
    ap.add_argument("--out", required=True, help="Output .p4stt file path")
    ap.add_argument("--name", default=None, help="Display name inside model header")
    args = ap.parse_args()

    templates = []
    for fn in sorted(os.listdir(args.wav_dir)):
        if not fn.lower().endswith(".wav"):
            continue
        phrase = os.path.splitext(fn)[0].replace("_", " ").strip()
        pcm = load_wav_16k_mono(os.path.join(args.wav_dir, fn))
        feats = extract_cmvn_mfcc(pcm)
        if not feats:
            print(f"Skipping {fn}: too short")
            continue
        templates.append((phrase, feats))
        print(f"  + Template '{phrase}' ({len(feats)} MFCC frames)")

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    model_name = args.name or f"SD {args.lang} Acoustic STT"
    # stt_model_header_t: <4sHH8s32sII
    hdr = struct.pack(
        "<4sHH8s32sII",
        MAGIC,
        VERSION,
        MFCC_DIM,
        pack_padded_str(args.lang, 8),
        pack_padded_str(model_name, 32),
        SAMPLE_RATE,
        len(templates),
    )
    with open(args.out, "wb") as f:
        f.write(hdr)
        for phrase, feats in templates:
            f.write(struct.pack("<64sHH", pack_padded_str(phrase, 64), len(feats), 0))
            for fr in feats:
                f.write(struct.pack(f"<{MFCC_DIM}f", *fr))

    print(f"Saved {args.out} ({len(templates)} templates, {os.path.getsize(args.out)} bytes)")


if __name__ == "__main__":
    main()
