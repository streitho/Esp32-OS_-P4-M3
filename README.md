# Guition JC4880P443C Full-Board Starter (ESP-IDF + LVGL 9)

Ready-to-build **ESP-IDF (v5.4+ / v5.5) + LVGL v9** starter project for the **Guition JC4880P443C** (`JC4880P443C_I_W`, 4.3" 480×800 IPS ESP32-P4 + ESP32-C6).

## Included Peripherals & Modes

| Subsystem | Hardware | Pinout / Config |
|---|---|---|
| **Display** | 4.3" 480×800 IPS **ST7701S** (2-lane MIPI-DSI) | RST=`GPIO5`, Backlight PWM=`GPIO23`, MIPI PHY=`LDO ch3 @ 2.5V`, custom vendor init table |
| **Touch** | **GT911** capacitive multi-touch | Shared I²C `SDA=GPIO7`, `SCL=GPIO8` (auto-probes `0x5D` and `0x14`) |
| **Audio** | **ES8311** codec + **NS4150** speaker amp | I²C `0x18`, `MCLK=13`, `SCLK=12`, `LCLK=10`, `DOUT=9`, `DIN=48`, `PA=GPIO11` |
| **microSD** | 4-bit SDMMC Slot 0 (FAT32 at `/sdcard`) | `CLK=43`, `CMD=44`, `D0..D3=39..42`, `TF_VCC=LDO ch4 @ 3.3V` |
| **Wi-Fi 6** | **ESP32-C6** via ESP-Hosted SDIO Slot 1 | `CMD=19`, `CLK=18`, `D0..D3=14..17`, `RESET=GPIO54` |
| **Linux GUI Thin Client** | **ESP32-P4 HW JPEG Decoder** + TCP stream | Streams any Linux desktop (480×800 or 800×480) over Wi-Fi 6 with live GT911 touch-back |

## Streaming a Real Linux GUI to Your JC4880P443C

You can stream either your existing Linux desktop or a dedicated virtual Linux desktop (`Xvfb` + `openbox` / `xfce4`) straight to the JC4880P443C:

1. **On your Linux host** (PC, Raspberry Pi, or Android Termux `proot-distro` Ubuntu):
   ```bash
   pip3 install pillow mss
   sudo apt install -y xdotool xvfb openbox xterm
   ```
2. **Start a dedicated 800×480 virtual Linux desktop** (or stream your live display):
   ```bash
   # Dedicated virtual Linux desktop (800x480 landscape):
   ./host_streamer/start_virtual_desktop.sh

   # Or stream your current X11 screen at 480x800 portrait:
   python3 host_streamer/linux_desktop_streamer.py --width 480 --height 800 --fps 24

   # Or test without X11 using an animated test card:
   python3 host_streamer/linux_desktop_streamer.py --test-pattern --width 480 --height 800
   ```
3. **On your JC4880P443C:**
   - Ensure Wi-Fi is connected (set SSID/Password in `idf.py menuconfig`).
   - Tap the **Linux GUI Thin Client** IP field on the LVGL dashboard to enter `<LINUX_HOST_IP>:5909` (or set the default in `menuconfig`).
   - Tap **Connect Linux GUI** (tap **Rotate 90 deg** first if streaming 800×480 landscape).
   - Touch drags/taps control the Linux mouse cursor; tap the top-right **Exit** pill to return to the native LVGL dashboard.

## Option A: Build & Flash on a PC

Requires **ESP-IDF v5.4.2 or v5.5.x**:

```bash
cd jc4880p443c_starter
idf.py set-target esp32p4
idf.py menuconfig   # Optional: set Wi-Fi SSID/Password under "JC4880P443C Starter Configuration"
idf.py build
idf.py -p <PORT> flash monitor
```

## Option B: Build in the Cloud (GitHub Actions) & Flash via Web Serial

1. Push this folder to a GitHub repository.
2. Open the **Actions** tab and run **Build JC4880P443C Firmware** (uses `espressif/idf:v5.4.2`).
3. Download the `jc4880p443c-firmware` artifact containing `jc4880p443c_starter_merged.bin`.
4. Flash `jc4880p443c_starter_merged.bin` at offset **`0x0`** using `esptool` or any ESP Web Serial flasher (even from Android Chrome over USB-OTG).

## Known JC4880P443C Hardware Notes

1. **ESP32-C6 Wi-Fi version mismatch:** Boards shipped with older ESP-Hosted slave firmware (`v2.3.0`) on the ESP32-C6 may scan networks fine but drop Wi-Fi association (`ASSOC_LEAVE`) with newer ESP-IDF hosts. If you see `Version mismatch: Host > Co-proc` in serial logs, update the C6 slave firmware over the `C6_U0RXD` / `C6_U0TXD` pins on the expansion header (halt the P4 in download mode first so GPIO54 doesn't reset the C6 mid-flash).
2. **Silicon revision (v1.3 ES vs v3.0+):** ESP-IDF `v5.4.2` boots both early engineering-sample (rev v1.3) and production ESP32-P4 chips cleanly. On ESP-IDF `v5.5+`, check `Component config → Hardware Settings → Chip revision` if you have a rev v1.3 board.
3. **microSD `0x107` timeout:** Handled automatically here by powering on-chip **LDO channel 4** (`sd_pwr_ctrl_new_on_chip_ldo`) before mounting SDMMC Slot 0.
