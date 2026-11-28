#include "board_ble.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "board_ble";

static board_ble_status_t s_status = {
    .device_name = CONFIG_STARTER_BLE_DEVICE_NAME,
    .status_msg = "BLE not initialized",
};

#if defined(CONFIG_BT_ENABLED) && defined(CONFIG_BT_NIMBLE_ENABLED)
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#if defined(CONFIG_ESP_HOSTED_ENABLE_BT_NIMBLE)
#include "esp_hosted.h"
#endif

#define BLE_MAX_SCAN_RESULTS 8

static uint8_t s_own_addr_type = BLE_OWN_ADDR_PUBLIC;
static board_ble_dev_t s_scan_results[BLE_MAX_SCAN_RESULTS];
static size_t s_scan_count = 0;

static void start_advertising_internal(void)
{
    if (!s_status.synced) return;

    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (const uint8_t *)s_status.device_name;
    fields.name_len = (uint8_t)strlen(s_status.device_name);
    fields.name_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gap_adv_set_fields rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params adv_params = {0};
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &adv_params, NULL, NULL);
    if (rc == 0) {
        s_status.advertising = true;
        snprintf(s_status.status_msg, sizeof(s_status.status_msg),
                 "Advertising as '%s'", s_status.device_name);
    } else {
        ESP_LOGW(TAG, "ble_gap_adv_start rc=%d", rc);
    }
}

static void ble_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc == 0) {
        rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    }
    if (rc == 0) {
        s_status.synced = true;
        snprintf(s_status.status_msg, sizeof(s_status.status_msg), "ESP32-C6 BLE synced & ready");
        ESP_LOGI(TAG, "NimBLE synced via ESP32-C6 VHCI");
        start_advertising_internal();
    } else {
        snprintf(s_status.status_msg, sizeof(s_status.status_msg), "BLE addr infer failed (%d)", rc);
    }
}

static void ble_on_reset(int reason)
{
    s_status.synced = false;
    s_status.advertising = false;
    snprintf(s_status.status_msg, sizeof(s_status.status_msg), "BLE reset (reason=%d)", reason);
}

static void ble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static int ble_scan_gap_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (event->type == BLE_GAP_EVENT_DISC) {
        const uint8_t *a = event->disc.addr.val;
        char addr_str[18];
        snprintf(addr_str, sizeof(addr_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                 a[5], a[4], a[3], a[2], a[1], a[0]);

        /* Deduplicate by address */
        for (size_t i = 0; i < s_scan_count; i++) {
            if (strcmp(s_scan_results[i].addr, addr_str) == 0) {
                s_scan_results[i].rssi = event->disc.rssi;
                return 0;
            }
        }
        if (s_scan_count >= BLE_MAX_SCAN_RESULTS) {
            return 0;
        }

        struct ble_hs_adv_fields fields;
        char name_buf[32] = "<unnamed>";
        if (ble_hs_adv_parse_fields(&fields, event->disc.data, event->disc.length_data) == 0 &&
            fields.name && fields.name_len > 0) {
            size_t n = fields.name_len;
            if (n >= sizeof(name_buf)) n = sizeof(name_buf) - 1;
            memcpy(name_buf, fields.name, n);
            name_buf[n] = '\0';
        }

        strlcpy(s_scan_results[s_scan_count].name, name_buf, sizeof(s_scan_results[0].name));
        strlcpy(s_scan_results[s_scan_count].addr, addr_str, sizeof(s_scan_results[0].addr));
        s_scan_results[s_scan_count].rssi = event->disc.rssi;
        s_scan_count++;
    } else if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        s_status.scanning = false;
    }
    return 0;
}

esp_err_t board_ble_init(void)
{
    if (s_status.initialized) return ESP_OK;

#if defined(CONFIG_ESP_HOSTED_ENABLE_BT_NIMBLE)
    /* Bring up ESP32-C6 BT controller over ESP-Hosted SDIO VHCI (non-fatal if C6 FW lacks BT) */
    esp_err_t h_err = esp_hosted_bt_controller_init();
    if (h_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_hosted_bt_controller_init returned %s (continuing)", esp_err_to_name(h_err));
    }
    h_err = esp_hosted_bt_controller_enable();
    if (h_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_hosted_bt_controller_enable returned %s (continuing)", esp_err_to_name(h_err));
    }
#endif

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        snprintf(s_status.status_msg, sizeof(s_status.status_msg),
                 "BLE VHCI init failed (%s)", esp_err_to_name(err));
        ESP_LOGW(TAG, "%s", s_status.status_msg);
        return err;
    }

    ble_hs_cfg.sync_cb = ble_on_sync;
    ble_hs_cfg.reset_cb = ble_on_reset;
#if defined(CONFIG_BT_NIMBLE_GAP_SERVICE)
    ble_svc_gap_init();
    ble_svc_gap_device_name_set(s_status.device_name);
#endif

    /* Use esp_nimble_enable() directly instead of nimble_port_freertos_init() so any
     * task-creation error is handled gracefully instead of calling abort(). */
    err = esp_nimble_enable(ble_host_task);
    if (err != ESP_OK) {
        snprintf(s_status.status_msg, sizeof(s_status.status_msg),
                 "BLE host task failed (%s)", esp_err_to_name(err));
        ESP_LOGW(TAG, "%s", s_status.status_msg);
        return err;
    }

    s_status.initialized = true;
    snprintf(s_status.status_msg, sizeof(s_status.status_msg), "Starting ESP32-C6 BLE...");
    return ESP_OK;
}

esp_err_t board_ble_set_advertising(bool enable)
{
    if (!s_status.synced) return ESP_ERR_INVALID_STATE;
    if (enable) {
        start_advertising_internal();
        return ESP_OK;
    }
    int rc = ble_gap_adv_stop();
    s_status.advertising = false;
    snprintf(s_status.status_msg, sizeof(s_status.status_msg), "BLE Ready (advertising off)");
    return (rc == 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t board_ble_scan(board_ble_dev_t *out_devs, size_t max_devs, size_t *out_count, uint32_t duration_ms)
{
    *out_count = 0;
    if (!s_status.synced) return ESP_ERR_INVALID_STATE;
    if (duration_ms < 500) duration_ms = 500;
    if (duration_ms > 8000) duration_ms = 8000;

    s_scan_count = 0;
    s_status.scanning = true;

    struct ble_gap_disc_params params = {0};
    params.passive = 1;
    params.filter_duplicates = 1;

    int rc = ble_gap_disc(s_own_addr_type, (int32_t)duration_ms, &params, ble_scan_gap_cb, NULL);
    if (rc != 0) {
        s_status.scanning = false;
        return ESP_FAIL;
    }

    uint32_t waited = 0;
    while (s_status.scanning && waited < duration_ms + 500) {
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
    }

    size_t n = (s_scan_count < max_devs) ? s_scan_count : max_devs;
    for (size_t i = 0; i < n; i++) {
        out_devs[i] = s_scan_results[i];
    }
    *out_count = n;
    return ESP_OK;
}
#else
esp_err_t board_ble_init(void)
{
    snprintf(s_status.status_msg, sizeof(s_status.status_msg), "BLE disabled in sdkconfig");
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t board_ble_set_advertising(bool enable)
{
    (void)enable;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t board_ble_scan(board_ble_dev_t *out_devs, size_t max_devs, size_t *out_count, uint32_t duration_ms)
{
    (void)out_devs; (void)max_devs; (void)duration_ms;
    *out_count = 0;
    return ESP_ERR_NOT_SUPPORTED;
}
#endif

void board_ble_get_status(board_ble_status_t *out_status)
{
    *out_status = s_status;
}
