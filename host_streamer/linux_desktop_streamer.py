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
import ipaddress
import os
import re
import shutil
import socket
import struct
import subprocess
import threading
import time

from PIL import Image, ImageChops, ImageDraw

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


FRAME_HDR_FMT = "<4sHHI"     # magic="P4FR"/"P4TL"/"P4H2", width, height, payload_len
TILE_RECT_FMT = "<HHHH"      # x, y, w, h (multiples of 16)
INPUT_PKT_FMT = "<4sBBHHH"   # magic="P4IN", type, flags, x, y, keycode

P4_IN_TOUCH_DOWN  = 1
P4_IN_TOUCH_MOVE  = 2
P4_IN_TOUCH_UP    = 3
P4_IN_MOUSE_MOVE  = 4
P4_IN_MOUSE_BTN   = 5
P4_IN_KEY_DOWN    = 6
P4_IN_KEY_UP      = 7
P4_IN_MOUSE_WHEEL = 8
P4_IN_SET_CODEC   = 9

CODEC_JPEG_TILES  = 0
CODEC_H264        = 1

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


class StreamModeState:
    def __init__(self, initial_codec: int):
        self.lock = threading.Lock()
        self.codec = initial_codec
        self.force_keyframe = True

    def set_codec(self, codec: int) -> None:
        with self.lock:
            new_c = CODEC_H264 if codec == CODEC_H264 else CODEC_JPEG_TILES
            if new_c != self.codec:
                self.codec = new_c
                self.force_keyframe = True
                print(f"[streamer] Switched codec -> {'H.264 Baseline' if new_c == CODEC_H264 else 'HW JPEG Dirty-Tiles'}")

    def get(self) -> tuple[int, bool]:
        with self.lock:
            c, fk = self.codec, self.force_keyframe
            self.force_keyframe = False
            return c, fk


class H264EncoderPipe:
    """Zero-latency Constrained Baseline H.264 encoder pipe (compatible with ESP32-P4 TinyH264)."""

    AUD_PREFIX = b"\x00\x00\x00\x01\x09"

    def __init__(self, w: int, h: int, fps: int, bitrate: str, threads: int, conn: socket.socket,
                 conn_lock: threading.Lock, stop_evt: threading.Event):
        self.w = w
        self.h = h
        self.conn = conn
        self.conn_lock = conn_lock
        self.stop_evt = stop_evt
        self._local_stop = threading.Event()
        self.proc = None
        self._reader = None

        ffmpeg = shutil.which("ffmpeg")
        if not ffmpeg:
            raise RuntimeError("ffmpeg not found in PATH — install ffmpeg for H.264 mode")

        t_cnt = max(1, int(threads))
        cmd = [
            ffmpeg, "-loglevel", "error", "-threads", str(t_cnt),
            "-f", "rawvideo", "-pix_fmt", "rgb24",
            "-s", f"{w}x{h}", "-r", str(fps), "-i", "pipe:0",
            "-c:v", "libx264", "-threads", str(t_cnt),
            "-profile:v", "baseline", "-level", "3.1",
            "-preset", "ultrafast", "-tune", "zerolatency",
            "-pix_fmt", "yuv420p",
            "-x264-params",
            "cabac=0:bframes=0:ref=1:8x8dct=0:weightp=0:repeat-headers=1:annexb=1:aud=1:keyint=30:min-keyint=15:sliced-threads=0:rc-lookahead=0:sync-lookahead=0",
            "-b:v", bitrate, "-maxrate", bitrate, "-bufsize", bitrate,
            "-f", "h264", "pipe:1",
        ]
        self.proc = subprocess.Popen(
            cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, bufsize=0
        )
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()

    def _emit_au(self, au: bytes) -> None:
        # Strip leading 6-byte AUD (00 00 00 01 09 xx) if present
        if au.startswith(self.AUD_PREFIX) and len(au) > 6:
            au = au[6:]
        if not au or len(au) > 250000:
            return
        hdr = struct.pack(FRAME_HDR_FMT, b"P4H2", self.w, self.h, len(au))
        with self.conn_lock:
            self.conn.sendall(hdr + au)

    def _read_loop(self) -> None:
        buf = bytearray()
        try:
            assert self.proc and self.proc.stdout
            while not self._local_stop.is_set() and not self.stop_evt.is_set():
                chunk = self.proc.stdout.read1(16384) if hasattr(self.proc.stdout, "read1") else self.proc.stdout.read(4096)
                if not chunk:
                    break
                buf.extend(chunk)
                # Split Access Units at AUD boundaries (00 00 00 01 09)
                while True:
                    first = buf.find(self.AUD_PREFIX)
                    if first < 0:
                        break
                    if first > 0:
                        del buf[:first]
                    second = buf.find(self.AUD_PREFIX, 6)
                    if second < 0:
                        break
                    au = bytes(buf[:second])
                    del buf[:second]
                    self._emit_au(au)
        except OSError:
            self.stop_evt.set()

    def write_rgb(self, rgb_bytes: bytes) -> None:
        if self.proc and self.proc.stdin and not self._local_stop.is_set():
            self.proc.stdin.write(rgb_bytes)
            self.proc.stdin.flush()

    def close(self) -> None:
        self._local_stop.set()
        if self.proc:
            try:
                if self.proc.stdin:
                    self.proc.stdin.close()
            except Exception:
                pass
            try:
                self.proc.terminate()
                self.proc.wait(timeout=1.0)
            except Exception:
                try:
                    self.proc.kill()
                except Exception:
                    pass
            self.proc = None


def input_reader_thread(conn: socket.socket, injector: X11InputInjector,
                        mode_state: StreamModeState, stop_evt: threading.Event):
    pkt_size = struct.calcsize(INPUT_PKT_FMT)
    try:
        while not stop_evt.is_set():
            raw = recv_exact(conn, pkt_size)
            if raw is None:
                break
            magic, ev_type, flags, x, y, keycode = struct.unpack(INPUT_PKT_FMT, raw)
            if magic == b"P4IN":
                if ev_type == P4_IN_SET_CODEC:
                    mode_state.set_codec(flags)
                else:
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


USB_TETHER_IFACE_PREFIXES = ("rndis", "ncm", "usb", "enx", "eth")


def detect_ipv4_interfaces() -> list[tuple[str, str, str]]:
    """Return list of (iface, ip, netmask) for active non-loopback IPv4 interfaces."""
    results: list[tuple[str, str, str]] = []
    out = ""
    for cmd in (["ip", "-4", "-o", "addr", "show"], ["ifconfig"]):
        if shutil.which(cmd[0]):
            try:
                out = subprocess.check_output(cmd, stderr=subprocess.DEVNULL, text=True, timeout=2)
                if out:
                    break
            except Exception:
                pass

    if "inet " in out and "netmask" in out:
        cur_if = None
        for line in out.splitlines():
            m_if = re.match(r"^([a-zA-Z0-9_.:-]+):\s+flags=", line)
            if m_if:
                cur_if = m_if.group(1)
                continue
            if cur_if and cur_if != "lo":
                m_ip = re.search(r"inet\s+(\d+\.\d+\.\d+\.\d+)\s+netmask\s+(\d+\.\d+\.\d+\.\d+)", line)
                if m_ip:
                    results.append((cur_if, m_ip.group(1), m_ip.group(2)))
    else:
        for line in out.splitlines():
            m = re.match(r"^\d+:\s+([a-zA-Z0-9_.:-]+)\s+inet\s+(\d+\.\d+\.\d+\.\d+)/(\d+)", line)
            if m and m.group(1) != "lo":
                net = ipaddress.IPv4Network(f"{m.group(2)}/{m.group(3)}", strict=False)
                results.append((m.group(1), m.group(2), str(net.netmask)))
    return results


def is_usb_tether_local_ip(local_ip: str) -> tuple[bool, str]:
    """Return (is_usb, iface_name) for the local IP that accepted a client socket."""
    # Local loopback is used by termux_usb_bridge.py (direct USB-CDC to 303a:1001)
    if local_ip == "127.0.0.1":
        return True, "usb-cdc"
    for iface, ip, _ in detect_ipv4_interfaces():
        if ip == local_ip:
            return iface.startswith(USB_TETHER_IFACE_PREFIXES), iface
    # Fallback heuristic for standard Android USB RNDIS/NCM subnets
    if local_ip.startswith("192.168.42."):
        return True, "usb-tether"
    return False, "unknown"


def log_preferred_endpoints(port: int) -> None:
    ifaces = detect_ipv4_interfaces()
    usb_eps = [(i, ip) for i, ip, _ in ifaces if i.startswith(USB_TETHER_IFACE_PREFIXES)]
    wifi_eps = [(i, ip) for i, ip, _ in ifaces if i.startswith(("wlan", "ap"))]
    if usb_eps:
        for iface, ip in usb_eps:
            print(f"[streamer] PREFERRED USB-Tethering endpoint ({iface}): {ip}:{port}")
    else:
        print("[streamer] USB-Tethering interface (rndis0/ncm0/usb0) not active yet — will auto-prefer as soon as connected")
    for iface, ip in wifi_eps:
        print(f"[streamer] Fallback Wi-Fi/Hotspot endpoint ({iface}): {ip}:{port}")


def capture_loop(conn: socket.socket, args: argparse.Namespace, ext_stop: threading.Event | None = None):
    stop_evt = ext_stop if ext_stop is not None else threading.Event()
    conn_lock = threading.Lock()
    frame_interval = 1.0 / max(1, args.fps)

    # Ensure dimensions are multiples of 16 (required by ESP32-P4 HW JPEG & H.264)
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

    init_codec = CODEC_H264 if args.codec == "h264" else CODEC_JPEG_TILES
    mode_state = StreamModeState(init_codec)
    injector = X11InputInjector(args.display, src_w, src_h, out_w, out_h)
    t = threading.Thread(target=input_reader_thread, args=(conn, injector, mode_state, stop_evt), daemon=True)
    t.start()

    prev_img: Image.Image | None = None
    h264_pipe: H264EncoderPipe | None = None
    last_send_t = time.monotonic()
    tick = 0

    try:
        while not stop_evt.is_set():
            t0 = time.monotonic()
            codec, force_kf = mode_state.get()

            if args.test_pattern:
                img = make_test_frame(out_w, out_h, tick)
            else:
                raw = sct.grab(monitor)
                img = Image.frombytes("RGB", raw.size, raw.rgb)
                if img.size != (out_w, out_h):
                    img = img.resize((out_w, out_h), Image.Resampling.BILINEAR)

            if codec == CODEC_H264:
                prev_img = None
                if h264_pipe is None:
                    try:
                        h264_pipe = H264EncoderPipe(out_w, out_h, args.fps, args.h264_bitrate, args.threads,
                                                    conn, conn_lock, stop_evt)
                    except Exception as exc:
                        print(f"[streamer] H.264 unavailable ({exc}); falling back to HW JPEG Dirty-Tiles")
                        mode_state.set_codec(CODEC_JPEG_TILES)
                        continue
                h264_pipe.write_rgb(img.tobytes())
                last_send_t = t0
            else:
                if h264_pipe is not None:
                    h264_pipe.close()
                    h264_pipe = None
                    prev_img = None

                if args.codec == "jpeg" or prev_img is None or force_kf:
                    buf = io.BytesIO()
                    img.save(buf, format="JPEG", quality=args.quality,
                             subsampling="4:2:0", progressive=False, optimize=True)
                    payload = buf.getvalue()
                    hdr = struct.pack(FRAME_HDR_FMT, b"P4FR", out_w, out_h, len(payload))
                    with conn_lock:
                        conn.sendall(hdr + payload)
                    prev_img = img
                    last_send_t = t0
                else:
                    bbox = ImageChops.difference(img, prev_img).getbbox()
                    if bbox is None:
                        if t0 - last_send_t >= 1.0:
                            hdr = struct.pack(FRAME_HDR_FMT, b"P4TL", out_w, out_h, 0)
                            rect = struct.pack(TILE_RECT_FMT, 0, 0, 0, 0)
                            with conn_lock:
                                conn.sendall(hdr + rect)
                            last_send_t = t0
                    else:
                        x0 = bbox[0] & ~15
                        y0 = bbox[1] & ~15
                        x1 = min(out_w, (bbox[2] + 15) & ~15)
                        y1 = min(out_h, (bbox[3] + 15) & ~15)
                        tw = max(16, x1 - x0)
                        th = max(16, y1 - y0)
                        if x0 + tw > out_w:
                            x0 = max(0, out_w - tw)
                        if y0 + th > out_h:
                            y0 = max(0, out_h - th)

                        if (tw * th) >= (out_w * out_h * 7) // 10:
                            buf = io.BytesIO()
                            img.save(buf, format="JPEG", quality=args.quality,
                                     subsampling="4:2:0", progressive=False, optimize=True)
                            payload = buf.getvalue()
                            hdr = struct.pack(FRAME_HDR_FMT, b"P4FR", out_w, out_h, len(payload))
                            with conn_lock:
                                conn.sendall(hdr + payload)
                        else:
                            tile = img.crop((x0, y0, x0 + tw, y0 + th))
                            buf = io.BytesIO()
                            tile.save(buf, format="JPEG", quality=args.quality,
                                      subsampling="4:2:0", progressive=False, optimize=True)
                            payload = buf.getvalue()
                            hdr = struct.pack(FRAME_HDR_FMT, b"P4TL", out_w, out_h, len(payload))
                            rect = struct.pack(TILE_RECT_FMT, x0, y0, tw, th)
                            with conn_lock:
                                conn.sendall(hdr + rect + payload)
                        prev_img = img
                        last_send_t = t0

            tick += 1
            elapsed = time.monotonic() - t0
            if elapsed < frame_interval:
                time.sleep(frame_interval - elapsed)
    except OSError as exc:
        print(f"[streamer] Client disconnected: {exc}")
    finally:
        stop_evt.set()
        if h264_pipe is not None:
            h264_pipe.close()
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
    parser.add_argument("--codec", choices=["jpeg-tiles", "h264", "jpeg"], default="jpeg-tiles",
                        help="Default stream codec (JC4880P443C can toggle live between jpeg-tiles and h264)")
    parser.add_argument("--h264-bitrate", default="1000k", help="H.264 target bitrate (default: 1000k)")
    parser.add_argument("--threads", type=int, default=6, help="Encoder CPU threads (default: 6)")
    parser.add_argument("--prefer-usb-tether", action="store_true",
                        help="Always prefer USB-tethered clients (rndis0/ncm0/usb0/eth0) and preempt Wi-Fi if USB connects")
    parser.add_argument("--display", default=None, help="X11 DISPLAY (e.g. :99 for Xvfb)")
    parser.add_argument("--monitor", type=int, default=1, help="mss monitor index (default: 1)")
    parser.add_argument("--test-pattern", action="store_true", help="Stream test pattern without X11")
    args = parser.parse_args()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.bind, args.port))
    srv.listen(4)
    print(f"[streamer] Listening on {args.bind}:{args.port} — tap 'Connect Linux GUI' on your JC4880P443C")
    if args.prefer_usb_tether:
        log_preferred_endpoints(args.port)

    active_lock = threading.Lock()
    active_state: dict = {"thread": None, "stop": None, "conn": None, "is_usb": False}

    def run_client(c: socket.socket, peer: tuple[str, int], local_ip: str, is_usb: bool, iface: str, stop_ev: threading.Event):
        kind = f"USB-TETHER/{iface}" if is_usb else f"NET/{iface}"
        print(f"[streamer] Connected from {peer[0]}:{peer[1]} via {kind} ({local_ip})")
        try:
            capture_loop(c, args, ext_stop=stop_ev)
        finally:
            try:
                c.close()
            except OSError:
                pass
            with active_lock:
                if active_state["conn"] is c:
                    active_state["thread"] = None
                    active_state["stop"] = None
                    active_state["conn"] = None
                    active_state["is_usb"] = False
            print(f"[streamer] Session ended for {peer[0]}:{peer[1]} ({kind})")

    while True:
        conn, addr = srv.accept()
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        local_ip = conn.getsockname()[0]
        is_usb, iface = is_usb_tether_local_ip(local_ip)

        with active_lock:
            cur_t = active_state["thread"]
            cur_alive = cur_t is not None and cur_t.is_alive()
            if cur_alive:
                if args.prefer_usb_tether and active_state["is_usb"] and not is_usb:
                    print(f"[streamer] Keeping active USB-tether session; rejecting Wi-Fi client {addr[0]}:{addr[1]}")
                    conn.close()
                    continue
                if args.prefer_usb_tether and is_usb and not active_state["is_usb"]:
                    print(f"[streamer] Preempting Wi-Fi session in favor of USB-tether client {addr[0]}:{addr[1]}")
                else:
                    print(f"[streamer] Replacing previous session with {addr[0]}:{addr[1]}")
                if active_state["stop"]:
                    active_state["stop"].set()
                if active_state["conn"]:
                    try:
                        active_state["conn"].shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
            old_t = cur_t if cur_alive else None

        if old_t is not None:
            old_t.join(timeout=2.0)

        stop_ev = threading.Event()
        th = threading.Thread(target=run_client, args=(conn, addr, local_ip, is_usb, iface, stop_ev), daemon=True)
        with active_lock:
            active_state["thread"] = th
            active_state["stop"] = stop_ev
            active_state["conn"] = conn
            active_state["is_usb"] = is_usb
        th.start()


if __name__ == "__main__":
    main()
