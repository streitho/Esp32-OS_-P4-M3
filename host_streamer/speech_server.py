#!/usr/bin/env python3
"""
Optional LAN Neural Speech Bridge (Port 5910) for JC-ESP32P4-M3 / Guition JC4880P443C

Provides studio-quality neural Speech-to-Text (Whisper / Swiss German Whisper) and
Text-to-Speech (Piper / edge-tts / espeak-ng) over local Wi-Fi when "LAN Neural" is
toggled ON in the touchscreen Speech tab.

Endpoints:
  POST /stt?lang=gsw|de|en   (body: 16 kHz mono WAV -> returns UTF-8 text)
  POST /tts?lang=gsw|de|en   (body: UTF-8 text -> returns 16 kHz mono WAV)

Optional dependencies (install whichever backends you prefer):
  pip3 install faster-whisper edge-tts pydub
  # or install system packages: piper, espeak-ng, ffmpeg
"""

import argparse
import asyncio
import http.server
import io
import os
import shutil
import subprocess
import tempfile
import urllib.parse

WHISPER_MODEL = None
WHISPER_MODEL_NAME = "small"


def load_whisper(model_name: str):
    global WHISPER_MODEL
    if WHISPER_MODEL is None:
        from faster_whisper import WhisperModel
        print(f"[STT] Loading faster-whisper model '{model_name}'...")
        WHISPER_MODEL = WhisperModel(model_name, device="cpu", compute_type="int8")
    return WHISPER_MODEL


def transcribe_wav(wav_bytes: bytes, lang: str) -> str:
    try:
        model = load_whisper(WHISPER_MODEL_NAME)
    except Exception as e:
        return f"[Install faster-whisper on host: {e}]"

    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tf:
        tf.write(wav_bytes)
        tmp_path = tf.name
    try:
        # Swiss German uses German language token with dialect prompt (or a fine-tuned Swiss Whisper model)
        w_lang = "de" if lang in ("gsw", "de") else "en"
        prompt = "Grüezi mitenand, Schwiizerdütsch." if lang == "gsw" else None
        segments, _ = model.transcribe(tmp_path, language=w_lang, initial_prompt=prompt)
        return " ".join(s.text.strip() for s in segments).strip() or "(silence)"
    finally:
        if os.path.exists(tmp_path):
            os.remove(tmp_path)


def synthesize_tts_wav(text: str, lang: str) -> bytes:
    # 1. Try edge-tts (supports Swiss German accent de-CH-LeniNeural, de-DE, en-US) + ffmpeg -> 16kHz WAV
    ffmpeg = shutil.which("ffmpeg")
    try:
        import edge_tts
        if ffmpeg:
            voice_map = {
                "gsw": "de-CH-LeniNeural",
                "de":  "de-DE-KatjaNeural",
                "en":  "en-US-AriaNeural",
            }
            voice = voice_map.get(lang, "de-CH-LeniNeural")

            async def _gen(mp3_path: str):
                comm = edge_tts.Communicate(text, voice)
                await comm.save(mp3_path)

            with tempfile.NamedTemporaryFile(suffix=".mp3", delete=False) as tf:
                mp3_path = tf.name
            try:
                asyncio.run(_gen(mp3_path))
                proc = subprocess.run(
                    [ffmpeg, "-y", "-i", mp3_path, "-ar", "16000", "-ac", "1", "-f", "wav", "pipe:1"],
                    stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, check=True,
                )
                return proc.stdout
            finally:
                if os.path.exists(mp3_path):
                    os.remove(mp3_path)
    except Exception:
        pass

    # 2. Fallback to espeak-ng -> 16 kHz mono WAV
    espeak = shutil.which("espeak-ng") or shutil.which("espeak")
    if espeak:
        v = "de" if lang in ("gsw", "de") else "en"
        with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tf:
            wav_path = tf.name
        try:
            subprocess.run([espeak, "-v", v, "-w", wav_path, text], check=True)
            with open(wav_path, "rb") as f:
                return f.read()
        finally:
            if os.path.exists(wav_path):
                os.remove(wav_path)

    raise RuntimeError("No TTS backend found (install edge-tts + ffmpeg, or espeak-ng)")


class SpeechHandler(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        parsed = urllib.parse.urlparse(self.path)
        qs = urllib.parse.parse_qs(parsed.query)
        lang = qs.get("lang", ["gsw"])[0]
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length) if length > 0 else b""

        if parsed.path == "/stt":
            text = transcribe_wav(body, lang)
            print(f"[STT {lang}] -> {text}")
            out = text.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Length", str(len(out)))
            self.end_headers()
            self.wfile.write(out)
        elif parsed.path == "/tts":
            text = body.decode("utf-8", errors="ignore").strip()
            print(f"[TTS {lang}] <- {text}")
            try:
                wav = synthesize_tts_wav(text, lang)
                self.send_response(200)
                self.send_header("Content-Type", "audio/wav")
                self.send_header("Content-Length", str(len(wav)))
                self.end_headers()
                self.wfile.write(wav)
            except Exception as e:
                err = str(e).encode("utf-8")
                self.send_response(500)
                self.send_header("Content-Length", str(len(err)))
                self.end_headers()
                self.wfile.write(err)
        else:
            self.send_response(404)
            self.end_headers()


def main():
    global WHISPER_MODEL_NAME
    ap = argparse.ArgumentParser(description="LAN Neural Speech Bridge for JC4880P443C")
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=5910)
    ap.add_argument("--whisper-model", default="small",
                    help="faster-whisper model (e.g. tiny, base, small, or Swiss-German CTranslate2 dir)")
    args = ap.parse_args()
    WHISPER_MODEL_NAME = args.whisper_model

    srv = http.server.ThreadingHTTPServer((args.host, args.port), SpeechHandler)
    print(f"JC4880P443C LAN Neural Speech Server listening on http://{args.host}:{args.port}")
    print("  POST /stt?lang=gsw|de|en   (16kHz WAV -> text)")
    print("  POST /tts?lang=gsw|de|en   (text -> 16kHz WAV)")
    srv.serve_forever()


if __name__ == "__main__":
    main()
