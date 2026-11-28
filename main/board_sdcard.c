#include "board_sdcard.h"
#include "board_pins.h"

#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdmmc_cmd.h"

static const char *TAG = "board_sdcard";

static sdmmc_card_t *s_card = NULL;
static sd_pwr_ctrl_handle_t s_pwr_ctrl = NULL;

esp_err_t board_sdcard_mount(void)
{
    if (s_card != NULL) {
        return ESP_OK;
    }

    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 8,
        .allocation_unit_size = 64 * 1024,
    };

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

    /* Critical for JC4880P443C: TF_VCC is powered via ESP32-P4 on-chip LDO channel 4 */
    if (s_pwr_ctrl == NULL) {
        sd_pwr_ctrl_ldo_config_t ldo_cfg = {
            .ldo_chan_id = BOARD_SD_LDO_CHAN,
        };
        esp_err_t err = sd_pwr_ctrl_new_on_chip_ldo(&ldo_cfg, &s_pwr_ctrl);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to acquire SD LDO channel %d: %s", BOARD_SD_LDO_CHAN, esp_err_to_name(err));
            return err;
        }
    }
    host.pwr_ctrl_handle = s_pwr_ctrl;

    /* SDMMC Slot 0 uses dedicated IO_MUX pins (CLK=43, CMD=44, D0..D3=39..42) */
    const sdmmc_slot_config_t slot_cfg = {
        .cd = SDMMC_SLOT_NO_CD,
        .wp = SDMMC_SLOT_NO_WP,
        .width = 4,
        .flags = 0,
    };

    esp_err_t ret = esp_vfs_fat_sdmmc_mount(BOARD_SD_MOUNT_POINT, &host, &slot_cfg, &mount_cfg, &s_card);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "microSD mount failed (%s) — is a FAT32 card inserted?", esp_err_to_name(ret));
        s_card = NULL;
        return ret;
    }

    sdmmc_card_print_info(stdout, s_card);
    /* Ensure standard model & media directories exist on the SD card */
    mkdir(BOARD_SD_MOUNT_POINT "/models", 0755);
    mkdir(BOARD_SD_TTS_MODEL_DIR, 0755);
    mkdir(BOARD_SD_STT_MODEL_DIR, 0755);
    mkdir(BOARD_SD_RECORDINGS_DIR, 0755);
    mkdir(BOARD_SD_CAPTURES_DIR, 0755);
    mkdir(BOARD_SD_NOTES_DIR, 0755);
    mkdir(BOARD_SD_SCRIPTS_DIR, 0755);
    ESP_LOGI(TAG, "microSD mounted at %s", BOARD_SD_MOUNT_POINT);
    return ESP_OK;
}

esp_err_t board_sdcard_unmount(void)
{
    if (s_card == NULL) {
        return ESP_OK;
    }
    esp_err_t ret = esp_vfs_fat_sdcard_unmount(BOARD_SD_MOUNT_POINT, s_card);
    s_card = NULL;
    return ret;
}

void board_sdcard_get_info(board_sdcard_info_t *out_info)
{
    memset(out_info, 0, sizeof(*out_info));
    if (s_card == NULL) {
        return;
    }

    out_info->mounted = true;
    snprintf(out_info->card_name, sizeof(out_info->card_name), "%s", s_card->cid.name);

    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
    if (esp_vfs_fat_info(BOARD_SD_MOUNT_POINT, &total_bytes, &free_bytes) == ESP_OK) {
        out_info->total_mb = (uint32_t)(total_bytes / (1024ULL * 1024ULL));
        out_info->free_mb = (uint32_t)(free_bytes / (1024ULL * 1024ULL));
    }

    DIR *dir = opendir(BOARD_SD_MOUNT_POINT);
    if (dir != NULL) {
        int count = 0;
        while (readdir(dir) != NULL) {
            count++;
        }
        closedir(dir);
        out_info->root_file_count = count;
    }
}
