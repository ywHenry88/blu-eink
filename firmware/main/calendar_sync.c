#include "calendar_sync.h"
#include "status_screen.h"
#include "hal_epd.h"
#include "wifi_pull.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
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
            enabled=nvs_get_blob(handle,"calendar_v3",&config,&size)==ESP_OK && size==sizeof(config);
            if (!enabled) {
                memset(&config, 0, sizeof(config));
                size = offsetof(calendar_config_t, usage_url);
                enabled = nvs_get_blob(handle, "calendar_v2", &config, &size) == ESP_OK &&
                          size == offsetof(calendar_config_t, usage_url);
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
        err=opts ? nvs_set_blob(handle,"calendar_v3",opts,sizeof(config)) : nvs_erase_key(handle,"calendar_v3");
        if (!opts) {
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

static bool fetch_live_usage(calendar_config_t *cfg)
{
    if (!cfg->usage_enabled || strncmp(cfg->usage_url, "http://", 7) != 0) return false;
    esp_http_client_config_t hc = {
        .url = cfg->usage_url,
        .timeout_ms = 4000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hc);
    if (!client) return false;
    bool updated = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        int content_len = esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        if (status == 200 && content_len >= 0 && content_len < 1024) {
            char body[512] = { 0 };
            int r = esp_http_client_read(client, body, sizeof(body) - 1);
            if (r > 0) {
                body[r] = '\0';
                cJSON *root = cJSON_Parse(body);
                if (root) {
                    const cJSON *gc = cJSON_GetObjectItem(root, "gem_cur");
                    const cJSON *gw = cJSON_GetObjectItem(root, "gem_wk");
                    const cJSON *ac = cJSON_GetObjectItem(root, "agy_5h");
                    const cJSON *aw = cJSON_GetObjectItem(root, "agy_wk");
                    if (cJSON_IsNumber(gc)) cfg->gem_cur = (uint8_t)(gc->valueint < 0 ? 0 : gc->valueint > 100 ? 100 : gc->valueint);
                    if (cJSON_IsNumber(gw)) cfg->gem_wk  = (uint8_t)(gw->valueint < 0 ? 0 : gw->valueint > 100 ? 100 : gw->valueint);
                    if (cJSON_IsNumber(ac)) cfg->agy_5h  = (uint8_t)(ac->valueint < 0 ? 0 : ac->valueint > 100 ? 100 : ac->valueint);
                    if (cJSON_IsNumber(aw)) cfg->agy_wk  = (uint8_t)(aw->valueint < 0 ? 0 : aw->valueint > 100 ? 100 : aw->valueint);
                    const char *gcr = cJSON_GetStringValue(cJSON_GetObjectItem(root, "gem_cur_rst"));
                    const char *gwr = cJSON_GetStringValue(cJSON_GetObjectItem(root, "gem_wk_rst"));
                    const char *acr = cJSON_GetStringValue(cJSON_GetObjectItem(root, "agy_5h_rst"));
                    const char *awr = cJSON_GetStringValue(cJSON_GetObjectItem(root, "agy_wk_rst"));
                    if (gcr) strlcpy(cfg->gem_cur_rst, gcr, sizeof(cfg->gem_cur_rst));
                    if (gwr) strlcpy(cfg->gem_wk_rst,  gwr, sizeof(cfg->gem_wk_rst));
                    if (acr) strlcpy(cfg->agy_5h_rst,  acr, sizeof(cfg->agy_5h_rst));
                    if (awr) strlcpy(cfg->agy_wk_rst,  awr, sizeof(cfg->agy_wk_rst));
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

bool calendar_offline(bool connected)
{
    if (!calendar_active()) return false;
    bool usage_updated = false;
    if (connected) {
        if (!sync_sntp_server("pool.ntp.org", 3000)) {
            sync_sntp_server("stdtime.gov.hk", 3000);
        }
        calendar_config_t refreshed = config;
        if (fetch_live_usage(&refreshed)) {
            if (memcmp(&refreshed, &config, sizeof(config)) != 0) {
                save(&refreshed);
                usage_updated = true;
            }
        }
    }
    time_t now=time(NULL);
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
