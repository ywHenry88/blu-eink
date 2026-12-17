#include "calendar_sync.h"
#include "todo.h"
#include "wifi_pull.h"
#include "discovery.h"
#include "battery.h"
#include "hal_epd.h"
#include "wifi_manager.h"
#include "slot_store.h"

#include <stdio.h>
#include <string.h>
#include "cJSON.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "WIFI_PULL";
static const char *NVS_NS = "eink_cfg";

#define SIZE_PIC48   (EPD_WIDTH * EPD_HEIGHT)         /* 345,600 bytes */
#define SIZE_6COLOR  ((EPD_WIDTH * EPD_HEIGHT) / 2)   /* 172,800 bytes */
#define SIZE_MONO    ((EPD_WIDTH * EPD_HEIGHT) / 8)   /*  43,200 bytes */

/* Retained across deep sleep so unchanged frames skip downloading & EPD refresh */
static RTC_DATA_ATTR char s_last_version[64] = { 0 };
static RTC_DATA_ATTR char s_last_studio[22];

void wifi_pull_invalidate_frame(void)
{
    s_last_version[0] = '\0';
}

const char *wifi_pull_last_studio(void)
{
    return s_last_studio;
}

bool wifi_pull_get_url(char *buf, size_t len)
{
    buf[0] = '\0';
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        size_t sz = len;
        esp_err_t err = nvs_get_str(nvs, "pull_url", buf, &sz);
        nvs_close(nvs);
        if (err == ESP_OK && buf[0] != '\0') {
            return true;
        }
    }
    if (CONFIG_EINK_PULL_URL[0] != '\0') {
        strlcpy(buf, CONFIG_EINK_PULL_URL, len);
        return true;
    }
    return false;
}

uint32_t wifi_pull_get_interval(void)
{
    uint32_t val = CONFIG_EINK_PULL_INTERVAL_SEC;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u32(nvs, "pull_sec", &val);
        nvs_close(nvs);
    }
    if (val == 0) return 0;
    return val < 60 ? 60 : val;
}

esp_err_t wifi_pull_set_interval(uint32_t interval_sec)
{
    if (interval_sec > 0 && interval_sec < 60) interval_sec = 60;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_u32(nvs, "pull_sec", interval_sec);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    ESP_LOGI(TAG, "Photo interval saved: %lu s", (unsigned long)interval_sec);
    return err;
}

esp_err_t wifi_pull_save_config(const char *url, uint32_t interval_sec)
{
    if (interval_sec > 0 && interval_sec < 60) interval_sec = 60;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;

    if (url != NULL) {
        err = nvs_set_str(nvs, "pull_url", url);
    }
    if (err == ESP_OK) {
        err = nvs_set_u32(nvs, "pull_sec", interval_sec);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

static esp_err_t http_get_to_buf(const char *url, uint8_t *buf, size_t max_len, size_t *out_len, int timeout_ms)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = timeout_ms,
        .buffer_size = 4096,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_ERR_NO_MEM;

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed (%s): %s", url, esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    int content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGW(TAG, "HTTP GET %s returned status %d", url, status);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return (status == 204 || status == 404) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    if (content_len > 0 && (size_t)content_len > max_len) {
        ESP_LOGE(TAG, "Response too large: %d > %u", content_len, (unsigned)max_len);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_ERR_INVALID_SIZE;
    }

    size_t total = 0;
    while (total < max_len) {
        int r = esp_http_client_read(client, (char *)(buf + total), max_len - total);
        if (r < 0) {
            ESP_LOGE(TAG, "HTTP read error");
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return ESP_FAIL;
        }
        if (r == 0) {
            break;
        }
        total += (size_t)r;
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    *out_len = total;
    return ESP_OK;
}

static esp_err_t pull_from(const char *base_url, bool force_refresh, uint32_t *out_sleep_sec)
{
    uint32_t sleep_sec = wifi_pull_get_interval();
    if (out_sleep_sec) *out_sleep_sec = sleep_sec;

    int bat_mv  = battery_read_mv();
    int bat_pct = battery_mv_to_pct(bat_mv);
    int rssi    = wifi_manager_get_rssi();

    char meta_url[320];
    snprintf(meta_url, sizeof(meta_url),
             "%s/frame/meta?bat_mv=%d&bat_pct=%d&rssi=%d",
             base_url, bat_mv, bat_pct, rssi);

    if (todo_upload(base_url)!=ESP_OK) return ESP_FAIL;
    uint8_t meta_buf[512] = { 0 };
    size_t meta_len = 0;
    ESP_LOGI(TAG, "Checking %s", meta_url);
    esp_err_t err = http_get_to_buf(meta_url, meta_buf, sizeof(meta_buf) - 1, &meta_len, 5000);
    if (err != ESP_OK) {
        return err;
    }
    meta_buf[meta_len] = '\0';

    cJSON *root = cJSON_Parse((const char *)meta_buf);
    if (!root) {
        ESP_LOGE(TAG, "Invalid JSON from /frame/meta");
        return ESP_FAIL;
    }

    const cJSON *j_ver   = cJSON_GetObjectItem(root, "version");
    const cJSON *j_mode  = cJSON_GetObjectItem(root, "mode");
    const cJSON *j_sleep = cJSON_GetObjectItem(root, "sleep_sec");

    /* Only show numeric addresses. Never display URL credentials or paths. */
    const char *host = strstr(base_url, "://");
    host = host ? host + 3 : base_url;
    if (*host && strlen(host) < sizeof(s_last_studio) &&
        strspn(host, "0123456789.:") == strlen(host)) {
        strlcpy(s_last_studio, host, sizeof(s_last_studio));
    } else {
        strlcpy(s_last_studio, "Custom URL", sizeof(s_last_studio));
    }

    if (cJSON_IsNumber(j_sleep) && (j_sleep->valuedouble == 0 || j_sleep->valueint >= 30)) {
        sleep_sec = (uint32_t)j_sleep->valueint;
        if (out_sleep_sec) *out_sleep_sec = sleep_sec;
    }

    if (!cJSON_IsString(j_ver) || !j_ver->valuestring[0]) {
        ESP_LOGI(TAG, "No frame published on server yet");
        cJSON_Delete(root);
        return calendar_active() ? ESP_ERR_NOT_FOUND : ESP_OK;
    }

    char version[64] = { 0 };
    char mode[16]    = "qual";
    strlcpy(version, j_ver->valuestring, sizeof(version));
    if (cJSON_IsString(j_mode) && j_mode->valuestring[0]) {
        strlcpy(mode, j_mode->valuestring, sizeof(mode));
    }
    const cJSON *tasks=cJSON_GetObjectItem(root,"tasks");
    if (tasks) {
        if (strcmp(mode,"mono") || strlen(version)!=16) {
            cJSON_Delete(root);
            return ESP_FAIL;
        }
        if (!force_refresh && todo_visible() && !strcmp(version,s_last_version)) {
            cJSON_Delete(root);
            return ESP_OK;
        }
        uint8_t *image=heap_caps_malloc(SIZE_MONO,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if (!image) { cJSON_Delete(root); return ESP_ERR_NO_MEM; }
        char url[256];
        snprintf(url,sizeof(url),"%s/frame/latest?v=%s",base_url,version);
        size_t got=0;
        err=http_get_to_buf(url,image,SIZE_MONO,&got,10000);
        if (err==ESP_OK && got==SIZE_MONO && todo_install(tasks,image)) {
            calendar_stop();
            hal_epd_display_mono(image);
            strlcpy(s_last_version,version,sizeof(s_last_version));
            ESP_LOGI(TAG,"Interactive list ready");
        } else err=ESP_FAIL;
        cJSON_Delete(root);
        heap_caps_free(image);
        return err;
    }
    cJSON *calendar = cJSON_DetachItemFromObject(root,"calendar");
    cJSON_Delete(root);

    if (!force_refresh && strcmp(version, s_last_version) == 0) {
        calendar_accept(calendar);
        cJSON_Delete(calendar);
        ESP_LOGI(TAG, "Frame version '%s' unchanged — skipping EPD refresh", version);
        return ESP_OK;
    }

    size_t expected_len = 0;
    if (strcmp(mode, "qual") == 0 || strcmp(mode, "fast") == 0) {
        expected_len = SIZE_PIC48;
    } else if (strcmp(mode, "6color") == 0) {
        expected_len = SIZE_6COLOR;
    } else if (strcmp(mode, "mono") == 0) {
        expected_len = SIZE_MONO;
    } else {
        cJSON_Delete(calendar);
        ESP_LOGE(TAG, "Unknown mode '%s'", mode);
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t *frame_buf = (uint8_t *)heap_caps_malloc(expected_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!frame_buf) {
        cJSON_Delete(calendar);
        ESP_LOGE(TAG, "PSRAM alloc failed (%u bytes)", (unsigned)expected_len);
        return ESP_ERR_NO_MEM;
    }

    char frame_url[256];
    snprintf(frame_url, sizeof(frame_url), "%s/frame/latest", base_url);
    ESP_LOGI(TAG, "Downloading %u bytes (%s) from %s ...", (unsigned)expected_len, mode, frame_url);

    size_t got = 0;
    err = http_get_to_buf(frame_url, frame_buf, expected_len, &got, 15000);
    if (err != ESP_OK || got != expected_len) {
        cJSON_Delete(calendar);
        ESP_LOGE(TAG, "Frame download failed (err=%s, got=%u/%u)",
                 esp_err_to_name(err), (unsigned)got, (unsigned)expected_len);
        heap_caps_free(frame_buf);
        return ESP_FAIL;
    }

    todo_stop();
    bool is_cal = (calendar != NULL);
    if (is_cal) calendar_accept(calendar);
    cJSON_Delete(calendar);
    int64_t t0 = esp_timer_get_time();
    if (strcmp(mode, "qual") == 0) {
        hal_epd_display_pic48_mode(frame_buf, 1);
    } else if (strcmp(mode, "fast") == 0) {
        hal_epd_display_pic48_mode(frame_buf, 0);
    } else if (strcmp(mode, "6color") == 0) {
        hal_epd_display_init();
        hal_epd_display_raw4bpp(frame_buf);
    } else if (strcmp(mode, "mono") == 0) {
        hal_epd_display_mono(frame_buf);
    }
    slot_save(is_cal ? SLOT_CALENDAR : SLOT_PHOTO, mode, frame_buf, expected_len);
    heap_caps_free(frame_buf);

    strlcpy(s_last_version, version, sizeof(s_last_version));
    int64_t ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "Pull refresh complete (version=%s, mode=%s, %lld ms)", version, mode, (long long)ms);
    return ESP_OK;
}

esp_err_t wifi_pull_run_once(bool force_refresh, uint32_t *out_sleep_sec)
{
    char saved[192], discovered[48];
    if (!wifi_pull_get_url(saved, sizeof(saved))) return ESP_ERR_INVALID_STATE;
    size_t len = strlen(saved);
    while (len && saved[len - 1] == '/') saved[--len] = '\0';
    bool automatic = strcmp(saved, "auto") == 0;
    // Upgrade existing Studio installations on the original default port.
    bool legacy = len > 5 && !strncmp(saved, "http://", 7) && !strcmp(saved + len - 5, ":5050");
    if (automatic || legacy) {
        if (studio_discover(discovered, sizeof(discovered))) {
            ESP_LOGI(TAG, "Found Studio at %s", discovered);
            esp_err_t err = pull_from(discovered, force_refresh, out_sleep_sec);
            if (err == ESP_OK || automatic || !strcmp(saved, discovered)) return err;
        } else if (automatic) {
            ESP_LOGW(TAG, "No Studio discovery reply");
            return ESP_ERR_NOT_FOUND;
        }
    }
    return pull_from(saved, force_refresh, out_sleep_sec);
}
