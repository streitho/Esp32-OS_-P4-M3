#pragma once

#include "esp_bit_defs.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"

/* ============================================================================
 * Guition JC4880P443C_I_W Hardware Pinout (JC-ESP32P4-M3: 32MB PSRAM, 16MB Flash)
 * ============================================================================ */

/* Shared I2C Bus (GT911 Touch + ES8311 Audio Codec + MIPI-CSI Camera SCCB) */
#define BOARD_I2C_PORT                  I2C_NUM_0
#define BOARD_I2C_SDA_GPIO              GPIO_NUM_7
#define BOARD_I2C_SCL_GPIO              GPIO_NUM_8
#define BOARD_I2C_FREQ_HZ               400000

/* Display: 4.3" 480x800 IPS ST7701S over 2-lane MIPI-DSI */
#define BOARD_LCD_H_RES                 480
#define BOARD_LCD_V_RES                 800
#define BOARD_LCD_RST_GPIO              GPIO_NUM_5
#define BOARD_LCD_BL_GPIO               GPIO_NUM_23
#define BOARD_LCD_DSI_LANES             2
#define BOARD_LCD_DSI_LANE_BITRATE_MBPS 500
#define BOARD_LCD_DPI_CLK_MHZ           34
#define BOARD_LCD_MIPI_LDO_CHAN         3
#define BOARD_LCD_MIPI_LDO_MV           2500

/* Touch: Goodix GT911 (I2C) */
#define BOARD_TOUCH_RST_GPIO            GPIO_NUM_NC
#define BOARD_TOUCH_INT_GPIO            GPIO_NUM_NC

/* MIPI-CSI Camera: 15-pin FPC (OV02C10 / SC2336 / OV5647 on shared I2C SCCB) */
#define BOARD_CAM_SCCB_FREQ_HZ          400000
#define BOARD_CAM_RST_GPIO              GPIO_NUM_NC
#define BOARD_CAM_PWDN_GPIO             GPIO_NUM_NC

/* Audio: ES8311 Codec (I2C 0x18, speaker + onboard mic) + NS4150 Power Amplifier */
#define BOARD_I2S_PORT                  I2S_NUM_0
#define BOARD_I2S_MCLK_GPIO             GPIO_NUM_13
#define BOARD_I2S_SCLK_GPIO             GPIO_NUM_12
#define BOARD_I2S_LCLK_GPIO             GPIO_NUM_10
#define BOARD_I2S_DOUT_GPIO             GPIO_NUM_9
#define BOARD_I2S_DIN_GPIO              GPIO_NUM_48
#define BOARD_AUDIO_PA_GPIO             GPIO_NUM_11

/* microSD: 4-bit SDMMC Slot 0 + On-chip LDO Channel 4 (3.3V) */
#define BOARD_SD_LDO_CHAN               4
#define BOARD_SD_MOUNT_POINT            "/sdcard"
#define BOARD_SD_TTS_MODEL_DIR          "/sdcard/models/tts"
#define BOARD_SD_STT_MODEL_DIR          "/sdcard/models/stt"
#define BOARD_SD_RECORDINGS_DIR         "/sdcard/recordings"
#define BOARD_SD_CAPTURES_DIR           "/sdcard/captures"
#define BOARD_SD_NOTES_DIR              "/sdcard/notes"
#define BOARD_SD_SCRIPTS_DIR            "/sdcard/scripts"
#define BOARD_SD_CLK_GPIO               GPIO_NUM_43
#define BOARD_SD_CMD_GPIO               GPIO_NUM_44
#define BOARD_SD_D0_GPIO                GPIO_NUM_39
#define BOARD_SD_D1_GPIO                GPIO_NUM_40
#define BOARD_SD_D2_GPIO                GPIO_NUM_41
#define BOARD_SD_D3_GPIO                GPIO_NUM_42

/* Wi-Fi 6 / BLE Co-processor: ESP32-C6 on SDIO Slot 1 (configured in sdkconfig) */
#define BOARD_C6_SDIO_CMD_GPIO          GPIO_NUM_19
#define BOARD_C6_SDIO_CLK_GPIO          GPIO_NUM_18
#define BOARD_C6_SDIO_D0_GPIO           GPIO_NUM_14
#define BOARD_C6_SDIO_D1_GPIO           GPIO_NUM_15
#define BOARD_C6_SDIO_D2_GPIO           GPIO_NUM_16
#define BOARD_C6_SDIO_D3_GPIO           GPIO_NUM_17
#define BOARD_C6_RESET_GPIO             GPIO_NUM_54

/* USB Host OTG: High-Speed USB-C Port (USB3: ESP_USB_P / ESP_USB_N -> USB_DWC_HS BIT0)
 * VBUS is passively tied to USB5V_IN (shared with USB2 Full-Speed USB-C console port). */
#define BOARD_USB_HOST_PERIPH_MAP       BIT0
