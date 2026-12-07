#include "http_server.h"
#include "hal_epd.h"
#include "battery.h"
#include "wifi_manager.h"
#include "wifi_pull.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"

static const char *TAG = "HTTP_SRV";

#define SIZE_PIC48   (EPD_WIDTH * EPD_HEIGHT)         /* 345,600 bytes */
#define SIZE_6COLOR  ((EPD_WIDTH * EPD_HEIGHT) / 2)   /* 172,800 bytes */
#define SIZE_MONO    ((EPD_WIDTH * EPD_HEIGHT) / 8)   /*  43,200 bytes */

static eink_http_callbacks_t s_cbs = { 0 };
static SemaphoreHandle_t     s_epd_mutex = NULL;

static void touch_activity(void)
{
    if (s_cbs.on_activity) {
        s_cbs.on_activity();
    }
}

static void set_cors_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
}

static esp_err_t options_handler(httpd_req_t *req)
{
    set_cors_headers(req);
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);

    int bat_mv  = battery_read_mv();
    int bat_pct = battery_mv_to_pct(bat_mv);
    int rssi    = wifi_manager_get_rssi();
    int64_t up  = esp_timer_get_time() / 1000000;
    uint32_t st = s_cbs.sleep_timeout_sec_ptr ? *s_cbs.sleep_timeout_sec_ptr : 0;

    char ip[20];
    wifi_manager_get_ip(ip, sizeof(ip));

    char json[384];
    snprintf(json, sizeof(json),
             "{\"model\":\"GDEH037E01\",\"width\":%d,\"height\":%d,"
             "\"battery_mv\":%d,\"battery_pct\":%d,"
             "\"rssi\":%d,\"ip\":\"%s\",\"ap_mode\":%s,"
             "\"uptime_s\":%lld,\"sleep_timeout_s\":%lu,"
             "\"modes\":[\"qual\",\"fast\",\"6color\",\"mono\"]}",
             EPD_WIDTH, EPD_HEIGHT,
             bat_mv, bat_pct,
             rssi, ip, wifi_manager_is_ap_mode() ? "true" : "false",
             (long long)up, (unsigned long)st);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t display_post_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);

    char query[128] = { 0 };
    char mode[16]   = "qual";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "mode", mode, sizeof(mode));
    }

    size_t expected_len = 0;
    if (strcmp(mode, "qual") == 0 || strcmp(mode, "fast") == 0) {
        expected_len = SIZE_PIC48;
    } else if (strcmp(mode, "6color") == 0) {
        expected_len = SIZE_6COLOR;
    } else if (strcmp(mode, "mono") == 0) {
        expected_len = SIZE_MONO;
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown mode (use qual|fast|6color|mono)");
        return ESP_FAIL;
    }

    if (req->content_len != expected_len) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Invalid payload size: got %d, expected %u for mode '%s'",
                 req->content_len, (unsigned)expected_len, mode);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, msg);
        return ESP_FAIL;
    }

    uint8_t *buf = (uint8_t *)heap_caps_malloc(expected_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "PSRAM alloc failed");
        return ESP_FAIL;
    }

    size_t received = 0;
    while (received < expected_len) {
        int r = httpd_req_recv(req, (char *)(buf + received), expected_len - received);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            ESP_LOGE(TAG, "Receive failed at %u/%u bytes", (unsigned)received, (unsigned)expected_len);
            heap_caps_free(buf);
            httpd_resp_send_err(req, HTTPD_408_REQ_TIMEOUT, "Receive interrupted");
            return ESP_FAIL;
        }
        received += (size_t)r;
    }

    ESP_LOGI(TAG, "Received %u bytes for mode '%s', refreshing EPD...", (unsigned)received, mode);
    int64_t t0 = esp_timer_get_time();

    xSemaphoreTake(s_epd_mutex, portMAX_DELAY);
    if (strcmp(mode, "qual") == 0) {
        hal_epd_display_pic48_mode(buf, 1);
    } else if (strcmp(mode, "fast") == 0) {
        hal_epd_display_pic48_mode(buf, 0);
    } else if (strcmp(mode, "6color") == 0) {
        hal_epd_display_init();
        hal_epd_display_raw4bpp(buf);
    } else if (strcmp(mode, "mono") == 0) {
        hal_epd_display_mono(buf);
    }
    xSemaphoreGive(s_epd_mutex);

    heap_caps_free(buf);
    touch_activity();

    int64_t elapsed_ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "EPD refresh done in %lld ms", (long long)elapsed_ms);

    char resp[128];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"mode\":\"%s\",\"refresh_ms\":%lld}",
             mode, (long long)elapsed_ms);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t clear_post_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);

    int64_t t0 = esp_timer_get_time();
    xSemaphoreTake(s_epd_mutex, portMAX_DELAY);
    hal_epd_display_init();
    hal_epd_display_white();
    xSemaphoreGive(s_epd_mutex);
    touch_activity();

    int64_t elapsed_ms = (esp_timer_get_time() - t0) / 1000;
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"refresh_ms\":%lld}", (long long)elapsed_ms);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t sleep_post_handler(httpd_req_t *req)
{
    set_cors_headers(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true,\"sleeping\":true}");

    if (s_cbs.on_sleep_request) {
        s_cbs.on_sleep_request();
    }
    return ESP_OK;
}

static void url_decode(char *s)
{
    char *dst = s;
    for (char *src = s; *src; src++) {
        if (*src == '+') {
            *dst++ = ' ';
        } else if (*src == '%' && src[1] && src[2]) {
            char hex[3] = { src[1], src[2], '\0' };
            *dst++ = (char)strtol(hex, NULL, 16);
            src += 2;
        } else {
            *dst++ = *src;
        }
    }
    *dst = '\0';
}

static esp_err_t config_post_handler(httpd_req_t *req)
{
    touch_activity();
    set_cors_headers(req);

    char query[256] = { 0 };
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Pass ?ssid=...&pass=... and/or &sleep_timeout_s=...");
        return ESP_FAIL;
    }

    char ssid[33] = { 0 };
    char pass[65] = { 0 };
    char pull_url[192] = { 0 };
    char pull_sec_str[16] = { 0 };
    char st_str[16] = { 0 };
    bool reboot_needed = false;

    if (httpd_query_key_value(query, "sleep_timeout_s", st_str, sizeof(st_str)) == ESP_OK) {
        uint32_t val = (uint32_t)strtoul(st_str, NULL, 10);
        if (s_cbs.on_set_sleep_timeout) {
            s_cbs.on_set_sleep_timeout(val);
        }
    }

    if (httpd_query_key_value(query, "pull_url", pull_url, sizeof(pull_url)) == ESP_OK) {
        url_decode(pull_url);
        uint32_t psec = 0;
        if (httpd_query_key_value(query, "pull_sec", pull_sec_str, sizeof(pull_sec_str)) == ESP_OK) {
            psec = (uint32_t)strtoul(pull_sec_str, NULL, 10);
        }
        wifi_pull_save_config(pull_url, psec);
        reboot_needed = true;
    } else if (httpd_query_key_value(query, "pull_sec", pull_sec_str, sizeof(pull_sec_str)) == ESP_OK) {
        uint32_t psec = (uint32_t)strtoul(pull_sec_str, NULL, 10);
        wifi_pull_save_config(NULL, psec);
    }

    if (httpd_query_key_value(query, "ssid", ssid, sizeof(ssid)) == ESP_OK && ssid[0] != '\0') {
        httpd_query_key_value(query, "pass", pass, sizeof(pass));
        url_decode(ssid);
        url_decode(pass);
        wifi_manager_save_credentials(ssid, pass);
        reboot_needed = true;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, reboot_needed ? "{\"ok\":true,\"rebooting\":true}" : "{\"ok\":true}");

    if (reboot_needed) {
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
    return ESP_OK;
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    touch_activity();
    static const char *html =
        "<!doctype html><html><head><meta charset='utf-8'><title>Blu-Eink Setup</title>"
        "<style>body{font-family:system-ui,sans-serif;max-width:440px;margin:32px auto;padding:0 16px}"
        "input,button{width:100%;padding:10px;margin:6px 0;box-sizing:border-box}"
        "label{font-size:13px;font-weight:600;display:block;margin-top:8px}</style></head><body>"
        "<h2>3.7\" Blu-Eink Wi-Fi Pull Setup</h2>"
        "<form onsubmit=\"event.preventDefault();"
        "const q=new URLSearchParams({ssid:s.value,pass:p.value,pull_url:u.value,pull_sec:iv.value});"
        "fetch('/config?'+q,{method:'POST'}).then(r=>r.json()).then(d=>alert(JSON.stringify(d)))\">"
        "<label>Wi-Fi SSID</label><input id='s' placeholder='MyWiFi' required>"
        "<label>Wi-Fi Password</label><input id='p' type='password' placeholder='Password'>"
        "<label>Pull Server URL (leave blank for Push mode)</label>"
        "<input id='u' placeholder='http://192.168.1.100:5050'>"
        "<label>Pull Sleep Interval (seconds, default 3600 = 1 hr)</label>"
        "<input id='iv' type='number' value='3600' min='30'>"
        "<button type='submit'>Save &amp; Reboot</button></form>"
        "<p><a href='/status'>View JSON /status</a></p></body></html>";
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, html);
}

esp_err_t eink_http_server_start(const eink_http_callbacks_t *cbs)
{
    if (cbs) {
        s_cbs = *cbs;
    }
    s_epd_mutex = xSemaphoreCreateMutex();

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.recv_wait_timeout = 30;
    config.send_wait_timeout = 30;
    config.max_uri_handlers = 10;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",        .method = HTTP_GET,     .handler = root_get_handler },
        { .uri = "/status",  .method = HTTP_GET,     .handler = status_get_handler },
        { .uri = "/display", .method = HTTP_POST,    .handler = display_post_handler },
        { .uri = "/clear",   .method = HTTP_POST,    .handler = clear_post_handler },
        { .uri = "/sleep",   .method = HTTP_POST,    .handler = sleep_post_handler },
        { .uri = "/config",  .method = HTTP_POST,    .handler = config_post_handler },
        { .uri = "/*",       .method = HTTP_OPTIONS, .handler = options_handler },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }

    ESP_LOGI(TAG, "HTTP server started on port %d", config.server_port);
    return ESP_OK;
}
