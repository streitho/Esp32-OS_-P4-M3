#!/usr/bin/env python3
"""
SD-Card TTS Voice Model Builder (.p4tts) for JC-ESP32P4-M3 / Guition JC4880P443C

Builds ready-to-copy binary "P4TT" v1 voice packs for:
  - Swiss German (gsw.p4tts)
  - Standard German (de.p4tts)
  - English (en.p4tts)

Optionally bakes custom 16-bit PCM .wav word clips (recorded by a human speaker,
Piper TTS, Plapperi.ch, or eSpeak-NG) directly into the .p4tts PSRAM unit bank.

Usage:
  # Generate default gsw.p4tts, de.p4tts, en.p4tts into ./sdcard_models/models/tts/
  python3 tools/build_tts_models.py --out sdcard_models

  # Pack custom recorded Swiss German .wav word clips into gsw.p4tts:
  #   my_gsw_wavs/grüezi.wav, my_gsw_wavs/merci.wav, ...
  python3 tools/build_tts_models.py --out sdcard_models --wav-dir-gsw my_gsw_wavs
"""

import argparse
import os
import struct
import wave

MAGIC = b"P4TT"
VERSION = 1

# Must match enum in main/tts_engine.c
PH = {
    "SIL": 0, "PS": 1, "PL": 2,
    "A": 3, "AA": 4, "AE": 5, "E": 6, "EE": 7, "SCHWA": 8,
    "I": 9, "II": 10, "O": 11, "OO": 12, "OE": 13, "U": 14, "UU": 15, "UE": 16,
    "M": 17, "N": 18, "NG": 19, "L": 20, "R": 21, "J": 22, "W": 23,
    "F": 24, "V": 25, "S": 26, "Z": 27, "SH": 28, "CH_VEL": 29, "CH_PAL": 30,
    "H": 31, "TH": 32, "DH": 33,
    "P": 34, "B": 35, "T": 36, "D": 37, "K": 38, "G": 39,
}

# (id, voiced, is_stop, dur_ms, f1, bw1, f2, bw2, f3, bw3, f4, bw4, nf, nbw, vamp, namp)
BASE_PHONEMES = [
    (0,  0, 0,  40,   0,  80,    0, 100,    0, 120,    0, 200,    0,  400,  0,  0),
    (1,  0, 0, 110,   0,  80,    0, 100,    0, 120,    0, 200,    0,  400,  0,  0),
    (2,  0, 0, 240,   0,  80,    0, 100,    0, 120,    0, 200,    0,  400,  0,  0),
    (3,  1, 0,  95, 730,  85, 1180, 110, 2500, 160, 3500, 250,    0,  400, 95,  0),
    (4,  1, 0, 145, 720,  80, 1140, 105, 2520, 150, 3500, 250,    0,  400, 95,  0),
    (5,  1, 0, 110, 660,  85, 1740, 120, 2480, 160, 3500, 250,    0,  400, 94,  0),
    (6,  1, 0,  90, 530,  75, 1840, 115, 2520, 150, 3500, 250,    0,  400, 93,  0),
    (7,  1, 0, 140, 410,  70, 2080, 110, 2650, 150, 3550, 250,    0,  400, 93,  0),
    (8,  1, 0,  65, 500,  90, 1500, 120, 2480, 160, 3450, 250,    0,  400, 82,  0),
    (9,  1, 0,  85, 390,  70, 1990, 115, 2550, 155, 3550, 250,    0,  400, 92,  0),
    (10, 1, 0, 135, 280,  65, 2290, 110, 3010, 160, 3650, 250,    0,  400, 92,  0),
    (11, 1, 0,  95, 570,  80,  890, 100, 2450, 155, 3450, 250,    0,  400, 94,  0),
    (12, 1, 0, 140, 430,  75,  780,  95, 2420, 155, 3400, 250,    0,  400, 94,  0),
    (13, 1, 0, 115, 420,  75, 1580, 110, 2320, 155, 3400, 250,    0,  400, 92,  0),
    (14, 1, 0,  90, 420,  75, 1020, 105, 2320, 155, 3400, 250,    0,  400, 92,  0),
    (15, 1, 0, 140, 310,  70,  840,  95, 2260, 150, 3350, 250,    0,  400, 92,  0),
    (16, 1, 0, 120, 290,  65, 1820, 110, 2280, 150, 3450, 250,    0,  400, 92,  0),
    (17, 1, 0,  75, 280,  90, 1100, 160, 2200, 200, 3300, 260,    0,  400, 68,  0),
    (18, 1, 0,  70, 290,  90, 1550, 160, 2500, 200, 3400, 260,    0,  400, 68,  0),
    (19, 1, 0,  80, 280,  95, 1950, 180, 2600, 220, 3400, 260,    0,  400, 66,  0),
    (20, 1, 0,  70, 360,  85, 1380, 120, 2650, 170, 3500, 250,    0,  400, 82,  0),
    (21, 1, 0,  65, 450,  95, 1320, 135, 1780, 170, 3350, 250, 1600,  700, 76, 12),
    (22, 1, 0,  65, 290,  70, 2200, 115, 2950, 160, 3600, 250,    0,  400, 84,  0),
    (23, 1, 0,  65, 320,  75,  760, 100, 2250, 160, 3350, 250,    0,  400, 84,  0),
    (24, 0, 0,  85, 400, 150, 1200, 200, 2400, 250, 3500, 300, 4200, 1600,  0, 52),
    (25, 2, 0,  75, 340, 120, 1250, 180, 2400, 220, 3500, 260, 3600, 1400, 58, 30),
    (26, 0, 0,  95, 350, 150, 1600, 200, 2700, 250, 3600, 300, 5600, 1300,  0, 62),
    (27, 2, 0,  80, 320, 110, 1600, 170, 2650, 210, 3600, 260, 5000, 1300, 56, 36),
    (28, 0, 0, 105, 350, 150, 1900, 200, 2600, 220, 3500, 280, 2750,  950,  0, 66),
    (29, 0, 0, 115, 480, 160, 1250, 200, 2350, 250, 3400, 300, 1650,  750,  0, 74),
    (30, 0, 0,  95, 350, 150, 2150, 200, 2900, 240, 3600, 300, 3300, 1050,  0, 58),
    (31, 0, 0,  65, 500, 150, 1500, 200, 2500, 250, 3500, 300, 1900, 1400,  0, 44),
    (32, 0, 0,  85, 380, 150, 1450, 200, 2550, 250, 3500, 300, 4800, 1800,  0, 42),
    (33, 2, 0,  70, 340, 120, 1450, 180, 2550, 220, 3500, 260, 4000, 1600, 58, 24),
    (34, 0, 1,  65, 300, 150, 1000, 200, 2200, 250, 3300, 300, 1200,  900,  0, 58),
    (35, 2, 1,  60, 250, 110, 1000, 180, 2200, 220, 3300, 260, 1100,  800, 52, 26),
    (36, 0, 1,  65, 320, 150, 1750, 200, 2650, 250, 3500, 300, 3800, 1200,  0, 62),
    (37, 2, 1,  60, 280, 110, 1700, 180, 2600, 220, 3500, 260, 3200, 1000, 54, 28),
    (38, 0, 1,  70, 320, 150, 1400, 200, 2400, 250, 3400, 300, 2100,  950,  0, 64),
    (39, 2, 1,  60, 280, 110, 1450, 180, 2400, 220, 3400, 260, 1900,  850, 54, 28),
]


def ph_seq(*names):
    return [PH[n] for n in names]


MODELS = {
    "gsw": {
        "name": "Schwiizerduetsch SD v1",
        "pitch": 124,
        "speed": 96,
        "rules": [
            ("tsch", ph_seq("T", "SH")),
            ("sch",  ph_seq("SH")),
            ("ch",   ph_seq("CH_VEL")),
            ("üe",   ph_seq("UE", "SCHWA")),
            ("ue",   ph_seq("U", "SCHWA")),
            ("ie",   ph_seq("I", "SCHWA")),
            ("äu",   ph_seq("O", "I")),
            ("eu",   ph_seq("O", "I")),
            ("ei",   ph_seq("A", "I")),
            ("au",   ph_seq("A", "U")),
            ("pf",   ph_seq("P", "F")),
            ("tz",   ph_seq("T", "S")),
            ("ng",   ph_seq("NG")),
            ("ck",   ph_seq("K")),
        ],
        "lexicon": {
            "grüezi":         ph_seq("G", "R", "UE", "SCHWA", "T", "S", "I"),
            "gruezi":         ph_seq("G", "R", "UE", "SCHWA", "T", "S", "I"),
            "grüessech":      ph_seq("G", "R", "UE", "SCHWA", "S", "SCHWA", "CH_VEL"),
            "hoi":            ph_seq("H", "O", "I"),
            "sali":           ph_seq("S", "A", "L", "I"),
            "salü":           ph_seq("S", "A", "L", "UE"),
            "merci":          ph_seq("M", "E", "R", "S", "I"),
            "vilmal":         ph_seq("F", "I", "L", "M", "A", "L"),
            "mitenand":       ph_seq("M", "I", "T", "SCHWA", "N", "A", "N", "D"),
            "zäme":           ph_seq("T", "S", "AE", "M", "SCHWA"),
            "chuchichäschtli": ph_seq("CH_VEL", "U", "CH_VEL", "I", "CH_VEL", "AE", "SH", "T", "L", "I"),
            "schwiizerdütsch": ph_seq("SH", "V", "II", "T", "S", "SCHWA", "R", "D", "UE", "T", "SH"),
            "züri":           ph_seq("T", "S", "UE", "R", "I"),
            "bärn":           ph_seq("B", "AE", "R", "N"),
            "basel":          ph_seq("B", "AA", "S", "SCHWA", "L"),
            "luzärn":         ph_seq("L", "U", "T", "S", "AE", "R", "N"),
            "guete":          ph_seq("G", "U", "SCHWA", "T", "SCHWA"),
            "morge":          ph_seq("M", "O", "R", "G", "SCHWA"),
            "abig":           ph_seq("AA", "B", "I", "G"),
            "nacht":          ph_seq("N", "A", "CH_VEL", "T"),
            "widerluege":     ph_seq("V", "I", "D", "SCHWA", "R", "L", "U", "SCHWA", "G", "SCHWA"),
            "ade":            ph_seq("A", "D", "EE"),
            "gahts":          ph_seq("G", "AA", "T", "S"),
            "isch":           ph_seq("I", "SH"),
            "nöd":            ph_seq("N", "OE", "D"),
            "nüt":            ph_seq("N", "UE", "T"),
            "chli":           ph_seq("CH_VEL", "L", "II"),
            "lauft":          ph_seq("L", "A", "U", "F", "T"),
            "charte":         ph_seq("CH_VEL", "A", "R", "T", "SCHWA"),
            "liecht":         ph_seq("L", "I", "SCHWA", "CH_VEL", "T"),
            "kamera":         ph_seq("K", "A", "M", "SCHWA", "R", "A"),
            "wätter":         ph_seq("V", "AE", "T", "SCHWA", "R"),
            "schwiiz":        ph_seq("SH", "V", "II", "T", "S"),
            "super":          ph_seq("S", "U", "P", "SCHWA", "R"),
            "danke":          ph_seq("D", "A", "NG", "K", "SCHWA"),
            "bitte":          ph_seq("B", "I", "T", "SCHWA"),
        },
    },
    "de": {
        "name": "Deutsch SD v1",
        "pitch": 132,
        "speed": 100,
        "rules": [
            ("tsch", ph_seq("T", "SH")),
            ("sch",  ph_seq("SH")),
            ("ie",   ph_seq("II")),
            ("ei",   ph_seq("A", "I")),
            ("ai",   ph_seq("A", "I")),
            ("eu",   ph_seq("O", "I")),
            ("äu",   ph_seq("O", "I")),
            ("au",   ph_seq("A", "U")),
            ("pf",   ph_seq("P", "F")),
            ("tz",   ph_seq("T", "S")),
            ("ng",   ph_seq("NG")),
            ("ck",   ph_seq("K")),
        ],
        "lexicon": {
            "hallo":     ph_seq("H", "A", "L", "OO"),
            "welt":      ph_seq("V", "E", "L", "T"),
            "guten":     ph_seq("G", "UU", "T", "SCHWA", "N"),
            "morgen":    ph_seq("M", "O", "R", "G", "SCHWA", "N"),
            "abend":     ph_seq("AA", "B", "SCHWA", "N", "T"),
            "danke":     ph_seq("D", "A", "NG", "K", "SCHWA"),
            "bitte":     ph_seq("B", "I", "T", "SCHWA"),
            "deutsch":   ph_seq("D", "O", "I", "T", "SH"),
            "sprache":   ph_seq("SH", "P", "R", "AA", "CH_VEL", "SCHWA"),
            "ich":       ph_seq("I", "CH_PAL"),
            "nicht":     ph_seq("N", "I", "CH_PAL", "T"),
            "tschüss":   ph_seq("T", "SH", "UE", "S"),
            "wie":       ph_seq("V", "II"),
            "geht":      ph_seq("G", "EE", "T"),
            "alles":     ph_seq("A", "L", "SCHWA", "S"),
            "bereit":    ph_seq("B", "SCHWA", "R", "A", "I", "T"),
            "system":    ph_seq("Z", "UE", "S", "T", "EE", "M"),
            "kamera":    ph_seq("K", "A", "M", "SCHWA", "R", "A"),
            "licht":     ph_seq("L", "I", "CH_PAL", "T"),
            "musik":     ph_seq("M", "U", "Z", "II", "K"),
        },
    },
    "en": {
        "name": "English SD v1",
        "pitch": 135,
        "speed": 102,
        "rules": [
            ("tion", ph_seq("SH", "SCHWA", "N")),
            ("sh",   ph_seq("SH")),
            ("ch",   ph_seq("T", "SH")),
            ("th",   ph_seq("TH")),
            ("ph",   ph_seq("F")),
            ("ng",   ph_seq("NG")),
            ("ee",   ph_seq("II")),
            ("ea",   ph_seq("II")),
            ("oo",   ph_seq("UU")),
            ("ou",   ph_seq("A", "U")),
            ("ow",   ph_seq("A", "U")),
            ("ai",   ph_seq("EE", "I")),
            ("ay",   ph_seq("EE", "I")),
            ("ck",   ph_seq("K")),
        ],
        "lexicon": {
            "hello":    ph_seq("H", "E", "L", "OO"),
            "world":    ph_seq("W", "OE", "R", "L", "D"),
            "the":      ph_seq("DH", "SCHWA"),
            "this":     ph_seq("DH", "I", "S"),
            "that":     ph_seq("DH", "AE", "T"),
            "you":      ph_seq("J", "UU"),
            "are":      ph_seq("AA", "R"),
            "is":       ph_seq("I", "Z"),
            "ready":    ph_seq("R", "E", "D", "II"),
            "speech":   ph_seq("S", "P", "II", "T", "SH"),
            "voice":    ph_seq("V", "O", "I", "S"),
            "swiss":    ph_seq("S", "W", "I", "S"),
            "german":   ph_seq("D", "SH", "OE", "R", "M", "N"),
            "english":  ph_seq("I", "NG", "G", "L", "I", "SH"),
            "thank":    ph_seq("TH", "AE", "NG", "K"),
            "please":   ph_seq("P", "L", "II", "Z"),
            "camera":   ph_seq("K", "AE", "M", "SCHWA", "R", "A"),
            "system":   ph_seq("S", "I", "S", "T", "SCHWA", "M"),
            "offline":  ph_seq("O", "F", "L", "A", "I", "N"),
            "model":    ph_seq("M", "O", "D", "SCHWA", "L"),
            "welcome":  ph_seq("W", "E", "L", "K", "SCHWA", "M"),
        },
    },
}


def load_wav_dir(wav_dir: str | None) -> tuple[list[tuple[str, bytes]], int]:
    """Loads 16-bit mono PCM WAV files from a folder keyed by lowercase filename stem."""
    units: list[tuple[str, bytes]] = []
    sample_rate = 16000
    if not wav_dir or not os.path.isdir(wav_dir):
        return units, sample_rate

    for fn in sorted(os.listdir(wav_dir)):
        if not fn.lower().endswith(".wav"):
            continue
        key = os.path.splitext(fn)[0].strip().lower()
        if not key:
            continue
        full = os.path.join(wav_dir, fn)
        with wave.open(full, "rb") as wf:
            if wf.getsampwidth() != 2:
                print(f"Skipping {fn}: expected 16-bit PCM WAV")
                continue
            ch = wf.getnchannels()
            sample_rate = wf.getframerate()
            raw = wf.readframes(wf.getnframes())
            if ch == 2:
                samples = struct.unpack(f"<{len(raw)//2}h", raw)
                mono = [int((samples[i] + samples[i + 1]) // 2) for i in range(0, len(samples), 2)]
                raw = struct.pack(f"<{len(mono)}h", *mono)
            units.append((key, raw))
            print(f"  + Packed PCM unit '{key}' ({len(raw)} bytes @ {sample_rate} Hz)")
    return units, sample_rate


def pack_padded_str(s: str, length: int) -> bytes:
    b = s.encode("utf-8")[: length - 1]
    return b + b"\x00" * (length - len(b))


def build_model(lang: str, out_dir: str, wav_dir: str | None) -> str:
    spec = MODELS[lang]
    units, sample_rate = load_wav_dir(wav_dir)
    pcm_pool = bytearray()
    unit_entries = []
    for key, raw in units:
        offset = len(pcm_pool)
        pcm_pool.extend(raw)
        unit_entries.append((key, offset, len(raw)))

    phonemes = BASE_PHONEMES
    rules = spec["rules"]
    lexicon = list(spec["lexicon"].items())

    flags = 1 if len(unit_entries) > 0 else 0
    # Matches tts_model_header_t: <4sHH8s32sIHHHHIII
    hdr = struct.pack(
        "<4sHH8s32sIHHHHIII",
        MAGIC,
        VERSION,
        flags,
        pack_padded_str(lang, 8),
        pack_padded_str(spec["name"], 32),
        sample_rate,
        spec["pitch"],
        spec["speed"],
        len(phonemes),
        len(rules),
        len(lexicon),
        len(unit_entries),
        len(pcm_pool),
    )

    os.makedirs(out_dir, exist_ok=True)
    out_path = os.path.join(out_dir, f"{lang}.p4tts")
    with open(out_path, "wb") as f:
        f.write(hdr)
        # tts_phoneme_def_t: <BBBBHHHHHHHHHHBB (26 bytes)
        for p in phonemes:
            f.write(struct.pack("<BBBBHHHHHHHHHHBB", *p))
        # tts_g2p_rule_t: 12s + B + 11B (24 bytes)
        for grapheme, seq in rules:
            seq_pad = list(seq[:11]) + [0] * (11 - min(len(seq), 11))
            f.write(struct.pack("<12sB11B", pack_padded_str(grapheme, 12), min(len(seq), 11), *seq_pad))
        # tts_lex_entry_t: 32s + B + 23B (56 bytes)
        for word, seq in lexicon:
            seq_pad = list(seq[:23]) + [0] * (23 - min(len(seq), 23))
            f.write(struct.pack("<32sB23B", pack_padded_str(word, 32), min(len(seq), 23), *seq_pad))
        # tts_pcm_unit_t: 24s + I + I (32 bytes)
        for key, off, blen in unit_entries:
            f.write(struct.pack("<24sII", pack_padded_str(key, 24), off, blen))
        f.write(pcm_pool)

    size_kb = (os.path.getsize(out_path) + 1023) // 1024
    print(f"Built {out_path} ({size_kb} KB, {len(lexicon)} lexicon words, {len(unit_entries)} PCM units)")
    return out_path


def main():
    ap = argparse.ArgumentParser(description="Build .p4tts SD-card models for JC4880P443C")
    ap.add_argument("--out", default="sdcard_models", help="Output root directory (creates models/tts/*.p4tts)")
    ap.add_argument("--wav-dir-gsw", default=None, help="Optional folder of Swiss German .wav word clips")
    ap.add_argument("--wav-dir-de", default=None, help="Optional folder of German .wav word clips")
    ap.add_argument("--wav-dir-en", default=None, help="Optional folder of English .wav word clips")
    args = ap.parse_args()

    tts_dir = os.path.join(args.out, "models", "tts")
    build_model("gsw", tts_dir, args.wav_dir_gsw)
    build_model("de", tts_dir, args.wav_dir_de)
    build_model("en", tts_dir, args.wav_dir_en)
    print(f"\nCopy '{args.out}/models/' onto the root of your FAT32 microSD card (/sdcard/models/tts/).")


if __name__ == "__main__":
    main()
