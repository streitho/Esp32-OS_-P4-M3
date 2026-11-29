#!/data/data/com.termux/files/usr/bin/python3
"""
Direct USB-CDC Bridge for Guition JC4880P443C (ESP32-P4, VID:PID 303a:1001)
over Android `termux-usb` (no root, no Wi-Fi required!).

Bridges raw usbfs bulk endpoints (EP 0x01 OUT / EP 0x81 IN) of the ESP32-P4
USB-Serial/JTAG controller directly to `linux_desktop_streamer.py` on 127.0.0.1:5909.

Usage (Termux):
    termux-usb -r -E -e /path/to/termux_usb_bridge.py /dev/bus/usb/001/002
Or via helper script:
    ~/start_usb_p4.sh
"""

import array
import errno
import fcntl
import os
import socket
import struct
import sys
import threading
import time

USBDEVFS_CONTROL          = 0xC0185500
USBDEVFS_BULK             = 0xC0185502
USBDEVFS_CLAIMINTERFACE   = 0x8004550F
USBDEVFS_RELEASEINTERFACE = 0x80045510
USBDEVFS_IOCTL            = 0xC0105512
USBDEVFS_DISCONNECT       = 0x00005516

EP_OUT = 0x01
EP_IN  = 0x81
CTRL_IF = 0
DATA_IF = 1


class UsbCdcDevice:
    def __init__(self, fd: int):
        self.fd = fd
        self._closed = False
        for ifno in (CTRL_IF, DATA_IF):
            try:
                fcntl.ioctl(self.fd, USBDEVFS_IOCTL, struct.pack("<iiQ", ifno, USBDEVFS_DISCONNECT, 0))
            except OSError:
                pass
            fcntl.ioctl(self.fd, USBDEVFS_CLAIMINTERFACE, struct.pack("<I", ifno))

        # Keep DTR=0, RTS=0 so we NEVER reset the running ESP32-P4 firmware!
        self._ctrl(0x21, 0x22, 0x0000, CTRL_IF, b"")
        # Line coding (USB-CDC ignores baudrate and runs at full 12 Mbps USB speed)
        self._ctrl(0x21, 0x20, 0x0000, CTRL_IF, struct.pack("<IBBB", 921600, 0, 0, 8))

    def _ctrl(self, req_type: int, req: int, val: int, idx: int, data: bytes, timeout_ms: int = 1000):
        buf = array.array("B", data)
        addr = buf.buffer_info()[0] if len(buf) else 0
        pkt = struct.pack("<BBHHHI4xQ", req_type, req, val, idx, len(buf), timeout_ms, addr)
        try:
            fcntl.ioctl(self.fd, USBDEVFS_CONTROL, pkt)
        except OSError:
            pass

    def write(self, data: bytes, timeout_ms: int = 2000) -> int:
        total = 0
        view = memoryview(data)
        while total < len(data):
            chunk = view[total:total + 4096].tobytes()
            buf = array.array("B", chunk)
            addr = buf.buffer_info()[0]
            req = bytearray(struct.pack("<III4xQ", EP_OUT, len(chunk), timeout_ms, addr))
            n = fcntl.ioctl(self.fd, USBDEVFS_BULK, req, True)
            if n <= 0:
                break
            total += n
        return total

    def read(self, max_len: int = 4096, timeout_ms: int = 50) -> bytes:
        buf = array.array("B", [0] * max_len)
        addr = buf.buffer_info()[0]
        req = bytearray(struct.pack("<III4xQ", EP_IN, max_len, timeout_ms, addr))
        try:
            n = fcntl.ioctl(self.fd, USBDEVFS_BULK, req, True)
            if n > 0:
                return bytes(buf[:n])
        except OSError as e:
            if e.errno in (errno.ETIMEDOUT, errno.EAGAIN):
                return b""
            raise
        return b""

    def close(self):
        if self._closed:
            return
        self._closed = True
        for ifno in (DATA_IF, CTRL_IF):
            try:
                fcntl.ioctl(self.fd, USBDEVFS_RELEASEINTERFACE, struct.pack("<I", ifno))
            except OSError:
                pass


LOG_FILE = os.environ.get("P4_USB_LOG", "/data/data/com.termux/files/home/.usb_p4.log")


def log(msg: str) -> None:
    line = f"{time.strftime('%H:%M:%S')} {msg}\n"
    try:
        sys.stderr.write(line)
        sys.stderr.flush()
    except Exception:
        pass
    try:
        with open(LOG_FILE, "a", encoding="utf-8") as f:
            f.write(line)
    except Exception:
        pass


def bridge_session(usb: UsbCdcDevice, host: str, port: int):
    log(f"[usb-bridge] Connecting to local streamer {host}:{port}...")
    sock = socket.create_connection((host, port), timeout=5)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    log(f"[usb-bridge] Streaming live over USB-CDC (303a:1001) <-> {host}:{port}!")

    stop_evt = threading.Event()

    def usb_to_tcp():
        rx_buf = bytearray()
        try:
            while not stop_evt.is_set():
                data = usb.read(4096, timeout_ms=50)
                if not data:
                    continue
                rx_buf.extend(data)
                # Forward only valid 12-byte "P4IN" packets (filters out any stray ASCII logs)
                while True:
                    idx = rx_buf.find(b"P4IN")
                    if idx < 0:
                        if len(rx_buf) > 3:
                            del rx_buf[:-3]
                        break
                    if idx > 0:
                        del rx_buf[:idx]
                    if len(rx_buf) < 12:
                        break
                    pkt = bytes(rx_buf[:12])
                    del rx_buf[:12]
                    sock.sendall(pkt)
        except OSError as exc:
            log(f"[usb-bridge] USB->TCP stopped: {exc}")
            stop_evt.set()

    t = threading.Thread(target=usb_to_tcp, daemon=True)
    t.start()

    try:
        sock.settimeout(1.0)
        while not stop_evt.is_set():
            try:
                data = sock.recv(16384)
            except socket.timeout:
                continue
            if not data:
                break
            written = usb.write(data, timeout_ms=2000)
            if written != len(data):
                log("[usb-bridge] Short USB write; reconnecting...")
                break
    except OSError as exc:
        log(f"[usb-bridge] TCP->USB stopped: {exc}")
    finally:
        stop_evt.set()
        try:
            sock.close()
        except OSError:
            pass
        t.join(timeout=1.0)


def main():
    fd_str = os.environ.get("TERMUX_USB_FD")
    if not fd_str and len(sys.argv) >= 2:
        fd_str = sys.argv[1]
    if not fd_str:
        print("Usage: termux-usb -r -E -e termux_usb_bridge.py /dev/bus/usb/XXX/YYY", file=sys.stderr)
        sys.exit(1)

    host = os.environ.get("P4_STREAM_HOST", "127.0.0.1")
    port = int(os.environ.get("P4_STREAM_PORT", "5909"))

    usb = UsbCdcDevice(int(fd_str))
    log(f"[usb-bridge] Claimed ESP32-P4 USB-CDC (fd={fd_str}). Tap 'Connect USB-CDC' on your JC4880P443C!")
    try:
        while True:
            try:
                bridge_session(usb, host, port)
            except OSError as exc:
                log(f"[usb-bridge] Waiting for streamer {host}:{port} ({exc})...")
            time.sleep(1.0)
    except KeyboardInterrupt:
        pass
    finally:
        usb.close()


if __name__ == "__main__":
    main()
