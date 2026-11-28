#!/usr/bin/env python3
"""
Linux Desktop -> Guition JC4880P443C (ESP32-P4) Hardware-JPEG Streamer + Touch & USB HID Receiver

Runs on any Linux PC, Raspberry Pi, or Android Termux Xvfb desktop.
Streams baseline JPEGs (480x800 or 800x480) over TCP to the ESP32-P4 hardware JPEG
decoder, and translates GT911 touchscreen events plus USB-Hub HID mouse (move,
left/middle/right click, wheel) and keyboard (full keydown/keyup + modifiers) events
into X11 input via xdotool.

Dependencies (on the Linux host):
    pip install pillow mss
    sudo apt install xdotool   # (plus xvfb openbox/xfce4 if using a virtual desktop)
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


FRAME_HDR_FMT = "<4sHHI"    # magic="P4FR", width, height, payload_len
INPUT_PKT_FMT = "<4sBBHHH"  # magic="P4IN", type, flags, x, y, keycode

P4_IN_TOUCH_DOWN  = 1
P4_IN_TOUCH_MOVE  = 2
P4_IN_TOUCH_UP    = 3
P4_IN_MOUSE_MOVE  = 4
P4_IN_MOUSE_BTN   = 5
P4_IN_KEY_DOWN    = 6
P4_IN_KEY_UP      = 7
P4_IN_MOUSE_WHEEL = 8

# USB HID Usage Table (Page 0x07) -> X11 KeySym names accepted by xdotool
HID_TO_X11_KEYSYM: dict[int, str] = {
    # Letters A-Z
    0x04: "a", 0x05: "b", 0x06: "c", 0x07: "d", 0x08: "e", 0x09: "f",
    0x0A: "g", 0x0B: "h", 0x0C: "i", 0x0D: "j", 0x0E: "k", 0x0F: "l",
    0x10: "m", 0x11: "n", 0x12: "o", 0x13: "p", 0x14: "q", 0x15: "r",
    0x16: "s", 0x17: "t", 0x18: "u", 0x19: "v", 0x1A: "w", 0x1B: "x",
    0x1C: "y", 0x1D: "z",
    # Number row 1-9, 0
    0x1E: "1", 0x1F: "2", 0x20: "3", 0x21: "4", 0x22: "5",
    0x23: "6", 0x24: "7", 0x25: "8", 0x26: "9", 0x27: "0",
    # Control & whitespace
    0x28: "Return",
    0x29: "Escape",
    0x2A: "BackSpace",
    0x2B: "Tab",
    0x2C: "space",
    # Punctuation
    0x2D: "minus",
    0x2E: "equal",
    0x2F: "bracketleft",
    0x30: "bracketright",
    0x31: "backslash",
    0x32: "numbersign",
    0x33: "semicolon",
    0x34: "apostrophe",
    0x35: "grave",
    0x36: "comma",
    0x37: "period",
    0x38: "slash",
    0x39: "Caps_Lock",
    # Function keys F1-F12
    0x3A: "F1",  0x3B: "F2",  0x3C: "F3",  0x3D: "F4",
    0x3E: "F5",  0x3F: "F6",  0x40: "F7",  0x41: "F8",
    0x42: "F9",  0x43: "F10", 0x44: "F11", 0x45: "F12",
    # Navigation cluster
    0x46: "Print",
    0x47: "Scroll_Lock",
    0x48: "Pause",
    0x49: "Insert",
    0x4A: "Home",
    0x4B: "Prior",
    0x4C: "Delete",
    0x4D: "End",
    0x4E: "Next",
    0x4F: "Right",
    0x50: "Left",
    0x51: "Down",
    0x52: "Up",
    # Numeric keypad
    0x53: "Num_Lock",
    0x54: "KP_Divide",
    0x55: "KP_Multiply",
    0x56: "KP_Subtract",
    0x57: "KP_Add",
    0x58: "KP_Enter",
    0x59: "KP_1", 0x5A: "KP_2", 0x5B: "KP_3",
    0x5C: "KP_4", 0x5D: "KP_5", 0x5E: "KP_6",
    0x5F: "KP_7", 0x60: "KP_8", 0x61: "KP_9",
    0x62: "KP_0", 0x63: "KP_Decimal",
    0x64: "less",
    0x65: "Menu",
    0x67: "KP_Equal",
    # Modifiers (Left/Right Ctrl, Shift, Alt, Super/GUI)
    0xE0: "Control_L",
    0xE1: "Shift_L",
    0xE2: "Alt_L",
    0xE3: "Super_L",
    0xE4: "Control_R",
    0xE5: "Shift_R",
    0xE6: "ISO_Level3_Shift",
    0xE7: "Super_R",
}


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
        self.last_move_ts = 0.0
        self.pressed_keys: set[str] = set()
        self.pressed_buttons: set[int] = set()
        self._proc: subprocess.Popen | None = None
        self._lock = threading.Lock()
        self._ensure_proc()

    def _ensure_proc(self) -> None:
        if not self.xdotool:
            return
        if self._proc is not None and self._proc.poll() is None:
            return
        try:
            self._proc = subprocess.Popen(
                [self.xdotool, "-"],
                stdin=subprocess.PIPE,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                env=self.env,
                text=True,
                bufsize=1,
            )
        except OSError:
            self._proc = None

    def _send_cmd(self, cmd: str) -> None:
        if not self.xdotool:
            return
        with self._lock:
            self._ensure_proc()
            if self._proc is not None and self._proc.stdin is not None:
                try:
                    self._proc.stdin.write(cmd + "\n")
                    self._proc.stdin.flush()
                    return
                except OSError:
                    self._proc = None
            # Fallback single-shot invocation
            subprocess.Popen(
                [self.xdotool] + cmd.split(),
                env=self.env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )

    def _scale_xy(self, x: int, y: int) -> tuple[int, int]:
        mx = max(0, min(self.src_w - 1, int(x * self.src_w / self.dst_w)))
        my = max(0, min(self.src_h - 1, int(y * self.src_h / self.dst_h)))
        return mx, my

    def handle_packet(self, ev_type: int, flags: int, x: int, y: int, keycode: int) -> None:
        if not self.xdotool:
            return
        now = time.monotonic()

        if ev_type == P4_IN_TOUCH_DOWN:
            mx, my = self._scale_xy(x, y)
            self.pressed_buttons.add(1)
            self._send_cmd(f"mousemove {mx} {my} mousedown 1")

        elif ev_type == P4_IN_TOUCH_MOVE:
            if now - self.last_move_ts >= 0.016:
                self.last_move_ts = now
                mx, my = self._scale_xy(x, y)
                self._send_cmd(f"mousemove {mx} {my}")

        elif ev_type == P4_IN_TOUCH_UP:
            mx, my = self._scale_xy(x, y)
            self.pressed_buttons.discard(1)
            self._send_cmd(f"mousemove {mx} {my} mouseup 1")

        elif ev_type == P4_IN_MOUSE_MOVE:
            if now - self.last_move_ts >= 0.012:
                self.last_move_ts = now
                mx, my = self._scale_xy(x, y)
                self._send_cmd(f"mousemove {mx} {my}")

        elif ev_type == P4_IN_MOUSE_BTN:
            mx, my = self._scale_xy(x, y)
            pressed = (flags & 0x80) != 0
            btn = flags & 0x0F
            if btn in (1, 2, 3):
                if pressed:
                    self.pressed_buttons.add(btn)
                    self._send_cmd(f"mousemove {mx} {my} mousedown {btn}")
                else:
                    self.pressed_buttons.discard(btn)
                    self._send_cmd(f"mousemove {mx} {my} mouseup {btn}")

        elif ev_type == P4_IN_MOUSE_WHEEL:
            delta = struct.unpack("<b", bytes([flags & 0xFF]))[0]
            if delta != 0:
                mx, my = self._scale_xy(x, y)
                wheel_btn = 4 if delta > 0 else 5
                clicks = min(5, abs(delta))
                self._send_cmd(f"mousemove {mx} {my} click --repeat {clicks} {wheel_btn}")

        elif ev_type in (P4_IN_KEY_DOWN, P4_IN_KEY_UP):
            keysym = HID_TO_X11_KEYSYM.get(keycode)
            if not keysym:
                return
            if ev_type == P4_IN_KEY_DOWN:
                self.pressed_keys.add(keysym)
                self._send_cmd(f"keydown {keysym}")
            else:
                self.pressed_keys.discard(keysym)
                self._send_cmd(f"keyup {keysym}")

    def release_all(self) -> None:
        """Release any held keys or mouse buttons on disconnect so X11 never gets stuck."""
        for keysym in list(self.pressed_keys):
            self._send_cmd(f"keyup {keysym}")
        self.pressed_keys.clear()
        for btn in list(self.pressed_buttons):
            self._send_cmd(f"mouseup {btn}")
        self.pressed_buttons.clear()
        with self._lock:
            if self._proc is not None:
                try:
                    if self._proc.stdin:
                        self._proc.stdin.close()
                    self._proc.wait(timeout=1.0)
                except Exception:
                    self._proc.kill()
                self._proc = None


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
            magic, ev_type, flags, x, y, keycode = struct.unpack(INPUT_PKT_FMT, raw)
            if magic == b"P4IN":
                injector.handle_packet(ev_type, flags, x, y, keycode)
    except OSError:
        pass
    finally:
        injector.release_all()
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
