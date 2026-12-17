#include "version.h"
#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "WIFI_MGR";

#define NVS_NAMESPACE       "eink_cfg"
#define WIFI_CONNECTED_BIT  BIT0
#define WIFI_FAIL_BIT       BIT1
#define MAX_RETRY           6

static EventGroupHandle_t s_wifi_events = NULL;
static esp_netif_t       *s_netif_sta   = NULL;
static esp_netif_t       *s_netif_ap    = NULL;
static int                s_retry_count = 0;
static bool               s_connected   = false;
static bool               s_ap_mode     = false;
static bool               s_stopping    = false;
static bool               s_started     = false;
static bool               s_initialized = false;
static char               s_ip_str[20]  = "0.0.0.0";

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!s_stopping) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_connected = false;
        if (s_stopping) return;
        if (s_retry_count < MAX_RETRY) {
            s_retry_count++;
            ESP_LOGW(TAG, "STA disconnected, retry %d/%d", s_retry_count, MAX_RETRY);
            esp_wifi_connect();
        } else if (s_wifi_events) {
            xEventGroupSetBits(s_wifi_events, WIFI_FAIL_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&evt->ip_info.ip));
        ESP_LOGI(TAG, "Connected! IP: %s", s_ip_str);
        s_retry_count = 0;
        s_connected = true;
        if (s_wifi_events) {
            xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
        }
    }
}

static bool load_credentials(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        size_t s_len = ssid_len;
        size_t p_len = pass_len;
        esp_err_t e1 = nvs_get_str(nvs, "wifi_ssid", ssid, &s_len);
        esp_err_t e2 = nvs_get_str(nvs, "wifi_pass", pass, &p_len);
        nvs_close(nvs);
        if (e1 == ESP_OK && ssid[0] != '\0') {
            if (e2 != ESP_OK) pass[0] = '\0';
            return true;
        }
    }

    if (CONFIG_EINK_WIFI_SSID[0] != '\0') {
        strlcpy(ssid, CONFIG_EINK_WIFI_SSID, ssid_len);
        strlcpy(pass, CONFIG_EINK_WIFI_PASSWORD, pass_len);
        return true;
    }
    return false;
}

esp_err_t wifi_manager_save_credentials(const char *ssid, const char *password)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;

    err = nvs_set_str(nvs, "wifi_ssid", ssid ? ssid : "");
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, "wifi_pass", password ? password : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

static esp_err_t ensure_wifi_init(void)
{
    if (s_initialized) return ESP_OK;

    s_wifi_events = xEventGroupCreate();
    if (!s_wifi_events) return ESP_ERR_NO_MEM;

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;

    if (!s_netif_sta) {
        s_netif_sta = esp_netif_create_default_wifi_sta();
        if (s_netif_sta) {
            esp_netif_set_hostname(s_netif_sta, CONFIG_EINK_HOSTNAME);
        }
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) return err;

    err = esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL);
    if (err != ESP_OK) return err;

    err = esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL);
    if (err != ESP_OK) return err;

    s_initialized = true;
    return ESP_OK;
}

static esp_err_t start_softap(bool already_started)
{
    ESP_LOGW(TAG, "Starting SoftAP setup mode: SSID='%s-Setup' (IP 192.168.4.1)", PRODUCT_NAME);
    s_stopping = false;
    s_ap_mode = true;
    s_connected = false;
    strlcpy(s_ip_str, "192.168.4.1", sizeof(s_ip_str));

    if (!s_netif_ap) {
        s_netif_ap = esp_netif_create_default_wifi_ap();
    }

    wifi_config_t ap_cfg = { 0 };
    strlcpy((char *)ap_cfg.ap.ssid, PRODUCT_NAME "-Setup", sizeof(ap_cfg.ap.ssid));
    ap_cfg.ap.ssid_len = strlen(PRODUCT_NAME "-Setup");
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;

    if (already_started) {
        esp_wifi_stop();
    }
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err == ESP_OK) {
        s_started = true;
    } else {
        s_ap_mode = false;
        ESP_LOGE(TAG, "SoftAP start failed: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t wifi_manager_start_internal(bool allow_softap, uint32_t timeout_ms)
{
    if (s_started && (s_connected || (allow_softap && s_ap_mode))) {
        return ESP_OK;
    }

    esp_err_t err = ensure_wifi_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi init failed: %s", esp_err_to_name(err));
        return err;
    }

    s_stopping = false;
    s_connected = false;
    s_ap_mode = false;
    s_retry_count = 0;
    strlcpy(s_ip_str, "0.0.0.0", sizeof(s_ip_str));
    xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    char ssid[33] = { 0 };
    char pass[65] = { 0 };

    if (!load_credentials(ssid, sizeof(ssid), pass, sizeof(pass))) {
        if (allow_softap) {
            return start_softap(s_started);
        }
        ESP_LOGI(TAG, "No Wi-Fi credentials configured; skipping STA connect");
        return ESP_ERR_NOT_FOUND;
    }

    wifi_config_t sta_cfg = { 0 };
    strlcpy((char *)sta_cfg.sta.ssid, ssid, sizeof(sta_cfg.sta.ssid));
    strlcpy((char *)sta_cfg.sta.password, pass, sizeof(sta_cfg.sta.password));
    sta_cfg.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_LOGI(TAG, "Connecting to Wi-Fi SSID '%s'...", ssid);
    if (s_started) {
        esp_wifi_stop();
        s_started = false;
    }
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi STA start failed: %s", esp_err_to_name(err));
        return allow_softap ? start_softap(false) : err;
    }
    s_started = true;

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE,
        pdFALSE,
        pdMS_TO_TICKS(timeout_ms));

    if (bits & WIFI_CONNECTED_BIT) {
        return ESP_OK;
    }

    if (allow_softap) {
        ESP_LOGW(TAG, "Failed to connect to '%s', falling back to SoftAP", ssid);
        return start_softap(true);
    }

    ESP_LOGW(TAG, "Failed to connect to '%s' (STA-only mode)", ssid);
    wifi_manager_stop();
    return ESP_ERR_TIMEOUT;
}

esp_err_t wifi_manager_start(void)
{
    return wifi_manager_start_internal(true, 15000);
}

esp_err_t wifi_manager_start_sta_only(uint32_t timeout_ms)
{
    return wifi_manager_start_internal(false, timeout_ms > 0 ? timeout_ms : 8000);
}

void wifi_manager_stop(void)
{
    if (!s_started) return;
    s_stopping = true;
    s_connected = false;
    s_ap_mode = false;
    s_retry_count = 0;
    s_started = false;
    esp_wifi_stop();
}

bool wifi_manager_is_connected(void)
{
    return s_connected;
}

bool wifi_manager_is_ap_mode(void)
{
    return s_ap_mode;
}

int wifi_manager_get_rssi(void)
{
    if (!s_connected) return 0;
    wifi_ap_record_t info;
    if (esp_wifi_sta_get_ap_info(&info) == ESP_OK) {
        return info.rssi;
    }
    return 0;
}

void wifi_manager_get_ip(char *buf, size_t len)
{
    strlcpy(buf, s_ip_str, len);
}
