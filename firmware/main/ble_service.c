#include "todo.h"
#include "calendar_sync.h"
#include "ble_service.h"
#include "battery.h"
#include "hal_epd.h"
#include "wifi_manager.h"
#include "wifi_pull.h"
#include "slot_store.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "version.h"
#include "status_screen.h"
#include <sys/time.h>

static const char *TAG = "BLE_SVC";

#define BLE_DEVICE_NAME PRODUCT_NAME

#define SIZE_PIC48   (EPD_WIDTH * EPD_HEIGHT)         /* 345,600 */
#define SIZE_6COLOR  ((EPD_WIDTH * EPD_HEIGHT) / 2)   /* 172,800 */
#define SIZE_MONO    ((EPD_WIDTH * EPD_HEIGHT) / 8)   /*  43,200 */

/* Custom 128-bit UUIDs (little-endian byte order for NimBLE BLE_UUID128_INIT):
 * Service : 4e490001-b5a3-f393-e0a9-e50e24dcca9e
 * Control : 4e490002-b5a3-f393-e0a9-e50e24dcca9e (WRITE | NOTIFY)
 * Data    : 4e490003-b5a3-f393-e0a9-e50e24dcca9e (WRITE | WRITE_NO_RSP)
 * Status  : 4e490004-b5a3-f393-e0a9-e50e24dcca9e (READ)
 */
static const ble_uuid128_t s_svc_uuid = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x49, 0x4e);

static const ble_uuid128_t s_ctrl_uuid = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x49, 0x4e);

static const ble_uuid128_t s_data_uuid = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x49, 0x4e);

static const ble_uuid128_t s_stat_uuid = BLE_UUID128_INIT(
    0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0,
    0x93, 0xf3, 0xa3, 0xb5, 0x04, 0x00, 0x49, 0x4e);

static eink_ble_callbacks_t s_cbs = { 0 };
static bool     s_started     = false;
static uint8_t  s_own_addr_type = 0;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_ctrl_val_handle = 0;
static bool     s_notify_enabled = false;

/* Active image transfer state */
static uint8_t *s_rx_buf      = NULL;
static size_t   s_rx_expected = 0;
static size_t   s_rx_received = 0;
static char           s_rx_mode[16]  = "qual";
static display_slot_t s_rx_slot      = SLOT_PHOTO;
static int            s_rx_photo_idx = -1;
static char           s_rx_name[32]  = { 0 };
static volatile bool  s_refresh_busy = false;

static void touch_activity(void)
{
    if (s_cbs.on_activity) {
        s_cbs.on_activity();
    }
}

static void ble_notify_str(const char *msg)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE || !s_notify_enabled) {
        return;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(msg, strlen(msg));
    if (om) {
        ble_gatts_notify_custom(s_conn_handle, s_ctrl_val_handle, om);
    }
}

typedef struct {
    uint8_t       *buf;
    size_t         len;
    char           mode[16];
    char           name[32];
    display_slot_t slot;
    int            photo_idx;
    bool           is_clear;
    bool           is_switch;
    bool           is_photo_show;
} ble_epd_job_t;

static void ble_epd_worker(void *arg)
{
    ble_epd_job_t *job = (ble_epd_job_t *)arg;
    int64_t t0 = esp_timer_get_time();

    if (!hal_epd_lock(true)) {
        ESP_LOGW(TAG, "BLE EPD refresh timed out waiting for display lock");
        if (job->buf) heap_caps_free(job->buf);
        free(job);
        ble_notify_str("ERR:BUSY");
        s_refresh_busy = false;
        vTaskDelete(NULL);
        return;
    }
    todo_stop();
    wifi_pull_invalidate_frame();
    ble_notify_str("REFRESHING");
    if (job->is_photo_show) {
        photo_display(job->photo_idx);
    } else if (job->is_switch) {
        slot_display(job->slot, wifi_manager_is_connected());
    } else if (job->is_clear) {
        hal_epd_display_init();
        hal_epd_display_white();
        slot_clear(slot_get_active());
    } else {
        if (strcmp(job->mode, "qual") == 0) {
            hal_epd_display_pic48_mode(job->buf, 1);
        } else if (strcmp(job->mode, "fast") == 0) {
            hal_epd_display_pic48_mode(job->buf, 0);
        } else if (strcmp(job->mode, "6color") == 0) {
            hal_epd_display_init();
            hal_epd_display_raw4bpp(job->buf);
        } else if (strcmp(job->mode, "mono") == 0) {
            hal_epd_display_mono(job->buf);
        }
        if (job->slot == SLOT_PHOTO) {
            photo_save(job->photo_idx, job->mode, job->name, job->buf, job->len);
        } else {
            if (job->slot == SLOT_CALENDAR) calendar_invalidate();
            slot_save(job->slot, job->mode, job->buf, job->len);
        }
        status_record_update();
    }

    hal_epd_unlock();
    if (job->buf) {
        heap_caps_free(job->buf);
    }
    free(job);

    int64_t ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "BLE EPD refresh complete in %lld ms", (long long)ms);
    char resp[48];
    snprintf(resp, sizeof(resp), "DONE:%lld", (long long)ms);
    ble_notify_str(resp);
    touch_activity();

    s_refresh_busy = false;
    vTaskDelete(NULL);
}

static void build_status_json(char *out, size_t len)
{
    int bat_mv  = battery_read_mv();
    int bat_pct = battery_mv_to_pct(bat_mv);
    int rssi    = wifi_manager_get_rssi();
    char ip[20];
    wifi_manager_get_ip(ip, sizeof(ip));
    snprintf(out, len,
             "{\"model\":\"GDEH037E01\",\"fw\":\"" FW_VERSION "\",\"bat_mv\":%d,\"bat_pct\":%d,\"rssi\":%d,\"ip\":\"%s\",\"slot\":\"%s\",\"photo\":%d,\"photos\":%d,\"photo_sec\":%lu,\"cal_auto\":%s}",
             bat_mv, bat_pct, rssi, ip, slot_name(slot_get_active()),
             photo_get_active(), photo_count(),
             (unsigned long)wifi_pull_get_interval(),
             calendar_active() ? "true" : "false");
}

static void handle_ctrl_command(const char *cmd)
{
    touch_activity();
    ESP_LOGI(TAG, "BLE CMD: %s", strncmp(cmd, "CONFIG:", 7) == 0 ? "CONFIG" : cmd);

    if (strncmp(cmd, "START:", 6) == 0) {
        if (s_refresh_busy) {
            ble_notify_str("ERR:BUSY");
            return;
        }
        char mode[16]     = { 0 };
        char slot_str[16] = "photo";
        char idx_str[16]  = "auto";
        char name_str[32] = { 0 };
        unsigned long total = 0;
        int parsed = sscanf(cmd + 6, "%15[^:]:%lu:%15[^:]:%15[^:]:%31[^\n]",
                            mode, &total, slot_str, idx_str, name_str);
        if (parsed < 2) {
            ble_notify_str("ERR:BAD_START");
            return;
        }

        size_t expected = 0;
        if (strcmp(mode, "qual") == 0 || strcmp(mode, "fast") == 0) expected = SIZE_PIC48;
        else if (strcmp(mode, "6color") == 0) expected = SIZE_6COLOR;
        else if (strcmp(mode, "mono") == 0) expected = SIZE_MONO;

        if (expected == 0 || total != expected) {
            ble_notify_str("ERR:BAD_SIZE");
            return;
        }

        if (s_rx_buf) {
            heap_caps_free(s_rx_buf);
            s_rx_buf = NULL;
        }
        s_rx_buf = (uint8_t *)heap_caps_malloc(expected, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_rx_buf) {
            ble_notify_str("ERR:NO_MEM");
            return;
        }

        s_rx_expected = expected;
        s_rx_received = 0;
        strlcpy(s_rx_mode, mode, sizeof(s_rx_mode));
        s_rx_slot = slot_from_name(slot_str);
        s_rx_photo_idx = (parsed >= 4 && strcmp(idx_str, "auto") != 0) ? atoi(idx_str) : -1;
        strlcpy(s_rx_name, parsed >= 5 ? name_str : "", sizeof(s_rx_name));
        ble_notify_str("READY");
    } else if (strcmp(cmd, "COMMIT") == 0) {
        if (s_refresh_busy) {
            ble_notify_str("ERR:BUSY");
            return;
        }
        if (!s_rx_buf || s_rx_received != s_rx_expected) {
            char err[48];
            snprintf(err, sizeof(err), "ERR:INCOMPLETE:%u/%u",
                     (unsigned)s_rx_received, (unsigned)s_rx_expected);
            ble_notify_str(err);
            return;
        }

        ble_epd_job_t *job = (ble_epd_job_t *)calloc(1, sizeof(ble_epd_job_t));
        if (!job) {
            ble_notify_str("ERR:NO_MEM");
            return;
        }
        job->buf = s_rx_buf;
        job->len = s_rx_expected;
        job->slot = s_rx_slot;
        job->photo_idx = s_rx_photo_idx;
        strlcpy(job->mode, s_rx_mode, sizeof(job->mode));
        strlcpy(job->name, s_rx_name, sizeof(job->name));
        job->is_clear = false;
        s_rx_buf = NULL;
        s_rx_expected = 0;
        s_rx_received = 0;
        s_refresh_busy = true;
        if (xTaskCreate(ble_epd_worker, "ble_epd", 6144, job, 5, NULL) != pdPASS) {
            s_refresh_busy = false;
            heap_caps_free(job->buf);
            free(job);
            ble_notify_str("ERR:NO_MEM");
        }
    } else if (strcmp(cmd, "CLEAR") == 0) {
        if (s_refresh_busy) {
            ble_notify_str("ERR:BUSY");
            return;
        }
        ble_epd_job_t *job = (ble_epd_job_t *)calloc(1, sizeof(ble_epd_job_t));
        if (!job) {
            ble_notify_str("ERR:NO_MEM");
            return;
        }
        job->is_clear = true;
        s_refresh_busy = true;
        if (xTaskCreate(ble_epd_worker, "ble_epd", 6144, job, 5, NULL) != pdPASS) {
            s_refresh_busy = false;
            free(job);
            ble_notify_str("ERR:NO_MEM");
        }
    } else if (strncmp(cmd, "TIME:", 5) == 0) {
        long long ep = strtoll(cmd + 5, NULL, 10);
        if (ep >= 1735689600LL && ep < 4133980800LL) {
            struct timeval tv = { .tv_sec = (time_t)ep, .tv_usec = 0 };
            settimeofday(&tv, NULL);
        }
        ble_notify_str("TIME_OK");
    } else if (strcmp(cmd, "STATUS") == 0) {
        char json[256];
        build_status_json(json, sizeof(json));
        ble_notify_str(json);
    } else if (strcmp(cmd, "SLEEP") == 0) {
        ble_notify_str("SLEEPING");
        if (s_cbs.on_sleep_request) {
            s_cbs.on_sleep_request();
        }
    } else if (strcmp(cmd, "PHOTOS") == 0) {
        char resp[460];
        memcpy(resp, "PHOTOS:", 7);
        photo_list_json(resp + 7, sizeof(resp) - 7);
        ble_notify_str(resp);
    } else if (strncmp(cmd, "PHOTO_SHOW:", 11) == 0) {
        if (s_refresh_busy) {
            ble_notify_str("ERR:BUSY");
            return;
        }
        int idx = atoi(cmd + 11);
        if (!photo_has(idx)) {
            ble_notify_str("ERR:EMPTY_PHOTO");
            return;
        }
        ble_epd_job_t *job = (ble_epd_job_t *)calloc(1, sizeof(ble_epd_job_t));
        if (!job) {
            ble_notify_str("ERR:NO_MEM");
            return;
        }
        job->photo_idx = idx;
        job->is_photo_show = true;
        s_refresh_busy = true;
        if (xTaskCreate(ble_epd_worker, "ble_epd", 6144, job, 5, NULL) != pdPASS) {
            s_refresh_busy = false;
            free(job);
            ble_notify_str("ERR:NO_MEM");
        }
    } else if (strncmp(cmd, "PHOTO_DEL:", 10) == 0) {
        if (s_refresh_busy || !hal_epd_lock(false)) {
            ble_notify_str("ERR:BUSY");
            return;
        }
        int idx = atoi(cmd + 10);
        bool deleted = photo_delete(idx);
        hal_epd_unlock();
        if (deleted) {
            char resp[32];
            snprintf(resp, sizeof(resp), "PHOTO_DEL_OK:%d", idx);
            ble_notify_str(resp);
        } else {
            ble_notify_str("ERR:BAD_PHOTO");
        }
    } else if (strncmp(cmd, "SLOT:", 5) == 0) {
        if (s_refresh_busy) {
            ble_notify_str("ERR:BUSY");
            return;
        }
        display_slot_t target = slot_from_name(cmd + 5);
        if (!slot_has(target)) {
            ble_notify_str("ERR:EMPTY_SLOT");
            return;
        }
        ble_epd_job_t *job = (ble_epd_job_t *)calloc(1, sizeof(ble_epd_job_t));
        if (!job) {
            ble_notify_str("ERR:NO_MEM");
            return;
        }
        job->slot = target;
        job->is_switch = true;
        s_refresh_busy = true;
        if (xTaskCreate(ble_epd_worker, "ble_epd", 6144, job, 5, NULL) != pdPASS) {
            s_refresh_busy = false;
            free(job);
            ble_notify_str("ERR:NO_MEM");
        }
    } else if (strncmp(cmd, "CAL:", 4) == 0) {
        if (s_refresh_busy) {
            ble_notify_str("ERR:BUSY");
            return;
        }
        cJSON *opts = cJSON_Parse(cmd + 4);
        if (!opts) {
            ble_notify_str("ERR:BAD_CAL");
            return;
        }
        calendar_accept(opts);
        cJSON_Delete(opts);
        ble_notify_str(calendar_active() ? "CAL_OK" : "ERR:BAD_CAL");
    } else if (strcmp(cmd, "CAL_OFF") == 0) {
        calendar_stop();
        ble_notify_str("CAL_OFF_OK");
    } else if (strncmp(cmd, "INTERVAL:", 9) == 0) {
        uint32_t sec = (uint32_t)strtoul(cmd + 9, NULL, 10);
        if (sec > 0 && sec < 60) sec = 60;
        if (wifi_pull_set_interval(sec) == ESP_OK) {
            char resp[32];
            snprintf(resp, sizeof(resp), "INTERVAL_OK:%lu", (unsigned long)sec);
            ble_notify_str(resp);
        } else {
            ble_notify_str("ERR:NVS");
        }
    } else if (strncmp(cmd, "CONFIG:", 7) == 0) {
        /* Format: CONFIG:<ssid>\t<pass>\t<pull_url>\t<pull_sec> */
        char copy[320];
        strlcpy(copy, cmd + 7, sizeof(copy));
        char *p1 = copy;
        char *p2 = strchr(p1, '\t');
        char *p3 = p2 ? strchr(p2 + 1, '\t') : NULL;
        char *p4 = p3 ? strchr(p3 + 1, '\t') : NULL;
        if (p2) *p2++ = '\0';
        if (p3) *p3++ = '\0';
        if (p4) *p4++ = '\0';

        if (p1[0] != '\0') {
            wifi_manager_save_credentials(p1, p2 ? p2 : "");
        }
        if (p3) {
            uint32_t sec = (p4 && p4[0] != '\0') ? (uint32_t)strtoul(p4, NULL, 10) : wifi_pull_get_interval();
            if (sec > 0 && sec < 60) sec = 60;
            wifi_pull_save_config(p3, sec);
        }
        ble_notify_str("SAVED");
        vTaskDelay(pdMS_TO_TICKS(400));
        esp_restart();
    } else {
        ble_notify_str("ERR:UNKNOWN");
    }
}

static int gatt_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    const ble_uuid_t *uuid = ctxt->chr->uuid;

    if (ble_uuid_cmp(uuid, &s_ctrl_uuid.u) == 0 && ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        char cmd[336] = { 0 };
        uint16_t out_len = 0;
        int rc = ble_hs_mbuf_to_flat(ctxt->om, cmd, sizeof(cmd) - 1, &out_len);
        if (rc != 0) return BLE_ATT_ERR_UNLIKELY;
        cmd[out_len] = '\0';
        handle_ctrl_command(cmd);
        return 0;
    }

    if (ble_uuid_cmp(uuid, &s_data_uuid.u) == 0 && ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        touch_activity();
        if (!s_rx_buf || s_rx_received >= s_rx_expected) {
            return BLE_ATT_ERR_INVALID_OFFSET;
        }
        uint16_t chunk_len = OS_MBUF_PKTLEN(ctxt->om);
        if (s_rx_received + chunk_len > s_rx_expected) {
            chunk_len = (uint16_t)(s_rx_expected - s_rx_received);
        }
        uint16_t copied = 0;
        int rc = ble_hs_mbuf_to_flat(ctxt->om, s_rx_buf + s_rx_received, chunk_len, &copied);
        if (rc != 0) return BLE_ATT_ERR_UNLIKELY;
        s_rx_received += copied;
        return 0;
    }

    if (ble_uuid_cmp(uuid, &s_stat_uuid.u) == 0 && ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        char json[256];
        build_status_json(json, sizeof(json));
        int rc = os_mbuf_append(ctxt->om, json, strlen(json));
        return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_ctrl_uuid.u,
                .access_cb = gatt_access_cb,
                .val_handle = &s_ctrl_val_handle,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = &s_data_uuid.u,
                .access_cb = gatt_access_cb,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = &s_stat_uuid.u,
                .access_cb = gatt_access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            { 0 },
        },
    },
    { 0 },
};

static void start_advertising(void);

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            s_notify_enabled = false;
            touch_activity();
            ESP_LOGI(TAG, "BLE client connected (handle=%u)", s_conn_handle);
        } else {
            start_advertising();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "BLE client disconnected (reason=%d)", event->disconnect.reason);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_notify_enabled = false;
        if (s_rx_buf) {
            heap_caps_free(s_rx_buf);
            s_rx_buf = NULL;
            s_rx_expected = 0;
            s_rx_received = 0;
        }
        start_advertising();
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_ctrl_val_handle) {
            s_notify_enabled = event->subscribe.cur_notify != 0;
        }
        return 0;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "BLE MTU updated to %u", event->mtu.value);
        return 0;

    default:
        return 0;
    }
}

static void start_advertising(void)
{
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (uint8_t *)BLE_DEVICE_NAME;
    fields.name_len = strlen(BLE_DEVICE_NAME);
    fields.name_is_complete = 1;
    ble_gap_adv_set_fields(&fields);

    /* Put 128-bit service UUID in scan response so Web Bluetooth filters match cleanly */
    struct ble_hs_adv_fields rsp_fields;
    memset(&rsp_fields, 0, sizeof(rsp_fields));
    rsp_fields.uuids128 = (ble_uuid128_t *)&s_svc_uuid;
    rsp_fields.num_uuids128 = 1;
    rsp_fields.uuids128_is_complete = 1;
    ble_gap_adv_rsp_set_fields(&rsp_fields);

    struct ble_gap_adv_params adv_params;
    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;

    int rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &adv_params, gap_event_cb, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "BLE adv start failed: rc=%d", rc);
    } else {
        ESP_LOGI(TAG, "BLE advertising started as '%s'", BLE_DEVICE_NAME);
    }
}

static void ble_on_sync(void)
{
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &s_own_addr_type);
    start_advertising();
}

static void ble_host_task(void *param)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t eink_ble_start(const eink_ble_callbacks_t *cbs)
{
    if (s_started) return ESP_OK;
    if (cbs) s_cbs = *cbs;

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.sync_cb = ble_on_sync;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set(BLE_DEVICE_NAME);

    int rc = ble_gatts_count_cfg(s_gatt_svcs);
    if (rc != 0) return ESP_FAIL;
    rc = ble_gatts_add_svcs(s_gatt_svcs);
    if (rc != 0) return ESP_FAIL;

    nimble_port_freertos_init(ble_host_task);
    s_started = true;
    return ESP_OK;
}

void eink_ble_stop(void)
{
    if (!s_started) return;
    s_started = false;
    ble_gap_adv_stop();
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        for (int i = 0; i < 15 && s_conn_handle != BLE_HS_CONN_HANDLE_NONE; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    if (nimble_port_stop() == 0) {
        nimble_port_deinit();
    }
    if (s_rx_buf) {
        heap_caps_free(s_rx_buf);
        s_rx_buf = NULL;
        s_rx_expected = 0;
        s_rx_received = 0;
    }
    s_notify_enabled = false;
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
}

bool eink_ble_is_connected(void)
{
    return s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}
