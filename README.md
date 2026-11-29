# Guition JC4880P443C (JC-ESP32P4-M3) Voice & Vision Firmware (ESP-IDF + LVGL 9)

Full-featured **ESP-IDF (v5.4.2+) + LVGL v9** firmware for the **Guition JC4880P443C** (`JC-ESP32P4-M3` module with **32 MB PSRAM** + **16 MB QIO Flash** + **ESP32-C6** wireless co-processor).

## Included Subsystems

| Subsystem | Hardware | Features & Pinout |
|---|---|---|
| **Display & Touch** | 4.3" 480×800 IPS **ST7701S** (2-lane MIPI-DSI) + **GT911** | Tabbed LVGL 9 UI (`Speech`, `Cam`, `Linux`, `Net`, `Sys`), PPA accel, `RST=GPIO5`, `BL=GPIO23`, `I2C SDA=7 / SCL=8` |
| **Offline TTS (CMU Flite + SD Card)** | **ES8311** + **NS4150** + **32 MB PSRAM** | Embedded **CMU Flite 2.2** (built-in `cmu_us_kal` diphone voice + dynamic `/sdcard/models/tts/*.flitevox` ClusterGen voices like `cmu_us_slt.flitevox` / `cmu_us_rms.flitevox` loaded into PSRAM) plus **Swiss German (`gsw`)**, **German (`de`)**, **English (`en`)** `.p4tts` fallback models |
| **Offline STT (SD Card)** | **ES8311** onboard mic (`16 kHz`) + **32 MB PSRAM** | Real-time VAD + live VU meter + 512-pt FFT / 26 Mel / 13 CMVN-MFCC + Sakoe-Chiba DTW recognizer loaded from `/sdcard/models/stt/<lang>.p4stt` + **touchscreen Enroll Phrase** |
| **LAN Neural Speech Bridge** | Optional Wi-Fi toggle (`host_streamer/speech_server.py`) | Unconstrained **Whisper** (incl. Swiss German) STT + neural `edge-tts` (`de-CH-LeniNeural` / `de-DE` / `en-US`) / Piper TTS over local Wi-Fi |
| **MIPI-CSI Camera** | 15-pin MIPI-CSI (**OV02C10** / **SC2336** / **OV5647**) | `esp_video` V4L2 capture on shared I²C, live LVGL preview, ESP32-P4 HW JPEG snapshots to `/sdcard/captures/`, and HTTP MJPEG stream at `http://<ip>:8080/stream` |
| **Wi-Fi 6 & BLE** | **ESP32-C6** via ESP-Hosted SDIO Slot 1 | Wi-Fi 6 scan/connect + NVS persistence (`CMD=19, CLK=18, D0..D3=14..17, RST=54`) + NimBLE BLE advertising & scanning over VHCI |
| **microSD Storage** | 4-bit SDMMC Slot 0 (`LDO ch4 @ 3.3V`) | FAT32 LFN mounted at `/sdcard`; auto-creates `/sdcard/models/{tts,stt}`, `/sdcard/recordings`, `/sdcard/captures` |
| **Linux GUI Thin Client** | **HW JPEG Dirty-Tiles** + **H.264 Baseline (SW)** + **USB-CDC** | Streams any Linux desktop (480×800 or 800×480) over Wi-Fi 6, USB tethering (auto-prioritized), or direct USB-CDC (`termux_usb_bridge.py` over `303a:1001`) with live **HW JPEG / H.264** toggle pill, live `FPS · KB/s` HUD, GT911 touch-back, and **USB-Hub Mouse & Keyboard** |
| **USB Host (Hub + HID + Scanner)** | **USB3 High-Speed USB-C OTG** (forced FS/LS Hub mode) | Connect a USB hub with mouse, keyboard, or any USB device: live arrow cursor + scroll wheel + typing on local P4 UI (CH-DE/US), full mouse/keyboard forwarding in Remote Desktop (`Ctrl+Alt+Esc` exits), plus a **USB Device Search & Bus Scanner** in the `Sys` tab (`Scan USB`, `Rescan Bus`, filter by `Mouse`/`Keyboard`/`Hub`/`HID`/VID:PID/name) |
| **Onboard Formatted Text Editor** | `Notes` tab + `/sdcard/notes/` | Edit via USB keyboard/mouse or touch, load/save files on microSD, formatting toolbar (`H1`, `H2`, `**bold**`, `*italic*`, `` `code` ``, bullets, checklists, quotes, Font S/M/L), live formatted Preview, `Ctrl+S` save, and 1-tap `Run .py` |
| **Local Python / MicroPython REPL** | `Py` tab (**PocketPy 2.2** in 32 MB PSRAM) | Full onboard Python 3 with live dynamic + keyword autocomplete (`Tab` or tap chip), persistent history, 8s watchdog, SD card `import`, and hardware modules (`p4`, `machine.Pin`, `os`, `math`, `time`, `json`, `random`) |
| **SSH-2 Terminal + Remote Python** | `SSH` tab (**Curve25519 + AES-CTR + HMAC-SHA2-256**) | Full SSH-2 PTY terminal over Wi-Fi 6 (connects to Linux/RPi/Termux `sshd`), ANSI/VT100 scrollback in PSRAM, 1-tap `Py3` launcher with remote `rlcompleter` Tab-autocomplete + live local Python/shell autocomplete chips, `Tab>SSH`, `Ctrl+C`/`Ctrl+D`/`Ctrl+L`, and NVS host/command history |
| **NVS Form & Connection Memory** | Onboard NVS (`ui_mem` + `wifi_cfg`) | Automatically remembers all last typed form text, Wi-Fi/Linux/Speech connections (+ recent Linux host chips), editor draft/filename, Python history, sliders, rotation, keyboard layout, and active tab across reboots |

---

## SD-Card Speech Model Layout (`gsw` / `de` / `en`)

Format your microSD card as **FAT32** and copy your models into:

```text
/sdcard/
├── models/
│   ├── tts/
│   │   ├── gsw.p4tts   # Swiss German (Schwiizerdütsch)
│   │   ├── de.p4tts    # Standard German (Deutsch)
│   │   └── en.p4tts    # English
│   └── stt/
│       ├── gsw.p4stt   # Swiss German acoustic templates (or enroll on-device!)
│       ├── de.p4stt    # German acoustic templates
│       └── en.p4stt    # English acoustic templates
├── recordings/         # Saved mic recordings (last_stt.wav)
└── captures/           # HW-encoded camera JPEG snapshots (cam_0001.jpg)
```

### Building & Customizing SD-Card Models

1. **Generate the ready-to-copy TTS models (`gsw.p4tts`, `de.p4tts`, `en.p4tts`):**
   ```bash
   python3 tools/build_tts_models.py --out sdcard_models
   ```
   To pack natural recorded (or Piper / Plapperi-generated) 16-bit WAV word clips into a voice pack, place `<word>.wav` files (e.g. `grüezi.wav`, `merci.wav`) in a folder and pass `--wav-dir-gsw my_gsw_wavs`.

2. **Build or enroll offline STT models (`.p4stt`):**
   - **Directly on the JC4880P443C touchscreen:** Open the **Speech** tab, select `Schwiizerdütsch (gsw)`, `Deutsch (de)`, or `English (en)`, type a phrase in the text box, tap **Enroll Phrase**, and speak it. The board extracts the CMVN-MFCC template and saves `/sdcard/models/stt/<lang>.p4stt` straight to the SD card!
   - **From a PC folder of WAV clips:**
     ```bash
     python3 tools/build_stt_models.py --lang gsw --wav-dir wavs_gsw --out sdcard_models/models/stt/gsw.p4stt
     ```

3. **Optional LAN Neural Speech Bridge (Whisper + Neural Swiss German TTS):**
   On a Linux PC / Raspberry Pi on the same Wi-Fi:
   ```bash
   pip3 install faster-whisper edge-tts
   python3 host_streamer/speech_server.py --port 5910
   ```
   Then set the host IP in the **Net** tab and flip **LAN Neural** ON in the **Speech** tab.

---

## Building & Flashing

### Option A: Cloud Build via GitHub Actions (No local ESP-IDF needed)

1. Push this repository to GitHub.
2. Open the **Actions** tab and run **Build JC4880P443C Firmware** (`espressif/idf:v5.4.2`).
3. Download the `jc4880p443c-firmware-and-models` artifact containing:
   - `jc4880p443c_starter_merged.bin` — flash at offset **`0x0`** using `esptool.py` or any ESP Web Serial flasher (works from Android Chrome over USB-OTG).
   - `gsw.p4tts`, `de.p4tts`, `en.p4tts` — copy to `/models/tts/` on your FAT32 microSD card.

### Option B: Local Build (PC with ESP-IDF v5.4.2 / v5.5)

```bash
cd jc4880p443c_starter
idf.py set-target esp32p4
idf.py menuconfig   # Optional: Wi-Fi, Speech Server IP, Camera HTTP port, BLE name
idf.py build
idf.py -p <PORT> flash monitor
```

---

## Known JC4880P443C Hardware Notes

1. **ESP32-C6 Wi-Fi/BLE version mismatch:** Boards shipped with older ESP-Hosted slave firmware (`v2.3.0`) on the ESP32-C6 may need a co-processor firmware update over `C6_U0RXD` / `C6_U0TXD` if Wi-Fi association or BLE VHCI reports `Version mismatch`.
2. **microSD `0x107` timeout:** Handled automatically by enabling ESP32-P4 on-chip **LDO channel 4** (`sd_pwr_ctrl_new_on_chip_ldo`) before mounting SDMMC Slot 0.
3. **MIPI-CSI Camera:** Uses the shared I²C bus (`SDA=7, SCL=8`) with `esp_video` + `OV02C10` / `SC2336` / `OV5647` auto-probing; if no camera ribbon is attached, boot continues cleanly without error.
