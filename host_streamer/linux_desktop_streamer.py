#!/usr/bin/env python3
"""
Linux Desktop -> Guition JC4880P443C (ESP32-P4) Hardware-JPEG Streamer + Touch Receiver

Runs on any Linux PC, Raspberry Pi, or Android Termux proot-distro Ubuntu desktop.
Streams baseline JPEGs (480x800 or 800x480) over TCP to the ESP32-P4 hardware JPEG
decoder, and translates GT911 touchscreen events back into X11 mouse input via xdotool.

Dependencies (on the Linux host):
    pip install pillow mss
    sudo apt install xdotool   # (plus xvfb openbox if using a virtual desktop)

Usage:
    # Stream current X11 display at 800x480 landscape:
    python3 linux_desktop_streamer.py --width 800 --height 480 --fps 24 --quality 75

    # Stream portrait 480x800:
    python3 linux_desktop_streamer.py --width 480 --height 800

    # Test pipeline without X11 (animated test card):
    python3 linux_desktop_streamer.py --test-pattern --width 480 --height 800
"""

import argparse
import io
import os
import shutil
import socket
import struct
import subprocess
import threading
import time

from PIL import Image, ImageDraw

try:
    import mss
except ImportError:
    mss = None


def open_mss_capture():
    """Open an mss capture backend, supporting Termux/Android where platform.system() == 'Android'."""
    if mss is None:
        raise RuntimeError("Install 'mss' (pip install mss) or run with --test-pattern")
    try:
        return mss.MSS()
    except Exception:
        from mss.linux import choose_impl as linux_choose_impl
        from mss.screenshot import ScreenShot

        class _TermuxXlibMSS:
            def __init__(self):
                self._impl = linux_choose_impl(backend="xlib")
                self.monitors = self._impl.monitors()

            def grab(self, monitor):
                return ScreenShot(self._impl.grab(monitor), monitor)

            def close(self):
                self._impl.close()

        return _TermuxXlibMSS()


FRAME_HDR_FMT = "<4sHHI"   # magic="P4FR", width, height, payload_len
INPUT_PKT_FMT = "<4sBBHHH" # magic="P4IN", type, flags, x, y, keycode


class X11InputInjector:
    def __init__(self, display_env: str | None, src_w: int, src_h: int, dst_w: int, dst_h: int):
        self.xdotool = shutil.which("xdotool")
        self.env = os.environ.copy()
        if display_env:
            self.env["DISPLAY"] = display_env
        self.src_w = max(1, src_w)
        self.src_h = max(1, src_h)
        self.dst_w = max(1, dst_w)
        self.dst_h = max(1, dst_h)
        self.is_down = False
        self.last_move_ts = 0.0

    def handle_packet(self, ev_type: int, x: int, y: int) -> None:
        if not self.xdotool:
            return
        mx = int(x * self.src_w / self.dst_w)
        my = int(y * self.src_h / self.dst_h)
        now = time.monotonic()

        if ev_type == 1:  # DOWN
            self.is_down = True
            subprocess.Popen(
                [self.xdotool, "mousemove", str(mx), str(my), "mousedown", "1"],
                env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
            )
        elif ev_type == 2:  # MOVE (throttle to ~40 Hz)
            if now - self.last_move_ts >= 0.025:
                self.last_move_ts = now
                subprocess.Popen(
                    [self.xdotool, "mousemove", str(mx), str(my)],
                    env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
                )
        elif ev_type == 3:  # UP
            self.is_down = False
            subprocess.Popen(
                [self.xdotool, "mousemove", str(mx), str(my), "mouseup", "1"],
                env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
            )


def recv_exact(conn: socket.socket, n: int) -> bytes | None:
    chunks = []
    got = 0
    while got < n:
        data = conn.recv(n - got)
        if not data:
            return None
        chunks.append(data)
        got += len(data)
    return b"".join(chunks)


def input_reader_thread(conn: socket.socket, injector: X11InputInjector, stop_evt: threading.Event):
    pkt_size = struct.calcsize(INPUT_PKT_FMT)
    try:
        while not stop_evt.is_set():
            raw = recv_exact(conn, pkt_size)
            if raw is None:
                break
            magic, ev_type, _flags, x, y, _key = struct.unpack(INPUT_PKT_FMT, raw)
            if magic == b"P4IN":
                injector.handle_packet(ev_type, x, y)
    except OSError:
        pass
    finally:
        stop_evt.set()


def make_test_frame(w: int, h: int, tick: int) -> Image.Image:
    img = Image.new("RGB", (w, h), (15, 23, 42))
    draw = ImageDraw.Draw(img)
    bar_x = (tick * 12) % max(1, w - 80)
    draw.rectangle([20, 20, w - 20, h - 20], outline=(56, 189, 248), width=3)
    draw.rectangle([bar_x, h // 2 - 40, bar_x + 80, h // 2 + 40], fill=(34, 197, 94))
    draw.text((40, 40), f"Linux -> JC4880P443C Streamer OK\n{w}x{h}  frame #{tick}", fill=(248, 250, 252))
    return img


def capture_loop(conn: socket.socket, args: argparse.Namespace):
    stop_evt = threading.Event()
    frame_interval = 1.0 / max(1, args.fps)

    # Ensure dimensions are multiples of 16 (required by ESP32-P4 HW JPEG decoder)
    out_w = (args.width // 16) * 16
    out_h = (args.height // 16) * 16

    sct = None
    monitor = None
    src_w, src_h = out_w, out_h

    if not args.test_pattern:
        if mss is None:
            raise RuntimeError("Install 'mss' (pip install mss) or run with --test-pattern")
        if args.display:
            os.environ["DISPLAY"] = args.display
        sct = open_mss_capture()
        mon_idx = min(args.monitor, len(sct.monitors) - 1)
        monitor = sct.monitors[mon_idx]
        src_w, src_h = monitor["width"], monitor["height"]
        print(f"[streamer] Capturing X11 monitor #{mon_idx} ({src_w}x{src_h}) -> {out_w}x{out_h} @ {args.fps} FPS")
    else:
        print(f"[streamer] Streaming animated test pattern ({out_w}x{out_h}) @ {args.fps} FPS")

    injector = X11InputInjector(args.display, src_w, src_h, out_w, out_h)
    t = threading.Thread(target=input_reader_thread, args=(conn, injector, stop_evt), daemon=True)
    t.start()

    tick = 0
    try:
        while not stop_evt.is_set():
            t0 = time.monotonic()

            if args.test_pattern:
                img = make_test_frame(out_w, out_h, tick)
            else:
                raw = sct.grab(monitor)
                img = Image.frombytes("RGB", raw.size, raw.rgb)
                if img.size != (out_w, out_h):
                    img = img.resize((out_w, out_h), Image.Resampling.BILINEAR)

            buf = io.BytesIO()
            # Baseline JPEG (progressive=False) with 4:2:0 subsampling for ESP32-P4 HW decoder
            img.save(buf, format="JPEG", quality=args.quality, subsampling="4:2:0", progressive=False, optimize=False)
            payload = buf.getvalue()

            hdr = struct.pack(FRAME_HDR_FMT, b"P4FR", out_w, out_h, len(payload))
            conn.sendall(hdr + payload)

            tick += 1
            elapsed = time.monotonic() - t0
            if elapsed < frame_interval:
                time.sleep(frame_interval - elapsed)
    except OSError as exc:
        print(f"[streamer] Client disconnected: {exc}")
    finally:
        stop_evt.set()
        if sct is not None:
            sct.close()


def main():
    parser = argparse.ArgumentParser(description="Linux GUI Streamer for Guition JC4880P443C (ESP32-P4)")
    parser.add_argument("--bind", default="0.0.0.0", help="Listen address (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=5909, help="TCP port (default: 5909)")
    parser.add_argument("--width", type=int, default=480, help="Output width, multiple of 16 (480 or 800)")
    parser.add_argument("--height", type=int, default=800, help="Output height, multiple of 16 (800 or 480)")
    parser.add_argument("--fps", type=int, default=24, help="Target FPS (default: 24)")
    parser.add_argument("--quality", type=int, default=75, help="JPEG quality 30-95 (default: 75)")
    parser.add_argument("--display", default=None, help="X11 DISPLAY (e.g. :99 for Xvfb)")
    parser.add_argument("--monitor", type=int, default=1, help="mss monitor index (default: 1)")
    parser.add_argument("--test-pattern", action="store_true", help="Stream test pattern without X11")
    args = parser.parse_args()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.bind, args.port))
    srv.listen(1)
    print(f"[streamer] Listening on {args.bind}:{args.port} — tap 'Connect Linux GUI' on your JC4880P443C")

    while True:
        conn, addr = srv.accept()
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        print(f"[streamer] Connected from {addr[0]}:{addr[1]}")
        try:
            capture_loop(conn, args)
        finally:
            conn.close()


if __name__ == "__main__":
    main()
