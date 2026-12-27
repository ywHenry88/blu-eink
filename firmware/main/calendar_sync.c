#include "calendar_sync.h"
#include "status_screen.h"
#include "hal_epd.h"
#include "wifi_pull.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "nvs.h"
#include <stddef.h>
#include <string.h>
#include <sys/time.h>

static bool loaded, enabled;
static calendar_config_t config;
static RTC_DATA_ATTR int s_rendered_day;
static const char *TAG = "CALENDAR";

static int hk_day(time_t now)
{
    return (int)((now + 8 * 3600) / 86400);
}

bool calendar_active(void)
{
    if (!loaded) {
        nvs_handle_t handle;
        if (nvs_open("eink_cfg", NVS_READONLY, &handle)==ESP_OK) {
            size_t size=sizeof(config);
            enabled=nvs_get_blob(handle,"calendar_v4",&config,&size)==ESP_OK && size==sizeof(config);
            if (!enabled) {
                typedef struct {
                    uint8_t orientation, accent;
                    char title[65];
                    int32_t target_day;
                    uint8_t usage_enabled, gem_cur, gem_wk, agy_5h, agy_wk;
                    char gem_cur_rst[16], gem_wk_rst[16], agy_5h_rst[16], agy_wk_rst[16];
                    char usage_url[128];
                } cal_v3_t;
                cal_v3_t v3;
                size = sizeof(v3);
                if (nvs_get_blob(handle, "calendar_v3", &v3, &size) == ESP_OK && size == sizeof(v3)) {
                    memset(&config, 0, sizeof(config));
                    config.orientation   = v3.orientation;
                    config.accent        = v3.accent;
                    strlcpy(config.title, v3.title, sizeof(config.title));
                    config.target_day    = v3.target_day;
                    config.usage_enabled = v3.usage_enabled;
                    config.gem_cur       = v3.gem_cur;
                    config.gem_wk        = v3.gem_wk;
                    config.agy_5h        = v3.agy_5h;
                    config.agy_wk        = v3.agy_wk;
                    strlcpy(config.gem_cur_rst, v3.gem_cur_rst, sizeof(config.gem_cur_rst));
                    strlcpy(config.gem_wk_rst,  v3.gem_wk_rst,  sizeof(config.gem_wk_rst));
                    strlcpy(config.agy_5h_rst,  v3.agy_5h_rst,  sizeof(config.agy_5h_rst));
                    strlcpy(config.agy_wk_rst,  v3.agy_wk_rst,  sizeof(config.agy_wk_rst));
                    strlcpy(config.usage_url,   v3.usage_url,   sizeof(config.usage_url));
                    enabled = true;
                }
            }
            if (!enabled) {
                memset(&config, 0, sizeof(config));
                size = offsetof(calendar_config_t, usage_enabled);
                enabled = nvs_get_blob(handle, "calendar_v1", &config, &size) == ESP_OK &&
                          size == offsetof(calendar_config_t, usage_enabled);
            }
            nvs_close(handle);
        }
        loaded=true;
    }
    return enabled;
}

static void save(const calendar_config_t *opts)
{
    if (calendar_active() == (opts!=NULL) && (!opts || !memcmp(opts,&config,sizeof(config)))) return;
    nvs_handle_t handle;
    esp_err_t err=nvs_open("eink_cfg",NVS_READWRITE,&handle);
    if (err==ESP_OK) {
        err=opts ? nvs_set_blob(handle,"calendar_v4",opts,sizeof(config)) : nvs_erase_key(handle,"calendar_v4");
        if (!opts) {
            nvs_erase_key(handle,"calendar_v3");
            nvs_erase_key(handle,"calendar_v2");
            nvs_erase_key(handle,"calendar_v1");
        }
        if (err==ESP_OK) err=nvs_commit(handle);
        nvs_close(handle);
    }
    if (err!=ESP_OK) ESP_LOGE(TAG,"Saving calendar: %s",esp_err_to_name(err));
    enabled=opts!=NULL;
    if (opts) config=*opts;
}

void calendar_stop(void)
{
    s_rendered_day = 0;
    save(NULL);
}

void calendar_invalidate(void)
{
    s_rendered_day = 0;
}

void calendar_accept(const cJSON *options)
{
    double epoch=cJSON_GetNumberValue(cJSON_GetObjectItem(options,"epoch"));
    if (!(epoch>=1735689600.0 && epoch<4133980800.0)) {
        calendar_stop();
        return;
    }
    struct timeval tv={.tv_sec=(time_t)epoch};
    settimeofday(&tv,NULL);
    calendar_config_t next={.accent=3};
    const cJSON *rot=cJSON_GetObjectItem(options,"rotation");
    const cJSON *accent=cJSON_GetObjectItem(options,"accent");
    const cJSON *target=cJSON_GetObjectItem(options,"target");
    const char *title=cJSON_GetStringValue(cJSON_GetObjectItem(options,"title"));
    if (cJSON_IsNumber(rot) && rot->valueint>=0 && rot->valueint<=3) next.orientation=rot->valueint;
    if (cJSON_IsNumber(accent) && (accent->valueint==0 || accent->valueint==2 ||
            accent->valueint==5)) next.accent=accent->valueint;
    if (cJSON_IsNumber(accent) && accent->valueint==6) next.accent=5;
    if (cJSON_IsNumber(target) && target->valueint>0 && target->valueint<3000000) next.target_day=target->valueint;
    if (title) strlcpy(next.title,title,sizeof(next.title));
    const cJSON *u_on = cJSON_GetObjectItem(options, "u_on");
    if (cJSON_IsNumber(u_on) && u_on->valueint) {
        next.usage_enabled = 1;
        const cJSON *gc = cJSON_GetObjectItem(options, "gc");
        const cJSON *gw = cJSON_GetObjectItem(options, "gw");
        const cJSON *ac = cJSON_GetObjectItem(options, "ac");
        const cJSON *aw = cJSON_GetObjectItem(options, "aw");
        if (cJSON_IsNumber(gc)) next.gem_cur = (uint8_t)(gc->valueint < 0 ? 0 : gc->valueint > 100 ? 100 : gc->valueint);
        if (cJSON_IsNumber(gw)) next.gem_wk  = (uint8_t)(gw->valueint < 0 ? 0 : gw->valueint > 100 ? 100 : gw->valueint);
        if (cJSON_IsNumber(ac)) next.agy_5h  = (uint8_t)(ac->valueint < 0 ? 0 : ac->valueint > 100 ? 100 : ac->valueint);
        if (cJSON_IsNumber(aw)) next.agy_wk  = (uint8_t)(aw->valueint < 0 ? 0 : aw->valueint > 100 ? 100 : aw->valueint);
        const char *gcr = cJSON_GetStringValue(cJSON_GetObjectItem(options, "gcr"));
        const char *gwr = cJSON_GetStringValue(cJSON_GetObjectItem(options, "gwr"));
        const char *acr = cJSON_GetStringValue(cJSON_GetObjectItem(options, "acr"));
        const char *awr = cJSON_GetStringValue(cJSON_GetObjectItem(options, "awr"));
        const char *u_url = cJSON_GetStringValue(cJSON_GetObjectItem(options, "u_url"));
        if (gcr) strlcpy(next.gem_cur_rst, gcr, sizeof(next.gem_cur_rst));
        if (gwr) strlcpy(next.gem_wk_rst,  gwr, sizeof(next.gem_wk_rst));
        if (acr) strlcpy(next.agy_5h_rst,  acr, sizeof(next.agy_5h_rst));
        if (awr) strlcpy(next.agy_wk_rst,  awr, sizeof(next.agy_wk_rst));
        if (u_url) strlcpy(next.usage_url, u_url, sizeof(next.usage_url));
        double act = cJSON_GetNumberValue(cJSON_GetObjectItem(options, "act"));
        double awt = cJSON_GetNumberValue(cJSON_GetObjectItem(options, "awt"));
        if (act > 1700000000.0) next.agy_5h_ts = (int64_t)act;
        if (awt > 1700000000.0) next.agy_wk_ts = (int64_t)awt;
    }
    save(&next);
    status_record_update();
    s_rendered_day = hk_day(tv.tv_sec);
    ESP_LOGI(TAG,"Calendar armed, HKT midnight in %lu s",(unsigned long)calendar_until_midnight(tv.tv_sec));
}

static bool sync_sntp_server(const char *server, uint32_t timeout_ms)
{
    esp_sntp_config_t ntp = ESP_NETIF_SNTP_DEFAULT_CONFIG(server);
    if (esp_netif_sntp_init(&ntp) != ESP_OK) return false;
    esp_err_t err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(timeout_ms));
    esp_netif_sntp_deinit();
    return err == ESP_OK;
}

static void format_abs_reset(const char *raw_str, double epoch_sec, bool is_weekly,
                             double base_ts, uint8_t *pct, bool is_remaining,
                             char *out, size_t out_len)
{
    static const char *const mon[] = {
        "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"
    };
    time_t now = time(NULL);
    time_t target = (epoch_sec > 1700000000.0) ? (time_t)epoch_sec : 0;
    if (!target && raw_str && raw_str[0]) {
        /* Parse optional relative duration like "17m", "2h 15m", "6d 19h" */
        const char *p = raw_str;
        int d = 0, h = 0, m = 0;
        bool matched = false;
        while (*p) {
            while (*p == ' ') p++;
            if (*p < '0' || *p > '9') { matched = false; break; }
            int val = 0;
            while (*p >= '0' && *p <= '9') { val = val * 10 + (*p - '0'); p++; }
            while (*p == ' ') p++;
            if (*p == 'd' || *p == 'D') { d = val; matched = true; p++; }
            else if (*p == 'h' || *p == 'H') { h = val; matched = true; p++; }
            else if (*p == 'm' || *p == 'M') { m = val; matched = true; p++; }
            else { matched = false; break; }
        }
        if (matched && (d || h || m)) {
            time_t base = (base_ts > 1700000000.0) ? (time_t)base_ts : now;
            if (base > 1700000000) {
                target = base + (time_t)d * 86400 + (time_t)h * 3600 + (time_t)m * 60;
            }
        }
    }
    if (target > 1700000000) {
        if (now >= target) {
            if (pct) *pct = is_remaining ? 100 : 0;
            strlcpy(out, "Reset", out_len);
            return;
        }
        time_t hk = target + 8 * 3600;
        struct tm t;
        gmtime_r(&hk, &t);
        if (is_weekly) {
            snprintf(out, out_len, "%d %s", t.tm_mday, mon[t.tm_mon % 12]);
        } else {
            snprintf(out, out_len, "%d:%02d", t.tm_hour, t.tm_min);
        }
        return;
    }
    if (raw_str) strlcpy(out, raw_str, out_len);
}

static bool fetch_live_usage(calendar_config_t *cfg)
{
    if (!cfg->usage_enabled) return false;
    bool is_https = strncmp(cfg->usage_url, "https://", 8) == 0;
    bool is_http  = strncmp(cfg->usage_url, "http://", 7) == 0;
    if (!is_https && !is_http) return false;

    esp_http_client_config_t hc = {
        .url = cfg->usage_url,
        .timeout_ms = 6000,
        .crt_bundle_attach = is_https ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hc);
    if (!client) return false;
    bool updated = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        if (status == 200) {
            char body[768] = { 0 };
            int total = 0;
            while (total < (int)sizeof(body) - 1) {
                int r = esp_http_client_read(client, body + total, sizeof(body) - 1 - total);
                if (r <= 0) break;
                total += r;
            }
            if (total > 0) {
                body[total] = '\0';
                cJSON *root = cJSON_Parse(body);
                if (root) {
                    double base_ts = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "updated_ts"));
                    const cJSON *gc = cJSON_GetObjectItem(root, "gem_cur");
                    const cJSON *gw = cJSON_GetObjectItem(root, "gem_wk");
                    const cJSON *ac = cJSON_GetObjectItem(root, "agy_5h");
                    const cJSON *aw = cJSON_GetObjectItem(root, "agy_wk");
                    if (cJSON_IsNumber(gc)) cfg->gem_cur = (uint8_t)(gc->valueint < 0 ? 0 : gc->valueint > 100 ? 100 : gc->valueint);
                    if (cJSON_IsNumber(gw)) cfg->gem_wk  = (uint8_t)(gw->valueint < 0 ? 0 : gw->valueint > 100 ? 100 : gw->valueint);
                    if (cJSON_IsNumber(ac)) cfg->agy_5h  = (uint8_t)(ac->valueint < 0 ? 0 : ac->valueint > 100 ? 100 : ac->valueint);
                    if (cJSON_IsNumber(aw)) cfg->agy_wk  = (uint8_t)(aw->valueint < 0 ? 0 : aw->valueint > 100 ? 100 : aw->valueint);
                    format_abs_reset(cJSON_GetStringValue(cJSON_GetObjectItem(root, "gem_cur_rst")),
                                     cJSON_GetNumberValue(cJSON_GetObjectItem(root, "gem_cur_ts")),
                                     false, base_ts, &cfg->gem_cur, false, cfg->gem_cur_rst, sizeof(cfg->gem_cur_rst));
                    format_abs_reset(cJSON_GetStringValue(cJSON_GetObjectItem(root, "gem_wk_rst")),
                                     cJSON_GetNumberValue(cJSON_GetObjectItem(root, "gem_wk_ts")),
                                     true, base_ts, &cfg->gem_wk, false, cfg->gem_wk_rst, sizeof(cfg->gem_wk_rst));
                    double a5_ts = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "agy_5h_ts"));
                    double aw_ts = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "agy_wk_ts"));
                    if (a5_ts > 1700000000.0) cfg->agy_5h_ts = (int64_t)a5_ts;
                    if (aw_ts > 1700000000.0) cfg->agy_wk_ts = (int64_t)aw_ts;
                    format_abs_reset(cJSON_GetStringValue(cJSON_GetObjectItem(root, "agy_5h_rst")),
                                     a5_ts,
                                     false, base_ts, &cfg->agy_5h, true, cfg->agy_5h_rst, sizeof(cfg->agy_5h_rst));
                    format_abs_reset(cJSON_GetStringValue(cJSON_GetObjectItem(root, "agy_wk_rst")),
                                     aw_ts,
                                     true, base_ts, &cfg->agy_wk, true, cfg->agy_wk_rst, sizeof(cfg->agy_wk_rst));
                    cJSON_Delete(root);
                    updated = true;
                    ESP_LOGI(TAG, "Live usage fetched: Gem %u%%/%u%% AGY %u%%/%u%%",
                             cfg->gem_cur, cfg->gem_wk, cfg->agy_5h, cfg->agy_wk);
                }
            }
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return updated;
}

static bool calendar_run(bool connected, bool is_midnight_timer)
{
    if (!calendar_active()) return false;
    if (connected) {
        if (!sync_sntp_server("pool.ntp.org", 3000)) {
            sync_sntp_server("stdtime.gov.hk", 3000);
        }
    }
    time_t now = time(NULL);
    if (is_midnight_timer && now >= 1735689600) {
        uint32_t rem = calendar_until_midnight(now);
        if (rem > 0 && rem <= 45) {
            /* Woke a few seconds early (or RTC slightly slow): wait until past 00:00:03 HKT. */
            ESP_LOGI(TAG, "Woke %lu s before midnight; waiting %lu s for date rollover",
                     (unsigned long)rem, (unsigned long)(rem + 3));
            vTaskDelay(pdMS_TO_TICKS((rem + 3) * 1000));
            now = time(NULL);
        } else if (s_rendered_day == hk_day(now) && rem <= 7200) {
            /* RC slow-clock drift woke us early (e.g. 23:10-23:59): skip usage fetch & EPD redraw
             * and go straight back to sleep until 00:01 HKT. */
            ESP_LOGI(TAG, "Woke %lu s before midnight on rendered day %d; skipping early redraw",
                     (unsigned long)rem, s_rendered_day);
            return true;
        }
    }
    bool usage_updated = false;
    if (connected) {
        calendar_config_t refreshed = config;
        if (fetch_live_usage(&refreshed)) {
            if (memcmp(&refreshed, &config, sizeof(config)) != 0) {
                save(&refreshed);
                usage_updated = true;
            }
        }
    }
    if (!usage_updated && now >= 1735689600 && s_rendered_day == hk_day(now)) {
        ESP_LOGI(TAG, "Calendar already showing today (day %d), skipping redraw", s_rendered_day);
        return true;
    }
    uint8_t *raw=heap_caps_malloc(720*480/2,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if (!raw) return false;
    bool ok=calendar_render(raw,now,&config);
    if (ok) {
        ESP_LOGI(TAG,"Rendering offline calendar at %lld",(long long)now);
        hal_epd_display_init();
        hal_epd_display_raw4bpp(raw);
        s_rendered_day = hk_day(now);
        status_record_update();
        wifi_pull_invalidate_frame();
    } else {
        ESP_LOGW(TAG,"Clock unavailable, keeping previous display");
    }
    heap_caps_free(raw);
    return ok;
}

bool calendar_offline(bool connected)
{
    return calendar_run(connected, false);
}

bool calendar_offline_timer(bool connected)
{
    return calendar_run(connected, true);
}
